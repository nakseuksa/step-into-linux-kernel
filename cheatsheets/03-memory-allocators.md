> 🗂️ **速查导航**：[返回总目录](../README.md) | [01 核心数据结构](./01-core-data-structures.md) | [02 锁与执行上下文](./02-locking-and-context.md) | [04 本机观测速查](./04-proc-sys-observability.md)

# 速查手册 03：内核内存分配器全景对比 & GFP 掩码速查

> 📌 **基准版本**：`Linux 2.6.24`（32 位 IA-32 架构为主，辅以 `Linux 2.6.11` 物理寻址细节）
> 🎯 **适用场景**：内核驱动开发、源码阅读中快速分辨 `kmalloc`/`vmalloc`/`alloc_pages`/`kmap` 适用边界，以及排查 GFP 掩码误用导致的睡眠死锁或递归重入。

---

## 一、内存分配器分层架构与选型决策树

内核启动早期由 `bootmem` 位图分配器临时托管低端物理内存；`mem_init()` 交接后，**伙伴系统（Buddy System）**接管全部物理页帧，并作为底层基石向上支撑 Slab、`vmalloc` 与高端内存映射三大路径：

```mermaid
flowchart TD
    subgraph S1["启动期交接与底层物理页帧供给"]
        BOOT["bootmem 位图分配器 (仅内核启动早期, mem_init 后退役)"] -->|"移交空闲物理页"| BUDDY["伙伴系统 Buddy System (alloc_pages / __get_free_pages)"]
    end

    BUDDY --> Q0{"当前是否处于内核启动早期 (mm 未就绪)?"}
    Q0 -- "是" --> A0["alloc_bootmem / alloc_bootmem_low (按字节或页对齐)"]
    Q0 -- "否" --> Q1{"是否需要 DMA 专用物理连续低端内存?"}

    Q1 -- "是 (老式 ISA 设备 < 16 MiB)" --> A1["alloc_pages(GFP_DMA, order) 或 kmalloc(size, GFP_DMA)"]
    Q1 -- "否" --> Q2{"是否要求物理地址连续?"}

    Q2 -- "否 (大块内存且容忍缺页/TLB开销)" --> Q2A{"能否睡眠?"}
    Q2A -- "是 (进程上下文)" --> A2["vmalloc() (虚拟连续, 物理离散, 经内核页表映射)"]
    Q2A -- "否 (中断/原子上下文)" --> A2B["严禁使用 vmalloc (改用预分配或拆分为小块 kmalloc)"]

    Q2 -- "是" --> Q3{"单次请求是否小于 1 页 (4 KiB) 或为高频同类结构体?"}
    Q3 -- "高频同类小对象" --> A3["kmem_cache_alloc() (专用 Slab 缓存, 零内部碎片)"]
    Q3 -- "通用小块 (32 B ~ 128 KiB)" --> A4["kmalloc() / kzalloc() (通用 Slab 缓存)"]
    Q3 -- "整页或多页 (2^order 页)" --> Q4{"页帧是否来自 ZONE_HIGHMEM (高端内存)?"}

    Q4 -- "否 (低端直接映射区)" --> A5["__get_free_pages() / alloc_pages() (直接线性偏移访问)"]
    Q4 -- "是 (无固定线性虚拟地址)" --> Q5{"映射期间能否睡眠?"}
    Q5 -- "是 (可长期持有)" --> A6["kmap() / kunmap() (PKMAP 永久映射区, 槽位满则阻塞)"]
    Q5 -- "否 (中断/原子上下文)" --> A7["kmap_atomic() / kunmap_atomic() (FIXMAP 每 CPU 临时槽位)"]
```

---

## 二、核心分配器全景对比表（Master Allocator Matrix）

| 分配器 / 核心 API | 分配粒度 | 物理连续性 | 虚拟连续性 | 最大单次容量 (`IA-32 v2.6.24`) | 内存域来源 | 页表 / TLB 开销 | DMA 安全 | 典型使用场景 |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| **`bootmem`** (`alloc_bootmem*`) | 字节 / 页对齐 | **连续** | **连续** | 受低端内存上限约束 | `ZONE_NORMAL` / `ZONE_DMA` | 极低（直接线性映射） | 是（`*_low`） | 启动早期分配 `mem_map`、页表、内核静态表 |
| **伙伴系统** (`alloc_pages` / `__get_free_pages`) | `2^order` 页（4 KiB 起步） | **连续** | **连续**（低端页） | `2^(MAX_ORDER-1)` 页 = **4 MiB**（`MAX_ORDER=11`） | 全部 Zone（由 GFP 决定） | 极低（低端页无须改页表） | 是（低端 / `GFP_DMA`） | 大页块、进程内核栈、Slab 后端页框供给、DMA 缓冲 |
| **Slab / `kmalloc`** (`kmem_cache_alloc` / `kmalloc`) | 字节级（`kmalloc` 为 32 B ~ 128 KiB 几何档位） | **连续** | **连续** | `kmalloc` 经典上限 **128 KiB**（`131072` B，SLAB 配置） | `ZONE_NORMAL` / `ZONE_DMA`（不可直接用 `HIGHMEM`） | 极低（复用直接映射 + 缓存着色） | **是** | 绝大多数内核结构体（`task_struct`、`inode`、`sk_buff`）、驱动小缓冲 |
| **`vmalloc`** (`vmalloc` / `vfree`) | 整页（4 KiB 倍数） | **不连续** | **连续** | 受 `VMALLOC` 虚拟区剩余空间限制（IA-32 约百 MiB 级） | 优先 `ZONE_HIGHMEM`（回退 `NORMAL`） | **高**（需动态建 PTE + 刷 TLB） | **否**（除非做 scatter-gather） | 加载 `.ko` 内核模块、大块软件缓冲区（可睡眠、对性能不敏感） |
| **永久高端映射** (`kmap` / `kunmap`) | 单页（4 KiB） | 单页天然连续 | 单页连续 | 单次 1 页（全局 `LAST_PKMAP=1024` 槽位） | `ZONE_HIGHMEM`（低端页直接返回线性地址） | 中（改 `pkmap_page_table` + 需持锁/全局刷 TLB） | 否（仅 CPU 访问） | 进程上下文中长期访问高端页（如页缓存读写），**可能睡眠** |
| **临时高端映射** (`kmap_atomic` / `kunmap_atomic`) | 单页（4 KiB） | 单页天然连续 | 单页连续 | 单次 1 页（每 CPU `KM_TYPE_NR` 固定槽位） | `ZONE_HIGHMEM`（低端页零开销返回） | 低（仅刷本地单页 TLB `invlpg`，无锁） | 否（仅 CPU 访问） | 中断/原子上下文短时拷贝高端页，**禁抢占、严禁睡眠** |

> [!TIP]
> **工程选型铁律**：在内核态申请小块或中等大小内存时，**默认首选 `kmalloc()` / 专用 `kmem_cache_alloc()`**；只有当大块连续物理页分配极易因外部碎片失败、且调用者处于进程上下文不需要硬件 DMA 时，才退而使用 `vmalloc()`。

---

## 三、GFP 分配掩码速查（`include/linux/gfp.h`）

源码参考：[include/linux/gfp.h (`v2.6.24`)](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/gfp.h)。GFP（Get Free Page）掩码由**内存域修饰符（低位）**与**行为修饰符（高位）**按位组合而成。

### 3.1 核心行为修饰符（Action Modifiers）

| 标志位 | 十六进制值 | 精确语义 | 关键注意事项 |
| :--- | :--- | :--- | :--- |
| **`__GFP_WAIT`** | `0x10u` | 允许分配器阻塞、睡眠与重新调度 | 中断/自旋锁内**严禁**置位，否则触发 `scheduling while atomic` |
| **`__GFP_HIGH`** | `0x20u` | 标记高优先级请求，允许动用内核紧急预留页池（watermark 放宽） | **与 `__GFP_HIGHMEM` 毫无关系**，切勿混淆 |
| **`__GFP_IO`** | `0x40u` | 允许在回收内存时发起物理块设备 I/O（如页换出写盘） | 块设备/存储 I/O 路径中必须清除，防止递归死锁 |
| **`__GFP_FS`** | `0x80u` | 允许在回收内存时向下调用 VFS / 文件系统层操作 | 文件系统自身路径中必须清除，防止递归重入同一锁 |
| **`__GFP_NOFAIL`** | `0x800u` | 分配失败时无限重试直至成功，绝不返回 `NULL` | 极易拖垮系统，内核中仅用于极少数无法回滚的关键路径 |
| **`__GFP_ZERO`** | `0x8000u` | 分配成功后将整页/对象清零（类似 `kzalloc()` 语义） | 避免泄漏旧内核数据到用户态或未初始化指针 |

### 3.2 内存域与反碎片修饰符（Zone & Mobility Modifiers）

| 标志位 | 作用与 `gfp_zone()` 扫描顺序（高 → 低回退） | 说明 |
| :--- | :--- | :--- |
| **无域修饰符** | `ZONE_NORMAL` → `ZONE_DMA` | 内核默认路径，不碰 `ZONE_HIGHMEM` |
| **`__GFP_DMA`** (`0x01u`) | 仅 `ZONE_DMA`（IA-32 最低 16 MiB） | 即使同时置 `__GFP_HIGHMEM` 也仍只扫 `ZONE_DMA` |
| **`__GFP_DMA32`** (`0x04u`) | `ZONE_DMA32` → `ZONE_DMA` | 64 位架构下供 32 位 DMA 外设寻址（低 4 GiB） |
| **`__GFP_HIGHMEM`** (`0x02u`) | `ZONE_HIGHMEM` → `ZONE_NORMAL` → `ZONE_DMA` | 允许返回无线性映射的高端页（`kmalloc` **不可用**） |
| **`__GFP_RECLAIMABLE`** (`0x80000u`) | 归入伙伴系统 `MIGRATE_RECLAIMABLE` 迁移分组 | 反碎片标记，供可回收 Slab（如 `dentry`/`inode` 缓存）使用 |
| **`__GFP_MOVABLE`** (`0x100000u`) | 归入 `MIGRATE_MOVABLE`；与 `__GFP_HIGHMEM` 同用则优先 `ZONE_MOVABLE` | 供用户态匿名页/页缓存使用，允许内核迁移以消除外部碎片 |

### 3.3 常用预定义组合掩码（Presets）——何时必须使用哪一个？

| 预定义宏 | `v2.6.24` 展开定义 | 可睡眠 | 必须使用的典型场景 |
| :--- | :--- | :---: | :--- |
| **`GFP_KERNEL`** | `__GFP_WAIT \| __GFP_IO \| __GFP_FS` | **是** | 进程上下文常规内核分配（未持自旋锁）；最常用默认标志 |
| **`GFP_ATOMIC`** | `__GFP_HIGH` | **否** | **硬中断、软中断、Tasklet、持有自旋锁/RCU 读锁**等一切原子上下文 |
| **`GFP_NOIO`** | `__GFP_WAIT` | **是** | **块设备驱动、I/O 调度层、交换设备路径**——可睡眠但严禁再触发磁盘 I/O |
| **`GFP_NOFS`** | `__GFP_WAIT \| __GFP_IO` | **是** | **文件系统（Ext2/Ext3/VFS）内部路径**——允许块 I/O，严禁回调文件系统导致自锁 |
| **`GFP_HIGHUSER_MOVABLE`** | `__GFP_WAIT \| __GFP_IO \| __GFP_FS \| __GFP_HARDWALL \| __GFP_HIGHMEM \| __GFP_MOVABLE` | **是** | **用户空间进程页分配首选**（匿名页、页缓存）：既可利用高端内存，又支持页迁移反碎片 |

> [!WARNING]
> **死锁高发区**：在文件系统 `writepage()` 路径里误用 `GFP_KERNEL`，内存紧缺时直接回收会再次回调文件系统 `shrink_dcache` / `writepage`，立即在同一把 `i_mutex` 或日志锁上触发递归死锁；此类路径**必须**降级为 `GFP_NOFS`（块设备层降级为 `GFP_NOIO`）。

---

## 四、32 位 IA-32 4 GiB 虚拟地址空间布局速查

在经典 32 位 IA-32（3:1 划分，`PAGE_OFFSET = 0xC0000000`）下，内核仅有 1 GiB 虚拟地址空间；为了给 `vmalloc`、永久映射与固定映射腾出最后 **128 MiB** 窗口，低端直接映射上限被锁定在 **896 MiB**（`high_memory`）：

```text
0xFFFFFFFF  +------------------------------------------------------+  4 GiB
            |  FIXMAP 固定映射区 (FIXADDR_START ~ 0xFFFFF000)       |  <- kmap_atomic() 每 CPU 临时槽位
            +------------------------------------------------------+     (FIX_KMAP_BEGIN ~ FIX_KMAP_END)
            |  PKMAP 永久高端映射区 (PKMAP_BASE, LAST_PKMAP=1024)   |  <- 4 MiB, kmap() 使用 (满则睡眠)
            +------------------------------------------------------+
            |  2 页隔离保护带 (2 * PAGE_SIZE = 8 KiB)               |
            +------------------------------------------------------+  VMALLOC_END
            |  vmalloc 非连续映射区 (VMALLOC_START ~ VMALLOC_END)   |  <- vmalloc() / ioremap() 动态页表区
            +------------------------------------------------------+  VMALLOC_START
            |  8 MiB 越界隔离保护带 (VMALLOC_OFFSET = 8 MiB)        |  <- 捕获直接映射区尾部越界访问
0xF8000000  +======================================================+  high_memory (最大 3G + 896 MiB)
            |  Lowmem 直接线性映射区 (最大 896 MiB)                  |  <- ZONE_DMA (0~16M) + ZONE_NORMAL
            |  虚拟地址 = 物理地址 + PAGE_OFFSET (__va / __pa)       |     bootmem / Buddy低端 / Slab(kmalloc)
0xC0000000  +======================================================+  PAGE_OFFSET (3 GiB 内核/用户分界线)
            |                                                      |
            |  User Space 用户进程虚拟地址空间 (0 ~ 3 GiB)           |  <- 代码段 / 数据段 / 堆(brk) / mmap / 栈
            |  每个进程独立一套页表 (mm_struct->pgd, CR3 切换)       |     物理页可自由来自 ZONE_HIGHMEM
0x00000000  +------------------------------------------------------+  0 GiB
```

| 区域 | 虚拟地址范围（典型满配） | 地址转换方式 | 关键边界宏（`include/asm-x86/pgtable_32.h`） |
| :--- | :--- | :--- | :--- |
| **用户空间** | `0x00000000` ~ `0xBFFFFFFF`（3 GiB） | 进程独立页表（`mm_struct->pgd`） | `TASK_SIZE = PAGE_OFFSET` |
| **低端直接映射** | `0xC0000000` ~ `high_memory`（≤ 896 MiB） | 常数线性平移 `__pa(x) = x - PAGE_OFFSET` | `PAGE_OFFSET`、`high_memory` |
| **8 MiB 保护带** | `high_memory` ~ `VMALLOC_START`（≥ 8 MiB） | 刻意留空不建页表，触发缺页抓越界 | `VMALLOC_OFFSET (8*1024*1024)` |
| **`vmalloc` 区** | `VMALLOC_START` ~ `VMALLOC_END` | 动态分配内核 PTE，物理页可离散 | `VMALLOC_START`、`VMALLOC_END` |
| **PKMAP 永久映射** | `PKMAP_BASE` 起 4 MiB（1024 槽位） | `pkmap_page_table` + `pkmap_count[]` | `PKMAP_BASE`、`LAST_PKMAP (1024)` |
| **FIXMAP 固定映射** | `FIXADDR_START` ~ `0xFFFFF000` | 编译期枚举索引，运行时绑定任意物理页 | `FIXADDR_START`、`__FIXADDR_TOP` |

---

## 五、关联正课直达

- **第 3 章：物理内存管理**
  - [03-1 [硬件特写] x86 分段、多级分页与 3G/1G 地址空间划分](../docs/ch03-memory-management/03-1-x86-paging-and-address-split.md)
  - [03-2 物理内存的组织层级：Node (`pg_data_t`) → Zone → Page](../docs/ch03-memory-management/03-2-node-zone-and-page.md)
  - [03-3 伙伴系统（Buddy System）与反碎片设计](../docs/ch03-memory-management/03-3-buddy-system-and-antifrag.md)
  - [03-4 不连续物理页映射：`vmalloc` 与高端内存永久/临时映射](../docs/ch03-memory-management/03-4-vmalloc-and-highmem-mapping.md)
  - [03-5 Slab 分配器：内核小对象的“预制件工厂”与缓存着色](../docs/ch03-memory-management/03-5-slab-allocator.md)
- **第 4 章：进程虚拟内存**
  - [04-1 进程虚拟地址空间：`mm_struct` 与虚拟内存区域 `vm_area_struct`](../docs/ch04-virtual-memory/04-1-mm-struct-and-vma.md)
  - [04-2 内存映射 `mmap`、堆管理 `brk` 与反向映射（rmap）](../docs/ch04-virtual-memory/04-2-mmap-brk-and-rmap.md)
  - [04-3 缺页异常处理（Page Fault）全景决策树](../docs/ch04-virtual-memory/04-3-page-fault-handler.md)

> 🗂️ **速查导航**：[返回总目录](../README.md) | [01 核心数据结构](./01-core-data-structures.md) | [02 锁与执行上下文](./02-locking-and-context.md) | [04 本机观测速查](./04-proc-sys-observability.md)

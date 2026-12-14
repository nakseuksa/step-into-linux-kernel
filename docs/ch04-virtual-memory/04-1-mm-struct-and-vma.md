> 📚 **课程导航**：[上一课：03-5 Slab 分配器](../ch03-memory-management/03-5-slab-allocator.md) | [返回总目录](../../README.md) | [下一课：04-2 mmap、堆管理与反向映射](./04-2-mmap-brk-and-rmap.md)

# 04-1 进程虚拟地址空间：mm_struct 与虚拟内存区域 vm_area_struct

> **预计阅读时间**：25 分钟 | **内核版本基准**：`Linux 2.6.24`（硬件页表与引用计数补漏对照 `2.6.11`）
> **核心关键词**：`mm_struct`、`vm_area_struct` (VMA)、按需调页、红黑树 `mm_rb`、`mmap_cache`、`find_vma()`、`vma_merge()`、`split_vma()`

---

## 一、核心矛盾与设计取舍（Why Before How）

在 32 位 IA-32 架构下，Linux 按 3:1 划分 4 GiB 线性地址空间：每个用户进程都独占从 `0x00000000` 到 `0xBFFFFFFF`（`TASK_SIZE`）的 **3 GiB 虚拟地址空间**，高 1 GiB 留给内核共享。如果系统同时运行着 200 个进程，它们的虚拟地址总和高达 600 GiB，而物理内存可能只有 1 GiB。

面对这种“虚拟承诺远大于物理现实”的局面，内核在设计进程地址空间时必须直面四个核心工程矛盾：

### 矛盾 1：为什么内核只敢给进程“开空头支票”？

- **朴素方案（预先全量分配）**：进程调用 `execve()` 加载一个 100 MiB 的可执行文件，或 `mmap()` 映射一个 500 MiB 的日志时，内核立刻分配对应的全部物理页帧并填满页表。
- **致命缺陷**：绝大多数程序在一次运行中只触及代码段和映射文件的一小部分（例如文本编辑器打开大文件，用户只看最后几页）。预分配会瞬间耗尽物理内存，且让 `fork()`/`execve()` 启动慢如蜗牛。
- **Linux 2.6 的取舍（VMA 契约 + 按需调页）**：内核绝不在映射时立刻分配物理页，而是只创建一个极轻量的描述符 **`struct vm_area_struct`（VMA，虚拟内存区域）**，记下“进程合法拥有 `[vm_start, vm_end)` 这段虚拟区间、权限是什么、背后对应哪个文件或匿名内存”。这张“空头支票”直到 CPU 真正访问该地址并触发**缺页异常（Page Fault）**时，内核才核对 VMA 合法性并现场兑现物理页帧。

### 矛盾 2：经典布局为什么在 32 位下把堆“卡死”在 1 GiB？

- **朴素方案（经典布局）**：在早期布局中，代码段从 `0x08048000`（约 128 MiB，低端留空捕获 `NULL` 指针解引用）向上生长，紧接着数据段与堆（向上增长）；内存映射区 `mmap` 固定从 `TASK_UNMAPPED_BASE`（`TASK_SIZE / 3 = 0x40000000`，即 1 GiB 处）向上增长；用户栈从 `0xC0000000` 向下增长。
- **致命缺陷**：`mmap` 区横亘在 1 GiB 正中央，导致堆最多只能增长不到 900 MiB 就会撞上 `mmap` 区，即便上方还有近 2 GiB 空洞也无法利用。
- **Linux 2.6.7+ 的取舍（自顶向下 `mmap` 布局）**：只要进程的栈大小受限于 `RLIMIT_STACK`（非 `RLIM_INFINITY`），内核通过 `arch_pick_mmap_layout()` 将 `mmap_base` 紧贴在栈的最大下界下方（外加至少 128 MiB 的安全隙 `MIN_GAP` 与随机化偏移 `PF_RANDOMIZE`），让 **`mmap` 区自顶向下生长**。这样堆向上、mmap 向下，两者相向而行，动态共享全部剩余的近 2.7 GiB 空间。

### 矛盾 3：VMA 为什么既要挂链表、又要建红黑树，还要加单槽缓存？

一个进程的所有 VMA 互不重叠，内核对 VMA 有两类截然不同的高频操作：

| 操作场景 | 典型调用方 | 单链表 `mm->mmap` | 红黑树 `mm->mm_rb` | 单槽缓存 `mm->mmap_cache` |
| :--- | :--- | :---: | :---: | :---: |
| **按地址精准定位** | 每次缺页异常 `find_vma()` | $O(N)$，上千 VMA 时崩溃 | **$O(\log N)$**，高效稳定 | **$O(1)$**，命中率约 **35%** |
| **按地址升序全量遍历** | `fork()` 复制、`exit()` 释放、读 `/proc/pid/maps` | **$O(N)$**，顺着 `vm_next` 极快 | 需中序遍历与回溯，缓存不友好 | 不适用 |
| **插入/删除节点** | `mmap()` / `munmap()` / `brk()` | 需先定位前驱 | $O(\log N)$ 找到前驱后直接 $O(1)$ 链入链表 | 失效时清空或更新 |

- **Linux 2.6 的取舍**：**同一份 `vm_area_struct` 实例同时挂入三套索引**——用 `vm_next` 串成按地址升序的**单向链表**（表头 `mm->mmap`），用 `vm_rb` 挂进**红黑树**（树根 `mm->mm_rb`），再由 `mm->mmap_cache` 缓存最近一次 `find_vma()` 的结果。插入新区域时先查红黑树拿到前驱指针 `prev`，从而无需遍历链表即可同时完成链表与红黑树的 $O(\log N)$ 插入。

### 矛盾 4：频繁 `mmap`/`munmap`/`mprotect` 如何避免 VMA 碎片爆炸？

- **朴素方案**：每次分配都新建一个 VMA，释放时只把页表清空但不整理区间。
- **致命缺陷**：进程很快会触及单进程 VMA 数量上限（`max_map_count` 默认 65536），同时大量碎片 VMA 会浪费 Slab 内存并加深红黑树高度。
- **Linux 2.6 的取舍（相邻合并 + 精确分裂）**：新增区域时通过 **`vma_merge()`** 检查左右邻居——只要地址紧邻、访问标志 `vm_flags` 相同、映射同一文件且文件页偏移连续（或同属兼容的匿名映射），就直接扩充现有 VMA 而不分配新结构；若 `munmap()` 或 `mprotect()` 落在某 VMA 中段，则通过 **`split_vma()`** 将其一分为二或一分为三，保持数据结构最小化。

---

## 二、全景可视化图解（Mermaid Visual Map）

### 图 1：IA-32 经典布局 vs. 2.6.7+ 自顶向下布局与 `mm_struct` 地址锚点

```mermaid
flowchart LR
  subgraph Classic["经典布局 (Legacy / 栈无限制时)"]
    direction TB
    C5["0xC0000000 TASK_SIZE (内核空间起止分界)"]
    C4["用户栈 Stack (从 STACK_TOP 向下增长)"]
    C3["mmap 映射区 (从 0x40000000 向上增长)"]
    C2["堆 Heap (start_brk 到 brk 向上增长, 受限于 1GiB)"]
    C1["Text 与 Data/BSS (起自 0x08048000)"]
    C0["0x00000000 (约 128MiB 保留空洞捕获 NULL)"]
    C5 --> C4 --> C3 --> C2 --> C1 --> C0
  end

  subgraph Flex["2.6.7+ 默认布局 (Top-Down mmap)"]
    direction TB
    F6["0xC0000000 TASK_SIZE (arg_start/env_end 在栈顶)"]
    F5["用户栈 Stack (受 RLIMIT_STACK 约束 + 随机偏移)"]
    F4["安全隙 GAP (至少 MIN_GAP=128MiB + 随机化)"]
    F3["mmap 映射区 (从 mm.mmap_base 向下增长)"]
    F2["巨大共享空闲区 (堆与 mmap 相向扩展)"]
    F1["堆 Heap (start_brk 到 brk 向上增长)"]
    F0["Text (start_code..end_code) & Data (start_data..end_data)"]
    F6 --> F5 --> F4 --> F3 --> F2 --> F1 --> F0
  end

  Classic -.->|"arch_pick_mmap_layout() 按需选择"| Flex
```

### 图 2：`mm_struct` 与 VMA 的“单链表 + 红黑树 + 单槽缓存”双索引拓扑

```mermaid
flowchart LR
  TS["struct task_struct (mm / active_mm)"] --> MM["struct mm_struct (pgd, map_count, mmap_sem)"]

  MM -->|"mm.mmap (升序单链表头)"| V1["VMA 1: Text [0x08048000, 0x08049000)"]
  V1 -->|"vm_next"| V2["VMA 2: Data [0x08049000, 0x0804a000)"]
  V2 -->|"vm_next"| V3["VMA 3: Heap [0x09100000, 0x09121000)"]
  V3 -->|"vm_next"| V4["VMA 4: libc [0xb7e00000, 0xb7f40000)"]

  MM -->|"mm.mmap_cache (O(1) 热点缓存)"| V3

  MM -->|"mm.mm_rb (红黑树根)"| RB2["RB Root: VMA 2 (vm_rb)"]
  RB2 -->|"rb_left"| RB1["RB Left: VMA 1 (vm_rb)"]
  RB2 -->|"rb_right"| RB3["RB Right: VMA 3 (vm_rb)"]
  RB3 -->|"rb_right"| RB4["RB Right: VMA 4 (vm_rb)"]

  V4 -->|"vm_file.f_mapping"| AS["struct address_space (i_mmap 优先查找树)"]
```

### 图 3：`find_vma()` 单槽缓存与红黑树查找决策流

```mermaid
flowchart TD
  S["调用 find_vma(mm, addr)"] --> C1{"命中 mm.mmap_cache? (addr 落在 [vm_start, vm_end) 内)"}
  C1 -->|"是 (约 35% 命中)"| R1["O(1) 直接返回 cached VMA"]
  C1 -->|"否"| R2["初始化 vma = NULL, rb_node = mm.mm_rb.rb_node"]
  R2 --> CHK{"rb_node != NULL ?"}
  CHK -->|"否 (遍历结束)"| UPD["若候选 vma 非空则更新 mm.mmap_cache 并返回 (否则返回 NULL)"]
  CHK -->|"是"| C2{"vma_tmp.vm_end 大于 addr ?"}
  C2 -->|"是: 记 vma = vma_tmp 为右侧候选"| C3{"vma_tmp.vm_start 小于等于 addr ?"}
  C3 -->|"是: 精确落入区间"| HIT["break 退出循环"]
  C3 -->|"否: 目标在左侧或空洞中"| LEFT["rb_node = rb_node.rb_left"]
  C2 -->|"否: 整个区间在 addr 左侧"| RIGHT["rb_node = rb_node.rb_right"]
  LEFT --> CHK
  RIGHT --> CHK
  HIT --> UPD
```

---

## 三、核心数据结构与源码切片精讲（Curated Code Tour）

### 切片 1：进程内存描述符 `mm_struct` 与虚存区 `vm_area_struct`

源码位置：[`include/linux/mm_types.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/mm_types.h)（Linux `v2.6.24`，已删去架构与调试宏噪声）

```c
/* include/linux/mm_types.h (Linux 2.6.24) */
struct vm_area_struct {
    struct mm_struct * vm_mm;       /* 反向指针：所属的地址空间 mm_struct */
    unsigned long vm_start;         /* 本区域起始虚拟地址（包含） */
    unsigned long vm_end;           /* 本区域结束后的第一个字节地址（不包含） */

    struct vm_area_struct *vm_next; /* 按地址升序排列的单链表指针 */
    pgprot_t vm_page_prot;          /* 硬件页表项保护位初值（由 vm_flags 推导） */
    unsigned long vm_flags;         /* 逻辑标志：VM_READ/WRITE/EXEC/SHARED/GROWSDOWN 等 */

    struct rb_node vm_rb;           /* 挂入 mm->mm_rb 红黑树的节点 */

    union {                         /* 挂入文件 address_space->i_mmap 优先查找树 */
        struct {
            struct list_head list;
            void *parent;           /* 与 prio_tree_node.parent 复用偏移 */
            struct vm_area_struct *head;
        } vm_set;
        struct raw_prio_tree_node prio_tree_node;
    } shared;

    struct list_head anon_vma_node; /* 挂入匿名页反向映射链表 */
    struct anon_vma *anon_vma;      /* 指向匿名反向映射头结构 */

    struct vm_operations_struct * vm_ops; /* open / close / fault 等虚函数表 */
    unsigned long vm_pgoff;         /* 文件内偏移量（单位是 PAGE_SIZE，非字节） */
    struct file * vm_file;          /* 映射的文件对象（匿名映射时为 NULL） */
    void * vm_private_data;         /* 驱动或共享内存私有数据 */
};

struct mm_struct {
    struct vm_area_struct * mmap;       /* VMA 升序单链表表头 */
    struct rb_root mm_rb;               /* VMA 红黑树树根 */
    struct vm_area_struct * mmap_cache; /* 上一次 find_vma() 命中的 VMA */
    unsigned long (*get_unmapped_area)(struct file *filp, unsigned long addr,
                    unsigned long len, unsigned long pgoff, unsigned long flags);
    unsigned long mmap_base;            /* mmap 映射区基址（布局决定方向） */
    unsigned long task_size;            /* 用户虚拟地址空间长度（兼容 32/64 位） */
    unsigned long cached_hole_size;     /* free_area_cache 之前最大的空洞尺寸 */
    unsigned long free_area_cache;      /* 查找空闲虚拟区间的起始缓存地址 */
    pgd_t * pgd;                        /* 进程专属页全局目录 PGD */
    atomic_t mm_users;                  /* 共享该地址空间的用户进程/线程数 */
    atomic_t mm_count;                  /* 内存描述符主引用计数（含内核线程借用） */
    int map_count;                      /* 当前 VMA 总数（上限默认 65536） */
    struct rw_semaphore mmap_sem;       /* 保护 VMA 结构的读写信号量 */
    spinlock_t page_table_lock;         /* 保护页表与部分统计的自旋锁 */
    struct list_head mmlist;            /* 串起全局所有 mm_struct 的双向链表 */
    unsigned long start_code, end_code, start_data, end_data;
    unsigned long start_brk, brk, start_stack;
    unsigned long arg_start, arg_end, env_start, env_end;
};
```

#### 关键字段拆解

| 结构体与字段 | 核心作用与工程细节 |
| :--- | :--- |
| `mm_users` vs `mm_count` | **双层引用计数精妙设计**：假设 2 个线程共享同一地址空间，则 `mm_users = 2`、`mm_count = 1`（所有用户态共享者合算为 `mm_count` 的 1 份）。当内核线程调度上 CPU 时，它没有自己的 `mm`（`task->mm == NULL`），为避免无谓刷新 TLB，它会把前一个进程的 `active_mm` 借来用并递增 `mm_count`。即使 2 个用户线程全退出（`mm_users` 归 0，触发释放所有 VMA 与页表），只要内核线程还在借用（`mm_count > 0`），`mm_struct` 本身就不会被释放，直到 `mmdrop()` 将 `mm_count` 减为 0。 |
| `vm_start` / `vm_end` | 左闭右开区间 `[vm_start, vm_end)`，长度必为 `PAGE_SIZE`（4096 字节）整数倍，保证一个 VMA 刚好覆盖整数个页。 |
| `vm_flags` vs `vm_page_prot` | `vm_flags` 是内核软件语义（如 `VM_READ`、`VM_WRITE`、`VM_SHARED`、`VM_GROWSDOWN`）；`vm_page_prot` 是映射到硬件页表项的保护位初值（通过 `protection_map[16]` 转换）。例如私有可写映射（`MAP_PRIVATE`）为了支持写时复制（COW），即便 `vm_flags` 含 `VM_WRITE`，初始硬件页表项也可能清零写位以强制触发缺页。 |
| `vm_pgoff` | 文件映射偏移量以 **`PAGE_SIZE`（页）为单位**，而非字节。在 32 位系统上 `unsigned long` 为 32 位，按页计量可将可映射文件偏移上限从 4 GiB 拓展到 16 TiB。 |
| `vm_ops->fault` | 虚函数表 `struct vm_operations_struct` 中最核心的方法（2.6.23+ 用 `fault` 逐步替代旧版 `nopage`），缺页异常时由内核回调它从磁盘文件或后备存储载入数据页。 |

---

### 切片 2：核心查找引擎 `find_vma()` 与重叠检测 `find_vma_intersection()`

源码位置：[`mm/mmap.c`](https://elixir.bootlin.com/linux/v2.6.24/source/mm/mmap.c) 与 [`include/linux/mm.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/mm.h)（Linux `v2.6.24`）

```c
/* mm/mmap.c (Linux 2.6.24) */
struct vm_area_struct * find_vma(struct mm_struct * mm, unsigned long addr)
{
    struct vm_area_struct *vma = NULL;

    if (mm) {
        /* 1. 先查单槽缓存（实际工作负载中命中率通常约 35%） */
        vma = mm->mmap_cache;
        if (!(vma && vma->vm_end > addr && vma->vm_start <= addr)) {
            struct rb_node * rb_node;

            rb_node = mm->mm_rb.rb_node;
            vma = NULL;

            /* 2. 缓存未命中，沿红黑树 O(log N) 二分查找 */
            while (rb_node) {
                struct vm_area_struct * vma_tmp;

                vma_tmp = rb_entry(rb_node, struct vm_area_struct, vm_rb);

                if (vma_tmp->vm_end > addr) {
                    vma = vma_tmp;              /* 记录“结束地址大于 addr”的最近候选 */
                    if (vma_tmp->vm_start <= addr)
                        break;                  /* 精确命中 [vm_start, vm_end) */
                    rb_node = rb_node->rb_left; /* 可能在更左侧找到更紧的候选 */
                } else
                    rb_node = rb_node->rb_right;/* 当前 VMA 完全在 addr 左侧，向右找 */
            }
            if (vma)
                mm->mmap_cache = vma;           /* 更新热点缓存 */
        }
    }
    return vma;
}

/* include/linux/mm.h (Linux 2.6.24) */
static inline struct vm_area_struct *
find_vma_intersection(struct mm_struct * mm,
                      unsigned long start_addr, unsigned long end_addr)
{
    struct vm_area_struct * vma = find_vma(mm, start_addr);

    if (vma && end_addr <= vma->vm_start)
        vma = NULL;
    return vma;
}
```

#### 逐行精读要点

1. **极具迷惑性的返回值语义**：`find_vma(mm, addr)` 返回的是**第一个满足 `vma->vm_end > addr` 的 VMA**，它**不一定包含 `addr`**！如果 `addr` 恰好落在两个 VMA 之间的空洞里，它会返回紧挨在 `addr` 右侧的那个 VMA。
2. **为什么这么设计？** 这是一举两得的巧思：
   - 缺页异常处理程序拿到 `vma` 后，只需再判断 `if (vma->vm_start <= addr)`：成立说明地址合法（走按需调页）；不成立则检查 `vma->vm_flags & VM_GROWSDOWN`——如果右侧恰好是向下增长的用户栈，就可以直接**扩展栈 VMA**！
   - `find_vma_intersection()` 检测 `[start_addr, end_addr)` 是否与已有区间重叠时，也只需先调用 `find_vma(mm, start_addr)`，再检查 `end_addr <= vma->vm_start` 即可，若为真说明整个查询区间完全落在空洞中，无重叠。

---

### 切片 3：防碎片化的关键——`vma_merge()` 区间合并与 `insert_vm_struct()`

源码位置：[`mm/mmap.c`](https://elixir.bootlin.com/linux/v2.6.24/source/mm/mmap.c)（Linux `v2.6.24`）

```c
/* mm/mmap.c (Linux 2.6.24) - 简化核心合并分支 */
struct vm_area_struct *vma_merge(struct mm_struct *mm,
            struct vm_area_struct *prev, unsigned long addr,
            unsigned long end, unsigned long vm_flags,
            struct anon_vma *anon_vma, struct file *file,
            pgoff_t pgoff, struct mempolicy *policy)
{
    pgoff_t pglen = (end - addr) >> PAGE_SHIFT;
    struct vm_area_struct *area, *next;

    /* 特殊保护区（如设备 I/O 映射等）禁止合并 */
    if (vm_flags & VM_SPECIAL)
        return NULL;

    next = prev ? prev->vm_next : mm->mmap;
    area = next;
    if (next && next->vm_end == end)        /* 场景：mprotect 修改已有区间的后半段 */
        next = next->vm_next;

    /* 情况 A：能否与前驱 prev 合并？ */
    if (prev && prev->vm_end == addr &&
        can_vma_merge_after(prev, vm_flags, anon_vma, file, pgoff)) {
        /* 进一步检查：能否把后继 next 也一并吞并（三合一）？ */
        if (next && end == next->vm_start &&
            can_vma_merge_before(next, vm_flags, anon_vma, file, pgoff + pglen) &&
            is_mergeable_anon_vma(prev->anon_vma, next->anon_vma)) {
            vma_adjust(prev, prev->vm_start, next->vm_end, prev->vm_pgoff, NULL);
        } else {
            /* 二合一：仅向后延展 prev 的 vm_end */
            vma_adjust(prev, prev->vm_start, end, prev->vm_pgoff, NULL);
        }
        return prev;
    }

    /* 情况 B：不能与前驱合并，检查能否与后继 next 合并（向前延展 next） */
    if (next && end == next->vm_start &&
        can_vma_merge_before(next, vm_flags, anon_vma, file, pgoff + pglen)) {
        vma_adjust(next, addr, next->vm_end, next->vm_pgoff - pglen, NULL);
        return next;
    }
    return NULL; /* 左右均无法合并，调用方需分配新 vm_area_struct */
}
```

#### 合并、插入与分裂的完整闭环

- **严格的合并前提**：`can_vma_merge_after()` / `can_vma_merge_before()` 会逐项校验：虚拟地址首尾严格相接、`vm_flags` 一致、映射到同一个 `struct file`（或同为匿名映射）、且**文件内偏移量必须连续**（例如两段相邻虚拟地址分别映射同一文件的第 0 页和第 10 页，绝不能合并）。一旦满足，就由 `vma_adjust()` 同步更新红黑树、链表、优先查找树并释放多余的 `vm_area_struct`。
- **无法合并时的插入（`insert_vm_struct()`）**：先调用 `find_vma_prepare()` 在红黑树中一次性查出前驱 `prev`、红黑树父节点 `rb_parent` 与插入槽位 `rb_link`，再调用 `vma_link()` 依次执行 `__vma_link_list()`（链入升序单链表）、`__vma_link_rb()`（插入并平衡红黑树）、`__anon_vma_link()`（匿名反向映射）以及 `__vma_link_file()`（链入文件 `i_mmap` 优先查找树）。
- **中间挖洞时的分裂（`split_vma()`）**：当 `munmap()` 或 `mprotect()` 切开某个现有 VMA 时，内核从 `vm_area_cachep`（Slab 高速缓存）分配一个新 `vm_area_struct`，按 `new_below` 标志将原区间拆为 `[vm_start, addr)` 与 `[addr, vm_end)` 两段，同步修正 `vm_pgoff` 并调整链表与红黑树。

---

## 四、本机终端小观察（Zero-Setup Hands-on Peek）

我们在仓库中准备了可直接编译运行的教学实验 [`examples/ch04/vma_and_pagefault.c`](../../examples/ch04/vma_and_pagefault.c)，它将读取 `/proc/self/maps`（内核正是遍历 `mm->mmap` 升序单链表来输出它的！），并打印出代码段、数据段、BSS 段、堆、`mmap` 区与用户栈的真实地址锚点，同时验证“内核只建 VMA、不立刻分配物理页”的空头支票机制。

### 1. 编译并运行实验程序

```bash
# 在仓库根目录编译并运行全部测试，或单独运行本课实验
make -C examples
./examples/bin/vma_and_pagefault
```

代表性输出（64 位 Linux 实测）：

```text
=== 1. /proc/self/maps 前 12 条 VMA 节选 ===
  00400000-00401000 r--p 00000000 00:38 1217271  .../examples/bin/vma_and_pagefault
  00401000-00402000 r-xp 00001000 00:38 1217271  .../examples/bin/vma_and_pagefault
  00402000-00403000 r--p 00002000 00:38 1217271  .../examples/bin/vma_and_pagefault
  00403000-00404000 r--p 00002000 00:38 1217271  .../examples/bin/vma_and_pagefault
  00404000-00405000 rw-p 00003000 00:38 1217271  .../examples/bin/vma_and_pagefault
  3668a000-366ab000 rw-p 00000000 00:00 0        [heap]
  7f8543c00000-7f8543c28000 r--p 00000000 00:2a 828465 /usr/lib64/libc.so.6
  7f8543c28000-7f8543dab000 r-xp 00028000 00:2a 828465 /usr/lib64/libc.so.6
  ...

=== 2. 进程虚拟地址空间各区域锚点 ===
  代码段 (main)       : 0x401140
  数据段 (g_data_var) : 0x404070
  BSS 段 (g_bss_var)  : 0x40408c
  用户栈 (stack_var)  : 0x7ffc9db50cac

=== 3. 验证按需调页 (Demand Paging / Minor Page Fault) ===
  mmap 匿名映射首地址 : 0x7f8542c00000 (大小 16 MiB, 4096 页)
  仅调用 mmap() 产生缺页次数  : 0 (内核只建 VMA，几乎不分配物理页)
  逐页写入 4096 页后新增缺页 : 8 次
[PASS] VMA 布局与按需调页缺页观测验证通过！
```

对照每一条输出与 `mm_struct` / `vm_area_struct` 字段：
- `00401000-00402000 r-xp` 对应可执行代码段（`VM_READ | VM_EXEC`），`main` 地址 `0x401140` 恰好落在其中。
- `00404000-00405000 rw-p` 对应可读写私有数据段（`VM_READ | VM_WRITE`，`p` 代表私有非共享），`g_data_var` 与 `g_bss_var` 均在其中。
- `3668a000-366ab000` 为 `[heap]`（`start_brk` 到 `brk`），`0x7f8542c00000` 是 `mmap` 区（靠近共享库 `libc.so.6`），`0x7ffc9db50cac` 是顶部用户栈。
- 调用 `mmap()` 申请 16 MiB 时新增缺页为 **0 次**，直接印证了“只建 VMA、不分配物理页”。

### 2. 查看单进程 VMA 上限与地址空间随机化开关

```bash
cat /proc/sys/vm/max_map_count
cat /proc/sys/kernel/randomize_va_space
```

典型输出：`65530`（或 `65536`）与 `2`（启用栈、mmap 与堆的完整 ASLR 随机化，对应 `PF_RANDOMIZE`）。

> [!NOTE]
> 在现代 64 位 Linux 上观察本实验时有两个小差异：一是 64 位用户虚拟空间高达 128 TiB（`0x0000000000400000` 起步，栈顶在 `0x7fff...`），且 ELF 往往以 PIE 方式随机化加载；二是由于现代内核默认启用透明大页（THP），16 MiB 连续写入可能被打包成 8 个 2 MiB 大页，因而只触发 8 次次缺页（在未启用 THP 的 Linux 2.6 上则为约 4096 次 4 KiB 缺页）。

---

## 五、双书伴读导航（Dual-Book Reading Guide）

- **主干必读**：《深入 Linux 内核架构》第 4 章“进程虚拟内存”
  - **4.1 简介** & **4.2 进程虚拟地址空间（4.2.1 ~ 4.2.2）**：重点对照**图 4-1**（经典布局）与**图 4-2**（2.6.7+ 自顶向下 mmap 布局），理解 `arch_pick_mmap_layout()` 如何在 32 位下解放堆空间。
  - **4.3 内存映射的原理**：重点看**图 4-5**，建立“后备存储器 -> VMA -> 页表 -> 物理页帧”的按需调页全景心智模型。
  - **4.4 数据结构（4.4.1 ~ 4.4.2）**：精读**图 4-6**，掌握 `mm_struct` 与 `vm_area_struct` 如何通过单链表与红黑树双重组织。
  - **4.5 对区域的操作（4.5.1 ~ 4.5.4）**：精读 `find_vma()` 源码、**图 4-10**（合并/截断/分裂示意）与**图 4-11**（`insert_vm_struct()` 调用链）。
- **初读可略过**：
  - 4.4.3 节“优先查找树”中 `raw_prio_tree_node` 与 `vm_set` 联合体共享 `parent` 字段的内存重叠技巧（先知道它用于“从文件区间反查所有映射该文件的 VMA”即可，下一课反向映射再深挖）。
  - 4.2.2 节中 AMD64 仿真 32 位程序的 `CONFIG_IA32_EMULATION` 分支，以及 4.5.4 节 `free_area_cache` 搜索回绕的边界判断细节。
- **底层补漏**：《深入理解 Linux 内核（第3版）》第 9 章“进程地址空间”
  - **“内存描述符”**与**“内核线程的内存描述符”**：补足 `mm_users` 与 `mm_count` 双引用计数的分工，以及内核线程通过 `active_mm` 借用前驱进程页表避免 TLB 刷新的精妙机制。
  - **“线性区访问权限”**：补足 `vm_flags` 逻辑权限与 80x86 硬件页表位（Read/Write、Present、NX）之间通过 `protection_map[16]` 转换的底层约束。
  - **“`split_vma()` 函数”**：补足 `munmap()`/`mprotect()` 切分单个 VMA 时的 7 步执行流程。

---

## 六、自测思考题（Checkpoints）

### 思考题 1：为什么 `find_vma(mm, addr)` 在 `addr` 不属于任何 VMA 时，不直接返回 `NULL`，而是返回右侧第一个 `vm_end > addr` 的 VMA？

<details>
<summary>💡 点击展开参考解析</summary>

这并不是设计缺陷，而是为了**复用于栈自动扩展和空洞区间检测**：

1. **支持用户栈自动向下扩展**：当进程递归较深或分配较大局部变量，访问到当前栈 VMA 下方尚未映射的地址时，触发缺页异常。缺页处理程序调用 `find_vma(mm, addr)` 会拿到紧邻 `addr` 右侧的那个 VMA（即栈 VMA）。随后检查 `vma->vm_start > addr` 且 `vma->vm_flags & VM_GROWSDOWN`，便立刻识别出这是合法的栈溢出增长需求，进而调用 `expand_stack()` 向下延展栈 VMA，而不是误杀进程（`SIGSEGV`）。
2. **简化重叠判断与插入定位**：`find_vma_intersection(mm, start, end)` 只需检查 `find_vma(mm, start)` 返回的 `vma` 是否满足 `end <= vma->vm_start`，就能 O(log N) 判定 `[start, end)` 是否与现有区间冲突。如果 `find_vma()` 在空洞处直接返回 `NULL`，上述两个核心路径都必须额外再查一次红黑树才能找到右侧邻居。

</details>

### 思考题 2：在进程 `mm_struct` 中，既然已经有了 `mm_users` 记录共享该地址空间的线程数，为什么还要多设一个 `mm_count`？

<details>
<summary>💡 点击展开参考解析</summary>

`mm_users` 与 `mm_count` 分别控制着**地址空间内容（VMA 与页表）的生命周期**与**`mm_struct` 描述符外壳本身的生命周期**：

- 当多个轻量级进程（线程）共享同一地址空间时，每个线程占一个 `mm_users` 计数，但所有用户态共享者合起来只占 `mm_count` 中的 **1 个单位**。
- 当内核线程（`task->mm == NULL`）被调度到 CPU 运行时，为了避免切换 CR3 导致昂贵的 TLB 刷新，它会通过 `active_mm` **临时借用**上一个普通进程的 `mm_struct`，此时只递增 `mm_count`（不增加 `mm_users`）。
- 如果此时那几个用户线程全部退出，`mmput()` 将 `mm_users` 减至 0，内核可以**立刻回收**沉重的 VMA、用户态页表与物理页帧（只保留内核态页表映射），而不必等内核线程让出 CPU；同时因为 `mm_count` 仍大于 0，`mm_struct` 结构与 PGD 外壳不会被释放，防止正在运行的内核线程踩到悬空指针。直到内核线程被换出、`mmdrop()` 把 `mm_count` 减为 0 时，才彻底释放 `mm_struct`。

</details>

### 思考题 3：两个相邻的 VMA 都是针对同一个文件的只读共享映射（`VM_READ | VM_SHARED`），它们一定能通过 `vma_merge()` 合并成一个吗？

<details>
<summary>💡 点击展开参考解析</summary>

**不一定！** 即使虚拟地址 `[A, B)` 与 `[B, C)` 严格相连、`vm_flags` 完全相同且 `vm_file` 指向同一个打开文件，`vma_merge()` 还必须校验**文件内的页偏移量 `vm_pgoff` 是否连续**。

具体而言，若前驱 `prev` 的长度（以页计）为 `prev_pages = (prev->vm_end - prev->vm_start) >> PAGE_SHIFT`，则只有当新区域的 `pgoff == prev->vm_pgoff + prev_pages` 时，两段虚拟内存才对应文件中的连续区间，合并后用一个 `(vm_start, vm_pgoff)` 就能唯一确定区间内任意一页在文件中的位置。如果前者映射文件的第 0~3 页，后者映射同一文件的第 10~13 页，合并后将丢失第 10 页的偏移信息，因此 `can_vma_merge_after()` 会拒绝合并。

</details>

---

> 📚 **课程导航**：[上一课：03-5 Slab 分配器](../ch03-memory-management/03-5-slab-allocator.md) | [返回总目录](../../README.md) | [下一课：04-2 mmap、堆管理与反向映射](./04-2-mmap-brk-and-rmap.md)

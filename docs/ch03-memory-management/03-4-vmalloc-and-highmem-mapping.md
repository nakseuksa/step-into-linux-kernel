> 📚 **课程导航**：[上一课：03-3 伙伴系统与反碎片](./03-3-buddy-system-and-antifrag.md) | [返回总目录](../../README.md) | [下一课：03-5 Slab 分配器](./03-5-slab-allocator.md)

# 03-4 不连续物理页映射：vmalloc 与高端内存永久/临时映射

> ⏱️ **预计阅读时间**：20~25 分钟
> 🐧 **内核版本基准**：`Linux 2.6.24`（辅以 `Linux 2.6.11` 页表与硬件细节）
> 🔑 **核心关键词**：`vmalloc`、`struct vm_struct`、`vmlist`、警戒页、`ZONE_HIGHMEM`、`kmap`、`pkmap_count`、`kmap_atomic`、`FIXMAP`

---

## 一、核心矛盾与设计取舍（Why Before How）

在上一课中，伙伴系统已经能够高效地分配 `2^order` 个物理连续页框。但当内核在真实生产环境中长时间运行后，两个非常棘手的现实问题接踵而至：

### 矛盾 1：大块物理连续内存的“长期碎片噩梦”

**朴素想法（Strawman）**：既然伙伴系统支持按阶分配，当内核需要动态加载一个几 MB 大小的内核模块（`.ko`），或者音视频驱动需要一块 2 MB 的大缓冲区时，直接调用 `alloc_pages()` / `kmalloc()` 申请连续物理页框不就行了吗？

**真实世界的崩塌**：系统刚开机时这或许可行，但运行几天甚至几周后，物理内存已经被无数短命/长命对象切得支离破碎。此时即便总空闲内存还有几百 MB，伙伴系统也很难凑出连续 512 个（2 MB）物理页框，导致模块加载直接失败（`-ENOMEM`）。更糟的是，在 32 位 x86 机器上，直接线性映射区（`ZONE_NORMAL`）不到 896 MB，把宝贵的低端连续物理页拿去塞大模块，会迅速挤占核心内核结构的生存空间。

**Linux 2.6 的工程取舍——`vmalloc()`**：
既然 CPU 访问内存本来就经过 MMU 分页机制，内核大可不必强求物理页连续！`vmalloc()` 采取**以空间换成功率、以页表换连续性**的策略：
1. 在内核虚拟地址空间的 `VMALLOC_START ~ VMALLOC_END` 区间内划出一段**虚拟地址连续**的空洞（并在末尾多加 1 页无物理映射的**警戒页 Guard Page**，专门用于捕获内核越界访问）；
2. 向伙伴系统**逐页（`order = 0`）**申请物理页框，而且优先从 `ZONE_HIGHMEM`（高端内存）索取，省下宝贵的低端内存；
3. 修改内核主页表（`init_mm.pgd`），把这些物理上东拼西凑的页框拼成一段虚拟连续的区间。

> [!WARNING]
> **`vmalloc()` 的四大隐藏性能代价（为什么内核极力克制使用它）**
> 1. **逐页分配与元数据开销**：循环调用 `alloc_page()` 申请每一页，还必须用 `kmalloc()` 额外分配一个 `struct page *` 指针数组来记住这些散落页框的位置。
> 2. **修改内核页表与缺页同步**：必须加锁修改主内核页表并按需分配中间页表；在 32 位 x86 上，其他进程的页全局目录甚至不会立刻同步，要等到切入内核态首次访问时触发一次特殊的**内核态缺页异常（vmalloc fault）**，才把主内核页表项拷贝过来。
> 3. **TLB 杀手与跨核刷新**：直接映射区在 x86 上可以使用 4 MB（或 PAE 下的 2 MB）大页，1 条 TLB 表项就能覆盖几 MB；而 `vmalloc` 区域全部按 4 KB 小页映射，极易挤爆 TLB。此外，释放（`vfree`）时必须向多核广播刷出 TLB（`flush_tlb_kernel_range`），开销高昂。
> 4. **无法用于传统直接 DMA**：传统外设 DMA 控制器直接操作物理总线地址，需要物理连续缓冲区；`vmalloc` 拼出来的内存物理支离破碎，无法直接交给不支持 Scatter-Gather（分散/聚集）或没有 IOMMU 的 DMA 硬件。

### 矛盾 2：32 位 x86 下超过 896 MB 的“无名之页”

在 32 位 x86 架构中，内核虚拟地址空间只有 1 GB（`0xC0000000 ~ 0xFFFFFFFF`）。前 896 MB 用于线性直接映射物理内存（`__va()` / `__pa()` 只需一次加减），最后 128 MB 必须被复用，才能让内核访问高达 4 GB 乃至 PAE 模式下 64 GB 的 `ZONE_HIGHMEM` 高端内存页框。

高端内存页框在分配时（必须用 `alloc_pages()` 返回 `struct page *`，不能用 `__get_free_pages()`）**根本没有固定的内核虚拟地址**。内核想读写它，必须临时找一扇“虚拟地址窗口”把它映射进来。但不同执行上下文的诉求截然相反：

| 诉求维度 | 永久内核映射 `kmap()` | 临时原子映射 `kmap_atomic()` |
| :--- | :--- | :--- |
| **窗口位置与容量** | 全局共享的 `PKMAP_BASE` 区域（512 或 1024 个页表项，仅 2 MB / 4 MB） | 固定映射区 `FIX_KMAP_BEGIN ~ FIX_KMAP_END` 中**每 CPU 专属**的少量窗口 |
| **并发保护方式** | 全局自旋锁 `kmap_lock` + 散列表 `page_address_htable` | 无需全局锁，仅禁止当前 CPU 抢占（`preempt_count++`） |
| **窗口耗尽时** | 进程**主动睡眠**在 `pkmap_map_wait` 等待队列，直到别人 `kunmap` | **绝不睡眠**，直接按 `CPU号 + 映射类型` 覆写对应固定槽位 |
| **适用上下文** | 进程上下文（可长时间持有、期间允许睡眠） | 中断处理程序、软中断、短小原子临界区（**持有期间严禁睡眠**） |

---

## 二、全景可视化图解（Mermaid Visual Map）

### 图 1：32 位 x86 内核 1 GB 虚拟地址布局与三大映射机制指针拓扑

```mermaid
flowchart LR
    subgraph KVA["32位内核虚拟地址空间 (3GB ~ 4GB)"]
        direction TB
        DIRECT["PAGE_OFFSET ~ high_memory (直接线性映射, 不超过 896MB)"]
        GAP1["VMALLOC_OFFSET 安全隙 (至少 8MB 未映射)"]
        VMA_AREA["VMALLOC_START ~ VMALLOC_END (vmalloc 区域)"]
        PKMAP["PKMAP_BASE (永久内核映射: 512/1024 页)"]
        FIXMAP["FIXADDR_START ~ FIXADDR_TOP (固定映射 / 每CPU kmap_atomic)"]
        DIRECT --- GAP1 --- VMA_AREA --- PKMAP --- FIXMAP
    end

    subgraph VM_META["vmalloc 管理结构"]
        VMLIST["全局链表头 vmlist"] --> VS1["struct vm_struct (addr / size含警戒页 / nr_pages)"]
        VS1 --> VS2["next 指向下一个 vm_struct"]
        VS1 --> PARR["pages[] (struct page 指针数组)"]
    end

    subgraph PK_META["永久映射管理结构"]
        PKC["pkmap_count[LAST_PKMAP] (0=空 / 1=待刷TLB / n不小于2=在用)"]
        PHT["page_address_htable 散列表 (struct page_address_map)"]
    end

    subgraph PHYS["物理内存页框 (mem_map / ZONE_HIGHMEM)"]
        P1["物理页框 #1023 (不连续)"]
        P2["物理页框 #725 (不连续)"]
        P3["物理页框 #7311 (高端内存页)"]
        P4["物理页框 #9042 (高端内存页)"]
    end

    VMA_AREA -.->|"内核页表连续映射"| VS1
    PARR --> P1
    PARR --> P2
    PARR --> P3
    PKMAP -.->|"pkmap_page_table"| PKC
    PHT -.->|"page 到 virtual 查找"| P3
    FIXMAP -.->|"kmap_pte - idx (每CPU专用槽位)"| P4
```

### 图 2：`kmap()`（可睡眠）与 `kmap_atomic()`（中断安全）执行路径对比

```mermaid
flowchart TD
    START["内核拿到高端内存 struct page *"] --> CHOICE{"是否处于中断/原子上下文?"}

    CHOICE -->|"否 (进程上下文, 调用 kmap)"| KM1["kmap(): 检查 PageHighMem(page)"]
    KM1 -->|"低端页"| LOW1["直接返回 page_address(page)"]
    KM1 -->|"高端页"| KM2["kmap_high(): 加锁 kmap_lock, 查 page_address_htable"]
    KM2 -->|"已映射"| KM_INC["pkmap_count[nr]++ 并解锁返回 vaddr"]
    KM2 -->|"未映射"| MNV["map_new_virtual(): 从 last_pkmap_nr 循环扫描"]
    MNV --> WRAP{"索引绕回 0?"}
    WRAP -->|"是"| FLUSH["flush_all_zero_pkmaps(): 回收计数=1的槽位并全局刷 TLB"]
    WRAP -->|"否"| FOUND{"找到 pkmap_count == 0?"}
    FLUSH --> FOUND
    FOUND -->|"是"| SETPTE["写 pkmap_page_table, 置计数=1, 插入散列表"]
    SETPTE --> KM_INC
    FOUND -->|"否 (全满)"| SLEEP["加入 pkmap_map_wait, 解锁并 schedule() 睡眠"]
    SLEEP -->|"被 kunmap_high 唤醒"| MNV

    CHOICE -->|"是 (原子上下文, 调用 kmap_atomic)"| KA1["禁止当前 CPU 抢占 (pagefault_disable / preempt_count++)"]
    KA1 --> KA2{"检查 PageHighMem(page)"}
    KA2 -->|"低端页"| LOW2["直接返回 page_address(page)"]
    KA2 -->|"高端页"| KA3["计算槽位 idx = type + KM_TYPE_NR * smp_processor_id()"]
    KA3 --> KA4["计算固定虚拟地址 __fix_to_virt(FIX_KMAP_BEGIN + idx)"]
    KA4 --> KA5["写入 kmap_pte - idx 并刷新单页 TLB"]
    KA5 --> RET["立刻返回 vaddr (绝不睡眠, 绝不拿全局锁)"]
```

---

## 三、核心数据结构与源码切片精讲（Curated Code Tour）

### 切片 1：`struct vm_struct` 与 `vmalloc` 的逐页拼装逻辑

- 源码位置：
  - [`include/linux/vmalloc.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/vmalloc.h)
  - [`mm/vmalloc.c`](https://elixir.bootlin.com/linux/v2.6.24/source/mm/vmalloc.c)

```c
/* include/linux/vmalloc.h (Linux 2.6.24 精简切片) */
struct vm_struct {
    struct vm_struct  *next;      /* 串入全局单链表 vmlist (由 vmlist_lock 保护) */
    void              *addr;      /* 虚拟起始地址 (位于 VMALLOC_START ~ VMALLOC_END) */
    unsigned long     size;       /* 区间长度 (已页对齐，且包含末尾 1 页警戒页!) */
    unsigned long     flags;      /* VM_ALLOC / VM_MAP / VM_IOREMAP */
    struct page       **pages;    /* 指向 struct page* 数组的指针，记录每一块物理页 */
    unsigned int      nr_pages;   /* 实际分配的物理页数量 (不含警戒页) */
    unsigned long     phys_addr;  /* 仅 ioremap 使用，记录外设物理基址 */
};

/* mm/vmalloc.c: __vmalloc_area_node() 核心分配逻辑 (Linux 2.6.24 精简) */
void *__vmalloc_area_node(struct vm_struct *area, gfp_t gfp_mask,
                          pgprot_t prot, int node)
{
    struct page **pages;
    unsigned int nr_pages, array_size, i;

    nr_pages = (area->size - PAGE_SIZE) >> PAGE_SHIFT; /* 扣掉末尾 1 页警戒页 */
    array_size = (nr_pages * sizeof(struct page *));
    area->nr_pages = nr_pages;

    /* 若指针数组本身超过 1 页，甚至递归用 __vmalloc 分配数组，否则用 kmalloc */
    if (array_size > PAGE_SIZE)
        pages = __vmalloc_node(array_size, gfp_mask | __GFP_ZERO, PAGE_KERNEL, node);
    else
        pages = kmalloc_node(array_size, (gfp_mask & GFP_RECLAIM_MASK) | __GFP_ZERO, node);
    area->pages = pages;
    if (!area->pages) {
        remove_vm_area(area->addr);
        kfree(area);
        return NULL;
    }

    /* 关键：order=0 逐页向伙伴系统申请，容忍极端物理内存碎片 */
    for (i = 0; i < area->nr_pages; i++) {
        if (node < 0)
            area->pages[i] = alloc_page(gfp_mask);
        else
            area->pages[i] = alloc_pages_node(node, gfp_mask, 0);
        if (unlikely(!area->pages[i])) {
            area->nr_pages = i;
            goto fail;
        }
    }

    /* 修改主内核页表 (init_mm)，将散落的物理页连续映射到 area->addr */
    if (map_vm_area(area, prot, &pages))
        goto fail;
    return area->addr;
fail:
    vfree(area->addr);
    return NULL;
}
```

#### 核心字段与机制拆解

| 关键元素 | 作用与工程细节 |
| :--- | :--- |
| `vmlist` 与 `vmlist_lock` | 在 Linux 2.6.24 中，所有 `vm_struct` 按虚拟地址升序挂在单链表 `vmlist` 上，由读写自旋锁 `vmlist_lock` 保护。`__get_vm_area_node()` 遍历该链表寻找足够大的虚拟地址空洞。 |
| `size += PAGE_SIZE` | 申请虚拟区间时内核会强制多留 1 页**警戒页**。它只占虚拟地址空间，不分配物理页框；一旦内核驱动越界写入，立刻触发内核 Oops，而不是静默踩坏隔壁模块的数据。 |
| `GFP_KERNEL \| __GFP_HIGHMEM` | `vmalloc()` 默认传递该标志，指示伙伴系统**优先从 `ZONE_HIGHMEM` 拿页**，把低端内存留给必须线性直映的内核数据结构。 |
| `vfree()` 与 `vunmap()` | 二者最终都走 `__vunmap(addr, deallocate_pages)`：`vfree` 传入 `1`（清除页表并把物理页归还伙伴系统）；`vunmap`（对应 `vmap`/`ioremap`）传入 `0`（仅拆除映射，不释放物理页）。 |

> [!TIP]
> 切勿把内核态的 `struct vm_struct` 与用户进程地址空间的 `struct vm_area_struct`（VMA）混为一谈！前者只管理内核 `vmalloc` 区域的虚拟切片，后者管理用户进程 0~3 GB 的映射区间（我们将在 03-6 详讲）。

---

### 切片 2：永久内核映射 `kmap_high()` 与 `pkmap_count` 延迟刷 TLB

- 源码位置：[`mm/highmem.c`](https://elixir.bootlin.com/linux/v2.6.24/source/mm/highmem.c)

```c
/* mm/highmem.c (Linux 2.6.24 精简切片) */
static int pkmap_count[LAST_PKMAP];
static unsigned int last_pkmap_nr;
static DECLARE_WAIT_QUEUE_HEAD(pkmap_map_wait);

struct page_address_map {
    struct page *page;     /* 指向 mem_map 中的高端页描述符 */
    void *virtual;         /* 映射到的 PKMAP_BASE 线性地址 */
    struct list_head list; /* 挂入 page_address_htable 冲突链表 */
};

void fastcall *kmap_high(struct page *page)
{
    unsigned long vaddr;

    lock_kmap(); /* 获取全局自旋锁 kmap_lock（注意：不关中断，因中断禁止调 kmap） */
    vaddr = (unsigned long)page_address(page);
    if (!vaddr)
        vaddr = map_new_virtual(page);
    pkmap_count[PKMAP_NR(vaddr)]++; /* 引用计数 +1（首次映射后会从 1 变成 2） */
    unlock_kmap();
    return (void *)vaddr;
}

void fastcall kunmap_high(struct page *page)
{
    unsigned long vaddr;
    unsigned long nr;
    int need_wakeup = 0;

    lock_kmap();
    vaddr = (unsigned long)page_address(page);
    nr = PKMAP_NR(vaddr);

    /* 引用计数减 1：当减到 1 时表示已无人使用，但仍保留页表项等待批量刷 TLB */
    switch (--pkmap_count[nr]) {
    case 0:
        BUG();
    case 1:
        need_wakeup = waitqueue_active(&pkmap_map_wait);
    }
    unlock_kmap();

    if (need_wakeup)
        wake_up(&pkmap_map_wait);
}
```

#### `pkmap_count[]` 的精妙三态设计

为什么 `pkmap_count` 的计数要比实际使用者多加 1？这其实是 Linux 内核经典的**批处理延迟刷新（Lazy TLB Shootdown）**优化：

| `pkmap_count[i]` 值 | 语义状态 | 内核行为 |
| :--- | :--- | :--- |
| **`0`** | 完全空闲，可用 | `map_new_virtual()` 可以直接占用该槽位，填入新 PTE 并置为 `1`（随后 `kmap_high` 加到 `2`）。 |
| **`1`** | 已无人使用，但 **TLB 尚未刷新** | `kunmap_high()` 把计数从 `2` 减到 `1` 时，**并不立刻清页表和刷 TLB**，而是留作“待回收”。这样高频 `kmap/kunmap` 不必每次都触发昂贵的全局 TLB 刷新。 |
| **`n`（`n >= 2`）** | 正在被 `n - 1` 个内核路径使用 | 不可回收；若有其他路径再次 `kmap()` 同一物理页，直接命中 `page_address_htable` 并把计数加 1。 |

当 `map_new_virtual()` 环形扫描 `last_pkmap_nr` 绕回到 `0` 时，内核才会调用 `flush_all_zero_pkmaps()`：**一次性**把所有值为 `1` 的槽位清零、从页表和散列表中移除，最后执行一次 `flush_tlb_kernel_range()` 批量刷出 TLB。用一次全局刷新摊薄了多达上千次 `kunmap` 的开销！

---

### 切片 3：临时原子映射 `kmap_atomic()` 与 64 位系统的零开销退化

- 源码位置：
  - [`arch/x86/mm/highmem_32.c`](https://elixir.bootlin.com/linux/v2.6.24/source/arch/x86/mm/highmem_32.c)
  - [`include/linux/highmem.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/highmem.h)

```c
/* arch/x86/mm/highmem_32.c (Linux 2.6.24 精简切片) */
void *kmap_atomic_prot(struct page *page, enum km_type type, pgprot_t prot)
{
    enum fixed_addresses idx;
    unsigned long vaddr;

    /* 1. 禁止当前 CPU 抢占与缺页睡眠，防止同 CPU 上其他任务覆写同一槽位 */
    pagefault_disable();

    if (!PageHighMem(page))
        return page_address(page);

    /* 2. 按 (槽位类型 + 当前 CPU 编号 * 槽位总数) 定位每 CPU 专属固定映射窗口 */
    idx = type + KM_TYPE_NR * smp_processor_id();
    vaddr = __fix_to_virt(FIX_KMAP_BEGIN + idx);

    /* 3. 直接修改该槽位对应的唯一 PTE，无需全局锁 */
    set_pte(kmap_pte - idx, mk_pte(page, prot));
    arch_flush_lazy_mmu_mode();

    return (void *)vaddr;
}

/* include/linux/highmem.h: 未开启 CONFIG_HIGHMEM (如所有 64 位架构) 时的优雅退化 */
#ifndef CONFIG_HIGHMEM
static inline void *kmap(struct page *page)
{
    might_sleep(); /* 保留调试检查，防止驱动在 64 位下写错却在 32 位崩溃 */
    return page_address(page);
}
#define kunmap(page)                do { (void)(page); } while (0)
#define kmap_atomic(page, idx)      ({ pagefault_disable(); page_address(page); })
#define kunmap_atomic(addr, idx)    do { pagefault_enable(); } while (0)
#endif
```

#### 四大内核内存获取/映射手段横向对比

| 机制 | 物理是否连续 | 能否用于中断上下文 | 是否修改页表 / 刷 TLB | 典型适用场景 |
| :--- | :---: | :---: | :---: | :--- |
| `kmalloc()` / `alloc_pages()` | **是** | 可以（传 `GFP_ATOMIC`） | 否（直接使用线性映射） | 日常小/中型内核对象、DMA 缓冲区 |
| `vmalloc()` | **否** | **不能**（可能睡眠且改页表） | **是**（修改 `init_mm` 页表 + 跨核刷 TLB） | 动态加载 `.ko` 模块、超大非频繁缓冲区 |
| `kmap()` | 单页映射 | **不能**（槽位满时会睡眠） | **是**（修改 `pkmap_page_table`，延迟批量刷 TLB） | 进程上下文较长期访问高端内存页 |
| `kmap_atomic()` | 单页映射 | **可以**（每 CPU 固定槽位） | **是**（改 1 条 PTE + 仅刷新本核单页 TLB） | 中断、软中断、页表遍历、数据拷贝（`KM_USER0` 等） |

---

## 四、本机终端小观察（Zero-Setup Hands-on Peek）

无需 root 权限，直接在终端读取 `/proc/meminfo` 即可观察当前系统的 `vmalloc` 虚拟地址空间统计：

```bash
grep -i vmalloc /proc/meminfo
```

典型输出（现代 64 位 Linux）：

```text
VmallocTotal:   34359738367 kB
VmallocUsed:      110572 kB
VmallocChunk:          0 kB
```

如果你想进一步查看当前内核里究竟是谁调用了 `vmalloc` / `ioremap`（例如显卡驱动、已加载的 `.ko` 模块、内核栈等），可以查看 `/proc/vmallocinfo`：

```bash
head -n 15 /proc/vmallocinfo
```

> [!NOTE]
> **权限与版本差异提示**：
> 1. 在现代 Linux 发行版中，由于 `/proc/vmallocinfo` 会暴露内核虚拟地址（可能削弱 KASLR 随机化防护），普通用户读取会提示 `Permission denied`；如本机有管理员权限，可改用 `sudo head -n 15 /proc/vmallocinfo` 观察。典型输出每行包含 `虚拟地址范围 字节大小 调用者函数名 pages=页数 vmalloc/ioremap`。
> 2. 现代 64 位 x86_64 系统的内核虚拟地址空间极其宽裕，`VmallocTotal` 高达约 **32 TiB**（`34359738367 kB`），因此不再存在 32 位时代的 `ZONE_HIGHMEM`（`kmap` 退化为直接返回线性地址）；此外，现代内核已将 2.6.24 的单链表 `vmlist` 升级为红黑树管理，因此 `VmallocChunk` 固定显示为 `0 kB`。

---

## 五、双书伴读导航（Dual-Book Reading Guide）

- **主干必读（《深入 Linux 内核架构》）**：
  - **第 3 章 3.4.2 节「特定于体系结构的设置」（分页机制的初始化 / 地址空间的划分）**：重点看 IA-32 内核 1 GB 空间中 `high_memory`、`VMALLOC_OFFSET`、`VMALLOC_START/END`、`PKMAP_BASE` 与 `FIXADDR_START` 的边界定义。
  - **第 3 章 3.5.7 节「内核中不连续页的分配」**：精读图 3-37（vmalloc 区域）、图 3-38（物理页到 vmalloc 区域的映射）、图 3-39（`vmalloc` 流程图）与图 3-40（`__vunmap` 流程图）。
  - **第 3 章 3.5.8 节「内核映射」**：精读持久内核映射（图 3-41、`pkmap_count` 语义）与临时内核映射（图 3-42、每 CPU 固定映射窗口）。
- **初读可略过**：
  - `ioremap` 在非 x86 体系结构上关于 CPU 缓存刷出（`flush_cache_vmap` / `flush_cache_all`）的底层差异。
  - `page_address_htable` 哈希桶锁竞争的琐碎实现细节。
- **底层补漏（《深入理解 Linux 内核（第 3 版）》）**：
  - **第 8 章「高端内存页框的内核映射」**：对照阅读“永久内核映射”中 `map_new_virtual()` 的双层循环与等待队列唤醒逻辑，以及“临时内核映射”的 `kmap_atomic()` 伪代码。
  - **第 8 章「非连续内存区管理」**：重点补读图 8-7、表 8-13，以及 `map_vm_area()` 只修改主内核页表 `init_mm.pgd`、靠缺页异常处理程序惰性同步到进程页表的精妙机制。

---

## 六、自测思考题（Checkpoints）

### 思考题 1
在永久内核映射 `kmap()` 中，`pkmap_count[]` 的计数值故意比实际使用者数量多 `1`（`0` 表示空闲，`1` 表示无人使用但不可分配，`n >= 2` 表示有 `n - 1` 个使用者）。为什么不直接用“0 表示空闲、n >= 1 表示有 n 个使用者”，并在 `kunmap` 减到 `0` 时顺手刷掉该页的 TLB？

<details>
<summary>💡 点击展开参考解析</summary>

核心原因是为了**把昂贵的全局 TLB 刷新（TLB Shootdown）摊薄为批处理**。

在多核（SMP）系统上，永久内核映射区 `PKMAP_BASE` 是所有 CPU 共享的内核地址空间。如果每次 `kunmap_high()` 把某个槽位的引用减到 0 时都立刻清空页表并同步刷新所有 CPU 的 TLB，内核就必须频繁发送核间中断（IPI），导致严重的性能抖动。

通过引入“状态 `1`（逻辑已释放，但 PTE 与旧 TLB 尚未清理）”：
1. `kunmap_high()` 只需把计数从 `2` 减到 `1`，**无需立刻刷 TLB**，瞬间返回；
2. 只有在 `map_new_virtual()` 环形扫描一整圈（索引绕回 `0`）时，才调用一次 `flush_all_zero_pkmaps()`，一次性把所有状态为 `1` 的槽位全部清零、清空页表并执行一次 `flush_tlb_kernel_range()`；
3. 更妙的是，在槽位处于状态 `1` 期间，如果恰好又有代码请求 `kmap()` 同一个物理页，它还能直接命中 `page_address_htable` 复用现成映射，连页表都不用重写！

</details>

### 思考题 2
为什么 `kmap_atomic()` 在映射高端内存页之前必须调用 `pagefault_disable()`（禁止当前 CPU 抢占），而且持有映射期间严禁睡眠？如果违规睡眠了会发生什么灾难？

<details>
<summary>💡 点击展开参考解析</summary>

因为 `kmap_atomic()` 放弃了全局锁和动态槽位分配，改用**静态公式 `idx = type + KM_TYPE_NR * smp_processor_id()`** 为当前 CPU 直接定位固定映射区中的某个唯一页表项。

每个 CPU 对同一种 `km_type`（例如 `KM_USER0`）只有 **1 个** 窗口：
- **如果不禁止抢占或主动睡眠**：进程 A 在 CPU 0 上用 `KM_USER0` 映射了物理页 X，刚读了一半就被抢占或主动 `schedule()` 切走；随后进程 B 在 CPU 0 上运行，也调用 `kmap_atomic(page_Y, KM_USER0)`，它会毫不客气地**把同一个 PTE 改写成指向物理页 Y**；
- 等进程 A 重新被调度回 CPU 0 继续通过原来的虚拟地址读写时，它实际上读写的是**物理页 Y 的数据**（或者甚至已经被迁移到 CPU 1，访问的是 CPU 0 的槽位），从而引发极其隐蔽的内核数据静默损坏！

因此，`kmap_atomic()` 必须通过禁止抢占把当前执行流“钉死”在当前 CPU 上，并由调用者严格保证在 `kunmap_atomic()` 之前绝不调用任何可能睡眠的函数。

</details>

### 思考题 3
既然 `vmalloc()` 既能化解物理内存碎片问题，又优先使用 `ZONE_HIGHMEM` 节省低端内存，为什么 Linux 内核不在所有大内存分配中全面用 `vmalloc()` 取代伙伴系统 / `kmalloc()`？

<details>
<summary>💡 点击展开参考解析</summary>

因为 `vmalloc()` 是用**运行期性能与硬件兼容性**换取**分配成功率**：
1. **TLB 效率大幅下降**：低端线性映射区在 x86 上使用 2 MB / 4 MB 大页映射，几乎不占 TLB；`vmalloc()` 必须按 4 KB 逐页建立 PTE，高频访问会导致大量 TLB Miss。
2. **分配与释放路径重**：逐页调用 `alloc_page()`、动态维护 `vmlist` 链表与 `pages[]` 指针数组、加锁修改主内核页表，以及释放时的多核 TLB 刷新，开销远大于直接从伙伴系统/Slab 拿一块现成线性地址。
3. **上下文与硬件限制**：`vmalloc()` 内部使用 `GFP_KERNEL` 可能睡眠，无法在中断上下文使用；同时物理页不连续，无法直接用于要求连续物理总线的传统 DMA 传输。

因此，Linux 2.6 的工程哲学非常明确：**常规高频路径坚持物理连续（伙伴系统 + Slab），仅在低频大块分配（如加载 `.ko` 模块）且无需直接 DMA 时，才动用 `vmalloc()`**。

</details>

---

> 📚 **课程导航**：[上一课：03-3 伙伴系统与反碎片](./03-3-buddy-system-and-antifrag.md) | [返回总目录](../../README.md) | [下一课：03-5 Slab 分配器](./03-5-slab-allocator.md)

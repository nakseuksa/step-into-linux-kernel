> 📚 **课程导航**：[上一课：03-1 x86 分段与多级分页](./03-1-x86-paging-and-address-split.md) | [返回总目录](../../README.md) | [下一课：03-3 伙伴系统与反碎片](./03-3-buddy-system-and-antifrag.md)

# 03-2 物理内存的组织层级：Node (pg_data_t) → Zone → Page

> ⏱️ **预计阅读时间**：25 分钟
> 🐧 **内核版本基准**：`Linux 2.6.24`（辅以 `Linux 2.6.11` 硬件与保留页框池视角）
> 🔑 **核心关键词**：`pg_data_t`、`struct zone`、`struct page`、`zonelist`、内存域水位线（`pages_min` / `pages_low` / `pages_high`）、`bootmem`

---

## 一、核心矛盾与设计取舍（Why Before How）

如果让你从零设计一个操作系统的物理内存管理器，最直觉的“教科书方案”大概是这样的：把所有物理 RAM 按 4 KiB 切成大小一致的页框，丢进一个全局数组 `pages[N]` 里，谁要内存就从数组里拿一页，用完还回去；至于开机阶段，直接在 `main()` 里建好这个大数组就行了。

可惜，这个朴素方案一旦撞上真实的计算机硬件与大规模工程场景，会立刻遭遇**四重现实暴击**：

1. **物理拓扑不均质（UMA vs. NUMA）与物理地址空洞**
   在普通 PC（UMA，一致内存访问）上，CPU 访问任意地址的 RAM 延迟相同；但在多路服务器（NUMA，非一致内存访问）上，每个 CPU 插槽都有直连的“本地内存”，跨互连总线访问“远端内存”延迟会明显升高。此外，物理地址空间中还常夹杂着 BIOS/设备映射留下的巨大“空洞”。如果为 UMA 和 NUMA 写两套完全不同的内存管理算法，内核代码会瞬间分裂失控。
   - **Linux 2.6 的取舍**：**统一采用 `Node (pg_data_t)` → `Zone (struct zone)` → `Page (struct page)` 三层抽象**。在 UMA 机器上，内核依然假装自己跑在一台“只有 1 个节点的伪 NUMA 机器”上（唯一的静态节点 `contig_page_data`），让上层分配与回收算法几乎无需区分 UMA 与 NUMA。

2. **硬件寻址能力不均质（为什么必须划分 Zone？）**
   即便在同一个节点内部，物理页框也并非“人人平等”：
   - **外设 DMA 限制**：古老的 ISA 总线 DMA 控制器只有 24 位地址线，只能访问物理内存最低的 16 MiB（`ZONE_DMA`）；64 位系统上部分 32 位 PCI 外设只能访问低 4 GiB（`ZONE_DMA32`）。
   - **32 位内核地址空间瓶颈**：在 32 位 x86 上，内核虚拟地址空间通常只有 1 GiB，无法将超过 896 MiB 的物理内存一次性永久线性映射进来。因此 16 MiB ~ 896 MiB 划为可直接映射的黄金地带 `ZONE_NORMAL`，而 896 MiB 以上划为 `ZONE_HIGHMEM`（高端内存，内核访问时需临时映射）。
   - **反碎片隔离**：Linux 2.6.24 新增了伪内存域 `ZONE_MOVABLE`，用于把可迁移页与不可迁移页隔离开（下一课 03-3 详述）。
   - **Linux 2.6 的取舍**：每个节点按硬件约束划分为多个 `struct zone`，并为每种分配需求预先构建好**备用列表（`node_zonelists`）**——优先消耗最“廉价”的内存域（如用户页优先用 `HIGHMEM`），不够再优雅降级到 `NORMAL`、`DMA`，乃至邻近 NUMA 节点。

3. **元数据膨胀危机（为什么 `struct page` 必须压榨到 32~40 字节？）**
   系统会为每一个 4 KiB 物理页框分配一个 `struct page` 实例。算一笔账：一台 4 GiB 内存的机器就有约 **100 万个物理页框**。如果 `struct page` 为了写起来省事而多塞几个指针，体积从 32 字节膨胀到 64 字节，仅元数据就会多吞掉 32 MiB 宝贵的低端不可换出内存！
   - **Linux 2.6 的取舍**：**极致的 `union` 字段复用 + 位域编码**。一个页框在同一时刻不可能既被用户态页表映射（`_mapcount`）又被 SLUB 拆成小对象（`inuse`）；内核通过匿名 `union` 让互斥的内核子系统共用同一块字节，甚至把页框所属的 Node 和 Zone 编号直接压进 `flags` 的高位，把 `struct page` 死死控制在 32 字节（32 位架构）左右，使整个 `mem_map` 阵列开销不足总 RAM 的 1%。

4. **启动早期的“先有鸡还是先有蛋”困局**
   要让伙伴系统上线，内核必须先分配 `mem_map`（百万个 `struct page`）以及各种 per-CPU 和页表结构；可分配这些内存本身就需要一个内存分配器！
   - **Linux 2.6 的取舍**：启动早期启用极简的 **位图最先适配（First-Fit）分配器 `bootmem`**——用 1 个 bit 标记 1 个低端物理页框的占用状态，牺牲分配效率换取极致的简单与零外部依赖。待伙伴系统初始化完毕后，内核将剩余空闲页连同 `bootmem` 位图自身所占页框一并移交伙伴系统，`bootmem` 彻底退场。

---

## 二、全景可视化图解（Mermaid Visual Map）

### 1. Node → Zone → Page 三层指针拓扑与备用列表

下图展示了 NUMA（及单节点特例 UMA）下 `pg_data_t`、`struct zone`、`struct zonelist` 与 `struct page` 之间的组织关系，以及 `struct zone` 内部用 `ZONE_PADDING` 隔离自旋锁缓存行的关键设计：

```mermaid
flowchart TD
    subgraph N0["Node 0: struct pglist_data (UMA 为 contig_page_data)"]
        PG0["pg_data_t (node_id=0, node_start_pfn)"]
        ZONES0["node_zones[MAX_NR_ZONES]"]
        ZLIST0["node_zonelists[MAX_ZONELISTS]"]
        MEMMAP0["node_mem_map (指向本节点 struct page 数组)"]
        BDATA0["bdata (启动早期指向 bootmem_data)"]
        KSWAPD0["kswapd (本节点换页守护线程)"]
    end

    subgraph N1["Node 1: struct pglist_data (多路 NUMA)"]
        PG1["pg_data_t (node_id=1)"]
        ZONES1["node_zones[MAX_NR_ZONES]"]
    end

    PG0 -->|"pgdat_next 单链表"| PG1
    PG0 --> ZONES0
    PG0 --> ZLIST0
    PG0 --> MEMMAP0
    PG0 --> BDATA0
    PG0 --> KSWAPD0
    PG1 --> ZONES1

    subgraph ZDETAIL["struct zone (例如 ZONE_NORMAL)"]
        ZPART1["热点区 1: pages_min/low/high, pageset, lock, free_area"]
        PAD1["ZONE_PADDING(_pad1_) 缓存行隔离"]
        ZPART2["热点区 2: lru_lock, active_list, inactive_list, vm_stat"]
        PAD2["ZONE_PADDING(_pad2_) 缓存行隔离"]
        ZPART3["只读/低频区: zone_pgdat, zone_start_pfn, spanned/present_pages"]
    end

    ZONES0 -->|"ZONE_DMA / NORMAL / HIGHMEM"| ZDETAIL
    ZLIST0 -.->|"降级次序: 本地 HIGHMEM → NORMAL → DMA → Node 1"| ZONES1

    subgraph PAGES["物理页框描述符数组 (mem_map)"]
        P0["struct page [pfn 0] (32~40B)"]
        P1["struct page [pfn 1] (flags 高位编码 Node/Zone)"]
        PN["struct page [pfn N] (union 复用字段)"]
    end

    MEMMAP0 --> P0
    ZPART3 -.->|"zone_pgdat 回指"| PG0
    P0 -.->|"page_zone() 解码"| ZDETAIL
```

### 2. Zone 三条水位线协同机制与 `bootmem` 启动交接

当内存逐渐被消耗时，`struct zone` 的三条水位线（`pages_high`、`pages_low`、`pages_min`）像水库的警戒刻度一样，协调普通分配、`kswapd` 异步回收、直接回收与原子分配保留池：

```mermaid
flowchart LR
    subgraph WATER["Zone 空闲页数量 (free_pages) 与三条水位线协同"]
        S_OK["充足区: free 大于 pages_high (分配器直接快速分配, kswapd 休眠)"]
        S_LOW["预警区: pages_min 到 pages_low (唤醒 kswapd 后台异步回收, 直至回到 pages_high)"]
        S_MIN["危急区: free 低于 pages_min (普通请求触发直接同步回收; 仅保留池供给 GFP_ATOMIC 等关键分配)"]
    end

    S_OK -->|"内存消耗跌破 pages_low"| S_LOW
    S_LOW -->|"kswapd 回收达标"| S_OK
    S_LOW -->|"分配过猛跌破 pages_min"| S_MIN
    S_MIN -->|"直接回收或 OOM 释放"| S_LOW

    subgraph BOOT["start_kernel 内存管理自举与交接"]
        B1["1. setup_arch: 初始化 bootmem 位图 (全 1 → e820 释放 → 保留内核与位图)"]
        B2["2. build_all_zonelists: 构建各节点与 Zone 备用列表"]
        B3["3. mem_init: free_all_bootmem 移交空闲页与位图给伙伴系统"]
        B4["4. kmem_cache_init 与 setup_per_cpu_pageset: 正式分配器全面接管"]
    end

    B1 --> B2 --> B3 --> B4
```

---

## 三、核心数据结构与源码切片精讲（Curated Code Tour）

### 切片 1：Node (`pg_data_t`) 与 Zone (`struct zone`) 的缓存行对齐艺术

源码位置：[`include/linux/mmzone.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/mmzone.h)（Linux `v2.6.24`）

```c
enum zone_type {
#ifdef CONFIG_ZONE_DMA
    ZONE_DMA,           /* x86-32: 0 ~ 16 MiB，供老式 ISA DMA 使用 */
#endif
#ifdef CONFIG_ZONE_DMA32
    ZONE_DMA32,         /* 64 位系统: 低 4 GiB，供 32 位外设 DMA 使用 */
#endif
    ZONE_NORMAL,        /* 所有架构必有；x86-32 为 16 MiB ~ 896 MiB 直接映射区 */
#ifdef CONFIG_HIGHMEM
    ZONE_HIGHMEM,       /* 32 位系统超出内核直接映射区的高端内存 */
#endif
    ZONE_MOVABLE,       /* 2.6.24 引入的伪内存域，用于反碎片迁移隔离 */
    MAX_NR_ZONES
};

struct zone {
    /* 1. 通常由页分配器高频访问的字段 */
    unsigned long       pages_min, pages_low, pages_high;
    unsigned long       lowmem_reserve[MAX_NR_ZONES];
    struct per_cpu_pageset pageset[NR_CPUS]; /* 每 CPU 冷热页帧缓存 */

    spinlock_t          lock;                /* 保护伙伴系统 free_area */
    struct free_area    free_area[MAX_ORDER];

    ZONE_PADDING(_pad1_)

    /* 2. 通常由页面回收扫描程序 (kswapd / vmscan) 高频访问的字段 */
    spinlock_t          lru_lock;            /* 保护 LRU 链表 */
    struct list_head    active_list;
    struct list_head    inactive_list;
    unsigned long       pages_scanned;       /* 上次回收以来扫描的页数 */
    unsigned long       flags;               /* ZONE_ALL_UNRECLAIMABLE 等 */
    atomic_long_t       vm_stat[NR_VM_ZONE_STAT_ITEMS];

    ZONE_PADDING(_pad2_)

    /* 3. 很少修改或大多只读的元数据字段 */
    wait_queue_head_t   *wait_table;         /* 等待某页解锁的哈希等待队列 */
    struct pglist_data  *zone_pgdat;         /* 回指所属 NUMA 节点 */
    unsigned long       zone_start_pfn;      /* 本 Zone 起始页帧号 */
    unsigned long       spanned_pages;       /* 总跨度（包含物理内存空洞） */
    unsigned long       present_pages;       /* 实际可用物理页数（不含空洞） */
    const char          *name;               /* "DMA" / "Normal" / "HighMem" */
} ____cacheline_maxaligned_in_smp;

typedef struct pglist_data {
    struct zone         node_zones[MAX_NR_ZONES];
    struct zonelist     node_zonelists[MAX_ZONELISTS];
    int                 nr_zones;
    struct page         *node_mem_map;       /* 本节点所有页的 struct page 数组 */
    struct bootmem_data *bdata;              /* 启动早期 bootmem 分配器描述符 */
    unsigned long       node_start_pfn;
    unsigned long       node_present_pages;
    unsigned long       node_spanned_pages;
    int                 node_id;
    struct pglist_data  *pgdat_next;         /* 全局节点单链表指针 */
    wait_queue_head_t   kswapd_wait;
    struct task_struct  *kswapd;             /* 本节点的页换出守护线程 */
} pg_data_t;
```

| 关键字段 / 宏 | 所在结构 | 核心作用与设计细节 |
| --- | --- | --- |
| `ZONE_PADDING(_pad1_)` | `struct zone` | 在多核 SMP 下插入填充字节，使 `zone->lock`（分配路径）与 `zone->lru_lock`（回收路径）落入**不同的 CPU 缓存行**，彻底消除多核竞争时的缓存行“伪共享”（False Sharing） |
| `pages_min` / `low` / `high` | `struct zone` | 内存域三条水位线。`min_free_kbytes` 按 `sqrt(16 * 直接映射内存 KB)` 非线性增长（范围 128 KiB ~ 64 MiB），再按低端各 Zone 大小比例算出 `pages_min`；`pages_low = pages_min * 5/4`，`pages_high = pages_min * 3/2` |
| `lowmem_reserve[]` | `struct zone` | 防止高端内存耗尽后，普通用户态分配“越界”把 `ZONE_NORMAL` 或 `ZONE_DMA` 吃干抹净，为关键内核路径预留最后防线 |
| `pageset[NR_CPUS]` | `struct zone` | 每 CPU 单页高速缓存（`pcp[0]` 热页刚用过仍在 L1/L2 Cache 中，`pcp[1]` 冷页不在 Cache 中，适合 DMA 写入），避免单页分配频繁争抢全局 `zone->lock` |
| `node_zonelists[]` | `pg_data_t` | 由 `build_zonelists()` 构建的回退链：优先同节点内按 `HIGHMEM -> NORMAL -> DMA`（从廉价到昂贵）降级，再按 `m, m+1, ..., N-1, 0, ..., m-1` 轮转尝试其他节点，防止某一个节点被所有远端请求压垮 |
| `spanned_pages` vs `present_pages` | `pg_data_t` / `struct zone` | `spanned_pages` 是首尾页帧号之差（含内存空洞）；`present_pages` 扣除空洞，代表真实存在的 RAM 页数 |

### 切片 2：极致空间压榨的艺术——`struct page`

源码位置：[`include/linux/mm_types.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/mm_types.h)（Linux `v2.6.24`）

```c
struct page {
    unsigned long flags;            /* 原子页标志 (PG_dirty 等)，高位编码 Node/Zone */
    atomic_t _count;                /* 内核引用计数：为 0 表示空闲（2.6.11 中为 -1） */
    union {
        atomic_t _mapcount;         /* 被用户态页表项 (PTE) 映射的次数（未映射为 -1） */
        unsigned int inuse;         /* SLUB 分配器复用：该 slab 页内已分配对象数 */
    };
    union {
        struct {
            unsigned long private;          /* 私有数据：PG_private 时指 buffer_head；
                                             * PG_buddy 时存伙伴系统阶数 order；
                                             * PG_swapcache 时存 swp_entry_t */
            struct address_space *mapping;  /* 最低位为 0：指向文件 inode 的 address_space；
                                             * 最低位为 1 (PAGE_MAPPING_ANON)：指向 anon_vma */
        };
        struct kmem_cache *slab;            /* SLUB 分配器复用：指向所属 kmem_cache */
        struct page *first_page;            /* 复合页 (compound page) 尾页复用：指向首页 */
    };
    union {
        pgoff_t index;              /* 页在文件映射或匿名区内的页偏移量 */
        void *freelist;             /* SLUB 分配器复用：页内第一个空闲对象指针 */
    };
    struct list_head lru;           /* 挂入 zone->active_list / inactive_list 或伙伴链表 */
#if defined(WANT_PAGE_VIRTUAL)
    void *virtual;                  /* 少数架构直接存内核虚拟地址；x86 用散列表替代以省空间 */
#endif
};
```

**逐层拆解 `struct page` 里的“抠字节”绝技**：

1. **为什么不用普通变量，而要写三组匿名 `union`？**
   在 32 位 x86 上，`unsigned long`、指针和 `atomic_t` 都是 4 字节，`list_head` 是 8 字节。如果没有 `union`，把所有子系统（页缓存、反向映射、伙伴系统、SLUB、复合页）的字段平铺开，`struct page` 会轻易突破 60 字节。通过 `union` 将生命周期互斥的字段重叠，32 位下整个 `struct page` 刚好压进 **32 字节**（8 个 4 字节字，正好是半个常见 64B 缓存行，极利缓存对齐）。
2. **`mapping` 指针的最低位复用（`PAGE_MAPPING_ANON`）**
   因为 `struct address_space` 结构体按 `sizeof(long)` 对齐，指向它的有效指针最低位永远是 `0`。内核大胆借用了这 1 个空闲比特：若最低位为 `0`，它就是文件页缓存的 `address_space *`；若置为 `1`，则说明这是进程堆/栈等**匿名页**，还原时只需 `(struct anon_vma *)(mapping - PAGE_MAPPING_ANON)` 即可拿到反向映射结构。
3. **`flags` 高位编码所属 Zone 与 Node**
   为什么 `struct page` 里没有 `struct zone *zone` 指针？因为加一个指针就要白白多花 4~8 字节（4 GiB 内存多耗 4~8 MiB）。内核选择把节点号与管理区号直接编码进 `flags` 字段未使用的最高几位，调用 `page_zone(page)` 时只需右移查表即可定位所属 `struct zone`。
4. **常用体系结构无关页标志（`PG_*`）**
   所有标志位通过原子宏（`PageLocked` / `SetPageDirty` / `ClearPageUptodate` 等）操作，如：`PG_locked`（I/O 锁定防竞态）、`PG_dirty`（数据已改待回写）、`PG_uptodate`（磁盘数据已就绪）、`PG_lru` / `PG_active`（处于回收链表）、`PG_slab`（归属 slab/slub）、`PG_buddy`（正空闲地躺在伙伴系统中）。

### 切片 3：启动早期的自举分配器（`bootmem`）

源码位置：[`include/linux/bootmem.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/bootmem.h) 与 [`mm/bootmem.c`](https://elixir.bootlin.com/linux/v2.6.24/source/mm/bootmem.c)（Linux `v2.6.24`）

```c
/* include/linux/bootmem.h */
typedef struct bootmem_data {
    unsigned long node_boot_start;  /* 该节点起始物理地址 */
    unsigned long node_low_pfn;     /* 可直接映射的最高页帧号（ZONE_NORMAL 末尾） */
    void *node_bootmem_map;         /* 指向页分配位图（1=已用，0=空闲） */
    unsigned long last_offset;      /* 上次分配未用满整页时的页内字节偏移 */
    unsigned long last_pos;         /* 上次分配结束的页帧号 */
    unsigned long last_success;     /* 上次成功分配位置，下次从此处起扫略微提速 */
    struct list_head list;          /* 串入全局 bdata_list 链表 */
} bootmem_data_t;

/* 对内核早期初始化提供的分配前端宏 */
#define alloc_bootmem(x) \
    __alloc_bootmem((x), SMP_CACHE_BYTES, __pa(MAX_DMA_ADDRESS))
#define alloc_bootmem_low(x) \
    __alloc_bootmem((x), SMP_CACHE_BYTES, 0)
#define alloc_bootmem_pages(x) \
    __alloc_bootmem((x), PAGE_SIZE, __pa(MAX_DMA_ADDRESS))
```

**`bootmem` 破解“先有鸡还是先有蛋”的四步曲**：
1. **编译期静态占位**：UMA 下内核在 `mm/page_alloc.c` 中静态定义 `contig_bootmem_data` 并绑定到 `contig_page_data.bdata`，完全不需要动态分配。
2. **先全标记为已用，再按 BIOS 地图解锁**：`setup_arch()` 调用 `init_bootmem()` 先把位图所有 bit 置 `1`（宁可错杀、绝不踩踏硬件保留区），随后读取 BIOS e820 内存表，将真正可用的低端 RAM 对应 bit 清 `0`；紧接着调用 `reserve_bootmem()` 把位图自身、内核映像（`_end` 之前）和 x86 第 0 页（BIOS 数据区）重新标回 `1`。
3. **支持亚页级紧凑分配**：`__alloc_bootmem_core()` 执行简单的线性最先适配扫描。如果本次请求小于 1 页，且能接着上次分配的 `last_pos` + `last_offset` 放进去，就可以合并在同一页内，省去启动早期对 slab 的依赖（代价是 `free_bootmem()` 只能释放完整覆盖的整页，不过启动早期分配的核心表几乎不会释放）。
4. **功成身退与 `.init` 回收**：在 `mem_init()` 阶段，内核调用 `free_all_bootmem()` 扫描位图，将每个值为 `0` 的空闲页通过 `__free_pages_bootmem()` 交给伙伴系统，最后连同位图自身占用的页框也一并释放；等整个启动结束、启动 `init` 进程前，内核还会调用 `free_initmem()` 把标记为 `__init` / `__initdata` 的一次性启动代码段（`.init.text` / `.init.data`）全部还给伙伴系统。

---

## 四、本机终端小观察（Zero-Setup Hands-on Peek）

不需要编译任何代码，在你的 Linux 终端中直接读取 `/proc` 虚拟文件系统，就能亲眼看到当前内核运行时的 `Node`、`Zone`、水位线和页统计数据：

### 观察 1：查看各内存域（Zone）的水位线与跨度

```bash
# 查看 Node 0 顶部信息，以及精准提取各 Zone 的空闲页、三条水位线和页数跨度
head -n 35 /proc/zoneinfo
grep -E "^Node|pages free|^[[:space:]]+(min|low|high|spanned|present)" /proc/zoneinfo | head -n 25
```

典型输出（64 位单节点 UMA 机器片段）：

```text
Node 0, zone      DMA
  pages free     2816
        min      4
        low      7
        high     10
        spanned  4095
        present  3999
Node 0, zone    DMA32
  pages free     265410
        min      382
        low      678
        high     974
        spanned  1044480
        present  609184
Node 0, zone   Normal
  pages free     10054120
        min      14980
        low      26584
        high     38188
        spanned  15204352
        present  15204352
```

对照一下我们刚学的源码字段：
- **`Node 0`**：即便普通 PC 是 UMA 架构，内核依然将其统一组织为 0 号节点。
- **`zone DMA` / `DMA32` / `Normal`**：`DMA` 的 `spanned` 约 4095 页（~16 MiB），`present` 略小于 `spanned` 正是因为存在低端内存空洞。
- **`min` / `low` / `high`**：就是 `struct zone` 里的 `pages_min`、`pages_low`、`pages_high` 水位线，可以看到它们严格递增且与各 Zone 规模成正比。

### 观察 2：查看全局页状态摘要

```bash
head -n 20 /proc/meminfo
```

典型输出片段：

```text
MemTotal:       61628104 kB
MemFree:        41309100 kB
MemAvailable:   54398476 kB
Buffers:            3348 kB
Cached:         14040684 kB
SwapCached:            0 kB
Active:          6345300 kB
Inactive:       12552668 kB
```

这里的 `Active` 与 `Inactive` 统计的正是挂在 `active_list` / `inactive_list`（由 `struct page->lru` 串接）上的活跃与非活跃页总量。

> [!NOTE]
> **现代 64 位 Linux 与 Linux 2.6 的观察差异**：
> 1. 现代 64 位 x86-64 机器虚拟地址空间极其宽裕，不再需要 `ZONE_HIGHMEM`，取而代之的是 `ZONE_DMA` + `ZONE_DMA32` + `ZONE_NORMAL`。
> 2. 现代内核的 `/proc/zoneinfo` 在 `Node 0` 开头增加了 `per-node stats`（因为较新内核把 LRU 链表从 Zone 粒度上移到了 Node 粒度），并在 `present` 下方多了 `managed` 字段；但 `Node -> Zone -> Page` 的三层骨架与三条水位线协同机制，与 Linux 2.6.24 完全一脉相承。

---

## 五、双书伴读导航（Dual-Book Reading Guide）

- **主干必读（《深入 Linux 内核架构》）**：
  - **第 3 章 `3.2 (N)UMA 模型中的内存组织`**：精读 `3.2.1 概述` 与 `3.2.2 数据结构`（1. 结点管理、2. 内存域、3. 内存域水印的计算、4. 冷热页、5. 页帧）。重点对照 **图 3-3（NUMA 内存划分）**、**图 3-4（水印与主内存非线性关系）** 和 **图 3-6（双处理器 per-CPU 缓存）**。
  - **第 3 章 `3.4.1 建立数据结构`**：精读 `NODE_DATA` 宏、`start_kernel` 内存初始化流程图（**图 3-8**）以及 `build_zonelists()` 构建备用列表的算法（**图 3-9、图 3-10**）。
  - **第 3 章 `3.4.3 启动过程期间的内存管理`**：精读 `bootmem_data` 结构、初始化/停用流程以及 `__init` / `__initdata` 段释放原理。
- **初读可略过**：
  - `3.4.2 特定于体系结构的设置` 中大量针对特定 CPU 的汇编初始化与 BIOS e820 解析细节。
  - `3.2.2` 中与 CPU/内存热插拔相关的 `enum node_states` 细节，以及 `vm_stat` 全部统计项列表（留待后续回收章节再查）。
- **底层补漏（《深入理解 Linux 内核（第3版）》）**：
  - **第 8 章《内存管理》**：重点补读 `页框管理`、`页描述符`（表 8-1 与表 8-2 非常清晰）、`非一致内存访问（NUMA）`、`内存管理区`（重点看 `page_zone()` 如何从 `flags` 高位解码管理区）以及 `保留的页框池`（理解 `min_free_kbytes` 的平方根公式与 `GFP_ATOMIC` 不可睡眠分配的底层联系）。

---

## 六、自测思考题（Checkpoints）

### 思考题 1：为什么 `ZONE_HIGHMEM` 的 `pages_min` 计算逻辑与低端内存域不同？

在 `setup_per_zone_pages_min()` 中，`ZONE_DMA` 和 `ZONE_NORMAL` 按各自占低端内存的比例平分 `min_free_kbytes`，而 `ZONE_HIGHMEM` 却被单独限制在 `[SWAP_CLUSTER_MAX, 128]` 页之间。请结合内核数据结构存放位置思考为什么这样设计？

<details>
<summary>💡 点击展开参考解析</summary>

1. **核心内核路径离不开低端内存**：`min_free_kbytes` 预留池的头号使命，是保障中断上下文、自旋锁临界区等不可睡眠的原子分配（`GFP_ATOMIC`），以及内存回收本身所需的内核数据结构（如页表、`buffer_head`、I/O 请求描述符等）不会死锁。这些结构必须由内核直接寻址，因此只能落在 `ZONE_NORMAL` 或 `ZONE_DMA` 中。
2. **高端内存对内核而言是“廉价”的**：内核核心数据结构从不强依赖 `ZONE_HIGHMEM`（它主要存放用户态进程页和页缓存）。如果把宝贵的全局保留配额大量划给 `ZONE_HIGHMEM`，反而会挤压低端内存的救命水池；给 `ZONE_HIGHMEM` 保留少量（最多 128 页、不少于一次批量回收单元 `SWAP_CLUSTER_MAX`）缓冲，就足以维持其页面回收流程顺畅运转。

</details>

### 思考题 2：为什么内核拒绝把 `struct page` 中的 `_mapcount` 和 `inuse` 合并为一个通用 `counter` 字段？

既然 `_mapcount`（`atomic_t`）和 `inuse`（`unsigned int`）在 32 位和 64 位平台上都占 32 位，直接写成一个字段 `atomic_t counter;` 岂不是更简洁，为什么内核开发者坚决反对这种写法？

<details>
<summary>💡 点击展开参考解析</summary>

1. **并发语义与性能截然不同**：`_mapcount` 可能被多个 CPU 上的缺页异常或页表卸载并发修改，必须使用带总线锁/原子指令的 `atomic_t`；而 SLUB 分配器在访问 `inuse` 时已经持有对应的 slab 锁，根本不需要昂贵的原子指令。强行合并成 `atomic_t` 会让 SLUB 路径白白承受原子操作开销，或者迫使代码到处做丑陋的类型强转。
2. **代码可读性与自文档化**：`struct page` 是整个内核被引用最频繁的核心结构之一。用 `union` 分别命名 `_mapcount` 和 `inuse`，能通过编译器类型检查和清晰的语义命名，让阅读页表代码和阅读 SLUB 代码的开发者一眼看懂当前上下文的意图，避免“万能字段 `counter` 到底谁在改”的维护噩梦。

</details>

### 思考题 3：为什么 `bootmem` 分配器在伙伴系统就绪后必须彻底退场，而不能继续留在内核中运行？

`bootmem` 甚至能做到伙伴系统做不到的“亚页级（小于 4 KiB）分配”，为什么内核不在启动后继续使用它？

<details>
<summary>💡 点击展开参考解析</summary>

1. **时间复杂度灾难（O(N) 线性扫描）**：`bootmem` 本质上是位图最先适配（First-Fit）分配器。每次分配都需要逐位扫描位图来寻找连续的 `0` 比特，哪怕有 `last_success` 缓存，在系统长时间运行、内存充满碎片后，每次分配都可能扫遍上百万个比特位，完全无法满足运行期微秒级分配需求（而伙伴系统是按阶组织的 O(1) ~ O(log N) 链表操作）。
2. **释放粒度缺陷与严重碎片化**：`bootmem` 没有记录页内亚页块的划分元数据，`free_bootmem()` 只能释放被完整覆盖的整页。如果同一页的前半段和后半段先后被释放，该页在位图中会永远保持为 `1`（永久内存泄漏）。它只适合启动早期“只分配、几乎不释放”的一次性核心数据结构初始化，之后必须交给“伙伴系统（管整页）+ Slab/Slub（管小对象）”的黄金组合。

</details>

---

> 📚 **课程导航**：[上一课：03-1 x86 分段与多级分页](./03-1-x86-paging-and-address-split.md) | [返回总目录](../../README.md) | [下一课：03-3 伙伴系统与反碎片](./03-3-buddy-system-and-antifrag.md)

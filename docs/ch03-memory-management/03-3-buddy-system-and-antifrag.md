> 📚 **课程导航**：[上一课：03-2 物理内存组织层级](./03-2-node-zone-and-page.md) | [返回总目录](../../README.md) | [下一课：03-4 vmalloc 与高端内存映射](./03-4-vmalloc-and-highmem-mapping.md)

# 03-3 伙伴系统（Buddy System）与反碎片设计

> ⏱️ **预计阅读时间**：20–25 分钟 | 🐧 **内核版本基准**：`Linux 2.6.24`（辅以 `Linux 2.6.11` 伙伴与 PCP 底层剖析）
> 🏷️ **核心关键词**：`外部碎片`、`Buddy System`、`MAX_ORDER`、`free_area`、`MIGRATE_TYPES`、`fallbacks`、`异或寻伴`、`per_cpu_pageset`

---

## 一、核心矛盾与设计取舍（Why Before How）

上一课我们看到，Linux 用 `pg_data_t -> zone -> page` 三级骨架把整台机器的物理内存盘点清楚了。但在系统真正跑起来之后，物理页框分配器马上就会撞上内存管理领域最经典的噩梦——**外部碎片（External Fragmentation）**。

### 1. 朴素方案为什么会崩盘？

假设你打算用最直观的“全局空闲位图”或“按地址排序的空闲链表”来管理几百万个物理页框：

- **扫描代价爆炸**：每次申请连续 16 页（64 KiB），都要线性扫描位图或链表寻找连续 16 个 `0`，时间复杂度是 $O(N)$。
- **满地碎页却分不出大块**：系统运行几天后，总空闲内存可能还剩 500 MiB，但每隔一两页就夹着一页已分配内存，最大的连续空闲区间只有 1 页。

你可能会问：“既然 CPU 有 MMU 分页单元，把不连续的物理页通过页表拼成连续虚拟地址不就行了吗？”对用户态进程确实如此，但**内核自身绝不能全靠页表拼接**，原因有三：

1. **硬件 DMA 的硬性要求**：传统 DMA 控制器绕过 CPU 的 MMU 直接访问物理地址总线，一次传输多扇区数据必须使用物理上连续的缓冲区。
2. **保护内核页表与 TLB**：内核线性映射区（直接映射区）一旦固定就极少修改；若频繁修改内核页表做离散映射，会剧烈冲刷 TLB，拖垮全系统访存性能。
3. **大页（Huge Page）加速需求**：4 MiB 或 2 MiB 的巨型页能显著降低 TLB 失效率，而它天生要求物理上连续的大块页框。

### 2. 伙伴系统的 $O(\log N)$ 魔法与致命盲区

为了把“寻找连续块 + 释放后自动合并”压到极低开销，Linux 沿用了经典的**伙伴系统（Buddy System）**：

- 将每个内存域（`struct zone`）的空闲页框严格按 $2^{\text{order}}$（`order = 0..10`，即 1 页到 1024 页，4 KiB 到 4 MiB）分成 **11 条空闲链表**。
- **分配时逐级分裂**：申请 $2^k$ 页，若第 $k$ 阶链表为空，就去更高阶找一块切两半，一半挂回低阶链表，另一半继续切或直接返回。
- **释放时位运算寻伴合并**：两个大小相同（$2^k$）、物理相邻、且起始地址对齐到 $2^{k+1}$ 的块互为“伙伴”。只需一条异或指令 `page_idx ^ (1 << order)` 就能 $O(1)$ 算出伙伴位置，若对方也空闲就立刻合并成 $2^{k+1}$ 块并向上级联。

**但是，单靠经典伙伴系统就能高枕无忧吗？答案是否定的！**

想象一块 32 页的空闲区：只要内核在运行期间往里面零星塞进 4 颗**不可移动的内核页**（比如第 0、8、16、24 页），即便剩下 28 页全都是空闲的，因为伙伴系统要求块大小必须是 2 的幂且严格对齐，整片内存被这 4 颗“铁钉”彻底钉碎——你连一个 16 页的连续块都再也合并/分配不出来了！

> [!IMPORTANT]
> 磁盘文件系统出现碎片可以靠“碎片整理工具”把数据搬到一起，但物理内存里很多内核对象被裸指针直接引用，**根本搬不动**。因此 Linux 2.6.24 采取的不是“事后整理”，而是**事前反碎片（Anti-Fragmentation）**。

### 3. Linux 2.6.24 的双重工程破局

1. **按可移动性分组（Grouping Pages by Mobility）**：
   既然“铁钉”不可避免，那就把它们**圈养在同一个角落**！Linux 2.6.24 把 `free_area[order]` 里原本单一的空闲链表，横向裂变成按迁移类型（`MIGRATE_TYPES`）划分的数组：
   - **不可移动页（`MIGRATE_UNMOVABLE`）**：核心内核数据结构，位置固定，绝对不能搬。
   - **可回收页（`MIGRATE_RECLAIMABLE`）**：如文件页缓存、dentry/inode 缓存，不能直接搬但可以直接丢弃或写回磁盘腾空。
   - **可移动页（`MIGRATE_MOVABLE`）**：用户态进程匿名页等，通过页表映射，随时可以复制内容并改写页表迁走。
   把不可移动的“铁钉”全部关进 `UNMOVABLE` 领地后，`MOVABLE` 和 `RECLAIMABLE` 领地就能长期保持大块连续空闲内存。此外，内核还允许管理员通过启动参数 `kernelcore=` / `movablecore=` 划出虚拟内存域 `ZONE_MOVABLE` 做更硬核的物理隔离。

2. **每 CPU 页框高速缓存（PCP，`per_cpu_pageset`）**：
   伙伴系统的 `free_area[]` 被整把 `zone->lock` 自旋锁保护。然而实际运行中，**绝大多数物理页请求都是 `order == 0` 的单页分配**（如缺页异常、页缓存读取）。如果多核 CPU 每次申请/释放 1 页都去抢 `zone->lock`，还要反复触发伙伴的“刚合并完下一微秒又拆开”，锁竞争和 L1/L2 Cache 抖动会直接打穿性能。
   因此每个 Zone 为每个 CPU 私有配备了**热页/冷页两条单页缓存链表**：本地 CPU 分配单页无需拿全局自旋锁；只有缓存空了才批量向伙伴系统进货（`batch` 页），缓存满过水位（`high`）才批量惰性归还（**Lazy Coalescing**）。

---

## 二、全景可视化图解（Mermaid Visual Map）

### 图 1：`struct zone` 内部的伙伴系统与每 CPU 高速缓存拓扑

```mermaid
flowchart LR
    Z["struct zone (内存域描述符)"] --> LOCK["zone->lock (保护伙伴系统的自旋锁)"]
    Z --> PCP_ARR["pageset[NR_CPUS] (每CPU私有缓存)"]
    Z --> FA["free_area[0..10] (11阶伙伴数组)"]
    Z --> PBF["pageblock_flags (每pageblock占3bit记录迁移类型)"]

    subgraph S1["单页无锁快路径 (Per-CPU Pageset)"]
        PCP_ARR --> CPU0["CPU 0: struct per_cpu_pageset"]
        CPU0 --> HOT["pcp[0] 热页链表 (count / high / batch)"]
        CPU0 --> COLD["pcp[1] 冷页链表 (用于 __GFP_COLD / DMA)"]
    end

    subgraph S2["二维伙伴空闲矩阵 (Order x MigrateType)"]
        FA --> O0["free_area[0] (1页 / 4KB, nr_free)"]
        FA --> O2["free_area[2] (4页 / 16KB, nr_free)"]
        FA --> O10["free_area[10] (1024页 / 4MB, nr_free)"]

        O2 --> M0["free_list[MIGRATE_UNMOVABLE]"]
        O2 --> M1["free_list[MIGRATE_RECLAIMABLE]"]
        O2 --> M2["free_list[MIGRATE_MOVABLE]"]
        O2 --> M3["free_list[MIGRATE_RESERVE]"]
    end

    subgraph S3["空闲块在 struct page 中的嵌入方式"]
        M2 --> P1["空闲块首页 struct page (通过 page->lru 串联)"]
        P1 --> P1_META["PG_buddy=1 且 page->private=2 (记录阶数)"]
        P1 --> P2["后续3个连续 struct page (无需入链)"]
    end
```

### 图 2：页框分配（含反碎片回退）与释放（含异或级联）全景流程

```mermaid
flowchart TD
    START["alloc_pages(gfp_mask, order)"] --> AP["__alloc_pages() 伙伴系统心脏"]
    AP --> FAST["快速路径: get_page_from_freelist(ALLOC_WMARK_LOW)"]
    FAST -->|"命中水位线"| BRQ["buffered_rmqueue(zone, order, gfp_mask)"]
    FAST -->|"所有Zone水位不足"| KSWAPD["唤醒 wakeup_kswapd() 异步回收"]
    KSWAPD --> MIN_TRY["降级重试: ALLOC_WMARK_MIN"]
    MIN_TRY -->|"仍失败且允许睡眠"| SLOW["慢速路径: try_to_free_pages() 同步回收 / OOM"]
    MIN_TRY -->|"成功"| BRQ
    SLOW -->|"回收到页后重试"| BRQ

    BRQ --> CHK0{"order == 0 ?"}
    CHK0 -->|"是 (单页快路径)"| PCP_GET["从本地 CPU pcp[cold] 按 migratetype 取页"]
    PCP_GET -->|"缓存空或无匹配类型"| BULK["rmqueue_bulk() 批量从伙伴系统进货"]
    CHK0 -->|"否 (高阶分配)"| RMQ["__rmqueue(zone, order, migratetype)"]

    RMQ --> SMALL["__rmqueue_smallest(): 从 order 到 10 从小到大查找"]
    SMALL -->|"找到大块 (current_order 大于 order)"| EXP["expand(): 逐级对半分裂, 后半块挂回低阶链表"]
    SMALL -->|"当前迁移类型无可用块"| FB["__rmqueue_fallback(): 按 fallbacks 表从 10 到 order 从大到小盗取"]
    FB -->|"大块超过半数空闲"| STEAL["move_freepages_block() 接管整个 pageblock 迁移类型"]
    STEAL --> EXP

    EXP --> PREP["prep_new_page(): 校验标志 / 清零 / 设置引用计数=1"]
    PCP_GET --> PREP
    BULK --> PREP

    FREE_IN["__free_pages(page, order)"] --> FCHK{"order == 0 ?"}
    FCHK -->|"是"| F_PCP["free_hot_page() 放入本地 CPU 热页链表"]
    F_PCP -->|"count 达到 high 水印"| LAZY["free_pages_bulk() 批量惰性归还 batch 页"]
    FCHK -->|"否"| F_ONE["__free_one_page(): 循环异或 page_idx ^ 2^order 寻伴"]
    LAZY --> F_ONE
    F_ONE -->|"page_is_buddy() 为真"| MERGE["摘除伙伴, 清零第 order 位得 combined_idx, order++"]
    MERGE --> F_ONE
    F_ONE -->|"无法继续合并"| PUT["set_page_order() 并挂回对应 migratetype 链表"]
```

---

## 三、核心数据结构与源码切片精讲（Curated Code Tour）

### 切片 1：伙伴核心结构、迁移类型与每 CPU 缓存

> 📂 源码定位：[`include/linux/mmzone.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/mmzone.h) 与 [`mm/page_alloc.c`](https://elixir.bootlin.com/linux/v2.6.24/source/mm/page_alloc.c)（Linux `v2.6.24`）

```c
/* include/linux/mmzone.h */
#ifndef CONFIG_FORCE_MAX_ZONEORDER
#define MAX_ORDER 11
#else
#define MAX_ORDER CONFIG_FORCE_MAX_ZONEORDER
#endif
#define MAX_ORDER_NR_PAGES (1 << (MAX_ORDER - 1))   /* 最大连续块 = 2^10 = 1024 页 (4 MiB) */

#define MIGRATE_UNMOVABLE     0
#define MIGRATE_RECLAIMABLE   1
#define MIGRATE_MOVABLE       2
#define MIGRATE_RESERVE       3   /* 紧急兜底保留链表 */
#define MIGRATE_ISOLATE       4   /* 隔离区(NUMA迁移/热插拔)，禁止常规分配 */
#define MIGRATE_TYPES         5

struct free_area {
    struct list_head    free_list[MIGRATE_TYPES];   /* 每种迁移类型各自一条双向循环链表 */
    unsigned long       nr_free;                    /* 该阶下所有迁移类型的空闲块总数 */
};

struct per_cpu_pages {
    int count;                  /* 当前缓存中的单页数量 */
    int high;                   /* 上限水印：超过则批量归还给伙伴系统 */
    int batch;                  /* 每次批量进货/归还的页数 */
    struct list_head list;      /* 缓存的单页链表 */
};

struct per_cpu_pageset {
    struct per_cpu_pages pcp[2];    /* 0: 热页(Hot), 1: 冷页(Cold) */
} ____cacheline_aligned_in_smp;     /* 强制按硬件缓存行对齐，杜绝多核伪共享 */

/* mm/page_alloc.c: 当首选迁移类型链表耗尽时的备用盗取顺序 */
static int fallbacks[MIGRATE_TYPES][MIGRATE_TYPES - 1] = {
    [MIGRATE_UNMOVABLE]   = { MIGRATE_RECLAIMABLE, MIGRATE_MOVABLE,   MIGRATE_RESERVE },
    [MIGRATE_RECLAIMABLE] = { MIGRATE_UNMOVABLE,   MIGRATE_MOVABLE,   MIGRATE_RESERVE },
    [MIGRATE_MOVABLE]     = { MIGRATE_RECLAIMABLE, MIGRATE_UNMOVABLE, MIGRATE_RESERVE },
    [MIGRATE_RESERVE]     = { MIGRATE_RESERVE,     MIGRATE_RESERVE,   MIGRATE_RESERVE },
};
```

| 结构体 / 符号 | 核心字段 / 定义 | 架构设计意图 |
| :--- | :--- | :--- |
| `MAX_ORDER` | 默认 `11`（合法阶 `0..10`） | 最大单次连续分配 $2^{10}=1024$ 页（4 MiB，刚好匹配 x86 大页尺寸） |
| `struct free_area` | `free_list[MIGRATE_TYPES]` | 2.6.24 反碎片核心改动：将单一链表拆成 5 条，零额外指针开销地隔离不同可移动性页 |
| `zone->pageblock_flags` | 每 `pageblock` 占 3 bit | 以 `pageblock_order`（通常为 4 MiB 巨页阶）为单位记录整块领地的归属类型，释放时通过 `get_pageblock_migratetype()` 精准送回原链表 |
| `struct per_cpu_pageset` | `pcp[2]` + `____cacheline_aligned_in_smp` | 索引 0 存刚释放的“热页”（大概率仍在 L1/L2 Cache，供 CPU 立刻读写）；索引 1 存“冷页”（供 DMA 写入，不浪费热缓存行） |
| `fallbacks[][]` | 二维优先级表 | 当 `UNMOVABLE` 耗尽时，宁愿先去借 `RECLAIMABLE`，其次才碰 `MOVABLE`，最后才动用 `RESERVE` 保底 |

> [!TIP]
> 在系统刚启动、通过 `memmap_init_zone()` 初始化所有物理页时，Linux 2.6.24 做了一个极其聪明的设定：**先把所有物理页块全部标记为 `MIGRATE_MOVABLE`**！这样启动早期内核申请不可移动内存时，必然会触发一次“大块盗取”，直接切走一整块最大的 `pageblock` 划归 `UNMOVABLE`，从而把启动期常驻内存天然聚拢在一起，避免像胡椒面一样撒满整个物理内存。

---

### 切片 2：伙伴查找、分裂与跨迁移类型回退盗取

> 📂 源码定位：[`mm/page_alloc.c`](https://elixir.bootlin.com/linux/v2.6.24/source/mm/page_alloc.c)（`__rmqueue_smallest`、`expand`、`__rmqueue_fallback`，Linux `v2.6.24`）

```c
/* 1. 常规路径：在指定迁移类型中，从 order 到 MAX_ORDER-1 “从小到大”寻找最小合适块 */
static struct page *__rmqueue_smallest(struct zone *zone, unsigned int order,
                                       int migratetype)
{
    unsigned int current_order;
    struct free_area *area;
    struct page *page;

    for (current_order = order; current_order < MAX_ORDER; ++current_order) {
        area = &(zone->free_area[current_order]);
        if (list_empty(&area->free_list[migratetype]))
            continue;

        page = list_entry(area->free_list[migratetype].next, struct page, lru);
        list_del(&page->lru);
        rmv_page_order(page);              /* 清除 PG_buddy 标志与 page->private */
        area->nr_free--;
        __mod_zone_page_state(zone, NR_FREE_PAGES, -(1UL << order));
        expand(zone, page, order, current_order, area, migratetype);
        return page;
    }
    return NULL;
}

/* 2. 伙伴分裂：将 2^high 的大块不断对半切，后半块挂回低阶链表，前半块继续切直至 2^low */
static inline void expand(struct zone *zone, struct page *page,
    int low, int high, struct free_area *area, int migratetype)
{
    unsigned long size = 1 << high;

    while (high > low) {
        area--;
        high--;
        size >>= 1;
        /* 后半块起始页是 &page[size]，直接挂入低一阶链表 */
        list_add(&page[size].lru, &area->free_list[migratetype]);
        area->nr_free++;
        set_page_order(&page[size], high); /* 标记 PG_buddy 并写入 private = high */
    }
}

/* 3. 回退盗取：当首选类型为空时，按 fallbacks 表“从大到小”盗取尽可能大的块 */
static struct page *__rmqueue_fallback(struct zone *zone, int order,
                                       int start_migratetype)
{
    struct free_area *area;
    int current_order;
    struct page *page;
    int migratetype, i;

    /* 关键反直觉设计：从 MAX_ORDER-1 向下扫描到 order！ */
    for (current_order = MAX_ORDER - 1; current_order >= order; --current_order) {
        for (i = 0; i < MIGRATE_TYPES - 1; i++) {
            migratetype = fallbacks[start_migratetype][i];
            if (migratetype == MIGRATE_RESERVE)
                continue;                  /* 紧急储备留到最后兜底 */

            area = &(zone->free_area[current_order]);
            if (list_empty(&area->free_list[migratetype]))
                continue;

            page = list_entry(area->free_list[migratetype].next, struct page, lru);
            area->nr_free--;

            /* 若盗取的是大块(>= pageblock_order/2)或是可回收分配，直接接管空闲页 */
            if (unlikely(current_order >= (pageblock_order >> 1)) ||
                    start_migratetype == MIGRATE_RECLAIMABLE) {
                unsigned long pages;
                pages = move_freepages_block(zone, page, start_migratetype);
                if (pages >= (1 << (pageblock_order - 1)))
                    set_pageblock_migratetype(page, start_migratetype);
                migratetype = start_migratetype;
            }

            list_del(&page->lru);
            rmv_page_order(page);
            __mod_zone_page_state(zone, NR_FREE_PAGES, -(1UL << order));
            expand(zone, page, order, current_order, area, migratetype);
            return page;
        }
    }
    /* 山穷水尽：动用 MIGRATE_RESERVE 紧急储备链表 */
    return __rmqueue_smallest(zone, order, MIGRATE_RESERVE);
}
```

**精讲要点**：
1. **`expand()` 的指针魔法**：假设我们要申请 `order = 3`（8 页），但只找到一个 `order = 5`（32 页、起始页为 `page`）的大块。循环第一次：`high` 降为 4、`size` 变为 16，把后半块 `&page[16]`（16 页）挂入 `free_area[4]`；循环第二次：`high` 降为 3、`size` 变为 8，把 `&page[8]`（8 页）挂入 `free_area[3]`；循环结束，最终返回的前 8 页就是 `[page, page+7]`。整个过程不申请任何辅助结构体，只改几个链表指针和 `private` 字段。
2. **为什么 `__rmqueue_fallback()` 要“从大到小”偷？**：如果按常规“从小到大”去 `MOVABLE` 里偷一个 `order = 0` 的单页给 `UNMOVABLE`，那就等于往一大片干净的 `MOVABLE` 领地里钉进了一颗孤零零的铁钉，瞬间污染整片区域！反过来，**直接从最大阶（`MAX_ORDER - 1`）整块偷走**，并通过 `move_freepages_block()` 把这整片 `pageblock` 的剩余空闲页一起改姓为 `UNMOVABLE`，既能满足后续一连串不可移动分配，又能让原来的 `MOVABLE` 领地丝毫不受污染。

---

### 切片 3：异或寻伴与级联向上合并

> 📂 源码定位：[`mm/page_alloc.c`](https://elixir.bootlin.com/linux/v2.6.24/source/mm/page_alloc.c)（`__page_find_buddy`、`__find_combined_index`、`page_is_buddy`、`__free_one_page`，Linux `v2.6.24`）

```c
/* 核心位运算 1：翻转第 order 位，O(1) 定位伙伴块的 struct page 指针 */
static inline struct page *
__page_find_buddy(struct page *page, unsigned long page_idx, unsigned int order)
{
    unsigned long buddy_idx = page_idx ^ (1 << order);
    return page + (buddy_idx - page_idx);
}

/* 核心位运算 2：清零第 order 位，得到合并后大块的起始页号（永远取较小者） */
static inline unsigned long
__find_combined_index(unsigned long page_idx, unsigned int order)
{
    return (page_idx & ~(1 << order));
}

/* 合法性校验：伙伴不仅必须在伙伴系统中(PG_buddy)，而且必须刚好处于相同的 order！ */
static inline int page_is_buddy(struct page *page, struct page *buddy, int order)
{
    if (PageBuddy(buddy) && page_order(buddy) == order)
        return 1;
    return 0;
}

/* 伙伴释放核心循环：逐级探测伙伴，能合就一直往上合，直到 MAX_ORDER-1 或伙伴忙碌 */
static inline void __free_one_page(struct page *page,
                                   struct zone *zone, unsigned int order)
{
    unsigned long page_idx;
    int migratetype = get_pageblock_migratetype(page);

    page_idx = page_to_pfn(page) & ((1 << MAX_ORDER) - 1);

    while (order < MAX_ORDER - 1) {
        unsigned long combined_idx;
        struct page *buddy;

        buddy = __page_find_buddy(page, page_idx, order);
        if (!page_is_buddy(page, buddy, order))
            break;              /* 伙伴正在使用或阶数不匹配，停止合并 */

        /* 伙伴空闲：把它从当前阶链表摘下来，合并升级！ */
        list_del(&buddy->lru);
        zone->free_area[order].nr_free--;
        rmv_page_order(buddy);
        combined_idx = __find_combined_index(page_idx, order);
        page = page + (combined_idx - page_idx);
        page_idx = combined_idx;
        order++;
    }
    set_page_order(page, order);
    list_add(&page->lru, &zone->free_area[order].free_list[migratetype]);
    zone->free_area[order].nr_free++;
}
```

**手算一步看懂异或魔法**：假设页框 10（`order = 0`）正在释放，而周围的页 11、`[8..9]`、`[12..15]`、`[0..7]` 恰好都处于空闲状态。看看 `while` 循环如何仅凭 4 轮位运算把它们一路合体成 16 页的 `order = 4` 大块：

| 循环轮次 | 当前 `order` | 当前 `page_idx`（二进制） | `buddy_idx = page_idx ^ (1 << order)` | 偏移 `buddy_idx - page_idx` | 合并后 `combined_idx` | 合并结果区间 |
| :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| 第 1 轮 | `0` | `10` (`1010`) | `11` (`1011`) | `+1`（右侧伙伴） | `10` (`1010`) | `[10..11]`（2 页） |
| 第 2 轮 | `1` | `10` (`1010`) | `8` (`1000`) | `-2`（左侧伙伴） | `8` (`1000`) | `[8..11]`（4 页） |
| 第 3 轮 | `2` | `8` (`1000`) | `12` (`1100`) | `+4`（右侧伙伴） | `8` (`1000`) | `[8..15]`（8 页） |
| 第 4 轮 | `3` | `8` (`1000`) | `0` (`0000`) | `-8`（左侧伙伴） | `0` (`0000`) | `[0..15]`（16 页） |

当 `order` 升到 `4` 时，若伙伴 `[16..31]` 正在使用，`page_is_buddy()` 返回 `0`，循环退出，内核只需把首页 `page[0]` 的 `private` 写成 `4`、置位 `PG_buddy` 并挂入 `free_area[4]` 即可大功告成！

---

## 四、本机终端小观察（Zero-Setup Hands-on Peek）

不需要任何内核模块或额外工具，在任意 Linux 终端中都可以直接“透视”当前正在运行的伙伴系统与反碎片分组状态。

### 1. 观察各内存域 11 个阶的实时空闲块数

```bash
cat /proc/buddyinfo
```

代表性输出：

```text
Node 0, zone      DMA      0      0      0      0      0      0      0      0      1      1      2
Node 0, zone    DMA32    507     56     83     53     31     18     12     10      4      9    785
Node 0, zone   Normal  26965  56899  30152  12159   4824   1667    443    378    232    151   8599
```

**解读技巧**：
- 每一行对应一个 `NUMA Node` 下的一个 `Zone`，右侧 11 列从左到右依次对应 `order = 0` 到 `order = 10` 的 `free_area[order].nr_free`。
- 例如 `zone Normal` 最后一列是 `8599`，代表当前还有 $8599 \times 4\text{ MiB} \approx 33.6\text{ GiB}$ 的完整 4 MiB 连续大块；如果某台高负载服务器的前几列数字很大，但后几列全变成 `0`，就说明发生了严重的**外部碎片**。

### 2. 透视反碎片核心：按迁移类型分组的空闲页分布

```bash
sudo cat /proc/pagetypeinfo | head -n 25
```

代表性输出：

```text
Page block order: 9
Pages per block:  512

Free pages count per migrate type at order       0      1      2      3      4      5      6      7      8      9     10
Node    0, zone      DMA, type    Unmovable      0      0      1      1      1      1      1      1      1      1      0
Node    0, zone      DMA, type      Movable      3      5      6      3      5      2      2      2      0      0      0
Node    0, zone    DMA32, type    Unmovable     44     37     29      1      2      0      1      1      0      1      0
Node    0, zone    DMA32, type  Reclaimable     18     29      3      4      1      0      0      0      1      1      0
Node    0, zone    DMA32, type      Movable      0      0    191    111     68     26     21     13      7      1    500
```

观察 `DMA32` 这一段，反碎片设计的威力一目了然：`Unmovable` 领地里几乎全是低阶碎块（`order 10` 为 `0`），但正是因为内核把不可移动的“铁钉”牢牢隔离在了那里，旁边的 `Movable` 领地才得以完好保留了 **500 个 4 MiB 的满阶大块**！

> [!NOTE]
> 在现代 64 位 Linux（5.x/6.x）上，`/proc/pagetypeinfo` 默认设为仅 root 可读（防止普通用户通过物理页布局推算内核地址），且输出中可能多出 `CMA`（连续内存分配器）或 `HighAtomic` 等后续演进的迁移类型；另外 x86-64 下 2 MiB 巨页对应的 `Page block order` 为 `9`（512 页），这些都是 2.6.24 反碎片框架的自然延续。

---

## 五、双书伴读导航（Dual-Book Reading Guide）

- **主干必读（《深入 Linux 内核架构》第 3 章）**
  - `3.5.1 伙伴系统的结构`：掌握 `free_area[]` 与 `MAX_ORDER` 的基本组织（重点看**图 3-22**）。
  - `3.5.2 避免碎片`：2.6.24 最具含金量的反碎片机制精髓，理解 `MIGRATE_TYPES`、`fallbacks`、`pageblock_flags` 与 `ZONE_MOVABLE`（重点看**图 3-25**、**图 3-26**）。
  - `3.5.4 分配器 API`：熟记 `GFP_KERNEL`、`GFP_ATOMIC`、`GFP_HIGHUSER_MOVABLE` 等常用掩码组合及 `gfp_zone()` 映射规律。
  - `3.5.5 分配页` 与 `3.5.6 释放页`：通读 `__alloc_pages()` 的快慢速路径切换、`buffered_rmqueue()` 的 PCP 拦截、`expand()` 分裂（**图 3-34**）以及 `__free_one_page()` 的异或合并（**图 3-36**）。
- **初读可略过**
  - `3.5.3 初始化内存域和结点数据结构` 中冗长的 `free_area_init_core` 与各体系结构早期内存探测胶水代码，初学只需知道它把所有页先标记为 `MIGRATE_MOVABLE` 并挂入伙伴链表即可。
  - `3.5.5` 中关于 `cpuset` NUMA 硬墙/软墙检查以及复合页（`__GFP_COMP`）尾页 `lru` 复用的细枝末节，可留待后续专题再读。
- **底层补漏（《深入理解 Linux 内核（第 3 版）》第 8 章）**
  - `伙伴系统算法`、`每 CPU 页框高速缓存`、`管理区分配器`、`释放一组页框`：文字极其精炼，适合对照理解 2.6.11 到 2.6.24 的演进——例如 2.6.11 用 `PG_private` 标识伙伴且 `free_list` 只有单链表，2.6.24 演进为专用 `PG_buddy` 标志与 `free_list[MIGRATE_TYPES]`；同时 `per_cpu_pages` 在 2.6.24 移除了 `low` 水印，改为空时即触发 `batch` 批量填充。

---

## 六、自测思考题（Checkpoints）

### 思考题 1：为什么常规分配从小阶到大阶找，而反碎片回退却偏偏从大阶往小阶“偷”？

在 `__rmqueue_smallest()` 中循环是 `for (current_order = order; current_order < MAX_ORDER; ++current_order)`，而在 `__rmqueue_fallback()` 中循环却反过来写成了 `for (current_order = MAX_ORDER - 1; current_order >= order; --current_order)`。请从反碎片的角度解释这一“反直觉”设计的深层原因。

<details>
<summary>💡 点击展开参考解析</summary>

1. **常规路径（同类型内部）**：所有页都属于同一种可移动性，不存在“不同类型互相污染”的风险。此时优先找**刚好够用的最小块**，是为了尽可能把珍贵的高阶连续大块完整保留下来，满足未来可能到来的大内存或大页请求。
2. **回退路径（跨类型盗取）**：此时不得不把比如 `UNMOVABLE` 的页塞进 `MOVABLE` 领地。如果按常规去偷一个 `order = 0` 的单页，相当于在别人一整块 4 MiB 的可移动领地里钉进了一颗拔不掉的铁钉——不仅这 4 MiB 立刻废掉无法再合并，而且下一次 `UNMOVABLE` 申请时可能又会跑到另一块 `MOVABLE` 领地去钉第二颗钉子，导致碎片像瘟疫一样蔓延。
3. **整块割让止损**：因此内核反其道而行之，**宁可一次偷走对方最大的一整块（最好直接覆盖整个 `pageblock`）**，并把剩余空闲页一并划归 `UNMOVABLE` 名下。这样既“圈定”了污染边界，又为后续的不可移动分配备足了粮草，最大化保护了 `MOVABLE` 其余大块领地的纯洁性。

</details>

### 思考题 2：如果页 10（`order = 0`）释放时，页 11 正好也是空闲的，但页 11 属于 `[8..11]` 这个 `order = 2` 的空闲块，会被误合并吗？

<details>
<summary>💡 点击展开参考解析</summary>

**绝对不会，而且这里有双重保险！**

1. **第一重（逻辑上不可能同时成立）**：如果 `[8..11]` 是一个空闲的 `order = 2` 块，那页 10 自己就已经在 `[8..11]` 里处于空闲状态，不可能再被重复释放（除非内核出现了严重的 double-free Bug）。
2. **第二重（`page_is_buddy()` 的元数据校验）**：伙伴系统只在每个空闲块的**首页**设置 `PG_buddy` 标志并在 `page->private` 中记录该块的 `order`。即便我们考虑更一般的场景——比如释放一个 `order = 1` 的块 `[8..9]` 时，它的 `order = 1` 伙伴块起始于页 10（`8 ^ 2 = 10`）；此时若页 10 恰好是一个空闲的 `order = 0` 单页（`PG_buddy == 1` 且 `private == 0`），而相邻的页 11 仍在被使用中——`page_is_buddy(page, buddy, order)` 会严格检查 `PageBuddy(buddy) && page_order(buddy) == order`（发现 `0 != 1`）。只有对方既是空闲块首页、且阶数**完全相等**时才允许合并，彻底杜绝了误吞在用页或跨阶错位合并。

</details>

### 思考题 3：既然 PCP（每 CPU 页框高速缓存）极大缓解了 `zone->lock` 竞争，为什么只缓存 `order == 0` 的单页，而不把 `order = 1, 2, 3` 也塞进 PCP？

<details>
<summary>💡 点击展开参考解析</summary>

这是典型的**空间成本、碎片风险与收益分布**之间的工程权衡：

1. **80/20 收益法则**：操作系统中绝大多数高频页框分配（缺页异常、文件 Page Cache、大多数单页 Slab）都是 `order == 0` 的单页请求；高阶分配（`order > 0`）出现频率低得多，对 `zone->lock` 的争抢远不如单页严重。
2. **防止高阶内存被“私有囤积”**：如果 64 核机器上每个 CPU 都在自己的 PCP 里囤积一批 `order = 2` 或 `order = 3` 的连续大块，大量珍贵的连续物理内存会被锁死在各个 CPU 的私有缓存里无法共享，导致其他 CPU 申请高阶块时明明全局不缺内存却触发慢速回收甚至分配失败。
3. **妨碍伙伴合并**：停留在 PCP 里的页是不参与伙伴系统合并的（惰性合并）。单页囤积一小批（`batch`）影响有限，一旦把多阶块也囤在 PCP，会严重阻碍相邻大块合并成更高阶（如 4 MiB）的连续块。

</details>

---

> 📚 **课程导航**：[上一课：03-2 物理内存组织层级](./03-2-node-zone-and-page.md) | [返回总目录](../../README.md) | [下一课：03-4 vmalloc 与高端内存映射](./03-4-vmalloc-and-highmem-mapping.md)

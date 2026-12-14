> 📚 **课程导航**：[上一课：18-1 Swap 区与 Swap Cache](./18-1-swap-area-and-swap-cache.md) | [返回总目录](../../README.md) | [下一课：18-3 kswapd、直接回收与 Shrinker](./18-3-kswapd-and-direct-reclaim.md)

# 18-2 经典双链表近似 LRU 算法：active_list 与 inactive_list

> **课程元数据**
> - **预计阅读时间**：25 分钟
> - **内核版本基准**：`Linux 2.6.24`（主干架构）/ `Linux 2.6.11`（PFRA 状态机与底层实现对照）
> - **核心关键词**：`active_list`、`inactive_list`、`PG_active`、`PG_referenced`、`mark_page_accessed`、`page_referenced`、`lru_cache_add`、`isolate_lru_pages`、`shrink_zone`、`swap_tendency`

---

## 一、核心矛盾与设计取舍（Why Before How）

当物理内存告急时，内核必须从数以百万计的已分配页框中挑出“最不常用”的一批加以回收。教科书里最经典的算法是 **LRU（Least Recently Used，最近最少使用）**：维护一条全局双向链表，每次访问某页时就把它挪到链表头部，回收时直接淘汰链表尾部。

但把教科书方案直接搬进 Linux 内核，会立刻撞上三堵无法逾越的工程高墙：

1. **硬件不支持精确访问时间戳**：x86 等主流处理器并不会在每次内存读写时通知操作系统，更不会给每个页框维护访问计数器。MMU 硬件能提供的唯一线索，只有页表项（PTE）里的 **1 个 `Accessed`（A）标志位**——只要页被读/写过，硬件自动置 1，且后续重复访问不会产生任何额外信息；只有软件主动清零并再次巡检，才能粗略感知该页“近期是否被碰过”。
2. **单链表 LRU 存在致命的“缓存污染（Cache Pollution）”**：假设系统里跑着高频数据库热数据，此时管理员执行一次 `cp` 或 `grep -r` 顺序扫描一个 10 GB 的大日志文件。在单链表 LRU 下，这些只读一次就再也不用的冷文件页会被疯狂插到链表头部，瞬间把原本炙手可热的数据库工作集全部挤出链表尾部并换出磁盘，导致系统性能断崖式下跌。
3. **全局链表锁竞争灾难**：哪怕退一步只用软件近似 LRU，如果每次文件读取或内存回收都直接争抢内存域的全局自旋锁 `zone->lru_lock`，在多核 SMP 机器上，页面回收期间又涉及反向映射（rmap）、锁页甚至磁盘 I/O（可能睡眠），持锁操作会让所有 CPU 彻底卡死在自旋等待中。

面对这三大矛盾，Linux 2.6 给出了极其优雅的三重工程取舍：

- **双链表近似 LRU + “二次机会”双标志位状态机**：每个内存域（`struct zone`）维护 **`active_list`（活跃链表）** 与 **`inactive_list`（非活跃链表）**，配合页描述符中的 **`PG_active`** 和 **`PG_referenced`** 两个标志位。新读入的文件页默认只进 `inactive_list` 的 `(0, 0)` 状态，必须经过**两次访问命中**才能晋升 `active_list`——一次性的顺序大文件扫描永远只能停留在 `inactive_list` 内部流转并被快速淘汰，彻底免疫缓存污染；同理，活跃页在降级前也享有“二次机会”，避免因偶发扫描抖动而在两条链表间反复横跳。
- **Per-CPU `pagevec` 批处理缓冲（LRU Cache）**：新页不直接抢 `zone->lru_lock`，而是先暂存在每 CPU 专属的长度为 14 的页向量（`lru_add_pvecs`）中，攒满 14 页再一次性加锁批量入链，大幅削减锁竞争。
- **先隔离（Isolate）、再放锁回收**：在 `shrink_active_list()` 与 `shrink_inactive_list()` 中，内核只短暂持有 `zone->lru_lock`，通过 `isolate_lru_pages()` 从链表**尾部**摘取一批（默认 `SWAP_CLUSTER_MAX = 32` 页）到栈上局部链表，立刻释放自旋锁，随后在无锁状态下从容完成反向映射巡检、解除映射与异步/同步磁盘回写。

---

## 二、全景可视化图解（Mermaid Visual Map）

### 图 1：双链表 LRU 拓扑、Per-CPU 缓冲与“先隔离、后放锁”架构

```mermaid
flowchart LR
    subgraph CPU_CACHE["每 CPU LRU 缓冲 (无需 lru_lock)"]
        P1["lru_add_pvecs (14 页)"]
        P2["lru_add_active_pvecs (14 页)"]
    end

    subgraph ZONE_LRU["struct zone 全局双链表 (由 zone->lru_lock 保护)"]
        INACT["inactive_list (头部插入, 尾部最冷)"]
        ACT["active_list (头部插入, 尾部最老)"]
    end

    subgraph LOCAL_WORK["局部临时链表 (已释放 lru_lock, 可安全阻塞/IO)"]
        LHOLD["l_hold (shrink_active_list 筛选)"]
        PLIST["page_list (shrink_inactive_list 回收)"]
        BUDDY["Buddy 伙伴系统 (释放空闲页框)"]
    end

    P1 -->|"满14页或 lru_add_drain()"| INACT
    P2 -->|"满14页或 lru_add_drain()"| ACT
    INACT -->|"mark_page_accessed() 二次命中晋升"| ACT
    ACT -->|"短持锁: isolate_lru_pages() 从尾部摘取"| LHOLD
    LHOLD -->|"仍活跃 / swap_tendency 不足 -> 放回头部"| ACT
    LHOLD -->|"老化降级 -> 移入头部"| INACT
    INACT -->|"短持锁: isolate_lru_pages() 从尾部摘取"| PLIST
    PLIST -->|"shrink_page_list() 成功释放"| BUDDY
    PLIST -->|"不可回收/回写中 -> 放回对应头部"| INACT
```

### 图 2：`(PG_active, PG_referenced)` 四态“二次机会”状态机

```mermaid
flowchart TD
    S00["状态 (0, 0): inactive_list 且未引用"]
    S01["状态 (0, 1): inactive_list 且已引用"]
    S10["状态 (1, 0): active_list 且未引用"]
    S11["状态 (1, 1): active_list 且已引用"]
    RECLAIM["回收释放 -> 伙伴系统"]

    NEW_FILE["文件页首次读入: lru_cache_add()"] --> S00
    NEW_ANON["匿名页/换入页: lru_cache_add_active()"] --> S10

    S00 -->|"第1次 mark_page_accessed()"| S01
    S01 -->|"第2次 mark_page_accessed(): activate_page()"| S10
    S10 -->|"mark_page_accessed()"| S11

    S11 -->|"第1次扫描: page_referenced() 清零引用位"| S10
    S10 -->|"第2次扫描: shrink_active_list() 降级"| S00
    S01 -->|"未再命中且扫描: page_referenced() 清零"| S00
    S00 -->|"shrink_inactive_list() -> shrink_page_list()"| RECLAIM
```

> [!TIP]
> 观察图 2 的对称性：一个刚读入的冷页从 `(0, 0)` 晋升到 `active_list` 需要**连续两次** `mark_page_accessed()`（中间没有被扫描清零）；而一个热点页从 `(1, 1)` 降级回 `inactive_list` 也需要**连续两次**老化扫描（中间没有再次被访问）。这就是“进门需二次证明，出门给二次机会”的精髓。

---

## 三、核心数据结构与源码切片精讲（Curated Code Tour）

### 切片 1：内存域 LRU 链表、Per-CPU 缓冲与状态机核心函数

> 源码坐标：
> - [`include/linux/mmzone.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/mmzone.h)（`struct zone`）
> - [`mm/swap.c`](https://elixir.bootlin.com/linux/v2.6.24/source/mm/swap.c)（`lru_cache_add` / `mark_page_accessed`）

```c
/* include/linux/mmzone.h */
struct zone {
    ...
    spinlock_t              lru_lock;
    struct list_head        active_list;      /* 活跃页链表 */
    struct list_head        inactive_list;    /* 非活跃页链表 */
    unsigned long           nr_scan_active;   /* 累计待扫描活跃页数 */
    unsigned long           nr_scan_inactive; /* 累计待扫描非活跃页数 */
    unsigned long           pages_scanned;    /* 自上次回收以来扫描的总页数 */
    atomic_long_t           vm_stat[NR_VM_ZONE_STAT_ITEMS]; /* 含 NR_ACTIVE / NR_INACTIVE */
    ...
};

/* mm/swap.c */
static DEFINE_PER_CPU(struct pagevec, lru_add_pvecs) = { 0, };

void fastcall lru_cache_add(struct page *page)
{
    struct pagevec *pvec = &get_cpu_var(lru_add_pvecs);

    page_cache_get(page);
    if (!pagevec_add(pvec, page))     /* 返回剩余空位，0 表示已满 14 页 */
        __pagevec_lru_add(pvec);      /* 批量加 lru_lock 挂入各自 zone->inactive_list */
    put_cpu_var(lru_add_pvecs);
}

void fastcall mark_page_accessed(struct page *page)
{
    if (!PageActive(page) && PageReferenced(page) && PageLRU(page)) {
        activate_page(page);          /* 从 inactive_list 移至 active_list 并置 PG_active */
        ClearPageReferenced(page);    /* 清 PG_referenced，进入 (1, 0) 状态 */
    } else if (!PageReferenced(page)) {
        SetPageReferenced(page);      /* (0,0)->(0,1) 或 (1,0)->(1,1) */
    }
}
```

#### 核心字段与机制解析

| 符号 / 字段 | 归属 | 工程职责 |
| :--- | :--- | :--- |
| `zone->active_list` / `inactive_list` | `struct zone` | 两条按内存域隔离的双向循环链表，新页统一从**头部**插入，老化页自然沉淀到**尾部**。 |
| `lru_add_pvecs` (`PAGEVEC_SIZE = 14`) | Per-CPU 变量 | 延迟入链缓冲区。`get_cpu_var()` 禁用内核抢占，攒满 14 页后由 `__pagevec_lru_add()` 一次性抢锁提交。 |
| `lru_cache_add()` vs `lru_cache_add_active()` | `mm/swap.c` | 普通文件页缓存（如 `do_generic_mapping_read`）走前者进 `inactive_list`；匿名页缺页（`do_anonymous_page`）与 Swap 换入（`read_swap_cache_async`）直接走后者进 `active_list`。 |
| `mark_page_accessed()` | `mm/swap.c` | 仅用 7 行代码实现四态机的正向推进：首次命中置 `PG_referenced`；二次命中时调用 `activate_page()` 晋升并清除 `PG_referenced`。 |

---

### 切片 2：`shrink_zone()` 批量调度与 `isolate_lru_pages()` 锁隔离

> 源码坐标：[`mm/vmscan.c`](https://elixir.bootlin.com/linux/v2.6.24/source/mm/vmscan.c)（`shrink_zone` / `isolate_lru_pages`）

```c
/* mm/vmscan.c */
static unsigned long shrink_zone(int priority, struct zone *zone,
                                 struct scan_control *sc)
{
    unsigned long nr_active, nr_inactive, nr_to_scan;
    unsigned long nr_reclaimed = 0;

    /* 按优先级 priority (12->0) 计算本轮应扫描比例：1 / 2^priority */
    zone->nr_scan_active +=
        (zone_page_state(zone, NR_ACTIVE) >> priority) + 1;
    nr_active = zone->nr_scan_active;
    if (nr_active >= sc->swap_cluster_max)      /* 默认 32 页阈值 */
        zone->nr_scan_active = 0;
    else
        nr_active = 0;                          /* 不足一批则先欠账累计 */

    zone->nr_scan_inactive +=
        (zone_page_state(zone, NR_INACTIVE) >> priority) + 1;
    nr_inactive = zone->nr_scan_inactive;
    if (nr_inactive >= sc->swap_cluster_max)
        zone->nr_scan_inactive = 0;
    else
        nr_inactive = 0;

    while (nr_active || nr_inactive) {
        if (nr_active) {
            nr_to_scan = min(nr_active, (unsigned long)sc->swap_cluster_max);
            nr_active -= nr_to_scan;
            shrink_active_list(nr_to_scan, zone, sc, priority);
        }
        if (nr_inactive) {
            nr_to_scan = min(nr_inactive, (unsigned long)sc->swap_cluster_max);
            nr_inactive -= nr_to_scan;
            nr_reclaimed += shrink_inactive_list(nr_to_scan, zone, sc);
        }
    }
    return nr_reclaimed;
}
```

#### 逐步走读：为什么要“攒够 32 页再扫描”与“隔离摘链”？

1. **渐进扫描优先级（`priority` 从 12 递减到 0）**：内存压力轻时（`priority = 12`），每次只扫描链表总长度的 `1/4096`；若回收不足，外层循环逐步降低 `priority` 值，直到 `priority = 0` 时扫描整条链表。公式末尾 `+ 1` 是为了防止链表页数少于 `2^priority` 时右移归零，保证迟早能推进扫描。
2. **批处理门槛（`SWAP_CLUSTER_MAX = 32`）**：如果本轮算出的扫描数不足 32 页，就先记账在 `zone->nr_scan_active` / `zone->nr_scan_inactive` 里，等下次调用凑够 32 页再一次性启动扫描，避免频繁加锁做零碎操作。
3. **隔离与集中回收（`isolate_lru_pages`）**：进入 `shrink_active_list()` 或 `shrink_inactive_list()` 后，内核先调用 `lru_add_drain()` 把当前 CPU 缓冲的页刷进全局链表，再加锁调用 `isolate_lru_pages()`：
   - 从目标 LRU 链表**尾部**（最久未访问）摘下最多 `nr_to_scan` 页，清除 `PG_lru` 标志并递增页引用计数（防止并发释放），移入调用者栈上的局部链表（`l_hold` 或 `page_list`）。
   - 如果 `sc->order > 0`（高阶连续内存分配请求），`isolate_lru_pages()` 还会顺手启动**集中回收（Lumpy Reclaim）**：以当前摘到的页作为标记页（tag page），按 `1 << order` 对齐算出其物理相邻的页帧号区间 `[pfn, end_pfn)`，把相邻的在链页一并隔离出来（高阶紧缺时甚至通过 `ISOLATE_BOTH` 连相邻活跃页也一起摘），大幅提升凑出连续物理页块的成功率。
   - 摘完立刻 **`spin_unlock_irq(&zone->lru_lock)`**！此后对这批页的所有耗时检查和 I/O 都不再阻塞其他 CPU。

---

### 切片 3：`shrink_active_list()` 中的交换倾向与活跃页降级筛选

> 源码坐标：[`mm/vmscan.c`](https://elixir.bootlin.com/linux/v2.6.24/source/mm/vmscan.c)（`shrink_active_list`）

```c
/* mm/vmscan.c：shrink_active_list() 核心逻辑精简 */
distress = 100 >> min(zone->prev_priority, priority);
mapped_ratio = ((global_page_state(NR_FILE_MAPPED) +
                 global_page_state(NR_ANON_PAGES)) * 100) / vm_total_pages;
swap_tendency = mapped_ratio / 2 + distress + sc->swappiness;

/* 若 active 与 inactive 长度严重失衡，适当增加交换倾向 */
imbalance  = zone_page_state(zone, NR_ACTIVE);
imbalance /= zone_page_state(zone, NR_INACTIVE) + 1;
imbalance *= (vm_swappiness + 1);
imbalance /= 100;
imbalance *= mapped_ratio;
imbalance /= 100;
swap_tendency += imbalance;

if (swap_tendency >= 100)
    reclaim_mapped = 1;

/* 释放 zone->lru_lock 后，在局部链表 l_hold 上从容分类 */
while (!list_empty(&l_hold)) {
    cond_resched();                      /* 无自旋锁保护，可安全让出 CPU */
    page = lru_to_page(&l_hold);
    list_del(&page->lru);
    if (page_mapped(page)) {             /* page->_mapcount >= 0，属于用户态进程映射 */
        if (!reclaim_mapped ||
            (total_swap_pages == 0 && PageAnon(page)) ||
            page_referenced(page, 0)) {  /* 查 PG_referenced 与所有 PTE 的 Accessed 位 */
            list_add(&page->lru, &l_active);
            continue;
        }
    }
    list_add(&page->lru, &l_inactive);   /* 未映射页或已老化映射页，全部降级 */
}
```

#### 关键设计洞察

1. **优先保进程工作集、优先砍页缓存**：公式 `swap_tendency = mapped_ratio / 2 + distress + swappiness + imbalance` 是 Linux 2.6 控制“回收文件缓存 vs 换出匿名/映射页”的调谐器。只有当 `swap_tendency >= 100` 时才置位 `reclaim_mapped = 1`。当管理员把 `/proc/sys/vm/swappiness` 设为 `0` 时，除非系统极度紧缺（`distress` 飙升到 100），否则用户态映射页几乎不会被降级换出；若设为 `100`，则每次都会考虑换出映射页。
2. **反查硬件 `Accessed` 位（`page_referenced()`）**：在 `mm/rmap.c` 中，`page_referenced(page, is_locked)` 会先 `TestClearPageReferenced(page)` 消耗并清零软件标志，再借助反向映射（`page_referenced_anon` / `page_referenced_file`）遍历所有映射该页的进程页表项，检查并清零硬件 `_PAGE_BIT_ACCESSED` 位。只要软件位或任意一个 PTE 的硬件 A 位为 1，就返回正数——该页获得**二次机会**，被放回 `l_active` 头部；否则降级至 `l_inactive`。
3. **不活跃页的最终归宿（`shrink_inactive_list()` -> `shrink_page_list()`）**：从 `inactive_list` 尾部隔离出的页会交给 `shrink_page_list()` 处理：若发现页又被引用过且属于活跃映射则重新激活；若是匿名页且尚无交换槽位则先调用 `add_to_swap()` 加入 Swap Cache；若有进程映射则通过 `try_to_unmap()` 解除所有 PTE 并写入 swap 标识；若是脏页则调用 `pageout()` 发起异步回写（直接回收高阶内存失败时还会 `congestion_wait()` 后补一次同步回写 `PAGEOUT_IO_SYNC`）；最终干净且脱离映射的页通过局部 `pagevec` 批量归还伙伴系统。

---

## 四、本机终端小观察（Zero-Setup Hands-on Peek）

### 实验 1：实时观察内核双 LRU 链表的内存规模

在任意 Linux 终端运行以下只读命令，即可直接看到当前系统 `Active` 与 `Inactive` 链表的总内存大小：

```bash
grep -E "^(Active|Inactive):" /proc/meminfo
```

代表性输出如下：

```text
Active:          6403624 kB
Inactive:       12725564 kB
```

如果你此时用 `cat` 或 `grep` 顺序读取一个几百 MB 的大文件，再次运行上述命令，会观察到 `Inactive` 显著上涨，而 `Active` 几乎纹丝不动——这正是“首次读入只进 `inactive_list`，免疫单次顺序扫描污染”的直观证据。

> [!NOTE]
> 在现代 64 位 Linux（2.6.28 及以后）的 `/proc/meminfo` 中，除了总计行 `Active:` 和 `Inactive:` 外，还拆分出了 `Active(anon)`、`Inactive(anon)`、`Active(file)`、`Inactive(file)` 四行（因为后续内核把匿名页与文件页拆分成了两组独立的双链表），但“活跃/非活跃两级隔离 + 二次机会状态机”的核心思想完全一脉相承。

### 实验 2：手工推演 `(PG_active, PG_referenced)` 全生命周期状态迁移

假设我们跟踪一个被用户进程通过 `mmap()` 映射（且在内存压力下 `reclaim_mapped == 1`）的普通文件页 `P`，从首次读入到最终被回收的完整轨迹：

1. **首次读入文件页**：内核调用 `add_to_page_cache_lru()` -> `lru_cache_add(P)` -> 刷入 `zone->inactive_list` 头部。此时状态为 **`(0, 0)`**。
2. **单次扫描场景（如 `cp` 读完即弃）**：内核在读路径调用 1 次 `mark_page_accessed(P)`，状态变为 **`(0, 1)`**，但仍留在 `inactive_list`！之后再无访问，随着时间推移 `P` 滑落到 `inactive_list` 尾部，回收扫描调用 `page_referenced(P)` 将 `PG_referenced` 清零回到 **`(0, 0)`**，下一轮即被迅速回收，**全程未污染 `active_list`**。
3. **热点工作集场景（再次命中）**：在 `P` 处于 `(0, 1)` 时迎来第 2 次 `mark_page_accessed(P)`，触发 `activate_page(P)` 移入 `active_list` 头部并清零引用位，状态变为 **`(1, 0)`**。
4. **持续高频访问**：再次被访问（置位硬件 PTE `Accessed` 位或 `PG_referenced`），进入最稳固的 **`(1, 1)`** 状态。
5. **热度退去后的逆向老化（二次机会）**：
   - 第 1 次老化扫描：`shrink_active_list()` 从 `active_list` 尾部摘下 `P`。由于 `page_mapped(P)` 为真且 `reclaim_mapped == 1`，进入 `if (page_mapped(page))` 分支调用 `page_referenced(P, 0)`，发现硬件访问位/`PG_referenced` 非零并清零 -> `P` 获得第二次机会，放回 `active_list` 头部，状态退回 **`(1, 0)`**。（*细微差异提示*：若 `P` 仅被 `read()` 读过而从未被 `mmap()` 映射，`page_mapped(P)` 为假，则会跳过该 `if` 分支直接降级到 `inactive_list` 头部并保留 `PG_referenced` 为 `(0, 1)`，在 `inactive_list` 中享受第二次机会。）
   - 第 2 次老化扫描：若期间仍无访问，`shrink_active_list()` 再次摘下 `P`，`page_referenced(P, 0)` 返回 0 -> 清除 `PG_active` 并降级至 `inactive_list` 头部，状态变为 **`(0, 0)`**。
   - 最终淘汰：`P` 滑落到 `inactive_list` 尾部，被 `shrink_inactive_list()` -> `shrink_page_list()` 摘除并释放回伙伴系统。

---

## 五、双书伴读导航（Dual-Book Reading Guide）

- **主干必读（《深入 Linux 内核架构》）**：
  - **第 18 章 18.1.3 节《页交换算法》**：理解“第二次机会”与经典 LRU 的理论渊源。
  - **第 18 章 18.6.1~18.6.3 节《页面回收：概述、数据结构、确定页的活动程度》**：重点精读图 18-12（Per-CPU LRU 缓存到全局链表）与图 18-13（`PG_active` 与 `PG_referenced` 状态迁移图）。
  - **第 18 章 18.6.4~18.6.7 节《收缩内存域、隔离 LRU 页和集中回收、收缩活动页链表、回收不活动页》**：重点理解 `shrink_zone()` 的优先级移位、`isolate_lru_pages()` 的锁隔离，以及 `swap_tendency` 公式。
- **初读可略过**：
  - 18.6.5 节中关于 `pfn_valid_within()` 内存域空洞与跨区边界检查的细枝末节；
  - 18.6.7 节中 `shrink_page_list()` 处理 VFS `buffer_head` 私有数据（`try_to_release_page`）以及非线性映射的边角分支。
- **底层补漏（《深入理解 Linux 内核（第 3 版）》）**：
  - **第 17 章《回收页框》→《PFRA 实现》下的《最近最少使用（LRU）链表》《在 LRU 链表之间移动页》《mark_page_accessed() 函数》《page_referenced() 函数》《refill_inactive_zone() 函数》《shrink_zone() 函数》《shrink_cache() 函数》《shrink_list() 函数》**。
  - **版本函数名对照提示**：ULK3 基于 `2.6.11`，书中的 `refill_inactive_zone()`、`shrink_cache()`、`shrink_list()` 在 `2.6.24`（PLKA）中分别演进重命名为 `shrink_active_list()`、`shrink_inactive_list()` 和 `shrink_page_list()`，整体算法骨架与状态机完全一致，对照阅读效果极佳。

---

## 六、自测思考题（Checkpoints）

### 思考题 1
在 `mark_page_accessed()` 把一个页从 `inactive_list` 晋升到 `active_list` 时，为什么要顺手调用 `ClearPageReferenced(page)` 把 `PG_referenced` 清零（进入 `(1, 0)` 状态），而不是保留为 `(1, 1)`？

<details>
<summary>💡 点击展开参考解析</summary>

如果晋升时直接进入 `(1, 1)`，那么一个仅仅被访问了 2 次的页，就立刻享受到了和被访问了上千次的超级热点页一样的“最高保护等级”（需要连续 2 轮 `shrink_active_list()` 扫描才能降级）。

将其清零为 `(1, 0)` 后，该页虽然已经进入 `active_list` 获得了初步保护，但如果之后再也没有访问，经过 **1 轮** `active_list` 扫描就会平滑降级回 `inactive_list`；只有当它进入 `active_list` 后**再次被访问**，才会升级为 `(1, 1)` 获得完整的“二次机会”保护。这种设计让热度分级更平滑，避免偶发两次命中的页长期霸占活跃链表。

</details>

### 思考题 2
为什么 `lru_cache_add()` 要先用 `get_cpu_var(lru_add_pvecs)` 把页放进 Per-CPU 的 `pagevec` 数组，而不是直接加锁插入 `zone->inactive_list`？而在 `shrink_active_list()` 开始扫描前，又为什么要先调用一次 `lru_add_drain()`？

<details>
<summary>💡 点击展开参考解析</summary>

1. **为什么用 Per-CPU `pagevec`**：文件读取和缺页异常是极高频路径，如果每读入 1 个 4 KB 页就去抢一次全局的 `zone->lru_lock`，在多核系统上会造成严重的缓存行乒乓效应（Cache Line Bouncing）和自旋锁争用。攒满 `PAGEVEC_SIZE`（14）页再一次性批量加锁提交，可以把锁争用频率直接降低一个数量级。
2. **为什么要先 `lru_add_drain()`**：页向量里暂存的页虽然已经分配并在页缓存中，但尚未挂入全局的 `active_list` / `inactive_list`（`PG_lru` 也未置位）。在内存回收开始隔离页面前调用 `lru_add_drain()`，可以把当前 CPU 缓冲区里滞留的页强制刷入全局 LRU 链表，避免这些可回收页“隐身”在本地缓冲区里而漏扫。

</details>

### 思考题 3
`isolate_lru_pages()` 把页从 `zone->inactive_list` 移到局部链表 `page_list` 并释放 `zone->lru_lock` 时，为什么不仅要清除 `PG_lru` 标志，还必须先把该页的引用计数（`page->_count`）加 1？

<details>
<summary>💡 点击展开参考解析</summary>

清除 `PG_lru` 标志可以防止其他内核路径（如 `activate_page()` 或另一个并发运行的 `kswapd`/直接回收线程）再次把这一页从 LRU 链表中摘走或移动。

但即使不在 LRU 链表上，该页仍然可能正被某个进程映射或挂在页缓存中。如果在我们释放 `zone->lru_lock` 之后、正在 `shrink_page_list()` 里检查这一页的过程中，原进程突然 `munmap()` 或 `unlink()` 释放了该页，它的引用计数就会归零并被直接还给伙伴系统，导致回收线程持有一个已经变成“野指针”的 `struct page`。提前给引用计数加 1，相当于回收线程自己“钉住”了这个页描述符的生命周期；等处理完毕放回 LRU 链表后，再通过 `pagevec_release()` 把这 1 次临时引用减掉。

</details>

---

> 📚 **课程导航**：[上一课：18-1 Swap 区与 Swap Cache](./18-1-swap-area-and-swap-cache.md) | [返回总目录](../../README.md) | [下一课：18-3 kswapd、直接回收与 Shrinker](./18-3-kswapd-and-direct-reclaim.md)

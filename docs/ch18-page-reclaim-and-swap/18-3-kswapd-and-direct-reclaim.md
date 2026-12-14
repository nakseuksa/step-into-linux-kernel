> 📚 **课程导航**：[上一课：18-2 双链表近似 LRU 算法](./18-2-two-list-lru-algorithm.md) | [返回总目录](../../README.md) | [下一课：19-1 内核 Audit 审计子系统](../ch19-audit/19-1-kernel-audit-subsystem.md)

# 18-3 后台回收 kswapd vs 直接回收、Shrinker 与换入缺页恢复

> ⏱️ **预计阅读时间**：25 分钟 | 🐧 **内核版本基准**：`Linux 2.6.24`（辅以 `Linux 2.6.11` 回收框架对比）
> 🔑 **核心关键词**：`kswapd`、`balance_pgdat`、`try_to_free_pages`、水位线（Watermark）、`vm.swappiness`、`struct shrinker`、`shrink_slab`、`do_swap_page`、Swap Token

---

## 一、核心矛盾与设计取舍（Why Before How）

上一课我们看清了 Linux 2.6 如何用双链表近似 LRU 给内存页分出冷热。但“知道该淘汰谁”只是第一步，真正棘手的是四个工程调度难题：**谁来发起回收、何时介入、优先踢掉谁、以及换出去的页再被访问时如何避免雪崩？**

先设想一个最朴素的教科书方案：**“等到物理内存彻底耗尽（空闲页归零）时，再让当前申请内存的进程停下来，同步扫描链表释放一批页。”** 这个方案在真实生产环境里会瞬间触发四重灾难：

1. **原子上下文直接崩溃**：网卡中断处理程序或持有自旋锁的内核路径使用 `GFP_ATOMIC` 申请内存，它们**绝对不能睡眠**，也无法等待磁盘回写。如果平时不留安全缓冲，空闲页归零时这类关键分配就会立刻失败。
2. **业务进程剧烈卡顿**：每次分配都要同步等磁盘 I/O 把脏页写回或换出，前台交互式进程响应延迟会从微秒级飙升到几十毫秒。
3. **内核对象缓存独霸内存**：Linux 除了缓存文件内容（Page Cache），还会用 Slab 缓存海量的 `dentry`（目录项）和 `inode`（索引节点）。如果回收引擎只盯着用 LRU 管起来的用户页，而不管 Slab 里的元数据缓存，跑一遍 `find /` 就能把几百 MB 内存吃干抹净。
4. **换入/换出死循环（Thrashing，页颠簸）**：内存极度吃紧时，进程 A 刚把工作集页换入，进程 B 发起分配又把进程 A 的页踢回磁盘；下一毫秒进程 A 缺页再换入，把进程 B 的页踢出去……系统 99% 的时间都耗在磁盘来回搬运上，没有任何进程能跑完。

面对这四个痛点，Linux 2.6 交出了一套环环相扣的四层组合拳：

- **双轨水位线联动（异步 `kswapd` + 同步直接回收）**：每个内存域（`struct zone`）划出 `pages_high`、`pages_low`、`pages_min` 三道水位线。空闲页跌破 `pages_low` 时，异步唤醒每 NUMA 节点专属守护线程 **`kswapd`** 在后台悄无声息地回收到 `pages_high`；只有分配速度猛到连 `kswapd` 都来不及补水、空闲页跌破 `pages_min` 时，才迫使申请进程自己停下来执行同步**直接回收（Direct Reclaim，`try_to_free_pages()`）**，用“惩罚分配者自身”的方式天然限流。
- **动态权重旋钮（`vm.swappiness`）**：丢弃干净文件页几乎零成本，而换出进程匿名页必须写盘且后续缺页代价极高。内核引入 `0 ~ 100`（默认 `60`）的 `vm.swappiness` 参与 `swap_tendency` 启发式公式，在“保留文件缓存”与“保护进程匿名工作集”之间灵活摇摆。
- **可插拔内核瘦身框架（`struct shrinker` + `shrink_slab()`）**：不把 VFS 细节硬编码进内存子系统，而是让 dentry、inode 等内核缓存各自注册回调函数，每次 LRU 扫描一定比例的页时，按同等比例给 Slab 对象缓存同步瘦身。
- **换入预读 + 全局唯一交换令牌（Swap Token）**：访问换出页触发 `do_swap_page()` 时，顺手把相邻槽位批量预读进 Swap Cache；同时在全系统仅颁发一枚**交换令牌（`swap_token_mm`）**，让持牌进程在回收扫描中暂时“免死”，保送它先跑完关键工作集，从而强行打破多进程互踢的颠簸僵局。

---

## 二、全景可视化图解（Mermaid Visual Map）

### 图 1：水位线双轨回收与 Shrinker 协同全景

```mermaid
flowchart TD
    Alloc["__alloc_pages() 发起页框分配"] --> CheckLow{"空闲页不低于 pages_low ?"}
    CheckLow -- "是（内存充裕）" --> FastPath["快速路径直接分配成功"]
    CheckLow -- "否（触及警告线）" --> WakeKswapd["wakeup_kswapd() 异步唤醒每节点 kswapd"]

    WakeKswapd --> CheckMin{"空闲页不低于 pages_min ?"}
    CheckMin -- "是（尚有缓冲）" --> AllocOK["直接分配成功，由 kswapd 后台补水"]
    CheckMin -- "否（极度紧缺）" --> DirectReclaim["同步直接回收: try_to_free_pages()"]

    subgraph KswapdPath["后台异步回收路径 (kswapd 守护线程)"]
        KLoop["kswapd() 主循环等待 kswapd_wait"] --> Bpgdat["balance_pgdat() 目标回收到 pages_high"]
    end

    subgraph DirectPath["同步直接回收路径 (当前分配进程)"]
        DirectReclaim --> Ttfp["try_to_free_pages() 目标释放至少 32 页"]
    end

    WakeKswapd -.-> KLoop

    subgraph CoreEngine["共享核心回收引擎 (priority 从 12 递减至 0)"]
        PrioLoop["优先级循环: 扫描比例 1 / 2^priority"]
        PrioLoop --> SZone["shrink_zone(): 结合 swappiness 扫描活动/不活动 LRU"]
        PrioLoop --> SSlab["shrink_slab(): 遍历全局 shrinker_list"]
        SSlab --> SDentry["shrink_dcache_memory() 瘦身目录项缓存"]
        SSlab --> SInode["shrink_icache_memory() 瘦身索引节点缓存"]
        SZone --> CongWait{"priority 小于 10 且有写拥塞?"}
        CongWait -- "是" --> CWait["congestion_wait() 短暂让出 CPU 等块层消化"]
    end

    Bpgdat --> PrioLoop
    Ttfp --> PrioLoop

    Ttfp --> CheckFail{"13 轮扫描后仍回收为 0 ?"}
    CheckFail -- "是" --> OOM["out_of_memory() 触发 OOM Killer 终止牺牲进程"]
    CheckFail -- "否" --> RetryAlloc["重新尝试伙伴系统分配"]
```

### 图 2：换入缺页恢复（`do_swap_page`）与交换令牌防颠簸流程

```mermaid
flowchart LR
    Fault["CPU 访问已换出页触发缺页异常"] --> PteFault["handle_pte_fault() 识别非空且 Present=0 的 PTE"]
    PteFault --> DoSwap["do_swap_page() 提取 swp_entry_t"]
    DoSwap --> Lookup{"lookup_swap_cache() 命中交换缓存?"}

    Lookup -- "命中（次缺页）" --> LockP["lock_page() 确认 I/O 完成"]
    Lookup -- "未命中（主缺页）" --> GrabToken["grab_swap_token() 竞争全局唯一 swap_token_mm"]
    GrabToken --> Readahead["swapin_readahead() 异步预读相邻 2^page_cluster 页"]
    Readahead --> ReadAsync["read_swap_cache_async() 提交目标页 BIO 读请求"]
    ReadAsync --> LockP

    LockP --> PostOps["mark_page_accessed() + 更新 PTE + page_add_anon_rmap()"]
    PostOps --> FreeSlot["swap_free() 递减槽位引用计数"]
    FreeSlot --> Done["返回用户态重新执行触发缺页的指令"]

    subgraph TokenGuard["交换令牌免死机制 (mm/rmap.c)"]
        RefCheck["page_referenced_one() 扫描评估页活跃度"]
        RefCheck --> HasTok{"目标页属于 swap_token_mm 且正持 mmap_sem?"}
        HasTok -- "是（且 priority 大于 0）" --> PretendRef["假装该页刚被访问 (referenced++)，留在活动链表"]
        HasTok -- "否" --> NormalCheck["按真实硬件访问位判断是否降级回收"]
    end

    GrabToken -. "更新全局指针 swap_token_mm" .-> HasTok
```

---

## 三、核心数据结构与源码切片精讲（Curated Code Tour）

### 切片 1：双轨回收调度器与 `vm.swappiness` 权重公式

- **源码位置**：[`mm/vmscan.c`](https://elixir.bootlin.com/linux/v2.6.24/source/mm/vmscan.c)（`kswapd()`、`balance_pgdat()`、`try_to_free_pages()`、`shrink_active_list()`）

`kswapd` 在系统启动时由 `kswapd_init()` 为每个 NUMA 节点创建一个名为 `kswapd0`、`kswapd1`……的内核线程。它平时安静地睡在节点的 `kswapd_wait` 等待队列上，一旦某个内存域空闲页跌破 `pages_low`，就被唤醒执行 `balance_pgdat()`：

```c
/* mm/vmscan.c (Linux 2.6.24 精简切片) */
static int kswapd(void *p)
{
    unsigned long order;
    pg_data_t *pgdat = (pg_data_t *)p;
    struct task_struct *tsk = current;
    DEFINE_WAIT(wait);

    /* 赋予特殊标志：允许动用保留内存，标记为 kswapd 自身避免递归唤醒 */
    tsk->flags |= PF_MEMALLOC | PF_SWAPWRITE | PF_KSWAPD;
    order = 0;

    for (;;) {
        unsigned long new_order;
        prepare_to_wait(&pgdat->kswapd_wait, &wait, TASK_INTERRUPTIBLE);
        new_order = pgdat->kswapd_max_order;
        pgdat->kswapd_max_order = 0;
        if (order < new_order) {
            /* 刚才睡眠前又有更高阶的连续页回收需求，不睡了继续干活 */
            order = new_order;
        } else {
            schedule();
            order = pgdat->kswapd_max_order;
        }
        finish_wait(&pgdat->kswapd_wait, &wait);

        balance_pgdat(pgdat, order);
    }
    return 0;
}
```

无论是后台的 `balance_pgdat()` 还是同步的 `try_to_free_pages()`，核心都采用了一个**优先级递增的 13 轮扫描循环**（`priority` 从 `DEF_PRIORITY = 12` 递减到 `0`，数值越小代表越紧急，每次扫描当前 LRU 链表的 `1 / 2^priority`）：

```c
/* mm/vmscan.c: balance_pgdat() 与 shrink_active_list() 关键决策切片 */
for (priority = DEF_PRIORITY; priority >= 0; priority--) {
    /* 到了最高紧急度 priority == 0 时，强行剥夺交换令牌，保命要紧 */
    if (!priority)
        disable_swap_token();

    /* 自顶向下（ZONE_HIGHMEM -> ZONE_DMA）找到尚未恢复到 pages_high 的最高内存域 */
    for (i = pgdat->nr_zones - 1; i >= 0; i--) {
        struct zone *zone = pgdat->node_zones + i;
        if (!populated_zone(zone))
            continue;
        if (!zone_watermark_ok(zone, order, zone->pages_high, 0, 0)) {
            end_zone = i;
            break;
        }
    }
    if (i < 0)
        goto out; /* 所有内存域均已回到 pages_high 安全线，功成身退 */

    /* 对 0..end_zone 逐一调用 shrink_zone() 与 shrink_slab() */
    ...
}

/* --- shrink_active_list() 中计算是否换出映射页（含匿名页）的核心公式 --- */
distress = 100 >> min(zone->prev_priority, priority);
mapped_ratio = ((global_page_state(NR_FILE_MAPPED) +
                 global_page_state(NR_ANON_PAGES)) * 100) / vm_total_pages;

/* 换出倾向 = 已映射页占比的一半 + 内存紧迫度 + vm.swappiness (默认 60) */
swap_tendency = mapped_ratio / 2 + distress + sc->swappiness;

if (swap_tendency >= 100)
    reclaim_mapped = 1; /* 允许把进程映射页/匿名页降级到不活动链表准备换出 */
```

#### `kswapd` 后台回收 vs `try_to_free_pages()` 直接回收核心对比

| 对比维度 | 后台异步回收（`kswapd` / `balance_pgdat`） | 同步直接回收（Direct Reclaim / `try_to_free_pages`） |
| :--- | :--- | :--- |
| **触发条件** | 某内存域空闲页跌破 **`pages_low`** | 分配路径中空闲页跌破 **`pages_min`**（且无特殊特权） |
| **执行上下文** | 独立内核线程（每 NUMA 节点一个 `kswapdN`），不阻塞业务进程 | **借用当前申请内存的进程上下文**同步执行，直接拖慢分配者 |
| **停止目标** | 把所有内存域的空闲页一路回收到 **`pages_high`** | 只要累计释放 **`>= SWAP_CLUSTER_MAX`（32 页）** 立刻返回 |
| **扫描策略** | `priority` 从 `12` 降到 `0`；`priority < 10` 若写拥塞则 `congestion_wait` | 同样 `12 -> 0`；扫描超 48 页即 `wakeup_pdflush()` 帮忙刷脏页 |
| **兜底机制** | 若所有页均被 `mlock()` 钉死则标记 `ZONE_ALL_UNRECLAIMABLE` 跳过 | 13 轮全扫完仍一无所获，返回调用者触发 **OOM Killer** |

> [!TIP]
> **一眼看懂 `vm.swappiness` 的数学直觉**：
> 观察 `swap_tendency = mapped_ratio / 2 + distress + sc->swappiness`：
> - 当 `swappiness = 60`（2.6 默认值）且系统轻度回收（`distress = 0`）时，只要已映射内存占比 `mapped_ratio >= 80%`，`swap_tendency` 就达到 `100`，内核开始把冷匿名页换出到 Swap，腾出空间留给热点文件缓存。
> - 当运维将 `swappiness = 0` 时，除非内存危机逼近（`distress` 飙升至 `50~100`，即 `priority` 跌至 `1` 或 `0`），否则 `reclaim_mapped` 始终为 `0`，内核会拼命先榨干未映射的文件页缓存，尽量不碰进程匿名页。
> - 当 `swappiness = 100` 时，`swap_tendency` 恒大于等于 `100`，匿名页与文件页从第一轮起就被一视同仁地回收。

---

### 切片 2：可插拔内核缓存瘦身框架 `struct shrinker` 与 `shrink_slab()`

- **源码位置**：[`include/linux/mm.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/mm.h)（结构体声明）、[`mm/vmscan.c`](https://elixir.bootlin.com/linux/v2.6.24/source/mm/vmscan.c)（`shrink_slab()` 实现）

除了挂在 LRU 链表上的页框，VFS 的目录项缓存（`dentry_unused`）和索引节点缓存（`inode_unused`）是通过 Slab 分配器管理的。内核用一个极其精巧的回调链表 `shrinker_list` 把它们统一纳入回收周期：

```c
/* include/linux/mm.h (Linux 2.6.24) */
struct shrinker {
    int (*shrink)(int nr_to_scan, gfp_t gfp_mask); /* 回调函数：nr_to_scan=0 表示仅查询可回收对象总数 */
    int seeks;                                     /* 重建一个对象的磁盘寻道代价因子（如 DEFAULT_SEEKS = 2） */

    /* 以下字段由 mm/vmscan.c 内部维护 */
    struct list_head list;                         /* 挂入全局 shrinker_list 链表 */
    long nr;                                       /* 累积的“待回收对象配额”，攒够 128 个再批处理 */
};

/* mm/vmscan.c: shrink_slab() 核心等比例缩容逻辑 */
unsigned long shrink_slab(unsigned long scanned, gfp_t gfp_mask,
                          unsigned long lru_pages)
{
    struct shrinker *shrinker;
    unsigned long ret = 0;

    list_for_each_entry(shrinker, &shrinker_list, list) {
        unsigned long long delta;
        unsigned long total_scan;
        unsigned long max_pass = (*shrinker->shrink)(0, gfp_mask); /* 先探明家底：当前有多少可回收对象 */

        /* 核心配额公式：LRU 扫描了 scanned / lru_pages 的比例，Slab 缓存也按同比例乘以 (4 / seeks) 瘦身 */
        delta = (4 * scanned) / shrinker->seeks;
        delta *= max_pass;
        do_div(delta, lru_pages + 1);
        shrinker->nr += delta;

        /* 防止极端情况下一次把缓存清空或陷入死循环，上限封顶为 max_pass * 2 */
        if (shrinker->nr > max_pass * 2)
            shrinker->nr = max_pass * 2;

        total_scan = shrinker->nr;
        shrinker->nr = 0;

        /* 攒够 SHRINK_BATCH (128) 个对象才真正执行回调，减少锁竞争；每批之间 cond_resched() 避免长延迟 */
        while (total_scan >= SHRINK_BATCH) {
            long this_scan = SHRINK_BATCH;
            int nr_before = (*shrinker->shrink)(0, gfp_mask);
            int shrink_ret = (*shrinker->shrink)(this_scan, gfp_mask);

            if (shrink_ret == -1)
                break; /* 例如 gfp_mask 未携带 __GFP_FS，文件系统收缩器无法安全执行 */
            if (shrink_ret < nr_before)
                ret += nr_before - shrink_ret;
            total_scan -= this_scan;
            cond_resched();
        }
        shrinker->nr += total_scan; /* 不足 128 的零头存回 shrinker->nr，留待下次累加 */
    }
    return ret;
}
```

#### 关键设计细节解读

1. **为什么 `shrink(0, gfp_mask)` 返回“剩余可回收对象数”而非“已释放数”？**
   这样单个函数指针就身兼两职：传 `0` 用于“摸底”（计算 `max_pass` 和释放前基数 `nr_before`），传 `128` 用于“干活”，调用方只需做一次减法 `nr_before - shrink_ret` 就能算出真实缩减量。
2. **为什么 dentry/inode 收缩器要检查 `__GFP_FS`？**
   如果内存分配发生在文件系统自身持锁路径中（例如 Ext3 写日志时申请内存，屏蔽了 `__GFP_FS`），此时调用 `shrink_dcache_memory()` 或 `shrink_icache_memory()` 会重入文件系统代码导致死锁，因此回调检测到无 `__GFP_FS` 时必须直接返回 `-1` 退出。
3. **`/proc/sys/vm/vfs_cache_pressure`（默认 `100`）如何生效？**
   `shrink_dcache_memory()` 在上报“剩余对象数”时会乘以 `vfs_cache_pressure / 100`。把它调大（如 `200`），内核会误以为 dentry/inode 缓存大了一倍，从而更激进地回收元数据缓存、把内存让给文件页缓存；调小（如 `50`）则更倾向保留目录树缓存。

---

### 切片 3：换入缺页恢复与全局唯一交换令牌（Swap Token）

- **源码位置**：[`mm/thrash.c`](https://elixir.bootlin.com/linux/v2.6.24/source/mm/thrash.c)（`grab_swap_token()`）、[`mm/memory.c`](https://elixir.bootlin.com/linux/v2.6.24/source/mm/memory.c)（`do_swap_page()`、`swapin_readahead()`）

Linux 2.6.20 之后摒弃了早期 2.6.9 基于固定超时定时器的粗糙做法，改用仅约 100 行代码的“缺页频率竞争”算法来动态移交全系统唯一的 `swap_token_mm` 指针：

```c
/* mm/thrash.c (Linux 2.6.24 精简切片) */
struct mm_struct *swap_token_mm;
static unsigned int global_faults;

void grab_swap_token(void)
{
    int current_interval;

    global_faults++; /* 每次主交换缺页全局递增，充当逻辑时钟 */
    current_interval = global_faults - current->mm->faultstamp;

    /* 场景 1：令牌闲置，先来先得 */
    if (swap_token_mm == NULL) {
        current->mm->token_priority += 2;
        swap_token_mm = current->mm;
        goto out;
    }

    /* 场景 2：令牌在别人手里，比较缺页紧迫度决定是否抢占 */
    if (current->mm != swap_token_mm) {
        if (current_interval < current->mm->last_interval)
            current->mm->token_priority++; /* 两次缺页间隔变短，说明抖动加剧，提升优先级 */
        else if (likely(current->mm->token_priority > 0))
            current->mm->token_priority--;

        if (current->mm->token_priority > swap_token_mm->token_priority) {
            current->mm->token_priority += 2;
            swap_token_mm = current->mm;   /* 抢占成功，夺取免死金牌 */
        }
    } else {
        /* 场景 3：持有者自己再次缺页，巩固优先级 */
        current->mm->token_priority += 2;
    }

out:
    current->mm->faultstamp = global_faults;
    current->mm->last_interval = current_interval;
}
```

而在换入路径 `do_swap_page()` 中，内核用了一个极其巧妙的**异步提交 + `lock_page()` 同步等待**技巧：

```c
/* mm/memory.c (Linux 2.6.24 精简切片) */
static int do_swap_page(struct mm_struct *mm, struct vm_area_struct *vma,
                        unsigned long address, pte_t *page_table, pmd_t *pmd,
                        int write_access, pte_t orig_pte)
{
    swp_entry_t entry = pte_to_swp_entry(orig_pte);
    struct page *page = lookup_swap_cache(entry);

    if (!page) {
        grab_swap_token();                                   /* 1. 竞争交换令牌 */
        swapin_readahead(entry, address, vma);               /* 2. 按 2^page_cluster 预读相邻槽位 */
        page = read_swap_cache_async(entry, vma, address);   /* 3. 确保目标页已提交块层读请求 */
        ...
    }

    mark_page_accessed(page);
    lock_page(page); /* 4. 关键同步点：read_swap_cache_async 提交 BIO 前已锁页，
                           此处阻塞直到磁盘读完后由 end_swap_bio_read() 解锁！ */

    /* 5. 重新装填进程 PTE、挂入匿名反向映射、递减 Swap 槽位计数 */
    set_pte_at(mm, address, page_table, pte);
    page_add_anon_rmap(page, vma, address);
    swap_free(entry);
    unlock_page(page);
    ...
}
```

#### 令牌为什么不会误伤正常系统？

在 [`mm/rmap.c`](https://elixir.bootlin.com/linux/v2.6.24/source/mm/rmap.c) 的 `page_referenced_one()` 中，内核施加了三重严密约束：

```c
if (mm != current->mm && has_swap_token(mm) && rwsem_is_locked(&mm->mmap_sem))
    referenced++;
```

1. **`mm != current->mm`**：如果正在回收内存的正是令牌持有者自己，它自己都快没内存用了，自然不该阻拦自己回收自己的冷页。
2. **`rwsem_is_locked(&mm->mmap_sem)`**：只有当持牌进程正处于缺页异常（持有 `mmap_sem`）的紧要关头时，令牌才生效。这样在平时极少换页的系统里，令牌几乎“隐身”，不会产生副作用；一旦高负载颠簸频发，缺页密集发生，令牌就会精准出手护航。
3. **`if (!priority) disable_swap_token()`**：当系统陷入生死存亡的最高紧急度（`priority == 0`）时，全局安全高于单个进程，内核果断没收令牌。

---

## 四、本机终端小观察（Zero-Setup Hands-on Peek）

无需编写任何代码，在你的 Linux 终端中执行下面三条只读命令，立刻就能看到本文的主角正在你的机器上默默值班：

```bash
# 1. 查看当前系统的换出倾向权重 (0~100，Linux 2.6 默认 60)
cat /proc/sys/vm/swappiness

# 2. 查看后台回收 (kswapd) 与直接回收 (direct) 的扫描/回收统计及换入换出次数
grep -E "^(pgscan|pgsteal|pswpin|pswpout)" /proc/vmstat | head -n 12

# 3. 确认每个 NUMA 节点对应的 kswapd 内核线程正在后台运行
ps -ef | grep kswapd | grep -v grep
```

**典型输出示例**：

```text
10
---
pgsteal_kswapd 0
pgsteal_direct 0
pgsteal_khugepaged 0
pgsteal_proactive 0
pgsteal_anon 0
pgsteal_file 0
pgscan_kswapd 0
pgscan_direct 0
pgscan_khugepaged 0
pgscan_proactive 0
pgscan_anon 0
pgscan_file 0
---
root         160       2  0 16:35 ?        00:00:00 [kswapd0]
```

**观察解读**：
- 第三条命令中的 `[kswapd0]` 方括号表示它是一个内核线程，父进程 PID 为 `2`（`kthreadd`）；如果是双路 NUMA 服务器，这里会看到 `[kswapd0]` 和 `[kswapd1]`。
- 在内存充裕的机器上，`pgscan_direct` 通常为 `0`；如果你在生产服务器上发现 `pgscan_direct` 和 `pgsteal_direct` 持续飙升，这就是**内存水位频频跌破 `pages_min`、业务进程被迫同步做直接回收导致延迟抖动**的经典告警信号！

> [!NOTE]
> **与 Linux 2.6 的细微差异提示**：现代 64 位 Linux 发行版常将 `vm.swappiness` 调低（如桌面环境或服务器设为 `10`），且 `/proc/vmstat` 中的计数器已进一步拆分为 `pgscan_kswapd` / `pgscan_direct` / `pgscan_anon` / `pgscan_file` 等更细粒度的指标（2.6.24 中常见的是按内存域拆分的 `pgscan_kswapd_normal`、`pgscan_direct_normal`），但背后的双轨回收语义一脉相承。

---

## 五、双书伴读导航（Dual-Book Reading Guide）

- **主干必读（《深入 Linux 内核架构》第 18 章）**：
  - **18.6.4 收缩内存域** & **18.6.6 收缩活动页链表**：精读 `struct scan_control`、`shrink_zone()` 的 `priority` 移位公式，以及 `distress` / `mapped_ratio` / `swap_tendency` 与 `swappiness` 的联动代码。
  - **18.7 交换令牌**：精读 `grab_swap_token()` 与 `page_referenced_one()` 的配合，理解如何用不到 100 行代码抑制页颠簸。
  - **18.8 处理交换缺页异常**（18.8.1 ~ 18.8.3）：对照图 18-19、图 18-20 梳理 `do_swap_page()`、`read_swap_cache_async()` 与 `swapin_readahead()` 的异步读盘加锁同步套路。
  - **18.9 发起内存回收**（18.9.1 ~ 18.9.2）：对照图 18-21、图 18-22 对比 `balance_pgdat()` 与 `try_to_free_pages()` 的异同。
  - **18.10 收缩其他缓存**（18.10.1 ~ 18.10.3）& **18.11 小结**：重点掌握 `struct shrinker` 回调规范与 `shrink_slab()` 的 `SHRINK_BATCH`（128）批处理逻辑。
- **初读可略过**：
  - 18.6.5 中关于高阶连续内存分配的“集中回收（Lumpy Reclaim）”细节（属历史过渡优化，初读抓住 `isolate_lru_pages` 脱锁思想即可）。
  - 18.3 节中交换区磁盘头部的位图与区间链表初始化细节。
- **底层补漏（《深入理解 Linux 内核（第 3 版）》第 17 章）**：
  - **内存紧缺回收**（`try_to_free_pages()`）与 **周期回收**（`kswapd` 内核线程、`cache_reap()` 函数、内存不足删除程序 OOM Killer）：补充理解为什么中断路径离不开 `kswapd`，以及 `select_bad_process()` 挑选 OOM 牺牲品的六大准则。
  - **回收可压缩磁盘高速缓存的页**（从目录项/索引节点高速缓存回收页框）：补充 `shrink_dcache_memory()`、`shrink_icache_memory()` 与 `vfs_cache_pressure` 的内部实现细节。
  - **交换标记**与 **换入页**（`do_swap_page()`）：可对比 2.6.11 基于 `swap_token_default_timeout` 的早期交换令牌实现与 2.6.24 基于 `global_faults` 竞争模型的演进。

---

## 六、自测思考题（Checkpoints）

### 思考题 1：为什么 `kswapd` 和 `try_to_free_pages()` 不直接把 `priority` 设为 `0` 一口气全扫完，而是要从 `12` 慢慢递减到 `0`？

<details>
<summary>💡 点击展开参考解析</summary>

1. **控制单次回收的“破坏半径”**：每次扫描页数约为当前 LRU 长度的 `1 / 2^priority`。当 `priority = 12` 时，内核只扫描总页数的 `1/4096`，既能快速释放出刚刚足够的水位差额，又不会在内存中掀起大面积的页面抖动或过度挤占 CPU 与磁盘带宽。
2. **联动 `distress` 与 `swappiness` 渐进升级**：从 `12` 降到 `7` 时，`distress = 100 >> priority` 始终为 `0`，此时内核优先只回收廉价的文件页缓存；只有当高优先级轮次依然救不了急、`priority` 跌至 `3 -> 2 -> 1 -> 0` 时，`distress` 才会指数级跃升（`12 -> 25 -> 50 -> 100`），逐步迫使内核动用 Swap 换出匿名页，并在 `priority = 0` 时强行剥夺交换令牌。这体现了一种“先礼后兵、按需加压”的优雅工程退避策略。

</details>

### 思考题 2：在 `do_swap_page()` 中，`swapin_readahead()` 已经把目标页连同相邻页一起异步提交给块层读取了，为什么后面还要再调用一次 `read_swap_cache_async()`？

<details>
<summary>💡 点击展开参考解析</summary>

主要有两个防御性原因：
1. **预读可能被关闭或提前中断**：管理员可以通过 `/proc/sys/vm/page-cluster` 将 `page_cluster` 设为 `0` 来彻底禁用换入预读；或者目标页所在的预读窗口内刚好碰到空闲/损坏槽位，导致 `swapin_readahead()` 提前退出而没能覆盖到目标页（或因临时内存极紧而中途放弃预读）。
2. **命中时开销极低**：如果 `swapin_readahead()` 已经成功把目标页加入了 Swap Cache，紧接着的 `read_swap_cache_async()` 会在第一步 `find_get_page()` 直接命中并立即返回该 `struct page *`，几乎没有任何额外开销；而一旦预读没覆盖到，这一次调用就成了兜底保障，确保目标页一定被提交读取。

</details>

### 思考题 3：某台数据库服务器物理内存 64 GB，关闭了 Swap，但运行一段时间的批量小文件扫描脚本后，数据库查询延迟突然暴涨且 `pgscan_direct` 不断增加。结合本课 `shrink_slab()` 机制，你认为可能发生了什么，可以观察和调整哪个内核参数？

<details>
<summary>💡 点击展开参考解析</summary>

1. **根因分析**：批量扫描海量小文件会在内核 Slab 中制造数百万个 `dentry` 和 `inode` 对象。当内存吃紧触发回收时，由于关闭了 Swap，匿名页无法换出，而 `shrink_slab()` 默认按 `vfs_cache_pressure = 100` 的权重温和瘦身，如果元数据缓存释放速度赶不上分配速度，或者数据库热文件页被错误挤出 Page Cache，就会引发频繁的直接回收（Direct Reclaim）与磁盘重读。
2. **排查与调优方向**：
   - 可通过 `slabtop` 或 `/proc/slabinfo` 检查 `dentry` 和 `inode_cache` 是否占用了异常庞大的内存。
   - 适当调高 `/proc/sys/vm/vfs_cache_pressure`（例如从默认 `100` 调高至 `150 ~ 200`），让 `shrink_dcache_memory()` / `shrink_icache_memory()` 在 `shrink_slab()` 中分到更大的缩容配额，加速回收一次性扫描产生的冷目录项，把宝贵的物理内存留给数据库的热点数据页。

</details>

---

> 📚 **课程导航**：[上一课：18-2 双链表近似 LRU 算法](./18-2-two-list-lru-algorithm.md) | [返回总目录](../../README.md) | [下一课：19-1 内核 Audit 审计子系统](../ch19-audit/19-1-kernel-audit-subsystem.md)

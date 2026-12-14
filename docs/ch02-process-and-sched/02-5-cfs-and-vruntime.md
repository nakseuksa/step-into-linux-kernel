> 📚 **课程导航**：[上一课：02-4 调度器架构演进](./02-4-scheduler-architecture.md) | [返回总目录](../../README.md) | [下一课：03-1 x86 分段与多级分页](../ch03-memory-management/03-1-x86-paging-and-address-split.md)

# 02-5 完全公平调度器（CFS）与虚拟运行时间 vruntime

> **预计阅读时间**：25 分钟 | **内核版本基准**：`Linux 2.6.24` | **核心关键词**：`CFS`、`vruntime`、`cfs_rq`、`rb_leftmost`、`min_vruntime`、`place_entity`、`SCHED_FIFO/RR`、`sched_domain`、`PREEMPT_ACTIVE`

---

## 一、核心矛盾与设计取舍（Why Before How）

在上一课中，我们看到了 Linux 2.6.23/2.6.24 引入模块化“调度器类（`sched_class`）”框架。但真正让 Linux 调度器脱胎换骨的，是默认普通进程调度类——**完全公平调度器（Completely Fair Scheduler, CFS）**。

### 1. 教科书直觉方案的死胡同：固定时间片 + 交互式启发算法

如果让你设计一个多任务调度器，最自然的思路是给每个进程分配一个**固定时间片（Time Slice）**（例如 Linux 2.6.11 的 O(1) 调度器）：高优先级给 100ms，低优先级给 10ms，用完就切走。为了不让打字、点击鼠标等交互式进程显得卡顿，再加一套复杂的启发式公式——统计每个进程睡了多久，睡得久的就认为是“交互式进程”，临时奖励高优先级。

这套思路在工程上存在两个难以调和的硬伤：
1. **时间片长短的两难**：时间片设得长，后台多跑几个编译任务，前台交互响应就会肉眼可见地卡顿；时间片设得短，上下文切换和 CPU 缓存失效（Cache Miss）的开销又会吞噬大量有效算力。
2. **启发式规则的脆弱与可绕过**：哪些进程算“交互式”本质上是猜出来的。一旦遇到特定模式的音视频解码、游戏或恶意构造的短睡进程，启发式打分就会失灵，导致音频爆音或界面假死。

### 2. CFS 的破局之道：用“理想多任务处理器”消灭固定时间片

CFS 的作者 Ingo Molnar 做了一个极其优雅的抽象：**彻底抛弃“固定时间片”和“交互式猜测”**，转而去模拟一台物理上不存在的**“理想多任务处理器（Ideal Multi-Tasking CPU）”**。

在这台理想机器上，如果系统中有 `N` 个同等优先级的进程，它们不是轮流运行，而是**真正并行地各自享有 `1/N` 的 CPU 算力**。现实中的单核 CPU 同一瞬间只能跑一个进程，因此只要某个进程正在独占 CPU，它就在“透支”时间，而其他等待的进程则在被“亏欠”时间。

CFS 用三个精妙的设计取舍将这个理想模型落地到纳秒级的内核代码中：
1. **虚拟运行时间（`vruntime`）替代时间片**：用进程的物理运行时间按**负荷权重（`load.weight`）反比例缩放**，得到 `vruntime`。优先级越高（nice 值越小），权重越大，它的 `vruntime` 走得就越慢——同样运行 10ms，高优先级进程在虚拟时钟上可能只走了 3ms，低优先级进程却走了 30ms。调度器的唯一准则是：**谁的 `vruntime` 最小（被亏欠得最多），下一次就挑谁运行**。
2. **红黑树 + `rb_leftmost` 指针缓存**：所有就绪进程按 `vruntime` 从小到大排在一棵自平衡红黑树（`tasks_timeline`）里，并用 `rb_leftmost` 指针直接指向最左节点。这使得“挑选下一个进程”退化为 **`O(1)` 指针解引用**，入队/出队也仅需 `O(log N)`。
3. **动态调度延迟周期 + 单调 `min_vruntime` 防饿死**：CFS 用“目标调度延迟（`sysctl_sched_latency`，默认 20ms）”保证每个可运行进程在一个周期内至少跑一次，按权重动态切分本轮份额（`sched_slice`）；同时用单调递增的队列基准 `min_vruntime` 与 `place_entity()` 补偿/截断机制，既让刚唤醒的睡眠进程能及时响应，又防止长睡进程醒来后垄断 CPU 饿死老进程，或新 `fork` 进程引发抢占风暴。

---

## 二、全景可视化图解（Mermaid Visual Map）

### 图 1：CFS 与实时调度类的核心数据结构拓扑

每个 CPU 拥有一个主就绪队列 `struct rq`，其内部同时嵌入了 CFS 子队列 `struct cfs_rq` 与实时子队列 `struct rt_rq`。CFS 并不直接操作 `task_struct`，而是操作嵌入其中的调度实体 `struct sched_entity`（这也为组调度埋下了伏笔）。

```mermaid
flowchart LR
    subgraph RQ["每 CPU 主就绪队列 struct rq"]
        RQC["clock (物理时钟)"]
        RQCURR["curr -> 当前运行 task_struct"]
        subgraph CFSRQ["struct cfs_rq (普通进程红黑树队列)"]
            MINV["min_vruntime (单调递增虚拟时钟基准)"]
            LEFT["rb_leftmost (O1直达最左节点)"]
            ROOT["tasks_timeline (struct rb_root)"]
            CCURR["curr -> 当前运行 sched_entity"]
        end
        subgraph RTRQ["struct rt_rq (实时进程优先级队列)"]
            BM["active.bitmap (0..99 位图)"]
            ARR["active.queue[MAX_RT_PRIO] 双向链表数组"]
        end
    end

    subgraph RBTREE["按 vruntime 排序的红黑树"]
        N2["se_B (vruntime = 1050)"]
        N1["se_A (vruntime = 1010, 最左)"]
        N3["se_C (vruntime = 1120)"]
        N2 --> N1
        N2 --> N3
    end

    subgraph TASK["struct task_struct (进程描述符)"]
        SE["struct sched_entity se"]
        SE_FIELDS["run_node / vruntime / sum_exec_runtime / load"]
        SE --> SE_FIELDS
    end

    ROOT --> N2
    LEFT -.->|"直接命中"| N1
    N1 -.->|"container_of 还原"| TASK
    CCURR -.->|"运行中实体不在红黑树内"| SE
```

### 图 2：CFS 虚拟时钟更新、入队补偿与抢占触发闭环

无论是时钟滴答（`entity_tick`）、进程唤醒（`enqueue_task_fair`）还是创建新进程（`task_new_fair`），所有路径最终都汇流到 `update_curr()` 推进虚拟时钟，并在满足条件时通过 `resched_task()` 置位 `TIF_NEED_RESCHED` 标志。

```mermaid
flowchart TD
    TICK["周期时钟中断 task_tick_fair -> entity_tick"] --> U1["update_curr() 更新 curr 物理与虚拟时间"]
    U1 --> U2["按 NICE_0_LOAD / weight 缩放累加 vruntime"]
    U2 --> U3["单调推进 cfs_rq->min_vruntime"]
    U3 --> CHK1{"队列进程数多于 1 且本轮运行超 sched_slice?"}
    CHK1 -->|"是"| RESCHED["resched_task() 设置 TIF_NEED_RESCHED"]
    CHK1 -->|"否"| KEEP["继续运行当前进程"]

    WAKE["进程唤醒 / 新建入队 enqueue_task_fair"] --> PE["place_entity(cfs_rq, se, initial)"]
    PE --> INIT{"initial == 1 (新进程)?"}
    INIT -->|"是"| NEWV["vruntime = min_vruntime + sched_vslice_add()"]
    INIT -->|"否 (睡眠唤醒)"| SLEEPV["vruntime = max(se->vruntime, min_vruntime - latency)"]
    NEWV --> INS["__enqueue_entity() 插入红黑树并维护 rb_leftmost"]
    SLEEPV --> INS
    INS --> WCHK["check_preempt_wakeup()"]
    WCHK --> GRAN{"唤醒者 vruntime + gran 小于 当前 vruntime?"}
    GRAN -->|"是"| RESCHED
    GRAN -->|"否"| KEEP
```

---

## 三、核心数据结构与源码切片精讲（Curated Code Tour）

### 3.1 `cfs_rq` 与 `sched_entity`：红黑树上的时间账本

源码位置：
- [`kernel/sched.c`](https://elixir.bootlin.com/linux/v2.6.24/source/kernel/sched.c)（`struct cfs_rq`）
- [`include/linux/sched.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/sched.h)（`struct sched_entity`）

```c
/* kernel/sched.c (Linux 2.6.24 精简切片) */
struct cfs_rq {
    struct load_weight load;          /* 队列中所有可运行实体的总负荷权重 */
    unsigned long nr_running;         /* 当前 CFS 队列上的可运行实体数 */

    u64 min_vruntime;                 /* 队列最小虚拟运行时间（单调递增） */

    struct rb_root tasks_timeline;    /* 红黑树根节点，按 vruntime 排序 */
    struct rb_node *rb_leftmost;      /* 缓存最左叶子节点，O(1) 选出下一个进程 */

    struct sched_entity *curr;        /* 当前正在 CPU 上运行的调度实体 */
};

/* include/linux/sched.h (Linux 2.6.24 精简切片) */
struct sched_entity {
    struct load_weight load;          /* 本实体的权重（由 static_prio 映射） */
    struct rb_node run_node;          /* 嵌入红黑树的节点 */
    unsigned int on_rq;               /* 标识实体当前是否在就绪队列中 */

    u64 exec_start;                   /* 本次统计周期的起始物理时间 */
    u64 sum_exec_runtime;             /* 累计消耗的物理 CPU 时间（永不重置） */
    u64 vruntime;                     /* 累计消耗的虚拟运行时间 */
    u64 prev_sum_exec_runtime;        /* 上次被调度上 CPU 时的 sum_exec_runtime */
#ifdef CONFIG_FAIR_GROUP_SCHED
    struct sched_entity *parent;      /* 组调度层次中的父调度实体 */
#endif
};
```

| 结构体与关键字段 | 类型 | 核心作用与工程细节 |
| :--- | :--- | :--- |
| `cfs_rq.tasks_timeline` | `struct rb_root` | 以 `entity_key = se->vruntime - cfs_rq->min_vruntime` 为键的红黑树，左小右大。 |
| `cfs_rq.rb_leftmost` | `struct rb_node *` | 始终指向红黑树最左节点。选下一个进程时无需从根遍历，直接 `container_of` 还原 `sched_entity`。 |
| `cfs_rq.min_vruntime` | `u64` | 队列的“虚拟时钟水位线”，严格单调不减，用于新进程初始化、睡眠进程补偿以及防止 `u64` 差值溢出。 |
| `cfs_rq.curr` | `struct sched_entity *` | **注意**：正在 CPU 上运行的进程会被 `set_next_entity()` 从红黑树中**移除**，仅由 `curr` 指针跟踪，避免每次更新 `vruntime` 都反复调整红黑树。 |
| `sched_entity.prev_sum_exec_runtime` | `u64` | 进程投入运行时记录当时的 `sum_exec_runtime`。二者之差 `sum_exec_runtime - prev_sum_exec_runtime` 即本轮在 CPU 上连续跑了多久。 |

### 3.2 虚拟时钟的核心：`__update_curr()` 与单调 `min_vruntime`

CFS 数据结构中并没有一个独立的硬件“虚拟时钟”寄存器，一切虚拟时间都在 [`kernel/sched_fair.c`](https://elixir.bootlin.com/linux/v2.6.24/source/kernel/sched_fair.c) 的 `update_curr()` / `__update_curr()` 中实时换算出来：

```c
/* kernel/sched_fair.c (Linux 2.6.24 精简切片) */
static inline void
__update_curr(struct cfs_rq *cfs_rq, struct sched_entity *curr,
              unsigned long delta_exec)
{
    unsigned long delta_exec_weighted;
    u64 vruntime;

    /* 1. 累加真实消耗的物理 CPU 时间 */
    curr->sum_exec_runtime += delta_exec;

    /* 2. 计算加权虚拟时间：nice 0 进程物理时间 == 虚拟时间，走快速路径 */
    delta_exec_weighted = delta_exec;
    if (unlikely(curr->load.weight != NICE_0_LOAD)) {
        delta_exec_weighted = calc_delta_fair(delta_exec_weighted,
                                              &curr->load);
    }
    curr->vruntime += delta_exec_weighted;

    /* 3. 维护 cfs_rq->min_vruntime 的单调递增性 */
    if (first_fair(cfs_rq)) {
        vruntime = min_vruntime(curr->vruntime,
                                __pick_next_entity(cfs_rq)->vruntime);
    } else {
        vruntime = curr->vruntime;
    }

    cfs_rq->min_vruntime = max_vruntime(cfs_rq->min_vruntime, vruntime);
}

static inline s64 entity_key(struct cfs_rq *cfs_rq, struct sched_entity *se)
{
    return se->vruntime - cfs_rq->min_vruntime;
}
```

**逐行拆解这里的数学与工程巧思**：
1. **权重反比公式**：`calc_delta_fair()` 的核心等价于 `delta_exec_weighted = delta_exec * (NICE_0_LOAD / curr->load.weight)`（其中 `NICE_0_LOAD` 为 `1024`，内核用预计算的逆向权重乘法与移位避免昂贵的 64 位除法）。`nice = 0` 的默认进程直接跳过换算；高优先级进程（如 `nice = -5`）权重更大，算出的 `delta_exec_weighted` 更小，因此在红黑树中**向右漂移的速度更慢**，更容易重新回到最左侧获得 CPU。
2. **为什么 `min_vruntime` 可能比树中最左节点更大？** 注意第 3 步先取 `curr->vruntime` 与树中最左节点 `vruntime` 的较小值，再与原 `cfs_rq->min_vruntime` 取**较大值（`max_vruntime`）**。这就保证了 `min_vruntime` 只进不退——即便后面有一个刚唤醒的睡眠进程被插到了比 `min_vruntime` 更靠左的位置，`min_vruntime` 也不会倒退。

### 3.3 睡眠补偿、新进程放置与抢占判定

源码位置：[`kernel/sched_fair.c`](https://elixir.bootlin.com/linux/v2.6.24/source/kernel/sched_fair.c)

```c
/* kernel/sched_fair.c (Linux 2.6.24 精简切片) */
static void
place_entity(struct cfs_rq *cfs_rq, struct sched_entity *se, int initial)
{
    u64 vruntime = cfs_rq->min_vruntime;

    /* 情况 A：新创建进程 (task_new_fair)，预支一份初始虚拟份额 */
    if (initial)
        vruntime += sched_vslice_add(cfs_rq, se);

    /* 情况 B：睡眠后被唤醒，最多回退一个延迟周期，防止老进程被饿死 */
    if (!initial) {
        vruntime -= sysctl_sched_latency;
        vruntime = max_vruntime(se->vruntime, vruntime);
    }

    se->vruntime = vruntime;
}

static void
check_preempt_tick(struct cfs_rq *cfs_rq, struct sched_entity *curr)
{
    unsigned long ideal_runtime, delta_exec;

    /* 按本实体权重在当前延迟周期中分得的物理时间份额 */
    ideal_runtime = sched_slice(cfs_rq, curr);
    delta_exec = curr->sum_exec_runtime - curr->prev_sum_exec_runtime;
    if (delta_exec > ideal_runtime)
        resched_task(rq_of(cfs_rq)->curr);
}

static void check_preempt_wakeup(struct rq *rq, struct task_struct *p)
{
    struct task_struct *curr = rq->curr;
    struct cfs_rq *cfs_rq = task_cfs_rq(curr);
    struct sched_entity *se = &curr->se, *pse = &p->se;
    unsigned long gran;

    if (unlikely(rt_prio(p->prio))) {       /* 实时进程无条件抢占 CFS 进程 */
        update_rq_clock(rq);
        update_curr(cfs_rq);
        resched_task(curr);
        return;
    }
    if (unlikely(p->policy == SCHED_BATCH)) /* 批处理进程不主动抢占 */
        return;

    gran = sysctl_sched_wakeup_granularity; /* 默认 4ms，避免频繁抖动切换 */
    if (unlikely(se->load.weight != NICE_0_LOAD))
        gran = calc_delta_fair(gran, &se->load);

    if (pse->vruntime + gran < se->vruntime)
        resched_task(curr);
}
```

这里精准解决了调度器最容易翻车的三个边界场景：
- **防长睡进程饿死他人**：进程睡眠时 `vruntime` 冻结，而 `min_vruntime` 持续增长。若不加干预，睡了 10 秒的进程醒来后会因为 `vruntime` 远小于他人而霸占 CPU 长达 10 秒。`place_entity()` 用 `min_vruntime - sysctl_sched_latency`（默认 20ms）作为下限截断，既给予它**最多一个延迟周期的唤醒优先权**（落在红黑树最左侧附近，响应极快），又彻底封死了饿死其他进程的风险；若它只睡了极短时间，`max_vruntime` 会保留原 `se->vruntime`，防止恶意短睡刷分。
- **防新进程抢占风暴**：`task_new_fair()` 传入 `initial = 1`，让新进程以 `min_vruntime + sched_vslice_add()` 起步，防止 `fork` 炸弹压垮系统。同时若 `sysctl_sched_child_runs_first` 为 1（默认开启）且父进程 `curr->vruntime < se->vruntime`，内核会直接 `swap(curr->vruntime, se->vruntime)`，让子进程先跑（利于 `fork() + exec()` 避免写时复制），但父子总账不变，不占其他进程的便宜。
- **防唤醒抖动（Thrashing）**：`check_preempt_wakeup()` 要求唤醒进程的 `vruntime` 必须比当前进程小出一个唤醒粒度缓冲 `gran`（`sysctl_sched_wakeup_granularity`，默认 4ms 换算为虚拟时间）才触发抢占，避免两个进程在 `vruntime` 临界点上来回疯狂切换。

---

### 3.4 调度生态速览：实时调度类、SMP 负载均衡与内核抢占

CFS 只负责普通进程（`SCHED_NORMAL` / `SCHED_BATCH`）。完整的 Linux 2.6.24 调度拼图还包含以下三块关键能力：

1. **实时调度类（`rt_sched_class`）**：位于 [`kernel/sched_rt.c`](https://elixir.bootlin.com/linux/v2.6.24/source/kernel/sched_rt.c)，优先级（`0..99`）严格高于所有 CFS 进程（`100..139`）。它不需要虚拟时间，而是用极其简洁的 `struct rt_prio_array`（100 个优先级链表 + 1 个位图 `bitmap`），通过 `sched_find_first_bit()` 在 `O(1)` 时间内选出最高优先级实时进程：
   - **`SCHED_FIFO`（先进先出）**：没有时间片，一旦上 CPU 就一直运行，直到主动睡眠、`sched_yield()` 或被更高优先级的实时进程抢占。
   - **`SCHED_RR`（时间片轮转）**：拥有默认 `DEF_TIMESLICE`（100ms）时间片，在 `task_tick_rt()` 中递减归零后重置并移到同优先级链表末尾，保证同级实时进程轮流执行。
2. **SMP 负载均衡与调度域（`sched_domain`）**：多核场景下，每个 CPU 都有自己的 `rq`，但必须避免“一核有难、七核围观”，同时又要尽量保护 CPU 缓存亲和性（`cpus_allowed`）。Linux 将物理邻近或共享缓存的 CPU 组织成层次化的**调度域（`sched_domain`）**：
   - `scheduler_tick()` 定期调用 `trigger_load_balance()` 触发 `SCHEDULE_SOFTIRQ` 软中断，由 `rebalance_domains()` -> `load_balance()` 找出最忙的队列（`find_busiest_queue()`），通过调度类的 `load_balance` 钩子将**未运行且缓存已冷**的进程拉过来（`move_tasks()`）。
   - 若常规拉取失败，则置位最忙队列的 `active_balance` 标志，唤醒专属内核线程 `migration_thread` 执行更激进的主动均衡（`active_load_balance()`）。
   - 此外，若开启 `CONFIG_FAIR_GROUP_SCHED`，`sched_entity->parent` 会形成树状层次结构，`enqueue_task_fair()` 通过 `for_each_sched_entity(se)` 逐层向上入队，实现按用户或 `cgroups` 公平分配 CPU 份额。
3. **内核抢占（`CONFIG_PREEMPT`）与低延迟**：传统 UNIX 内核态代码不可被抢占，长耗时系统调用会导致音视频卡顿。开启 `CONFIG_PREEMPT` 后，内核在 `thread_info->preempt_count == 0` 且未关中断时，允许在**退出临界区（`preempt_enable()` -> `preempt_schedule()`）**或**中断返回内核态（`preempt_schedule_irq()`）**时检查 `TIF_NEED_RESCHED` 立即抢占内核。
   - 关键细节：`preempt_schedule()` 在调用 `schedule()` 前会给 `preempt_count` 加上 `PREEMPT_ACTIVE` 标志，告诉 `schedule()` “当前进程是被强行抢占的，不是主动睡眠”，从而跳过 `deactivate_task()`，保持其仍在就绪队列中。
   - 即使服务器内核关闭了 `CONFIG_PREEMPT`，内核也会在长循环中显式埋入自愿抢占点 `cond_resched()` 来保障低延迟。

---

## 四、本机终端小观察（Zero-Setup Hands-on Peek）

不需要编译任何代码，在你的 Linux 终端执行下面三条**纯只读命令**，就能亲眼看到内核实时维护的 `sched_entity` 虚拟时间账本与 SMP 调度域拓扑：

```bash
# 1. 查看当前进程的 CFS 调度实体核心统计（vruntime / sum_exec_runtime / 权重）
head -n 20 /proc/self/sched

# 2. 查看每个 CPU 的调度统计与 SMP 调度域（SMT 超线程域 / MC 多核共享缓存域）
head -n 6 /proc/schedstat

# 3. 查看调度延迟相关内核参数（兼容不同内核版本）
ls /proc/sys/kernel/sched_* 2>/dev/null || echo "当前内核已将部分参数移至 debugfs"
```

典型输出示例（以 64 位 Linux 主机为例）：

```text
head (60138, #threads: 1)
-------------------------------------------------------------------
se.exec_start                                :      21061710.243532
se.vruntime                                  :       1577477.910404
se.sum_exec_runtime                          :             0.863129
se.nr_migrations                             :                    0
nr_switches                                  :                    0
nr_voluntary_switches                        :                    0
nr_involuntary_switches                      :                    0
se.load.weight                               :              1048576
...
policy                                       :                    0
prio                                         :                  120
```

以及 `/proc/schedstat` 的前几行：

```text
version 17
timestamp 4315728960
cpu0 0 0 0 0 0 0 1718404816834 93242863443 14107205
domain0 SMT 0003 0 0 0 ...
domain1 MC  ffff 0 0 0 ...
```

可以清晰地对应到本课源码：`policy: 0` 即 `SCHED_NORMAL`，`prio: 120` 对应 `nice = 0`，`se.vruntime` 与 `se.sum_exec_runtime` 直接来自 `struct sched_entity`；而 `domain0 SMT`（同核超线程兄弟）与 `domain1 MC`（共享 L3 缓存的多核）正是内核按硬件拓扑构建的 `sched_domain` 层次。

> [!NOTE]
> 在现代 Linux 6.6+ / 7.x 内核上，你可能会观察到两点微小演进：第一，`se.load.weight` 对 `nice = 0` 显示为 `1048576`（即 `1024 << 10`，64 位内核为了更高分辨率做了位移放大）；第二，Linux 6.6 引入了基于虚拟截止时间的 **EEVDF** 调度算法取代了 CFS 的部分延迟参数，因此旧版的 `kernel.sched_latency_ns` / `kernel.sched_min_granularity_ns` 可能已不存在或迁至 `/sys/kernel/debug/sched/`，但 `sched_entity`、`vruntime` 红黑树与 `sched_domain` 的核心架构依然一脉相承。

---

## 五、双书伴读导航（Dual-Book Reading Guide）

- **主干必读**：《深入 Linux 内核架构》第 2 章
  - **2.6 节（完全公平调度类，2.6.1 ~ 2.6.7）**：全章最精华部分，建议结合本课对照精读**图 2-17（`update_curr` 流程）**、**图 2-18（不同 nice 值的物理/虚拟时间关系）**、**图 2-20（`enqueue_task_fair`）**与**图 2-22（`entity_tick`）**。
  - **2.7 节（实时调度类，2.7.1 ~ 2.7.3）**：快速浏览**图 2-23（实时就绪队列位图）**和 `task_tick_rt()` 对 `SCHED_RR` 的处理。
  - **2.8 节（调度器增强，2.8.1 ~ 2.8.3）与 2.9 节小结**：重点掌握**图 2-25（SMP 软中断触发均衡时序）**、**图 2-27（`migration_thread`）**以及 **2.8.3 节内核抢占（`preempt_count` 与 `PREEMPT_ACTIVE`）**。
- **初读可略过**：
  - 2.6.2 节中 `sched_features` 调试特性开关的分支细节；
  - 2.8.1 节 SMP 负载均衡中各种边界条件与 NUMA 节点回退逻辑；
  - 2.8.2 节 `cgroups` 复杂的多层嵌套配额计算实现（先记住 `sched_entity->parent` 即可）。
- **底层补漏**：《深入理解 Linux 内核（第 3 版）》第 7 章“进程调度”
  - 该书基于 Linux 2.6.11，核心算法仍是已被淘汰的 **O(1) 调度器**，因此**不要**把第 7 章的活跃/过期数组与本课 CFS 混淆；但其关于 **POSIX 实时调度策略**、**SMP 调度域（Scheduling Domains）的硬件缓存考量**以及 **内核抢占与 `thread_info->preempt_count`** 的底层剖析非常扎实，适合作为硬件视角补充阅读。

---

## 六、自测思考题（Checkpoints）

### 思考题 1：为什么 `min_vruntime` 必须严格单调递增，且唤醒进程要做 `max_vruntime(se->vruntime, min_vruntime - sysctl_sched_latency)`？

<details>
<summary>💡 点击展开参考解析</summary>

这背后同时解决了三个问题：

1. **避免长睡进程醒来后饿死老进程**：睡眠期间进程的 `vruntime` 冻结，而正在运行的进程不断推高 `cfs_rq->min_vruntime`。如果不对长睡进程的 `vruntime` 进行抬升，它醒来后 `vruntime` 会远远落后于当前水位，导致它在极长时间内一直占据红黑树最左端，把其他就绪进程彻底饿死。用 `min_vruntime - sysctl_sched_latency` 截断后，它最多只享有 1 个延迟周期（20ms）的补偿优势。
2. **避免短睡进程恶意“刷分”**：如果一个进程只睡了 1 毫秒，它原本的 `se->vruntime` 依然大于 `min_vruntime - sysctl_sched_latency`。通过 `max_vruntime()` 取较大值，内核会保留它原有的 `vruntime`，防止它通过频繁“假装睡眠 1ms 再醒来”反复白嫖 20ms 的优先补偿。
3. **保证队列虚拟时钟基准稳定**：因为唤醒进程被插到了 `min_vruntime - sysctl_sched_latency` 的位置，它的 `vruntime` 是小于 `min_vruntime` 的。如果 `min_vruntime` 允许倒退，整个队列的虚拟时钟就会跟着反复回退，导致红黑树键计算基准混乱、新进程初始化时间失真。因此 `__update_curr()` 必须用 `max_vruntime()` 保证 `min_vruntime` 严格单调递增。

</details>

### 思考题 2：CFS 用红黑树管理进程，为什么挑选下一个进程却是 `O(1)`？为什么当前正在运行的进程（`curr`）不在红黑树里？

<details>
<summary>💡 点击展开参考解析</summary>

1. **为什么是 `O(1)`**：在 `struct cfs_rq` 中专门维护了一个缓存指针 `rb_leftmost`，在每次 `__enqueue_entity()` 插入或 `__dequeue_entity()` 删除节点时顺手维护它，使其永远指向红黑树最左边的节点（`vruntime` 最小）。因此 `pick_next_task_fair()` 无需从 `rb_root` 向下遍历 `O(log N)` 层，直接解引用 `rb_leftmost` 即可 `O(1)` 命中目标。
2. **为什么 `curr` 不在红黑树里**：当前正在 CPU 上运行的进程，其 `vruntime` 在每次时钟中断和调度事件中都在高频增长。如果把它留在红黑树里，每更新一次 `vruntime` 就必须先将其从树中删除再重新插入以维持红黑树有序性（大量旋转和重染色开销）。而将其移出红黑树、仅用 `cfs_rq->curr` 指针保存，只需在它真正被切出 CPU（`put_prev_task_fair()`）时才一次性重新插回红黑树，极大降低了热路径开销。

</details>

### 思考题 3：在内核抢占路径 `preempt_schedule()` 中，为什么必须在调用 `schedule()` 之前给 `preempt_count` 加上 `PREEMPT_ACTIVE`？如果不加会有什么后果？

<details>
<summary>💡 点击展开参考解析</summary>

考虑这样一种常见场景：内核态进程 A 准备进入睡眠，它刚刚执行了 `set_current_state(TASK_INTERRUPTIBLE)`（把自己的 `state` 改成了非零值），但还没来得及把自己挂到等待队列并主动调用 `schedule()`，此时恰好发生了一个硬件中断唤醒了高优先级进程 B，导致 A 在内核态被抢占！

如果 `preempt_schedule()` 不设置 `PREEMPT_ACTIVE`，`schedule()` 在检查 `if (prev->state && !(preempt_count() & PREEMPT_ACTIVE))` 时，就会误以为进程 A 是在主动睡眠，于是直接调用 `deactivate_task()` 把 A 从就绪队列中彻底踢出去。然而 A 此时**还没把自己加入等待队列**，将来根本不会有任何人去唤醒它——进程 A 将永久丢失、死锁在睡眠状态！

加上 `PREEMPT_ACTIVE` 后，`schedule()` 就明确知道这是一次内核抢占而非主动睡眠，从而跳过 `deactivate_task()`，确保进程 A 依然安全地留在就绪队列里，等进程 B 跑完后还能恢复执行后续代码。

</details>

---

> 📚 **课程导航**：[上一课：02-4 调度器架构演进](./02-4-scheduler-architecture.md) | [返回总目录](../../README.md) | [下一课：03-1 x86 分段与多级分页](../ch03-memory-management/03-1-x86-paging-and-address-split.md)

> 📚 **课程导航**：[上一课：02-3 进程上下文切换](./02-3-context-switch-hardware.md) | [返回总目录](../../README.md) | [下一课：02-5 完全公平调度器 CFS](./02-5-cfs-and-vruntime.md)

# 02-4 调度器架构演进与模块化调度类 sched_class

> ⏱️ **预计阅读时间**：20~25 分钟
> 📌 **内核版本基准**：`Linux 2.6.24`（核心调度器与 `sched_class`），辅以 `Linux 2.6.11`（`O(1)` 调度器演进对比）
> 🏷️ **核心关键词**：`O(1)` 调度器、`sleep_avg`、`struct sched_class`、`struct rq`、`prio_to_weight`、`scheduler_tick()`、`schedule()`

---

## 一、核心矛盾与设计取舍（Why Before How）

### 1.1 朴素方案的幻灭：Linux 2.6.11 的 `O(1)` 调度器为何被推翻？

从数据结构复杂度来看，Linux 2.6.11 的 **`O(1)` 调度器**堪称教科书级的工程杰作：每个 CPU 的运行队列 `runqueue` 维护两个 `prio_array_t` 数组——**活动数组（`active`）**与**过期数组（`expired`）**。每个数组包含 140 条按优先级分桶的双向链表，以及一张 140 位的位图。选出下一个要运行的进程只需用硬件指令查找位图里第一个为 `1` 的比特位，时间复杂度严格为 `O(1)`；当 `active` 数组中的所有进程都耗尽时间片进入 `expired` 数组后，只需 `O(1)` 交换两个指针即可开启新一轮调度。

听起来无懈可击，但工程落地时却撞上了一个致命矛盾：**批处理吞吐量与交互式响应延迟的对立**。在固定时间片模型下，交互式进程（如文本编辑器、桌面窗口管理器、音视频播放器）大部分时间在等待键盘、鼠标或网络 I/O，一旦醒来就需要立刻抢占 CPU；而批处理进程（如编译代码、科学计算）则会吃满整个时间片。为了不让交互式进程卡顿，`O(1)` 调度器被迫在核心逻辑里塞进了大量**启发式（Heuristic）猜测代码**：

- **平均睡眠时间（`sleep_avg`）与奖惩分（`bonus`）**：内核试图通过统计进程“过去睡了多久”来猜测它是不是交互式进程，算出一个 `0~10` 的 `bonus` 分，再用经验公式 `max(100, min(static_prio - bonus + 5, 139))` 动态调高或调低优先级。
- **活动队列滞留特权**：如果一个进程被公式判定为“交互式”（`bonus - 5 >= static_prio / 4 - 28`），即使它用光了时间片，也不会被踢进 `expired` 数组，而是直接重填时间片继续留在 `active` 数组中，直到过期队列最老的进程饿得实在受不了（触发 `expired_timestamp` 饥饿保护）才作罢。

这套启发式魔法在实验室基准测试中表现亮眼，在真实世界却极其脆弱：

1. **误判与卡顿**：某些音频解码器、3D 游戏或浏览器渲染进程虽然是强交互应用，但 CPU 占用也不低，很容易被 `sleep_avg` 误判为批处理进程并打入冷宫，导致音画掉帧、桌面粘滞；反过来，某些周期性“睡一会儿、猛算一会儿”的后台任务却能轻松骗取高 `bonus` 分，反向饿死正常任务。
2. **代码高度耦合**：在 2.6.11 中，实时进程（`SCHED_FIFO`/`SCHED_RR`）、普通进程（`SCHED_NORMAL`）、时间片递减、交互式打分和数组切换全部揉在一个庞大的 `schedule()` 函数里，改一处边界条件就可能引发另一种负载下的性能崩塌。

### 1.2 Linux 2.6.24 的架构破局：策略与机制彻底解耦

在 Linux 2.6.23（并在 2.6.24 趋于成熟）中，内核社区做了一次大刀阔斧的架构重构，确立了两条沿用至今的设计哲学：

1. **核心调度器框架 vs 模块化调度类（`struct sched_class`）**：将“何时触发调度、如何做上下文切换”的通用框架（**Core Scheduler**）与“具体怎么选下一个进程”的策略算法彻底剥离。每种调度策略封装为一个 `struct sched_class` 函数指针表，按编译期静态优先级排成单向链：`rt_sched_class -> fair_sched_class -> idle_sched_class`。核心调度器 `schedule()` 完全不知道红黑树或位图的存在，只管顺着链表逐个询问各个调度类。
2. **抛弃时间片与启发式打分，拥抱“按权重公平分配”**：对于普通进程，彻底废除 `sleep_avg`、动态 `bonus` 与 `active`/`expired` 双数组，改用基于静态优先级查表得到的**负荷权重（`prio_to_weight`）**来衡量每个进程应得的 CPU 份额（即下一课将深入剖析的 CFS）。虽然红黑树入队/出队的理论复杂度是 `O(log N)`，但单核上同时处于可运行状态的进程数 `N` 通常只有几个到几十个，`log N` 的开销微乎其微，换来的却是极度简洁、可预测、零魔法参数的调度行为。

---

## 二、全景可视化图解（Mermaid Visual Map）

### 2.1 核心数据结构与模块化调度类拓扑

下面的拓扑图展示了每 CPU 运行队列 `struct rq`、进程描述符 `struct task_struct`、可调度实体 `struct sched_entity` 以及编译期串接的 `struct sched_class` 调度类链条之间的指针与嵌套关系：

```mermaid
flowchart LR
  subgraph PerCPU["每 CPU 运行队列 (DEFINE_PER_CPU)"]
    RQ["struct rq (runqueues)"]
    RT_RQ["内嵌 struct rt_rq rt (实时子队列)"]
    CFS_RQ["内嵌 struct cfs_rq cfs (CFS 红黑树子队列)"]
    RQ --> RT_RQ
    RQ --> CFS_RQ
  end

  subgraph Task["进程描述符与调度属性"]
    TS["struct task_struct"]
    SE["内嵌 struct sched_entity se (load / vruntime / run_node)"]
    PRIO["优先级字段 (static_prio / normal_prio / prio / rt_priority)"]
    POL["调度策略 policy (SCHED_FIFO / RR / NORMAL / BATCH / IDLE)"]
    TS --> SE
    TS --> PRIO
    TS --> POL
  end

  subgraph Classes["编译期静态调度类链 (struct sched_class)"]
    RT_CLS["rt_sched_class (SCHED_FIFO / SCHED_RR)"]
    FAIR_CLS["fair_sched_class (SCHED_NORMAL / BATCH / IDLE)"]
    IDLE_CLS["idle_sched_class (swapper 空闲进程)"]
    RT_CLS -->|".next"| FAIR_CLS
    FAIR_CLS -->|".next"| IDLE_CLS
  end

  RQ -->|"curr / idle"| TS
  TS -->|".sched_class"| FAIR_CLS
  TS -.->|"实时策略时指向"| RT_CLS
  SE -.->|"run_node 挂入红黑树"| CFS_RQ
```

### 2.2 双路径触发与核心调度执行流

调度器并不是一个常驻后台的独立线程，而是通过**周期性时钟中断（被动检查）**与**内核路径阻塞/让出（主动调用）**两条路径驱动运转。下面的流程图完整描绘了 `scheduler_tick()` 与 `schedule()` 的协同配合：

```mermaid
flowchart TD
  subgraph Periodic["路径 A: 周期性触发 (时钟中断 HZ)"]
    TICK["scheduler_tick()"]
    T1["__update_rq_clock(rq) 与 update_cpu_load(rq)"]
    T2["curr->sched_class->task_tick(rq, curr)"]
    T3{"需要抢占当前进程?"}
    T4["设置 TIF_NEED_RESCHED 标志 (延迟调度)"]
    RET["中断 / 系统调用返回前检查 TIF_NEED_RESCHED"]
    TICK --> T1 --> T2 --> T3
    T3 -->|"是"| T4 --> RET
    T3 -->|"否"| DONE1["继续执行当前进程"]
  end

  subgraph Direct["路径 B: 主动触发 (阻塞睡眠 / sched_yield)"]
    BLK["内核路径置 TASK_INTERRUPTIBLE / UNINTERRUPTIBLE"]
  end

  RET --> SCHED["主调度器 schedule()"]
  BLK --> SCHED

  subgraph Core["核心调度器框架 schedule()"]
    S1["__update_rq_clock(rq) 并 clear_tsk_need_resched(prev)"]
    S2{"prev 非 TASK_RUNNING 且无待决信号?"}
    S3["deactivate_task() -> dequeue_task() 移出队列"]
    S4["prev->sched_class->put_prev_task(rq, prev)"]
    S5["pick_next_task(rq, prev): 依次询问 rt -> fair -> idle"]
    S6{"prev != next ?"}
    S7["rq->curr = next; context_switch(rq, prev, next)"]
    S8["被重新唤醒后检查 TIF_NEED_RESCHED (goto need_resched)"]
    SCHED --> S1 --> S2
    S2 -->|"是 (睡眠)"| S3 --> S4
    S2 -->|"否 (仍可运行或被信号唤醒)"| S4
    S4 --> S5 --> S6
    S6 -->|"是"| S7 --> S8
    S6 -->|"否"| S8
  end
```

---

## 三、核心数据结构与源码切片精讲（Curated Code Tour）

### 3.1 调度类接口 `struct sched_class` 与运行队列 `struct rq`

在 Linux 2.6.24 中，调度类的抽象接口定义在 `include/linux/sched.h`，而每 CPU 运行队列 `struct rq` 定义在 `kernel/sched.c`：

- 🔗 源码定位（Bootlin `v2.6.24`）：[`include/linux/sched.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/sched.h) / [`kernel/sched.c`](https://elixir.bootlin.com/linux/v2.6.24/source/kernel/sched.c)

```c
/* include/linux/sched.h (v2.6.24 精简版，略去 SMP 负载均衡钩子) */
struct sched_class {
    const struct sched_class *next;

    void (*enqueue_task) (struct rq *rq, struct task_struct *p, int wakeup);
    void (*dequeue_task) (struct rq *rq, struct task_struct *p, int sleep);
    void (*yield_task) (struct rq *rq);

    void (*check_preempt_curr) (struct rq *rq, struct task_struct *p);

    struct task_struct * (*pick_next_task) (struct rq *rq);
    void (*put_prev_task) (struct rq *rq, struct task_struct *p);

    void (*set_curr_task) (struct rq *rq);
    void (*task_tick) (struct rq *rq, struct task_struct *p);
    void (*task_new) (struct rq *rq, struct task_struct *p);
};

/* kernel/sched.c (v2.6.24 精简版) */
struct rq {
    unsigned long nr_running;
    #define CPU_LOAD_IDX_MAX 5
    unsigned long cpu_load[CPU_LOAD_IDX_MAX];
    struct load_weight load;

    struct cfs_rq cfs;        /* 内嵌 CFS 子就绪队列 */
    struct rt_rq rt;          /* 内嵌实时进程子就绪队列 */

    struct task_struct *curr, *idle;
    u64 clock;
};

static DEFINE_PER_CPU_SHARED_ALIGNED(struct rq, runqueues);
```

| 成员 / 方法 | 所属结构 | 核心职责与设计要点 |
| --- | --- | --- |
| `next` | `struct sched_class` | 编译期静态链接下一个低优先级调度类：`rt_sched_class -> fair_sched_class -> idle_sched_class` |
| `enqueue_task` / `dequeue_task` | `struct sched_class` | 进程唤醒入队与睡眠离队（同时更新 `se.on_rq` 标志与队列负荷），由 `activate_task` / `deactivate_task` 包装调用 |
| `put_prev_task` / `pick_next_task` | `struct sched_class` | **注意区分**：它们不负责入队/离队，而是负责在切换瞬间把 CPU 从 `prev` 手中收回（做运行时间记账），并选出下一个获得 CPU 的 `next` |
| `check_preempt_curr` | `struct sched_class` | 当新进程被唤醒（如 `wake_up_new_task`）时，检查它是否有资格抢占当前正在运行的进程 |
| `task_tick` | `struct sched_class` | 周期性时钟中断时由 `scheduler_tick()` 回调，用于更新运行时间并决定是否设置 `TIF_NEED_RESCHED` |
| `cfs` / `rt` | `struct rq` | `rq` 自身并不直接串接进程链表，而是把管理权完全下放给内嵌的各调度类专属子队列 |
| `runqueues` | 每 CPU 变量 | 系统为每个 CPU 分配独立 `struct rq`，并通过 `cpu_rq(cpu)`、`this_rq()`、`task_rq(p)`、`cpu_curr(cpu)` 宏访问，避免多核锁争用 |

> [!TIP]
> **为什么 `task_struct` 中内嵌的是 `struct sched_entity se` 而非指针？**
> Linux 2.6.24 开始支持**组调度（Group Scheduling）**，调度器不仅能调度单个进程，还能把进程组当作一个调度实体。为了统一抽象，每个 `task_struct` 直接内嵌一个 `struct sched_entity` 实例，调度类只需操作 `sched_entity`，需要还原进程时通过 `container_of()` 宏反查即可，零额外内存分配开销。

### 3.2 内核优先级标度、三套优先级字段与权重表 `prio_to_weight`

用户空间的 `nice` 值范围是 `-20`（最高）到 `+19`（最低），而内核内部统一使用 `0~139` 的数值标度（数值越小，优先级越高）：`0~99` 专供实时进程，`100~139` 对应普通进程的 `nice` 值 `[-20, +19]`。

- 🔗 源码定位（Bootlin `v2.6.24`）：[`include/linux/sched.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/sched.h) / [`kernel/sched.c`](https://elixir.bootlin.com/linux/v2.6.24/source/kernel/sched.c)

```c
/* include/linux/sched.h & kernel/sched.c (v2.6.24) */
#define MAX_USER_RT_PRIO    100
#define MAX_RT_PRIO         MAX_USER_RT_PRIO
#define MAX_PRIO            (MAX_RT_PRIO + 40)   /* 140 */
#define DEFAULT_PRIO        (MAX_RT_PRIO + 20)   /* 120, 对应 nice = 0 */

#define NICE_TO_PRIO(nice)  (MAX_RT_PRIO + (nice) + 20)
#define PRIO_TO_NICE(prio)  ((prio) - MAX_RT_PRIO - 20)

static inline int normal_prio(struct task_struct *p)
{
    int prio;
    if (task_has_rt_policy(p))
        prio = MAX_RT_PRIO - 1 - p->rt_priority; /* rt_priority 越大越优先 */
    else
        prio = p->static_prio;
    return prio;
}

static int effective_prio(struct task_struct *p)
{
    p->normal_prio = normal_prio(p);
    /* 若已是实时进程，或因 RT-Mutex 优先级继承被临时提权至实时区间，则保持 prio 不变 */
    if (!rt_prio(p->prio))
        return p->normal_prio;
    return p->prio;
}

/* kernel/sched.c: nice [-20..+19] 映射为负荷权重，相邻级比值约为 1.25 */
static const int prio_to_weight[40] = {
 /* -20 */     88761,     71755,     56483,     46273,     36291,
 /* -15 */     29154,     23254,     18705,     14949,     11916,
 /* -10 */      9548,      7620,      6100,      4904,      3906,
 /*  -5 */      3121,      2501,      1991,      1586,      1277,
 /*   0 */      1024,       820,       655,       526,       423,
 /*   5 */       335,       272,       215,       172,       137,
 /*  10 */       110,        87,        70,        56,        45,
 /*  15 */        36,        29,        23,        18,        15,
};
```

为什么 `task_struct` 要同时维护 `static_prio`、`normal_prio` 和 `prio` 三个容易混淆的字段？对照下表一目了然：

| 进程类型 | `static_prio`（静态优先级） | `normal_prio`（常态优先级） | `prio`（调度器实际使用的动态优先级） |
| --- | --- | --- | --- |
| 普通非实时进程 | `100~139`（由 `nice` 决定） | 等于 `static_prio` | 等于 `static_prio` |
| 被临时提权的非实时进程（RT-Mutex 优先级继承） | `100~139`（保持不变） | 等于 `static_prio` | 临时落入 `0~99`，`effective_prio()` 保持其不变 |
| 实时进程（`SCHED_FIFO` / `SCHED_RR`） | `100~139`（保留备用） | `MAX_RT_PRIO - 1 - rt_priority`（`0~99`） | 保持实时优先级不变 |

而在计算 CPU 份额时，内核通过 `set_load_weight()` 把静态优先级查表转换为 `se.load.weight`（同时缓存 `inv_weight` 供无浮点乘法移位除法使用）：

- **1.25 倍几何级数的数学巧思**：假设进程 A 和 B 的 `nice` 值都是 `0`（权重均为 `1024`），两者各占 `50%` CPU。若把 B 的 `nice` 值加 1（优先级降低一级），B 的权重变为 `1024 / 1.25 ≈ 820`。此时 A 的 CPU 份额为 `1024 / (1024 + 820) ≈ 55%`，B 为 `45%`——**每调整 1 个 `nice` 级别，正好产生约 10% 的 CPU 时间份额差**。
- **特殊策略的权重**：实时进程权重固定为 `prio_to_weight[0] * 2`，而 `SCHED_IDLE` 进程固定为极小的 `WEIGHT_IDLEPRIO`（`2`），确保它只在系统空闲时拾遗补缺（注意 `SCHED_IDLE` 是用户态策略，属于 `fair_sched_class`，并非每 CPU 的内核 0 号 `idle` 线程）。

### 3.3 双引擎协作：`scheduler_tick()` 与 `schedule()`

有了 `sched_class` 的封装，核心调度器的两个主入口变得异常清爽，几乎完全沦为“记账 + 委托分发器”：

- 🔗 源码定位（Bootlin `v2.6.24`）：[`kernel/sched.c`](https://elixir.bootlin.com/linux/v2.6.24/source/kernel/sched.c)

```c
/* kernel/sched.c (v2.6.24 精简版) */
void scheduler_tick(void)
{
    int cpu = smp_processor_id();
    struct rq *rq = cpu_rq(cpu);
    struct task_struct *curr = rq->curr;

    __update_rq_clock(rq);          /* 更新运行队列时钟 */
    update_cpu_load(rq);            /* 更新 cpu_load[] 历史负载数组 */
    if (curr != rq->idle)
        curr->sched_class->task_tick(rq, curr);
}

static inline struct task_struct *
pick_next_task(struct rq *rq, struct task_struct *prev)
{
    const struct sched_class *class;
    struct task_struct *p;

    /* 热点快路径：若所有可运行进程都是普通 CFS 进程，直接走 fair_sched_class */
    if (likely(rq->nr_running == rq->cfs.nr_running)) {
        p = fair_sched_class.pick_next_task(rq);
        if (likely(p))
            return p;
    }

    class = sched_class_highest;    /* 起点为 &rt_sched_class */
    for ( ; ; ) {
        p = class->pick_next_task(rq);
        if (p)
            return p;
        class = class->next;        /* rt -> fair -> idle (兜底必然返回 rq->idle) */
    }
}

asmlinkage void __sched schedule(void)
{
    struct task_struct *prev, *next;
    struct rq *rq;
    int cpu;

need_resched:
    preempt_disable();
    cpu = smp_processor_id();
    rq = cpu_rq(cpu);
    prev = rq->curr;

    __update_rq_clock(rq);
    clear_tsk_need_resched(prev);

    if (prev->state && !(preempt_count() & PREEMPT_ACTIVE)) {
        if (unlikely((prev->state & TASK_INTERRUPTIBLE) &&
                     unlikely(signal_pending(prev))))
            prev->state = TASK_RUNNING;
        else
            deactivate_task(rq, prev, 1);  /* 最终调用 sched_class->dequeue_task */
    }

    prev->sched_class->put_prev_task(rq, prev);
    next = pick_next_task(rq, prev);

    if (likely(prev != next)) {
        rq->curr = next;
        context_switch(rq, prev, next);    /* 切换页表与硬件上下文，见 02-3 */
    }

    preempt_enable_no_resched();
    if (unlikely(test_thread_flag(TIF_NEED_RESCHED)))
        goto need_resched;
}
```

逐行精读这段核心代码，有三个细节极易被初学者忽略：

1. **`__sched` 修饰符**：它把 `schedule()` 以及所有可能调用 `schedule()` 的阻塞函数编译进 ELF 的 `.sched.text` 专属代码段，目的是在内核打印调用栈（如 `/proc/<pid>/wchan` 查看进程阻塞在何处）时，能够自动过滤掉调度器自身，直接指出真正导致睡眠的业务函数。
2. **`pick_next_task()` 的快路径与兜底机制**：绝大多数时候系统里并没有可运行的实时进程，因此内核先判断 `rq->nr_running == rq->cfs.nr_running`，命中后直接跳进 `fair_sched_class.pick_next_task(rq)`；若未命中，才从 `rt_sched_class` 开始顺链遍历。由于链表末尾的 `idle_sched_class` 永远能返回 `rq->idle`，这个 `for (;;)` 循环保证必然终止。
3. **末尾的 `goto need_resched`**：`context_switch()` 返回后，当前代码其实是在“原进程某天被重新切回 CPU 后”恢复执行的（此时栈上局部变量 `prev` 已过时）。内核必须用 `test_thread_flag(TIF_NEED_RESCHED)` 重新检查当前进程是否刚一回来就又被标记了抢占，若是，则立刻跳回 `need_resched` 再调度一轮。

---

## 四、本机终端小观察（Zero-Setup Hands-on Peek）

不需要编译内核，直接在终端里使用两条只读命令，就能亲眼看到正在运行的调度类、静态 `nice` 值以及各类策略的优先级范围：

```bash
# 1. 观察进程的 PID、nice 值 (NI)、优先级 (PRI) 与调度类缩写 (CLS)
ps -eo pid,ni,pri,cls,comm | head -n 15

# 2. 查看内核支持的调度策略及其静态/实时优先级范围
chrt -m
```

代表性输出如下：

```text
    PID  NI PRI CLS COMMAND
      1   0  19  TS systemd
      2   0  19  TS kthreadd
      3   0  19  TS pool_workqueue_release
      4 -20  39  TS kworker/R-rcu_gp
      5 -20  39  TS kworker/R-sync_wq
     11   0  19  TS kworker/0:1-events
     15   0  19  TS ksoftirqd/0
---
SCHED_OTHER 最小/最大优先级	: 0/0
SCHED_FIFO 最小/最大优先级	: 1/99
SCHED_RR 最小/最大优先级	: 1/99
SCHED_BATCH 最小/最大优先级	: 0/0
SCHED_IDLE 最小/最大优先级	: 0/0
SCHED_DEADLINE 最小/最大优先级	: 0/0
SCHED_EXT 最小/最大优先级	: 0/0
```

观察要点：

- `CLS` 列中的 `TS` 表示 Time Sharing（即 `SCHED_NORMAL` / `SCHED_OTHER`，由 `fair_sched_class` 管理）；如果系统中有实时进程，这里会显示 `FF`（`SCHED_FIFO`）或 `RR`（`SCHED_RR`），由 `rt_sched_class` 管理。
- `chrt -m` 清晰印证了内核的优先级分层：只有 `SCHED_FIFO` 和 `SCHED_RR` 拥有 `1~99` 的实时优先级（`rt_priority`）；而 `SCHED_OTHER`、`SCHED_BATCH`、`SCHED_IDLE` 的实时优先级均为 `0/0`，它们的相对重要性完全由 `nice` 值（`-20..+19`）查表 `prio_to_weight` 决定。

> [!NOTE]
> 在现代 Linux 5.x/6.x 宿主机上运行上述命令时，你会注意到两个小差异：其一，`chrt -m` 额外多出了 `SCHED_DEADLINE`（截止时间调度类）和 `SCHED_EXT`（eBPF 可扩展调度类），而 `Linux 2.6.24` 中仅有前 5 种策略；其二，`ps` 输出的 `PRI` 列采用的是用户态反向展示习惯（数值越大越优先：`NI=0` 显示 `PRI=19`，`NI=-20` 显示 `PRI=39`），与内核内部 `0~139`（数值越小越优先）的表示方向恰好相反。

---

## 五、双书伴读导航（Dual-Book Reading Guide）

- **主干必读**：《深入 Linux 内核架构》第 2 章 `2.5 调度器的实现`（包括 `2.5.1 概观`、`2.5.2 数据结构`、`2.5.3 处理优先级`、`2.5.4 核心调度器`）。建议重点精读 **图 2-13（调度子系统各组件概观）**、**图 2-14（内核优先级标度）**、**表 2-3（对各种类型的进程计算优先级）** 与 **图 2-15（静态优先级和负荷之间关系）**，把 `rq -> sched_class -> schedule()` 的架构关系刻在脑中。
- **初读可略过**：`2.5.2` 中关于 SMP 负载均衡和组调度的扩展字段、`2.5.3` 中 `inv_weight` 借助乘法与移位做定点数除法的底层数学推导、`2.5.4` 中 `update_cpu_load()` 的衰减平均技巧以及“惰性 FPU 模式”（底层上下文切换已在上一课 `02-3` 详述）。
- **底层补漏**：《深入理解 Linux 内核（第 3 版）》第 7 章《进程调度》中的 **`调度策略`**、**`普通进程的调度`**（含 `基本时间片`、`动态优先级和平均睡眠时间`、`活动和过期进程`）、**`数据结构 runqueue`**（图 7-1 双 `prio_array_t` 队列）以及 **`schedule()函数`**（`直接调用` vs `延迟调用`）。对照阅读这一章，能帮你深刻体会 2.6.11 的 `O(1)` 启发式调度器为何维护成本失控，从而真正看懂 2.6.24 模块化重构的历史必然性。

---

## 六、自测思考题（Checkpoints）

### 思考题 1：为什么 Linux 社区宁愿放弃 `O(1)` 调度器的常数级选进程复杂度，也要换成入队/出队复杂度为 `O(log N)` 的新架构？

<details>
<summary>💡 点击展开参考解析</summary>

1. **大 O 复杂度掩盖了真实世界的常数与规模**：在 Linux 系统中，同一时刻在单个 CPU 的运行队列里处于 `TASK_RUNNING` 状态的进程数 `N` 通常只有几个到几十个（绝大多数进程都在睡眠等待 I/O）。对于 `N = 16` 或 `N = 64`，红黑树的 `O(log N)` 不过是 4~6 次指针比较，与一次上下文切换或 Cache 失效的开销相比几乎可以忽略不计；而且 CFS 在红黑树中缓存了最左节点 `rb_leftmost`，因此**挑选下一个进程本身依然是 `O(1)`**。
2. **启发式算法的工程失控远比 `log N` 致命**：`O(1)` 调度器之所以被淘汰，不是因为位图不好用，而是因为它绑定的“固定时间片 + `sleep_avg` 交互式打分 + `active`/`expired` 滞留特权”高度依赖脆弱的经验参数，在复杂桌面、音视频和混合负载下频繁出现误判和延迟抖动。新架构用 `sched_class` 解耦策略，并用纯数学的权重比例（`prio_to_weight`）取代启发式猜测，彻底消除了调参噩梦。

</details>

### 思考题 2：`task_struct` 为什么要同时保存 `static_prio`、`normal_prio` 和 `prio` 三个优先级字段？`sched_fork()` 为什么把子进程的 `p->prio` 初始化为 `current->normal_prio` 而不是 `current->prio`？

<details>
<summary>💡 点击展开参考解析</summary>

1. **三套字段各司其职**：
   - `static_prio` 记录进程通过 `nice` 获得的静态优先级（`100~139`），除非用户显式调用 `nice()`/`setpriority()`，否则一生不变。
   - `normal_prio` 是根据进程当前调度策略计算出的“常态优先级”：普通进程等于 `static_prio`，实时进程等于 `MAX_RT_PRIO - 1 - rt_priority`（`0~99`）。
   - `prio` 才是调度器真正在运行时参考的动态优先级。平时 `prio == normal_prio`，但当普通进程持有实时互斥量（RT-Mutex）并发生**优先级反转**时，内核会临时把它的 `prio` 提升到实时区间（`0~99`），等释放锁后再通过 `normal_prio` 恢复原状，避免破坏 `static_prio`。
2. **防止临时提权泄漏给子进程**：如果父进程恰好在持有 RT-Mutex、处于临时提权状态时调用了 `fork()`，把子进程的 `p->prio` 设为 `current->normal_prio` 就能确保子进程只继承父进程的“正常”优先级，而不会白白捡到一个不属于它的实时优先级。

</details>

### 思考题 3：为什么 `scheduler_tick()` 在时钟中断里发现当前进程需要让出 CPU 时，只设置 `TIF_NEED_RESCHED` 标志，而不直接在中断上下文中调用 `schedule()`？

<details>
<summary>💡 点击展开参考解析</summary>

1. **中断上下文禁止睡眠与调度**：`scheduler_tick()` 运行在硬中断（时钟中断）上下文中，此时并不属于某个可控的进程执行流，而且可能正打断内核持有某些自旋锁（spinlock）或关闭内核抢占（`preempt_count > 0`）的临界区。如果直接在硬中断里调用 `schedule()` 切走进程，会导致中断处理程序无法及时向中断控制器发送 EOI、自旋锁死锁以及内核栈混乱。
2. **延迟调度（Lazy Rescheduling）的安全边界**：只设置 `TIF_NEED_RESCHED` 是一个极轻量的原子标志写入操作。内核会在**安全检查点**（例如硬中断返回用户态前、系统调用返回用户态前，或在可抢占内核中 `preempt_enable()` 使抢占计数归零时）统一检查该标志，再安全地调用 `schedule()` 完成进程切换。

</details>

---

> 📚 **课程导航**：[上一课：02-3 进程上下文切换](./02-3-context-switch-hardware.md) | [返回总目录](../../README.md) | [下一课：02-5 完全公平调度器 CFS](./02-5-cfs-and-vruntime.md)

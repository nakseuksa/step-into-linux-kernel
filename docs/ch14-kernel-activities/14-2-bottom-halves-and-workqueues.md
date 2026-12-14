> 📚 **课程导航**：[上一课：14-1 硬件中断与异常](./14-1-hardware-irq-and-idt.md) | [返回总目录](../../README.md) | [下一课：15-1 系统的心跳节拍](../ch15-time-management/15-1-hz-jiffies-and-timer-wheel.md)

# 14-2 上半部 vs 下半部的设计哲学：Softirq、Tasklet、工作队列与等待队列

> **阅读指南**
> - **预计阅读时间**：20~25 分钟
> - **内核版本基准**：`Linux 2.6.24`（辅以 `Linux 2.6.11` 的 `preempt_count` 与栈切换底层视角）
> - **核心关键词**：`Top Half`、`Bottom Half`、`softirq`、`ksoftirqd`、`tasklet`、`workqueue`、`wait_queue_head_t`、`completion`

---

## 一、核心矛盾与设计取舍（Why Before How）

上一课我们看到，当网卡收到数据包或磁盘完成 DMA 传输时，硬件会拉高 IRQ 引脚，强行打断 CPU 当前的工作，跳入中断服务例程（ISR）。此时内核立刻面临一对尖锐的工程矛盾：

1. **硬件响应要求“极快”**：在硬件中断处理期间，当前 IRQ 线（甚至本地 CPU 的全部硬中断）处于屏蔽状态。如果 ISR 霸占 CPU 几毫秒不撒手，网卡环形缓冲区很快就会溢出丢包、键盘按键会丢失、系统时钟节拍也会出现漂移。
2. **业务逻辑往往“很重”**：收到一个网络帧后，内核需要校验和计算、拆解以太网/IP/TCP 报头、查找 Socket 并唤醒接收进程；磁盘 I/O 完成后，可能还要触发文件系统回调甚至申请内存。这些工作耗时远超微秒级，甚至可能需要**睡眠等待某个锁或资源**——而中断上下文没有进程身份，绝对禁止调用 `schedule()` 发生进程切换。

### 朴素方案为何行不通？

如果把所有工作一股脑塞进硬件 ISR（朴素的单体中断方案），高负载网络服务器瞬间就会陷入“丢包 -> 重传 -> 更多中断 -> 更严重丢包”的死亡螺旋。反之，如果为了防阻塞，强行要求所有驱动代码都轮询等待资源，CPU 算力又会被白白空转耗尽。

### Linux 2.6 的架构取舍：上半部 + 下半部二分法与三层延迟体系

Linux 内核给出的经典解法是把中断处理一劈为二：
- **上半部（Top Half）**：即硬件 ISR 本身。只干“火烧眉毛”的事——应答中断控制器、把易失寄存器里的数据拷贝到内存缓冲区、给内核立个“待办标记”，然后微秒级退场，立刻恢复硬件中断响应。
- **下半部（Bottom Half）**：在**开硬件中断**的环境下，从容消化耗时的协议解析、块设备回调等重活。

> [!IMPORTANT]
> 早期 Linux 2.4 曾存在一种字面就叫 `BH`（Bottom Half）的全局串行延迟机制，在多核时代成了性能瓶颈，已在 2.5 开发周期被彻底废弃。如今我们说“下半部”，指的是一种**分层设计思想**，具体由 Linux 2.6 的三套机制落地：**Softirq（软中断）**、**Tasklet** 与 **Workqueue（工作队列）**。

为什么内核不做一个“万能下半部”，而非要同时维护三种机制？答案藏在**并发性能、编程复杂度与能否睡眠**的三难权衡中：

| 维度 | Softirq（软中断） | Tasklet | Workqueue（工作队列） |
| :--- | :--- | :--- | :--- |
| **执行上下文** | 中断上下文（不可抢占、无用户空间） | 中断上下文（基于 Softirq 实现） | **进程上下文**（由内核线程执行） |
| **能否睡眠/阻塞** | 严禁睡眠 | 严禁睡眠 | **允许睡眠、等待锁与 I/O** |
| **同类型多核并发** | **允许**（同一软中断可同时跑在多核） | **禁止**（内核保证同一实例串行） | 允许不同工作项并发，每核队列串行 |
| **分配方式** | 编译期静态注册（最多 32 个槽位） | 运行期动态创建（驱动友好） | 运行期动态创建或复用默认 `events` |
| **同步与心智负担** | 极高（必须完全可重入、手动加自旋锁） | 低（无需担心自身重入） | 低（可使用常规互斥锁/信号量） |
| **典型场景** | 网络收发包、块层完成、定时器、调度均衡 | 大多数外设驱动（声卡、普通网卡等） | 需要睡眠的复杂驱动回调、异步刷盘 |

### 延伸矛盾：软中断风暴与 `ksoftirqd` 的诞生

软中断虽然快，却带来一个棘手的新问题：网卡在遭遇流量洪峰时，每次软中断执行完，可能又有新数据包到达并重新激活 `NET_RX_SOFTIRQ`。此时内核面临两难：
- **策略 A（绝不重查）**：`do_softirq()` 跑完一轮就退出。缺点是哪怕机器此时完全空闲，新挂起的软中断也得苦等下一次时钟中断才能被处理，网络延迟惨不忍睹。
- **策略 B（死循环重查）**：只要位图非空就一直跑。缺点是一旦爆发数据包风暴，CPU 将永远陷在中断返回路径里，用户态进程被彻底“饿死”。

Linux 2.6 的折中极为优雅：**有限重试 + 线程兜底**。`__do_softirq()` 最多连续重试 `MAX_SOFTIRQ_RESTART`（10 次）；如果 10 轮过后仍有源源不断的新软中断，它便不再死磕，而是唤醒每个 CPU 专属的内核线程 **`ksoftirqd/n`**（优先级很低，nice 值为 19）。这样一来，系统空闲时 `ksoftirqd` 会立刻接盘保证低延迟；系统繁忙时用户进程也能凭借更高优先级抢到 CPU，彻底避免饿死。

而在进程上下文（如工作队列或系统调用）中，当任务需要“停下来等一个异步事件”时，内核还提供了两块协作基石：**等待队列（Wait Queue）**用于通用事件睡眠与防惊群唤醒，**完成量（Completion）**则在其上封装了“一次性操作同步”，优雅消除“先通知后等待”的竞态。

---

## 二、全景可视化图解（Mermaid Visual Map）

### 图 1：上半部到三种下半部机制的数据结构与执行拓扑

下面这张拓扑图串联了硬件中断上半部（`do_IRQ`）如何通过三套完全不同的队列与执行载体，将繁重工作推迟到开中断环境甚至进程上下文中：

```mermaid
flowchart LR
    subgraph TOP["上半部 (硬件中断上下文)"]
        IRQ["硬件 IRQ 触发 do_IRQ()"]
        ISR["驱动 ISR (快速抄数据并立标记)"]
        IRQ --> ISR
    end

    subgraph SOFT["下半部 1: Softirq (中断上下文)"]
        PEND["每 CPU 位图 __softirq_pending"]
        VEC["全局表 softirq_vec[32]"]
        KSOFT["每 CPU 线程 ksoftirqd/n"]
        PEND --> VEC
        PEND -. "超 10 轮转交" .-> KSOFT
    end

    subgraph TASK["下半部 2: Tasklet (基于 Softirq)"]
        TVEC["每 CPU 链表 tasklet_vec / tasklet_hi_vec"]
        TNODE["struct tasklet_struct (带 RUN/SCHED 位)"]
        TVEC --> TNODE
    end

    subgraph WQ["下半部 3: Workqueue (进程上下文)"]
        CWQ["每 CPU 队列 cpu_workqueue_struct"]
        WLIST["双向链表 worklist (struct work_struct)"]
        WORKER["工作者线程 events/n (可睡眠)"]
        WQH["等待队列 more_work (wait_queue_head_t)"]
        CWQ --> WLIST
        CWQ --> WQH
        WQH -. "wake_up 唤醒" .-> WORKER
        WLIST --> WORKER
    end

    ISR -- "raise_softirq()" --> PEND
    ISR -- "tasklet_schedule()" --> TVEC
    VEC -- "TASKLET_SOFTIRQ 回调" --> TVEC
    ISR -- "schedule_work()" --> CWQ
```

### 图 2：`__do_softirq()` 与 `ksoftirqd` 的防饥饿协作流转

这张流程图展示了中断退出时 `do_softirq()` 如何通过“快照位图 + 开中断执行 + 10 轮上限 + 移交 `ksoftirqd`”四步连招，同时兼顾低延迟与公平性：

```mermaid
flowchart TD
    START["检查点触发 do_softirq() (如 irq_exit / local_bh_enable)"]
    CHK_INT{"in_interrupt() 非零?"}
    RET_EARLY["直接返回 (防止重入与嵌套)"]
    CHK_PEND{"local_softirq_pending() 非零?"}
    BH_DIS["__local_bh_disable() 递增软中断计数 (仅循环前执行一次)"]
    SNAP["快照 pending 位图并清零原位图 (restart 循环入口)"]
    IRQ_EN["local_irq_enable() 打开硬件中断"]
    LOOP["按编号 0..31 顺序执行 softirq_vec[i].action()"]
    IRQ_DIS["local_irq_disable() 重新关中断并重读 pending"]
    CHK_RETRY{"仍有新 pending 且重试次数未达 10?"}
    WAKE_D["调用 wakeup_softirqd() 唤醒 ksoftirqd/n"]
    BH_EN["递减软中断计数并恢复中断状态"]
    KTHREAD["ksoftirqd/n 在进程上下文循环 do_softirq() + cond_resched()"]

    START --> CHK_INT
    CHK_INT -- "是" --> RET_EARLY
    CHK_INT -- "否" --> CHK_PEND
    CHK_PEND -- "否" --> RET_EARLY
    CHK_PEND -- "是" --> BH_DIS
    BH_DIS --> SNAP
    SNAP --> IRQ_EN
    IRQ_EN --> LOOP
    LOOP --> IRQ_DIS
    IRQ_DIS --> CHK_RETRY
    CHK_RETRY -- "是" --> SNAP
    CHK_RETRY -- "否 (pending 已清空)" --> BH_EN
    CHK_RETRY -- "否 (达 10 轮仍有 pending)" --> WAKE_D
    WAKE_D --> BH_EN
    WAKE_D -. "等待调度器选中" .-> KTHREAD
```

---

## 三、核心数据结构与源码切片精讲（Curated Code Tour）

### 切片 1：Softirq 核心表、`__do_softirq()` 与 `ksoftirqd` 守护进程

软中断的数据结构极致精简，全局只有一张 32 项的 `softirq_vec` 数组，优先级严格按照枚举下标从 `0` 开始排列。

- 源码坐标：[`include/linux/interrupt.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/interrupt.h) & [`kernel/softirq.c`](https://elixir.bootlin.com/linux/v2.6.24/source/kernel/softirq.c)（Linux `v2.6.24`）

```c
/* include/linux/interrupt.h */
enum {
    HI_SOFTIRQ = 0,       /* 最高优先级 tasklet */
    TIMER_SOFTIRQ,        /* 内核定时器 */
    NET_TX_SOFTIRQ,       /* 网络发送 */
    NET_RX_SOFTIRQ,       /* 网络接收 */
    BLOCK_SOFTIRQ,        /* 块设备异步请求完成 */
    TASKLET_SOFTIRQ,      /* 常规 tasklet */
    SCHED_SOFTIRQ,        /* SMP 周期性负载均衡 */
#ifdef CONFIG_HIGH_RES_TIMERS
    HRTIMER_SOFTIRQ,      /* 高分辨率定时器 */
#endif
};

struct softirq_action {
    void (*action)(struct softirq_action *);
    void *data;
};

/* kernel/softirq.c (精简去噪版) */
#define MAX_SOFTIRQ_RESTART 10

asmlinkage void __do_softirq(void)
{
    struct softirq_action *h;
    __u32 pending;
    int max_restart = MAX_SOFTIRQ_RESTART;

    pending = local_softirq_pending();
    __local_bh_disable((unsigned long)__builtin_return_address(0));

restart:
    /* 1. 关中断状态下清零本地位图，此后新触发的软中断可安全写入 */
    set_softirq_pending(0);

    /* 2. 打开硬件中断，允许硬件 IRQ 正常打断软中断 */
    local_irq_enable();

    h = softirq_vec;
    do {
        if (pending & 1)
            h->action(h);
        h++;
        pending >>= 1;
    } while (pending);

    /* 3. 重新关中断，检查执行期间是否有新的软中断到来 */
    local_irq_disable();
    pending = local_softirq_pending();
    if (pending && --max_restart)
        goto restart;

    /* 4. 超过 10 轮仍有积压，移交 ksoftirqd 内核线程 */
    if (pending)
        wakeup_softirqd();

    __local_bh_enable();
}
```

**核心逻辑拆解**：
- **为何进入 `__do_softirq()` 后要立即 `__local_bh_disable()`？** 这看似反直觉，实则至关重要。因为第 2 步打开硬件中断后，新的硬件 IRQ 随时可能进来；当那个硬件 IRQ 结束调用 `irq_exit()` 时，会再次试图执行 `do_softirq()`。此时 `preempt_count` 的软中断计数器（位 `8~15`）已非零，`in_interrupt()` 会返回真，从而把嵌套的 `do_softirq()` 挡在门外，保证**同一 CPU 上的软中断严格串行**。
- **每 CPU 独立位图**：`local_softirq_pending()` 读取的是每 CPU 变量 `irq_stat[cpu].__softirq_pending`。正因为每个 CPU 有自己的待决位图，网卡驱动才能在不同核上同时运行 `NET_RX_SOFTIRQ`，榨干多核吞吐量。
- **`ksoftirqd` 主循环**：在 `kernel/softirq.c` 中，每个 CPU 的 `ksoftirqd` 线程在被唤醒后执行 `while (local_softirq_pending()) { do_softirq(); cond_resched(); }`。注意里面的 `cond_resched()`：每跑完一轮软中断，如果当前线程被设置了 `TIF_NEED_RESCHED`，它会主动让出 CPU 给高优先级用户进程，彻底杜绝饥饿。

---

### 切片 2：Tasklet 的串行锁与 Workqueue 的指针低位复用技巧

大多数驱动不需要多核同类型并发的极致性能，更需要“写起来不容易出并发 Bug”的延迟工具，这就是 Tasklet 与 Workqueue 登场的原因。

- 源码坐标：[`include/linux/interrupt.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/interrupt.h)、[`kernel/softirq.c`](https://elixir.bootlin.com/linux/v2.6.24/source/kernel/softirq.c) & [`include/linux/workqueue.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/workqueue.h)（Linux `v2.6.24`）

```c
/* include/linux/interrupt.h */
struct tasklet_struct {
    struct tasklet_struct *next;
    unsigned long state;          /* 位 0: TASKLET_STATE_SCHED, 位 1: TASKLET_STATE_RUN */
    atomic_t count;               /* 0 表示启用，非 0 表示被 tasklet_disable() 禁用 */
    void (*func)(unsigned long);
    unsigned long data;
};

/* kernel/softirq.c: TASKLET_SOFTIRQ 的核心回调 (精简版) */
static void tasklet_action(struct softirq_action *a)
{
    struct tasklet_struct *list;

    local_irq_disable();
    list = __get_cpu_var(tasklet_vec).list;
    __get_cpu_var(tasklet_vec).list = NULL;  /* 原子摘下整条链表 */
    local_irq_enable();

    while (list) {
        struct tasklet_struct *t = list;
        list = list->next;

        /* 尝试置位 TASKLET_STATE_RUN，保证同一 tasklet 绝不在两核并发 */
        if (tasklet_trylock(t)) {
            if (!atomic_read(&t->count)) {
                if (!test_and_clear_bit(TASKLET_STATE_SCHED, &t->state))
                    BUG();
                t->func(t->data);
                tasklet_unlock(t);
                continue;
            }
            tasklet_unlock(t);
        }
        /* 若正在另一 CPU 运行或被禁用，重新挂回链表头部并再次激活软中断 */
        local_irq_disable();
        t->next = __get_cpu_var(tasklet_vec).list;
        __get_cpu_var(tasklet_vec).list = t;
        __raise_softirq_irqoff(TASKLET_SOFTIRQ);
        local_irq_enable();
    }
}

/* include/linux/workqueue.h */
struct work_struct {
    atomic_long_t data;           /* 低 2 位存标志(如 WORK_STRUCT_PENDING)，高位存指针 */
    struct list_head entry;       /* 挂入 cpu_workqueue_struct->worklist */
    work_func_t func;             /* 工作者线程调用的回调，参数即 work_struct 本身 */
};

struct delayed_work {
    struct work_struct work;
    struct timer_list timer;      /* 借助内核定时器实现延迟入队 */
};
```

**关键设计亮点表**：

| 机制/字段 | 设计意图与底层技巧 |
| :--- | :--- |
| `TASKLET_STATE_SCHED` | 防止同一个 `tasklet` 在尚未执行前被重复插入链表，多次 `tasklet_schedule()` 只会合并执行一次 |
| `tasklet_trylock()` | 底层调用 `!test_and_set_bit(TASKLET_STATE_RUN, &t->state)`；在单核系统上为空操作，在 SMP 上充当专属自旋锁，若锁失败则把任务放回链表稍后重试 |
| `work_struct.data` | 2.6.24 的经典“微优化”：所有架构的指针至少 4 字节对齐，最低 2 位恒为 `0`。内核借用低 2 位存放 `WORK_STRUCT_PENDING` 等标志，用 `WORK_STRUCT_FLAG_MASK (3UL)` 掩码拆解，既省下了一个字段，又用 `atomic_long_t` 保证了标志修改的原子性 |
| `events` 默认工作队列 | 创建独立工作队列（`create_workqueue()`）会为每个 CPU 派生一个内核线程，开销不小；普通驱动直接调用 `schedule_work()` 投递到共享的 `events` 队列即可（但切忌在里面长时间阻塞，以免拖累同队列其他任务） |

---

### 切片 3：内核异步协作双基石——等待队列与完成量

当工作队列线程或系统调用需要等待磁盘 I/O 完成时，绝不能用 `while (!ready);` 死等，而要借助**等待队列**安全入睡；如果只是等待某个一次性操作结束，**完成量**则是更防错的封装。

- 源码坐标：[`include/linux/wait.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/wait.h)、[`kernel/sched.c`](https://elixir.bootlin.com/linux/v2.6.24/source/kernel/sched.c) & [`include/linux/completion.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/completion.h)（Linux `v2.6.24`）

```c
/* include/linux/wait.h */
struct __wait_queue_head {
    spinlock_t lock;              /* 保护队列头，中断上下文也可能调用 wake_up() */
    struct list_head task_list;   /* 串联所有睡眠的 wait_queue_t */
};
typedef struct __wait_queue_head wait_queue_head_t;

struct __wait_queue {
    unsigned int flags;           /* 0 或 WQ_FLAG_EXCLUSIVE (独占唤醒) */
    void *private;                /* 通常指向睡眠进程的 task_struct */
    wait_queue_func_t func;       /* 唤醒回调，如 autoremove_wake_function */
    struct list_head task_list;
};
typedef struct __wait_queue wait_queue_t;

/* 经典防丢失唤醒循环：必须实现为宏，以便直接传入 C 条件表达式 */
#define __wait_event(wq, condition)                                     \
do {                                                                    \
    DEFINE_WAIT(__wait);                                                \
    for (;;) {                                                          \
        prepare_to_wait(&wq, &__wait, TASK_UNINTERRUPTIBLE);            \
        if (condition)                                                  \
            break;                                                      \
        schedule();                                                     \
    }                                                                   \
    finish_wait(&wq, &__wait);                                          \
} while (0)

/* kernel/sched.c: 遍历唤醒并防止“惊群效应” */
static void __wake_up_common(wait_queue_head_t *q, unsigned int mode,
                             int nr_exclusive, int sync, void *key)
{
    wait_queue_t *curr, *next;
    list_for_each_entry_safe(curr, next, &q->task_list, task_list) {
        unsigned flags = curr->flags;
        if (curr->func(curr, mode, sync, key) &&
            (flags & WQ_FLAG_EXCLUSIVE) && !--nr_exclusive)
            break;
    }
}

/* include/linux/completion.h */
struct completion {
    unsigned int done;            /* 事件完成计数：先 complete 后 wait 时直接放行 */
    wait_queue_head_t wait;       /* 内嵌标准等待队列 */
};
```

**逐行精讲**：
1. **如何化解“惊群效应（Thundering Herd）”？** 假设有 100 个进程在等同一把独占锁，如果事件到来时把 100 个进程全唤醒，最终只有 1 个能抢到锁，其余 99 个又得白跑一趟上下文切换继续睡。内核的做法是：普通等待者插在队列**头部**，带 `WQ_FLAG_EXCLUSIVE` 标志的独占等待者插在队列**尾部**。调用 `wake_up()` 时 `nr_exclusive` 设为 `1`，`__wake_up_common()` 唤醒所有头部普通进程后，只要成功唤醒 `1` 个尾部独占进程就立刻 `break`！
2. **完成量（`struct completion`）为何比裸等待队列更安全？** 在异步场景里，经常出现“工作线程干得太快，在主线程调用 `wait_for_completion()` 之前就已经调用了 `complete()`”。凭借 `done` 计数器，每次 `complete()` 会把 `done` 加 1；当主线程随后调用 `wait_for_completion()` 时，发现 `done > 0`，只需递减 `done` 便直接返回，绝不会永久死睡。若调用 `complete_all()`，内核会将 `done` 设为 `UINT_MAX / 2`，让所有当前和未来的等待者全部直接放行。

---

## 四、本机终端小观察（Zero-Setup Hands-on Peek）

不需要编译任何内核代码，直接在你的 Linux 终端执行下面两条只读命令，就能亲眼看到本课主角在系统里的实时脉搏：

```bash
# 1. 查看每个 CPU 上各类软中断的累计执行次数
cat /proc/softirqs

# 2. 查看负责软中断兜底与工作队列执行的内核守护线程
ps -ef | grep -E "\[ksoftirqd/|\[events/|\[kworker/" | head -n 15
```

**典型输出示例（以多核主机为例，部分列已折叠）**：

```text
                    CPU0       CPU1       CPU2       CPU3 ...
          HI:        154          2          0          0
       TIMER:     949202     728403     808409     357138
      NET_TX:        138         33        145         96
      NET_RX:       6464       2855       7141       4179
       BLOCK:          1         26      22451          0
     TASKLET:     161427      44119     121553      54608
       SCHED:    9267131    4278745    5102662    2847184
     HRTIMER:        557        193        621        187
         RCU:    6594689    5500595    5741161    4025173

UID          PID  PPID  C STIME TTY          TIME CMD
root          11     2  0 16:35 ?        00:00:02 [kworker/0:1-events]
root          12     2  0 16:35 ?        00:00:00 [kworker/0:0H-kblockd]
root          15     2  0 16:35 ?        00:00:00 [ksoftirqd/0]
root          26     2  0 16:35 ?        00:00:00 [ksoftirqd/2]
```

**观察要点**：
- `/proc/softirqs` 的行顺序几乎原封不动地对应了 `enum` 中的软中断优先级表：`HI` 居首，其后是 `TIMER`、`NET_TX`、`NET_RX`、`BLOCK`、`TASKLET`、`SCHED`、`HRTIMER`。每一列对应一个 CPU 核，直观印证了“软中断按每 CPU 位图独立并行触发”的设计。
- `ps -ef` 中可以看到所有内核线程的父进程都是 PID 2（`kthreadd`），其中 `[ksoftirqd/0]`、`[ksoftirqd/2]` 正是每个 CPU 专属的软中断防饥饿守护进程。

> [!NOTE]
> 在现代 5.x/6.x 内核中，`/proc/softirqs` 相比 2.6.24 多出了 `IRQ_POLL` 与 `RCU` 两行；此外，自 Linux 2.6.36 引入并发管理工作队列（cmwq）后，原先每个工作队列独占的 `[events/0]`、`[kblockd/0]` 线程被演进为统一的共享线程池（表现为 `[kworker/0:1-events]`、`[kworker/0:0H-kblockd]`）。尽管线程调度模型更精细，但“软中断在中断上下文冲锋、`ksoftirqd` 兜底、工作队列在进程上下文承接可睡眠任务”的三层哲学与 2.6 一脉相承。

---

## 五、双书伴读导航（Dual-Book Reading Guide）

- **主干必读**：《深入 Linux 内核架构》第 14 章
  - **14.2 软中断**（含 **14.2.1 开启软中断处理**、**14.2.2 软中断守护进程**）：重点精读图 14-11 `do_softirq` 的代码流程图，体会 `MAX_SOFTIRQ_RESTART` 与 `ksoftirqd` 的配合。
  - **14.3 tasklet**（含 **14.3.1 创建 tasklet**、**14.3.2 注册 tasklet**、**14.3.3 执行 tasklet**）：重点看 `TASKLET_STATE_SCHED` 与 `TASKLET_STATE_RUN` 两个状态位如何分工。
  - **14.4 等待队列和完成量**（含 **14.4.1 等待队列**、**14.4.2 完成量**、**14.4.3 工作队列**）与 **14.5 小结**：重点掌握 `__wait_event()` 宏、`WQ_FLAG_EXCLUSIVE` 防惊群、完成量的 `done` 计数器语义，以及 `work_struct` 的 `atomic_long_t data` 低位复用技巧。
- **初读可略过**：
  - 14.4.1 中已经标记废弃的旧式 `sleep_on` 系列函数兼容接口；
  - 14.4.3 中涉及电源管理与系统休眠的 `create_freezable_workqueue` 细节。
- **底层补漏**：《深入理解 Linux 内核（第 3 版）》第 4 章
  - **“软中断及 tasklet”**与**“软中断”**小节：强烈建议补充阅读**表 4-10 `preempt_count` 的字段划分**（看清抢占计数、软中断计数、硬中断计数如何压缩在同一个 32 位整数中）、`do_softirq()` 在 4KB 栈配置下切换 `softirq_ctx` 栈的步骤，以及 `ksoftirqd` 节对“永不重查 vs 无限重查”两种极端策略的深刻对比。
  - **“工作队列”**小节：可补充阅读**表 4-12 `cpu_workqueue_struct` 结构的字段**，了解 `flush_workqueue()` 如何用 `insert_sequence` / `remove_sequence` 序列号精确等待既有任务排空而不被新任务拖死。

---

## 六、自测思考题（Checkpoints）

### 问题 1
为什么 `__do_softirq()` 在执行软中断回调函数之前，要先调用 `__local_bh_disable()` 禁用本地软中断，却紧接着调用 `local_irq_enable()` 打开硬件中断？这两步是不是互相矛盾？

<details>
<summary>💡 点击展开参考解析</summary>

完全不矛盾，这正是下半部设计最精妙的一环：
1. **打开硬件中断（`local_irq_enable()`）**是为了兑现下半部的核心承诺——软中断可能耗时较长（如解析一大批网络包），期间必须允许硬件 IRQ 正常打断 CPU，避免外设丢包或时钟丢失。
2. **禁用本地软中断（`__local_bh_disable()`）**则是为了应对“开硬中断”带来的副作用：假设软中断执行到一半，被一个新的硬件中断打断了；当该硬件中断处理完毕调用 `irq_exit()` 时，会照例调用 `do_softirq()`。由于此时当前 CPU 的 `preempt_count` 中软中断计数器已被加 1，`do_softirq()` 开头的 `in_interrupt()` 检查就会直接返回，从而阻止在同一个 CPU 上并发/嵌套执行第二个 `__do_softirq()` 实例。新触发的软中断只会乖乖记录在位图里，等当前这一轮循环结束后自然被处理。

</details>

### 问题 2
假设你在编写一个 Linux 2.6 设备驱动，需要在一个延迟回调中调用 `kmalloc(4096, GFP_KERNEL)` 或获取一个信号量 `down(&sem)`。如果把它放进 `tasklet` 里会有什么后果？为什么放进 `workqueue` 就安全了？

<details>
<summary>💡 点击展开参考解析</summary>

`kmalloc(..., GFP_KERNEL)` 在内存紧张时可能触发页面回收并睡眠，`down(&sem)` 在锁被占用时也会让当前任务睡眠。
- **放进 `tasklet` 会导致内核崩溃（Oops / 死锁）**：因为 `tasklet` 是挂载在 `TASKLET_SOFTIRQ` 之下执行的，属于**中断上下文**。中断上下文借用的是恰好被打断的那个无辜进程的内核栈（或独立软中断栈），没有独立的进程描述符供调度器保存状态并重新唤醒。一旦在中断上下文调用 `schedule()`，不仅会把无辜进程永远挂起，内核的 `scheduling while atomic` 检测也会直接报错。
- **放进 `workqueue` 则完全安全**：工作队列中的 `work_struct` 是由内核专门创建的**工作者线程**（如 `events/0`）在循环中取出来执行的。工作者线程是货真价实的内核进程（拥有自己的 `task_struct` 和内核栈），运行在**进程上下文**。即使回调中发生睡眠，调度器也会平滑地把该工作者线程切出，等内存就绪或信号量释放后再将其唤醒继续执行。

</details>

### 问题 3
仔细看切片 3 中的 `__wait_event(wq, condition)` 宏：为什么它必须**先**调用 `prepare_to_wait()` 把当前进程挂入等待队列并将状态设为 `TASK_UNINTERRUPTIBLE`，**然后**再判断 `if (condition) break;`？如果改成“先判断 `if (!condition)`，不满足再调用 `prepare_to_wait()` 并 `schedule()`”，会出什么 Bug？

<details>
<summary>💡 点击展开参考解析</summary>

如果“先查条件、后入队设状态”，就会触发经典的**丢失唤醒（Lost Wakeup）竞态条件**：
1. 进程 A 检查 `condition`，发现为假，准备去睡眠。
2. **就在此时（A 还没来得及把自己加入等待队列）**，另一个 CPU 上的硬件中断或进程 B 完成了任务，把 `condition` 置为真，并调用了 `wake_up(&wq)`。但因为 A 此时还不在队列里，这次唤醒扑了个空！
3. 接着进程 A 继续执行，把自己加入 `wq`、把状态改成 `TASK_UNINTERRUPTIBLE` 并调用 `schedule()`。从此再也没有人来唤醒 A，进程 A 陷入永久死睡。

而先调用 `prepare_to_wait()`（在自旋锁保护下入队并设置 `TASK_UNINTERRUPTIBLE`），再检查 `condition`，就彻底堵死了这个窗口：如果事件发生在 `prepare_to_wait()` 之前，随后的 `if (condition)` 检查会立刻发现条件已满足并 `break`；如果事件发生在 `prepare_to_wait()` 之后，因为 A 已经在队列中，`wake_up()` 必然能把 A 的状态改回 `TASK_RUNNING`，即使 A 紧接着调用 `schedule()` 也会立即被调度回来，绝不会丢失唤醒。

</details>

---

> 📚 **课程导航**：[上一课：14-1 硬件中断与异常](./14-1-hardware-irq-and-idt.md) | [返回总目录](../../README.md) | [下一课：15-1 系统的心跳节拍](../ch15-time-management/15-1-hz-jiffies-and-timer-wheel.md)

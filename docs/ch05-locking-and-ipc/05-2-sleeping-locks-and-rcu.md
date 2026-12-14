> 📚 **课程导航**：[上一课：05-1 并发与自旋锁](./05-1-concurrency-and-spinlocks.md) | [返回总目录](../../README.md) | [下一课：05-3 IPC、管道与信号](./05-3-ipc-pipes-and-signals.md)

# 05-2 睡眠锁与无锁读巅峰设计：信号量、互斥量与 RCU

> ⏱️ **预计阅读时间**：25 分钟 ｜ 🎯 **内核版本基准**：`Linux 2.6.24`（底层实现对比参考 `2.6.11`）｜ 🔑 **核心关键词**：`semaphore`、`mutex`、快慢路径、`rwlock_t` 缓存行乒乓、`RCU`、宽限期（Grace Period）、静止状态（Quiescent State）、`percpu_counter`

---

## 一、核心矛盾与设计取舍（Why Before How）

在上一课中，我们看到自旋锁（`spinlock_t`）通过“原地空转忙等”解决了短临界区的互斥问题。但如果把自旋锁直接推广到整个内核，马上会撞上两堵南墙：

### 矛盾一：长临界区与“烧光 CPU”的困局

假设进程 A 拿到锁后，需要发起一次耗时 5 毫秒的磁盘 I/O，或者调用可能触发内存回收（因而必须睡眠）的 `kmalloc(..., GFP_KERNEL)`。如果此时进程 B 还在用自旋锁原地 `pause` 空转，CPU 会白白空耗数百万个时钟周期；更致命的是，如果在持锁期间强行调用 `schedule()` 睡眠，整个核上的其他进程甚至中断响应都可能被拖入死锁深渊。

**工程解法：睡眠锁（Sleeping Locks）**。拿不到锁时，不再原地空转，而是将当前进程的状态置为 `TASK_UNINTERRUPTIBLE`（或 `TASK_INTERRUPTIBLE`），挂入锁自带的等待队列，主动调用 `schedule()` 让出 CPU。等持锁者释放锁时，再由唤醒机制把睡眠进程重新放回运行队列。

在早期的 Linux 2.6 内核中，睡眠互斥一直由通用的**信号量（`struct semaphore`）**兼任（通过 `DECLARE_MUTEX` 将计数初始化为 1）。但信号量是为了支持“允许 N 个并发访问者”甚至“跨进程通知（A 加锁、B 解锁）”而生的，结构笨重、语义宽泛，不利于编译器和硬件做极致优化。因此从 **Linux 2.6.16** 起，内核专门引入了轻量级**互斥量（`struct mutex`）**：
- **语义收窄换速度**：严格二值（只允许 1 个持有者）、严格归属（谁加锁谁解锁）、禁止在中断上下文使用。
- **快慢路径分离（Fast Path / Slow Path）**：现实中 99% 的锁获取都是无竞争的。`mutex_lock()` 在快路径上仅用一条原子减指令把 `count` 从 `1` 改为 `0` 就直接返回，完全不碰内部的自旋锁与等待队列；只有在发生竞争（`count < 0`）时，才掉入慢路径去排队睡眠。

> [!IMPORTANT]
> **睡眠锁的铁律**：无论是 `semaphore` 还是 `mutex`，都**严禁在硬中断、软中断（Softirq/Tasklet）或持有自旋锁的原子上下文中使用**。因为中断上下文没有独立的进程描述符（`current` 借用的是被打断进程的身份），一旦调用 `schedule()` 睡眠就会导致内核崩溃（`BUG: scheduling while atomic`）。

### 矛盾二：读多写少场景下，传统读写锁为何依然拖垮多核？

对于路由表、VFS 目录项缓存（dcache）、模块链表这类“99.9% 是读、0.1% 是写”的数据结构，朴素思路是改用**读写自旋锁（`rwlock_t`）**或**读写信号量（`struct rw_semaphore`）**，允许多个读者并发进入临界区。

然而在多核（SMP）机器上，传统 `rwlock_t` 的扩展性依然惨不忍睹！原因藏在硬件缓存一致性协议（MESI）里：
- 在 `rwlock_t` 中，所有读者共享同一个 32 位 `lock` 计数变量（初始 `0x01000000`，每来一个读者原子减 1，离开时原子加 1）。
- 哪怕当前**没有任何写者**，16 个 CPU 核心同时执行 `read_lock()` / `read_unlock()` 时，每个核都在用带 `LOCK` 前缀的原子指令**修改同一个内存地址**。
- 这会导致包含该锁的 **64 字节缓存行（Cache Line）** 在 16 个核心的 L1/L2 缓存之间剧烈地互相失效、来回搬运——即臭名昭著的**缓存行乒乓（Cache Line Bouncing）**。核心越多，读吞吐量反而越低！

**破局巅峰：RCU（Read-Copy-Update，读-拷贝-更新）**。既然缓存行乒乓的根源是“读者写了共享计数器”，那就干脆让**读者什么共享内存都不写**！RCU 的核心哲学可以浓缩为三句话：
1. **读（Read）**：读者只需禁止本地抢占（`preempt_disable()`），通过带数据依赖屏障的指针读取共享对象——**零原子指令、零共享写、零缓存行乒乓**。
2. **拷贝并更新（Copy & Update）**：写者绝不原地修改旧对象，而是先 `kmalloc` 一个新副本填好数据，再用内存屏障保证初始化可见后，**原子替换全局指针**（发布新版本）。新读者立刻看到新对象，老读者继续安全地读旧对象，读写完全并发！
3. **延迟回收（Grace Period）**：写者不能立刻 `kfree` 旧对象，而必须等待一个**宽限期（Grace Period）**——直到系统里**所有在线 CPU 都至少经历过一次静止状态（Quiescent State）**（如进程切换、返回用户态、进入 idle 循环）。由于 RCU 读者严禁睡眠，任何经历过进程切换的 CPU 必定已经退出了旧的读临界区，此时释放旧对象 100% 安全。

---

## 二、全景可视化图解（Mermaid Visual Map）

### 图 1：`struct mutex` 快慢路径与等待队列拓扑

下面的拓扑图展示了 `mutex_lock()` 如何通过 `count` 的三态（`1` / `0` / 负值）将绝大多数无竞争调用拦截在快路径，仅在竞争时借助内部 `wait_lock` 操作双向等待链表 `wait_list`。

```mermaid
flowchart TD
    subgraph S1["struct mutex 核心布局 (include/linux/mutex.h)"]
        M["struct mutex"]
        C["atomic_t count (1:未锁 / 0:已锁无等待 / 负值:已锁有等待)"]
        WL["spinlock_t wait_lock (保护 wait_list 的内部短锁)"]
        WHEAD["struct list_head wait_list (FIFO 等待者链表头)"]
        M --> C
        M --> WL
        M --> WHEAD
    end

    subgraph S2["等待队列节点 (位于睡眠进程的内核栈上)"]
        W1["struct mutex_waiter #1 (task: 进程B)"]
        W2["struct mutex_waiter #2 (task: 进程C)"]
        WHEAD --> W1
        W1 --> W2
    end

    CALL["进程调用 mutex_lock()"] --> FAST{"快路径: 原子减 count 结果是否非负?"}
    FAST -- "是 (由 1 变为 0, 无竞争)" --> WIN["直接持锁进入临界区 (零排队开销)"]
    FAST -- "否 (由 0 变为 -1, 发生竞争)" --> SLOW["慢路径: __mutex_lock_slowpath()"]
    SLOW --> ACQ["获取 wait_lock, 将 waiter 挂入 wait_list"]
    ACQ --> SLEEP["置状态为 TASK_UNINTERRUPTIBLE, 释放 wait_lock 并 schedule()"]
    SLEEP -. "持锁者 mutex_unlock() 慢路径唤醒" .-> RETRY["被唤醒后重新竞争 count, 成功后出队"]
```

### 图 2：RCU 读-拷贝-更新与宽限期（Grace Period）全时序

观察写者发布新指针后，新老读者如何无锁并发共存，以及内核如何借助各 CPU 的**静止状态（Quiescent State）**判定宽限期结束并异步回收旧对象。

```mermaid
sequenceDiagram
    participant R1 as 读者A (CPU 1)
    participant PTR as 全局指针 g_ptr
    participant W as 写者 (CPU 0)
    participant R2 as 读者B (CPU 2)
    participant RCU as RCU 软中断回收器

    R1->>PTR: rcu_read_lock() + rcu_dereference(g_ptr) 获取 old_obj
    Note over R1: CPU 1 禁止抢占，安全读取 old_obj

    W->>W: kmalloc 分配 new_obj 并填充新字段
    W->>PTR: rcu_assign_pointer(g_ptr, new_obj) 含 smp_wmb 屏障
    Note over PTR: 指针原子切换为 new_obj

    R2->>PTR: rcu_read_lock() + rcu_dereference(g_ptr) 获取 new_obj
    W->>RCU: call_rcu(old_obj.rcu_head, free_cb) 开启宽限期

    R1->>R1: rcu_read_unlock() 退出读临界区
    R1-->>RCU: CPU 1 发生进程切换 (经历静止状态 QS)
    R2->>R2: rcu_read_unlock() 并返回用户态
    R2-->>RCU: CPU 2 返回用户态 (经历静止状态 QS)
    W-->>RCU: CPU 0 发生进程切换 (经历静止状态 QS)

    Note over RCU: 所有在线 CPU 均已通过 QS，宽限期 (Grace Period) 结束
    RCU->>RCU: 批量执行回调 free_cb(old_obj) 释放旧内存
```

---

## 三、核心数据结构与源码切片精讲（Curated Code Tour）

### 切片 1：经典互斥量 `struct mutex` 与快慢路径调度

源码位置：[`include/linux/mutex.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/mutex.h) 与 [`kernel/mutex.c`](https://elixir.bootlin.com/linux/v2.6.24/source/kernel/mutex.c)（Linux `v2.6.24` 精简去噪版）

```c
/* include/linux/mutex.h */
struct mutex {
    /* 1: unlocked, 0: locked, negative: locked, possible waiters */
    atomic_t            count;
    spinlock_t          wait_lock;
    struct list_head    wait_list;
};

struct mutex_waiter {
    struct list_head    list;
    struct task_struct  *task;
};

/* kernel/mutex.c */
void inline fastcall __sched mutex_lock(struct mutex *lock)
{
    might_sleep();
    /*
     * 快路径：在 x86 上尝试将 count 原子减 1。
     * 若原本是 1，减完为 0（非负），直接持锁返回；
     * 若结果 < 0，则跳转调用 __mutex_lock_slowpath 排队睡眠。
     */
    __mutex_fastpath_lock(&lock->count, __mutex_lock_slowpath);
}

void fastcall __sched mutex_unlock(struct mutex *lock)
{
    /*
     * 快路径：在 x86 上将 count 原子加 1。
     * 若加完后 > 0（0 -> 1），说明没有等待者，直接返回；
     * 否则说明有进程在 wait_list 睡眠，进入慢路径唤醒队首等待者。
     */
    __mutex_fastpath_unlock(&lock->count, __mutex_unlock_slowpath);
}
```

#### 核心字段与信号量对比表

| 维度 | `struct semaphore`（经典信号量） | `struct mutex`（专用互斥量） | `struct rt_mutex`（实时互斥量） |
| :--- | :--- | :--- | :--- |
| **核心计数/状态** | `atomic_t count`（可初始化为任意正数 `N`）+ `int sleepers` | `atomic_t count`（严格三态：`1` / `0` / 负值） | `struct task_struct *owner`（记录当前持有者） |
| **等待队列结构** | `wait_queue_head_t wait`（通用等待队列） | `struct list_head wait_list` + `spinlock_t wait_lock` | `struct plist_head wait_list`（按优先级排序的链表） |
| **归属与用途** | 允许跨任务唤醒（A 执行 `down`，B 执行 `up`） | 严格归属（必须由同一任务加锁并解锁） | 支持**优先级继承（PI）**，解决无限制优先级反转 |
| **静态初始化宏** | `DECLARE_MUTEX(name)`（已逐步被替代） | `DEFINE_MUTEX(name)` | `DEFINE_RT_MUTEX(name)` |

**关键细节拆解**：
1. `might_sleep()` 是一个极为实用的调试钩子：只要内核开启了调试选项，在中断上下文或持自旋锁期间误调 `mutex_lock()`，哪怕锁当前没竞争、不会真的睡眠，内核也会立刻打印堆栈警告，帮开发者提前揪出隐患。
2. 为什么《深入 Linux 内核架构》5.2.8 节特别提到**实时互斥量（`rt_mutex`）**？假设低优先级进程 C 持锁，高优先级进程 A 等锁，此时中等优先级进程 B 抢占了 C，就会导致 A 被 B 无限期拖延（**无限制优先级反转**）。`rt_mutex` 通过把 `wait_list` 换成按优先级排序的 `plist_head`，并在 `rt_mutex_setprio()` 中临时把持锁者 C 的动态优先级提升到与 A 齐平，从而彻底化解这一经典难题。

---

### 切片 2：RCU 零锁读、指针发布与异步回调引擎

源码位置：[`include/linux/rcupdate.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/rcupdate.h) 与 [`kernel/rcupdate.c`](https://elixir.bootlin.com/linux/v2.6.24/source/kernel/rcupdate.c)（Linux `v2.6.24` 精简去噪版）

```c
/* include/linux/rcupdate.h */
struct rcu_head {
    struct rcu_head *next;
    void (*func)(struct rcu_head *head);
};

/* 经典 RCU 读侧临界区：仅禁止内核抢占，无任何共享内存写入！ */
#define rcu_read_lock() \
    do { \
        preempt_disable(); \
    } while (0)

#define rcu_read_unlock() \
    do { \
        preempt_enable(); \
    } while (0)

/* 读者安全解引用：防止编译器缓存旧值，并在弱序 CPU 上插入数据依赖屏障 */
#define rcu_dereference(p)     ({ \
    typeof(p) _________p1 = ACCESS_ONCE(p); \
    smp_read_barrier_depends(); \
    (_________p1); \
})

/* 写者安全发布：先 smp_wmb() 确保新对象字段写完，再原子更新指针 */
#define rcu_assign_pointer(p, v) \
    ({ \
        if (!__builtin_constant_p(v) || ((v) != NULL)) \
            smp_wmb(); \
        (p) = (v); \
    })

/* include/linux/rcupdate.h：每 CPU 的 RCU 回调三段队列（由 kernel/rcupdate.c 驱动批处理） */
struct rcu_data {
    long            quiescbatch;    /* 当前正在等待的宽限期批次号 */
    int             passed_quiesc;  /* 本 CPU 是否已通过静止状态 (QS) */
    struct rcu_head *nxtlist;       /* 新提交的回调（尚未开启宽限期） */
    struct rcu_head *curlist;       /* 正在等待当前宽限期结束的回调 */
    struct rcu_head *donelist;      /* 宽限期已结束、可立刻执行的回调 */
    /* 省略尾指针与统计计数 */
};
```

#### RCU 核心机制四步走读

1. **为什么 `rcu_assign_pointer` 必须带 `smp_wmb()`？**
   现代 CPU 与编译器可能将“填充 `new_ptr->val = 42`”与“执行 `g_ptr = new_ptr`”乱序重排。如果没有写屏障，其他核上的读者可能拿到了非空的 `new_ptr`，却读到尚未初始化的垃圾字段！`smp_wmb()` 强制所有字段写入在指针发布前全局可见。
2. **多个写者同时更新怎么办？**
   RCU 只解决“读者与写者”之间的并发，**绝不解决写者之间的互斥**。如果有多个写者，写者侧仍需用 `spinlock_t` 或 `mutex` 串行化更新流程。
3. **三段回调队列（`nxtlist` -> `curlist` -> `donelist`）的批处理艺术**：
   写者调用 `call_rcu(&old->rcu_head, my_free_cb)` 时，内核只是把 `rcu_head` 挂到本 CPU 私有的 `nxtlist` 上就立刻返回（无需等待）。时钟滴答（tick）与 `RCU_SOFTIRQ` 软中断周期性检查全局批次是否所有 CPU 都汇报了 `passed_quiesc == 1`：一旦某批次完成，`curlist` 整体移入 `donelist` 批量执行回调，同时 `nxtlist` 整体晋升为下一批 `curlist`。一次宽限期可以一次性回收成百上千个旧对象，摊薄成本近乎为零！
4. **同步释放 `synchronize_rcu()`**：
   如果写者身处进程上下文且不在乎短暂睡眠，可以直接调用 `synchronize_rcu()`。它内部其实就是在栈上注册一个 `call_rcu` 回调并利用完成量（completion）睡眠，等宽限期结束被回调唤醒后，写者自己调用 `kfree(old)`。

---

### 切片 3：速览近似每 CPU 计数器（`struct percpu_counter`）

在网络包统计、VFS 打开文件数或内存页计数等场景中，即使没有复杂链表，仅仅对一个全局 `atomic_t` 频繁加减，也会引发与 `rwlock_t` 一样的缓存行乒乓。Linux 2.6 的解法非常巧妙：**用轻微的实时精度妥协，换取极致的写扩展性**。

源码位置：[`include/linux/percpu_counter.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/percpu_counter.h)（Linux `v2.6.24`）

```c
struct percpu_counter {
    spinlock_t lock;
    s64 count;          /* 全局汇总值（近似准确） */
    s32 *counters;      /* 每 CPU 私有增量数组，消除跨核缓存行竞争 */
};

#if NR_CPUS >= 16
#define FBC_BATCH   (NR_CPUS * 2)
#else
#define FBC_BATCH   (NR_CPUS * 4)
#endif
```

- **高频更新（`percpu_counter_add`）**：CPU 只修改属于自己的 `counters[cpu]` 槽位，完全不加锁、不碰全局 `count`。只有当本核累积的局部偏差绝对值超过阈值 `FBC_BATCH` 时，才获取一次 `lock`，把偏差合并回全局 `count` 并把本核槽位清零。
- **快读 vs 准读**：调用 `percpu_counter_read()` 直接无锁读取 `count`（误差在 `± NR_CPUS * FBC_BATCH` 以内）；只有在极少数需要绝对精确值的时刻（如卸载文件系统检查泄漏），才调用 `percpu_counter_sum()` 加锁遍历所有 CPU 槽位求和。

---

## 四、本机终端小观察（Zero-Setup Hands-on Peek）

我们不需要编译内核，直接在终端里就能“看到”正在运行中的 RCU 软中断批处理引擎与内核并发线程！请在终端执行以下只读命令：

```bash
# 1. 观察各 CPU 上 RCU 软中断的触发次数（每次批处理回调或推进宽限期状态机都会累加）
head -n 1 /proc/softirqs && grep -i "RCU" /proc/softirqs

# 2. 查看内核中的 RCU 宽限期管理线程与每 CPU 迁移线程
ps -ef | grep -E "rcu|migration" | head -n 12
```

**典型输出示例**：

```text
                    CPU0       CPU1       CPU2       CPU3       CPU4       CPU5 ...
         RCU:    6701787    5591062    5829432    4075796    5355330    3651165 ...
root           4       2  0 16:35 ?        00:00:00 [kworker/R-rcu_gp]
root          16       2  0 16:35 ?        00:00:43 [rcu_preempt]
root          19       2  0 16:35 ?        00:00:00 [migration/0]
...
```

**观察解读**：
- `/proc/softirqs` 中的 `RCU:` 这一行数字通常高达数百万次且均匀分布在所有 CPU 上——这正是系统里海量 VFS 路径查找、网络连接释放、进程退出等操作不断通过 `call_rcu()` 批量触发宽限期与回调回收的真实足迹！
- 当你在不同锁原语（自旋锁、读写锁、互斥量、信号量、RCU）之间拿捏不准“当前上下文能不能睡眠、该选哪把锁”时，强烈建议随时对照本仓库的速查表：[cheatsheets/02-locking-and-context.md](../../cheatsheets/02-locking-and-context.md)。

> [!NOTE]
> 在现代 64 位 Linux（如 5.x/6.x）上，你会看到 `[rcu_preempt]`、`[kworker/R-rcu_gp]` 等专用内核线程，这是因为现代内核引入了可抢占 RCU（Preemptible RCU）与树形分层 RCU（Tree RCU）来扩展到上千核心；但在本课基准 Linux `2.6.24` 中，经典 RCU 依靠 `RCU_SOFTIRQ` 软中断与全局位图即可清晰完整地诠释“静止状态 + 宽限期 + 回调批处理”的全部本质。

---

## 五、双书伴读导航（Dual-Book Reading Guide）

- **主干必读（《深入 Linux 内核架构》第 5 章）**：
  - **5.2.3 信号量**：掌握 `struct semaphore` 结构、`down` / `down_interruptible` / `down_trylock` / `up` 语义。
  - **5.2.4 RCU 机制**：精读核心 API（`rcu_read_lock`、`rcu_dereference`、`rcu_assign_pointer`、`synchronize_rcu`、`call_rcu`）以及第 2 小节的 RCU 链表变体（`list_add_rcu`、`list_del_rcu`、`list_for_each_rcu`）。
  - **5.2.6 读者/写者锁** & **5.2.8 互斥量**：对比 `rwlock_t`、`rw_semaphore`、`struct mutex` 与 `struct rt_mutex`（重点理解优先级反转与优先级继承）。
  - **5.2.9 近似的 per-CPU 计数器**（图 5-1）& **5.2.10 锁竞争与细粒度锁**：建立多核可扩展性（Scalability）的工程直觉。
- **初读可略过**：
  - **5.2.7 大内核锁（BKL）**：了解其作为历史遗留产物为何被废弃即可，不必深究 `PREEMPT_BKL` 细节。
  - **5.2.5 内存和优化屏障**中过于琐碎的特定架构重排细节可先记住 `smp_wmb()` / `barrier()` 的工程语义，后续结合驱动开发再回看。
- **底层补漏（《深入理解 Linux 内核（第 3 版）》第 5 章）**：
  - **“读 / 写自旋锁”与“顺序锁”**：强烈推荐一读！书中给出了 x86 下 `rwlock_t` `0x01000000` 编码的底层汇编，能让你一眼看穿读锁为何依然触发缓存行乒乓；顺带补充了《深入 Linux 内核架构》未详述的**顺序锁（`seqlock_t`）**。
  - **“读-拷贝-更新（RCU）”**：清晰列出了 CPU 经历静止状态（Quiescent State）的三种具体情形（进程切换、用户态执行、空闲循环）。
  - **“信号量”与“获取和释放信号量”**：剖析了 `down()` / `__down()` 如何用 `sleepers` 字段实现无竞争快路径的底层汇编与 C 协同技巧。

---

## 六、自测思考题（Checkpoints）

### 思考题 1：为什么在经典的 Linux 2.6 RCU 读侧临界区（`rcu_read_lock()` 与 `rcu_read_unlock()` 之间）绝对不允许睡眠？

<details>
<summary>💡 点击展开参考解析</summary>

经典 RCU 判断一个宽限期（Grace Period）是否结束的唯一依据，是**系统中的每一个在线 CPU 是否都至少经历了一次静止状态（Quiescent State）**，而“CPU 执行一次进程切换（`schedule()`）”正是核心静止状态之一。

如果某个读者在持有 `old_ptr` 期间发生了睡眠，内核就会在该 CPU 上触发进程切换——RCU 状态机就会误以为“该 CPU 已经退出所有 RCU 读临界区，通过了静止状态”。一旦其他 CPU 也通过静止状态，宽限期提前宣告结束，写者注册的回调就会立刻 `kfree(old_ptr)`！等这个读者被唤醒继续访问 `old_ptr` 时，就会踩中悬空指针（Use-After-Free），直接引发内核 Oops 或静默数据损坏。正因如此，经典 `rcu_read_lock()` 直接等价于 `preempt_disable()`，严禁任何可能引发调度的操作。

</details>

### 思考题 2：既然 `struct mutex` 的快慢路径已经这么高效，为什么内核不把所有 `struct semaphore` 都删掉、全部替换成 `mutex`？

<details>
<summary>💡 点击展开参考解析</summary>

虽然内核中 90% 以上的二值信号量确实在 2.6.16 之后被陆续迁移成了 `struct mutex`，但信号量依然保留着两个 `mutex` 刻意放弃的能力：

1. **计数型并发控制（Counting Semaphore）**：当某个硬件资源池允许最多 `N`（`N > 1`）个进程同时访问时，必须使用初始 `count = N` 的信号量，而 `mutex` 严格限制同时只能有 1 个持有者。
2. **跨执行流同步（无所有权约束）**：`mutex` 要求“谁加锁、谁解锁”，而信号量允许进程 A 调用 `down()` 等待、由另一个进程 B（甚至中断处理程序）调用 `up()` 来唤醒它。（注：在现代内核代码中，这类纯事件通知场景更多推荐使用语义更清晰的完成量 `struct completion`，但在部分驱动和遗留子系统中仍可见信号量的身影。）

</details>

### 思考题 3：在 `rwlock_t` 与 RCU 之间做选型时，假设一个内核链表每秒被 16 个核读取 1000 万次，每分钟修改 1 次，且读者在遍历节点时不需要睡眠，应该选哪一个？如果修改频率变成每秒 100 万次呢？

<details>
<summary>💡 点击展开参考解析</summary>

- **每秒读 1000 万次、每分钟写 1 次**：毫不犹豫选择 **RCU**。若用 `rwlock_t`，16 个核心每秒 1000 万次的 `read_lock()`/`read_unlock()` 都在原子改写同一个 `lock` 字段，严重的缓存行乒乓会让多核吞吐量暴跌；而 RCU 读者零共享写、几乎零开销，每分钟一次的写者拷贝与宽限期延迟完全可以忽略不计。
- **如果修改频率飙升至每秒 100 万次**：RCU 反而可能成为灾难！因为每次写操作都需要动态分配新副本（内存分配压力），且每秒产生的海量旧对象必须等到宽限期结束后才能释放，极易导致未回收内存暴涨（甚至触发 OOM），同时写者侧本身仍需自旋锁串行化。此时应重新评估数据结构（如哈希分桶细粒度锁、每 CPU 数据结构或无锁原子操作）而非盲目套用 RCU。

</details>

---

> 📚 **课程导航**：[上一课：05-1 并发与自旋锁](./05-1-concurrency-and-spinlocks.md) | [返回总目录](../../README.md) | [下一课：05-3 IPC、管道与信号](./05-3-ipc-pipes-and-signals.md)

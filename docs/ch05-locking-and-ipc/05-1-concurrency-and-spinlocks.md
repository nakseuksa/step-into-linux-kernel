> 📚 **课程导航**：[上一课：04-3 缺页异常处理](../ch04-virtual-memory/04-3-page-fault-handler.md) | [返回总目录](../../README.md) | [下一课：05-2 睡眠锁与 RCU](./05-2-sleeping-locks-and-rcu.md)

# 05-1 内核并发的根源与忙等锁：原子操作、自旋锁与内存屏障

> **阅读指南**
> - **预计阅读时间**：20 ~ 25 分钟
> - **内核版本基准**：`Linux 2.6.24`（底层硬件汇编细节辅以 `Linux 2.6.11` 剖析）
> - **核心关键词**：`竞态条件`、`内核并发源`、`atomic_t`、`LOCK 总线锁`、`spinlock_t`、`spin_lock_irqsave`、`barrier()`、`mb()/rmb()/wmb()`、`rwlock_t / seqlock_t`、`大内核锁 (BKL)`

---

## 一、核心矛盾与设计取舍（Why Before How）

### 1.1 教科书直觉的破产：为什么内核需要一整套锁家族？

初学者在写多线程程序时，往往以为"只要把所有共享数据用一把全局互斥锁（或者信号量）包起来，不就天下太平了吗？"甚至在 Linux 2.0 时代刚引入多处理器（SMP）支持时，内核开发者也确实干过类似的事——引入**大内核锁（Big Kernel Lock，BKL）**，规定同一时刻只允许一个 CPU 进入内核态执行关键路径。

但这个"一刀切"的朴素方案在现代内核中会瞬间撞上三堵高墙：

1. **吞吐量雪崩（粗粒度锁的代价）**：在 8 核甚至 64 核服务器上，如果 CPU 0 正在修改文件系统目录项，CPU 1~7 仅仅想处理网络收包或分配内存页，却全都被一把全局大锁挡在内核门外原地空转，多核扩展性（Scalability）直接退化为单核。
2. **上下文限制（不能随便睡眠）**：教科书里的信号量（`semaphore`）在抢不到锁时会把当前进程挂起并调用 `schedule()` 切换出去。然而，**硬中断处理程序（IRQ）和软中断（SoftIRQ / Tasklet）根本不属于任何进程上下文**——它们没有自己的 `task_struct` 可供调度器保存和唤醒！一旦在中断里尝试睡眠，整个内核会立刻崩溃。
3. **开销倒挂（杀鸡焉用牛刀）**：如果临界区只有两三条指令（例如给引用计数加 1，或者把一个节点插入链表），让进程经历"挂入等待队列 -> 上下文切换 -> 刷新流水线 -> 再次被唤醒"的完整睡眠流程，其耗时可能是临界区本身执行时间的成百上千倍。

### 1.2 内核并发的四大根源：就算只有单核，代码也会交错！

把内核想象成一位同时伺候"普通顾客"和"多位老板"的侍者（这是《深入理解 Linux 内核》中的经典比喻）：进程发起的系统调用/异常是"顾客请求"，外部硬件触发的中断是"老板命令"。即便在单核 CPU（UP）上，内核控制路径也不是按顺序一条条跑完的，而是存在四类交错并发源：

| 并发源 | 单核 (UP) 是否存在 | 多核 (SMP) 是否存在 | 典型打断方式 |
| :--- | :---: | :---: | :--- |
| **1. SMP 多处理器真正并行** | 否 | **是** | CPU 0 与 CPU 1 在物理时间上同时执行同一段内核代码，操作同一块共享内存 |
| **2. 内核抢占（`CONFIG_PREEMPT`）** | **是** | **是** | 进程 A 在内核态执行系统调用时，被时钟中断唤醒的高优先级进程 B 强行抢走 CPU |
| **3. 软中断 / Tasklet（可延迟函数）** | **是** | **是** | 进程上下文在内核态运行时，硬件中断返回前顺带触发 `do_softirq()`，插入执行下半部 |
| **4. 硬件中断（IRQ）** | **是** | **是** | 网卡、磁盘或时钟随时拉高 IRQ 线，强制暂停当前进程上下文（甚至低优先级中断） |

当两条并发路径未经协调地同时执行"读-修改-写"同一共享数据时，就会触发**竞态条件（Race Condition）**——最致命的是，这类 Bug 极度依赖微秒级的时序巧合，靠盲目试错几乎无法稳定复现，只能从架构设计上用**细粒度同步原语**彻底消除。

### 1.3 Linux 2.6 的分层取舍：把锁做成精密工具箱

面对上述矛盾，Linux 2.6 彻底放弃了"一把大锁保平安"的偷懒思维（BKL 被标记为历史遗迹并逐步清除），转而构建了按**保护粒度**与**上下文约束**分层的忙等同步工具箱：

- **最轻量（单个整数/位图）**：直接动用 CPU 硬件级的**原子操作（`atomic_t`）**，用 `LOCK` 前缀把"读-改-写"焊死为不可分割的单步，连锁都不用加。
- **超短临界区 / 中断上下文**：使用**自旋锁（`spinlock_t`）**——抢不到锁就在原地忙等（Spinning）而不睡眠，并根据是否与软中断/硬中断共享数据，衍生出 `_bh`、`_irq`、`_irqsave` 变体，精准防堵单核自锁。
- **读多写少场景**：进一步细分为**读写自旋锁（`rwlock_t`）**和写者优先的**顺序锁（`seqlock_t`）**，释放多核并发读潜力。
- **反抗编译器与 CPU 的"自作聪明"**：用**优化屏障（`barrier()`）**和**硬件内存屏障（`mb()` / `rmb()` / `wmb()`）**划定不可逾越的指令红线，确保无锁标志位与硬件 I/O 时序不被乱序摧毁。

> [!TIP]
> 至于临界区较长、允许睡眠的场景（如磁盘 I/O 等待），则交给下一课要讲的**信号量（`semaphore`）、互斥量（`mutex`）与免锁读取的 RCU**。本课聚焦于"不睡眠、贴近硬件"的忙等同步基石。

---

## 二、全景可视化图解（Mermaid Visual Map）

### 图 1：内核并发源、自旋锁变体矩阵与底层控制位拓扑

下面这张架构图展示了四大并发源如何映射到不同的自旋锁变体，以及这些锁在底层究竟拨动了哪些硬件与内核标志位：

```mermaid
flowchart TD
    subgraph S1["内核四大并发源"]
        C1["SMP 多核并行访问"]
        C2["内核抢占 CONFIG_PREEMPT"]
        C3["软中断 / Tasklet 下半部"]
        C4["硬件中断 IRQ 上半部"]
    end

    subgraph S2["自旋锁变体选型矩阵"]
        L1["spin_lock() : 仅防多核与内核抢占"]
        L2["spin_lock_bh() : 加锁并禁用本地软中断"]
        L3["spin_lock_irq() : 加锁并无条件关本地硬中断"]
        L4["spin_lock_irqsave() : 保存 EFLAGS 后关本地硬中断"]
    end

    subgraph S3["底层硬件与内核控制状态"]
        H1["spinlock_t.slock (1=未锁, 0或负=已锁)"]
        H2["thread_info.preempt_count (抢占计数 +1)"]
        H3["preempt_count 软中断位域 (local_bh_disable)"]
        H4["CPU EFLAGS.IF 位 (cli 清除 / pushf 保存)"]
    end

    C1 --> L1
    C2 --> L1
    C3 --> L2
    C4 --> L3
    C4 --> L4

    L1 --> H1
    L1 --> H2
    L2 --> H1
    L2 --> H3
    L3 --> H1
    L3 --> H4
    L4 --> H1
    L4 --> H4
```

### 图 2：单核中断自锁（Self-Deadlock）与 `spin_lock_irqsave` 破解时序

为什么和硬中断共享数据时，进程上下文绝不能只调用普通的 `spin_lock()`？看下面这场发生在**同一颗 CPU** 上的死锁惨剧：

```mermaid
sequenceDiagram
    participant Proc as 进程上下文 (CPU 0)
    participant Lock as spinlock_t (slock)
    participant IRQ as 硬中断处理程序 (CPU 0)

    Note over Proc,IRQ: 错误示范: 进程仅调用普通 spin_lock()
    Proc->>Lock: spin_lock(&lock) -> slock 变为 0 (成功获取)
    Note over Proc: 正在修改共享链表... (此时本地中断仍开启!)
    IRQ-->>Proc: 硬件 IRQ 到达! 强行打断进程上下文
    IRQ->>Lock: spin_lock(&lock) -> 发现 slock == 0
    loop 永久死锁 (CPU 0 彻底卡死)
        IRQ->>Lock: 不断执行 pause 原地自旋等待释放
    end
    Note over Proc,IRQ: 进程等中断返回才能解锁, 中断等进程解锁才能返回!

    Note over Proc,IRQ: 正确解法: 进程调用 spin_lock_irqsave(&lock, flags)
    Proc->>Proc: 保存 EFLAGS 到 flags, 执行 cli 关闭本地中断
    Proc->>Lock: spin_lock(&lock) -> slock 变为 0 (安全进入临界区)
    Note over IRQ: 外部 IRQ 被 CPU 暂缓响应, 不会打断当前 CPU
    Proc->>Lock: spin_unlock(&lock) -> slock 恢复为 1
    Proc->>Proc: 恢复 EFLAGS (若原先开中断则重新开启)
    IRQ-->>Proc: 此时 IRQ 才得以响应, 安全获取已释放的锁
```

---

## 三、核心数据结构与源码切片精讲（Curated Code Tour）

### 3.1 原子整数 `atomic_t` 与 x86 `LOCK` 总线锁

普通的 C 语句 `counter++` 在汇编层面会被拆成三步：**从内存读入寄存器 -> 寄存器加 1 -> 写回内存**。在多核系统中，CPU 0 和 CPU 1 可能同时读到旧值 `4`，各自加 1 后都写回 `5`，导致一次自增凭空蒸发。

Linux 2.6 通过把普通整数封装进结构体 `atomic_t`，在编译期杜绝开发者误用 `++`/`--` 运算符，并强制通过带有 x86 `LOCK` 前缀（机器码 `0xf0`）的汇编指令执行原子的"读-改-写"。

源码位置：[`include/asm-x86/atomic_32.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/asm-x86/atomic_32.h)（Linux `v2.6.24`）

```c
/* 故意用 struct 封装，阻止外部代码直接对其使用 ++ 或 += 等非原子操作 */
typedef struct { int counter; } atomic_t;

#define ATOMIC_INIT(i)  { (i) }

/* 封装对齐读/写；2.6.23 起移除了 counter 的 volatile，轮询时防寄存器缓存需配合 barrier()/cpu_relax() */
#define atomic_read(v)  ((v)->counter)
#define atomic_set(v,i) (((v)->counter) = (i))

/*
 * LOCK_PREFIX 在 CONFIG_SMP 开启时展开为 "lock;"，
 * 在单核 (UP) 环境下展开为空，避免无谓的总线锁开销。
 */
static __inline__ void atomic_inc(atomic_t *v)
{
    __asm__ __volatile__(
        LOCK_PREFIX "incl %0"
        :"+m" (v->counter));
}

static __inline__ int atomic_dec_and_test(atomic_t *v)
{
    unsigned char c;

    __asm__ __volatile__(
        LOCK_PREFIX "decl %0; sete %1"
        :"+m" (v->counter), "=qm" (c)
        : : "memory");
    return c != 0;
}
```

**源码逐行拆解**：
1. **`LOCK_PREFIX` 的威力**：在多核 x86 上，当 CPU 控制单元解码到 `0xf0`（`lock`）前缀时，会在执行 `incl` 或 `decl` 的瞬间锁住内存总线（现代 CPU 会优化为锁住对应的缓存行 Cache Line），禁止其他 CPU 访问该内存单元，从而保证硬件级别的原子性。此外，**带 `lock` 前缀的指令天然附带完整内存屏障效果**。
2. **`atomic_dec_and_test` 的经典用途**：内核里的**引用计数器**（如 `struct page._count`、`struct dentry.d_count`）大量依赖该函数。它在一条原子指令里完成"减 1 并检查结果是否为 0（`sete %1` 读取零标志位 ZF）"，只有把计数减到 0 的那个唯一执行路径才会收到返回值 `1` 并去释放对象，彻底杜绝重复释放（Double Free）。
3. **非对齐访问陷阱**：x86 上单次对齐的内存读写本身是原子的，但非对齐访问或带 `rep` 前缀的字符串指令不是原子的；因此任何跨核共享计数都应老老实实使用 `atomic_t` 或原子位操作（`set_bit` / `test_and_set_bit`）。

---

### 3.2 自旋锁 `spinlock_t` 的忙等实现与 `cpu_relax()`

自旋锁的核心思想极简：用一个整型字段 `slock` 标记门是否上锁（`1` 表示未锁，`0` 或负数表示已锁）。但魔鬼藏在细节里——如何防止单核内核抢占？如何在忙等时减少总线拥堵与功耗？

源码位置：[`include/asm-x86/spinlock_types.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/asm-x86/spinlock_types.h)、[`include/linux/spinlock_types.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/spinlock_types.h) 与 [`include/asm-x86/spinlock.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/asm-x86/spinlock.h)（Linux `v2.6.24`）

```c
/* include/asm-x86/spinlock_types.h */
typedef struct {
    unsigned int slock;
} raw_spinlock_t;

/* include/linux/spinlock_types.h */
typedef struct {
    raw_spinlock_t raw_lock;
#ifdef CONFIG_GENERIC_LOCKBREAK
    unsigned int break_lock; /* 标记是否有其他 CPU 正在苦苦等待此锁 */
#endif
} spinlock_t;

/* include/asm-x86/spinlock.h (精简版经典实现，展示抢占前非排队自旋逻辑) */
static inline void __raw_spin_lock(raw_spinlock_t *lock)
{
    asm volatile("\n1:\t"
        LOCK_PREFIX " ; decb %0\n\t" /* 原子减 1：若原值为 1，减后为 0 (SF=0) */
        "jns 3f\n"                   /* 非负 (SF=0) 说明抢锁成功，直接跳到标号 3 */
        "2:\t"
        "rep;nop\n\t"                /* 即 PAUSE 指令 (cpu_relax)，降低功耗与总线争用 */
        "cmpb $0,%0\n\t"             /* 先用普通读指令轮询，避免反复发射 LOCK 锁总线 */
        "jle 2b\n\t"                 /* 仍 <= 0 则继续在标号 2 原地自旋 */
        "jmp 1b\n"                   /* 看到 > 0 (锁已释放)，跳回标号 1 重新原子争抢 */
        "3:\n\t"
        : "+m" (lock->slock) : : "memory");
}

static inline void __raw_spin_unlock(raw_spinlock_t *lock)
{
    asm volatile("movb $1,%0" : "+m" (lock->slock) :: "memory");
}
```

**关键设计细节剖析**：

| 字段 / 指令 | 工程作用与底层原因 |
| :--- | :--- |
| `slock` | `1` 代表未锁，`0` 或负数代表已锁。解锁时直接 `movb $1` 即可（对齐的单字节写本身原子），无需昂贵的 `lock` 前缀 |
| `break_lock` | 当内核同时开启 SMP 和内核抢占时，等待者在自旋前将此位设为 `1`，提醒长时间持锁的持有者"有人在等你，请尽快让步" |
| `rep; nop` (`pause`) | 对应 `cpu_relax()`。在 Pentium 4 及以后的超线程 CPU 上，`pause` 指令向流水线插入极短延迟，避免退出自旋循环时发生内存顺序违例（Memory Order Violation）导致的流水线清空，同时显著降低发热与能耗 |
| `cmpb $0, %0` 轮询 | **Test-and-Test-and-Set 优化**：等待循环里先用普通只读指令 `cmpb` 探测本地 CPU 缓存中的锁值，直到发现锁被释放变成 `1` 才跳回标号 `1:` 发起带 `LOCK` 前缀的原子写操作，极大减轻多核总线风暴 |

> [!IMPORTANT]
> **自旋锁的四条铁律**（违反任意一条都可能导致系统死机）：
> 1. **绝对禁止睡眠**：持有自旋锁期间不能调用任何可能触发调度的函数（如 `kmalloc(..., GFP_KERNEL)`、`copy_from_user()`、`down()` 等），因为锁持有者睡着后，其他在等锁的 CPU 会永久空转，甚至触发死锁。
> 2. **不可递归加锁**：自旋锁不记录持有者身份，同一路径连续两次对同一把锁调用 `spin_lock()` 必然自锁。
> 3. **单核抢占等价性**：在非 SMP 但开启 `CONFIG_PREEMPT` 的单核内核上，`spin_lock()` 退化为 `preempt_disable()`，防止持锁进程被同核高优先级进程抢占。
> 4. **与中断共享必须升级变体**：只要硬中断处理程序会访问同一把锁，进程上下文就必须使用 `spin_lock_irqsave(&lock, flags)`（保存并恢复 `EFLAGS.IF`，防止嵌套调用时误开中断）。

#### 顺带一提：读写自旋锁（`rwlock_t`）与顺序锁（`seqlock_t`）

为了进一步压榨读多写少场景的多核并发度，Linux 2.6 在自旋锁基础上衍生出两位兄弟：
- **`rwlock_t`（`read_lock` / `write_lock`）**：允许多个读者同时持有读锁，但写者必须独占（无读者也无其他写者）。缺点是读者源源不断时可能导致写者饥饿。
- **`seqlock_t`（`read_seqbegin` / `read_seqretry` / `write_seqlock`）**：**写者绝对优先**！它内部包含一把自旋锁和一个顺序计数器 `sequence`。写者加锁时把 `sequence` 加 1（变成**奇数**），写完再加 1（变回**偶数**）。读者根本不加锁，只在读前后检查 `sequence`——只要发现读前是奇数，或者前后版本号不一致，就说明刚才有写者插队，读者只需默默重试即可。典型应用是内核系统时间 `jiffies_64` / `xtime` 的更新（注意：被保护的数据不能含会被写者释放的指针）。

---

### 3.3 编译器屏障 `barrier()` 与硬件内存屏障 `mb()` / `rmb()` / `wmb()`

为什么有时候明明没有竞争同一个变量，无锁标志位依然会离奇失效？因为**两股看不见的力量正在偷偷重排你的代码**：

1. **编译器优化重排**：GCC 为了榨干寄存器性能，可能把循环里反复读取的全局变量缓存到寄存器里（认为当前函数没改过它），或者调换两条看似无关的赋值语句顺序。
2. **CPU 乱序执行（Out-of-Order Execution）与写缓冲区（Store Buffer）**：现代处理器为了隐藏内存延迟，会打乱指令发射和访存落盘的先后顺序。比如你在内核里向单链表插入节点：
   ```c
   new->next = list_element->next;
   wmb(); /* 缺了这道写屏障，CPU 或编译器可能先把 new 挂进链表，再初始化 new->next！ */
   list_element->next = new;
   ```
   一旦顺序颠倒，异步到来的中断处理程序就会顺着未初始化的野指针 `new->next` 直接跑飞！

源码位置：[`include/linux/compiler-gcc.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/compiler-gcc.h)、[`include/linux/preempt.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/preempt.h) 与 [`include/asm-x86/system_32.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/asm-x86/system_32.h)（Linux `v2.6.24`）

```c
/* include/linux/compiler-gcc.h : 纯编译器优化屏障，不生成任何 CPU 机器指令 */
#define barrier() __asm__ __volatile__("": : :"memory")

/* include/linux/preempt.h : 防止编译器把临界区代码挪到 preempt_disable() 之前 */
#define preempt_disable() \
do { \
    inc_preempt_count(); \
    barrier(); \
} while (0)

/* include/asm-x86/system_32.h : 硬件内存屏障 */
#define mb()    alternative("lock; addl $0,0(%%esp)", "mfence", X86_FEATURE_XMM2)
#define rmb()   alternative("lock; addl $0,0(%%esp)", "lfence", X86_FEATURE_XMM2)
#define wmb()   alternative("lock; addl $0,0(%%esp)", "sfence", X86_FEATURE_XMM)

#ifdef CONFIG_SMP
#define smp_mb()  mb()
#define smp_rmb() rmb()
#define smp_wmb() barrier() /* x86 硬件保证写-写不乱序，SMP 写屏障只需防编译器重排 */
#else
#define smp_mb()  barrier()
#define smp_rmb() barrier()
#define smp_wmb() barrier()
#endif
```

**核心原语速查表**：

| 原语 | 拦编译器重排 | 拦 CPU 乱序 | 典型用途与 x86 底层实现 |
| :--- | :---: | :---: | :--- |
| `barrier()` | **是** | 否 | 强制 GCC 丢弃寄存器缓存的内存副本，不越界重排读写（如 `preempt_disable()`） |
| `rmb()` / `wmb()` / `mb()` | **是** | **是** | 硬件级读/写/全内存屏障，单核操作硬件 MMIO 寄存器时也必须使用；x86 上支持 SSE2 时用 `lfence`/`sfence`/`mfence`，否则回退到 `lock; addl $0, 0(%%esp)` |
| `smp_rmb()` / `smp_wmb()` / `smp_mb()` | **是** | 仅 SMP | 专为多核共享内存同步设计；单核编译时优雅退化为 `barrier()`，零硬件开销 |

---

### 3.4 历史包袱的告别：大内核锁（BKL）为什么必须被淘汰？

在 Linux 2.6.24 的 [`lib/kernel_lock.c`](https://elixir.bootlin.com/linux/v2.6.24/source/lib/kernel_lock.c) 开头，内核开发者写下了一段颇具自嘲意味的注释：大内核锁（`lock_kernel()` / `unlock_kernel()`）已经基本降级到废弃状态，只有部分古老或懒惰的 VFS/驱动子系统还在依赖它。

BKL 在 Linux 2.6 中之所以极其怪异且令人头疼，源于它的三大"反常特性"：
1. **可递归嵌套**：每个进程的 `task_struct->lock_depth` 字段记录加锁深度（未持锁时为 `-1`），同一进程多次调用 `lock_kernel()` 不会死锁，只需匹配同样次数的 `unlock_kernel()`。
2. **持锁期间允许主动睡眠**：与自旋锁截然不同，持有 BKL 的进程竟然可以调用 `schedule()`！调度器在切换进程时会悄悄检查 `lock_depth >= 0`，自动临时释放全局锁 `kernel_sem`（2.6.11 起 BKL 底层由自旋锁改为信号量以支持 `CONFIG_PREEMPT_BKL`），等该进程下次被切回来时再自动重新拿锁。
3. **语义模糊且扼杀扩展性**：由于 BKL 保护的不是某个具体数据结构，而是一整段"说不清到底在保护什么"的历史代码，导致开发者根本不敢随便删掉它，同时所有用到 BKL 的路径在多核 CPU 上被迫全局串行化。因此，从 Linux 2.6 后期开始，社区发起了漫长的"去 BKL 运动"（最终在 2.6.39 彻底移除），用细粒度自旋锁和互斥量将其逐一替换。

---

## 四、本机终端小观察（Zero-Setup Hands-on Peek）

不需要编译内核，也不需要 `root` 权限，我们在普通用户终端里就能直接验证今天学到的两个底层机制。

### 实验 1：用 `gcc -O2 -S` 亲眼见证 `barrier()` 如何拯救死循环

下面这行纯只读命令通过标准输入向 `gcc` 喂入两段几乎一模一样的忙等循环：唯一区别是第二个函数循环体内加了 Linux 内核同款的 `barrier()`（`__asm__ __volatile__("" ::: "memory")`）：

```bash
echo 'int ready = 0;
void wait_no_barrier(void) { while (!ready) {} }
void wait_with_barrier(void) { while (!ready) { __asm__ __volatile__("" ::: "memory"); } }' \
| gcc -O2 -S -x c - -o - | grep -A 11 -E "^(wait_no_barrier|wait_with_barrier):"
```

**典型输出（x86_64 GCC -O2）**：

```asm
wait_no_barrier:
.LFB0:
	.cfi_startproc
	movl	ready(%rip), %eax
	testl	%eax, %eax
	je	.L3
	ret
	.p2align 1
	.p2align 4,,10
	.p2align 3
.L3:
	jmp	.L3
--
wait_with_barrier:
.LFB1:
	.cfi_startproc
	jmp	.L9
	.p2align 4,,10
	.p2align 3
.L7:
.L9:
	movl	ready(%rip), %eax
	testl	%eax, %eax
	je	.L7
	ret
```

**观察结论**：
- 在 `wait_no_barrier` 中，GCC 看到循环体内没人修改 `ready`，直接在循环外读了一次 `ready(%rip)`，一旦发现是 `0`，就跳转到 `.L3: jmp .L3`——**变成了永远不再读内存的真·死循环**！就算另一个 CPU 或中断把 `ready` 改成了 `1`，该函数也永远醒不过来。
- 在 `wait_with_barrier` 中，空汇编搭配 `"memory"` 破坏描述符迫使 GCC 放弃寄存器缓存，每次迭代都重新执行 `movl ready(%rip), %eax` 从内存拉取最新值。

### 实验 2：查看当前 CPU 的原子指令与内存屏障硬件特性

```bash
grep -m 1 "^flags" /proc/cpuinfo | tr ' ' '\n' | grep -E "^(sse2|cx8|cx16|clflush)$" | tr '\n' ' '; echo ""
```

**典型输出**：

```text
cx8 clflush sse2 cx16
```

- `sse2`：表明 CPU 支持 `lfence` / `mfence` 硬件内存屏障指令（正是前面 `system_32.h` 里 `X86_FEATURE_XMM2` 检测的标志）。
- `cx8` / `cx16`：分别代表 8 字节与 16 字节原子比较并交换指令（`cmpxchg8b` / `cmpxchg16b`），是构建无锁算法与原子操作的重要硬件底座。

> [!NOTE]
> 如果你在现代 64 位 Linux（5.x/6.x）上阅读内核源码，会发现 `spinlock_t` 的底层实现已从早期的简单 `decb` 演进为排队自旋锁（Ticket Spinlock -> Queued Spinlock `qspinlock`），以彻底解决多核下的饥饿与缓存行颠簸问题；但自旋锁"不可睡眠"的语义边界、`_bh`/`_irqsave` 变体矩阵以及内存屏障的核心法则，与 Linux 2.6 一脉相承、完全一致。

---

## 五、双书伴读导航（Dual-Book Reading Guide）

建议按以下路线翻阅两本经典原著，避免陷入繁杂的平台汇编泥潭：

- **主干必读**（《深入 Linux 内核架构》第 5 章）：
  - **5.1 控制机制**（5.1.1 竞态条件、5.1.2 临界区）：用双接口数据包编号的生动案例建立对竞态条件的直觉。
  - **5.2.1 对整数的原子操作**：重点看表 5-1 的 `atomic_t` API 家族与 `local_t`。
  - **5.2.2 自旋锁**：重点掌握自旋锁不能睡眠（警惕 `kmalloc` 隐式睡眠）与不可递归加锁的铁律。
  - **5.2.5 内存和优化屏障**：精读 `preempt_disable()` / `preempt_enable()` 如何用 `barrier()` 防止编译器把临界区移出保护范围。
  - **5.2.6 读者/写者锁** & **5.2.7 大内核锁**：了解 `rwlock_t` 与 `lib/kernel_lock.c` 的历史演进。
- **初读可略过**：
  - 《深入 Linux 内核架构》中各非 x86 体系结构的位操作汇编细节（附录 A.8），以及 `CONFIG_PREEMPT_BKL` 的内部调度细节。
- **底层补漏**（《深入理解 Linux 内核（第 3 版）》第 5 章《内核同步》）：
  - **"内核如何为不同的请求提供服务"** & **"内核抢占"**：精读"侍者与老板"比喻，以及 `thread_info->preempt_count` 的计数逻辑（表 5-1）。
  - **"同步原语 -> 原子操作 / 优化和内存屏障 / 自旋锁 / 顺序锁"**：重点看 `spin_lock` 在抢占式内核与非抢占式内核下的两种 x86 汇编实现差异，以及 `seqlock_t` 的奇偶计数器设计。
  - **"对内核数据结构的同步访问 -> 在自旋锁、信号量及中断禁止之间选择"**：**强烈建议熟记表 5-8 与表 5-9**，这是判断该用哪种锁变体的终极决策矩阵。

---

## 六、自测思考题（Checkpoints）

### 思考题 1：为什么 `spin_lock_irq()` 和 `spin_lock_irqsave()` 要分成两个接口？直接全用 `spin_lock_irq()` 不行吗？

<details>
<summary>💡 点击展开参考解析</summary>

不可以！关键在于**你无法确定调用该函数之前，本地 CPU 的中断原本是开着还是关着的**。

- `spin_lock_irq()` 内部直接执行 `cli` 关中断，而对应的 `spin_unlock_irq()` 会**无条件执行 `sti` 重新打开中断**。如果外层调用链已经出于某种原因关闭了本地中断，内层工具函数却调用了 `spin_lock_irq()` / `spin_unlock_irq()`，就会在解锁时"擅自把外层关掉的中断重新打开"，彻底破坏外层的临界区保护！
- `spin_lock_irqsave(&lock, flags)` 在关中断前先将当前的 `EFLAGS` 寄存器保存到局部变量 `flags` 中，解锁时由 `spin_unlock_irqrestore(&lock, flags)` 原样恢复——如果进入前中断本来就是关的，解锁后依然保持关闭。
- **工程准则**：只有当你 100% 确信进入临界区前中断一定处于开启状态（例如顶级系统调用入口）时，才可以使用略微轻量的 `spin_lock_irq()`；在通用辅助函数或驱动回调中，应当无条件首选 `spin_lock_irqsave()`。

</details>

### 思考题 2：在单核 CPU（UP）且开启内核抢占（`CONFIG_PREEMPT`）的机器上，如果进程上下文与硬中断处理程序共享同一个链表，进程上下文只调用 `spin_lock()` 而不关中断，会发生什么？

<details>
<summary>💡 点击展开参考解析</summary>

会发生**静默的数据结构损坏（而非单纯死锁）**，甚至更隐蔽、更危险！

1. 在单核（未开启 `CONFIG_SMP`）内核中，`spin_lock()` 不会真的去自旋测试 `slock`（因为编译时底层的 `__raw_spin_lock` 被优化为空操作），它只执行 `preempt_disable()` 禁用内核抢占。
2. 禁用内核抢占只能阻止"其他进程"抢走 CPU，**完全无法阻止硬件中断（IRQ）的到来**！
3. 当进程修改链表改到一半时，硬中断到来并打断它，硬中断处理程序同样执行（退化为空操作的）`spin_lock()`，于是直接冲进临界区读写半成品链表，最终导致链表指针断裂、内核 Oops 崩溃。
4. 反过来，如果在多核（SMP）机器上犯同样的错误，硬中断在同一颗 CPU 上试图获取已被进程持有的真实自旋锁时，则会立刻触发图 2 所示的**单核中断永久自锁**。无论单核还是多核，进程与硬中断共享数据时都必须使用 `spin_lock_irqsave()`。

</details>

### 思考题 3：既然 `spin_lock()` 内部已经隐含了内存屏障，为什么在编写无锁代码或设备驱动时还需要显式调用 `mb()` / `rmb()` / `wmb()`？

<details>
<summary>💡 点击展开参考解析</summary>

因为并不是所有需要保证内存序的场景都使用了自旋锁，主要有两大典型场景：

1. **高性能无锁（Lock-free）通信与发布-订阅模式**：例如单个生产者与单个消费者通过环形缓冲区交互，或者像 `seqlock_t` / RCU 那样不加锁地读取共享数据。生产者必须先写完数据内容，再执行 `smp_wmb()`，最后更新头指针/发布指针；消费者必须先读到新指针，再执行 `smp_rmb()`，最后读取数据内容。若缺少这对配对的内存屏障，CPU 乱序执行会让消费者读到新指针指向的旧/脏数据。
2. **与外部硬件设备通信（MMIO / DMA）**：网卡、磁盘控制器等外部硬件并不知道你加没加 CPU 自旋锁。驱动往内存里写好 DMA 描述符后，再向网卡寄存器写入"开始发送"命令——就算这是单核 CPU，也必须用硬件级的 `wmb()`（而非 `smp_wmb()`）确保内存中的 DMA 描述符已经真正刷出到主存可见，然后才触发硬件寄存器写入。

</details>

---

> 📚 **课程导航**：[上一课：04-3 缺页异常处理](../ch04-virtual-memory/04-3-page-fault-handler.md) | [返回总目录](../../README.md) | [下一课：05-2 睡眠锁与 RCU](./05-2-sleeping-locks-and-rcu.md)

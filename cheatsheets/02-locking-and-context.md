> 🗂️ **速查导航**：[返回总目录](../README.md) | [01 核心数据结构](./01-core-data-structures.md) | [03 内存分配器](./03-memory-allocators.md) | [04 本机观测速查](./04-proc-sys-observability.md)

# 速查手册 02：进程上下文 vs 中断上下文 & 内核锁选型速查矩阵

> 📌 **基准版本**：`Linux 2.6.24`（底层抢占与同步原语辅以 `Linux 2.6.11` 视角的硬件细节）
> 🎯 **适用场景**：写内核模块、阅读内核源码、排查死锁与 `BUG: scheduling while atomic` 报错时的案头速查。

---

## 一、执行上下文能力速查矩阵（Context Matrix）

内核代码永远运行在以下四种执行上下文之一。决定"能不能睡眠、能不能抢占"的核心标志是 `current_thread_info()->preempt_count`（按位划分为抢占计数、软中断计数、硬中断计数与 NMI 标志）。

| 维度 | 进程上下文（系统调用 / 异常 / 工作队列） | 软中断 / Tasklet（下半部） | 硬中断（Hard IRQ 上半部） | NMI（不可屏蔽中断） |
| :--- | :--- | :--- | :--- | :--- |
| **可否睡眠（`schedule()`）** | **可以**（未持有自旋锁/未禁抢占时） | **严禁**（无归属进程可切回） | **严禁** | **严禁** |
| **可否被其他进程抢占** | **可以**（`CONFIG_PREEMPT` 且 `preempt_count()==0`） | **不可被进程抢占**（但可被硬中断打断） | **不可被进程抢占**（可被更高优先级中断/NMI打断） | **完全不可打断** |
| **`current` 指针是否有效** | **有效**（指向当前进程/内核线程） | **无效**（借用被中断进程的栈/描述符） | **无效**（严禁访问用户空间） | **无效** |
| **可否访问用户空间** | **可以**（用户进程上下文；内核线程无 `mm`） | **严禁** | **严禁** | **严禁** |
| **判定宏（`hardirq.h`）** | `in_interrupt() == 0` | `in_softirq() != 0` 且 `in_interrupt() != 0` | `in_irq() != 0` 且 `in_interrupt() != 0` | `in_nmi() != 0` 且 `in_interrupt() != 0` |
| **允许使用的同步原语** | `mutex` / `semaphore` / `spinlock` / `rcu` / `atomic_t` | `spin_lock*` / `rwlock` / `seqlock` / `rcu_read_lock` / `atomic_t` | `spin_lock_irqsave` / `seqlock` / `rcu_read_lock` / `atomic_t` | 仅无锁原语（`atomic_t`、每 CPU 变量） |

> [!IMPORTANT]
> **一条铁律**：只要 `in_interrupt() != 0` 或 `preempt_count() > 0`（即处于中断上下文、软中断上下文，或进程上下文中正持有自旋锁/处于 `rcu_read_lock()` 内），内核就处于**原子上下文（Atomic Context）**，任何可能导致睡眠的操作都会直接触发内核告警或系统锁死。

### `preempt_count` 字段拆解与上下文判定宏

在 Linux 2.6 中，每个任务的 `struct thread_info` 内都包含一个 32 位整型 `preempt_count`，内核通过位掩码在 O(1) 时间内判断当前所处的执行上下文：

| 位段名称 | 作用含义 | 对应增减操作 | 判定宏 |
| :--- | :--- | :--- | :--- |
| **Preempt 计数**（低位） | 显式禁抢占嵌套深度（含自旋锁、RCU 读锁） | `preempt_disable()` / `preempt_enable()` | `preempt_count() & PREEMPT_MASK`（注：`preempt_count()` 返回完整 32 位复合值，`in_atomic()` 判定其非零） |
| **SoftIRQ 计数** | 软中断 / Tasklet 执行或 `local_bh_disable()` 深度 | `local_bh_disable()` / `local_bh_enable()` | `in_softirq()` |
| **HardIRQ 计数** | 硬中断上半部 ISR 嵌套深度 | `irq_enter()` / `irq_exit()` | `in_irq()` |
| **NMI 计数** | 不可屏蔽中断标志位 | `nmi_enter()` / `nmi_exit()` | `in_nmi()` |
| **组合判定** | 是否处于硬中断、软中断或 NMI 任一上下文 | 上述任一中断计数器非零 | `in_interrupt()` |

---

## 二、Linux 2.6 内核锁选型决策树（Decision Tree）

遇到共享数据并发访问时，按"保护对象 -> 临界区能否睡眠 -> 读写比例 -> 共享上下文"四步收敛到唯一合适的同步原语：

```mermaid
flowchart TD
    S["需要保护内核共享数据"] --> Q1{"仅保护单个整型计数器或位标志?"}
    Q1 -- "是" --> A1["atomic_t 或原子位操作 (零锁开销)"]
    Q1 -- "否 (保护复合数据结构)" --> Q2{"临界区耗时较长 或 内部需要睡眠?"}

    Q2 -- "是 (仅限进程上下文)" --> Q3{"需要计数信号量 (允许 N 个并发)?"}
    Q3 -- "是" --> A2["struct semaphore (down / up)"]
    Q3 -- "否 (经典二值互斥)" --> A3["struct mutex (DEFINE_MUTEX, 首选)"]

    Q2 -- "否 (极短临界区 / 中断上下文)" --> Q4{"是否极度读多写少且通过指针访问?"}
    Q4 -- "是 (读路径要求近零开销)" --> A4["RCU (rcu_read_lock + 写端自旋锁)"]
    Q4 -- "否" --> Q5{"读多写少 且 写者需优先不饥饿?"}
    Q5 -- "是 (如 jiffies 64位读取)" --> A5["seqlock_t (写者不阻塞, 读者失败重试)"]
    Q5 -- "否" --> Q6{"读多写少 且 读临界区较长?"}
    Q6 -- "是" --> A6["rwlock_t (read_lock / write_lock)"]
    Q6 -- "否 (通用短临界区)" --> Q7{"该锁是否与硬中断 / 软中断共享?"}

    Q7 -- "与硬中断共享" --> A7["spin_lock_irqsave (关本地中断 + 自旋)"]
    Q7 -- "仅与软中断 / Tasklet 共享" --> A8["spin_lock_bh (关下半部 + 自旋)"]
    Q7 -- "仅进程上下文之间共享" --> A9["spin_lock (关内核抢占 + 自旋)"]
```

---

## 三、核心同步原语总对比表（Master Lock Matrix）

| 同步原语 | 可睡眠 | 中断安全 | 多读者并发 | 开销特征 | 典型 Linux 2.6.24 场景与核心 API |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **`atomic_t`** | 否 | 是（含 NMI） | 是（无锁） | 极低（单条 `lock` 前缀指令） | 引用计数、统计计数：`ATOMIC_INIT(0)`、`atomic_inc()`、`atomic_dec_and_test()` |
| **`spinlock_t`** | **否** | 需用 `_irqsave` / `_bh` | 否 | 低（忙等，隐含 `preempt_disable()`） | 调度器运行队列、链表保护：`DEFINE_SPINLOCK(l)`、`spin_lock()`、`spin_lock_bh()`、`spin_lock_irqsave()` |
| **`rwlock_t`** | **否** | 需用 `_irqsave` / `_bh` | **是** | 中（读者计数竞争缓存行） | 读多写少的短临界区：`DEFINE_RWLOCK(l)`、`read_lock()`、`write_lock()` |
| **`seqlock_t`** | **否** | 需用 `_irqsave` / `_bh` | **是**（写优先） | 读极低（读失败重试），写低 | `xtime_lock` / `jiffies_64` 读取：`DEFINE_SEQLOCK(l)`、`read_seqbegin()`/`read_seqretry()`、`write_seqlock()` |
| **`struct mutex`** | **是** | **否** | 否 | 竞争时睡眠（无竞争快路径极快） | VFS `inode->i_mutex`、设备驱动长临界区：`DEFINE_MUTEX(m)`、`mutex_lock()`、`mutex_unlock()` |
| **`struct semaphore`** | **是** | **否**（仅 `up()` 可在中断调） | 否（`rw_semaphore` 可） | 略高于 `mutex`（通用计数器） | 资源池计数、历史互斥代码：`DECLARE_MUTEX(s)`、`down_interruptible()`、`up()`；读写变体 `down_read()`/`down_write()` |
| **RCU** | 读端**否**；写端可 | 读端**是** | **极高**（读写并行） | 读端近零开销，写端拷贝+延迟回收 | 路由表、dcache 查找、模块链表：`rcu_read_lock()`、`rcu_dereference()`、`rcu_assign_pointer()`、`synchronize_rcu()` / `call_rcu()` |

### 附：内存与优化屏障速查（Memory Barriers）

自旋锁加解锁以及**带返回值**的原子操作（如 `atomic_dec_and_test()`、`atomic_add_return()`、`cmpxchg()`）隐含内存屏障，但 `atomic_read()`/`atomic_set()` 以及无返回值的 `atomic_inc()`/`atomic_dec()` **不保证**跨架构内存屏障。在自定义无锁同步、设备 MMIO/DMA 寄存器访问（以及 RCU/顺序锁 API 内部实现）时需显式插入屏障：

| 屏障宏 | 作用范围 | 语义说明 |
| :--- | :--- | :--- |
| `barrier()` | 仅编译器 | 禁止编译器跨屏障重排指令（`asm volatile("":::"memory")`），不阻止 CPU 乱序 |
| `rmb()` / `wmb()` / `mb()` | UP + SMP（含硬件 I/O） | 硬件读屏障 / 写屏障 / 读写全屏障，防止 CPU 与外设访问乱序 |
| `smp_rmb()` / `smp_wmb()` / `smp_mb()` | 仅 SMP（UP 下退化为 `barrier()`） | 保护多核间共享内存可见性，避免单核系统承受硬件屏障开销 |

### 附 2：高频原语最小惯用法（Linux 2.6.24 速抄模板）

```c
/* 1. 进程上下文与硬中断共享数据：始终优先用 irqsave（可安全嵌套） */
static DEFINE_SPINLOCK(my_lock);
unsigned long flags;
spin_lock_irqsave(&my_lock, flags);
/* 短临界区：严禁睡眠，内存分配必须用 GFP_ATOMIC */
spin_unlock_irqrestore(&my_lock, flags);

/* 2. 进程上下文长临界区 / 内部需要睡眠：首选 mutex */
static DEFINE_MUTEX(my_mutex);
mutex_lock(&my_mutex);
/* 可安全调用 kmalloc(GFP_KERNEL)、copy_from_user() 等 */
mutex_unlock(&my_mutex);

/* 3. 顺序锁（seqlock）读者循环：写者优先，读期间若发生写入则重试 */
unsigned seq;
do {
    seq = read_seqbegin(&xtime_lock);
    /* 读取受保护字段（不能包含指针解引用，防读到失效野指针） */
} while (read_seqretry(&xtime_lock, seq));

/* 4. RCU 读端与写端发布（写端多写者之间仍需自旋锁或互斥锁互斥） */
rcu_read_lock();
p = rcu_dereference(global_ptr);
if (p)
    use_data(p);
rcu_read_unlock();

/* 写端更新：分配新副本 -> 填充 -> rcu_assign_pointer 发布 -> synchronize_rcu() 后释放旧副本 */
rcu_assign_pointer(global_ptr, new_p);
synchronize_rcu();
kfree(old_p);
```

> [!TIP]
> **`spin_lock_irq()` vs `spin_lock_irqsave()`**：`spin_lock_irq()` 在解锁时会无条件打开本地中断，如果调用前中断本来就是关着的就会破坏状态；因此除非 100% 确定调用前中断处于开启状态，否则一律使用 `spin_lock_irqsave()` / `spin_unlock_irqrestore()`。

---

## 四、5 大经典死锁反模式（Deadlock Anti-Patterns）

> [!WARNING]
> 内核死锁没有用户态 `Ctrl+C` 或超时兜底——一旦触发，轻则单个 CPU 100% 假死（Soft Lockup），重则整机冻结。排查锁 Bug 时请优先对照以下 5 条红线。

1. **在自旋锁临界区内调用可能睡眠的函数**
   - **典型翻车**：`spin_lock(&lock)` 之后调用 `kmalloc(size, GFP_KERNEL)`、`copy_from_user()` 或 `mutex_lock()`。内存充足时看似正常，一旦触发直接内存回收睡眠，立即发生 `BUG: scheduling while atomic` 或永不醒来的死锁。
   - **正确做法**：持锁期间内存分配改用 `GFP_ATOMIC`，或将分配/用户态拷贝移到加锁之前。
2. **进程上下文与硬中断共享数据时，忘了用 `spin_lock_irqsave()`**
   - **典型翻车**：进程在 CPU 0 拿到普通 `spin_lock(&lock)` 后，本地硬中断触发并打断该进程；ISR 在同一 CPU 0 上再次执行 `spin_lock(&lock)`，永远等不到被自己打断的进程释放锁。
   - **正确做法**：只要锁会被硬中断获取，进程上下文必须用 `spin_lock_irqsave(&lock, flags)` 关本地中断；若仅与软中断/Tasklet 共享，用 `spin_lock_bh(&lock)`。
3. **AB-BA 锁序反转（Lock Order Inversion）**
   - **典型翻车**：CPU 0 先锁 `A` 再锁 `B`；CPU 1 先锁 `B` 再锁 `A`，双核互相自旋等待。
   - **正确做法**：在全子系统内约定严格的全局加锁层次顺序（Lock Hierarchy），必要时用 `spin_trylock()` 失败回退。
4. **在原子上下文中调用 `schedule()` 或睡眠锁**
   - **典型翻车**：在硬中断 ISR、软中断、Tasklet 或 `rcu_read_lock()` 区间内调用 `down()`、`mutex_lock()`、`msleep()`、`wait_event()`。
   - **正确做法**：将需要阻塞的耗时操作推迟到**工作队列（Workqueue）**的内核线程中执行。
5. **同一控制路径递归重入不可重入自旋锁（Self-Deadlock）**
   - **典型翻车**：函数 `foo()` 调用 `spin_lock(&lock)` 后，调用辅助函数 `bar()`，而 `bar()` 内部又对同一个 `lock` 调用 `spin_lock(&lock)`。Linux 自旋锁不是递归锁，当前 CPU 立刻原地自锁。
   - **正确做法**：拆分内外层函数——内部实现 `__bar()` 假定调用者已持锁，外部封装 `bar()` 负责加锁解锁。

---

## 五、关联正课直达

- [05-1 并发竞态、自旋锁与内存屏障](../docs/ch05-locking-and-ipc/05-1-concurrency-and-spinlocks.md)
- [05-2 睡眠锁（Mutex / Semaphore）与 RCU 机制](../docs/ch05-locking-and-ipc/05-2-sleeping-locks-and-rcu.md)
- [14-1 硬件中断、IDT 与中断上下文](../docs/ch14-kernel-activities/14-1-hardware-irq-and-idt.md)
- [14-2 软中断、Tasklet 与工作队列](../docs/ch14-kernel-activities/14-2-bottom-halves-and-workqueues.md)

> 🗂️ **速查导航**：[返回总目录](../README.md) | [01 核心数据结构](./01-core-data-structures.md) | [03 内存分配器](./03-memory-allocators.md) | [04 本机观测速查](./04-proc-sys-observability.md)

> 📚 **课程导航**：[上一课：14-2 上半部与下半部](../ch14-kernel-activities/14-2-bottom-halves-and-workqueues.md) | [返回总目录](../../README.md) | [下一课：15-2 高分辨率定时器与无滴答](./15-2-hrtimer-and-tickless.md)

# 15-1 系统的心跳节拍：HZ、jiffies 与经典时间轮动态定时器

> **预计阅读时间**：25 分钟 | **内核版本基准**：Linux 2.6.24（含 2.6.11 硬件计时背景） | **核心关键词**：`HZ`、`jiffies`、`time_after()`、`TIMER_SOFTIRQ`、5 级级联时间轮（Timer Wheel）、`clocksource`、`clock_event_device`

---

## 一、核心矛盾与设计取舍（Why Before How）

如果让你从零设计操作系统的时间管理子系统，你会立刻撞上三个彼此掣肘的工程难题：

### 矛盾 1：心跳频率 `HZ` 的两难与 32 位 `jiffies` 回绕陷阱

操作系统靠硬件定时器发出的周期性中断（**节拍 / tick**）来感知时间流逝，每秒触发的中断次数记为 **`HZ`**，自开机以来的累计节拍数记为全局变量 **`jiffies`**。

- **拍子太慢（如 `HZ = 100`，每 10ms 一次）**：桌面交互与网络超时响应迟钝，进程调度的时间片粒度粗糙。
- **拍子太快（如 `HZ = 1000`，每 1ms 一次）**：CPU 每秒要被打断 1000 次进出中断上下文、刷冷缓存，在吞吐优先的服务器场景下白白浪费算力。因此 Linux 2.6.24 在 x86 上将默认 `HZ` 折中设为 **250**（每 4ms 一拍），并允许通过 `CONFIG_HZ` 在 100/250/300/1000 之间编译期权衡。

更隐蔽的坑在于变量宽度：在 32 位机器上，`unsigned long jiffies` 只有 32 位。当 `HZ = 1000` 时，只需 `2^32 / 1000 / 86400 ≈ 49.7` 天就会溢出回绕归零！
- **朴素做法**：直接把 `jiffies` 改成 64 位，或者直接用 `if (jiffies > timeout)` 比较。
- **为什么不行**：32 位 CPU 无法用单条指令原子读取 64 位整数，每次读都要加锁（代价太高）；而直接做无符号大小比较在回绕瞬间会彻底失效（例如 `timeout = 0xffffffff`，下一拍 `jiffies` 变成 `0`，`0 > 0xffffffff` 为假，定时器永远不会触发）。
- **Linux 2.6 的取舍**：
  1. **链接脚本双别名**：内核维护 64 位的 `jiffies_64`（真正不会溢出，读取需通过 `get_jiffies_64()` 加 `xtime_lock` 顺序锁），同时在链接脚本 `vmlinux.lds` 中把 32 位 `jiffies` 符号直接重叠映射到 `jiffies_64` 的低 32 位。这样 `++jiffies_64` 自动更新 `jiffies`，高频热路径无锁直读 32 位 `jiffies`。
  2. **有符号减法防回绕**：所有时间比较强制使用 `time_after(a, b)` / `time_before(a, b)` 宏，利用二进制补码性质 `((long)(b) - (long)(a) < 0)`，只要两个时间差不超过半个周期（约 24.8 天），回绕完全透明。内核甚至故意把开机初始值 `INITIAL_JIFFIES` 设为 `-300 * HZ`，让系统**开机 5 分钟就回绕一次**，逼出隐藏的回绕 Bug！

### 矛盾 2：几万个动态定时器，如何避免每次插入 `O(N)` 扫描？

TCP 重传超时、设备驱动看门狗、进程 `sleep`……一台繁忙的 Linux 服务器上同时挂着成千上万个动态定时器（**超时类定时器**的特点是：绝大多数在真正到期前就被取消，例如网络 ACK 按时到达，而且对 1~4ms 的抖动不敏感）。

- **朴素方案 A（无序链表）**：插入 `O(1)`，但每个时钟节拍都要遍历整条链表检查谁到期了，开销 `O(N)`，中断处理直接崩盘。
- **朴素方案 B（按到期时间排序的链表或红黑树）**：查找最早到期是 `O(1)` 或 `O(log N)`，但成千上万个网络定时器高频插入/取消时，有序链表插入 `O(N)`，红黑树每次插入删除也要 `O(log N)` 旋转调平衡。
- **Linux 2.6 的取舍——5 级级联时间轮（Timer Wheel）**：
  模仿机械水表/钟表的齿轮进位思想，将 32 位到期时间差切分成 **5 级桶数组**（`tv1` 占 8 位共 256 槽，`tv2`~`tv5` 各占 6 位共 64 槽，`8 + 6 + 6 + 6 + 6 = 32` 位）：
  - **近期精确分桶**：即将到期的 256 个节拍落入 `tv1`，每个槽位精确对应 1 个 tick，到期时只需取出当前槽的链表全部执行，无需遍历无关定时器。
  - **远期粗粒度哈希**：更远的定时器按高位比特散列到 `tv2`~`tv5`，插入和删除都是纯位运算加双向链表操作——**严格 `O(1)`**！
  - **按需级联降级（`cascade`）**：每转完 `tv1` 的 256 拍（约 99.6% 的节拍根本不触发级联），才把 `tv2` 当前槽里的定时器重新散列进 `tv1`；每转完 `tv2` 的 64 槽，才从 `tv3` 补货……均摊时间复杂度仍为 **`O(1)`**，且每 CPU 独立拥有一套时间轮，彻底消除多核锁竞争。

### 矛盾 3：硬件时钟五花八门，如何既管“看表”又管“定闹钟”？

早期 Linux 把读取当前时间与产生周期中断硬编码耦合在 PIT（8254 芯片）等特定硬件上。但现代 x86 机器上同时存在 PIT、RTC、TSC、ACPI PM Timer、HPET、Local APIC 等多种电路，各自能力天差地别：
- **TSC / ACPI PM** 读起来极快且单调递增，但**不能**产生定时器中断；
- **Local APIC** 能给每个 CPU 独立发精准中断，但深睡（ACPI C3）时会停摆；
- **HPET** 既能当高精度计数器，又能当可编程中断源。

Linux 2.6.24 引入**通用时间子系统（Generic Timekeeping & Clockevents）**，一刀切开两个正交抽象：
1. **时钟源（`struct clocksource`）**：只负责“**看表**”——提供一个单调递增的只读计数器，以及把硬件周期换算成纳秒的 `mult`/`shift` 参数。
2. **时钟事件设备（`struct clock_event_device`）**：只负责“**定闹钟**”——支持周期模式（periodic）或单次触发模式（oneshot），到点就拉响中断并回调 `event_handler`。

---

## 二、全景可视化图解（Mermaid Visual Map）

### 图 1：每 CPU 5 级级联时间轮（Timer Wheel）数据结构拓扑

```mermaid
flowchart LR
  subgraph PerCPU["每 CPU 时间轮容器 (DEFINE_PER_CPU)"]
    BASE["struct tvec_t_base_s (base)"]
    LOCK["spinlock_t lock / running_timer"]
    TJ["unsigned long timer_jiffies"]
    BASE --- LOCK
    BASE --- TJ
  end

  subgraph Wheels["5 级桶数组 (8 + 6 + 6 + 6 + 6 = 32 位)"]
    TV1["tv1: tvec_root_t (256 槽, 0 ~ 255 ticks)"]
    TV2["tv2: tvec_t (64 槽, 2^8 ~ 2^14 - 1 ticks)"]
    TV3["tv3: tvec_t (64 槽, 2^14 ~ 2^20 - 1 ticks)"]
    TV4["tv4: tvec_t (64 槽, 2^20 ~ 2^26 - 1 ticks)"]
    TV5["tv5: tvec_t (64 槽, 2^26 ~ 2^32 - 1 ticks)"]
  end

  subgraph SlotList["tv1.vec[index] 到期双向链表"]
    T1["struct timer_list A (expires, function, data)"]
    T2["struct timer_list B (expires, function, data)"]
    T1 <--> T2
  end

  BASE --> TV1
  BASE --> TV2
  BASE --> TV3
  BASE --> TV4
  BASE --> TV5

  TV5 -. "tv4 槽索引回绕为 0 时 cascade()" .-> TV4
  TV4 -. "tv3 槽索引回绕为 0 时 cascade()" .-> TV3
  TV3 -. "tv2 槽索引回绕为 0 时 cascade()" .-> TV2
  TV2 -. "tv1 槽索引回绕为 0 时 cascade()" .-> TV1
  TV1 --> T1
```

### 图 2：通用时间子系统解耦与周期心跳执行流

```mermaid
flowchart TD
  subgraph HW["底层硬件电路 (PIT / HPET / Local APIC / TSC)"]
    H_CNT["自由振荡硬件计数器"]
    H_IRQ["可编程硬件中断源"]
  end

  subgraph Ortho["2.6.24 正交抽象层"]
    CS["struct clocksource (只管读计数 + cyc2ns 换算)"]
    CE["struct clock_event_device (只管按点发中断)"]
    TD["struct tick_device (包装 evtdev + 周期/单次模式)"]
  end

  subgraph TickFlow["时钟中断上半部 (硬中断上下文)"]
    HANDLER["event_handler → tick_handle_periodic()"]
    TP["tick_periodic(cpu)"]
    GLOBAL["do_timer(1): jiffies_64++ 与 update_times()"]
    WALL["update_wall_time() + calc_load()"]
    LOCAL["update_process_times(): 进程记账与调度检查"]
    RLT["run_local_timers() → raise_softirq(TIMER_SOFTIRQ)"]
  end

  subgraph SoftirqFlow["定时器下半部 (软中断上下文)"]
    SOFT["run_timer_softirq() → __run_timers(base)"]
    EXEC["推进 timer_jiffies, 必要时 cascade(), 执行回调 fn(data)"]
  end

  H_CNT --> CS
  H_IRQ --> CE
  CE --> TD
  TD --> HANDLER
  HANDLER --> TP
  TP --> |"仅由 tick_do_timer_cpu 执行"| GLOBAL
  GLOBAL --> WALL
  CS -. "读取纳秒增量" .-> WALL
  TP --> |"所有 CPU 各自执行"| LOCAL
  LOCAL --> RLT
  RLT --> SOFT
  SOFT --> EXEC
```

---

## 三、核心数据结构与源码切片精讲（Curated Code Tour）

### 切片 1：防回绕比较宏与 `jiffies` 家族

> 源码路径：[include/linux/jiffies.h (Linux v2.6.24)](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/jiffies.h)

```c
/* include/linux/jiffies.h (v2.6.24 精简版) */
extern u64 __jiffy_data jiffies_64;
extern unsigned long volatile __jiffy_data jiffies;

/* 开机 5 分钟后故意触发 32 位回绕，尽早暴露驱动中的错误比较 */
#define INITIAL_JIFFIES ((unsigned long)(unsigned int) (-300*HZ))

/* 利用有符号长整型减法自然跨越 32 位无符号回绕边界 */
#define time_after(a,b) \
	(typecheck(unsigned long, a) && \
	 typecheck(unsigned long, b) && \
	 ((long)(b) - (long)(a) < 0))
#define time_before(a,b)	time_after(b,a)

#define time_after_eq(a,b) \
	(typecheck(unsigned long, a) && \
	 typecheck(unsigned long, b) && \
	 ((long)(a) - (long)(b) >= 0))
#define time_before_eq(a,b)	time_after_eq(b,a)
```

**为什么 `(long)(b) - (long)(a) < 0` 能解决回绕？**
假设 32 位系统上 `b = 0xffffffff`（回绕前 1 拍），`a = 0x00000001`（回绕后第 1 拍）。直接无符号比较 `a > b` 会误判为假；但强制转为有符号 `long` 后：`b = -1`，`a = 1`，`(long)b - (long)a = -1 - 1 = -2 < 0`，`time_after(a, b)` 精准返回 **真**！同时 `typecheck()` 在编译期强制要求参数必须是 `unsigned long`，防止误传 `int` 导致截断错误。

---

### 切片 2：5 级级联时间轮核心结构与 `__run_timers()`

> 源码路径：[include/linux/timer.h (Linux v2.6.24)](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/timer.h) 与 [kernel/timer.c (Linux v2.6.24)](https://elixir.bootlin.com/linux/v2.6.24/source/kernel/timer.c)

```c
/* include/linux/timer.h (v2.6.24) */
struct timer_list {
	struct list_head entry;         /* 挂入时间轮某个槽位的双向链表 */
	unsigned long expires;          /* 绝对到期时刻（单位：jiffies） */
	void (*function)(unsigned long);/* 到期时在软中断上下文执行的回调 */
	unsigned long data;             /* 传给回调函数的自定义参数 */
	struct tvec_t_base_s *base;     /* 指向所属 CPU 的时间轮基座 */
};

/* kernel/timer.c (v2.6.24 精简版) */
#define TVN_BITS (CONFIG_BASE_SMALL ? 4 : 6)
#define TVR_BITS (CONFIG_BASE_SMALL ? 6 : 8)
#define TVN_SIZE (1 << TVN_BITS)        /* 默认 64 */
#define TVR_SIZE (1 << TVR_BITS)        /* 默认 256 */
#define TVN_MASK (TVN_SIZE - 1)
#define TVR_MASK (TVR_SIZE - 1)

#define INDEX(N) ((base->timer_jiffies >> (TVR_BITS + (N) * TVN_BITS)) & TVN_MASK)

static inline void __run_timers(struct tvec_t_base_s *base)
{
	struct timer_list *timer;

	spin_lock_irq(&base->lock);
	while (time_after_eq(jiffies, base->timer_jiffies)) {
		struct list_head work_list;
		struct list_head *head = &work_list;
		int index = base->timer_jiffies & TVR_MASK;

		/* tv1 索引回绕到 0 时，利用短路求值自下而上按需级联 */
		if (!index &&
		    (!cascade(base, &base->tv2, INDEX(0))) &&
		    (!cascade(base, &base->tv3, INDEX(1))) &&
		    !cascade(base, &base->tv4, INDEX(2)))
			cascade(base, &base->tv5, INDEX(3));

		++base->timer_jiffies;
		list_replace_init(base->tv1.vec + index, &work_list);
		while (!list_empty(head)) {
			void (*fn)(unsigned long);
			unsigned long data;

			timer = list_first_entry(head, struct timer_list, entry);
			fn = timer->function;
			data = timer->data;

			set_running_timer(base, timer);
			detach_timer(timer, 1);
			spin_unlock_irq(&base->lock);
			fn(data);               /* 开中断、放锁后安全执行回调 */
			spin_lock_irq(&base->lock);
		}
	}
	set_running_timer(base, NULL);
	spin_unlock_irq(&base->lock);
}
```

| 关键字段 / 函数 | 所在位置 | 核心作用 |
| --- | --- | --- |
| `base->timer_jiffies` | `tvec_t_base_s` | 记录本 CPU 已处理到哪一拍。若软中断被延迟，`timer_jiffies` 会落后于 `jiffies`，外层 `while` 循环负责一次性追平所有积压的槽位 |
| `INDEX(N)` | `kernel/timer.c` | 直接从 `timer_jiffies` 的对应比特位切片得到 `tv2`~`tv5` 的当前槽索引，无需额外维护 5 个指针变量 |
| `cascade(base, tv, index)` | `kernel/timer.c` | 将 `tv->vec[index]` 中的所有定时器摘出并重新调用 `internal_add_timer()` 降级散列到低级轮，**返回 `index` 本身**。只有当 `index == 0` 时逻辑非 `!cascade(...)` 才为真，继续触发更高级轮级联 |
| `base->running_timer` | `tvec_t_base_s` | 记录当前正在执行的定时器指针，配合 `del_timer_sync()` 在多核环境下等待其他 CPU 上的回调彻底结束，避免“资源已释放但回调还在跑”的竞态 |

**执行精要**：注意 `fn(data)` 前后必须先 `spin_unlock_irq(&base->lock)` 再重新加锁！因为定时器回调函数里常常会调用 `mod_timer()` 重新激活自己或操作其他内核结构；如果抱着自旋锁且关着中断去跑回调，不仅会引发重入死锁，还会拉长全系统中断延迟。

---

### 切片 3：2.6.24 通用时间子系统的两个正交抽象

> 源码路径：[include/linux/clocksource.h (Linux v2.6.24)](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/clocksource.h) 与 [include/linux/clockchips.h (Linux v2.6.24)](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/clockchips.h)

```c
/* include/linux/clocksource.h (v2.6.24 精简版) */
struct clocksource {
	char *name;
	struct list_head list;
	int rating;                     /* 质量评分：1~99 极差，300+ 精确快速 */
	cycle_t (*read)(void);          /* 只读接口：读取底层硬件计数器 */
	cycle_t mask;                   /* 有效位宽掩码，如 CLOCKSOURCE_MASK(64) */
	u32 mult;                       /* 定点乘法因子，避免内核态做 64 位除法 */
	u32 shift;                      /* 右移位数：ns = (cycles * mult) >> shift */
	unsigned long flags;            /* CLOCK_SOURCE_IS_CONTINUOUS 等 */
};

static inline s64 cyc2ns(struct clocksource *cs, cycle_t cycles)
{
	u64 ret = (u64)cycles;
	ret = (ret * cs->mult) >> cs->shift;
	return ret;
}

/* include/linux/clockchips.h (v2.6.24 精简版) */
struct clock_event_device {
	const char *name;
	unsigned int features;          /* CLOCK_EVT_FEAT_PERIODIC / ONESHOT / C3STOP */
	unsigned long max_delta_ns;     /* 可编程的最大/最小未来间隔（纳秒） */
	unsigned long min_delta_ns;
	unsigned long mult;
	int shift;
	int rating;
	int irq;                        /* 全局设备使用的 IRQ 号；本地 APIC 设为 -1 */
	cpumask_t cpumask;              /* 该设备服务的 CPU 位掩码 */
	int (*set_next_event)(unsigned long evt, struct clock_event_device *);
	void (*set_mode)(enum clock_event_mode mode, struct clock_event_device *);
	void (*event_handler)(struct clock_event_device *);
	void (*broadcast)(cpumask_t mask);
	enum clock_event_mode mode;
	ktime_t next_event;
};
```

**工程亮点剖析**：
1. **乘法+移位替代除法（`cyc2ns`）**：不同硬件计数器频率各异（如 ACPI PM 是 3.58 MHz，TSC 随主频而变），把周期数 `cycles` 转成纳秒本该做 `cycles * 10^9 / freq`，但 64 位除法在 32 位 CPU 上极其昂贵。Linux 预先算好 `mult` 和 `shift`，让热路径退化为一次乘法加一次移位！
2. **同一硬件，双面注册**：数据结构上 `clocksource` 和 `clock_event_device` 毫无继承关系，但像 **HPET** 这样的全能芯片，其驱动 `hpet_init()` 会同时向内核注册一个 `clocksource_hpet`（提供读数）和一个 `hpet_clockevent`（提供中断），完美实现硬件能力与上层时间逻辑的解耦。

---

## 四、本机终端小观察（Zero-Setup Hands-on Peek）

无需 root 权限即可通过 `/sys` 和 `getconf` 窥探你当前 Linux 主机的时钟源与用户态节拍常量：

```bash
# 1. 查看用户态暴露的时钟节拍常数（通常固定为 100，即 USER_HZ）
getconf CLK_TCK

# 2. 查看内核当前按 rating 选出的最佳时钟源，以及所有已注册的候选时钟源
cat /sys/devices/system/clocksource/clocksource0/current_clocksource
cat /sys/devices/system/clocksource/clocksource0/available_clocksource

# 3. 查看时钟事件设备与定时器的运行时快照（部分发行版需 sudo 权限）
head -n 25 /proc/timer_list
```

**典型参考输出**：

```text
100
hpet
hpet acpi_pm
```

如果执行 `head -n 25 /proc/timer_list` 提示 `权限不够`（Permission denied），说明当前系统限制了普通用户读取 `/proc/timer_list`；你可以使用 `sudo head -n 25 /proc/timer_list` 查看每个 CPU 上绑定的 `tick_device` 模式（`periodic` 或 `oneshot`）以及 `clock_event_device` 名称（如 `lapic`、`hpet`）。

> [!NOTE]
> `getconf CLK_TCK` 返回的 `100` 是 POSIX 兼容的 **`USER_HZ`**（用于 `/proc/<pid>/stat` 等用户态接口的稳定换算），并不一定等于内核内部编译的 `CONFIG_HZ`（常见为 `250` 或 `1000`）。另外，在虚拟机或现代 x86_64 主机上，`current_clocksource` 常见为 `tsc`、`kvm-clock` 或 `hpet`，具体取决于内核自检（`CLOCK_SOURCE_MUST_VERIFY`）后哪个时钟源的 `rating` 最高且稳定可用。

---

## 五、双书伴读导航（Dual-Book Reading Guide）

- **主干必读（《深入 Linux 内核架构》）**：
  - **第 15 章 15.1 概述（15.1.1 ~ 15.1.2）**：建立“低分辨率 vs 高分辨率”与“周期时钟 vs 动态时钟”2×2 矩阵的全局视野（重点看图 15-1、图 15-2）。
  - **第 15 章 15.2 低分辨率定时器的实现（15.2.1 ~ 15.2.4）**：精读 `do_timer()` 与 `update_process_times()` 的分工、`jiffies` 比较与换算宏，以及 15.2.4 节 5 级时间轮与 `__run_timers()` 的完整推导（重点看表 15-1 和图 15-6）。
  - **第 15 章 15.3 通用时间子系统（15.3.1 ~ 15.3.4）**：重点理解 `struct clocksource`、`struct clock_event_device` 与 `struct tick_device` 三大对象的职责边界与 `tick_handle_periodic()` 流程（图 15-8 ~ 15-11）。
- **初读可略过**：
  - 15.3.3 节 `ktime_t` 在 32 位大小端机器上的联合体字节序细节，以及 `CONFIG_BASE_SMALL` 嵌入式裁剪宏的分支计算，初读只需记住概念即可。
- **底层补漏（《深入理解 Linux 内核（第 3 版）》）**：
  - **第 6 章 定时测量**：推荐精读“**时钟和定时器电路**”（RTC、TSC、PIT 8254 端口编程、本地 APIC、HPET、ACPI PMT 硬件原理对比）以及“**动态定时器与竞争条件**”（详细剖析了为什么多核释放资源前必须用 `del_timer_sync()` 而不是 `del_timer()`）。

---

## 六、自测思考题（Checkpoints）

### 思考题 1：为什么动态定时器到期后不在时钟硬中断里直接执行回调，而是非要交给 `TIMER_SOFTIRQ` 软中断？

<details>
<summary>💡 点击展开参考解析</summary>

1. **控制硬中断关闭时间**：时钟中断属于顶半部（硬中断上下文），如果成百上千个到期的定时器回调函数都在硬中断里串行执行，会长时间屏蔽中断响应，导致网卡丢包、音频爆音等严重延迟问题。
2. **避免重入与锁复杂度**：定时器回调本身可能执行较复杂的协议栈逻辑（如 TCP 重传构造 skb），把它们推迟到 `TIMER_SOFTIRQ` 软中断（底半部）执行时，可以在调用 `fn(data)` 前释放 `base->lock` 并重新开启本地硬中断，让高优先级的硬件中断随时能够抢占进来。
3. **代价与边界**：正因为软中断可能被延迟调度，经典低分辨率定时器只保证**不会提前触发**，但可能晚触发若干毫秒，因此它只适合“超时检测”而不适合硬实时精密定时（后者需要下一课的高分辨率定时器 `hrtimer`）。

</details>

### 思考题 2：在 5 级时间轮中，如果系统负载极高导致 `TIMER_SOFTIRQ` 连续错过了 300 个 `jiffies` 都没来得及运行，时间轮会漏掉定时器吗？它是怎么处理的？

<details>
<summary>💡 点击展开参考解析</summary>

**不会漏掉**。关键在于每个 CPU 的时间轮基座都维护了独立的游标 `base->timer_jiffies`，记录“已经处理到哪一拍”：

1. `__run_timers()` 的外层循环条件是 `while (time_after_eq(jiffies, base->timer_jiffies))`。即使 `jiffies` 已经领先 `timer_jiffies` 300 拍，这个循环也会一拍不落地连续执行 301 次，逐槽扫过积压的 `tv1` 槽位。
2. 当 `base->timer_jiffies & TVR_MASK` 归零时（在这 300 拍中至少发生一次），`cascade()` 会照常把 `tv2` 对应槽位的定时器搬运到 `tv1`，确保跨越 256 拍边界的定时器也一并被补齐并触发。
3. 同时，`internal_add_timer()` 计算新定时器的相对偏移量时，用的是 `expires - base->timer_jiffies`（而不是 `expires - jiffies`），保证了积压期间新插入的定时器也能精准落入正确槽位。

</details>

### 思考题 3：既然 `struct clocksource` 和 `struct clock_event_device` 都由底层的时钟芯片提供，为什么 Linux 2.6.24 要把它们拆成两个独立的数据结构，而不是合并成一个 `struct clock_chip`？

<details>
<summary>💡 点击展开参考解析</summary>

这是典型的**单一职责与正交解耦设计**：

1. **硬件能力并不对称**：现实中的 x86 硬件里，TSC 和 ACPI PM Timer 只有单调计数器（只能当 `clocksource`，无法产生中断）；而早期 Local APIC 定时器只适合做每 CPU 周期/单次中断源（只能当 `clock_event_device`，且深睡会停摆，不能做全局时间基准）。强行合并会导致大量空指针和特判逻辑。
2. **独立择优（Rating 机制）**：拆分后，内核可以独立选出全系统最稳最快的 `clocksource`（比如 TSC 或 HPET）来维护墙上时间和纳秒级单调时间，同时为每个 CPU 独立选出最合适的 `clock_event_device`（比如 Local APIC 负责高频单次触发，PIT/HPET 负责全局广播），实现最优组合。
3. **为后续演进铺路**：正因为有了支持 `CLOCK_EVT_FEAT_ONESHOT` 的 `clock_event_device` 和纳秒精度的 `clocksource`，下一课要讲的**高分辨率定时器（hrtimer）**和**无滴答动态时钟（NO_HZ）**才得以架构无关地建立起来。

</details>

---

> 📚 **课程导航**：[上一课：14-2 上半部与下半部](../ch14-kernel-activities/14-2-bottom-halves-and-workqueues.md) | [返回总目录](../../README.md) | [下一课：15-2 高分辨率定时器与无滴答](./15-2-hrtimer-and-tickless.md)

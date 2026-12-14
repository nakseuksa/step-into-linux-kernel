> 📚 **课程导航**：[上一课：13-1 跨越特权级高墙](../ch13-system-calls/13-1-syscall-entry-and-dispatch.md) | [返回总目录](../../README.md) | [下一课：14-2 上半部与下半部](./14-2-bottom-halves-and-workqueues.md)

# 14-1 [硬件特写] 硬件中断与异常：IDT 门描述符、irq_desc 与中断流程

> ⏱️ **预计阅读时间**：25 分钟 | 🐧 **内核版本基准**：`Linux 2.6.24`（通用 IRQ 子系统）与 `Linux 2.6.11`（IA-32 硬件机制特写）
> 🏷️ **核心关键词**：`8259A PIC`、`I/O APIC`、`IDT 门描述符`、`Fault/Trap/Abort`、`irq_desc`、`irq_chip`、`irqaction`、`中断上下文`

---

## 一、核心矛盾与设计取舍（Why Before How）

上一课我们看到，用户进程可以通过 `int $0x80` 或 `sysenter` **主动**敲开内核大门。但在真实计算机里，CPU 绝不能只等程序主动来找它——网卡突然收到数据包、磁盘 DMA 传输完成、或者代码执行了非法除零，这些突发事件都要求 CPU **立即停下手里的活**，转入内核救急。

如果用“教科书式的朴素思路”来设计这套机制，我们会迅速撞上三堵工程高墙：

1. **高墙一：轮询 vs 异步打断，外设引脚还严重不够用**
   如果让 CPU 不断轮询每个外设寄存器，算力会被空转榨干；但如果把外设直接连到 CPU 的中断引脚，老式 IA-32 级联两片 8259A PIC 后总共只有 **15 条**可用 IRQ 线（主片 IRQ2 被从片级联占用），根本不够几十个 PCI 设备瓜分。
   - **Linux 2.6 的取舍**：硬件层面通过中断控制器（8259A PIC 或 SMP 时代的 I/O APIC + 本地 APIC）把外设 IRQ 编号转换为 0~255 的**中断向量（Vector）**（如 `IRQn -> 向量 n+32`）；软件层面允许多个设备**共享同一条 IRQ 线**，由内核遍历挂在该 IRQ 下的驱动处理链表，逐一认领中断。

2. **高墙二：中断控制器五花八门，硬件细节侵入驱动代码**
   在 Linux 2.4 时代，x86、Alpha、ARM 等架构各自维护一套截然不同的中断分发代码，边沿触发（Edge-triggered）与电平触发（Level-triggered）的屏蔽/确认逻辑和设备驱动搅在一起，极难维护。
   - **Linux 2.6.24 的取舍**：引入**通用 IRQ 框架（Generic IRQ Subsystem）**，将中断处理清晰地拆成三层——**芯片层（`struct irq_chip`）**封装 8259A/IO-APIC 的寄存器读写、**流控层（`handle_irq`）**统一处理边沿/电平/FastEOI 时序、**高层 ISR（`struct irqaction`）**只关心设备驱动自身的业务逻辑，三者全部汇总在全局数组 `irq_desc[NR_IRQS]` 中。

3. **高墙三：为什么中断处理程序不能拥有独立进程，更绝对不能睡眠？**
   异步硬件中断发生的时间完全不可预测——此时 CPU 上可能正跑着浏览器、编译器，甚至 `swapper` 空闲进程。如果每次网卡来包都要创建一个完整的 `task_struct` 并做一次进程切换，开销足以拖垮千兆网络。
   - **Linux 2.6 的取舍**：中断上下文**没有自己的 `task_struct`**，它直接“借壳”运行在被中断进程的内核栈上（或 IA-32 开启 `CONFIG_4KSTACKS` 时切换到每 CPU 独立的 4KB 硬中断栈 `hardirq_ctx`）。正因如此，调度器根本无法把一个“没有身份”的中断处理程序挂到等待队列上再唤醒——一旦在中断上下文里调用 `schedule()` 或任何可能睡眠的函数（如 `kmalloc(..., GFP_KERNEL)`、`copy_from_user()`），就会导致内核死锁甚至彻底瘫痪。

### 同步异常 vs 异步中断：本质区别速查表

在进入硬件细节前，必须把 Intel x86 文档中严格区分的两大类“打断事件”刻在脑海里：

| 维度 | 异步硬件中断（Interrupt） | 同步异常（Exception） |
| :--- | :--- | :--- |
| **触发源** | 外部硬件设备（经 PIC / I/O APIC）或其他 CPU（IPI） | CPU 执行当前指令时自身探测到，或指令显式触发（`int $0x80`、`int3`） |
| **与当前进程关系** | **无关**（随时发生，借壳当前进程上下文） | **强相关**（就是当前指令惹的祸） |
| **细分类别** | 可屏蔽中断（受 `eflags.IF` 控制）、非屏蔽中断（NMI，向量 2） | **故障（Fault）**、**陷阱（Trap）**、**异常中止（Abort）** |
| **压栈 `eip` 指向** | 下一条待执行指令 | Fault 指向**触发异常的原指令**（修复后重执行，如缺页异常）；Trap 指向**下一条指令**（如断点、系统调用）；Abort 无法准确定位（严重硬件错误，只能终止进程） |
| **典型 IDT 门类型** | 中断门（DPL=0，进入时自动清 `IF` 关中断） | 陷阱门（DPL=0，不修改 `IF`）或系统门（DPL=3，允许用户态通过 `int` 主动触发） |
| **允许睡眠？** | **绝对禁止** | 特定异常处理程序**允许**（例如缺页异常需从磁盘读入页面，可挂起当前进程） |

---

## 二、全景可视化图解（Mermaid Visual Map）

### 图 1：通用 IRQ 子系统三层数据结构与指针拓扑

下面这张图展示了 Linux 2.6.24 如何通过 `irq_desc`、`irq_chip` 与 `irqaction` 单链表，同时实现“屏蔽控制器差异”与“多设备共享 IRQ”：

```mermaid
flowchart LR
    subgraph G1["全局 IRQ 描述符数组 (kernel/irq/handle.c)"]
        D0["irq_desc[0] (timer)"]
        D16["irq_desc[16] (共享 IRQ 线)"]
        DN["irq_desc[NR_IRQS - 1]"]
    end

    subgraph G2["流控层 (Flow Handler)"]
        F1["handle_edge_irq() (边沿触发)"]
        F2["handle_fasteoi_irq() (现代 IO-APIC)"]
    end

    subgraph G3["芯片抽象层 (struct irq_chip)"]
        C1["ioapic_chip: mask / unmask / ack / eoi / set_affinity"]
    end

    subgraph G4["高层 ISR 链表 (struct irqaction)"]
        A1["irqaction #1: handler=ata_interrupt, dev_id=host1, IRQF_SHARED"]
        A2["irqaction #2: handler=usb_hcd_irq, dev_id=usb1, IRQF_SHARED"]
        A3["NULL"]
    end

    D0 -->|"handle_irq"| F1
    D16 -->|"handle_irq"| F2
    D0 -->|"chip"| C1
    D16 -->|"chip"| C1
    D16 -->|"action"| A1
    A1 -->|"next"| A2
    A2 -->|"next"| A3
```

### 图 2：外设电信号到高层驱动 ISR 的全链路执行流

从网卡拉高 IRQ 引脚电平，到 CPU 硬件查 IDT 切栈，再到 C 语言通用框架分发与 `iret` 返回，完整路径如下：

```mermaid
flowchart TD
    HW["外设拉高 IRQ 引脚电信号"] --> PIC["中断控制器 (8259A PIC / IO-APIC) 映射为向量 i = n + 32"]
    PIC --> CPU["CPU 执行完当前指令后检测 INTR 引脚"]
    CPU --> IDT["硬件查 IDTR → IDT[i] 门描述符，校验 CPL/DPL 并清 IF"]
    IDT --> STACK{"特权级是否变化 (用户态 → 内核态)?"}
    STACK -->|"是"| TSS["读 TR → TSS.esp0 切内核栈，硬件压入 SS/ESP/EFLAGS/CS/EIP"]
    STACK -->|"否 (内核态被中断)"| SAME["沿用当前内核栈，硬件压入 EFLAGS/CS/EIP"]
    TSS --> ASM["entry.S: interrupt[n] 压入 n-256 → common_interrupt: SAVE_ALL 构造 pt_regs"]
    SAME --> ASM
    ASM --> DOIRQ["do_IRQ(regs): irq_enter()，若 4K 栈则切 hardirq_ctx"]
    DOIRQ --> FLOW["irq_desc[irq].handle_irq(): 调 chip.ack/mask，防 SMP 重入"]
    FLOW --> EVENT["handle_IRQ_event(): 遍历 action 链表调用各驱动 handler()"]
    EVENT --> EXIT["irq_exit(): 嵌套归零时触发软中断 → ret_from_intr → iret 返回现场"]
```

---

## 三、核心数据结构与源码切片精讲（Curated Code Tour）

### 切片 1：IA-32 IDT 门描述符初始化与通用中断汇编入口（`v2.6.11` 硬件特写）

在 x86 保护模式下，CPU 硬件通过 `idtr` 寄存器定位内存中的 256 项 `idt_table`（每项 8 字节，共 2048 字节）。为了防止恶意用户程序用 `int $0x0e` 伪造缺页异常，内核把绝大多数中断门和陷阱门的 DPL 设为 `0`，只把极少数供用户态合法调用的入口（如系统调用 `int $0x80`、断点 `int3`）设为 `DPL = 3`。

源码路径：[`arch/i386/kernel/traps.c`](https://elixir.bootlin.com/linux/v2.6.11/source/arch/i386/kernel/traps.c) 与 [`arch/i386/kernel/entry.S`](https://elixir.bootlin.com/linux/v2.6.11/source/arch/i386/kernel/entry.S)（Linux `v2.6.11`）

```c
/* arch/i386/kernel/traps.c (v2.6.11 精简) */
/* 写入 IDT 门描述符的底层宏：type=14 为中断门(清 IF)，type=15 为陷阱门(不改 IF) */
#define _set_gate(gate_addr, type, dpl, addr, seg) \
do { \
    int __d0, __d1; \
    __asm__ __volatile__ ("movw %%dx,%%ax\n\t" \
        "movw %4,%%dx\n\t" \
        "movl %%eax,%0\n\t" \
        "movl %%edx,%1" \
        :"=m" (*((long *) (gate_addr))), \
         "=m" (*(1+(long *) (gate_addr))), "=&a" (__d0), "=&d" (__d1) \
        :"i" ((short) (0x8000 + (dpl << 13) + (type << 8))), \
         "3" ((char *) (addr)), "2" ((seg) << 16)); \
} while (0)

void set_intr_gate(unsigned int n, void *addr)
{
    _set_gate(idt_table + n, 14, 0, addr, __KERNEL_CS); /* 中断门: DPL=0, 自动关中断 */
}

static void __init set_trap_gate(unsigned int n, void *addr)
{
    _set_gate(idt_table + n, 15, 0, addr, __KERNEL_CS); /* 陷阱门: DPL=0, 保持 IF */
}

static void __init set_system_gate(unsigned int n, void *addr)
{
    _set_gate(idt_table + n, 15, 3, addr, __KERNEL_CS); /* 系统门: DPL=3, 允许用户态 int */
}
```

对于外部硬件 IRQ，内核在 `entry.S` 中通过汇编宏生成 `NR_IRQS` 个短小入口桩 `interrupt[n]`，所有硬件中断最终汇合到 `common_interrupt`：

```asm
/* arch/i386/kernel/entry.S (v2.6.11 精简) */
/* 每个 IRQ n 对应两条指令：把 (n - 256) 作为负数压入 orig_eax 槽位，区分正数系统调用号 */
/*   pushl $n-256
 *   jmp common_interrupt
 */
common_interrupt:
    SAVE_ALL                  /* 压入 es, ds, eax, ebp, edi, esi, edx, ecx, ebx，凑齐 struct pt_regs */
    movl %esp, %eax           /* regparm(3) 约定：eax 传递 struct pt_regs *regs 指针 */
    call do_IRQ               /* 进入 C 语言架构层入口 (arch/i386/kernel/irq.c) */
    jmp ret_from_intr         /* 检查抢占、挂起信号，最后执行 iret 恢复现场 */
```

**关键步骤拆解**：
- **为什么要压入 `n - 256` 这样一个负数？** 因为 `struct pt_regs` 的 `orig_eax` 字段被系统调用和中断共用：系统调用存入的是非负的系统调用号（如 `0, 1, 2...`），而硬件中断存入 `n - 256`（恒为负数），后续信号重启或 `ptrace` 调试一眼就能区分当前内核栈帧来自系统调用还是硬件中断。
- **为什么 `SAVE_ALL` 不保存 `eflags`、`cs`、`eip`、`esp`、`ss`？** 因为在跳入 `interrupt[n]` 之前，CPU 硬件控制单元在查完 IDT 后就已经按严格顺序自动把它们压入内核栈了！`SAVE_ALL` 紧接着压入其余通用寄存器，正好在栈上严丝合缝地拼出一个完整的 `struct pt_regs`。

---

### 切片 2：通用 IRQ 三层核心结构 `irq_desc`、`irq_chip` 与 `irqaction`（`v2.6.24`）

进入 Linux `v2.6.24` 后，内核把所有与中断控制器硬件、触发方式和设备驱动相关的信息全部统一建模到以下三个核心结构体中。

源码路径：[`include/linux/irq.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/irq.h) 与 [`include/linux/interrupt.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/interrupt.h)（Linux `v2.6.24`）

```c
/* include/linux/irq.h (v2.6.24 精简) */
struct irq_chip {
    const char      *name;                              /* 控制器名，如 "IO-APIC"、"XT-PIC" */
    unsigned int    (*startup)(unsigned int irq);       /* 首次启用该 IRQ 线 */
    void            (*shutdown)(unsigned int irq);      /* 彻底关闭中断源 */
    void            (*enable)(unsigned int irq);
    void            (*disable)(unsigned int irq);

    void            (*ack)(unsigned int irq);           /* 向控制器发送确认，允许后续中断 */
    void            (*mask)(unsigned int irq);          /* 屏蔽该 IRQ 线 */
    void            (*mask_ack)(unsigned int irq);      /* 屏蔽并确认的组合优化 */
    void            (*unmask)(unsigned int irq);        /* 解除屏蔽 */
    void            (*eoi)(unsigned int irq);           /* 现代控制器专用的中断结束信号 */
    void            (*set_affinity)(unsigned int irq, cpumask_t dest); /* SMP 亲和性路由 */
};

struct irq_desc {
    irq_flow_handler_t      handle_irq;     /* 流控层入口：handle_edge_irq / handle_level_irq 等 */
    struct irq_chip         *chip;          /* 指向底层硬件中断控制器操作集 */
    void                    *handler_data;
    void                    *chip_data;
    struct irqaction        *action;        /* 挂在该 IRQ 下的设备驱动 ISR 单链表 */
    unsigned int            status;         /* 状态位图：IRQ_DISABLED / IRQ_INPROGRESS / IRQ_PENDING */
    unsigned int            depth;          /* 嵌套禁用深度：0 表示启用，>0 表示已禁用 */
    unsigned int            irq_count;      /* 累计中断次数，用于检测伪中断风暴 */
    unsigned int            irqs_unhandled; /* 未被任何驱动认领的次数 */
    spinlock_t              lock;           /* 保护本描述符在 SMP 下的并发修改 */
    const char              *name;          /* 流控层名称，如 "edge"、"fasteoi" */
} ____cacheline_internodealigned_in_smp;

/* include/linux/interrupt.h (v2.6.24 精简) */
struct irqaction {
    irq_handler_t           handler;        /* 驱动注册的高层 ISR: irqreturn_t (*)(int, void *) */
    unsigned long           flags;          /* IRQF_SHARED / IRQF_DISABLED / IRQF_SAMPLE_RANDOM */
    const char              *name;          /* 设备名，展示在 /proc/interrupts 最右列 */
    void                    *dev_id;        /* 唯一设备标识（通常指向设备私有结构体，共享 IRQ 必填） */
    struct irqaction        *next;          /* 指向共享同一 IRQ 线的下一个设备 */
    int                     irq;
};
```

**关键字段速查表**：

| 结构体与字段 | 设计意图与工程细节 |
| :--- | :--- |
| `irq_desc.depth` | 支持**嵌套禁用**中断：每次调用 `disable_irq()` 加 1，每次 `enable_irq()` 减 1，只有归零时才真正操作硬件开启 IRQ 线。 |
| `irq_desc.status` 中的 `IRQ_INPROGRESS` 与 `IRQ_PENDING` | 解决 SMP 并发重入：当 CPU0 正在处理 IRQ 16 时设置 `IRQ_INPROGRESS`；若此时同一中断又路由到 CPU1，CPU1 只需打上 `IRQ_PENDING` 标记并立即返回，由 CPU0 在循环中顺手处理完，避免驱动 ISR 必须写得可重入。 |
| `irq_desc` 的 `____cacheline_internodealigned_in_smp` | 强制每个描述符独占 CPU 缓存行，彻底消除多核同时处理相邻 IRQ 号时的**伪共享（False Sharing）**缓存抖动。 |
| `irqaction.dev_id` | 当网卡和 USB 控制器共享 IRQ 16 时，卸载网卡驱动调用 `free_irq(16, dev_id)` 时，内核靠 `dev_id` 精准摘除链表中对应节点，绝不会误删 USB 的 ISR。 |

---

### 切片 3：流控层如何安全调用高层共享 ISR 链表（`v2.6.24`）

当架构层的 `do_IRQ()`（位于 [`arch/x86/kernel/irq_32.c`](https://elixir.bootlin.com/linux/v2.6.24/source/arch/x86/kernel/irq_32.c) 或 [`arch/i386/kernel/irq.c`](https://elixir.bootlin.com/linux/v2.6.11/source/arch/i386/kernel/irq.c)）完成 `irq_enter()` 记账并在需要时切换到 4KB 硬中断栈后，就会调用 `desc->handle_irq(irq, desc)`。无论是边沿触发的 `handle_edge_irq()` 还是电平触发的 `handle_level_irq()`，在完成硬件 `ack/mask` 与锁保护后，最终都会调用通用函数 `handle_IRQ_event()`。

源码路径：[`kernel/irq/handle.c`](https://elixir.bootlin.com/linux/v2.6.24/source/kernel/irq/handle.c)（Linux `v2.6.24`）

```c
/* kernel/irq/handle.c (v2.6.24 精简) */
irqreturn_t handle_IRQ_event(unsigned int irq, struct irqaction *action)
{
    irqreturn_t ret, retval = IRQ_NONE;
    unsigned int status = 0;

    /* 1. 若驱动未强制要求关中断执行 (IRQF_DISABLED)，则重新打开本地 CPU 中断
     *    允许其他不同号的 IRQ 嵌套进来，降低系统整体中断延迟 */
    if (!(action->flags & IRQF_DISABLED))
        local_irq_enable_in_hardirq();

    /* 2. 遍历共享链表：内核不知道具体是哪个硬件拉高了 IRQ 线，只能依次询问 */
    do {
        ret = action->handler(irq, action->dev_id);
        if (ret == IRQ_HANDLED)
            status |= action->flags;
        retval |= ret;          /* 按位或汇总：只要有一个驱动认领，retval 即非 IRQ_NONE */
        action = action->next;
    } while (action);

    /* 3. 若设备标记了随机性，利用中断到达的不可预测时间戳为内核熵池 (/dev/random) 充能 */
    if (status & IRQF_SAMPLE_RANDOM)
        add_interrupt_randomness(irq);

    /* 4. 退出前重新关本地中断，保持与流控层调用约定一致 */
    local_irq_disable();

    return retval;
}
```

> [!IMPORTANT]
> **注意 2.6.19 引入的一个经典接口变化**：早期 `v2.6.11` 中，驱动 ISR 原型带有第三个参数 `struct pt_regs *regs`。但在 `v2.6.19` 之后（包括 `v2.6.24`），社区发现绝大多数驱动根本用不到寄存器现场，却在热路径上白白消耗了传参开销，于是将其从 `irq_handler_t` 签名中移除；少数确实需要寄存器现场的内核代码改为通过每 CPU 变量 `get_irq_regs()` 按需获取。

---

## 四、本机终端小观察（Zero-Setup Hands-on Peek）

Linux 把全局 `irq_desc` 数组与每 CPU 统计信息直接暴露在了虚拟文件 `/proc/interrupts` 中。你可以在任意 Linux 终端安全地运行以下只读命令，亲眼验证本课的所有概念：

```bash
# 查看前 20 行硬件 IRQ 分布，以及末尾的本地定时器与处理器间中断 (IPI)
head -n 20 /proc/interrupts; echo "---"; tail -n 10 /proc/interrupts
```

典型输出（以多核 x86_64 机器为例，已精简列宽）：

```text
           CPU0       CPU1       CPU2       CPU3
  0:        130          0          0          0  IO-APIC-edge     timer
  8:          0          0          0          1  IO-APIC-edge     rtc0
  9:          0          0          0          0  IO-APIC-fasteoi  acpi
 16:         48         48      96720      50082  IO-APIC-fasteoi  libata, uhci_hcd:usb1
 39:          0          0      74551          0  PCI-MSI-edge     nvme0q1
---
LOC:   13704286   10590020   12276519    7510412  Local timer interrupts
RES:     161916     180389      40394      38633  Rescheduling interrupts
CAL:    1279681    1020681    1232327    1025381  Function call interrupts
TLB:     413352     317075     446416     361050  TLB shootdowns
```

**怎么读懂这张“中断体检表”？**
1. **最左列与中间数字列**：IRQ 编号以及每个 CPU 核心累计响应的次数。观察 `IRQ 39 (nvme0q1)` 只在 `CPU2` 增长，这就是 I/O APIC / MSI 的 **IRQ 亲和性（Affinity）**在起作用。
2. **控制器与流控层组合名**：例如 `IO-APIC-edge` 对应 `irq_desc.chip->name`（`"IO-APIC"`）拼接 `irq_desc.name`（`"edge"`）；`fasteoi` 对应现代电平/消息中断的快速结束模式。
3. **最右列逗号分隔的设备名**：如 `IRQ 16` 下的 `libata, uhci_hcd:usb1`，正是 `irq_desc[16].action` 单链表上串联的两个 `struct irqaction` 的 `name` 字段！
4. **底部的字母缩写**：`LOC` 是每个核心本地 APIC 定时器产生的心跳中断；`RES`（重调度通知）、`CAL`（跨核函数调用）、`TLB`（页表刷新广播）则是多核之间通过本地 APIC 发送的**处理器间中断（IPI）**。

> [!NOTE]
> 在现代 64 位 Linux（5.x/6.x）上运行 `cat /proc/interrupts`，你可能会看到控制器名称带有 `IR-` 前缀（如 `IR-IO-APIC`、`IR-PCI-MSIX`），表示启用了硬件中断重映射（Interrupt Remapping）；同时现代 PCIe 设备（如 NVMe、万兆网卡）普遍使用 **MSI-X** 为每个队列分配独占中断号，因此多设备共享同一 IRQ 线的现象比 2.6 时代少见得多，但内核底层的 `irq_desc` / `irq_chip` / `irqaction` 架构思想一脉相承。

---

## 五、双书伴读导航（Dual-Book Reading Guide）

- **主干必读**：《深入 Linux 内核架构》**第 14 章 14.1 节《中断》**
  - 精读 **14.1.1（中断类型）~ 14.1.4（数据结构）**：重点看图 14-3（通用 IRQ 三层架构）和图 14-4（`irq_desc`、`irq_chip`、`irqaction` 关系图）。
  - 精读 **14.1.5（中断电流处理）**与 **14.1.7（处理 IRQ）**：重点理解 `handle_edge_irq()` 的 `IRQ_PENDING` 循环、4KB 独立中断栈 `hardirq_ctx`，以及第 5 小节总结的中断上下文三大铁律。
- **初读可略过**：
  - 14.1.4 中关于 `IRQ_AUTODETECT` / `IRQ_WAITING` 自动探测与 `spurious.c` 伪中断检测的实现细节。
  - 14.1.7 中关于旧式 `__do_IRQ()` 兼容路径以及 PA-RISC 等非主流架构的 `pt_regs` 对比。
- **底层补漏**：《深入理解 Linux 内核（第 3 版）》**第 4 章《中断和异常》**
  - 强烈推荐精读 **《中断和异常》**（Fault/Trap/Abort 辨析与表 4-1 异常信号映射）、**《中断描述符表》**（图 4-2 门描述符位布局）、**《中断和异常的硬件处理》**（CPU 硬件 9 步响应与 `iret` 4 步恢复）以及 **《中断和异常处理程序的嵌套执行》**。

---

## 六、自测思考题（Checkpoints）

### 思考题 1：为什么缺页异常（Page Fault）里可以睡眠等待磁盘 I/O，而网卡硬中断处理程序里绝对不能睡眠？

<details>
<summary>💡 点击展开参考解析</summary>

本质区别在于**“上下文归属”**与**“是否能被安全调度”**：

1. **缺页异常是同步异常**：它一定是由当前正在运行的进程（`current`）访问自己虚拟地址空间触发的。此时内核态控制路径明确代表该进程运行，使用该进程自己的内核栈。因此内核可以把 `current` 置为 `TASK_UNINTERRUPTIBLE`、挂到等待队列并调用 `schedule()` 切走 CPU；等磁盘把页读入内存后，唤醒这个精确的 `task_struct` 继续从原 `eip` 重新执行指令即可。
2. **硬件中断是异步事件**：它打断的 `current` 只是一个“无辜的路人进程”。中断处理程序没有独立的 `task_struct`，只是临时借用了路人进程的内核栈（或每 CPU 的 `hardirq_ctx`）。如果中断里尝试睡眠并触发 `schedule()`，不仅会把无辜的路人进程错误地挂起，更致命的是——没有任何人知道该如何把一个“没有进程描述符的中断帧”重新调度回来，而且每 CPU 的硬中断栈被占住后，后续中断嵌套和锁释放都会彻底崩溃。

</details>

### 思考题 2：在 `handle_edge_irq()` 中，当 CPU0 正在执行某网卡的 ISR 时，同一 IRQ 号又被 I/O APIC 路由到了 CPU1，Linux 2.6 为什么不让 CPU1 直接并发执行同一个 ISR，而是用 `IRQ_INPROGRESS` + `IRQ_PENDING` 接力处理？

<details>
<summary>💡 点击展开参考解析</summary>

这是 Linux 2.6 在**驱动复杂度**与**多核缓存局部性**之间做出的精妙权衡：

1. **降低驱动编写门槛（免重入）**：如果允许两个 CPU 同时进入同一个设备驱动的 ISR，所有驱动作者都必须处理同一 ISR 自我并发重入的竞态问题，极易引入死锁。通过 `IRQ_INPROGRESS` 保证同一 IRQ 的 ISR 严格串行化，驱动编写大大简化。
2. **保护硬件缓存（Cache Locality）**：CPU0 刚刚执行过该驱动的指令并访问了设备私有结构体，相关数据全在 CPU0 的 L1/L2 Cache 里是“热的”。让 CPU1 仅仅置位 `IRQ_PENDING`、屏蔽/确认后立刻返回干自己的活，既避免了 CPU1 污染缓存，又让 CPU0 在 `do { ... } while` 循环里顺手把新到达的事件一并处理完，吞吐量反而更高。

</details>

### 思考题 3：既然一个硬件中断处理程序不能睡眠，而且在关中断或高优先级状态下运行会阻塞其他事件，那么当网卡收到海量数据包需要做复杂的 TCP/IP 协议栈解析时，内核该怎么办？

<details>
<summary>💡 点击展开参考解析</summary>

这就是经典的中断拆分思想——**上半部（Top Half）与下半部（Bottom Half）**。

硬中断处理程序（上半部）只做最紧迫、不可推迟的最小动作：读取网卡状态寄存器、把硬件缓冲区里的数据包/描述符摘下来、向中断控制器确认中断，然后立刻标记一个延迟执行任务并退出硬中断。耗时较长的协议栈解析、内存拷贝等工作，则交给下一课要讲的**下半部机制**（软中断 `SoftIRQ`、基于软中断的 `tasklet`，或者允许睡眠的内核线程 `workqueue`）在更宽松的时机异步消化。

</details>

---

> 📚 **课程导航**：[上一课：13-1 跨越特权级高墙](../ch13-system-calls/13-1-syscall-entry-and-dispatch.md) | [返回总目录](../../README.md) | [下一课：14-2 上半部与下半部](./14-2-bottom-halves-and-workqueues.md)

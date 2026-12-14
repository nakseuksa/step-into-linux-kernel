> 📚 **课程导航**：[上一课：02-2 进程的诞生与消亡](./02-2-fork-exec-and-exit.md) | [返回总目录](../../README.md) | [下一课：02-4 调度器架构演进](./02-4-scheduler-architecture.md)

# 02-3 [硬件特写] 进程上下文切换：switch_to 到底切了什么？

> **预计阅读时间**：20-25 分钟 ｜ **内核版本基准**：`Linux 2.6.24`（架构主干）+ `Linux 2.6.11`（x86 汇编特写） ｜ **核心关键词**：`context_switch`、`switch_mm`、`switch_to`、`__switch_to`、TSS、Lazy TLB、`active_mm`、三参数魔法

---

## 一、核心矛盾与设计取舍（Why Before How）

多任务操作系统的魔术核心只有一个：**让一颗物理 CPU 在微秒级的时间内“忘记”进程 A，并毫无破绽地“变成”进程 B**。这个动作称为**进程切换（Context Switch）**，它在系统运行期间每秒可能发生上万次，是内核中最滚烫的“热点路径（Hot Path）”之一。

### 1.1 朴素方案的幻灭：为什么 Linux 放弃了 x86 硬件任务切换？

早在 80386 时代，Intel 就为操作系统“贴心”地设计了一套硬件级进程切换机制：
- 每个进程在内存中维护一个**任务状态段（TSS，Task State Segment）**，里面放着所有通用寄存器、段寄存器、`CR3`、`eip`、`eflags` 等；
- 并在全局描述符表（GDT）里注册对应的 **TSSD（TSS 描述符）**；
- 操作系统想切换进程时，只需要执行一条 `far jmp`（远跳转）指令跳到目标进程的 TSS 选择符，CPU 硬件微码就会自动把旧寄存器全写回旧 TSS，再把新 TSS 全部加载进寄存器。

听起来省心又优雅，早期 Linux 也确实用过它。但到了 Linux 2.6，内核彻底抛弃了硬件 TSS 切换，改用一连串纯软件 `mov` 指令手动搬运寄存器。**为什么放着现成的硬件加速不用？**

1. **硬件黑盒不可验证，存在安全隐患**：`far jmp` 是一条原子黑盒指令，CPU 一口气装入所有段寄存器（如 `ds`、`es`、`fs`、`gs`）。如果恶意用户态程序伪造了非法段选择符，硬件切换过程中无法插入细粒度的合法性校验与异常修复（fix-up）逻辑；而软件逐步 `mov` 可以在加载时精确拦截并修正异常。
2. **硬件微码并不比软件更快，且无法继续优化**：现代 x86 处理器针对常见简单指令（`mov`、`push`、`pop`）做了极致流水线优化，反而对复杂的 `far jmp` 硬件任务切换微码优化甚少。软件切换不仅速度不输硬件，还能做各种“偷懒优化”——比如跳过内核态未修改的寄存器、实现 **Lazy FPU（惰性浮点切换）**，而硬件切换只能死板地全量读写。
3. **跨架构可移植性与并发上限**：GDT 表项数量有限（最多几千个进程就会耗尽 TSS 描述符），且 ARM、MIPS、PowerPC 等 RISC 架构压根没有 TSS 概念。

> [!IMPORTANT]
> **既然放弃了硬件切换，为什么 Linux 还要给每个 CPU 保留一个 TSS？**
> 因为 x86 硬件架构强行绑定了两项无法绕开的功能，放在每个 CPU 独享的 `init_tss[cpu]` 中：
> 1. **特权级切换时的内核栈定位（`esp0`）**：当进程通过中断、异常或 `sysenter` 从用户态（Ring 3）陷入内核态（Ring 0）时，CPU 硬件必须从当前 TSS 的 `esp0` 字段读取该进程的内核栈顶地址。因此每次切进程，软件只需改写 `init_tss[cpu].esp0 = next->thread.esp0`。
> 2. **用户态 I/O 端口权限检查（I/O Permission Bitmap）**：用户态执行 `in`/`out` 指令时，若 `eflags.IOPL < 3`，CPU 会查 TSS 中的 I/O 权限位图决定是否放行或触发 `#GP` 异常。

### 1.2 第二个性能黑洞：TLB 刷新与内核线程的“借壳优化”

进程切换的另一大开销在内存管理单元（MMU）。切换用户进程时，内核必须把新进程的页全局目录物理地址写入 `CR3` 寄存器。在 x86 上，**写 `CR3` 会导致整个非全局 TLB（地址转换后备缓冲器）被瞬间清空**，紧接着的成百上千次内存访问都会遭遇 TLB Miss，被迫多级查页表。

但如果调度器即将切过去的是一个**内核线程**（如 `kswapd`、`pdflush`），情况就完全不同了：
- 内核线程永远运行在内核态，**绝不访问用户空间地址**；
- 所有进程共享同一份内核空间映射（高 1GB 虚拟地址空间页表项完全一致）。

如果切给内核线程也要换 `CR3`、刷 TLB，纯属白白浪费性能！Linux 2.6 的取舍是把进程描述符中的内存指针拆成两个：
- `task->mm`：指向进程**真正拥有**的用户地址空间；内核线程的 `mm == NULL`。
- `task->active_mm`：指向进程**当前借用**的地址空间。普通用户进程的 `mm == active_mm`；而内核线程会直接借用前一个进程的 `active_mm`，**跳过 `CR3` 切换，进入惰性 TLB（Lazy TLB）模式**。如果内核线程干完活后又切回原来的用户进程，TLB 里的热缓存丝毫无损！

---

## 二、全景可视化图解（Mermaid Visual Map）

### 图 1：硬件上下文分布与 `context_switch()` 两步切换全景

进程切换只发生在内核态（`schedule()` 内部）。在此之前，用户态通用寄存器（`eax`～`ebp`、`eip`、`esp`、`eflags` 等）在陷入内核时就已经压入该进程自己的内核栈（`struct pt_regs`）。因此 `context_switch()` 只需要干两件大事：**切内存上下文（`switch_mm`）** + **切内核栈与特权硬件状态（`switch_to`）**。

```mermaid
flowchart LR
    subgraph Step1["第一步: 切换虚拟地址空间 (switch_mm)"]
        NEXT_MM["next->mm != NULL ?"]
        USER_BR["用户进程: 加载 next->mm->pgd 到 CR3 (刷新 TLB)"]
        KTHR_BR["内核线程: next->active_mm = prev->active_mm (Lazy TLB, 不刷 CR3)"]
        NEXT_MM -->|"是"| USER_BR
        NEXT_MM -->|"否 (mm == NULL)"| KTHR_BR
    end

    subgraph Step2["第二步: 切换内核栈与硬件上下文 (switch_to)"]
        PREV_CTX["prev 进程上下文"]
        NEXT_CTX["next 进程上下文"]
        CPU_HW["物理 CPU 与 Per-CPU TSS"]

        PREV_CTX -->|"1. 压栈 eflags/ebp, 保存 esp/eip 到 prev->thread"| CPU_HW
        CPU_HW -->|"2. 从 next->thread 装入新 esp (切换内核栈!)"| NEXT_CTX
        CPU_HW -->|"3. __switch_to(): 更新 init_tss[cpu].esp0, TLS, fs/gs, FPU"| NEXT_CTX
        NEXT_CTX -->|"4. ret 弹出 next->thread.eip (通常是标号 1:)"| RESUME["next 恢复执行, 随后 finish_task_switch()"]
    end

    USER_BR --> PREV_CTX
    KTHR_BR --> PREV_CTX
```

### 图 2：灵魂拷问——为什么 `switch_to(prev, next, last)` 需要三个参数？

上下文切换表面上看是“从 A 切到 B”，但站在 **A 重新苏醒** 的视角看，整个过程涉及 **三个进程（A → B → C → A）**！下图追踪了各进程内核栈上的局部变量 `prev` 与 CPU 寄存器 `%eax` 的接力过程：

```mermaid
sequenceDiagram
    participant A as "进程 A (栈帧: prev=A, next=B)"
    participant CPU as "CPU 寄存器 (%eax / %esp)"
    participant B as "进程 B (栈帧: prev=B, next=C)"
    participant C as "进程 C (栈帧: prev=C, next=A)"

    Note over A: 时刻 T1: A 调用 switch_to(A, B, A)
    A->>CPU: movl prev, %eax (此时 %eax = A)
    A->>CPU: 保存 A 的 esp 与返回点 1: 到 A->thread
    CPU->>B: 装入 B->thread.esp 切到 B 的内核栈, 跳入 __switch_to(A, B)
    Note over B: B 苏醒于 1:, 将 %eax(=A) 写入 B 的 last(prev), 清理 A

    Note over B: 时刻 T2: B 稍后切向 C (switch_to(B, C, B))
    B->>C: 切栈执行 C

    Note over C: 时刻 T3: C 决定切回 A, 调用 switch_to(C, A, C)
    C->>CPU: movl prev, %eax (此时 %eax = C)
    C->>CPU: 保存 C 的 esp 与返回点 1: 到 C->thread
    CPU->>A: 装入 A->thread.esp 切回 A 的内核栈, jmp __switch_to(C, A)
    Note over CPU: __switch_to() 结束时 return prev_p -> 把 C 放回 %eax, ret 跳到 1:
    CPU->>A: A 在标号 1: 苏醒! 执行 movl %eax, last(即 A 栈上的 prev)
    Note over A: A 栈上原本的 prev(=A) 被覆盖为 C!
    A->>A: finish_task_switch(this_rq(), prev) -> 精准清理进程 C!
```

看懂这张图，你就彻底悟透了 Linux 内核中最著名的“时空穿越”技巧：
- 当 A 在时刻 T1 冻结时，它内核栈上的局部变量定格在 `prev = A, next = B`。
- 当 A 在时刻 T3 被 C 唤醒、回到 `switch_to` 后半段的标号 `1:` 时，如果什么都不做，A 看到的 `prev` 还是 A 自己，**它根本不知道刚刚是谁把 CPU 让给了它（是 C 而不是 B）**！
- 而接下来的 `finish_task_switch(this_rq(), prev)` 必须对**刚刚下台的那个进程 C** 做善后工作（比如释放 C 借用的 `prev_mm`、释放运行队列锁，甚至在 C 已经 `TASK_DEAD` 时回收 C 的 `task_struct`）。
- 于是 `switch_to` 约定：切出方 C 在切换前把 `C` 放进 `%eax`；`__switch_to(prev_p, next_p)` 结束时 `return prev_p`（x86 C 调用约定恰好用 `%eax` 传递返回值），把 `C` 完好无损地保留在 `%eax` 中；A 在标号 `1:` 恢复执行后，立刻执行 `movl %eax, last`（而 `context_switch` 传给 `last` 的正是 A 自己的局部变量 `prev`），**把 `%eax` 里的 C 写进了 A 的 `prev` 变量中**！

---

## 三、核心数据结构与源码切片精讲（Curated Code Tour）

### 3.1 `context_switch()`：两步走与 Lazy TLB 的中枢

> 源码路径：[kernel/sched.c](https://elixir.bootlin.com/linux/v2.6.24/source/kernel/sched.c)（Linux `v2.6.24`）

```c
static inline void
context_switch(struct rq *rq, struct task_struct *prev,
               struct task_struct *next)
{
    struct mm_struct *mm, *oldmm;

    prepare_task_switch(rq, prev, next);
    mm = next->mm;
    oldmm = prev->active_mm;

    /* 第一步：切换虚拟地址空间（页表与 TLB） */
    if (unlikely(!mm)) {
        /* next 是内核线程：借用 prev 的 active_mm，进入惰性 TLB 模式 */
        next->active_mm = oldmm;
        atomic_inc(&oldmm->mm_count);
        enter_lazy_tlb(oldmm, next);
    } else
        /* next 是普通用户进程：真正切换页全局目录（写 CR3） */
        switch_mm(oldmm, mm, next);

    /* 若 prev 是内核线程，断开它借用的 active_mm，记在 rq->prev_mm 留待事后释放 */
    if (unlikely(!prev->mm)) {
        prev->active_mm = NULL;
        rq->prev_mm = oldmm;
    }

    /* 第二步：切换内核栈与硬件寄存器上下文 */
    switch_to(prev, next, prev);

    /* 编译器内存屏障：严禁将 finish_task_switch 重排到 switch_to 之前 */
    barrier();

    /*
     * 此时已在“新进程”的内核栈上继续运行！
     * 1) prev 已被 switch_to 的第三个参数改写为“刚刚切走的前任进程”
     * 2) 必须用 this_rq() 重新获取当前 CPU 的 rq（当前进程可能已被迁移到其他 CPU）
     */
    finish_task_switch(this_rq(), prev);
}
```

**关键步骤拆解**：
1. **`atomic_inc(&oldmm->mm_count)` 与 `rq->prev_mm = oldmm`**：内核线程借用 `oldmm` 时会递增其底层引用计数 `mm_count`，防止原进程退出时把页表彻底销毁。等内核线程自己下台时，不能在还没切走页表前就释放 `oldmm`，而是先存进 `rq->prev_mm`，等 `switch_to` 彻底切到新进程后，在 `finish_task_switch()` 中安全地调用 `mmdrop(mm)` 归还引用计数。
2. **为什么不能直接用参数 `rq` 传给 `finish_task_switch()`？**：因为从 `switch_to` 返回时，时间可能已经过去了好几个毫秒，当前进程在睡眠期间可能被负载均衡器迁移到了另一颗 CPU 上。栈帧里保存的旧 `rq` 指针指向的是老 CPU 的运行队列，所以必须重新调用 `this_rq()`。

### 3.2 `switch_to(prev, next, last)`：x86 汇编的 9 步灵魂接力

> 源码路径：[include/asm-i386/system.h](https://elixir.bootlin.com/linux/v2.6.11/source/include/asm-i386/system.h)（Linux `v2.6.11`） / [include/asm-x86/system_32.h](https://elixir.bootlin.com/linux/v2.6.24/source/include/asm-x86/system_32.h)（Linux `v2.6.24`）

内核源码中的 `switch_to` 是一段晦涩的 GCC 扩展内联汇编。为了看清硬件本质，下面将其展开为等价的标准 x86 汇编指令流（对应《深入理解 Linux 内核》第 3 章的经典 9 步分解）：

```asm
/* 1. 准备参数：prev 放进 %eax，next 放进 %edx（兼作 __switch_to 的 regparm 参数） */
    movl prev, %eax
    movl next, %edx

/* 2. 在 prev 的内核栈上保存 flags 和帧指针 ebp（其余通用寄存器由编译器按需保存） */
    pushfl
    pushl %ebp

/* 3. 把当前栈顶 %esp 存入 prev->thread.esp（冻结 prev 的内核栈） */
    movl %esp, 484(%eax)            /* 484 为 thread.esp 在 task_struct 中的偏移 */

/* 4. 把 next->thread.esp 装入 %esp —— 核心临界点！从此正式进入 next 的内核栈 */
    movl 484(%edx), %esp

/* 5. 把标号 1: 的地址存入 prev->thread.eip（记录 prev 下次苏醒的入口） */
    movl $1f, 480(%eax)             /* 480 为 thread.eip 在 task_struct 中的偏移 */

/* 6. 把 next->thread.eip 压入 next 的内核栈，伪造一个函数“返回地址” */
    pushl 480(%edx)

/* 7. 用 jmp（而不是 call!）跳入 C 函数 __switch_to(prev, next) */
    jmp __switch_to

/* 8. 当某个进程再次被调度选中时，__switch_to 的 ret 会直接弹出标号 1: 跳到这里！ */
1:
    popl %ebp
    popfl

/* 9. 将 __switch_to 返回在 %eax 中的“刚下台进程指针”写入第三个参数 last */
    movl %eax, last
```

> [!TIP]
> **为什么第 6、7 步是 `pushl next->thread.eip` + `jmp __switch_to`，而不是直接 `call __switch_to`？**
> 这是一记拍案叫绝的汇编神技：
> - 如果用 `call __switch_to`，CPU 会把**当前标号 `1:`** 压入栈中，那 `__switch_to` 执行完 `ret` 后永远只能跳回 `1:`；
> - 但对于一个刚刚 `fork()` 出来、**从未运行过的新子进程**，它的 `next->thread.eip` 里放的并不是标号 `1:`，而是 `ret_from_fork` 的入口地址！
> - 通过手动 `pushl next->thread.eip` 再用 `jmp` 跳转，`__switch_to` 结束执行 `ret` 时，老进程顺理成章跳回标号 `1:`，而**新子进程则无缝跳转进 `ret_from_fork` 返回用户态**，零分支判断、一石二鸟！

### 3.3 `__switch_to()` 与 `struct thread_struct`：硬件状态收尾

> 源码路径：[arch/x86/kernel/process_32.c](https://elixir.bootlin.com/linux/v2.6.24/source/arch/x86/kernel/process_32.c)（Linux `v2.6.24`）

`__switch_to()` 声明了 `fastcall` / `__attribute__((regparm(3)))`，强迫它直接从 `%eax` 和 `%edx` 读取 `prev_p` 和 `next_p`，而不碰刚切过来的栈：

```c
struct task_struct fastcall * __switch_to(struct task_struct *prev_p,
                                          struct task_struct *next_p)
{
    struct thread_struct *prev = &prev_p->thread,
                         *next = &next_p->thread;
    int cpu = smp_processor_id();
    struct tss_struct *tss = &per_cpu(init_tss, cpu);

    /* 1. 惰性 FPU 处理：仅当 prev 本次确实用过浮点/SSE 指令时才保存，并置位 CR0.TS */
    __unlazy_fpu(prev_p);

    /* 2. 更新本 CPU 唯一 TSS 的 esp0：确保 next 下次陷入内核时能找到正确的内核栈 */
    load_esp0(tss, next);

    /* 3. 把 next 的 3 个线程局部存储（TLS）段描述符装入本 CPU 的 GDT */
    load_TLS(next, cpu);

    /* 4. 保存/恢复用户态段寄存器（注：2.6.11 在此保存恢复 fs/gs；2.6.24 起 %fs 用于 per-CPU PDA 并由 pt_regs 保存，此处仅需处理 gs） */
    savesegment(gs, prev->gs);
    if (unlikely(prev->gs | next->gs))
        loadsegment(gs, next->gs);

    /* 5. 按需加载硬件调试寄存器 dr0-dr7（仅当 next 正在被调试器监控时） */
    if (unlikely(next->debugreg[7]))
        loaddebug(next, 0); /* 依次加载 0,1,2,3,6,7 */

    /* 6. 按需惰性更新 TSS 中的 I/O 权限位图（绝大多数进程都用不到） */
    if (unlikely(prev->io_bitmap_ptr || next->io_bitmap_ptr))
        handle_io_bitmap(next, tss);

    /* 7. 关键返回值：将 prev_p 放入 %eax，配合 ret 传递给 next 的 last 参数！ */
    return prev_p;
}
```

#### 硬件上下文分工速查表（`IA-32`）

| 存储位置 | 对应内核结构体 | 存放哪些硬件状态 | 何时保存/恢复 |
| :--- | :--- | :--- | :--- |
| **进程内核栈顶** | `struct pt_regs` | 用户态通用寄存器（`eax`～`ebp`）、`eip`、`cs`、`eflags`、用户态 `esp`/`ss`、`orig_eax` | 陷入内核（中断/系统调用）时压栈，返回用户态时出栈 |
| **进程描述符内嵌** | `task->thread`（`struct thread_struct`） | 内核态栈顶 `esp`、切回入口 `eip`、内核栈底 `esp0`、`tls_array[3]`、`fs`/`gs`、`debugreg[8]`、`i387`（FPU/SSE）、`io_bitmap_ptr` | 在 `switch_to` 与 `__switch_to` 期间按需保存/恢复 |
| **每 CPU 全局数组** | `per_cpu(init_tss, cpu)`（`struct tss_struct`） | 当前运行进程的 `esp0`、`ss0`、I/O 权限位图偏移 `io_bitmap_base` | `switch_to` 时原地覆盖更新，每 CPU 仅需一份 |

> [!NOTE]
> **惰性 FPU（Lazy FPU）是如何省电又提速的？**
> 浮点寄存器与 SSE/XMM 寄存器组体积庞大（数百字节），而大部分系统进程根本不做浮点运算。`__unlazy_fpu(prev_p)` 会检查 `TS_USEDFPU` 标志，并设置控制寄存器 `CR0` 的 `TS`（Task-Switching）位，但**并不立即恢复 `next_p` 的浮点寄存器**。只有当 `next_p` 真正执行第一条浮点/SSE 指令时，CPU 硬件看到 `CR0.TS == 1` 会自动触发“设备不可用（#NM）”异常，由异常处理程序 `math_state_restore()` 现取现装。

---

## 四、本机终端小观察（Zero-Setup Hands-on Peek）

不需要任何内核模块或 root 权限，打开你的 Linux 终端，就能直接观测单个进程和整个系统的上下文切换频率。

### 1. 查看进程的自愿切换与非自愿切换

执行下面两条命令，对比刚启动的 `grep` 短命进程与一直在运行交互的当前 Shell 进程（`$$`）：

```bash
grep -E "Name|Pid|ctxt_switches" /proc/self/status
grep -E "Name|Pid|ctxt_switches" /proc/$$/status
```

参考输出（以当前 Shell 为例）：

```text
Name:   bash
Pid:    59717
voluntary_ctxt_switches:        142
nonvoluntary_ctxt_switches:     18
```

- **`voluntary_ctxt_switches`（自愿上下文切换）**：进程因为等待 I/O、等待用户输入、调用 `sleep()` 或拿不到锁而**主动放弃 CPU** 进入睡眠，触发 `schedule()`。
- **`nonvoluntary_ctxt_switches`（非自愿上下文切换）**：进程正在猛算，时间片耗尽或被更高优先级任务**强行抢占**，被迫交出 CPU。

### 2. 实时观测全系统每秒 `context_switch()` 次数

使用 `vmstat 1 3`（每 1 秒采样一次，共 3 次），重点盯住 `system` 分组下的 `in` 和 `cs` 两列：

```bash
vmstat 1 3
```

参考输出：

```text
procs -----------memory---------- ---swap-- -----io---- -system-- ------cpu-----
 r  b   swpd   free   buff  cache   si   so    bi    bo   in   cs us sy id wa st
 0  0      0 41470820 3348 14197304  0    0   436   666 9014   10  4  1 94  1  0
 0  0      0 41455276 3348 14199904  0    0     0     0 8997 12035 5  1 94  1  0
 0  0      0 41454008 3348 14201420  0    0     0     0 7861 10089 3  1 96  1  0
```

- 第一行是开机以来的平均值；从第二行起，**`cs`（Context Switches）** 显示当前 1 秒内全系统所有 CPU 合计调用 `context_switch()` 的次数（上例中即便 94% 空闲，桌面系统每秒依然发生约 **1 万次** 切换！），**`in`** 则是每秒硬件中断次数。

> [!NOTE]
> 在现代 64 位 x86_64 Linux 内核中，`/proc/<pid>/status` 与 `vmstat` 的观测口径与 2.6 完全一致。底层实现上，x86_64 已全面启用 `PCID`（进程上下文标识符）来进一步减少写 `CR3` 时的 TLB 刷新代价，且 `switch_to` 在较新版本中引入了汇编辅助函数 `__switch_to_asm`，但“切 `mm` + 切栈与硬件上下文 + 传递前任 `prev`”的两步走框架与三进程切换逻辑一脉相承。

---

## 五、双书伴读导航（Dual-Book Reading Guide）

- **主干必读（《深入 Linux 内核架构》）**：
  - **第 2 章 `2.5.4 核心调度器` → “4. 上下文切换”、“switch_to 的复杂之处”（重点研读图 2-16）与“惰性 FPU 模式”**：建立平台无关的 `context_switch()` 全局框架。
  - **第 2 章 `2.4.2 内核线程`**：理解 `mm` 与 `active_mm` 的分工及 Lazy TLB 原理。
  - **附录 A `A.7 线程表示` → `A.7.1 IA-32`**：对照查看 `pt_regs` 与 `thread_struct` 的完整字段定义。
- **初读可略过**：
  - 附录 A 中 `A.7.2`～`A.7.7`（IA-64、ARM、Sparc64、Alpha、MIPS、PowerPC 等非 x86 架构的 `thread_struct` 罗列）以及 `i387_soft_struct` 软浮点模拟细节，初次学习聚焦 IA-32 即可。
- **底层补漏（《深入理解 Linux 内核（第3版）》——本课必读精华！）**：
  - **第 3 章 `进程切换`** 全部小节（“硬件上下文”、“任务状态段”、“thread 字段”、“执行进程切换”、“switch_to 宏”、“__switch_to() 函数”、“保存和加载 FPU、MMX 及 XMM 寄存器”，重点结合 **图 3-7** 走一遍三进程栈与 `%eax` 的变化）。

---

## 六、自测思考题（Checkpoints）

### 思考题 1：如果内核线程在运行期间，它借用 `active_mm` 的那个原用户进程正好在另一颗 CPU 上退出了，页表会被提前释放导致内核崩溃吗？

<details>
<summary>💡 点击展开参考解析</summary>

不会崩溃！这正是 `struct mm_struct` 维护**两套引用计数**（`mm_users` 与 `mm_count`）以及 `context_switch()` 里 `atomic_inc(&oldmm->mm_count)` 的精妙之处：

1. 当原用户进程退出时，它递减的是用户态引用计数 `mm_users`；当 `mm_users` 降为 0 时，内核会释放用户空间的物理页帧，但只要内核态引用计数 `mm_count` 还不为 0，`mm_struct` 结构体本身和顶级页目录（PGD）就**不会被释放**。
2. 内核线程借用 `oldmm` 时调用了 `atomic_inc(&oldmm->mm_count)`，相当于给 PGD 续了命；而且内核线程只访问高 1GB 内核映射，绝不触碰已被释放的用户空间。
3. 等到内核线程被切换出去时，`context_switch()` 把 `oldmm` 存入 `rq->prev_mm`，并在切换到新进程后由 `finish_task_switch()` 调用 `mmdrop(mm)` 递减 `mm_count`。此时 `mm_count` 归零，PGD 与 `mm_struct` 才会被安全回收。

</details>

### 思考题 2：在 `switch_to` 汇编里，为什么既没有保存用户态的 `eax`/`ebx`/`ecx` 等通用寄存器，也没有显式切换用户态栈指针？

<details>
<summary>💡 点击展开参考解析</summary>

因为这两件事早在进入 `switch_to` 之前就已经天然完成了：

1. **用户态通用寄存器早已在内核栈里**：进程切换**只能发生在内核态**。任何用户进程在通过系统调用、时钟中断或异常进入内核态的那一刻，入口汇编代码就已经把所有用户态寄存器（包括用户态的 `esp`、`ss`、`eip`、`eflags` 和全部通用寄存器）打包压成了 `struct pt_regs`，稳稳地存在该进程自己的内核栈底。等下次切回该进程并从内核返回用户态时，硬件和返回路径会自动从内核栈里把它们原封不动地弹回 CPU 寄存器。
2. **用户态栈随虚拟地址空间自动切换**：用户态栈位于虚拟地址空间的用户区，当第一步 `switch_mm()` 切换 `CR3` 页表后，新进程的虚拟地址空间已经生效，再加上返回用户态时从新内核栈弹出的 `pt_regs->esp`，用户态栈自然就指向了新进程的栈，根本无需 `switch_to` 操心。

</details>

### 思考题 3：既然 `switch_to(prev, next, prev)` 已经把 `esp` 换成了 `next` 的内核栈，为什么 `finish_task_switch()` 还能知道刚刚被切走的是哪一个进程？如果把 `switch_to` 改成只传两个参数 `switch_to(prev, next)` 会发生什么灾难？

<details>
<summary>💡 点击展开参考解析</summary>

1. **为什么能知道**：虽然栈已经换成了新进程 A 的内核栈（A 的栈上局部变量 `prev` 仍停留在很久以前 A 切给 B 时的值 `A`），但 **CPU 寄存器是所有进程共享的物理接力棒**。刚刚把 CPU 让给 A 的进程 C 在切栈前把自己的描述符指针 `C` 放进了 `%eax`，并在 `__switch_to(C, A)` 结束时通过 `return prev_p` 继续保持在 `%eax` 中。A 在标号 `1:` 恢复执行后，立刻执行 `movl %eax, last`（即覆盖 A 栈上的局部变量 `prev`），从而把 `C` 交给了紧随其后的 `finish_task_switch(this_rq(), prev)`。
2. **如果只有两个参数会发生什么灾难**：A 苏醒后看到的 `prev` 是 `A` 自己，而不是刚刚下台的 `C`！于是 `finish_task_switch()` 会误以为刚刚下台的是 A——如果 C 恰好是一个已经 `exit()` 完毕等待销毁的僵尸/死亡任务（`TASK_DEAD`），C 的 `task_struct` 和内核栈将**永远泄漏**；或者在锁状态清理、架构挂钩（`finish_arch_switch`）和 `prev_mm` 释放上彻底错乱，导致内核直接死锁或崩溃。

</details>

---

> 📚 **课程导航**：[上一课：02-2 进程的诞生与消亡](./02-2-fork-exec-and-exit.md) | [返回总目录](../../README.md) | [下一课：02-4 调度器架构演进](./02-4-scheduler-architecture.md)

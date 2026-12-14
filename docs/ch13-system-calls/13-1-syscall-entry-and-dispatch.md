> 📚 **课程导航**：[上一课：12-4 传输层与 Socket](../ch12-networking/12-4-tcp-udp-and-socket-vfs.md) | [返回总目录](../../README.md) | [下一课：14-1 硬件中断与异常](../ch14-kernel-activities/14-1-hardware-irq-and-idt.md)

# 13-1 跨越特权级高墙：从 int 0x80 / sysenter 到系统调用表分发

> **预计阅读时间**：25 分钟 | **内核版本基准**：`Linux 2.6.24`（底层指令与异常表机制结合 `Linux 2.6.11` 补全）  
> **核心关键词**：`int $0x80`、`sysenter`/`sysexit`、`vsyscall`、`struct pt_regs`、`sys_call_table`、`access_ok`、异常修正表 `__ex_table`、`ptrace`/`TIF_SYSCALL_TRACE`

---

## 一、核心矛盾与设计取舍（Why Before How）

在用户态写 C 程序时，调用 `read()` 或 `write()` 看起来和调用自己写的普通函数毫无区别。但底层却横亘着一道不可逾越的硬件高墙：**CPU 特权级隔离（x86 上的 Ring 3 用户态 vs Ring 0 内核态）**。

### 1. 朴素想法的崩溃：为什么不能直接 `call sys_read`？

假设没有系统调用机制，我们天真地把内核函数 `sys_read` 的地址暴露给用户程序，让它直接执行一条 `call 0xc016xxxx`：

1. **硬件页表直接拦截**：在 32 位 Linux 经典 `3G/1G` 地址空间划分中，内核代码位于 `0xC0000000`（`PAGE_OFFSET`）之上，对应页表项的 `U/S`（User/Supervisor）标志位为 `0`。Ring 3 代码只要敢跳转到内核地址，CPU 立刻触发 `#PF`（页错误）并送上 `SIGSEGV`。
2. **安全边界彻底失守**：即便放开页表权限，允许用户态任意跳转到内核地址，恶意程序完全可以跳过 `sys_read` 开头的权限校验，直接跳到函数中间去读写磁盘或修改 `current->uid = 0` 实现提权。
3. **栈空间污染与崩溃**：用户态栈（`esp`）可能随时缺页、溢出，甚至被同进程的其他线程篡改。内核绝不能在不可信的用户栈上运行。

**Linux 2.6 的核心架构取舍——“单一受控大门 + 编号查表”**：
用户态永远不直接知道内核函数地址，而是通过一条**受 CPU 硬件管控的特权切换指令**，从内核预先登记的**唯一入口**进入 Ring 0；硬件或入口汇编立刻切换到当前进程专属的**内核栈（`TSS.esp0`）**；用户只把一个整数**系统调用号**放进 `eax`，由内核查静态函数指针表 `sys_call_table[eax]` 完成分发。

### 2. 速度与兼容性的博弈：`int $0x80` vs `sysenter`/`sysexit`

* **传统方案 `int $0x80`**：通过软件中断触发 IDT（中断描述符表）第 `0x80` 号陷阱门（`DPL=3`）。虽然稳健，但每次执行 `int` 和 `iret`，CPU 都要反复查询 IDT/GDT 描述符并执行繁琐的特权级与段界限一致性检查，在高频系统调用场景下开销显著。
* **快速通道 `sysenter`/`sysexit`**：Intel Pentium II 引入了专用指令，将内核代码段、入口地址、内核栈指针直接固化在三个 **MSR（Model-Specific Register）** 中，跳过描述符表查询，直接完成 Ring 3 ↔ Ring 0 切换。
* **如何兼顾老 CPU 与老 glibc？**：内核在启动时初始化一页共享代码——**`vsyscall` 页**（映射在用户空间顶端固定地址），并在进程 `execve` 时自动注入。如果 CPU 支持 `sysenter`，页内的 `__kernel_vsyscall` 就填 `sysenter`；老 CPU 则退化为 `int $0x80`。标准库只需统一调用 `__kernel_vsyscall`，无需在用户态硬编码指令。

### 3. 零信任指针的效率取舍：`access_ok()` + 异常修正表（`__ex_table`）

内核绝对不能信任用户传入的任何指针（例如 `write(fd, buf, count)` 中的 `buf`）。用户完全可能传入一个内核地址（如 `0xC0100000`）企图把内核敏感内存写到文件里，或者传入一个未映射的野指针（如 `0x1000`）诱发内核崩溃。

* **早期的朴素做法（Linux < 2.2）**：每次系统调用都去遍历进程的 VMA 红黑树（`vm_area_struct`），检查 `buf` 是否落在合法虚拟内存区且权限匹配。问题是：99.99% 的系统调用传入的指针都是合法的，为了防 0.01% 的错误而在每条热路径上查 VMA 树，代价太高。
* **Linux 2.6 的两段式延迟校验**：
  1. **粗粒度热路径拦截（`access_ok()`）**：只做两条廉价的算术比较——检查 `addr + size` 不回绕且不超过 `current_thread_info()->addr_limit.seg`（普通进程即 `PAGE_OFFSET = 0xC0000000`）。这只需几个时钟周期，就能彻底堵死“借内核之手偷窥内核空间”的漏洞。
  2. **细粒度交给硬件 MMU + 异常表（`__ex_table`）**：如果用户传了 `0x1000` 这种低于 `PAGE_OFFSET` 但并未映射的地址，`access_ok()` 会放行；当 `copy_from_user()` 真正解引用它时，MMU 触发缺页异常进入 `do_page_fault()`。缺页处理程序检查出错指令的 `eip` 是否登记在内核编译期生成的**异常表 `__ex_table`** 中：若命中，说明这是“访问用户空间引发的预期缺页”，直接将 `regs->eip` 篡改为 `.fixup` 修正代码地址，干净利落地返回 `-EFAULT`，而不会触发内核 Oops！

---

## 二、全景可视化图解（Mermaid Visual Map）

### 图 1：系统调用入口、内核栈 `pt_regs` 与 `sys_call_table` 指针拓扑

```mermaid
flowchart LR
    subgraph User["用户态 (Ring 3)"]
        APP["应用程序 / glibc 包装函数"]
        VSYSCALL["vsyscall 页: __kernel_vsyscall()"]
        REGS_U["寄存器传参: eax=调用号, ebx/ecx/edx/esi/edi/ebp=参数1..6"]
    end

    subgraph Gate["硬件特权级切换大门"]
        INT80["路径 A: int 0x80 查 IDT[0x80] (DPL=3)"]
        SYSENT["路径 B: sysenter 读 SYSENTER_EIP_MSR"]
    end

    subgraph KStack["当前进程内核栈 (Ring 0, 4KB/8KB)"]
        PTREGS["栈顶 struct pt_regs: ebx..eax, ds, es, orig_eax, eip, cs, eflags, esp, ss"]
        TINFO["栈底 struct thread_info: flags (TIF_SYSCALL_TRACE), addr_limit.seg (PAGE_OFFSET)"]
    end

    subgraph Dispatch["内核中枢分发与服务例程"]
        ENTRY["entry_32.S: system_call / sysenter_entry"]
        TABLE["sys_call_table[]: 函数指针数组 (.long)"]
        HANDLER["asmlinkage long sys_write(fd, buf, count)"]
    end

    APP --> VSYSCALL
    APP --> REGS_U
    VSYSCALL --> INT80
    VSYSCALL --> SYSENT
    INT80 --> ENTRY
    SYSENT --> ENTRY
    ENTRY -->|"SAVE_ALL 压栈保存现场"| PTREGS
    ENTRY -->|"esp 按 4KB/8KB 对齐取栈底"| TINFO
    ENTRY -->|"call *sys_call_table(,%eax,4)"| TABLE
    TABLE -->|"索引 eax=4"| HANDLER
```

### 图 2：系统调用完整生命周期（含 `ptrace` 双重拦截与 `__ex_table` 缺页修正）

```mermaid
sequenceDiagram
    participant U as "用户进程 (Ring 3)"
    participant E as "入口汇编 (entry_32.S)"
    participant P as "ptrace / strace 跟踪者"
    participant S as "服务例程 (sys_write)"
    participant PF as "缺页处理 (do_page_fault)"

    U->>E: "int 0x80 或 sysenter (eax=系统调用号)"
    E->>E: "切内核栈 + SAVE_ALL 构造 pt_regs (保存 orig_eax)"
    alt "thread_info->flags 置位 TIF_SYSCALL_TRACE"
        E->>P: "进入前调用 do_syscall_trace() 暂停并发送 SIGCHLD"
        P-->>E: "读取 pt_regs (orig_eax/参数) 后下发 PTRACE_SYSCALL 放行"
    end
    E->>E: "校验 eax 小于 NR_syscalls (越界则写 -ENOSYS)"
    E->>S: "call *sys_call_table(,%eax,4)"
    S->>S: "access_ok() 检查指针小于 PAGE_OFFSET"
    alt "copy_from_user 访问了未映射的用户地址"
        S->>PF: "硬件触发 #PF 缺页异常"
        PF->>PF: "search_exception_tables(regs->eip) 命中 __ex_table"
        PF-->>S: "将 regs->eip 改写为 .fixup 地址，返回 -EFAULT"
    end
    S-->>E: "返回值存入 eax，写回 pt_regs.eax"
    alt "thread_info->flags 置位 TIF_SYSCALL_TRACE"
        E->>P: "退出前再次调用 do_syscall_trace() 暂停并通知"
        P-->>E: "读取返回值 pt_regs.eax 后放行"
    end
    E-->>U: "sysexit 或 iret 切回 Ring 3 (glibc 将 -ERRNO 转为 -1 与 errno)"
```

---

## 三、核心数据结构与源码切片精讲（Curated Code Tour）

### 切片 1：现场快照 `struct pt_regs` 与入口汇编 `system_call` / `sysenter_entry`

当进程跨过 Ring 3 → Ring 0 边界时，内核栈顶部会被严格按照 `struct pt_regs` 的内存布局压入所有寄存器。这样，后续的 C 语言系统调用处理程序、信号处理以及 `ptrace` 调试器都能以统一的 C 结构体视角读取被中断进程的现场。

* 源码路径：[include/asm-x86/ptrace.h](https://elixir.bootlin.com/linux/v2.6.24/source/include/asm-x86/ptrace.h)（Linux `v2.6.24`）

```c
/* IA-32 架构下保存在内核栈顶的寄存器现场 (自低地址向高地址生长) */
struct pt_regs {
    long ebx;        /* 第 1 个系统调用参数 */
    long ecx;        /* 第 2 个系统调用参数 */
    long edx;        /* 第 3 个系统调用参数 */
    long esi;        /* 第 4 个系统调用参数 */
    long edi;        /* 第 5 个系统调用参数 */
    long ebp;        /* 第 6 个系统调用参数 */
    long eax;        /* 系统调用返回值将写回此处 */
    int  xds;        /* 用户态 DS 段选择符 */
    int  xes;        /* 用户态 ES 段选择符 */
    long orig_eax;   /* 进入内核时原始 eax (即系统调用号!) */
    /* ---- 以下 5 项由 int $0x80 硬件自动压栈，或由 sysenter_entry 手动伪造 ---- */
    long eip;        /* 返回用户态后继续执行的指令地址 */
    int  xcs;        /* 用户态代码段选择符 (__USER_CS) */
    long eflags;     /* 标志寄存器 */
    long esp;        /* 用户态栈指针 */
    int  xss;        /* 用户态堆栈段选择符 (__USER_DS) */
};
```

| 寄存器 / 字段 | 在 IA-32 系统调用中的角色 | 关键设计意图 |
| :--- | :--- | :--- |
| `eax` / `orig_eax` | 入参为系统调用号；出参为返回值 | 系统调用执行完会用返回值覆盖栈上的 `eax`，保留 `orig_eax` 供 `ptrace` 与信号重启（`ERESTARTSYS`）识别原始调用号 |
| `ebx`、`ecx`、`edx`、`esi`、`edi`、`ebp` | 依次传递第 1 ~ 6 个参数 | `SAVE_ALL` 按逆序压栈，恰好让栈顶布局与 C 函数按栈传参的顺序完全一致（见下方 `asmlinkage`） |
| `eip`、`xcs`、`eflags`、`esp`、`xss` | 用户态返回上下文 | `int $0x80` 由 CPU 硬件自动压栈；`sysenter` 不自动压栈，需由内核汇编手工压入以复用统一的 `iret` 慢速返回路径 |

再看 `int $0x80` 对应的核心入口汇编（去噪精简自 Linux `v2.6.24`）：

* 源码路径：[arch/x86/kernel/entry_32.S](https://elixir.bootlin.com/linux/v2.6.24/source/arch/x86/kernel/entry_32.S)（Linux `v2.6.24`）

```asm
ENTRY(system_call)
    pushl %eax                      /* 1. 保存原始系统调用号到 pt_regs.orig_eax */
    SAVE_ALL                        /* 2. 依次压入 es, ds, eax, ebp..ebx 并加载内核段选择符 */
    GET_THREAD_INFO(%ebp)           /* 3. esp 按 4KB/8KB 对齐，得到当前进程 thread_info 指针 */

    /* 4. 检查是否被 ptrace/audit 跟踪 (TIF_SYSCALL_TRACE 等标志位) */
    testw $(_TIF_SYSCALL_EMU|_TIF_SYSCALL_TRACE|_TIF_SECCOMP|_TIF_SYSCALL_AUDIT), \
          TI_flags(%ebp)
    jnz syscall_trace_entry         /* 若被跟踪，走慢路径先调用 do_syscall_trace() */

    cmpl $(nr_syscalls), %eax       /* 5. 边界检查：防止恶意大调用号导致数组越界 */
    jae syscall_badsys              /* 越界则写入 -ENOSYS 并跳转返回 */

syscall_call:
    call *sys_call_table(,%eax,4)   /* 6. 查表分发：每个指针占 4 字节，调用对应 sys_xxx */
    movl %eax, PT_EAX(%esp)         /* 7. 将 C 函数返回值覆盖到内核栈 pt_regs.eax 位置 */

syscall_exit:
    DISABLE_INTERRUPTS(CLBR_ANY)    /* 8. 关中断，防止检查标志期间发生竞态 */
    movl TI_flags(%ebp), %ecx
    testw $_TIF_ALLWORK_MASK, %cx   /* 9. 检查有无待处理工作：重调度/待决信号/ptrace 退出跟踪 */
    jne syscall_exit_work           /* 有则跳去处理（含退出前第二次 do_syscall_trace） */

restore_all:
    RESTORE_REGS                    /* 10. 弹出 pt_regs 恢复用户寄存器 */
    addl $4, %esp                   /* 跳过 orig_eax */
    iret                            /* 11. 硬件弹出 eip/cs/eflags/esp/ss 切回 Ring 3 */
```

**对比 `sysenter` 快速路径的核心差异**（位于同一文件 `arch/x86/kernel/entry_32.S` 的 `sysenter_entry`）：

| 对比维度 | 传统 `int $0x80` / `iret` | 快速 `sysenter` / `sysexit` |
| :--- | :--- | :--- |
| 入口定位 | CPU 查 IDT 第 `0x80` 项（`set_system_gate(0x80, &system_call)`） | CPU 直接读取 `SYSENTER_CS_MSR` 与 `SYSENTER_EIP_MSR`（指向 `sysenter_entry`） |
| 切内核栈 | CPU 自动从当前 CPU 的 `TSS.esp0` 加载内核栈 | CPU 先将 `SYSENTER_ESP_MSR`（指向本地 TSS 末端）装入 `esp`，再由内核指令读出 `TSS.esp0` |
| 返回地址与用户栈 | 硬件自动将用户 `esp`/`eip` 压入内核栈 | 由用户态 `__kernel_vsyscall` 先把 `ecx`/`edx`/`ebp` 压入用户栈并 `movl %esp, %ebp`；返回时内核将 `SYSENTER_RETURN` 装入 `edx`、用户栈装入 `ecx`，执行 `sysexit` 一步切回 Ring 3 |
| 慢路径兼容 | 直接走 `syscall_exit_work` → `iret` | 若检测到信号/重调度/ptrace 等标志，**自动退化**走 `iret`（因为进入时已在内核栈伪造了 5 个硬件帧） |

---

### 切片 2：系统调用表 `sys_call_table` 与 `asmlinkage` 调用约定

* 源码路径：[arch/x86/kernel/syscall_table_32.S](https://elixir.bootlin.com/linux/v2.6.24/source/arch/x86/kernel/syscall_table_32.S) 与 [fs/read_write.c](https://elixir.bootlin.com/linux/v2.6.24/source/fs/read_write.c)（Linux `v2.6.24`）

```asm
/* arch/x86/kernel/syscall_table_32.S */
ENTRY(sys_call_table)
    .long sys_restart_syscall   /* 0 - 被信号中断后的系统调用重启 */
    .long sys_exit              /* 1 */
    .long sys_fork              /* 2 */
    .long sys_read              /* 3 */
    .long sys_write             /* 4 */
    .long sys_open              /* 5 */
    .long sys_close             /* 6 */
    /* ... 共有 320+ 项，每项占 4 字节函数指针 ... */
    .long sys_getpid            /* 20 */
    /* ... */
    .long sys_ptrace            /* 26 */
```

所有平台无关的系统调用原型统一声明在 [include/linux/syscalls.h](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/syscalls.h)，实现则分散在各自子系统中（如 `fs/read_write.c`）：

```c
/* fs/read_write.c */
asmlinkage ssize_t sys_read(unsigned int fd, char __user * buf, size_t count)
{
    struct file *file;
    ssize_t ret = -EBADF;
    int fput_needed;

    file = fget_light(fd, &fput_needed);
    if (file) {
        loff_t pos = file_pos_read(file);
        ret = vfs_read(file, buf, count, &pos);
        file_pos_write(file, pos);
        fput_light(file, fput_needed);
    }
    return ret;
}
```

**这里有两个极易被初学者忽略的关键修饰符**：
1. **`asmlinkage`**：在 IA-32 上展开为 `__attribute__((regparm(0)))`。它强制告诉 GCC 编译器：“**不要指望从寄存器里拿参数，全部去内核栈上拿！**”为什么？因为 `entry_32.S` 在 `call *sys_call_table(,%eax,4)` 之前，已经通过 `SAVE_ALL` 把 `ebx, ecx, edx, esi, edi, ebp` 依次压在栈顶。紧接着 `call` 指令压入返回地址，栈上从低到高正好就是 `[返回地址, ebx(fd), ecx(buf), edx(count)]`——与传统 C 函数按栈传参的布局严丝合缝！
2. **`__user`**：对编译器本身展开为空，但在运行内核静态检查工具 `sparse` 时，它会标记该指针来自不可信的用户空间。如果开发者不小心直接写 `*buf = 'a'` 而不是调用 `copy_to_user()`，`sparse` 就会立刻报警。

---

### 切片 3：安全跨界访问与异常修正表（`access_ok` + `__ex_table`）

以内核从用户空间读取 2 字节数据的底层汇编 `__get_user_2`（属于 `get_user()` 家族，原理与 `copy_from_user()` 完全一致）以及缺页异常修复逻辑为例：

* 源码路径：[arch/x86/lib/getuser_32.S](https://elixir.bootlin.com/linux/v2.6.24/source/arch/x86/lib/getuser_32.S) 与 [arch/x86/mm/fault_32.c](https://elixir.bootlin.com/linux/v2.6.24/source/arch/x86/mm/fault_32.c)（Linux `v2.6.24`）

```asm
/* arch/x86/lib/getuser_32.S - 读取用户地址 %eax 处的 2 字节到 %edx */
__get_user_2:
    addl $1, %eax                   /* 检查 addr + 1 是否发生 32 位回绕 */
    jc bad_get_user                 /* 进位则说明地址溢出 4GB，直接失败 */
    GET_THREAD_INFO(%edx)
    cmpl TI_addr_limit(%edx), %eax  /* 等价于 access_ok()：检查是否越过 PAGE_OFFSET */
    jae bad_get_user                /* 企图碰触内核空间 -> 立刻拦截返回 -EFAULT */
2:  movzwl -1(%eax), %edx           /* 【危险指令】真正解引用用户地址，可能触发 #PF */
    xorl %eax, %eax                 /* 成功：返回 0 */
    ret

bad_get_user:
    xorl %edx, %edx                 /* 失败清零结果，防止泄露内核寄存器残留信息 */
    movl $(-EFAULT), %eax           /* 返回 -EFAULT (-14) */
    ret

/* 编译期将 (出错指令地址 2b, 修正代码地址 bad_get_user) 写入只读节 __ex_table */
.section __ex_table, "a"
    .long 2b, bad_get_user
.previous
```

当用户传入一个低于 `PAGE_OFFSET` 但并未映射的非法指针（如 `0x1000`）时，标号 `2:` 处的 `movzwl` 会触发硬件缺页异常，控制权跳入 `do_page_fault()`：

```c
/* arch/x86/mm/fault_32.c - do_page_fault() 中的 no_context 分支 */
no_context:
    /* 1. 检索内核主异常表 (__start___ex_table .. __stop___ex_table) 及模块异常表 */
    if (fixup_exception(regs))
        return;

    /* 2. 若未在 __ex_table 中命中，说明这是真正的内核 Bug（空指针解引用等）-> Oops! */
    bust_spinlocks(1);
    die("Oops", regs, error_code);
```

其中 `fixup_exception()` 调用 `search_exception_tables(regs->eip)`，找到对应的 `struct exception_table_entry { unsigned long insn, fixup; }` 后，只做了一件事：**`regs->eip = fixup->fixup;`**。等缺页中断执行 `iret` 返回时，CPU 不会重新执行出错的 `movzwl`，而是直接跳到 `bad_get_user`，优雅地返回 `-EFAULT` 给系统调用！

> [!TIP]
> **为什么内核线程也能调用 `sys_read`？** `access_ok()` 比对的上限并非写死的常量 `PAGE_OFFSET`，而是动态字段 `current_thread_info()->addr_limit.seg`。普通进程初始化为 `USER_DS`（`0xC0000000`），而内核内部若需复用系统调用读写内核缓冲区，可通过 `set_fs(KERNEL_DS)` 临时将上限放宽至 `0xFFFFFFFF`，调用后再用 `set_fs(old_fs)` 恢复。

---

## 四、本机终端小观察（Zero-Setup Hands-on Peek）

仓库中已经提供了一个免内核模块、可直接在用户态编译运行的实验程序 [`examples/ch13/raw_syscall_obs.c`](../../examples/ch13/raw_syscall_obs.c)。它绕过 `getpid()`/`write()` 等常规封装，直接通过 `syscall(号, 参数...)` 发起系统调用，并故意传入非法文件描述符 `9999` 观察内核负错误码的转换约定。

### 1. 编译并运行实验程序

```bash
make -C examples bin/raw_syscall_obs && ./examples/bin/raw_syscall_obs
```

典型输出如下：

```text
=== 1. 直接按系统调用号发起 getpid / gettid ===
  SYS_getpid = 39 -> 返回值 = 59559 (glibc getpid() = 59559)
  SYS_gettid = 186 -> 返回值 = 59559

=== 2. 直接调用 SYS_write (1) 向标准输出写字节 ===
  [来自原始 SYS_write 系统调用的输出]

=== 3. 观察非法 fd 触发内核返回负错误码 (-EBADF) 并转为 errno ===
  syscall(SYS_write, 9999, ...) 返回 -1, errno=9 (Bad file descriptor)
[PASS] 系统调用号分发与错误码返回约定验证通过！
```

### 2. 用 `strace` 亲眼见证 `ptrace` 的系统调用拦截

执行以下命令，只过滤我们关心的 `getpid`、`gettid`、`write` 三个系统调用：

```bash
strace -e trace=getpid,gettid,write ./examples/bin/raw_syscall_obs
```

典型输出（注意观察第 4 行与第 6 行的先后顺序！）：

```text
getpid()                                = 59566
gettid()                                = 59566
getpid()                                = 59566
write(1, "  [\346\235\245\350\207\252\345\216\237\345\247\213 SYS_write ..."..., 49) = 49
write(9999, "  [\346\235\245\350\207\252\345\216\237\345\247\213 SYS_write ..."..., 49) = -1 EBADF (错误的文件描述符)
write(1, "=== 1. \347\233\264\346\216\245\346\214\211\347\263\273..."..., 451) = 451
+++ exited with 0 +++
```

**两条硬核现象解析**：
1. **为什么原始 `SYS_write` 比前面的 `printf` 更早进入内核？** 因为 `printf` 在用户态 `stdio` 缓冲区攒了一整块输出，直到程序退出刷新缓冲才合并发起最后那次 `write(1, ..., 451)`；而 `syscall(SYS_write, ...)` 绕过用户态缓冲，立刻穿透特权级高墙进入内核！
2. **`strace` 凭什么能同时打印出“参数”和“返回值 = -1 EBADF”？** 正是因为 `strace` 对目标进程执行了 `ptrace(PTRACE_SYSCALL)`，给目标进程的 `thread_info->flags` 打上了 `TIF_SYSCALL_TRACE` 标记：在 `entry_32.S` 进入 `sys_write` **之前**暂停一次（读取 `orig_eax` 与参数寄存器），在 `sys_write` 返回**之后**再暂停一次（读取写回的 `pt_regs.eax` 返回值 `-9`，翻译成 `-1 EBADF`）。

> [!NOTE]
> **现代 64 位 x86_64 宿主机的编号差异说明**：你在本机看到 `SYS_write = 1`、`SYS_getpid = 39`、`SYS_gettid = 186`，这是因为现代 64 位 x86_64 使用独立的 64 位系统调用表（且使用专用的 `syscall`/`sysret` 指令，`rax` 传号，`rdi/rsi/rdx/r10/r8/r9` 传参）；而在本课精讲的 32 位 IA-32 Linux 2.6.24 中，对应编号分别是 `4`、`20`、`224`。尽管编号和寄存器名字因架构而异，但“入口切栈 → `pt_regs` 现场保存 → `sys_call_table` 查表分发 → `access_ok`/`__ex_table` 防护 → `TIF_SYSCALL_TRACE` 双重拦截”的内核骨架完全一脉相承。

---

## 五、双书伴读导航（Dual-Book Reading Guide）

* **主干必读（《深入 Linux 内核架构》）**：
  * **第 13 章 13.1 节《系统程序设计基础》**：理解 C 库封装、错误码语义与系统调用重启（`ERESTARTSYS`）。
  * **第 13 章 13.3 节《系统调用的实现》**：精读 **13.3.1 系统调用的结构**（重点看图 13-1 系统调用时间顺序与 `asmlinkage`、`sys_call_table`）、**13.3.2 访问用户空间**、**13.3.3 追踪系统调用**（重点看图 13-2 `sys_ptrace` 流程图与手写极简 `strace` 示例）。
  * **附录 A A.5 节《系统调用》与 A.7.1 节《IA-32》**：对照核实 `struct pt_regs` 与 `orig_eax` 的字段布局。
* **初读可略过**：
  * 第 13 章 **13.2 节《可用的系统调用》**属于百科式清单，初读翻一遍建立分类印象即可，不必死记。
  * 13.3.1 节中 Alpha（`PAL`）、PowerPC（`sc`）、Sparc64 等非 x86 平台的汇编细节，以及 13.3.3 节中 `ptrace` 全部请求码的逐项说明，可按需查阅。
* **底层补漏（《深入理解 Linux 内核（第3版）》）**：
  * **第 10 章《系统调用》**：本书对 x86 32 位汇编细节剖析最为透彻，强烈建议重点精读 **“通过 `int $0x80` 指令发出系统调用”**、**“通过 `sysenter` 指令发出系统调用（含 vsyscall 页与 `SYSENTER_RETURN`）”**、**“验证参数（`access_ok`）”** 以及 **“动态地址检查：修正代码与异常表（`__ex_table`）”** 四节，与本课源码切片相互印证。

---

## 六、自测思考题（Checkpoints）

### 思考题 1：`struct pt_regs` 中已经有了 `eax`，为什么还要多保存一个 `orig_eax`？如果删掉它会出什么问题？

<details>
<summary>💡 点击展开参考解析</summary>

在 IA-32 架构上，`eax` 寄存器身兼两职：进入系统调用时存放**系统调用号**，退出系统调用时存放**返回值**（`movl %eax, PT_EAX(%esp)` 会把返回值直接覆写到栈上的 `eax` 槽位）。

如果删掉 `orig_eax`，至少有两个核心机制会立刻崩溃：
1. **`ptrace` / `strace` 退出拦截失效**：当系统调用执行完毕、触发第二次 `do_syscall_trace()` 时，栈上的 `eax` 已经被返回值覆盖，调试器必须通过 `ORIG_EAX` 偏移读取 `orig_eax`，才能知道刚才结束的是哪一个系统调用。
2. **被信号中断的系统调用自动重启失效**：当阻塞中的系统调用（如 `read`）被信号打断并返回 `-ERESTARTSYS` 时，内核信号处理路径需要查看 `orig_eax >= 0` 以确认当前是从系统调用返回（而非普通硬件中断），并借助 `orig_eax` 将系统调用号恢复到 `eax`、将 `eip` 回退 2 字节重新执行 `int $0x80`。

</details>

### 思考题 2：`access_ok()` 为什么只检查 `addr + size <= PAGE_OFFSET` 而不直接去查进程的 VMA 红黑树？如果用户传入未映射的 `0x1000` 会发生什么？

<details>
<summary>💡 点击展开参考解析</summary>

这是一个典型的**热路径零开销优化（Fast Path Optimization）**取舍：
1. **为什么不查 VMA 树？** 绝大多数合法程序传入的缓冲区指针都是有效的。如果每次 `read`/`write` 都要加 `mmap_sem` 锁并遍历 VMA 红黑树，系统调用延迟会大幅飙升。
2. **为什么必须做 `addr + size <= PAGE_OFFSET` 检查？** 因为内核态运行在 Ring 0，且 32 位内核的线性映射区直接覆盖了低端物理 RAM。如果不拦住 `>= PAGE_OFFSET` 的地址，内核解引用它时**根本不会触发缺页异常**，恶意用户就能轻易通过 `write(fd, 0xC0xxxxxx, 4096)` 把内核机密内存直接转储到文件里！
3. **传入未映射的 `0x1000` 会怎样？** `0x1000 < PAGE_OFFSET` 会通过 `access_ok()`；随后在 `copy_from_user()` 等函数的特定访存指令处触发硬件 `#PF` 缺页异常；`do_page_fault()` 发现 `0x1000` 不属于任何 VMA，转入 `no_context` 并调用 `search_exception_tables(regs->eip)`，在 `__ex_table` 中查到该指令对应的 `.fixup` 地址，修改 `regs->eip` 后返回，最终让系统调用安全返回 `-EFAULT`，内核毫发无损。

</details>

### 思考题 3：用 `strace` 追踪进程时，内核如何在不拖慢其他普通进程的前提下，实现每个系统调用的“入口 + 出口”两次拦截？

<details>
<summary>💡 点击展开参考解析</summary>

内核把追踪开关放在每个进程专属内核栈底部的 `thread_info->flags` 位图中（`TIF_SYSCALL_TRACE` 位）：
1. **对未追踪进程几乎零开销**：在 `entry_32.S` 的 `system_call` 入口和 `syscall_exit` 出口，内核只需用一条极快的位测试指令 `testw` 检查 `TI_flags(%ebp)`。对于绝大多数未设置任何标志位的普通进程，条件跳转不成立，一路直线执行 `call *sys_call_table` → `restore_all` → `iret`/`sysexit`，完全不会触碰 `ptrace` 代码。
2. **对被追踪进程的双重拦截**：当 `strace` 调用 `ptrace(PTRACE_SYSCALL, pid, ...)` 时，内核给目标进程置位 `TIF_SYSCALL_TRACE` 并唤醒它。此后，目标进程在 `system_call` **查表前**命中 `testw` 跳入 `syscall_trace_entry` 调用 `do_syscall_trace()`，将自己置为停止状态并向 `strace` 发送 `SIGCHLD`（第 1 次暂停，读取参数）；放行并执行完 `sys_xxx` 后，在 `syscall_exit` **返回前**再次命中 `testw` 跳入 `syscall_exit_work`，第二次调用 `do_syscall_trace()` 暂停并通知 `strace`（第 2 次暂停，读取返回值）。

</details>

---

> 📚 **课程导航**：[上一课：12-4 传输层与 Socket](../ch12-networking/12-4-tcp-udp-and-socket-vfs.md) | [返回总目录](../../README.md) | [下一课：14-1 硬件中断与异常](../ch14-kernel-activities/14-1-hardware-irq-and-idt.md)

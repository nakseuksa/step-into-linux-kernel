> 📚 **课程导航**：[上一课：02-1 进程的画像](./02-1-task-struct-and-namespaces.md) | [返回总目录](../../README.md) | [下一课：02-3 进程上下文切换](./02-3-context-switch-hardware.md)

# 02-2 进程的诞生与消亡：fork（写时复制）、exec 与僵尸态

> ⏱️ **预计阅读时间**：20~25 分钟  
> 🐧 **内核版本基准**：Linux 2.6.24（进程创建、ELF 加载与退出主干）  
> 🔑 **核心关键词**：`do_fork`、`copy_process`、`CLONE_*`、写时复制（COW）、`do_execve`、`linux_binfmt`、`do_exit`、`EXIT_ZOMBIE`、`release_task`

---

## 一、核心矛盾与设计取舍（Why Before How）

在应用层写过代码的人，往往会觉得 UNIX/Linux 启动一个新程序的做法很“别扭”：明明只想运行一个新命令（比如 `ls`），为什么要先用 `fork()` 把自己克隆一遍，再在子进程里用 `execve()` 把自己彻底替换掉？同样令人困惑的是，进程明明已经执行完 `exit()` 死了，为什么系统里还会留着一个 `Z (zombie)` 状态的“僵尸”？

这两个看似反直觉的设计，背后其实藏着四个经典的系统工程矛盾与取舍：

### 1. 为什么把“启动新程序”拆成 `fork()` + `execve()`？

一个朴素的方案是像 Windows 的 `CreateProcess()` 那样，提供一个一步到位的超级系统调用：把可执行文件路径、参数、环境变量、标准输入输出重定向、工作目录、权限掩码、资源限制全都塞进参数列表里。

但随着系统演化，这种“大一统 API”的参数会无限膨胀——每新增一种进程属性（比如新的命名空间、信号掩码、文件描述符继承规则），就得改一次 API 签名。UNIX 的哲学则是**正交组合**：

- **`fork()` 只负责“复制执行流与上下文”**，产生一个与父进程几乎一模一样的子进程；
- **`execve()` 只负责“原地换血”**，保留当前进程的 PID、打开的文件描述符表（未设 `FD_CLOEXEC` 者）和工作目录，仅把地址空间里的代码与数据替换成新程序。

精妙之处在于 **`fork()` 之后、`execve()` 之前的那段窗口期**：子进程此时仍是父进程代码在运行，它可以自由调用 `dup2()` 重定向标准输入/输出、`close()` 关闭多余管道端、`chdir()` 切换目录、`setrlimit()` 限制内存，且**完全不会污染父进程的状态**。Shell 里行云流水般的管道（`cmd1 | cmd2`）与重定向（`> out.txt`），正是建立在这两个极简原语之上。

### 2. 写时复制（COW）：如何避免 `fork()` 的灾难性拷贝？

早期 UNIX 实现 `fork()` 时，会老老实实把父进程的所有物理内存页完整拷贝一份给子进程。这带来两个致命问题：

1. **极慢且极耗内存**：如果父进程占用了 500 MiB 内存，`fork()` 就要拷贝 500 MiB 数据；
2. **纯属浪费**：绝大多数 `fork()` 之后，子进程会立刻调用 `execve()` 清空整个地址空间，刚刚辛苦拷贝的 500 MiB 瞬间灰飞烟灭。

Linux 2.6 采用 **写时复制（Copy-On-Write，COW）** 化解这一矛盾：`fork()` 时**不拷贝任何物理数据页，只拷贝页表**，并把父子双方原本可写的页表项都临时标记为**只读**。只要双方只读，就安全共享同一份物理页；一旦任何一方试图写入某页，CPU 硬件就会触发**缺页异常（Page Fault）**，内核检查虚拟内存区域（VMA）发现该页本应可写，便立即分配一页新物理内存、拷贝这 4 KiB 数据、更新写入方的页表为可写，再恢复执行。

> [!TIP]
> Linux 还保留了历史遗留的 `vfork()`：它连页表都不复制（设置 `CLONE_VM | CLONE_VFORK`），直接让子进程借用父进程地址空间，同时利用完成量（`completion`）强行挂起父进程，直到子进程调用 `execve()` 或退出。由于现代 `fork()` 配合 COW 已足够快，日常开发应避免使用风险极高的 `vfork()`。

### 3. 一套 `do_fork()` 统一进程、线程与内核线程

教科书常把“进程”和“线程”讲成截然不同的两种实体，但 Linux 内核中**根本没有独立的“线程”数据结构**，它们全都是 `struct task_struct`（轻量级进程，LWP）。区别仅在于创建时传给 `do_fork()` 的 **`CLONE_*` 标志位**：

- 传 `SIGCHLD`（不带共享标志）→ 传统 `fork()`，复制页表（COW）、文件表、文件系统上下文、信号处理表；
- 传 `CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD` → POSIX 线程（`pthread_create()`），共享同一地址空间和线程组 ID（`tgid`）；
- 内核内部调用 `kernel_thread()`（带 `CLONE_VM | CLONE_UNTRACED`）→ 内核线程，运行在内核态，其 `mm` 指针为 `NULL`（借用前一个进程的 `active_mm`，实现惰性 TLB 切换）。

### 4. 为什么死去的进程不能“自我火化”，必须留下僵尸态？

当进程调用 `exit()` 进入内核 `do_exit()` 时，会遇到两个绕不开的约束：

1. **执行环境的悖论**：`do_exit()` 本身正运行在该进程的**内核栈**上，调度器还需要读写它的 `task_struct` 才能切换到下一个进程。如果进程在 `do_exit()` 里把自己的内核栈和 `task_struct` 释放了，就等于“正在脚手架上拆掉自己脚下的脚手架”，立刻引发内核崩溃。
2. **契约语义的约束**：UNIX 允许父进程随时通过 `waitpid()` 查询子进程的退出码（`exit_code`）和资源消耗统计。如果子进程一死就抹掉 `task_struct`，父进程将无从得知子进程是正常结束还是被信号杀死。

因此，Linux 将进程消亡拆成两步：子进程在 `do_exit()` 中释放绝大部分重型资源（内存、打开文件、文件系统上下文等），仅保留 `task_struct` 和内核栈这副“空壳”，将状态设为 **`EXIT_ZOMBIE`** 并向父进程发 `SIGCHLD` 信号，然后调用 `schedule()` 永不回头；直到父进程调用 `waitpid()` 读走退出码后，内核才在 `release_task()` 中完成最终收尸。

---

## 二、全景可视化图解（Mermaid Visual Map）

### 图 1：`copy_process()` 的资源共享/复制拓扑与写时复制（COW）机制

下面的拓扑图展示了 `CLONE_*` 标志如何通过引用计数决定资源是“共享指针”还是“新建副本”，以及在普通 `fork()` 场景下 COW 如何延迟物理页拷贝：

```mermaid
flowchart LR
    subgraph S1["父进程与子进程的 task_struct 资源拓扑"]
        P["父进程 task_struct (pid=100)"]
        C["子进程 task_struct (pid=101)"]
        MM_S["共享 mm_struct (CLONE_VM 置位: count+1)"]
        FILES_S["共享 files_struct (CLONE_FILES 置位: count+1)"]
        MM_C["新建 mm_struct 副本 (普通 fork: count=1)"]
        P -->|"线程场景 (pthread)"| MM_S
        C -->|"线程场景 (pthread)"| MM_S
        P -->|"线程场景 (pthread)"| FILES_S
        C -->|"线程场景 (pthread)"| FILES_S
        P -->|"普通 fork"| MM_P["父进程 mm_struct (页表项标为只读)"]
        C -->|"普通 fork"| MM_C
    end

    subgraph S2["普通 fork 下的写时复制 (COW) 物理页演化"]
        PG_OLD["共享物理页 Frame A (只读映射)"]
        FAULT["子进程写入触发缺页异常 (Page Fault)"]
        PG_NEW["新分配物理页 Frame B (拷贝 4KiB 并标为可写)"]
        MM_P -->|"读/写前指向"| PG_OLD
        MM_C -->|"只读阶段指向"| PG_OLD
        MM_C -.->|"子进程写入后"| FAULT
        FAULT --> PG_NEW
    end
```

### 图 2：进程完整生命周期：从 `do_fork()` 到 `do_execve()` 再到 `release_task()`

```mermaid
flowchart TD
    A["用户态调用 fork / vfork / clone"] --> B["sys_fork / sys_vfork / sys_clone"]
    B --> C["do_fork() 统一入口"]
    C --> D["copy_process() 分配 task_struct 与内核栈并按 CLONE_* 处理资源"]
    D --> E["copy_thread() 构造子进程内核栈并将返回值寄存器置 0"]
    E --> F["wake_up_new_task() 加入就绪队列"]
    F --> G{"是否设置 CLONE_VFORK?"}
    G -->|"是"| H["父进程 wait_for_completion() 阻塞"]
    G -->|"否"| I["父进程返回子进程 PID, 子进程返回 0"]
    H --> J["子进程运行: 可选调用 execve()"]
    I --> J
    J --> K["do_execve() 打开文件并调用 search_binary_handler()"]
    K --> L["load_elf_binary() 释放旧地址空间、映射新段并修改入口 IP"]
    L --> M["新程序运行结束: 调用 exit_group() / _exit()"]
    M --> N["do_exit() 释放 mm/files/fs、托孤子进程、置 EXIT_ZOMBIE"]
    N --> O["发送 SIGCHLD 给父进程并调用 schedule() 永久让出 CPU"]
    O --> P["父进程调用 waitpid() 读取退出码"]
    P --> Q["release_task() 脱链 PID 哈希表并释放 task_struct 与内核栈"]
```

---

## 三、核心数据结构与源码切片精讲（Curated Code Tour）

### 切片 1：进程创建统一引擎 `do_fork()` 与 `copy_process()`

源码路径：[`kernel/fork.c`](https://elixir.bootlin.com/linux/v2.6.24/source/kernel/fork.c)（Linux v2.6.24，已做教学去噪）

```c
/* kernel/fork.c (Linux v2.6.24 精简版) */
long do_fork(unsigned long clone_flags,
             unsigned long stack_start,
             struct pt_regs *regs,
             unsigned long stack_size,
             int __user *parent_tidptr,
             int __user *child_tidptr)
{
    struct task_struct *p;
    long nr;

    /* 1. 核心克隆：分配描述符、校验标志、按需复制或共享各子系统资源 */
    p = copy_process(clone_flags, stack_start, regs, stack_size,
                     child_tidptr, NULL);
    if (!IS_ERR(p)) {
        struct completion vfork;

        /* 2. 计算返回给父进程的局部 PID（兼顾 CLONE_NEWPID 命名空间） */
        nr = (clone_flags & CLONE_NEWPID) ?
            task_pid_nr_ns(p, current->nsproxy->pid_ns) :
            task_pid_vnr(p);

        if (clone_flags & CLONE_VFORK) {
            p->vfork_done = &vfork;
            init_completion(&vfork);
        }

        /* 3. 将新进程放入调度器就绪队列 */
        wake_up_new_task(p, clone_flags);

        /* 4. 若为 vfork，父进程在此睡眠，直到子进程 exec 或 exit */
        if (clone_flags & CLONE_VFORK)
            wait_for_completion(&vfork);
    } else {
        nr = PTR_ERR(p);
    }
    return nr;
}
```

而在 `copy_process()` 内部，内核按严格顺序完成以下几步关键动作：

1. **标志自洽性校验**：比如同时指定 `CLONE_NEWNS`（新建挂载命名空间）和 `CLONE_FS`（共享文件系统信息）会直接返回 `ERR_PTR(-EINVAL)`；指定 `CLONE_THREAD` 必须同时带 `CLONE_SIGHAND`，而带 `CLONE_SIGHAND` 又必须带 `CLONE_VM`。
2. **`dup_task_struct()`**：为子进程分配新的 `task_struct` 和 `union thread_union`（包含 `thread_info` 与 4 KiB / 8 KiB 内核栈），父子此时除了内核栈指针外几乎完全相同。
3. **资源限制与调度初始化**：检查 `RLIMIT_NPROC` 用户进程数上限，调用 `sched_fork()` 初始化调度实体（在 2.6.24 的 CFS 调度器下不再拆分时间片，并将状态临时置为 `TASK_RUNNING` 防止被其他路径误唤醒）。
4. **按 `CLONE_*` 分发 `copy_*` 函数族**：依次调用 `copy_semundo()`、`copy_files()`、`copy_fs()`、`copy_sighand()`、`copy_signal()`、`copy_mm()`、`copy_namespaces()`、`copy_thread()`。
5. **确立血缘与返回值魔法**：`copy_thread()` 把子进程内核栈中保存的返回值寄存器（x86 上是 `eax`）强行清零，并把恢复执行的指令指针指向 `ret_from_fork`——这就是**一次 `fork()` 调用、父进程返回子 PID 而子进程返回 0** 的底层真相。

#### 关键 `CLONE_*` 标志位速查表

| 标志位 | 置位时的内核行为 | 典型调用场景 |
| --- | --- | --- |
| `CLONE_VM` | 父子共享同一个 `mm_struct` 与页表（引用计数加 1） | `vfork()`、`pthread_create()`、`kernel_thread()` |
| `CLONE_FS` | 共享根目录、当前工作目录与 `umask`（`fs_struct`） | `pthread_create()` |
| `CLONE_FILES` | 共享打开文件描述符表（`files_struct`） | `pthread_create()` |
| `CLONE_SIGHAND` | 共享信号处理程序表（`sighand_struct`，要求 `CLONE_VM`） | `pthread_create()` |
| `CLONE_THREAD` | 加入父进程同一线程组，共享 `tgid` 与 `group_leader` | `pthread_create()` |
| `CLONE_VFORK` | 挂起父进程直至子进程释放 `mm`（`execve` 或 `exit`） | `vfork()` |
| `CLONE_NEWPID` | 创建新 PID 命名空间，新进程成为该空间的 `child_reaper` | 容器隔离（2.6.24 引入） |

---

### 切片 2：原地换血 `do_execve()` 与二进制格式多态层 `linux_binfmt`

Linux 不仅能执行 ELF 可执行文件，还能直接运行 `#!/bin/bash` 脚本，甚至通过 `binfmt_misc` 把 Java/Wine 程序交给解释器。这种扩展性来自 [`include/linux/binfmts.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/binfmts.h) 中的 `struct linux_binfmt` 与 [`fs/exec.c`](https://elixir.bootlin.com/linux/v2.6.24/source/fs/exec.c) 的 `do_execve()`：

```c
/* include/linux/binfmts.h (Linux v2.6.24) */
struct linux_binfmt {
    struct linux_binfmt *next;
    struct module *module;
    int (*load_binary)(struct linux_binprm *, struct pt_regs *regs);
    int (*load_shlib)(struct file *);
    int (*core_dump)(long signr, struct pt_regs *regs, struct file *file);
    unsigned long min_coredump; /* 核心转储最小长度 */
};

/* fs/exec.c (Linux v2.6.24 精简版) */
int do_execve(char *filename,
              char __user *__user *argv,
              char __user *__user *envp,
              struct pt_regs *regs)
{
    struct linux_binprm *bprm;
    struct file *file;
    int retval;

    /* 1. 分配参数打包盒 bprm，打开目标可执行文件 */
    bprm = kzalloc(sizeof(*bprm), GFP_KERNEL);
    file = open_exec(filename);
    bprm->file = file;
    bprm->filename = filename;

    /* 2. 分配新的 mm_struct 并初始化临时用户栈 */
    retval = bprm_mm_init(bprm);

    /* 3. 处理 SUID/SGID 权限位，并读入文件前 128 字节（魔数）到 bprm->buf */
    retval = prepare_binprm(bprm);

    /* 4. 将命令行参数 argv 和环境变量 envp 拷贝到新栈页框中 */
    retval = copy_strings(bprm->envc, envp, bprm);
    retval = copy_strings(bprm->argc, argv, bprm);

    /* 5. 遍历全局 formats 链表，逐一调用各格式的 load_binary() 尝试认领 */
    retval = search_binary_handler(bprm, regs);
    return retval;
}
```

**ELF 加载的关键转折点（`load_elf_binary`）**：

1. **魔数认领**：检查 `bprm->buf` 前 4 字节是否为 `0x7f 'E' 'L' 'F'`（对应 `Elf32_Ehdr`/`Elf64_Ehdr` 头部中的 `e_ident`）。
2. **不归路（Point of No Return）**：调用 `flush_old_exec()` 彻底丢弃旧进程的地址空间（`exec_mmap()`）、重置信号处理器、关闭设置了 `FD_CLOEXEC` 的文件描述符。一旦跨过这一步，旧程序便不复存在。
3. **重塑内存布局与入口**：按 ELF 程序头表将代码段（`start_code`~`end_code`）、数据段（`start_data`~`end_data`）、BSS 段和堆（`start_brk`/`brk`）映射到新的 `mm_struct`；若为动态链接程序，还需映射动态链接器（如 `ld-linux.so`）。最后调用 `start_thread()` 修改内核栈里保存的用户态 `eip/rip` 与 `esp/rsp`——当系统调用返回用户态时，CPU 便直接从新程序入口开始执行！

---

### 切片 3：体面退场 `do_exit()` 与最终收尸 `release_task()`

源码路径：[`kernel/exit.c`](https://elixir.bootlin.com/linux/v2.6.24/source/kernel/exit.c)（Linux v2.6.24 精简版）

```c
/* kernel/exit.c (Linux v2.6.24 精简版) */
fastcall NORET_TYPE void do_exit(long code)
{
    struct task_struct *tsk = current;

    /* 1. 标记正在退出，防止其他内核路径继续操作该进程 */
    tsk->flags |= PF_EXITING;

    /* 2. 释放几乎所有重型子系统资源（引用计数减 1，归 0 则真正回收） */
    exit_mm(tsk);          /* 脱离并释放地址空间 mm_struct */
    exit_sem(tsk);         /* 撤销 System V 信号量调整 */
    __exit_files(tsk);     /* 关闭打开的文件描述符 */
    __exit_fs(tsk);        /* 释放根目录与当前工作目录引用 */
    exit_task_namespaces(tsk);

    /* 3. 记录退出码，供父进程 waitpid() 查阅 */
    tsk->exit_code = code;

    /* 4. 通知父进程、托孤子进程，并将 tsk->exit_state 置为 EXIT_ZOMBIE */
    exit_notify(tsk);

    /* 5. 将当前状态置为 TASK_DEAD 并调用调度器，永不再返回 */
    tsk->state = TASK_DEAD;
    schedule();
    BUG(); /* 正常情况下永远不会执行到这里 */
}
```

**两步走收尸与“托孤”机制**：

- **托孤（Reparenting）**：如果退出的进程自己还有活着的（或僵尸态的）子进程，`exit_notify()` 会把这些孤儿进程过继给同一线程组里的其他存活线程；若整个线程组都已退出，则过继给当前 PID 命名空间的 `child_reaper`（全局命名空间中即 PID 1 的 `init` 进程），确保孤儿将来死亡时有人调用 `waitpid()` 收尸。
- **彻底销毁**：父进程调用 `waitpid()` 后，内核进入 `release_task()`：递减用户的 `user_struct->processes` 计数、调用 `__unhash_process()` 把进程从 PID 哈希表与全局进程链表中摘除，最后调用 `put_task_struct()` 把引用计数减到 0，真正释放 `task_struct` 和 `thread_union`（内核栈）。

---

## 四、本机终端小观察（Zero-Setup Hands-on Peek）

本仓库已为你准备好一份零依赖的用户态观测程序 [`examples/ch02/fork_zombie_obs.c`](../../examples/ch02/fork_zombie_obs.c)。它会按顺序演示：
1. `fork()` 前后父子进程打印同一个全局变量 `g_shared_val` 的虚拟地址；
2. 子进程修改该变量触发写时复制（COW），观察父子进程“虚拟地址完全相同、物理值彻底隔离”的奇妙现象；
3. 子进程立刻 `_exit(0)`，父进程刻意暂停 50ms 再读取 `/proc/<child_pid>/status`，活捉 `State: Z (zombie)` 僵尸态；
4. 父进程调用 `waitpid()` 回收子进程后，再次读取 `/proc/<child_pid>/status`，验证僵尸骨架已彻底消失。

在仓库根目录执行编译与运行命令：

```bash
make -C examples bin/fork_zombie_obs && ./examples/bin/fork_zombie_obs
```

典型运行输出如下：

```text
=== 1. fork() 前父进程状态 ===
Parent PID=59725, &g_shared_val=0x4040a0, g_shared_val=100

=== 2. 子进程修改变量触发 COW ===
Child  PID=59727, PPID=59725, &g_shared_val=0x4040a0, g_shared_val=200

=== 3. 父进程侧观察：虚拟地址相同但值完全隔离 ===
Parent PID=59725, &g_shared_val=0x4040a0, g_shared_val=100 (未被子进程覆盖)

=== 4. 回收前观察短暂僵尸态 (State: Z) ===
  [waitpid 前] 读取 /proc/59727/status 关键字段:
    Name:	fork_zombie_obs
    State:	Z (zombie)
    Tgid:	59727
    Pid:	59727
    PPid:	59725

=== 5. waitpid() 回收僵尸进程后 ===
子进程退出码: 0
  [waitpid 后] 无法打开 /proc/59727/status（进程已被回收）
[PASS] fork() COW 与僵尸态生命周期观察完成！
```

**观察要点**：
- 父子进程的 `&g_shared_val` 都是 `0x4040a0`，但子进程改为 `200` 后父进程依然是 `100`——因为两张独立的页表把同一个虚拟地址映射到了两块不同的物理页框；
- 在 `waitpid()` 调用之前，`/proc/59727/status` 仍可读且显示 `State: Z (zombie)`，说明内核只留着 `task_struct` 供查询退出状态；`waitpid()` 之后该目录立刻消失。

> [!NOTE]
> 在现代 64 位 Linux（如 5.x/6.x 内核与新版本 glibc）上运行上述程序时，由于默认开启了 PIE/ASLR 地址随机化，每次运行打印出的 `&g_shared_val` 虚拟地址会随机变化（但同一次运行中父子进程的虚拟地址仍然完全一致）；底层 glibc 也可能通过 `clone`/`clone3` 系统调用实现 `fork()`，但写时复制与僵尸态回收的核心机制与 Linux 2.6 一脉相承。

---

## 五、双书伴读导航（Dual-Book Reading Guide）

- **主干必读（《深入 Linux 内核架构》）**：
  - **第 2 章 2.4 节“进程管理相关的系统调用”**：依次精读 **2.4.1 进程复制**（写时复制、`do_fork`、`copy_process`）、**2.4.2 内核线程**（惰性 TLB 与 `mm`/`active_mm` 区别）、**2.4.3 启动新程序**（`do_execve` 与 `linux_binfmt`）、**2.4.4 退出进程**。建议对照书中的**图 2-7**（`do_fork` 流程）、**图 2-8**（`copy_process` 流程）、**图 2-9**（`task_struct`/`thread_info`/内核栈布局）、**图 2-10**（`CLONE_*` 共享与复制语义）和**图 2-11**（`do_execve` 流程）。
  - **附录 E（E.2 内核中的数据结构）**：快速浏览 **E.2.2 头部** 中的 `Elf32_Ehdr`/`Elf64_Ehdr` 与程序头表结构，建立 `load_elf_binary` 解析文件的直观印象。
- **初读可略过**：
  - `2.4.1` 第 5 小节中 NPTL 线程库与 `CLONE_CHILD_SETTID` / `CLONE_CHILD_CLEARTID`、`sys_futex` 的细枝末节；
  - 各体系结构 `copy_thread()` 寄存器压栈布局；
  - 附录 E 中 E.2.4 符号表与 E.2.5 重定位项解析细节。
- **底层补漏（《深入理解 Linux 内核（第3版）》）**：
  - **第 3 章“创建进程”与“撤消进程”**：这里对 `copy_process()` 的 28 步清单、`do_group_exit()` / `do_exit()` 与 `release_task()` 的引用计数变化写得极其细密，是理解“僵尸态到底释放了什么、还留着什么”的最佳参考；
  - **第 20 章“可执行格式”与“exec 函数”**：详细拆解了 `load_binary` 的 24 个步骤以及动态链接器如何接管启动流程。

---

## 六、自测思考题（Checkpoints）

### 思考题 1：为什么 `fork()` 之后，调度器有时倾向于让子进程先于父进程运行？

<details>
<summary>💡 点击展开参考解析</summary>

在绝大多数 UNIX 场景（尤其是 Shell 执行命令）中，子进程在 `fork()` 返回后会立刻调用 `execve()` 丢弃原有地址空间。

如果让**父进程先运行**，父进程很可能修改自己的栈帧或堆数据，从而触发写时复制（COW），迫使内核为父进程拷贝一批新的物理页框；紧接着子进程运行并调用 `execve()`，把共享的旧页表全部清空——父进程刚才触发的那些 COW 拷贝就成了纯属多余的开销！相反，如果让**子进程先运行**，子进程直接 `execve()` 脱离了原物理页的共享关系，之后父进程再写入时，物理页的引用计数已降为 1，内核无需拷贝即可直接恢复可写权限。

</details>

### 思考题 2：如果一个服务器程序不断 `fork()` 子进程处理请求，却忘记调用 `waitpid()` 也没有忽略 `SIGCHLD`，系统最终会报什么错？僵尸进程占用的主要是内存还是其他资源？

<details>
<summary>💡 点击展开参考解析</summary>

僵尸进程在 `do_exit()` 中已经释放了绝大部分用户态内存（`mm_struct`）、打开文件（`files_struct`）和文件系统上下文，因此它占用的物理内存很小（仅剩 `task_struct` 和 4 KiB/8 KiB 内核栈）。

但真正致命的是 **PID 资源与进程数上限（`RLIMIT_NPROC` / `pid_max`）耗尽**！只要父进程不收尸，僵尸进程的 PID 就一直被占着，其 `user_struct->processes` 计数也不会递减。最终，当进程数达到上限时，新的 `fork()` 调用会持续失败并返回 `-EAGAIN`（`Resource temporarily unavailable`），整个系统甚至无法登录新 Shell。

</details>

### 思考题 3：在 `execve()` 中，为什么说 `flush_old_exec()` 是“不归路”？在此之前如果出错会怎样，在此之后如果出错又会怎样？

<details>
<summary>💡 点击展开参考解析</summary>

在调用 `flush_old_exec()` 之前（例如文件不存在、没有执行权限、魔数无法被任何 `linux_binfmt` 识别），旧进程的地址空间、代码段和寄存器上下文依然完好无损。此时 `do_execve()` 只需释放临时分配的 `linux_binprm` 和参数页框，然后把错误码（如 `-ENOENT`、`-EACCES`、`-ENOEXEC`）正常返回给原程序，原程序可以继续运行并处理错误。

一旦跨过 `flush_old_exec()`，旧进程的页表与内存映射已被彻底销毁，原程序的代码再也不存在于内存中了。如果后续映射新 ELF 段或加载动态链接器时发生致命错误，内核已经不可能“退回”到原程序，只能直接向当前进程发送 `SIGKILL` 将其杀死。

</details>

---

> 📚 **课程导航**：[上一课：02-1 进程的画像](./02-1-task-struct-and-namespaces.md) | [返回总目录](../../README.md) | [下一课：02-3 进程上下文切换](./02-3-context-switch-hardware.md)

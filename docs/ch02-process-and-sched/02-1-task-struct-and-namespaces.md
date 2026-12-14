> 📚 **课程导航**：[上一课：01-2 kobject 与引用计数](../ch01-overview/01-2-kobject-and-refcount.md) | [返回总目录](../../README.md) | [下一课：02-2 进程的诞生与消亡](./02-2-fork-exec-and-exit.md)

# 02-1 进程的画像：task_struct、线程本质与命名空间

> ⏱️ **预计阅读时间**：20~25 分钟  
> 🐧 **内核版本基准**：Linux 2.6.24（进程描述符、PID 与命名空间主干）+ Linux 2.6.11（x86 `thread_info` 与内核栈底层机制）  
> 🔑 **核心关键词**：`task_struct`、`thread_info`、`current`、轻量级进程（LWP）、`PID`/`TGID`/`PGID`/`SID`、`nsproxy`、`struct pid`、`struct upid`

---

## 一、核心矛盾与设计取舍（Why Before How）

教科书里常把“进程”定义为**资源分配的基本单位**，把“线程”定义为**CPU 调度的基本单位**。但当你第一次翻开 Linux 内核源码，却会惊讶地发现：内核里根本没有一个叫 `struct thread` 的调度对象，也找不到独立的“进程表”和“线程表”。不仅如此，你还会看到一套极其精巧的“栈底藏指针”黑科技，以及一套看似绕口的 `nsproxy` + `struct pid` + `struct upid` 映射体系。

这些反直觉设计的背后，藏着操作系统演进过程中的三个核心工程矛盾：

### 1. 为什么 Linux 不为“线程”单独设计一套内核结构体？

如果让你从零为操作系统加上多线程支持，通常会有两条最直觉的路线：

- **朴素方案 A（纯用户态线程，N:1 模型）**：内核完全不知道线程的存在，多线程调度全靠用户态库（早期的用户态线程库）在单个进程里做协程切换。**致命缺陷**：只要其中一个线程发起了阻塞系统调用（例如等待键盘或网络 I/O），内核就会把整个进程挂起，其余线程全部“陪葬”；更无法利用多核 CPU 并行计算。
- **朴素方案 B（内核双层模型，Process + Thread 分治）**：像 Windows 或 Solaris 那样，内核维护两套独立结构——笨重的 `Process` 对象管地址空间和句柄，轻量的 `Thread` 对象管寄存器和调度。**工程代价**：调度器、信号分发、等待队列、创建销毁路径都要处理两层对象之间的从属关系，代码分支与锁粒度显著膨胀。

**Linux 2.6 的架构取舍：万物皆“执行绪（Task）”**。  
Linux 干脆抹平了进程与线程在内核底层的概念边界，把一切可独立调度的执行流统一抽象为**轻量级进程（Lightweight Process，LWP）**，一律用同一个 `struct task_struct` 表示：

- 所谓**“普通进程”**，是拥有独立地址空间（`mm`）、独立文件表（`files`）和独立信号表（`sighand`）的 `task_struct`；
- 所谓**“线程”**，不过是调用 `clone()` 时通过标志位（如 `CLONE_VM | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD`）与创建者**共享同一组资源指针**的另一个 `task_struct`！

为了遵守 POSIX 1003.1c 标准（同一个多线程应用的所有线程对外必须呈现相同的 PID，且发给进程的信号能送达整个应用），Linux 引入了**线程组（Thread Group）**与 **`tgid`（Thread Group ID）** 字段：用户态调用 `getpid()` 时，内核返回的其实是 `tgid`（组长的内核 `pid`），而每个线程在内核内部依然保有各自唯一的 `pid`（即用户态常说的 TID）。这一招以极小的结构体代价，同时换来了统一的调度模型和完整的 POSIX 语义。

### 2. `task_struct` 与 `thread_info` 为何要拆开，并把后者压在内核栈底？

在内核代码中，`current`（获取当前正在 CPU 上运行的进程描述符指针）是使用频率最高的宏之一——几乎每个系统调用、缺页异常和调度决策都要用到它。

- **朴素方案 A（全局静态指针）**：定义一个全局变量 `struct task_struct *current`。但在多核（SMP）机器上，每个 CPU 同时运行不同进程，全局变量瞬间失效；若改成 `current[cpu_id]` 数组，每次访问都要先读取当前 CPU 编号再查表，开销不小。
- **朴素方案 B（Linux 2.4 的做法：整个 `task_struct` 放进内核栈底）**：把 `task_struct` 和 8 KiB 内核栈合并在同一块 8 KiB 连续内存中。但随着内核功能膨胀，`task_struct` 体积突破 1.7 KiB，直接挤占了本就捉襟见肘的内核栈空间；在启用 4 KiB 单页内核栈（`CONFIG_4KSTACKS`）的 x86 机器上，栈溢出风险极高，且 `task_struct` 无法交由 Slab 分配器独立缓存复用。

**Linux 2.6 的架构取舍：大小分离，栈底留“锚”**。  
Linux 2.6 将庞大的 `struct task_struct` 移出内核栈，交由 Slab 分配器动态分配；而在按 **8 KiB（2 页）或 4 KiB（1 页）物理地址严格对齐**的内核栈最底端，只放一个极小的 **`struct thread_info`**（x86 32 位下仅约 52 字节），并且把指向 `task_struct` 的 `task` 指针放在偏移量为 `0` 的第一个字段。

由于栈从高地址向低地址增长，CPU 的栈顶指针寄存器 `%esp` 无论压栈多深，始终落在这块对齐内存区间内。因此，内核只需**把 `%esp` 的低 13 位（8 KiB 栈）或低 12 位（4 KiB 栈）清零**，就能在 **O(1) 时间、仅 3 条汇编指令**内无锁定位到 `thread_info`，再解引用偏移 0 即得 `current`——既保住了内核栈空间，又天然适配 SMP 多核架构！

### 3. 为什么需要 `nsproxy` 与双层 `struct pid` / `struct upid`？

传统 UNIX 假定主机名、挂载点、用户 ID、进程 PID 都是**全局唯一**的。但如果你想在一台物理机上安全地租出几十个隔离环境（即现代容器的前身），给每个租户完整的 `root` 视图和独立的 `PID 1`，传统方案只有启动几十个完整的虚拟机（如 KVM/VMware），每个虚拟机都要跑一份独立内核，内存与调度开销巨大。

**Linux 2.6.24 的架构取舍：轻量级命名空间视图（Namespaces）**。  
内核只保留一份，把原本散落各处的全局资源封装成独立的命名空间结构体，再通过 **`struct nsproxy`** 汇集指针挂在 `task_struct` 下：

- 对于**非层级**的简单属性（如 UTS 主机名），只需拷贝一份新结构体并切换指针即可彻底隔离；
- 对于**层级化**的 PID 命名空间（父命名空间必须能看见并管理子命名空间里的所有进程，而子命名空间绝不能窥探父命名空间），同一个进程在不同层级拥有**不同的局部 PID**。因此 Linux 2.6.24 不再只用单一整数表示进程身份，而是设计了 **`struct pid`（内核唯一身份）+ 变长数组 `struct upid numbers[]`（各层级的 `(nr, ns)` 视图）**，配合全局哈希表 `pid_hash`，一举奠定了后来 Docker/Kubernetes 容器隔离的内核基石。

---

## 二、全景可视化图解（Mermaid Visual Map）

### 图 1：`thread_union` 内核栈、`task_struct` 与资源/命名空间指针拓扑

```mermaid
flowchart LR
    subgraph STACK["union thread_union (8 KiB / 4 KiB 对齐内存)"]
        direction TB
        TOP["高地址: 内核栈顶 (向下增长)"]
        ESP["%esp 寄存器当前位置"]
        TI["低地址偏移 0: struct thread_info (约 52B)"]
        TOP --> ESP
        ESP -. "屏蔽低 13/12 位 O(1) 定位" .-> TI
    end

    subgraph TASK["Slab 分配区: 进程描述符"]
        TS["struct task_struct (进程/线程统一抽象)"]
    end

    subgraph RES["共享或独占的资源指针"]
        MM["struct mm_struct (虚拟地址空间)"]
        FS["struct fs_struct (根目录与工作目录)"]
        FILES["struct files_struct (打开文件描述符表)"]
        SIG["struct signal_struct / sighand_struct"]
    end

    subgraph NS["命名空间代理 (Linux 2.6.24)"]
        NSP["struct nsproxy (count 引用计数)"]
        UTS["struct uts_namespace (主机名/内核版本)"]
        IPC["struct ipc_namespace (System V IPC)"]
        MNT["struct mnt_namespace (挂载点视图)"]
        PIDNS["struct pid_namespace (层级 PID 空间)"]
        USERNS["struct user_namespace (每用户资源统计)"]
        NETNS["struct net (网络协议栈视图)"]
    end

    TI -- "thread_info.task (偏移 0)" --> TS
    TS -- "task_struct.stack" --> TI

    TS -- "mm / active_mm" --> MM
    TS -- "fs" --> FS
    TS -- "files" --> FILES
    TS -- "signal / sighand" --> SIG

    TS -- "nsproxy" --> NSP
    NSP --> UTS
    NSP --> IPC
    NSP --> MNT
    NSP --> PIDNS
    NSP --> USERNS
    NSP --> NETNS
```

> [!NOTE]
> 当两个执行流是**同一进程的线程**时，它们各自拥有独立的 `union thread_union` 内核栈与 `struct task_struct`，但它们的 `mm`、`fs`、`files`、`sighand`、`nsproxy` 指针指向完全相同的内存对象。

### 图 2：层级 PID 命名空间与 `struct pid` / `struct upid` 双向查找流

```mermaid
flowchart TD
    subgraph HIER["层级 PID 命名空间视图"]
        NS0["Level 0: init_pid_ns (全局根命名空间, child_reaper = init)"]
        NS1["Level 1: 容器 pid_ns (parent 指向 init_pid_ns, child_reaper = 容器 PID 1)"]
        NS0 --> NS1
    end

    subgraph KERNEL_ID["进程 P 在内核中的 PID 数据结构"]
        TS_P["task_struct (进程 P)"]
        LINK["pids[PIDTYPE_PID]: struct pid_link"]
        PID_OBJ["struct pid (count, level = 1, tasks[PIDTYPE_MAX])"]
        U0["numbers[0]: struct upid (nr = 402, ns = init_pid_ns)"]
        U1["numbers[1]: struct upid (nr = 1, ns = 容器 pid_ns)"]

        TS_P --> LINK
        LINK -- "link.pid" --> PID_OBJ
        PID_OBJ -- "tasks[PIDTYPE_PID] 反向链表" --> LINK
        PID_OBJ --> U0
        PID_OBJ --> U1
    end

    subgraph LOOKUP["双向查找路径"]
        HASH["全局哈希表 pid_hash (键: nr + ns 指针)"]
        FWD["正向: task_pid_nr_ns(tsk, ns) 查 numbers[ns.level].nr"]
        REV["反向: find_task_by_pid_type_ns(type, nr, ns) 经 pid_hash 得 upid 再取 pid 与 tasks"]
    end

    U0 -- "pid_chain 挂入" --> HASH
    U1 -- "pid_chain 挂入" --> HASH
    U0 -. "属于" .-> NS0
    U1 -. "属于" .-> NS1
    PID_OBJ -.-> FWD
    HASH -.-> REV
```

---

## 三、核心数据结构与源码切片精讲（Curated Code Tour）

### 切片 1：`struct task_struct` 的核心骨架与状态机

源码路径：[`include/linux/sched.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/sched.h)（Linux `v2.6.24` 精简核心片段）

```c
/* include/linux/sched.h (v2.6.24) */
struct task_struct {
    volatile long state;            /* -1 不可运行, 0 可运行, >0 停止 */
    void *stack;                    /* 指向本进程的 thread_info 与内核栈底 */
    atomic_t usage;                 /* 结构体引用计数 */
    unsigned int flags;             /* 每进程标志 (如 PF_EXITING, PF_KTHREAD) */

    int prio, static_prio, normal_prio;
    const struct sched_class *sched_class; /* 所属调度器类 (CFS / RT) */
    struct sched_entity se;                /* CFS 调度实体 */

    struct list_head tasks;         /* 串入全局进程循环双向链表 (表头 init_task) */
    struct mm_struct *mm, *active_mm;      /* 用户态地址空间描述符 */

    /* 退出状态与身份标识 */
    long exit_state;                /* EXIT_ZOMBIE / EXIT_DEAD */
    int exit_code, exit_signal;
    pid_t pid;                      /* 全局唯一 PID (线程在内核中的独立 ID) */
    pid_t tgid;                     /* 全局线程组 ID (getpid() 返回值) */

    /* 进程家族树与线程组 */
    struct task_struct *real_parent;/* 真正创建它的父进程 (或接管它的 init) */
    struct task_struct *parent;     /* 当前父进程 (ptrace 调试时可能为调试器) */
    struct list_head children;      /* 子进程链表头 */
    struct list_head sibling;       /* 挂入父进程 children 链表的节点 */
    struct task_struct *group_leader; /* 线程组组长的 task_struct */

    struct pid_link pids[PIDTYPE_MAX]; /* 连接到 struct pid 的 PID/PGID/SID 散列链 */
    struct list_head thread_group;     /* 串起同一线程组内的所有线程 */

    /* 硬件上下文、文件系统、命名空间与信号 */
    struct thread_struct thread;    /* 特定于 CPU 的寄存器保存区 */
    struct fs_struct *fs;           /* 根目录与当前工作目录 */
    struct files_struct *files;     /* 打开文件描述符表 */
    struct nsproxy *nsproxy;        /* 命名空间代理 */
    struct signal_struct *signal;   /* 共享信号状态 (含全局 _pgrp、_session、rlim) */
    struct sighand_struct *sighand; /* 信号处理函数表 */
    char comm[TASK_COMM_LEN];       /* 可执行文件名 (最多 16 字节) */
};
```

#### 关键字段速查表

| 字段 | 所属维度 | 核心作用与设计细节 |
| --- | --- | --- |
| `state` / `exit_state` | 生命周期 | `state` 取值互斥：`TASK_RUNNING`（运行或就绪）、`TASK_INTERRUPTIBLE`（可被信号唤醒的浅睡眠）、`TASK_UNINTERRUPTIBLE`（不可被信号打断的深睡眠，如等待硬件 I/O，对应 `ps` 中的 `D` 状态）、`TASK_STOPPED`、`TASK_TRACED`；退出态 `EXIT_ZOMBIE` 与 `EXIT_DEAD` 存于 `exit_state` |
| `stack` | 内核栈锚点 | Linux 2.6.24 中已由 2.6.11 的 `struct thread_info *thread_info` 更名为 `void *stack`，指向该任务所属的 `union thread_union` 基址 |
| `pid` / `tgid` / `group_leader` | 线程组语义 | 单线程进程满足 `pid == tgid` 且 `group_leader == current`；多线程进程中，各线程 `pid` 互不相同，但共享组长的 `tgid` 与 `group_leader` 指针，并通过 `thread_group` 链表彼此串联 |
| `real_parent` / `parent` | 亲属与调试 | 正常情况下两者相等；当进程被 `gdb`（`ptrace`）附加调试时，`parent` 临时指向调试器以便接收跟踪信号，`real_parent` 则牢记亲生父亲，避免调试结束后“认贼作父” |
| `children` / `sibling` | 家族树拓扑 | 父进程通过 `children` 链表头索引所有子进程；每个子进程用 `sibling` 嵌入链表，且新子进程插在链表头部，保留了分支时间顺序 |
| `signal->rlim[]` | 资源限额 | 存放 `struct rlimit` 数组（含软限制 `rlim_cur` 与硬限制 `rlim_max`），约束如最大打开文件数 `RLIMIT_NOFILE`（默认 1024）、最大栈尺寸 `RLIMIT_STACK` 与每用户最大进程数 `RLIMIT_NPROC` |

> [!TIP]
> 内核修改进程状态时，通常不直接裸写 `p->state = ...`，而是调用 `set_task_state()` / `set_current_state()` 宏——它们内部嵌入了内存屏障，防止编译器或 CPU 乱序重排导致“先睡眠、后检查条件”的唤醒丢失 Bug。

---

### 切片 2：`struct thread_info`、`union thread_union` 与 `current` 宏

源码路径：[`include/asm-x86/thread_info_32.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/asm-x86/thread_info_32.h) 与 [`include/linux/sched.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/sched.h)（Linux `v2.6.24`）

```c
/* include/linux/sched.h (v2.6.24) */
union thread_union {
    struct thread_info thread_info;
    unsigned long stack[THREAD_SIZE / sizeof(long)]; /* 8KB=2048项, 4KB=1024项 */
};

/* include/asm-x86/thread_info_32.h (v2.6.24) */
struct thread_info {
    struct task_struct      *task;          /* 偏移 0: 指向主进程描述符 */
    struct exec_domain      *exec_domain;   /* 执行域 */
    unsigned long           flags;          /* 底层标志 (如 TIF_NEED_RESCHED 需调度) */
    unsigned long           status;         /* 线程同步标志 */
    __u32                   cpu;            /* 当前运行的 CPU 编号 */
    int                     preempt_count;  /* 抢占计数: 0=可抢占, >0=禁止抢占 */
    mm_segment_t            addr_limit;     /* 线程地址空间上限 */
    struct restart_block    restart_block;
    unsigned long           previous_esp;   /* 4K 栈中断切换时保存原栈指针 */
    __u8                    supervisor_stack[0];
};

/* O(1) 通过 %esp 屏蔽低位获取当前 thread_info 指针 */
static inline struct thread_info *current_thread_info(void)
{
    struct thread_info *ti;
    __asm__("andl %%esp,%0; " : "=r" (ti) : "0" (~(THREAD_SIZE - 1)));
    return ti;
}
```

#### 逐行拆解：`current` 宏背后的 3 条 x86 汇编指令

在 x86-32 架构下，`THREAD_SIZE` 默认为 `8192`（`2^13`，两页连续物理内存），开启 `CONFIG_4KSTACKS` 时为 `4096`（`2^12`，单页内存）。内核分配 `union thread_union` 时，严格保证起始地址是 `THREAD_SIZE` 的整数倍（低 13 位或低 12 位全为 0）。

当你在内核任何角落写下 `current->pid` 时，`current` 宏（`get_current()`，即 `current_thread_info()->task`）在 x86-32 上会直接展开为极其凌厉的 3 条指令（详见 ULK3 第 3 章“标识当前进程”）：

```asm
movl $0xffffe000, %ecx   ; 若为 4KB 内核栈则是 $0xfffff000
andl %esp, %ecx          ; 屏蔽栈指针 %esp 低 13 位，立刻得到 thread_info 基地址
movl (%ecx), %eax        ; 因为 task 字段偏移为 0，直接解引用即得 task_struct *
```

假设某进程的 `thread_union` 位于 `0x015fa000 ~ 0x015fc000`，当前内核栈压到了 `%esp = 0x015fa878`：执行 `0x015fa878 & 0xffffe000`，立刻算出 `0x015fa000`——这正是 `thread_info` 的首地址，也是 `thread_info.task` 的存放地址！无需全局锁、无需查表，多核 CPU 各自用自己的 `%esp` 计算，零冲突、零缓存行乒乓。

---

### 切片 3：`nsproxy` 与层级 PID（`struct pid` / `struct upid`）

源码路径：[`include/linux/nsproxy.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/nsproxy.h)、[`include/linux/pid.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/pid.h)、[`kernel/pid.c`](https://elixir.bootlin.com/linux/v2.6.24/source/kernel/pid.c)（Linux `v2.6.24`）

```c
/* include/linux/nsproxy.h (v2.6.24) */
struct nsproxy {
    atomic_t count;                     /* 共享此代理对象的进程数 */
    struct uts_namespace *uts_ns;       /* 主机名、域名与内核版本 */
    struct ipc_namespace *ipc_ns;       /* System V IPC 与 POSIX 消息队列 */
    struct mnt_namespace *mnt_ns;       /* 文件系统挂载树视图 */
    struct pid_namespace *pid_ns;       /* 进程 ID 命名空间 */
    struct user_namespace *user_ns;     /* 用户资源统计隔离 */
    struct net *net_ns;                 /* 网络设备、路由表与套接字视图 */
};

/* include/linux/pid.h (v2.6.24) */
enum pid_type {
    PIDTYPE_PID,                        /* 进程自身 ID */
    PIDTYPE_PGID,                       /* 进程组 ID (管道命令同属一组) */
    PIDTYPE_SID,                        /* 会话 ID (setsid 创建) */
    PIDTYPE_MAX                         /* 注意: 无 PIDTYPE_TGID! */
};

struct upid {
    int nr;                             /* 在该命名空间中看到的局部数字 ID */
    struct pid_namespace *ns;           /* 该数字 ID 所属的命名空间 */
    struct hlist_node pid_chain;        /* 挂入全局 pid_hash 哈希表的节点 */
};

struct pid {
    atomic_t count;                     /* 引用计数 */
    struct hlist_head tasks[PIDTYPE_MAX]; /* 反向链表: 所有共享此 ID 的任务 */
    int level;                          /* 所在命名空间深度 (全局根空间为 0) */
    struct upid numbers[1];             /* 变长数组: 存储 0..level 共 level+1 项 */
};

struct pid_link {
    struct hlist_node node;             /* 挂入 pid->tasks[type] 链表 */
    struct pid *pid;                    /* 指向对应的 struct pid 实例 */
};
```

再看内核如何用短短十几行代码，完成**按命名空间查询局部 PID**与**跨层级分配 PID**（[`kernel/pid.c`](https://elixir.bootlin.com/linux/v2.6.24/source/kernel/pid.c)）：

```c
/* kernel/pid.c (v2.6.24) */
pid_t pid_nr_ns(struct pid *pid, struct pid_namespace *ns)
{
    struct upid *upid;
    pid_t nr = 0;

    /* 只有当目标命名空间 ns 位于 pid 所属层级的祖先链上时才可见 */
    if (pid && ns->level <= pid->level) {
        upid = &pid->numbers[ns->level];
        if (upid->ns == ns)
            nr = upid->nr;
    }
    return nr;
}

/* 创建新进程时，从当前命名空间一路向上至全局根空间 (level 0) 逐层分配编号 */
struct pid *alloc_pid(struct pid_namespace *ns)
{
    struct pid *pid;
    int i, nr;
    struct pid_namespace *tmp;
    struct upid *upid;
    ...
    tmp = ns;
    for (i = ns->level; i >= 0; i--) {
        nr = alloc_pidmap(tmp);         /* 在每一层的位图中找一个空闲 PID */
        pid->numbers[i].nr = nr;
        pid->numbers[i].ns = tmp;
        tmp = tmp->parent;              /* 向上爬一层父命名空间 */
    }
    pid->level = ns->level;
    for (i = ns->level; i >= 0; i--) {
        upid = &pid->numbers[i];
        hlist_add_head_rcu(&upid->pid_chain,
                           &pid_hash[pid_hashfn(upid->nr, upid->ns)]);
    }
    return pid;
}
```

#### 工程精妙之处剖析

1. **尾部柔性数组技巧**：`struct pid` 末尾声明的 `struct upid numbers[1]` 看似长度为 1，但内核在为深度为 `level` 的命名空间分配 `struct pid` 时，会从对应尺寸的 Slab 缓存多分配 `level * sizeof(struct upid)` 字节。这样，一个位于全局根命名空间（`level == 0`）的普通进程只占 1 项空间，几乎零额外开销；而位于 2 层嵌套容器中的进程则自然拥有 `numbers[0]`、`numbers[1]`、`numbers[2]` 三项局部编号。
2. **一表统管四类 ID 与双向索引**：为什么 `struct pid` 里需要 `tasks[PIDTYPE_MAX]` 链表？因为一个 `PGID` 或 `SID` 会被几十个进程共享——当你在终端按下 `Ctrl+C` 给整个前台进程组发 `SIGINT` 时，内核只需通过 `pid->tasks[PIDTYPE_PGID]` 一趟遍历，就能精准找到组内所有进程的 `task_struct`！
3. **默认全局零分支**：系统启动时初始化了全局静态对象 `init_nsproxy`（指向 `init_pid_ns`、`init_uts_ns`、`init_user_ns` 等）。即使你从未调用过 `clone(CLONE_NEW*)` 或 `unshare()`，每个进程也都挂在 `init_nsproxy` 上，内核代码无需写满屏的 `#ifdef` 分支即可统一运转。

---

## 四、本机终端小观察（Zero-Setup Hands-on Peek）

不需要编译任何内核模块，直接用只读命令窥探 `/proc`，就能亲眼验证本课讲的 `PID`、`TGID`、多线程本质与命名空间视图。

### 实验 1：观察单线程进程中 `Pid == Tgid`

在终端执行：

```bash
grep -E '^(Name|State|Tgid|Pid|PPid|Threads):' /proc/self/status
```

代表性输出：

```text
Name:   grep
State:  R (running)
Tgid:   60304
Pid:    60304
PPid:   51544
Threads:        1
```

可以看到，单线程进程 `grep` 只有一个执行绪（`Threads: 1`），它的内核 `Pid` 与线程组 `Tgid` 完全相等，且状态为 `R (running)`（即内核里的 `TASK_RUNNING`）。

### 实验 2：窥探多线程进程——验证“线程就是共享 `Tgid` 的独立 `task_struct`”

使用下面这条安全的只读命令，随机找出本机一个多线程进程，列出其 `/proc/<pid>/task/` 目录下的所有内核执行绪，并比对它们的 `Tgid` 与 `Pid`：

```bash
P=$(awk '/^Threads:/ && $2 > 1 { split(FILENAME, a, "/"); print a[3]; exit }' /proc/[0-9]*/status 2>/dev/null)
echo "Picked multi-threaded process PID=$P"
ls /proc/$P/task/
for tid in $(ls /proc/$P/task/ | head -n 4); do
    echo "--- /proc/$P/task/$tid/status ---"
    grep -E '^(Name|Tgid|Pid|Threads):' /proc/$P/task/$tid/status
done
```

代表性输出：

```text
Picked multi-threaded process PID=1842
1842  1845  1846  1847
--- /proc/1842/task/1842/status ---
Name:   systemd-journal
Tgid:   1842
Pid:    1842
Threads:        4
--- /proc/1842/task/1845/status ---
Name:   worker-1
Tgid:   1842
Pid:    1845
Threads:        4
```

真相一目了然：`/proc/1842/task/` 下的每一个目录，都对应内核中一个独立的 `struct task_struct`。主线程（组长）的 `Pid == Tgid == 1842`，而工作线程的 `Pid` 是 `1845`（内核唯一标识），但它的 `Tgid` 依然是 `1842`——这就是 `getpid()` 在所有线程中返回相同值、而调度器却能独立调度每个线程的底层证据。

### 实验 3：查看当前进程的命名空间视图

```bash
ls -l /proc/self/ns/
```

代表性输出：

```text
lrwxrwxrwx 1 user user 0 Dec 14 22:30 ipc -> ipc:[4026531839]
lrwxrwxrwx 1 user user 0 Dec 14 22:30 mnt -> mnt:[4026531841]
lrwxrwxrwx 1 user user 0 Dec 14 22:30 net -> net:[4026531840]
lrwxrwxrwx 1 user user 0 Dec 14 22:30 pid -> pid:[4026531836]
lrwxrwxrwx 1 user user 0 Dec 14 22:30 user -> user:[4026531837]
lrwxrwxrwx 1 user user 0 Dec 14 22:30 uts -> uts:[4026531838]
```

> [!NOTE]
> 在现代 64 位 Linux 内核上，`/proc/<pid>/ns/` 符号链接（将 `nsproxy` 中的各命名空间对象暴露给用户态）、`/proc/<pid>/status` 中的 `NSpid`/`NStgid` 字段以及新增的 `cgroup`/`time` 命名空间，都是在 Linux 2.6.24 之后陆续完善的；但 `task_struct -> nsproxy -> 各子系统命名空间` 与 `PID`/`TGID` 线程组的核心拓扑与 Linux 2.6.24 一脉相承。

---

## 五、双书伴读导航（Dual-Book Reading Guide）

- **主干必读（《深入 Linux 内核架构》）**：
  - **第 2 章 `2.1 进程优先级` ~ `2.2 进程生命周期`**：建立抢占式多任务与进程状态机的直觉，重点看 **图 2-2（进程状态之间的转换）**。
  - **第 2 章 `2.3 进程表示`、`2.3.1 进程类型`、`2.3.2 命名空间`、`2.3.3 进程 ID 号`、`2.3.4 进程关系`**：本章核心干货！务必精读 **图 2-3（层次命名空间）**、**图 2-4（进程与 `nsproxy` 联系）** 与 **图 2-5（`struct pid`/`struct upid`/`pid_hash` 拓扑）**，搞懂 `pid_nr_ns()` 与 `alloc_pid()` 的层级遍历逻辑。
- **初读可略过**：
  - `2.3` 中 `task_struct` 涉及安全模块（`security`）、日志文件系统（`journal_info`）与审计的边缘字段；
  - `2.3.2` 中 `user_namespace` 的 `uidhash_table` 与 `user_struct` 资源统计细节；
  - `2.3.3` 第 3 小节中 `alloc_pidmap()` 的位图页管理与黄金分割乘法散列细节。
- **底层补漏（《深入理解 Linux 内核（第 3 版）》）**：
  - **第 3 章《进程》** 的 **“进程、轻量级进程和线程”**、**“进程描述符”**、**“进程状态”**、**“标识一个进程”**、**“进程描述符处理”**、**“标识当前进程”**（强烈建议精读 **图 3-2** 与 `current` 宏的 3 条 x86 汇编指令，PLKA 在此处一笔带过，ULK3 讲得最为透彻）、**“进程链表”** 与 **“进程间的关系”**（表 3-3、表 3-4）。

---

## 六、自测思考题（Checkpoints）

### 思考题 1
翻看 `include/linux/pid.h` 时，你会发现 `enum pid_type` 只定义了 `PIDTYPE_PID`、`PIDTYPE_PGID`、`PIDTYPE_SID` 三种类型，为什么唯独没有 `PIDTYPE_TGID`？在多线程进程中，内核是如何根据某个子线程的 `task_struct` 获取其所在命名空间里的 `TGID` 的？

<details>
<summary>💡 点击展开参考解析</summary>

1. **为什么不需要 `PIDTYPE_TGID`**：按照 POSIX 与 Linux 线程组的定义，一个线程组的 `TGID` 本质上就是**线程组组长（`group_leader`）的 `PID`**，它并不需要独立分配新的数字编号，也不需要单独维护一条 `TGID` 哈希链表（同一线程组内的所有线程已经通过 `task_struct->thread_group` 双向链表彼此相连）。
2. **如何获取子线程的命名空间局部 `TGID`**：内核辅助函数 `task_tgid(task)` 直接返回 `task->group_leader->pids[PIDTYPE_PID].pid`，然后再把得到的 `struct pid *` 交给 `pid_nr_ns(pid, ns)` 查出对应命名空间的局部编号。这种复用设计避免了 `struct pid->tasks[]` 数组平白多出一项槽位，节省了每个 `struct pid` 的内存开销。

</details>

### 思考题 2
在 Linux 2.6 的 x86-32 架构中，`union thread_union` 为什么必须按 8 KiB（或 4 KiB）物理地址严格对齐？如果某个内核函数递归过深或在栈上定义了超大局部数组导致内核栈溢出，最先被覆写破坏的数据是什么？由此反推，为什么说“Linux 2.6 把 `task_struct` 移出内核栈，只在栈底保留 `thread_info`”是一次关键演进？

<details>
<summary>💡 点击展开参考解析</summary>

1. **为什么必须按 `THREAD_SIZE` 对齐**：只有当块起始地址的低 13 位（8 KiB）或低 12 位（4 KiB）全为 0 时，`%esp & ~(THREAD_SIZE - 1)` 这种单条位与指令才能精确还原出栈底 `thread_info` 的首地址；否则就必须记录栈底基址，失去 O(1) 无锁定位 `current` 的优势。
2. **栈溢出的直接后果**：x86 栈从高地址向低地址增长，一旦溢出边界，最先被冲毁的就是紧贴低地址端的 `struct thread_info`（包括偏移 0 处的 `task` 指针、`preempt_count` 和 `flags`），随后内核一旦执行 `current` 就会解引用野指针导致 Kernel Panic。
3. **2.4 → 2.6 拆分演进的意义**：在 Linux 2.4 中整个 `task_struct` 都在栈底，结构体越膨大，留给内核调用栈的空间就越少，且无法支持 4 KiB 单页栈（在内存碎片化严重时，分配 2 个连续物理页比分配 1 页困难得多）。拆分后，栈底只留约 52 字节的 `thread_info`，既释放了超过 1.6 KiB 的宝贵栈空间、使 4 KiB 栈成为可能，又让 `task_struct` 可以由 Slab 分配器独立高效缓存。

</details>

### 思考题 3
在 `kernel/pid.c` 的 `pid_nr_ns(struct pid *pid, struct pid_namespace *ns)` 函数中，内核写了两个判断条件：先判断 `ns->level <= pid->level`，接着取 `upid = &pid->numbers[ns->level]`，还要再判断 `upid->ns == ns`。既然层级已经满足 `ns->level <= pid->level`，为什么还必须多此一举检查 `upid->ns == ns`？

<details>
<summary>💡 点击展开参考解析</summary>

因为 PID 命名空间是一棵**树**，而不是一条单链！假设根命名空间（`level 0`）下同时衍生出两个平行的容器：`容器 A`（`level 1`）和 `容器 B`（`level 1`），`容器 A` 里又嵌套了一个 `子容器 A1`（`level 2`）。

如果 `容器 B`（`ns->level == 1`）试图查询 `子容器 A1` 中某进程（`pid->level == 2`）的 PID：
- `ns->level <= pid->level`（`1 <= 2`）是**成立**的！
- 但 `pid->numbers[1].ns` 指向的是 `容器 A`，而不是 `容器 B`！

如果没有 `if (upid->ns == ns)` 这一道校验，`容器 B` 就会错误地读到 `容器 A` 里的局部 PID，直接击穿不同容器之间的隔离边界！加上 `upid->ns == ns` 后，函数返回 `0`（表示不可见），从而严密保证：**只有处于同一条祖先链上的父命名空间，才能看见子命名空间里的进程**。

</details>

---

> 📚 **课程导航**：[上一课：01-2 kobject 与引用计数](../ch01-overview/01-2-kobject-and-refcount.md) | [返回总目录](../../README.md) | [下一课：02-2 进程的诞生与消亡](./02-2-fork-exec-and-exit.md)

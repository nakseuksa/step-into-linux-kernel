> 📚 **课程导航**：[上一课：18-3 kswapd、直接回收与 Shrinker](../ch18-page-reclaim-and-swap/18-3-kswapd-and-direct-reclaim.md) | [返回总目录](../../README.md)

# 19-1 [🌟进阶选读] 内核黑匣子：Audit 子系统与系统调用追踪挂钩

> ⏱️ **预计阅读时间**：18 分钟 | 🐧 **内核版本基准**：`Linux 2.6.24`
> 🏷️ **核心关键词**：`Linux Audit`、`NETLINK_AUDIT`、`kauditd`、`audit_krule`、`audit_context`、`TIF_SYSCALL_AUDIT`、`loginuid`

---

## 一、核心矛盾与设计取舍（Why Before How）

设想你在一家金融或政务机构负责核心生产服务器的安全合规（例如需要通过 **CAPP / EAL4+** 安全评估认证）。审计部门提出了一条硬性要求：**必须精确记录“究竟是哪一位原始登录用户，在什么时间点，尝试打开 `/etc/shadow` 或修改系统配置”，即使攻击者通过 `su`/`sudo` 提权成了 `root`，也必须能沿着完整的审计线索（Audit Trail）追查到幕后真凶，且日志绝不能被用户态程序轻易篡改或冲刷掉。**

面对这个需求，初学者往往会想到两种最直接的“朴素方案”，但它们在生产环境中都会迅速崩塌：

1. **朴素方案 A：在内核关键路径里直接用 `printk` 狂打日志**
   - **环形缓冲区极易被冲刷**：`printk` 写入固定大小的内核环形缓冲区，一旦攻击者刻意触发大量内核警告，关键安全记录就会被静默覆盖，毫无防篡改保障。
   - **缺乏结构化与动态过滤**：`printk` 输出的是非结构化纯文本，管理员无法在不重启系统、不重编内核模块的前提下，动态下发诸如“仅监控 `auid=1000` 调用 `open()` 失败”的精细规则。
   - **缺乏背压与抗洪流保护**：若高频事件瞬间爆发，`printk` 既没有按速率限流，也没有面向专用守护进程的可靠投递通道。
2. **朴素方案 B：用 `ptrace`（如 `strace`）挂载到每个进程上拦截系统调用**
   - **性能灾难**：`ptrace` 在每次系统调用进入和退出时都会暂停被追踪进程，并触发两次上下文切换交由追踪进程处理，在生产服务器上开启全局 `ptrace` 会让系统吞吐量断崖式暴跌。
   - **视野割裂**：`ptrace` 面向单个进程调试，难以天然维护跨 `fork()`、跨 `su` 的不可变登录身份，也无法无缝承接内核内部安全模块（如 SELinux 访问向量缓存 AVC）发出的非系统调用审计事件。

**Linux 2.6 的架构取舍：轻量级审计框架（Lightweight Auditing Framework）**

为了兼顾**生产级低开销**、**规则动态热更新**与**不可抵赖的完整上下文**，Linux 2.6 将审计子系统打造成了一套“内核态采集过滤 + 用户态落盘管理”协同工作的黑匣子架构：

- **控制面与数据面解耦（`NETLINK_AUDIT` + `kauditd`）**：用户态通过 `auditctl` 经由 **Netlink 套接字**向内核动态增删过滤规则数据库（`audit_filter_list`）；内核态产生的结构化审计事件先暂存于 `audit_skb_queue` 队列，再由按需启动的内核线程 `kauditd` 异步推送给用户态守护进程 `auditd` 落盘，彻底规避了中断/原子上下文不能直接执行 Netlink 发送的限制。
- **两类事件分离与“零开销”快速路径**：审计框架将**非系统调用事件**（如 SELinux AVC 鉴权、内核配置变更）与**系统调用审计**解耦。系统调用发生频率极高，因此内核采用**延迟按需挂载**策略：通过进程线程标志位 `TIF_SYSCALL_AUDIT` 控制底层汇编入口 `entry_32.S`。平时未启用审计或规则判定为 `AUDIT_DISABLED` 时，进程既不分配 `audit_context`，也不置位该标志，系统调用走原汁原味的快速路径，几乎**零额外开销**。
- **单次调用上下文聚合（Context Aggregation）**：一次 `open()` 或 `socketcall()` 内部可能涉及多次路径解析、权限校验和辅助参数读取。内核不在中途零碎地疯狂发包，而是在进程的 `task_struct->audit_context` 中将系统调用号、参数、触碰到的文件系统对象（`names[]`）及各类辅助数据（`aux` 链表）全部收集齐，等到退出系统调用执行 `audit_syscall_exit()` 时一次性格式化上报。

---

## 二、全景可视化图解（Mermaid Visual Map）

### 图 1：Audit 子系统全景拓扑与核心数据结构关系

下面的架构图展示了内核态与用户态如何通过 `NETLINK_AUDIT` 闭环协作，以及进程审计上下文（`audit_context`）与 6 条全局规则过滤链（`audit_filter_list`）的指针拓扑：

```mermaid
flowchart LR
    subgraph US["用户空间 (User Space)"]
        CTL["auditctl (规则管理工具)"]
        DAEMON["auditd (审计守护进程)"]
        LOG["/var/log/audit/audit.log"]
        DAEMON --> LOG
    end

    subgraph NL["Netlink 通信层 (NETLINK_AUDIT)"]
        SOCK["audit_sock (内核 Netlink 套接字)"]
        RX["audit_receive() 规则与控制请求分发"]
        TX["kauditd_thread 内核线程异步回传"]
    end

    subgraph DB["内核规则数据库 (kernel/auditfilter.c)"]
        FLIST["audit_filter_list[6] (TASK/ENTRY/EXIT/WATCH/USER/TYPE)"]
        ENTRY["struct audit_entry (list + rcu)"]
        KRULE["struct audit_krule (action + mask + filterkey)"]
        FIELD["struct audit_field[] (type + op + val)"]
        FLIST --> ENTRY
        ENTRY --> KRULE
        KRULE --> FIELD
    end

    subgraph PROC["进程审计上下文 (kernel/auditsc.c)"]
        TSK["struct task_struct"]
        CTX["struct audit_context (state / loginuid / major / argv)"]
        NAMES["names[AUDIT_NAMES] (最多20个路径对象)"]
        AUX["aux 单链表 (IPC / SOCKETCALL / EXECVE)"]
        TSK -->|"audit_context 指针"| CTX
        CTX --> NAMES
        CTX --> AUX
    end

    subgraph QUEUE["事件缓冲队列 (kernel/audit.c)"]
        ABUF["struct audit_buffer (ctx + sk_buff)"]
        SKBQ["audit_skb_queue (受 backlog 与 rate 保护)"]
        ABUF --> SKBQ
    end

    CTL -->|"AUDIT_ADD_RULE 等"| SOCK
    SOCK --> RX
    RX -->|"audit_data_to_entry()"| FLIST
    CTX -->|"audit_log_exit()"| ABUF
    SKBQ -->|"wake_up(kauditd_wait)"| TX
    TX -->|"netlink_unicast()"| DAEMON
```

### 图 2：系统调用审计的零开销快速路径与慢速挂钩全流程

从 `fork()` 创建子进程继承 `loginuid` 开始，到 `entry_32.S` 检查 `TIF_SYSCALL_AUDIT` 标志位决定是否切入追踪路径，再到系统调用结束一次性冲刷事件，完整生命周期如下：

```mermaid
flowchart TD
    FORK["fork() -> copy_process()"] --> ALLOC["audit_alloc(tsk)"]
    ALLOC --> FTASK{"audit_filter_task() 结果"}
    FTASK -->|"AUDIT_DISABLED"| NOCTX["audit_context = NULL (不置位标志)"]
    FTASK -->|"需要审计"| SETCTX["分配 audit_context 并继承 loginuid"]
    SETCTX --> SETTIF["set_tsk_thread_flag(tsk, TIF_SYSCALL_AUDIT)"]

    NOCTX --> SYSCALL["用户态触发 int 0x80 / sysenter (entry_32.S)"]
    SETTIF --> SYSCALL

    SYSCALL --> CHECKTIF{"检查 thread_info->flags 是否含 TIF_SYSCALL_AUDIT"}
    CHECKTIF -->|"未置位 (零开销快速路径)"| FAST["直接跳转 sys_call_table[nr] 执行后返回"]
    CHECKTIF -->|"已置位 (慢速追踪路径)"| TRACE_IN["do_syscall_trace(regs, 0) -> audit_syscall_entry()"]

    TRACE_IN --> FENTRY["保存 arch/major/argv 并执行 audit_filter_syscall(ENTRY)"]
    FENTRY --> BODY["执行真正的系统调用内核函数 (如 sys_open / sys_socketcall)"]
    BODY --> HOOKS["标准内部挂钩收集细节 (如 audit_socketcall 挂入 context->aux)"]
    HOOKS --> TRACE_OUT["do_syscall_trace(regs, 1) -> audit_syscall_exit()"]
    TRACE_OUT --> LOGEXIT["audit_log_exit(): audit_log_start -> format -> end"]
    LOGEXIT --> WAKE["skb 挂入 audit_skb_queue 并唤醒 kauditd_thread"]
    WAKE --> CLEAN["释放 names[] 与 aux 链表，恢复嵌套 previous 上下文"]
```

---

## 三、核心数据结构与源码切片精讲（Curated Code Tour）

Linux 2.6.24 的审计子系统体量精炼，核心代码高度集中在 `kernel/` 目录下：`kernel/audit.c`（核心引擎与 Netlink 通信）、`kernel/auditsc.c`（系统调用审计）与 `kernel/auditfilter.c`（规则过滤引擎）。

### 切片 1：进程审计上下文与规则数据库表示

- **源码定位**：
  - [`kernel/auditsc.c`](https://elixir.bootlin.com/linux/v2.6.24/source/kernel/auditsc.c)（`struct audit_context`、`struct audit_names`、`struct audit_aux_data`）
  - [`kernel/audit.h`](https://elixir.bootlin.com/linux/v2.6.24/source/kernel/audit.h)（`struct audit_entry`、`struct audit_krule`、`struct audit_field`）
  - [`include/linux/audit.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/audit.h)（`AUDIT_FILTER_*` 过滤点宏定义）

```c
/* kernel/auditsc.c: 每个被审计进程独享的系统调用上下文（挂在 task_struct->audit_context） */
struct audit_context {
    int                   in_syscall;   /* 处于系统调用执行期间则为 1 */
    enum audit_state      state;        /* AUDIT_DISABLED / BUILD_CONTEXT / RECORD_CONTEXT */
    unsigned int          serial;       /* 审计事件全局唯一序列号 */
    struct timespec       ctime;        /* 进入系统调用的时间戳 */
    uid_t                 loginuid;     /* 登录 UID（不可随 su/sudo 改变的溯源身份） */
    int                   major;        /* 系统调用号 */
    unsigned long         argv[4];      /* 系统调用前 4 个原始参数 */
    int                   return_valid; /* 返回码是否有效（成功/失败） */
    long                  return_code;  /* 系统调用返回值 */
    int                   auditable;    /* 退出时是否必须写出审计日志 */
    int                   name_count;
    struct audit_names    names[AUDIT_NAMES]; /* 最多暂存 20 个关联的文件系统对象 */
    char                 *filterkey;    /* 命中的规则自定义标签（-k 参数） */
    struct audit_context *previous;     /* 支持嵌套系统调用的上下文栈指针 */
    struct audit_aux_data *aux;         /* 通用辅助数据单链表（如 IPC、socketcall） */
    struct audit_aux_data *aux_pids;    /* 记录信号接收者 PID 的辅助链表 */
    /* 进程快照字段，避免输出日志时再次加锁读取 task_struct */
    pid_t                 pid;
    uid_t                 uid, euid, suid, fsuid;
    gid_t                 gid, egid, sgid, fsgid;
    int                   arch;
};

/* kernel/audit.h: 内核态过滤规则三层封装（用户态 audit_rule_data 转换而来） */
struct audit_field {
    u32 type;                           /* 被检测字段，如 AUDIT_UID / AUDIT_PID */
    u32 val;                            /* 目标比较值 */
    u32 op;                             /* 比较运算符（等于、小于、不等、位掩码等） */
};

struct audit_krule {
    u32                 flags;
    u32                 listnr;         /* 所属过滤链编号（0~5） */
    u32                 action;         /* AUDIT_NEVER 或 AUDIT_ALWAYS */
    u32                 mask[AUDIT_BITMAP_SIZE]; /* 系统调用号位图 */
    u32                 field_count;
    char               *filterkey;
    struct audit_field *fields;         /* 条件元组数组 */
};

struct audit_entry {
    struct list_head    list;           /* 链入 audit_filter_list[listnr] */
    struct rcu_head     rcu;            /* 使用 RCU 保障无锁读取规则链 */
    struct audit_krule  rule;
};
```

#### 核心字段精解

| 结构体 / 字段 | 职责与设计意图 |
| :--- | :--- |
| `audit_context->state` | 记录当前审计级别：`AUDIT_DISABLED`（停止）、`AUDIT_BUILD_CONTEXT`（仅收集上下文待退出时再裁决）、`AUDIT_RECORD_CONTEXT`（确定退出时必须写日志）。 |
| `audit_context->loginuid` | 审计溯源的灵魂字段：由登录程序（如 `sshd`/`login` 的 PAM 模块）在会话建立时写入，后续 `fork()` 自动继承，即使用户 `sudo` 切换 `euid=0` 也不会被覆盖。 |
| `audit_context->aux` | 典型的内核**侵入式多态单链表**：`struct audit_aux_data` 仅含 `next` 与 `type`，被嵌入到 `audit_aux_data_ipcctl`、`audit_aux_data_socketcall` 等具体结构的首部，实现统一遍历与释放。 |
| `audit_entry->rcu` | 规则匹配发生在高频路径上，而规则增删极少发生；用 **RCU** 保护 6 条 `audit_filter_list[]` 链表，使读侧遍历完全免锁。 |
| `AUDIT_FILTER_*`（6 类） | 包括 `USER(0)`、`TASK(1)`、`ENTRY(2)`、`WATCH(3)`、`EXIT(4)`、`TYPE(5)`；同一链表按**首次匹配生效（First-Match）**原则处理，因此把 `AUDIT_NEVER` 放在前面即可临时屏蔽后续 `AUDIT_ALWAYS` 规则。 |

---

### 切片 2：Netlink 通信通道、规则下发与三段式事件上报

- **源码定位**：
  - [`kernel/audit.c`](https://elixir.bootlin.com/linux/v2.6.24/source/kernel/audit.c)（`audit_init`、`struct audit_buffer`、`audit_log_end`）
  - [`kernel/auditfilter.c`](https://elixir.bootlin.com/linux/v2.6.24/source/kernel/auditfilter.c)（`audit_receive_filter` 中的 `AUDIT_ADD_RULE` 分支）

```c
/* kernel/audit.c: 子系统初始化，创建专用的 NETLINK_AUDIT 内核套接字 */
static int __init audit_init(void)
{
    /* ... 省略数据结构初始化 ... */
    audit_sock = netlink_kernel_create(&init_net, NETLINK_AUDIT, 0,
                                       audit_receive, NULL, THIS_MODULE);
    /* 注意：kauditd 内核线程此时尚未启动，待用户态 auditd 发来首条消息才按需拉起 */
}

/* kernel/auditfilter.c: 收到用户态 auditctl 发来的添加规则请求 */
switch (type) {
case AUDIT_ADD:
case AUDIT_ADD_RULE:
    if (type == AUDIT_ADD)
        entry = audit_rule_to_entry(data);
    else
        entry = audit_data_to_entry(data, datasz); /* 用户态 audit_rule_data -> audit_entry */
    if (IS_ERR(entry))
        return PTR_ERR(entry);

    err = audit_add_rule(entry, &audit_filter_list[entry->rule.listnr]);
    /* 规则变更本身也是敏感安全事件，立即记录一条配置审计日志 */
    audit_log_rule_change(loginuid, sid, "add", &entry->rule, !err);
    break;
}

/* kernel/audit.c: 三段式记录的收尾 —— audit_log_start -> audit_log_format -> audit_log_end */
struct audit_buffer {
    struct list_head      list;
    struct sk_buff       *skb;      /* 已格式化好的 Netlink 消息缓冲区 */
    struct audit_context *ctx;      /* 关联的审计上下文，非系统调用事件可为 NULL */
    gfp_t                 gfp_mask;
};

void audit_log_end(struct audit_buffer *ab)
{
    /* ... 省略速率限制 audit_rate_check() 检查 ... */
    struct nlmsghdr *nlh = (struct nlmsghdr *)ab->skb->data;
    nlh->nlmsg_len = ab->skb->len - NLMSG_SPACE(0);
    /* 不在当前上下文直接发包，而是入队后唤醒 kauditd 异步发送 */
    skb_queue_tail(&audit_skb_queue, ab->skb);
    ab->skb = NULL;
    wake_up_interruptible(&kauditd_wait);
    audit_buffer_free(ab);
}
```

#### 逐步拆解

1. **按需拉起的 `kauditd`**：`audit_init()` 只建立 `audit_sock` 并注册回调 `audit_receive()`；如果机器上根本没有运行 `auditd`，内核连 `kauditd` 线程都不会创建。直到 `audit_receive_msg()` 经由 `audit_netlink_ok()` 鉴权通过并收到首个用户态控制消息时，才会启动 `kauditd_thread`。
2. **规则变更自审计**：每当 `auditctl` 通过 `AUDIT_ADD_RULE` 往 `audit_filter_list` 插入规则时，`audit_log_rule_change()` 会立刻把“谁在何时加/删了哪条规则”也记成审计事件，防止管理员或攻击者悄悄删规则抹除痕迹。
3. **三段式异步上报与防洪流保护**：
   - `audit_log_start()` 先检查积压队列长度（`audit_backlog_limit`）与发送速率（`audit_rate_limit`），超限时或休眠等待或触发限流告警，防止审计事件洪流引发 DoS；通过后从预分配缓存拿到 `audit_buffer`，调用 `audit_get_stamp()` 写入时间戳与全局递增序列号。
   - `audit_log_format()` 类似 `printk`，将格式化字段追加写入 `ab->skb`。
   - `audit_log_end()` 填好 Netlink 消息头长度，将 `skb` 塞入 `audit_skb_queue` 并唤醒 `kauditd_wait`。这样做极其关键——像 SELinux `avc_audit()` 经常在原子/中断上下文中以 `GFP_ATOMIC` 触发，绝不能在原路径调用可能睡眠的 Netlink 发送函数。

---

### 切片 3：系统调用审计挂钩与低开销切换

- **源码定位**：
  - [`kernel/auditsc.c`](https://elixir.bootlin.com/linux/v2.6.24/source/kernel/auditsc.c)（`audit_alloc`、`audit_syscall_entry`、`audit_socketcall`）
  - [`arch/x86/kernel/ptrace_32.c`](https://elixir.bootlin.com/linux/v2.6.24/source/arch/x86/kernel/ptrace_32.c)（`do_syscall_trace`）

```c
/* kernel/auditsc.c: 在 copy_process() 创建新进程时调用 */
int audit_alloc(struct task_struct *tsk)
{
    /* 先执行 AUDIT_FILTER_TASK 过滤器，若返回 AUDIT_DISABLED 则直接返回 0，不分配内存 */
    /* ... 省略 audit_filter_task() 与 audit_alloc_context() ... */
    context->loginuid = -1;
    if (current->audit_context)
        context->loginuid = current->audit_context->loginuid; /* 继承父进程登录身份 */

    tsk->audit_context = context;
    set_tsk_thread_flag(tsk, TIF_SYSCALL_AUDIT); /* 点亮底层汇编慢速路径开关 */
    return 0;
}

/* arch/x86/kernel/ptrace_32.c: 仅当 entry_32.S 检测到 TIF_SYSCALL_AUDIT 等标志时才进入 */
__attribute__((regparm(3)))
int do_syscall_trace(struct pt_regs *regs, int entryexit)
{
    /* entryexit == 0 表示系统调用入口 */
    if (unlikely(current->audit_context) && !entryexit)
        audit_syscall_entry(current, AUDIT_ARCH_I386, regs->orig_eax,
                            regs->ebx, regs->ecx, regs->edx, regs->esi);
    /* ... 省略 ptrace 调试处理 ... */
    /* entryexit == 1 表示系统调用出口 */
    if (unlikely(current->audit_context))
        audit_syscall_exit(current, AUDITSC_RESULT(regs->eax), regs->eax);
}

/* kernel/auditsc.c: 系统调用入口采集与过滤 */
void audit_syscall_entry(struct task_struct *tsk, int arch, int major,
                         unsigned long a1, unsigned long a2,
                         unsigned long a3, unsigned long a4)
{
    /* ... 省略嵌套调用检查与上下文指针获取 ... */
    context->arch    = arch;
    context->major   = major;
    context->argv[0] = a1; context->argv[1] = a2;
    context->argv[2] = a3; context->argv[3] = a4;

    state = context->state;
    /* 若内核未配置任何过滤规则，context->dummy 为非 0，直接跳过规则遍历！ */
    if (!context->dummy && (state == AUDIT_SETUP_CONTEXT || state == AUDIT_BUILD_CONTEXT))
        state = audit_filter_syscall(tsk, context, &audit_filter_list[AUDIT_FILTER_ENTRY]);
    if (likely(state == AUDIT_DISABLED))
        return;

    context->serial     = 0;
    context->ctime      = CURRENT_TIME;
    context->in_syscall = 1;
    context->auditable  = !!(state == AUDIT_RECORD_CONTEXT);
}

/* kernel/auditsc.c: 标准内部挂钩范例 —— sys_socketcall() 顺手追加辅助数据 */
int audit_socketcall(int nargs, unsigned long *args)
{
    struct audit_aux_data_socketcall *ax;
    struct audit_context *context = current->audit_context;

    if (likely(!context || context->dummy)) /* 快速逃生分支 */
        return 0;

    ax = kmalloc(sizeof(*ax) + nargs * sizeof(unsigned long), GFP_KERNEL);
    /* ... 填充 nargs 与 args ... */
    ax->d.type = AUDIT_SOCKETCALL;
    ax->d.next = context->aux;
    context->aux = (void *)ax;
    return 0;
}
```

#### 为什么这套挂钩机制如此精妙？

1. **汇编级快速逃生（`entry_32.S`）**：在 IA-32 架构下，用户态陷入系统调用后，汇编代码只需对 `thread_info->flags` 做一次位测试（`testl $_TIF_WORK_SYSCALL_ENTRY, TI_flags(%ebp)`）。只要 `TIF_SYSCALL_AUDIT`（以及 `TIF_SYSCALL_TRACE` 等）都为 `0`，CPU 甚至不会调用 `do_syscall_trace()`，直接查 `sys_call_table` 执行系统调用。
2. **双保险 `context->dummy`**：即使系统开启了审计基础设施，但管理员尚未加载任何实际规则，内核也会把 `context->dummy` 置位。于是 `audit_syscall_entry()` 与散布在内核各处的标准挂钩（如 `audit_socketcall()`）在入口第一行 `if (likely(!context || context->dummy))` 就能零分配、零锁开销地瞬间返回。
3. **退出时统一算总账**：系统调用执行完毕后，`do_syscall_trace(regs, 1)` 调用 `audit_syscall_exit()`，进而触发 `audit_log_exit()`，把 `arch`、`syscall`、`success`、`exit` 返回码、4 个参数、`items`（关联路径数）、`auid`（即 `loginuid`）以及 `uid/euid/suid/fsuid` 等十余项关键凭证打包成一条标准 `type=SYSCALL` 记录送入队列。

---

## 四、本机终端小观察（Zero-Setup Hands-on Peek）

不需要 `root` 权限、也无需安装 `auditd`，你可以在本机终端直接运行以下只读命令，亲眼观察内核为你当前 Shell 进程维护的不可变审计身份以及 `NETLINK_AUDIT` 套接字：

```bash
# 1. 查看当前进程的登录审计 UID（即 audit_context->loginuid / 日志中的 auid）
cat /proc/self/loginuid; echo ""

# 2. 查看当前进程的审计会话 ID（随登录会话建立并跨 fork 继承）
cat /proc/self/sessionid; echo ""

# 3. 查看内核 Netlink 套接字表（NETLINK_AUDIT 的协议号 Eth 为 9）
grep -i audit /proc/net/netlink 2>/dev/null || head -n 10 /proc/net/netlink
awk 'NR==1 || $2 == 9' /proc/net/netlink
```

**典型输出示例**：

```text
1000
2
sk               Eth Pid        Groups   Rmem     Wmem     Dump  Locks    Drops    Inode
0000000000000000 9   1072       00000000 0        0        0     2        0        4058
0000000000000000 9   1          00000000 0        0        0     2        0        18597
0000000000000000 9   0          00000000 0        0        0     2        0        26
```

**输出解读**：
- `/proc/self/loginuid` 显示为 `1000`（你的原始登录用户 UID）。如果你在本机执行 `sudo cat /proc/self/loginuid`，你会发现即使当前有效用户已经变成 `root`（`id -u` 返回 `0`），`loginuid` 依然顽强地保持为 **`1000`**！而如果是系统开机时由 `init`/内核直接拉起的后台守护进程，由于从未经过用户登录流程，它的 `loginuid` 会显示为 `4294967295`（无符号 32 位的 `-1`）。
- `/proc/net/netlink` 中第二列 `Eth` 代表 Netlink 协议族编号，其中 **`9` 正对应 `NETLINK_AUDIT`**（定义于 `include/linux/netlink.h`）。`Pid` 为 `0` 的那一行就是内核侧在 `audit_init()` 中创建的 `audit_sock`，而 `Pid` 为 `1` 或其他非零数字的行则是正在监听审计事件的用户态守护进程（如 `systemd` 或 `auditd`）。

> [!NOTE]
> 在现代 64 位 Linux 内核（5.x / 6.x）中，`/proc/net/netlink` 的第一列内核对象地址 `sk` 出于防信息泄露（KASLR）被统一脱敏显示为 `0000000000000000`；此外，`loginuid` 与 `sessionid` 在较新版本中已直接下沉到 `task_struct` 中（不再强制依赖 `audit_context` 存在），但其“登录时一次性写入、跨 `fork` 与 `su/sudo` 不可变”的核心安全语义与 Linux 2.6.24 一脉相承。

---

## 五、双书伴读导航（Dual-Book Reading Guide）

- **主干必读**：《深入 Linux 内核架构》第 19 章「审计」
  - **19.1 概述**（重点看图 19-1，理解生产环境下动态规则与低开销的两大约束，以及轻量级审计框架的定位）。
  - **19.2 审计规则**（结合 `auditctl -a exit,always -S open -F success=0 -F auid=1000` 示例，对照真实的 `type=SYSCALL` 日志字段）。
  - **19.3.1 数据结构**（重点看图 19-2，理清 `task_struct -> audit_context`、`audit_names`、`audit_aux_data` 与 `audit_filter_list` 的拓扑）。
  - **19.3.2 ~ 19.3.4 初始化、处理请求与记录事件**（重点看图 19-3 至图 19-6，掌握 `NETLINK_AUDIT`、`kauditd` 按需启动与三段式 `audit_log_start/format/end` 流程）。
  - **19.3.5 系统调用审计**（重点看图 19-7 至图 19-9，打通 `audit_alloc`、`TIF_SYSCALL_AUDIT`、`do_syscall_trace` 与标准挂钩 `audit_socketcall` 的完整闭环）。
- **初读可略过**：
  - `kernel/audit_tree.c` 中用于监控整个目录树的复杂数据结构与例程；
  - `audit_rule_to_entry()` / `audit_data_to_entry()` 中机械的字段拷贝与旧版 `struct audit_rule` 兼容代码；
  - `audit_buffer_alloc()` / `audit_buffer_free()` 内部的预分配缓存池实现，以及 19.3.5 第 3 节 SELinux `avc_audit()` 中针对不同对象类型的冗长 `switch` 分支。
- **底层补漏**：
  - 《深入理解 Linux 内核（第 3 版）》未单设 Audit 章节，但强烈建议回看该书**第 10 章「系统调用」**中关于 `entry.S` 系统调用分派、`_TIF_WORK_SYSCALL_ENTRY` 标志位检测与 `do_syscall_trace` 慢速路径切换的底层汇编剖析，与本章 `TIF_SYSCALL_AUDIT` 形成完美互证。

---

## 六、自测思考题（Checkpoints）

### 思考题 1：为什么 `audit_log_end()` 不直接把 `skb` 发给用户态 `auditd`，而必须引入 `audit_skb_queue` 队列和内核线程 `kauditd`？

<details>
<summary>💡 点击展开参考解析</summary>

核心原因是**执行上下文约束（原子上下文不可睡眠）**与**并发解耦**：

1. 许多审计事件（例如 SELinux 的 `avc_audit()` 或网络协议栈中的安全检查）是在**中断处理程序、软中断或持有自旋锁的原子上下文**中触发的，此时只能使用 `GFP_ATOMIC` 分配内存，绝对禁止睡眠。
2. 而通过 Netlink 套接字向用户空间发送消息（`netlink_unicast()`）及处理潜在的套接字缓冲区阻塞可能会涉及睡眠或复杂的网络协议栈路径。
3. 因此，`audit_log_end()` 只做极轻量的操作：填好 `nlmsg_len`，把格式化完毕的 `ab->skb` 尾插到 `audit_skb_queue` 中，再调用 `wake_up_interruptible(&kauditd_wait)` 唤醒独立的进程上下文内核线程 `kauditd_thread`，由后者从容完成向用户态 `auditd` 的 Netlink 投递。同时，如果系统未启用 `auditd`，`kauditd` 根本不会被启动，进一步节省资源。

</details>

### 思考题 2：攻击者登录普通账号（UID 1000）后利用 `sudo` 提权为 `root`（`euid=0`）并篡改了敏感文件，Audit 子系统如何避免被“提权马甲”迷惑？日常无规则时它又如何做到几乎零开销？

<details>
<summary>💡 点击展开参考解析</summary>

1. **识破提权马甲靠 `loginuid`（日志中的 `auid`）的跨进程继承**：用户通过登录程序认证时，内核在 `audit_context->loginuid` 中锁定原始登录 UID（如 `1000`）。此后无论该用户派生多少子进程（`fork()` -> `copy_process()` -> `audit_alloc()` 都会复制父进程的 `loginuid`），也无论中途通过 `su`/`sudo` 如何把 `uid`/`euid`/`fsuid` 切换成 `0`，`loginuid` 都保持为 `1000` 不变，从而在 `audit_log_exit()` 输出的日志中形成不可抵赖的完整审计线索（Audit Trail）。
2. **压低日常开销靠两级快速路径**：
   - **第一级（汇编入口级）**：在 `audit_alloc()` 阶段若全局禁用审计或 `AUDIT_FILTER_TASK` 判定为 `AUDIT_DISABLED`，内核根本不分配 `audit_context`，也不置位 `TIF_SYSCALL_AUDIT`。底层 `entry_32.S` 检测到标志位为 `0` 后直接跳过 `do_syscall_trace()`，实现系统调用零额外开销。
   - **第二级（C 挂钩级）**：即使分配了上下文，只要规则数据库为空，`context->dummy` 就会被置位；`audit_syscall_entry()` 以及 `audit_socketcall()` 等内核标准挂钩在入口第一行通过 `if (likely(!context || context->dummy))` 即可瞬间返回，避免无意义的规则遍历与动态内存分配。

</details>

### 思考题 3：在 `audit_log_start()` 中，内核为什么要同时设置 `audit_backlog_limit` 和 `audit_rate_limit`，并且对未携带 `__GFP_WAIT` 的审计分配放宽积压队列阈值？

<details>
<summary>💡 点击展开参考解析</summary>

1. **防御拒绝服务（DoS）与内存耗尽**：如果某条宽泛的审计规则被恶意程序或故障服务以每秒数十万次的频率触发，而用户态 `auditd` 写盘速度跟不上，无限制地分配 `audit_buffer` 和 `sk_buff` 会瞬间吃光内核内存导致系统崩溃。`audit_backlog_limit` 限制了内存中积压队列的最大长度，`audit_rate_limit` 限制了每秒发送事件速率，超限时要么让可睡眠的调用者等待超时重试，要么丢弃并上报“速率超限”告警，保护系统存活。
2. **区分紧急程度与可睡眠能力**：调用 `audit_log_start()` 时如果不带 `__GFP_WAIT`（例如 `GFP_ATOMIC`），意味着调用者正处于中断或持锁的原子上下文，**既不能休眠等待队列腾出空间，又往往承载着更紧急的安全事件（如安全模块拒绝访问）**。因此内核为这类无 `__GFP_WAIT` 的分配设置了更高的积压队列上限，尽量避免在队列轻度拥堵时就丢弃最关键的原子级安全告警。

</details>

---

> 📚 **课程导航**：[上一课：18-3 kswapd、直接回收与 Shrinker](../ch18-page-reclaim-and-swap/18-3-kswapd-and-direct-reclaim.md) | [返回总目录](../../README.md)

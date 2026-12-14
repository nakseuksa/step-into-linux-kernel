> 📚 **课程导航**：[上一课：05-2 睡眠锁与 RCU](./05-2-sleeping-locks-and-rcu.md) | [返回总目录](../../README.md) | [下一课：06-1 字符设备与设备号](../ch06-device-drivers/06-1-char-devices-and-devt.md)

# 05-3 用户态进程间通信（IPC）内核底座：管道、信号与 System V IPC

> **预计阅读时间**：25~30 分钟  
> **内核版本基准**：`Linux 2.6.24`（信号用户栈帧与 `pipefs` 底层细节对照 `Linux 2.6.11` x86 架构）  
> **核心关键词**：`ipc_ids`、`kern_ipc_perm`、`shmid_kernel`、`pipe_inode_info`、`pipe_buffer`、`sigpending`、`setup_frame`、`sys_sigreturn`

---

## 一、核心矛盾与设计取舍（Why Before How）

前面两课我们解决的是“**内核态多线程并发访问同一份内存**”的同步问题（自旋锁、互斥量、RCU）。但一旦回到用户态，情况截然相反：现代操作系统通过虚拟内存和独立页表，把每个用户进程都严格隔绝在各自的“地址空间孤岛”里。进程 A 即使拿到进程 B 某个变量的地址，直接解引用也只会访问到自己页表里的垃圾数据，或者直接触发 `SIGSEGV` 段错误。

如果让你从零设计一套**进程间通信（IPC, Inter-Process Communication）**机制，最朴素的直觉可能是：“既然进程都能读写磁盘文件，那就统一通过临时文件来传数据、发通知不就行了吗？”

这个“一刀切”的朴素方案在真实工程里会立刻撞上三堵高墙：

1. **延迟与开销无法接受**：哪怕只传递一个“请优雅退出”的 1 比特通知，或高频传输几百 MB 的图像帧，走磁盘文件都会引入文件系统路径解析、脏页刷盘、文件清理（进程崩溃还会留下垃圾临时文件）等沉重包袱。
2. **缺少内置的同步与流控语义**：两个进程同时读写一个普通文件，写进程覆盖了读进程还没看完的数据怎么办？读进程读到文件末尾时，怎么知道是“写进程暂时没写完”还是“写进程已经退出”？
3. **业务诉求的极端分化**：有的场景只需要**异步打断**（零载荷事件通知），有的场景需要**生产-消费字节流**（无需关心内存和锁），还有的场景需要在毫无血缘关系的进程间以**物理内存读写速度**零拷贝共享海量数据。

因此，Linux 2.6 内核没有试图用单一机制包打天下，而是巧妙复用了已有的 **VFS 文件模型**、**虚拟内存页表机制**和**中断返回路径**，打造出三套取舍迥异的 IPC 底座：

| IPC 底座 | 核心定位 | 内核复用的核心子系统 | 数据拷贝次数 | 通信范围与生命周期 |
| --- | --- | --- | --- | --- |
| **System V IPC**（信号量 / 消息队列 / 共享内存） | 跨无血缘进程的结构化通信、同步与大块数据共享 | `ipc_ids` + `kern_ipc_perm` 统一管理层；共享内存复用 VFS 伪文件与 `address_space` | 消息队列 2 次；**共享内存 0 次** | 任意具备权限的进程；**内核持久**（进程退出后仍存在，需显式删除） |
| **管道（Pipe）** | 单向字节流生产-消费通道 | `pipefs` 特殊文件系统 + VFS `file`/`inode` + 16 页环形缓冲区 | 2 次（写端用户态 → 内核页 → 读端用户态） | 具有共同祖先（`fork` 继承 fd）的进程；随两端关闭自动销毁 |
| **信号（Signal）** | 异步事件通知与软件中断 | `task_struct` 信号位图 + 返回用户态前夕篡改用户栈帧 + `sigreturn` 跳板 | 仅少量元数据（无大块数据载荷） | 任意有权限的目标进程或进程组；事件驱动、瞬间投递 |

---

## 二、全景可视化图解（Mermaid Visual Map）

### 2.1 System V IPC 统一底座与管道 VFS 复用拓扑

下面这张数据结构全景图把 **System V IPC 的“统一表头 + 类型强转”** 与 **管道的“VFS 伪文件 + 16 页环形缓冲区”** 并排展示出来，直观呈现内核如何避免重复造轮子：

```mermaid
flowchart LR
  subgraph S1["System V IPC 统一管理层 (ipc_namespace)"]
    NS["ipc_namespace.ids[3]"] --> IDS["struct ipc_ids (in_use, seq, ipcs_idr)"]
    IDS --> IDR["ipcs_idr (内部 ID -> 指针映射)"]
    IDR --> PERM["struct kern_ipc_perm (首字段: key, uid, mode)"]
    PERM -->|"强转为信号量集合"| SEM["struct sem_array (sem_base, sem_pending)"]
    PERM -->|"强转为消息队列"| MSG["struct msg_queue (q_messages, q_receivers)"]
    PERM -->|"强转为共享内存段"| SHM["struct shmid_kernel (shm_file)"]
    SHM --> SFILE["shm 特殊文件系统 struct file"]
    SFILE --> AS["struct address_space (页高速缓存物理页)"]
    AS -.->|"shmat() + 缺页映射同一物理页 (零拷贝)"| P1["进程 A 页表 + 进程 B 页表"]
  end

  subgraph S2["管道复用 VFS 模型 (pipefs)"]
    FD0["读端 fd[0] -> file (read_pipe_fops)"] --> INODE["pipefs 匿名 struct inode"]
    FD1["写端 fd[1] -> file (write_pipe_fops)"] --> INODE
    INODE -->|"i_pipe"| PINFO["struct pipe_inode_info (curbuf, nrbufs, wait)"]
    PINFO --> RING["bufs[16] (struct pipe_buffer 环形数组)"]
    RING --> PG["最多 16 个 struct page (64 KiB 缓冲页)"]
  end
```

### 2.2 信号传递的“硬件级魔术”：用户栈帧篡改与 `sigreturn` 跳板

与前两者不同，信号最令人拍案叫绝的地方在于：**内核不能直接在内核态执行用户注册的 `handler()` 函数**（那会让用户代码拥有 Ring 0 权限，彻底击穿安全隔离）。为了在返回用户态时“借壳”执行 `handler()`，执行完后再悄无声息回到被中断的原代码，内核设计了一套精妙的“**两次陷入、临时篡改用户栈**”流水线：

```mermaid
sequenceDiagram
  participant UserMain as 用户态正常代码流
  participant Kernel as 内核态 (entry.S / signal_32.c)
  participant UserHandler as 用户态信号 handler
  participant Vsyscall as vsyscall 跳板 (__kernel_sigreturn)

  UserMain->>Kernel: 1. 中断 / 异常 / 系统调用陷入内核 (硬件保存 pt_regs 到内核栈)
  Note over Kernel: 2. 准备返回用户态前，检查 TIF_SIGPENDING 置位
  Kernel->>Kernel: 3. do_signal() -> get_signal_to_deliver() 取出待决信号
  Kernel->>Kernel: 4. handle_signal() -> setup_frame() 构造 sigframe 压入用户栈
  Note over Kernel: 5. 原 pt_regs 备份到用户栈 sigframe.sc; 篡改内核栈 regs.eip=handler, regs.esp=frame
  Kernel->>UserHandler: 6. iret 返回用户态，CPU 自动跳入 handler(sig)
  UserHandler->>Vsyscall: 7. handler 执行完毕执行 ret，弹出栈顶 pretcode 跳入跳板
  Vsyscall->>Kernel: 8. 执行 movl $__NR_sigreturn, %eax; int $0x80 再次陷入内核
  Kernel->>Kernel: 9. sys_sigreturn() -> restore_sigcontext() 把 sigframe.sc 拷回内核栈 pt_regs
  Kernel->>UserMain: 10. iret 返回用户态，彻底恢复原指令流与寄存器现场
```

---

## 三、核心数据结构与源码切片精讲（Curated Code Tour）

### 3.1 切片一：System V IPC 的统一管理层与共享内存零拷贝

System V 的信号量、消息队列、共享内存语义相去甚远，但它们都需要解决三个共性问题：**全系统唯一标识（Key/ID）**、**类文件的权限检查（UID/GID/mode）**、以及**按命名空间隔离（Linux 2.6.19 起引入 `ipc_namespace`）**。

内核用 `ipc_ids` + `kern_ipc_perm` 抽离出了一层完全通用的管理底座：

- 源码路径：[ipc/util.h](https://elixir.bootlin.com/linux/v2.6.24/source/ipc/util.h) 与 [include/linux/ipc.h](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/ipc.h)（Linux `v2.6.24`）

```c
/* ipc/util.h - 每类 IPC 资源 (sem/msg/shm) 各持有一个 ipc_ids 实例 */
struct ipc_ids {
    int in_use;                     /* 当前已分配的 IPC 对象计数 */
    unsigned short seq;             /* 递增序号，防止陈旧用户态 ID 误命中新对象 */
    unsigned short seq_max;
    struct rw_semaphore rw_mutex;   /* 保护 IPC 对象表增删查改的读写信号量 */
    struct idr ipcs_idr;            /* 基数树: 内核内部 id -> kern_ipc_perm* */
};

/* include/linux/ipc.h - 所有 SysV IPC 对象的统一“基类表头” */
struct kern_ipc_perm {
    spinlock_t      lock;
    int             deleted;
    int             id;             /* 内核内部 ID */
    key_t           key;            /* 用户态传入的魔数 Key */
    uid_t           uid;            /* 所有者 UID / GID */
    gid_t           gid;
    uid_t           cuid;           /* 创建者 UID / GID */
    gid_t           cgid;
    mode_t          mode;           /* 类似文件的 9 位读写权限 (如 0666) */
    unsigned long   seq;            /* 分配时的序号快照 */
};

/* ipc/shm.c (简化) - 共享内存段描述符，首成员必须是 kern_ipc_perm */
struct shmid_kernel {
    struct kern_ipc_perm shm_perm;  /* 位于偏移 0，支持与 kern_ipc_perm 互转 */
    struct file         *shm_file;  /* 指向 shm/tmpfs 特殊文件系统的伪文件 */
    unsigned long        shm_nattach; /* 当前附加 (shmat) 的进程数 */
    unsigned long        shm_segsz;   /* 共享内存段字节数 */
    pid_t                shm_cprid;   /* 创建者 PID */
    pid_t                shm_lprid;   /* 最后操作者 PID */
};
```

#### 核心字段与设计精要

| 结构体 / 字段 | 职责与精巧之处 |
| --- | --- |
| `ipc_namespace->ids[3]` | 索引 `0/1/2` 分别指向信号量（`sem_ids`）、消息队列（`msg_ids`）、共享内存（`shm_ids`）三套 `ipc_ids` 实例。 |
| `seq * SEQ_MULTIPLIER + i` | 用户态拿到的 ID（如 `shmid`）并非裸内部索引 `i`，而是叠加了递增序号 `seq`。即使旧对象删除后索引 `i` 被复用了，老进程误传陈旧 ID 也会因 `seq` 不匹配而被安全拒绝。 |
| 首字段 `kern_ipc_perm` | `sem_array`、`msg_queue`、`shmid_kernel` 全部把 `kern_ipc_perm` 放在结构体偏移 `0` 处（C 语言“面向对象继承”技巧）。`ipcs_idr` 查找和 `ipcperms()` 权限校验因此只需写一份通用代码。 |
| `shmid_kernel->shm_file` | **共享内存零拷贝的真正秘密**！创建共享段时，内核在不可见的 `shm` 特殊文件系统中建一个匿名伪文件。 |

**共享内存是如何实现零拷贝的？**  
当你调用 `shmat()` 把一个共享内存段附加到进程地址空间时，内核**根本不会分配物理页，也不会修改页表**，而是直接复用内存管理子系统的 `do_mmap()`，在当前进程的 `mm_struct` 中挂上一块指向 `shm_file` 的 `vm_area_struct`（VMA）。等到进程 A 首次向这块虚拟地址写入数据时，触发**缺页异常**，内核调用 `shmem_nopage()`（2.6.24 演进为 `shmem_fault()`）从伙伴系统分配物理页并挂入 `shm_file->f_mapping`（`struct address_space`）的页高速缓存中，同时填好进程 A 的页表项；随后进程 B 访问同一共享段时，虽然虚拟地址可以完全不同，但缺页处理会直接从同一个 `address_space` 命中**完全相同的物理页框**并填入进程 B 的页表。此后两进程通过普通内存读写指令直接交互，**零系统调用、零内核拷贝**。

---

### 3.2 切片二：管道（Pipe）复用 VFS 与 16 页环形缓冲区

为什么我们在命令行里可以像读写普通文件一样对管道使用 `read()`、`write()` 甚至 `dup2()` 重定向？因为内核在启动时就偷偷挂载了一个用户看不见的特殊文件系统 **`pipefs`**。

每次调用 `pipe(fd)`，内核会在 `pipefs` 里创建一个匿名 `struct inode` 和两个 `struct file`（读端绑定 `read_pipe_fops`，写端绑定 `write_pipe_fops`），而真正的缓冲数据则挂在 `inode->i_pipe` 指向的 `pipe_inode_info` 里：

- 源码路径：[include/linux/pipe_fs_i.h](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/pipe_fs_i.h)（Linux `v2.6.24`）

```c
#define PIPE_BUFFERS (16)   /* Linux 2.6.11 起从 1 页扩容为 16 页 (64 KiB) */

struct pipe_buffer {
    struct page *page;                     /* 实际承载数据的物理页框 */
    unsigned int offset, len;              /* 页内有效数据的起始偏移与字节长度 */
    const struct pipe_buf_operations *ops; /* 页映射/释放方法表 (anon_pipe_buf_ops) */
    unsigned int flags;
};

struct pipe_inode_info {
    wait_queue_head_t wait;                /* 管道空(读阻塞)或满(写阻塞)时的等待队列 */
    unsigned int nrbufs, curbuf;           /* 非空缓冲区数量 & 当前首个待读槽位索引 */
    struct page *tmp_page;                 /* 单页高速缓存，避免频繁向伙伴系统申请/释放页 */
    unsigned int readers;                  /* 当前持有读端的引用计数/标志 */
    unsigned int writers;                  /* 当前持有写端的引用计数/标志 */
    unsigned int waiting_writers;          /* 正在 wait 队列睡眠的写者数 */
    struct pipe_buffer bufs[PIPE_BUFFERS]; /* 16 个槽位组成的环形缓冲区 */
};
```

#### 逐步拆解 16 页环形缓冲区的工作逻辑

1. **为什么 2.6.11 要从 1 页改成 16 页环形数组？**  
   早期内核管道只有 1 页（4 KiB），写进程刚写满 4 KiB 就被迫睡眠切换给读进程，大吞吐量管道（如 `tar | gzip`）会产生海量的上下文切换。拆成 16 个 `pipe_buffer` 后，总容量提升到 64 KiB，且采用**按需分配**（写入时才向伙伴系统要页，读空立刻释放），兼顾了高吞吐与低内存占用。
2. **双指针环形寻址**：
   - 读进程总是从 `bufs[curbuf]` 的 `offset` 处开始读取，读空一页后调用 `ops->release` 回收该页，然后 `curbuf = (curbuf + 1) & (PIPE_BUFFERS - 1)`，同时 `nrbufs--`。
   - 写进程优先尝试往最后一个正在使用的槽位 `(curbuf + nrbufs - 1) & 15` 追加；如果塞不下且 `nrbufs < 16`，就取下一个空槽位 `(curbuf + nrbufs) & 15`，优先复用缓存页 `tmp_page`（省去频繁调用伙伴系统），写完后 `nrbufs++`。
3. **两条经典的 POSIX 边界铁律**：
   - **读到 EOF（返回 `0`）**：只有当 `nrbufs == 0` **且** `writers == 0`（所有写端 fd 都已关闭）时，`pipe_read()` 才返回 `0`；只要还有写端活着，阻塞读就会在 `wait` 队列上安心睡眠。
   - **触发 `SIGPIPE`**：`pipe_write()` 发现 `readers == 0`（所有读端都已关闭）时，立刻向当前进程发送 `SIGPIPE` 信号并返回 `-EPIPE`（这就是你在终端里看到 `Broken pipe` 的内核源头）。

---

### 3.3 切片三：信号待决队列与用户栈帧篡改（`setup_frame` + `sigreturn`）

每个进程的 `task_struct` 中都维护着两套关键信号字段：`blocked`（64 位掩码，表示当前被屏蔽的信号）和 `pending`（待决信号集合，包含一个 64 位快查位图 `sigset_t signal` 与一个承载详细信息的链表 `struct list_head list`），以及指向信号处理表的 `sighand`（内含 `struct k_sigaction action[64]`）。

- 源码路径：[include/linux/signal.h](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/signal.h) 与 [arch/x86/kernel/signal_32.c](https://elixir.bootlin.com/linux/v2.6.24/source/arch/x86/kernel/signal_32.c)（Linux `v2.6.24`；在 `v2.6.11` 中位于 `arch/i386/kernel/signal.c`）

```c
/* include/linux/signal.h - 待决信号头结构 */
struct sigpending {
    struct list_head list;  /* 挂接 struct sigqueue 节点 (含 siginfo_t) */
    sigset_t signal;        /* 64 位位图: 每一位对应一个待决信号编号 */
};

/* arch/x86/kernel/signal_32.c - 压入用户栈的信号栈帧布局 */
struct sigframe {
    char __user *pretcode;       /* 栈顶返回地址 -> 指向 __kernel_sigreturn */
    int sig;                     /* 传给 handler(int sig) 的参数 */
    struct sigcontext sc;        /* 保存被中断时的原用户态寄存器现场 + 旧掩码 */
    struct _fpstate fpstate;     /* 浮点 / SSE 寄存器现场 */
    unsigned long extramask[_NSIG_WORDS - 1];
    char retcode[8];             /* 调试器识别信号栈帧用的特征签名 */
};

/* arch/x86/kernel/signal_32.c (精简核心逻辑) - 篡改用户栈与内核 pt_regs */
static int setup_frame(int sig, struct k_sigaction *ka,
                       sigset_t *set, struct pt_regs *regs)
{
    struct sigframe __user *frame = get_sigframe(ka, regs, sizeof(*frame));

    /* 1. 把信号编号 sig 和原用户态寄存器现场 (regs) 备份到用户栈 frame 中 */
    err |= __put_user(sig, &frame->sig);
    err |= setup_sigcontext(&frame->sc, &frame->fpstate, regs, set->sig[0]);

    /* 2. 把返回地址 pretcode 设为 vsyscall 页中的 __kernel_sigreturn 跳板 */
    restorer = VDSO32_SYMBOL(current->mm->context.vdso, sigreturn);
    err |= __put_user(restorer, &frame->pretcode);

    /* 3. 偷天换日: 修改内核栈上的 pt_regs，使 iret 后跳去执行 handler */
    regs->esp = (unsigned long)frame;
    regs->eip = (unsigned long)ka->sa.sa_handler;
    regs->eax = (unsigned long)sig;
    regs->xcs = __USER_CS;
    regs->xss = __USER_DS;
    return 0;
}
```

当用户自定义的 `handler(sig)` 执行完毕，遇到函数末尾的 `ret` 指令时，CPU 会从用户栈顶弹出 `frame->pretcode`，于是执行流自动跳进内核预先映射到每个进程地址空间（`vsyscall` / `vdso` 页）中的 3 条胶水汇编指令：

```asm
__kernel_sigreturn:
    popl %eax                  /* 丢弃栈上的参数 sig */
    movl $__NR_sigreturn, %eax /* 系统调用号 119 (sys_sigreturn) */
    int $0x80                  /* 再次陷入内核，恢复原现场 */
```

#### 为什么必须这么折腾？（四步看透本质）

1. **发信号只“记账”，不立刻执行**：`kill()` / `tkill()` 走到 `send_signal()` 时，仅仅是把目标信号挂入目标进程的 `pending` 位图与链表，置位 `TIF_SIGPENDING`，必要时唤醒目标进程。
2. **返回用户态前夕才拦截**：无论目标进程是因为时钟中断、系统调用还是缺页异常进入内核，只要它在 `entry.S` 准备切回用户态前发现 `TIF_SIGPENDING` 被置位，就会先调用 `do_signal()`。
3. **为什么要把原现场存到用户栈？**  
   因为每次从内核态返回用户态时，当前进程的**内核栈会被彻底清空**！而且用户在 `handler()` 里还可能继续调用 `write()`、`printf()` 等系统调用，甚至嵌套触发另一个信号。把原 `pt_regs` 压进用户栈的 `sigframe.sc`，既不污染内核栈，又天然支持信号嵌套。
4. **悄无声息的恢复**：`sys_sigreturn()` 根据当前 `regs->esp` 反推出 `sigframe` 地址，调用 `restore_sigcontext()` 把 `frame->sc` 里的原寄存器值原封不动拷回内核栈的 `pt_regs`，并恢复原先的 `current->blocked` 屏蔽字。随着这一次 `iret` 返回用户态，主程序完全察觉不到自己刚才被“劫持”去跑了一趟 `handler()`！

---

## 四、本机终端小观察（Zero-Setup Hands-on Peek）

无需编译任何代码，你可以在当前 Linux 终端里直接运行以下三条**只读命令**，亲眼验证内核里的这三套 IPC 底座：

```bash
# 1. 查看当前 ipc_namespace 中已注册的 System V 消息队列、共享内存与信号量
ipcs -a

# 2. 查看当前进程 task_struct 中的 64 位信号位图 (待决 / 阻塞 / 忽略 / 已捕获)
grep -E "^Sig(Pnd|Blk|Ign|Cgt):" /proc/self/status

# 3. 观察标准输出重定向到管道时，fd 指向的 pipefs 匿名 inode
ls -l /proc/self/fd | head -n 5
```

典型输出示例与逐行解读：

```text
------------ 共享内存段 --------------
键        shmid      拥有者  权限     字节     连接数  状态
0x00000000 6          alice      600        1048576    2          目标

SigPnd: 0000000000000000
SigBlk: 0000000000000000
SigIgn: 0000000000000001
SigCgt: 0000000000000400

lrwx------ 1 alice alice 64 12月14日 22:34 0 -> /dev/pts/0
l-wx------ 1 alice alice 64 12月14日 22:34 1 -> pipe:[308368]
```

- **第一段（`ipcs -a`）**：列出的正是内核遍历 `ipc_namespace->ids[0..2]` 中的 `ipcs_idr` 后，从每个 `kern_ipc_perm` 里读出的 `key`、`id`、`uid`、`mode` 以及 `shmid_kernel->shm_nattach`（连接数）。
- **第二段（`/proc/self/status`）**：16 个十六进制字符正好对应 `sigset_t` 的 **64 个比特位**。其中 `SigPnd` 对应 `task_struct->pending.signal`，`SigBlk` 对应 `task_struct->blocked`，`SigIgn`/`SigCgt` 则由内核扫描 `sighand->action[0..63]` 生成（例如 `0x1` 表示第 1 号信号 `SIGHUP` 被忽略，`0x400` 表示第 11 号信号 `SIGSEGV` 注册了自定义处理函数）。
- **第三段（`/proc/self/fd`）**：因为 `ls` 的输出被管道 `|` 连向了 `head`，你可以清楚看到 `1 -> pipe:[308368]`——这正是 `pipefs` 特殊文件系统中分配的匿名 `inode` 编号！

> [!NOTE]
> 在现代 64 位 Linux（x86_64）上，信号投递默认走扩展版 `setup_rt_frame()` 与 `rt_sigreturn`（使用 `syscall` 指令替代 32 位 `int $0x80`），且管道缓冲页数可通过 `fcntl(fd, F_SETPIPE_SZ, ...)` 动态调整（默认仍为 16 页 = 64 KiB），但“统一 `kern_ipc_perm`、管道复用 VFS 环形页、篡改用户栈 + `sigreturn` 跳板”三大核心架构思想与 Linux 2.6 一脉相承。

---

## 五、双书伴读导航（Dual-Book Reading Guide）

- **主干必读**：《深入 Linux 内核架构》第 5 章
  - `5.3 System V 进程间通信`（5.3.1 System V 机制、5.3.2 信号量、5.3.3 消息队列、5.3.4 共享内存），重点对照**图 5-2**（信号量数据结构关系）、**图 5-3**（IPC 系统调用统一入口）与**图 5-7**（共享内存与 `address_space` 关系）。
  - `5.4 其他 IPC 机制`（5.4.1 信号、5.4.2 管道和套接字）与 `5.5 小结`，重点对照**图 5-8**（信号管理数据结构）与**图 5-10**（信号处理程序的用户态/内核态切换流程）。
- **初读可略过**：
  - System V 信号量的崩溃撤销机制（`struct sem_undo` / `undo_list`）细节；
  - 超长消息跨页拼接（`struct msg_msgseg`）的边界拆分代码；
  - 早期 IA-32 遗留的 `sys_ipc` 多路复用分发胶水层（书中也提到内核注释吐槽它 “horribly ugly”）。
- **底层补漏**：《深入理解 Linux 内核（第 3 版）》
  - **第 11 章《信号》**：精读“传递信号”、“捕获信号”、“建立帧（`setup_frame`）”、“终止信号处理程序（`sys_sigreturn`）”，重点看**图 11-2** 与 **图 11-3**，把 x86 用户栈帧的每个字节排布吃透。
  - **第 19 章《进程通信》**：精读“管道数据结构”、“`pipefs` 特殊文件系统”、“从管道中读取数据 / 向管道中写入数据”以及“IPC 共享内存”与“IPC 共享内存区的请求调页”，重点看**图 19-3**。

---

## 六、自测思考题（Checkpoints）

**1. 为什么 System V IPC 的 `sem_array`、`msg_queue` 和 `shmid_kernel` 不约而同地把 `struct kern_ipc_perm` 放在结构体的第一个成员位置？如果把它挪到结构体中间会带来什么麻烦？**

<details>
<summary>💡 点击展开参考解析</summary>

在 C 语言中，结构体第一个成员的地址与结构体自身的首地址完全相同（偏移量为 `0`）。内核的 `ipc_ids->ipcs_idr` 基数树只存储 `struct kern_ipc_perm *` 指针，公共权限检查函数 `ipcperms()` 也只接收 `struct kern_ipc_perm *`。

把它放在偏移 `0` 处后，内核拿到 `kern_ipc_perm *` 指针就可以通过简单的指针类型转换（或零偏移 `container_of`）直接当成 `sem_array *`、`msg_queue *` 或 `shmid_kernel *` 使用，实现了 C 语言版的“基类多态”。如果挪到中间，不仅强转会直接踩内存崩溃，而且 `ipc/util.c` 中大量基于首地址一致的通用分配/查找逻辑都必须为每种 IPC 类型额外计算成员偏移量。

</details>

**2. 信号处理程序（`handler`）执行完毕后，为什么不能直接在用户态通过 `ret` 指令跳回被中断的原代码位置，而必须经由 `__kernel_sigreturn` 再次陷入内核调用 `sys_sigreturn()`？**

<details>
<summary>💡 点击展开参考解析</summary>

原因有三个，且缺一不可：
1. **完整硬件现场无法仅靠 `ret` 恢复**：`ret` 只能弹出一个返回地址（`EIP`），但被信号异步打断时，原代码正用着全部通用寄存器（`EAX`/`EBX`/`ECX`/...）、标志寄存器 `EFLAGS`（包含进位、零标志等条件码）以及浮点状态。在用户态用普通指令恢复所有寄存器的同时还不破坏栈指针和标志位几乎不可能，必须交由内核把 `sigframe.sc` 写回内核栈 `pt_regs`，再靠 CPU 特权指令 `iret` 原子性地一次性弹出 `EIP`、`CS`、`EFLAGS`、`ESP`、`SS`。
2. **需要原子恢复信号屏蔽字**：进入 `handler` 期间，内核默认把当前信号以及 `sa_mask` 加入了 `task_struct->blocked`（防止同一信号递归重入）。修改 `task_struct->blocked` 是内核态特权操作，必须在 `sys_sigreturn()` 中完成并调用 `recalc_sigpending()` 重新检查是否还有新的待决信号。
3. **清理临时栈帧**：恢复现场的同时要将临时压入用户栈的 `sigframe` 弹出，让 `ESP` 精确回到被中断前的位置。

</details>

**3. 同样是在两个进程间传递 100 MB 数据，管道（Pipe）和 System V 共享内存（Shared Memory）分别发生了几次数据拷贝？既然共享内存是零拷贝，为什么 Shell 和大量日常程序依然首选管道？**

<details>
<summary>💡 点击展开参考解析</summary>

- **拷贝次数对比**：
  - **管道**：**2 次拷贝**。写进程调用 `write()` 时，CPU 将数据从写进程用户态拷贝到 `pipe_buffer` 指向的内核物理页；读进程调用 `read()` 时，CPU 再从该内核物理页拷贝到读进程用户态缓冲区。
  - **共享内存**：**0 次拷贝**。两进程的页表直接映射到 `shm_file->f_mapping` 下的同一批物理页，写进程直接往内存地址写，读进程立刻可见。
- **为什么日常仍首选管道**：
  - **内置同步与流控**：共享内存只管把物理页映射给你，**完全不管同步**——写了一半被读走（撕裂读）、缓冲区满/空等待，全都得程序员自己再配一套信号量或原子锁；而管道天然内置了 `inode` 锁、`wait` 等待队列和背压机制（写满 64 KiB 自动阻塞写端，读空自动阻塞读端）。
  - **统一的 VFS 文件描述符抽象**：管道可以无缝接入 `read()`/`write()`/`poll()`/`select()` 以及标准输入输出重定向，随进程退出自动释放，不会像 System V 共享内存那样因程序崩溃而泄漏驻留在内核中。

</details>

---

> 📚 **课程导航**：[上一课：05-2 睡眠锁与 RCU](./05-2-sleeping-locks-and-rcu.md) | [返回总目录](../../README.md) | [下一课：06-1 字符设备与设备号](../ch06-device-drivers/06-1-char-devices-and-devt.md)

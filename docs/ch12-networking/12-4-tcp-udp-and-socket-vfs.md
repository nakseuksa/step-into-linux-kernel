> 📚 **课程导航**：[上一课：12-3 IPv4 路由与 Netfilter](./12-3-ipv4-routing-and-netfilter.md) | [返回总目录](../../README.md) | [下一课：13-1 跨越特权级高墙](../ch13-system-calls/13-1-syscall-entry-and-dispatch.md)

# 12-4 传输层（UDP/TCP 状态机）与 Socket 如何伪装成 VFS 文件

> ⏱️ **预计阅读时间**：25 分钟 ｜ 🐧 **内核版本基准**：`Linux 2.6.24` ｜ 🔑 **核心关键词**：`udp_rcv`、`tcp_v4_rcv`、TCP 11 态状态机、`request_sock_queue`、`sk_backlog`、`sockfs`、`struct socket` / `struct sock` 伪继承、`Netlink`

---

## 一、核心矛盾与设计取舍（Why Before How）

上一课中，IPv4 路由层通过 `ip_local_deliver` 把发往本机的数据包交给了传输层。到这里，数据包已经精准抵达了目标主机，但前面还横亘着两个必须解决的工程难题：

### 矛盾一：同一套 IP 底座之上，UDP 为什么轻如鸿毛，而 TCP 却重若千钧？

如果只看教科书，传输层的任务似乎很简单：用 16 位端口号区分进程。**UDP** 确实几乎只做了这件事——`udp_rcv` 校验完 8 字节首部，按目的端口去全局哈希表 `udphash` 里捞出对应的 `struct sock`，直接把 `sk_buff` 挂进 `sk_receive_queue` 并唤醒进程，完事！它不维护连接状态、不保证顺序、也不管丢包。

但现实中的网络会丢包、乱序、拥塞，接收端处理速度也可能远慢于发送端。如果让 **TCP** 在不可靠的 IP 分组之上伪造出一条“可靠、有序、全双工的字节流”，朴素实现立刻会撞上三堵高墙：

1. **连接建立与 SYN Flood 风险**：如果收到第一个 `SYN` 就分配完整而庞大的 `struct tcp_sock`，恶意攻击者发几万个伪造源 IP 的 `SYN` 就能瞬间打爆内核内存。
   - **Linux 2.6 取舍**：将握手拆分为**两级队列**（`struct request_sock_queue`）。收到 `SYN` 时只分配极轻量的 `struct request_sock` 挂进**半连接队列（SYN 队列）**；只有等第三次握手的 `ACK` 抵达、证明客户端真实存在后，才创建完整子 `sock` 并移入**全连接队列（Accept 队列）**等待 `accept()` 摘取。
2. **软中断收包 vs 用户态读包的锁冲突**：进程调用 `read()`/`recvmsg()` 把数据拷贝到用户空间时（`copy_to_user` 可能缺页睡眠），必须持有睡眠锁 `lock_sock(sk)`。但网卡收包运行在 `NET_RX_SOFTIRQ` **软中断上下文中，绝对不能睡眠**！如果软中断干等自旋锁，整个 CPU 就会死锁；如果直接丢包，TCP 吞吐量会暴跌。
   - **Linux 2.6 取舍**：引入**三队列模型**与“后备队列”妥协——当软中断发现 `sock_owned_by_user(sk)` 为真时，不直接修改核心接收队列，而是把包暂存到 `sk->sk_backlog` 后备队列就立刻返回；等用户进程执行 `release_sock(sk)` 解锁时，顺手把 `sk_backlog` 里的包全部抽干处理！同时，按序到达的数据进入 `sk_receive_queue`，乱序到达的暂存 `out_of_order_queue`，并针对最常见的 `ESTABLISHED` 正常数据包开辟**快速路径（Fast Path）**绕过冗长的状态机分支。
3. **可靠传输与流量控制**：为了对每个字节做累积确认、重传丢包并防止压垮对端，TCP 必须维护 **11 态状态机**、发送/重传队列（`sk_write_queue`）、重传定时器（`tcp_write_timer`）以及滑动窗口与慢启动算法。

### 矛盾二：网络套接字根本不是磁盘文件，为什么能直接 `read()` / `write()` / `close()`？

Unix 的核心哲学是“一切皆文件”，用户态程序希望把网络描述符 `sockfd` 当作普通文件一样传给 `read()`、`write()`、`poll()`、`close()`。但 VFS 认的是 `struct file` 和 `struct inode`，网络协议栈认的却是五元组、状态机和收发队列，两者风马牛不相及。

- **Linux 2.6 取舍**：在内核中注册一个用户不可见的伪文件系统 **`sockfs`**，通过 `struct socket_alloc` 把 VFS 的 `struct inode` 和 BSD 层的 `struct socket` **紧挨着分配在同一块连续内存中**，再让 `struct socket` 指向真正干活的协议层基类 `struct sock`。同时，借助 C 语言结构体首成员偏移为 0 的技巧，让 `struct tcp_sock` 层层嵌套 `inet_connection_sock` → `inet_sock` → `sock`，实现零开销的“面向对象伪继承”！

---

## 二、全景可视化图解（Mermaid Visual Map）

### 图 1：Socket 桥接 VFS 与协议栈的三层对象拓扑与伪继承

```mermaid
flowchart LR
    subgraph S1["用户态与 VFS 文件层"]
        FD["进程 fd_array 槽位 sockfd"]
        FILE["struct file (f_op = socket_file_ops)"]
        FD --> FILE
    end

    subgraph S2["sockfs 伪文件系统 (struct socket_alloc 连续内存)"]
        INODE["struct inode (vfs_inode)"]
        SOCKET["struct socket (BSD 通用层: state, type, ops)"]
        INODE -. "SOCKET_I / SOCK_INODE 宏互转" .- SOCKET
    end

    subgraph S3["协议栈对象伪继承 (首地址完全重合)"]
        SOCK["struct sock (基类: sk_lock, sk_receive_queue, sk_backlog, sk_prot)"]
        INET["struct inet_sock (IPv4 端口与地址)"]
        ICSK["struct inet_connection_sock (icsk_accept_queue 半/全连接队列)"]
        TCP["struct tcp_sock (out_of_order_queue, 滑动窗口, 序列号)"]
        SOCK --> INET --> ICSK --> TCP
    end

    subgraph S4["三级操作函数表分派"]
        FOP["socket_file_ops (sock_aio_read / sock_aio_write)"]
        POPS["proto_ops (inet_stream_ops / inet_dgram_ops)"]
        PROT["struct proto (tcp_prot / udp_prot)"]
        FOP --> POPS --> PROT
    end

    FILE -- "private_data" --> SOCKET
    FILE -- "f_dentry->d_inode" --> INODE
    SOCKET -- "sk 指针" --> SOCK
    FILE -. "f_op" .-> FOP
    SOCKET -. "ops" .-> POPS
    SOCK -. "sk_prot" .-> PROT
```

### 图 2：TCP 软中断并发收包三队列与三次握手两级队列流转

```mermaid
flowchart TD
    PKT["IP 层上交 sk_buff 到 tcp_v4_rcv"] --> LOOKUP["__inet_lookup 查找目标 sock"]
    LOOKUP --> LOCK["bh_lock_sock_nested 获取自旋锁"]
    LOCK --> OWNED{"sock_owned_by_user 为真?"}

    OWNED -- "是: 用户进程正持锁读包" --> BACKLOG["sk_add_backlog 暂存进 sk_backlog 队列"]
    BACKLOG -. "进程 release_sock 时抽干" .-> DORCV["tcp_v4_do_rcv 分派处理"]

    OWNED -- "否: 无用户进程持锁" --> DORCV

    DORCV --> STATE{"检查 sk->sk_state"}

    STATE -- "TCP_LISTEN (0x0A)" --> HNDREQ["tcp_v4_hnd_req / tcp_v4_conn_request"]
    HNDREQ --> SYNQ["收到 SYN: 创建轻量 request_sock 入半连接队列 syn_table"]
    SYNQ --> ACCQ["收到三次握手 ACK: 生成子 sock 入全连接队列 rskq_accept_head"]
    ACCQ --> ACCEPT["用户态 sys_accept 摘取连接并绑定新 fd"]

    STATE -- "TCP_ESTABLISHED (0x01)" --> ESTAB["tcp_rcv_established"]
    ESTAB --> FAST{"满足快速路径条件?"}
    FAST -- "是: 按序纯数据或纯 ACK" --> RCVQ["入队 sk_receive_queue 并调用 sk_data_ready 唤醒进程"]
    FAST -- "否: 乱序或含 FIN/复杂选项" --> SLOW["慢速路径: 乱序段暂存 out_of_order_queue"]
    SLOW -. "缺口补齐后合并" .-> RCVQ

    STATE -- "其他状态 (SYN_SENT / FIN_WAIT 等)" --> FSM["tcp_rcv_state_process 状态机大 switch"]
```

---

## 三、核心数据结构与源码切片精讲（Curated Code Tour）

### 切片 1：TCP 软中断收包与并发防冲突（`tcp_v4_rcv`）

> 📍 源码路径：[`net/ipv4/tcp_ipv4.c`](https://elixir.bootlin.com/linux/v2.6.24/source/net/ipv4/tcp_ipv4.c)（Linux `v2.6.24`，降噪节选）

```c
int tcp_v4_rcv(struct sk_buff *skb)
{
    const struct iphdr *iph;
    struct tcphdr *th;
    struct sock *sk;
    int ret;

    /* 1. 校验 TCP 首部完整性并提取序列号等信息写入 skb->cb 控制块 */
    if (!pskb_may_pull(skb, sizeof(struct tcphdr)))
        goto discard_it;
    th = tcp_hdr(skb);
    iph = ip_hdr(skb);

    /* 2. 先查已连接哈希表(__inet_lookup_established)，未果再查监听表(inet_lookup_listener) */
    sk = __inet_lookup(&tcp_hashinfo, iph->saddr, th->source,
                       iph->daddr, th->dest, inet_iif(skb));
    if (!sk)
        goto no_tcp_socket;

process:
    if (sk->sk_state == TCP_TIME_WAIT)
        goto do_time_wait;

    /* 3. 软中断获取底部自旋锁，与用户态 lock_sock() 互斥 */
    bh_lock_sock_nested(sk);
    ret = 0;
    if (!sock_owned_by_user(sk)) {
        /* 无人持锁：优先尝试 prequeue，否则直接进入状态机分发器 tcp_v4_do_rcv */
        if (!tcp_prequeue(sk, skb))
            ret = tcp_v4_do_rcv(sk, skb);
    } else {
        /* 用户进程正在持锁(如 copy_to_user)：挂入 sk_backlog，严禁在软中断睡眠 */
        sk_add_backlog(sk, skb);
    }
    bh_unlock_sock(sk);

    sock_put(sk);
    return ret;
}
```

**逐行拆解**：
1. **三表检索**：内核把 TCP 套接字拆成三组哈希表（已连接表、监听表、绑定表）。`__inet_lookup` 优先查最频繁命中的已连接表；如果没找到，再查监听表（准备迎接新连接的 `SYN` 包）。
2. **精妙的 `sock_owned_by_user` 分流**：`lock_sock(sk)` 在用户态执行时会把 `sk->sk_lock.owned` 置为 `1` 后释放内部自旋锁（从而允许睡眠）；软中断进入 `tcp_v4_rcv` 时只短暂持有 `bh_lock_sock_nested`，一旦发现 `owned == 1`，立刻把 `skb` 塞进 `sk->sk_backlog` 抽身离去。等用户态调用 `release_sock(sk)` 时，会自动遍历 `sk_backlog` 并回调 `sk->sk_backlog_rcv`（即 `tcp_v4_do_rcv`）。
3. **快慢路径分离**：在 `tcp_v4_do_rcv` 中，如果 `sk->sk_state == TCP_ESTABLISHED`，直接走 `tcp_rcv_established()` 的快速路径（VJ 首部预测机制）；只有处于握手、挥手或其他状态时，才进入 `tcp_rcv_state_process()` 这个庞大的 `switch (sk->sk_state)` 状态机。

> [!TIP]
> **TCP 11 态枚举速记**（[`include/net/tcp_states.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/net/tcp_states.h)）：`TCP_ESTABLISHED = 1`、`TCP_SYN_SENT = 2`、`TCP_SYN_RECV = 3`、`TCP_FIN_WAIT1 = 4`、`TCP_FIN_WAIT2 = 5`、`TCP_TIME_WAIT = 6`、`TCP_CLOSE = 7`、`TCP_CLOSE_WAIT = 8`、`TCP_LAST_ACK = 9`、`TCP_LISTEN = 10 (0x0A)`、`TCP_CLOSING = 11 (0x0B)`。后面看 `/proc/net/tcp` 时，状态列正是这里的十六进制编号！

### 切片 2：BSD 层 `struct socket`、粘合体 `socket_alloc` 与协议基类 `struct sock`

> 📍 源码路径：[`include/linux/net.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/net.h) 与 [`include/net/sock.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/net/sock.h)（Linux `v2.6.24`，降噪节选）

```c
/* include/linux/net.h: 面向用户态与 VFS 的通用套接字对象 */
struct socket {
    socket_state            state;   /* SS_UNCONNECTED / SS_CONNECTED 等，与 TCP 状态无关 */
    unsigned long           flags;
    const struct proto_ops  *ops;    /* 协议族操作表，如 inet_stream_ops / inet_dgram_ops */
    struct fasync_struct    *fasync_list;
    struct file             *file;   /* 反向指向关联的 VFS 伪文件 */
    struct sock             *sk;     /* 向下指向协议栈核心对象 struct sock */
    wait_queue_head_t       wait;    /* 等待队列头，sk->sk_sleep 通常指向这里 */
    short                   type;    /* SOCK_STREAM / SOCK_DGRAM 等 */
};

/* include/net/sock.h: 将 socket 与 VFS inode 分配在同一块连续内存中 */
struct socket_alloc {
    struct socket socket;
    struct inode vfs_inode;
};

/* include/net/sock.h: 网络协议栈基类（简化版） */
struct sock_common {
    unsigned short          skc_family;  /* 地址族 AF_INET 等 */
    volatile unsigned char  skc_state;   /* 传输层状态 (TCP_ESTABLISHED 等) */
    struct hlist_node       skc_node;    /* 挂入协议哈希表的链表节点 */
    unsigned int            skc_hash;
    atomic_t                skc_refcnt;
    struct proto            *skc_prot;   /* 传输层操作表，如 tcp_prot / udp_prot */
};

struct sock {
    struct sock_common      __sk_common; /* 必须位于首部，供快捷宏直接访问 */
    socket_lock_t           sk_lock;     /* 保护 sock 的双层锁 (slock + owned) */
    struct sk_buff_head     sk_receive_queue; /* 已按序就绪、等待用户态读取的队列 */
    struct {
        struct sk_buff *head;
        struct sk_buff *tail;
    } sk_backlog;                        /* 用户态持锁期间软中断暂存包的后备队列 */
    struct sk_buff_head     sk_write_queue;   /* 待发送及等待 ACK 确认的重传队列 */
    wait_queue_head_t       *sk_sleep;        /* 指向 socket->wait，数据就绪时唤醒进程 */
    void (*sk_data_ready)(struct sock *sk, int bytes); /* 默认 sock_def_readable */
};
```

| 核心结构体/字段 | 所在层次 | 核心职责与设计要点 |
| --- | --- | --- |
| `struct socket_alloc` | `sockfs` 粘合层 | 把 `socket` 与 `vfs_inode` 打包分配，通过 `container_of` 衍生的 `SOCKET_I(inode)` / `SOCK_INODE(sock)` 宏实现 `O(1)` 零指针存储开销互转 |
| `socket->ops` (`proto_ops`) | BSD 通用层 | 承接系统调用与 VFS 转发（如 `inet_stream_ops`），屏蔽不同地址族差异 |
| `sock->sk_prot` (`proto`) | 传输协议层 | 真正执行协议逻辑（如 `tcp_prot` 中的 `tcp_sendmsg` / `tcp_recvmsg`、`udp_prot` 中的 `udp_sendmsg`） |
| `sk_data_ready` | 异步唤醒回调 | UDP/TCP 把包放入 `sk_receive_queue` 后统一调用它（默认 `sock_def_readable`），唤醒在 `sk_sleep` 上阻塞的 `read`/`recv`/`poll`/`epoll` 进程 |

### 切片 3：VFS 如何把 `read()`/`write()`/`close()` 透明重定向到网络栈

> 📍 源码路径：[`net/socket.c`](https://elixir.bootlin.com/linux/v2.6.24/source/net/socket.c)（Linux `v2.6.24`，降噪节选）

```c
/* 所有 socket 伪文件共用的 VFS 操作表 */
static const struct file_operations socket_file_ops = {
    .owner =          THIS_MODULE,
    .llseek =         no_llseek,           /* 网络流不支持随机定位 */
    .aio_read =       sock_aio_read,       /* 用户态 read() 最终落到这里 */
    .aio_write =      sock_aio_write,      /* 用户态 write() 最终落到这里 */
    .poll =           sock_poll,           /* select/poll/epoll 监听可读可写事件 */
    .unlocked_ioctl = sock_ioctl,
    .mmap =           sock_mmap,
    .open =           sock_no_open,        /* 禁止通过 /proc/<pid>/fd 直接 open */
    .release =        sock_close,          /* 用户态 close() 触发连接关闭与释放 */
    .sendpage =       sock_sendpage,       /* 零拷贝 sendfile() 的底层支撑 */
};

/* 以 sock_mmap 为例：只需从 file->private_data 取出 socket 即可转发 */
static int sock_mmap(struct file *file, struct vm_area_struct *vma)
{
    struct socket *sock = file->private_data;
    return sock->ops->mmap(file, sock, vma);
}

/* 创建套接字系统调用：两步完成“造对象”与“套壳 VFS 文件” */
asmlinkage long sys_socket(int family, int type, int protocol)
{
    int retval;
    struct socket *sock;

    /* 1. 分配 socket_alloc，并调用 net_families[family]->create (如 inet_create) 造出 struct sock */
    retval = sock_create(family, type, protocol, &sock);
    if (retval < 0)
        goto out;

    /* 2. 在 sockfs 中构造 struct file (绑定 socket_file_ops)，分配空闲 fd 返回用户态 */
    retval = sock_map_fd(sock);
    if (retval < 0)
        goto out_release;
out:
    return retval;
}
```

**架构闭环一目了然**：
1. 当程序调用 `socket(AF_INET, SOCK_STREAM, 0)` 时（在早期 x86-32 架构上，17 个网络调用统一经由 `sys_socketcall` 多路分派器进入），`sock_create` 会先向 `sockfs` 申请一个 `socket_alloc`，再调用 `inet_create` 分配完整的 `struct tcp_sock`，并把 `sock->ops` 设为 `inet_stream_ops`、`sk->sk_prot` 设为 `tcp_prot`。
2. 紧接着 `sock_map_fd` 分配一个 `struct file`，令 `file->f_op = &socket_file_ops`、`file->private_data = sock`，并插入进程的 `fd_array` 返回整数 `fd`。
3. 从此以后，用户态调用 `read(fd, ...)` → VFS `vfs_read` → `sock_aio_read` → `sock->ops->recvmsg` (`inet_recvmsg`) → `sk->sk_prot->recvmsg` (`tcp_recvmsg`)，一条链路丝滑贯通！如果是内核模块自身要联网（如 NFS/CIFS），则跳过 `struct file` 和 `fd`，直接调用 `kernel_connect()` / `kernel_sendmsg()` 操作 `struct socket` 即可。

### 顺带速览：内核与用户态的异步总线 Netlink

除了对外联网，内核还复用了这套 BSD Socket 架构打造了内部通信总线 **Netlink**（`AF_NETLINK`），支撑着 `ip`（`NETLINK_ROUTE`）、`udev` 设备热插拔（`NETLINK_KOBJECT_UEVENT`）、`auditd` 审计（`NETLINK_AUDIT`）和 `ss` 套接字诊断（`NETLINK_INET_DIAG`）。

相比传统的 `ioctl` 或 `procfs`/`sysfs`，Netlink 具备三大优势：**无需轮询、内核可主动向用户态推送异步事件、天然支持单播与多播且对可加载内核模块友好**。在内核中，每个 Netlink 套接字通过 `struct netlink_sock`（首成员嵌入 `struct sock sk`）挂载到全局协议哈希表 `nl_table` 中；内核组件只需调用 `netlink_kernel_create(&init_net, unit, groups, input, ...)` 注册接收回调，并用 4 字节对齐（`NLMSG_ALIGNTO`）的 `struct nlmsghdr` 封装消息即可双向通信。

---

## 四、本机终端小观察（Zero-Setup Hands-on Peek）

无需 root 权限，在你的 Linux 终端执行下面三条只读命令，亲眼验证内核中的 TCP 状态机、`/proc` 哈希表导出以及 `sockfs` 伪文件：

```bash
# 1. 查看本机 TCP 套接字状态与全连接队列（Recv-Q/Send-Q 在 LISTEN 态下分别表示当前全连接数与最大 backlog）
ss -tna | head -n 10

# 2. 直接读取内核导出的 IPv4 TCP 哈希表原始视图（十六进制 IP/端口、状态码、sockfs inode 号）
head -n 8 /proc/net/tcp

# 3. 查看当前进程的文件描述符，并顺便窥探活跃的 Netlink 通道
ls -l /proc/self/fd
head -n 8 /proc/net/netlink
```

**典型输出与解码**：

```text
=== ss -tna ===
State      Recv-Q Send-Q        Local Address:Port     Peer Address:Port
LISTEN     0      4096              127.0.0.1:631           0.0.0.0:*
ESTAB      0      0                 127.0.0.1:48210         127.0.0.1:7897

=== /proc/net/tcp ===
  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode
   0: 0100007F:0277 00000000:0000 0A 00000000:00000000 00:00000000 00000000     0        0 10818 ...

=== /proc/net/netlink ===
sk               Eth Pid        Groups   Rmem     Wmem     Dump  Locks    Drops    Inode
0000000000000000 0   2342       00000000 0        0        0     2        0        16117
```

**怎么读懂 `/proc/net/tcp` 这行天书？**
- **`0100007F:0277`**：x86 是小端序，IP `0100007F` 按字节倒序就是 `0x7F.0x00.0x00.0x01` = `127.0.0.1`；端口 `0x0277` 换算成十进制正好是 `631`（CUPS 打印服务），与上面 `ss` 输出严丝合缝！
- **`st = 0A`**：十六进制 `0x0A` 即十进制 `10`，精确对应 `include/net/tcp_states.h` 中的 `TCP_LISTEN`！（如果是 `01` 则对应 `TCP_ESTABLISHED`，`06` 对应 `TCP_TIME_WAIT`）。
- **`inode = 10818`**：这正是 `sockfs` 中 `struct socket_alloc.vfs_inode` 的 inode 编号！如果你去查看对应监听进程的 `/proc/<pid>/fd/`，会看到指向 `socket:[10818]` 的符号链接——这就是“Socket 伪装成文件”的铁证。

> [!NOTE]
> 在现代 64 位 Linux（开启了指针脱敏 `kptr_restrict`）中，普通用户读取 `/proc/net/netlink` 的第一列 `sk` 指针会显示为全 `0`（防内核地址泄露），且 `ss` 默认正是通过 `NETLINK_INET_DIAG` 套接字直接向内核查询，比解析 `/proc/net/tcp` 文本文件快得多。

---

## 五、双书伴读导航（Dual-Book Reading Guide）

- **主干必读（《深入 Linux 内核架构》第 12 章）**：
  - **12.9 传输层（12.9.1 UDP、12.9.2 TCP）**：重点精读图 12-23（`udp_rcv` 流程）、图 12-25（TCP 状态转换图）、图 12-27（`tcp_v4_rcv` 查找与分发）、图 12-30（TCP 快速/慢速接收路径）和图 12-31（`tcp_sendmsg` 与重传定时器）。
  - **12.10 应用层（12.10.1～12.10.6）**：本章架构精华所在！重点对照 `struct socket`、`struct proto_ops`、`struct sock`、`struct proto` 四者关系，以及 `socket_alloc` 与 `socket_file_ops` 如何把 VFS 操作映射到网络栈。
  - **12.11 内核内部的网络通信（12.11.2 netlink 机制）**：重点理解 Netlink 相比 `ioctl`/`procfs` 的优势，以及 `sockaddr_nl`、`nlmsghdr` 和 `netlink_kernel_create` 的基本套路。
- **初读可略过**：
  - 12.9.2 中关于 TCP 各种罕见选项、同时关闭（simultaneous close）等边缘状态转移，以及 12.11.2 中 `audit_receive_skb` 的业务解析细节，初读只需抓住主干数据流即可。
- **底层补漏**：
  - 《深入理解 Linux 内核（第 3 版）》未设独立网络协议栈章节；若想结合回顾“文件描述符如何一步步找到 `struct file` 与 `struct inode`”，可回头速览本教程第 8 章 VFS 核心对象与《深入理解 Linux 内核（第 3 版）》第 12 章“虚拟文件系统”。

---

## 六、自测思考题（Checkpoints）

### 思考题 1：软中断收包遇上用户态 `read()` 持锁，为什么不用自旋锁直接等，而是专门发明 `sk_backlog` 队列？

<details>
<summary>💡 点击展开参考解析</summary>

用户态调用 `read()`/`recvmsg()` 时，需要将内核 `sk_buff` 中的数据通过 `copy_to_user()` 拷贝到用户空间缓冲区；而用户态缓冲区对应的物理页可能尚未映射（触发缺页异常），**因此拷贝过程可能发生睡眠**。

内核中规定：**持有自旋锁（spinlock）的代码路径绝对禁止睡眠**，否则可能引发死锁。所以 `lock_sock(sk)` 不能用纯自旋锁，而是设计为一种“两阶段锁”：先短时间获取自旋锁，把 `sk_lock.owned` 设为 `1` 后就释放自旋锁，允许进程在 `owned == 1` 期间安心睡眠。

此时如果网卡触发 `NET_RX_SOFTIRQ` 软中断调用 `tcp_v4_rcv()`，软中断同样不能睡眠去等进程解锁。因此内核采取了“异步代收”策略：软中断发现 `sock_owned_by_user(sk)` 为真时，只管把包迅速挂到 `sk->sk_backlog` 链表尾部就返回；等用户进程干完活调用 `release_sock(sk)` 时，由进程上下文顺手把 `sk_backlog` 里积压的数据包全部喂给 `tcp_v4_do_rcv()` 处理。这样既保证了并发安全，又绝不阻塞软中断。

</details>

### 思考题 2：`struct socket` 里有 `ops`（`struct proto_ops *`），`struct sock` 里又有 `sk_prot`（`struct proto *`），里面的函数名几乎一模一样（都有 `bind`/`connect`/`sendmsg`/`recvmsg`），内核为什么不合并成一张表？

<details>
<summary>💡 点击展开参考解析</summary>

这两张表承担了**不同层次的抽象解耦**，合并会导致严重的职责混乱与代码重复：

1. **`socket->ops`（`struct proto_ops`）面向地址族与通信类型（如 `AF_INET` 的流式 `inet_stream_ops` vs 数据报 `inet_dgram_ops`，或 `AF_NETLINK` 的 `netlink_ops`）**：它负责处理 BSD 套接字层的通用逻辑（例如检查 `socket->state`、参数合法性校验、处理 `sockaddr` 地址转换、统一实现 `inet_recvmsg` 等），把“系统调用/VFS 语义”翻译为“协议栈调用”。
2. **`sock->sk_prot`（`struct proto`）面向具体传输层协议（如 `tcp_prot`、`udp_prot`、`raw_prot`）**：它完全不需要关心 `struct socket` 或 `struct file`，只专心处理协议本身的状态机、序列号、重传队列与路由发包。

通过这层分离，`AF_INET` 下的多种传输协议（TCP、SCTP 等流式协议，或 UDP、UDP-Lite 等数据报协议）可以共享同一套 `proto_ops` 胶水代码，而像 IPv4 和 IPv6 甚至还能在更底层复用大量 TCP 状态机逻辑。

</details>

### 思考题 3：为什么 `struct socket_alloc` 要把 `struct socket` 和 `struct inode` 紧挨着定义在同一个结构体里，而不是在 `struct inode` 里加一个 `struct socket *` 指针？

<details>
<summary>💡 点击展开参考解析</summary>

这是一个非常经典的 Linux 内核内存优化与解耦手法：

1. **避免污染全局 `struct inode`**：系统中绝大多数 inode 属于磁盘文件（Ext2/Ext3）、管道或 procfs，根本不是套接字。如果在全局 `struct inode` 中专门为 socket 塞一个指针字段，会让系统里几十万个普通文件的 inode 白白多占 4～8 字节内存（类似地，Ext3 也是用 `struct ext3_inode_info` 把 `vfs_inode` 嵌在里面）。
2. **一次分配、零额外解引用**：通过 `sockfs` 的 slab 缓存直接分配一个 `struct socket_alloc`，一次内存分配就同时得到 `socket` 和 `vfs_inode`，两者物理地址相邻、CPU 缓存局部性更好；并且通过编译期固定偏移宏 `SOCKET_I(inode)` 和 `SOCK_INODE(sock)` 即可做简单的加减指针运算完成双向转换，连额外的指针字段都不需要存储。

</details>

---

> 📚 **课程导航**：[上一课：12-3 IPv4 路由与 Netfilter](./12-3-ipv4-routing-and-netfilter.md) | [返回总目录](../../README.md) | [下一课：13-1 跨越特权级高墙](../ch13-system-calls/13-1-syscall-entry-and-dispatch.md)

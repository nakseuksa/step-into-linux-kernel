> 📚 **课程导航**：[上一课：11-1 扩展属性与 POSIX ACL](../ch11-xattr-and-acl/11-1-xattr-and-posix-acl.md) | [返回总目录](../../README.md) | [下一课：12-2 链路层与 NAPI 轮询](./12-2-netdevice-and-napi.md)

# 12-1 网络栈的灵魂载体：sk_buff（套接字缓冲区）零拷贝包头设计

> **阅读指南**
> - **预计阅读时间**：18 分钟
> - **内核版本基准**：`Linux 2.6.24`（`include/linux/skbuff.h`、`net/core/skbuff.c`、`include/net/net_namespace.h`）
> - **核心关键词**：`struct sk_buff`、`head / data / tail / end`、`skb_reserve / skb_push / skb_pull / skb_put`、`sk_buff_data_t`、`skb_clone / pskb_copy`、`struct net`

---

## 一、核心矛盾与设计取舍（Why Before How）

在 UNIX 的经典哲学里，“万物皆文件”几乎统治了所有硬件设备——磁盘是块设备文件，串口是字符设备文件，都在 `/dev` 下有对应的设备节点。但如果你打开 `/dev` 目录，却找不到以太网卡 `eth0`。

原因在于网络通信的复杂度远超普通字节流：同一块网卡上可以同时跑 IPv4、IPv6、ARP 甚至 AppleTalk，每个连接还需要指定源/目的地址、端口号、超时重传等大量协议参数。因此 Linux 沿用了 BSD 的**套接字（Socket）**抽象：先通过 `socket()` / `bind()` / `connect()` 等系统调用把协议与端点参数协商好，之后再返回一个普通文件描述符，让用户态程序用熟悉的 `read()` / `write()` 收发数据。

而在内核内部，数据包要穿越经典的四层 TCP/IP 分层模型（应用接口层 -> 传输层 -> 网络层 -> 主机到网络层）。这就引出了网络子系统最致命的性能矛盾：

### 1. 朴素实现的灾难：每层一次 `kmalloc` + `memcpy`

设想你在用户态调用 `write(sockfd, "Hello World", 11)` 发送 11 字节数据。它发往网卡前必须依次套上三层“信封”：
1. **传输层（TCP）**：在数据前拼上 20 字节 TCP 首部；
2. **网络层（IPv4）**：在 TCP 段前拼上 20 字节 IP 首部；
3. **链路层（以太网）**：在 IP 包前拼上 14 字节 MAC 帧头。

如果按照教科书最直观的写法，每层都调用 `kmalloc(旧长度 + 新首部长度)` 申请一块新内存，再把下层或上层的数据 `memcpy` 进去，会发生什么？
- **内存带宽雪崩**：单个数据包在内核里就被反复搬运 3~4 次，收包逆向剥离时如果再拷贝，延迟直接翻倍；
- **堆分配器与缓存击穿**：一块千兆网卡（1 Gbps）满载时每秒可收发数十万甚至上百万个小包。高频 `kmalloc` / `kfree` 不仅会打爆 Slab 分配器，还会把宝贵的 CPU L1/L2 缓存全部冲刷掉。

### 2. Linux 2.6 的四大架构取舍

为了把网络栈的包头增删开销压缩到极致，Linux 内核设计了网络子系统的绝对核心结构体——**`struct sk_buff`（Socket Buffer，套接字缓冲区）**，并围绕它做出了四项精妙的工程权衡：

1. **超额预分配 + 四指针滑动窗口（零拷贝包头）**
   在分配数据包缓冲区时，内核故意**多申请一块连续内存**，用 `head` 和 `end` 标出整块内存的物理边界，再用 `data` 和 `tail` 标出当前有效协议数据的逻辑边界。发包前先用 `skb_reserve()` 在头部留出足够的空白区（`headroom`）：
   - **封装包头（发包）**：只需把 `data` 指针向低地址滑动（`skb_push()`），直接原地写入 TCP/IP/MAC 首部；
   - **剥离包头（收包）**：只需把 `data` 指针向高地址滑动（`skb_pull()`），上层协议直接看到剥离后的净荷。
   全协议栈传递的永远只是指向同一个 `struct sk_buff` 的指针，**包头增删零内存拷贝**。

2. **64 位架构下的指针偏移压缩（`sk_buff_data_t`）**
   `struct sk_buff` 需要记录 `mac_header`、`network_header`、`transport_header`、`tail`、`end` 等多个位置。在 64 位 CPU 上，每个指针占 8 字节，5 个指针就要吃掉 40 字节！Linux 2.6.24 引入了一个极为巧妙的优化：在 64 位平台上，把这 5 个成员定义为 **4 字节无符号整数偏移量（相对 `skb->head`）**，立省 **20 字节**元数据开销，让更多 `sk_buff` 塞进同一条 CPU 缓存行。

3. **克隆共享与写时拷贝（`skb_clone()` vs `pskb_copy()`）**
   当同一个数据包需要同时交给多个消费者（例如 `tcpdump` 抓包工具 + 正常 TCP 协议栈，或组播/网桥转发）时，完整深拷贝数据区太奢侈了。Linux 用 `skb_clone()` 只复制轻量的 `struct sk_buff` 描述符并递增数据区的引用计数；只有当某个路径真正需要**修改**包头或数据时，才按需触发 `pskb_copy()`（只拷贝线性头区，共享分页数据）或 `skb_copy()`（完全深拷贝）。

4. **网络命名空间抽象（`struct net`，2.6.24 起步）**
   在 2.6.24 之前，网卡链表、路由表、`/proc/net` 都是系统全局唯一的。Linux 2.6.24 开始将网络子系统纳入命名空间体系，用 `struct net` 封装每个虚拟网络栈视图（默认全局实例为 `init_net`），为后来的容器网络隔离奠定了基础设施。

---

## 二、全景可视化图解（Mermaid Visual Map）

### 图 1：Linux 2.6 分层网络架构与 `struct net` 命名空间全景

下面这张图展示了用户态套接字、内核四层协议栈、`struct net` 命名空间与贯穿全栈的 `struct sk_buff` 之间的协作关系：

```mermaid
flowchart TD
    subgraph S1["用户空间 (User Space)"]
        U1["应用程序 (write / read / socket)"]
        U2["C 标准库 (glibc / socketcall 封装)"]
        U1 --> U2
    end

    subgraph S2["内核网络协议栈 (Kernel Network Stack)"]
        K1["套接字层: struct socket 与 struct sock"]
        K2["传输层 (TCP / UDP): struct proto"]
        K3["网络层 (IPv4 / IPv6): struct packet_type 与路由"]
        K4["网络访问层: dev.c 与 struct net_device"]
        K5["网卡驱动与物理介质 (DMA 环形队列)"]

        K1 -->|"传递 struct sk_buff 指针"| K2
        K2 -->|"传递 struct sk_buff 指针"| K3
        K3 -->|"传递 struct sk_buff 指针"| K4
        K4 -->|"传递 struct sk_buff 指针"| K5
    end

    subgraph S3["网络命名空间 (Linux 2.6.24 struct net)"]
        N1["init_net (默认网络命名空间)"]
        N2["dev_base_head (设备双向链表)"]
        N3["dev_name_head / dev_index_head (哈希表)"]
        N4["loopback_dev (环回设备 lo) 与 proc_net"]
        N1 --> N2
        N1 --> N3
        N1 --> N4
    end

    U2 -->|"系统调用跨越边界"| K1
    N2 -.->|"管理当前命名空间可见设备"| K4
```

### 图 2：`struct sk_buff` 四指针内存布局与 `sk_buff_head` 队列拓扑

`struct sk_buff` 本身只保存元数据和指针，真正的数据包字节流位于它指向的线性数据缓冲区中；同时多个 `sk_buff` 可以通过手工维护的双向循环链表挂载到 `struct sk_buff_head` 等待队列上：

```mermaid
flowchart LR
    subgraph Q1["等待队列头 (struct sk_buff_head)"]
        H["sk_buff_head (qlen / lock / next / prev)"]
    end

    subgraph D1["套接字缓冲区描述符 (struct sk_buff)"]
        SKB["sk_buff (next / prev / dev / sk / len / cb)"]
        P_HEAD["head (缓冲区起始)"]
        P_DATA["data (有效数据起始)"]
        P_TAIL["tail (有效数据末尾)"]
        P_END["end (缓冲区末尾)"]
        P_HDR["mac_header / network_header / transport_header"]
        SKB --- P_HEAD
        SKB --- P_DATA
        SKB --- P_TAIL
        SKB --- P_END
        SKB --- P_HDR
    end

    subgraph B1["线性数据缓冲区 (Linear Data Buffer)"]
        direction LR
        B_HR["Headroom (预留头部空闲区)"]
        B_MAC["MAC 首部 (14B)"]
        B_IP["IP 首部 (20B)"]
        B_TCP["TCP 首部 (20B)"]
        B_PAY["应用层净荷 (Payload)"]
        B_TR["Tailroom (尾部空闲区)"]
        B_SH["struct skb_shared_info (dataref 与 frags)"]

        B_HR --- B_MAC --- B_IP --- B_TCP --- B_PAY --- B_TR --- B_SH
    end

    H -->|"next / prev 双向循环链表"| SKB
    P_HEAD -->|"指向起始"| B_HR
    P_DATA -->|"指向当前层首部"| B_MAC
    P_TAIL -->|"指向净荷末尾"| B_TR
    P_END -->|"指向数据区末尾"| B_SH
    P_HDR -.->|"分别锚定各层首部"| B_IP
```

### 图 3：零拷贝包头封装（TX）与解封装（RX）指针滑动流

发包时 `data` 指针一路向左（低地址）退让，收包时 `data` 指针一路向右（高地址）推进，全程零拷贝：

```mermaid
flowchart TD
    subgraph TX["发送路径: 逐层封装 (TX Path)"]
        T1["1. alloc_skb(): head = data = tail, 留出整块空间"]
        T2["2. skb_reserve(): data 与 tail 同时右移, 预留 Headroom"]
        T3["3. skb_put(): tail 右移, 拷贝用户态应用层 Payload"]
        T4["4. TCP 层 skb_push(20): data 左移 20B, 写入 TCP 首部"]
        T5["5. IP 层 skb_push(20): data 左移 20B, 写入 IP 首部"]
        T6["6. 链路层 skb_push(14): data 左移 14B, 写入 MAC 帧头"]
        T7["7. 网卡 DMA 直接读取 data 到 tail 区间发送"]
        T1 --> T2 --> T3 --> T4 --> T5 --> T6 --> T7
    end

    subgraph RX["接收路径: 逐层剥离 (RX Path)"]
        R1["1. 网卡驱动收包: data 指向 MAC 帧头"]
        R2["2. 链路层 skb_pull(14): data 右移 14B, 交 IP 层"]
        R3["3. IP 层 skb_pull(20): data 右移 20B, 交 TCP 层"]
        R4["4. TCP 层 skb_pull(20): data 右移 20B, 仅剩纯 Payload"]
        R5["5. 放入 sock 接收队列, 等待用户态 read() 取走"]
        R1 --> R2 --> R3 --> R4 --> R5
    end
```

---

## 三、核心数据结构与源码切片精讲（Curated Code Tour）

### 切片 1：`struct sk_buff`、`struct sk_buff_head` 与 64 位偏移优化

> 源码路径：[include/linux/skbuff.h (Linux v2.6.24)](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/skbuff.h)

```c
#if BITS_PER_LONG > 32
#define NET_SKBUFF_DATA_USES_OFFSET 1
#endif

#ifdef NET_SKBUFF_DATA_USES_OFFSET
typedef unsigned int sk_buff_data_t;   /* 64位系统: 4字节偏移量，相对 skb->head */
#else
typedef unsigned char *sk_buff_data_t; /* 32位系统: 4字节直接指针 */
#endif

struct sk_buff_head {
    /* 这两个成员必须在最前面，以与 struct sk_buff 布局对齐 */
    struct sk_buff  *next;
    struct sk_buff  *prev;

    __u32           qlen;   /* 队列中 sk_buff 的数量 */
    spinlock_t      lock;   /* 保护并发入队/出队的自旋锁 */
};

struct sk_buff {
    /* 这两个成员必须在最前面 */
    struct sk_buff      *next;
    struct sk_buff      *prev;

    struct sock         *sk;        /* 所属的传输层套接字 */
    ktime_t             tstamp;     /* 分组到达或发送的时间戳 */
    struct net_device   *dev;       /* 当前处理该分组的网络设备 */
    struct dst_entry    *dst;       /* 路由缓存项，决定下一跳去向 */

    char                cb[48];     /* 控制缓冲区，供各协议层存放私有元数据 */

    unsigned int        len,        /* 分组总长度 (线性区 + 分页区 data_len) */
                        data_len;   /* 非线性分页数据区 (frags) 的长度 */
    __u16               mac_len,
                        hdr_len;
    __u8                local_df:1,
                        cloned:1,   /* 标记该 skb 是否经过 skb_clone 共享数据区 */
                        ip_summed:2,
                        nohdr:1,
                        nfctinfo:3;
    __u8                pkt_type:3, /* PACKET_HOST / BROADCAST / MULTICAST 等 */
                        fclone:2,
                        ipvs_property:1,
                        nf_trace:1;
    __be16              protocol;   /* 链路层看到的以太网协议类型，如 ETH_P_IP */
    void                (*destructor)(struct sk_buff *skb);
    int                 iif;        /* 输入网络设备的接口索引号 (ifindex) */

    sk_buff_data_t      transport_header; /* 传输层首部位置 (TCP/UDP) */
    sk_buff_data_t      network_header;   /* 网络层首部位置 (IP) */
    sk_buff_data_t      mac_header;       /* 链路层首部位置 (MAC) */

    /* 以下成员必须位于结构体末尾，alloc_skb() 依赖此布局 */
    sk_buff_data_t      tail;
    sk_buff_data_t      end;
    unsigned char       *head,
                        *data;
    unsigned int        truesize;   /* 缓冲区总内存开销 (含 struct sk_buff) */
    atomic_t            users;      /* sk_buff 自身的引用计数 */
};
```

#### 核心字段精解

| 字段 | 所属结构 | 作用与设计细节 |
| --- | --- | --- |
| `next` / `prev` | `sk_buff` & `sk_buff_head` | 手工实现的双向循环链表（未复用 `list_head`），把两者都放在结构体最开头，使表头和节点指针可以无缝互转。 |
| `cb[48]` | `sk_buff` | **Control Buffer（控制缓冲区）**。TCP、IP、路由层轮流把自己的临时状态（如 TCP 序列号 `TCP_SKB_CB(skb)`）塞进这 48 字节，避免为每个协议在 `sk_buff` 里加专属字段导致结构体无限膨胀。 |
| `len` / `data_len` | `sk_buff` | `len` 是整个数据包的总字节数；`data_len` 是挂在 `skb_shared_info` 分页数组里的非线性数据长度。因此**线性数据区长度 = `len - data_len`**（常规小包 `data_len == 0`）。 |
| `dev` / `iif` | `sk_buff` | `dev` 指向当前处理分组的网卡设备，路由转发时可能从入网卡切换为出网卡；而 `iif` 始终忠实保留最初接收该包的网卡索引号。 |
| `cloned` / `users` | `sk_buff` | `users` 追踪有多少模块持有该 `sk_buff` 描述符；`cloned` 标记其底层数据区是否与其他 `sk_buff` 共享（真实数据引用计数存在 `end` 紧后的 `skb_shared_info.dataref` 中）。 |
| `transport_header` 等 | `sk_buff` | 配合 `skb_transport_header(skb)`、`tcp_hdr(skb)`、`ip_hdr(skb)` 等内联辅助函数屏蔽 32/64 位差异。在 64 位下计算方式为 `return skb->head + skb->transport_header;`。 |

---

### 切片 2：四指针滑动原语与克隆/拷贝权衡

> 源码路径：[include/linux/skbuff.h](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/skbuff.h) 与 [net/core/skbuff.c (Linux v2.6.24)](https://elixir.bootlin.com/linux/v2.6.24/source/net/core/skbuff.c)

```c
/* include/linux/skbuff.h: 预留头部空间，仅在缓冲区为空时调用 */
static inline void skb_reserve(struct sk_buff *skb, int len)
{
    skb->data += len;
    skb->tail += len;
}

/* 查询头部与尾部剩余可用字节数 */
static inline unsigned int skb_headroom(const struct sk_buff *skb)
{
    return skb->data - skb->head;
}

static inline int skb_tailroom(const struct sk_buff *skb)
{
    return skb_is_nonlinear(skb) ? 0 : skb->end - skb->tail;
}

/* net/core/skbuff.c: 在尾部追加数据 (如写入应用层净荷) */
unsigned char *skb_put(struct sk_buff *skb, unsigned int len)
{
    unsigned char *tmp = skb_tail_pointer(skb);
    SKB_LINEAR_ASSERT(skb);
    skb->tail += len;
    skb->len  += len;
    if (unlikely(skb->tail > skb->end))
        skb_over_panic(skb, len, current_text_addr());
    return tmp; /* 返回旧 tail，调用者直接往此地址 memcpy 净荷 */
}

/* net/core/skbuff.c: 在头部扩展空间 (如封装 TCP/IP/MAC 首部) */
unsigned char *skb_push(struct sk_buff *skb, unsigned int len)
{
    skb->data -= len;
    skb->len  += len;
    if (unlikely(skb->data < skb->head))
        skb_under_panic(skb, len, current_text_addr());
    return skb->data; /* 返回新 data，调用者直接往此地址写入协议首部 */
}

/* include/linux/skbuff.h: 从头部剥离已解析的协议首部 */
static inline unsigned char *__skb_pull(struct sk_buff *skb, unsigned int len)
{
    skb->len -= len;
    BUG_ON(skb->len < skb->data_len);
    return skb->data += len;
}
```

#### 逐步解析与克隆策略对比

注意 `skb_push()` 和 `skb_put()` 里的防御性检查：如果开发者忘了预留足够的 `headroom` 导致 `skb->data < skb->head`，内核会直接触发 `skb_under_panic()` 报错，防止越界踩坏相邻内存；同样 `tail > end` 会触发 `skb_over_panic()`。

当多路代码需要并发处理同一个数据包时，内核提供了三种不同成本的复制原语：

| 函数 | 复制了什么？ | 共享了什么？ | 典型适用场景 |
| --- | --- | --- | --- |
| `skb_clone()` | 仅复制 `struct sk_buff` 描述符（约 200 字节），将原/新 `skb->cloned = 1` 并递增 `dataref` | 共享整个线性数据区与非线性分页区 | `tcpdump` 抓包、多协议嗅探、只读分发（开销最小） |
| `pskb_copy()` | 复制 `struct sk_buff` + **线性数据区**（含各层协议首部） | 共享非线性分页区（`skb_shared_info.frags` 里的净荷页） | 仅需修改 IP/TCP 首部（如 NAT、路由转发），不碰应用层大块净荷 |
| `skb_copy()` | 复制 `struct sk_buff` + 线性数据区 + 所有非线性分页数据 | 无共享（完全独立副本） | 需要修改应用层净荷内容的深度包处理（开销最大） |

---

### 切片 3：Linux 2.6.24 网络命名空间基础设施（`struct net`）

> 源码路径：[include/net/net_namespace.h (Linux v2.6.24)](https://elixir.bootlin.com/linux/v2.6.24/source/include/net/net_namespace.h)

```c
struct net {
    atomic_t            count;          /* 引用计数，归零时销毁该命名空间 */
    struct list_head    list;           /* 链入全局链表 net_namespace_list */

    struct proc_dir_entry *proc_net;      /* 对应 /proc/net */
    struct proc_dir_entry *proc_net_stat; /* 对应 /proc/net/stat */
    struct proc_dir_entry *proc_net_root; /* 当前命名空间的 /proc 根 */

    struct net_device   *loopback_dev;  /* 每个命名空间独立的环回设备 lo */

    struct list_head    dev_base_head;  /* 本命名空间所有网络设备的链表 */
    struct hlist_head   *dev_name_head; /* 按设备名哈希的设备查找表 */
    struct hlist_head   *dev_index_head;/* 按接口索引 ifindex 哈希的查找表 */
};

/* 子系统注册的命名空间生命周期钩子 */
struct pernet_operations {
    struct list_head list;
    int (*init)(struct net *net);  /* 创建新命名空间时调用 */
    void (*exit)(struct net *net); /* 销毁命名空间时调用 */
};
```

#### 架构解读
在单机非容器环境下，全局静态变量 `init_net` 就是唯一的默认网络命名空间。每当用户通过 `clone(CLONE_NEWNET)` 创建新网络命名空间时，内核会分配一个新的 `struct net` 节点加入 `net_namespace_list`，并遍历 `pernet_list` 链表，依次执行各网络子系统通过 `register_pernet_subsys()` 注册的 `init()` 回调（例如为新空间自动创建专属的 `lo` 环回设备和独立的 `/proc/net` 视图）。当所有引用通过 `put_net()` 归零后，再逆向触发 `exit()` 回调完成清理。

---

## 四、本机终端小观察（Zero-Setup Hands-on Peek）

### 实验 1：观察当前网络命名空间中的接口、MTU 与收发包计数

在终端运行只读命令 `ip -s link show`，可以直接看到当前 `struct net` 命名空间里 `dev_base_head` 维护的所有网络设备（含接口索引 `iif`、最大传输单元 `MTU`、队列长度 `qlen` 以及收发包统计）：

```bash
ip -s link show
```

代表性输出如下：

```text
1: lo: <LOOPBACK,UP,LOWER_UP> mtu 65536 qdisc noqueue state UNKNOWN mode DEFAULT group default qlen 1000
    link/loopback 00:00:00:00:00:00 brd 00:00:00:00:00:00
    RX:  bytes packets errors dropped  missed   mcast
      77551076   60780      0       0       0       0
    TX:  bytes packets errors dropped carrier collsns
      77551076   60780      0       0       0       0
2: eno1: <NO-CARRIER,BROADCAST,MULTICAST,UP> mtu 1500 qdisc mq state DOWN mode DEFAULT group default qlen 1000
    link/ether 1c:83:41:30:12:74 brd ff:ff:ff:ff:ff:ff
    RX:  bytes packets errors dropped  missed   mcast
             0       0      0       0       0       0
    TX:  bytes packets errors dropped carrier collsns
             0       0      0       0       0       0
```

观察要点：
- 最左侧的数字 `1:`、`2:` 就是 `struct sk_buff.iif` 记录的接口索引号（`ifindex`），内核在 `struct net.dev_index_head` 哈希表中正是用它做 `O(1)` 查找；
- `lo` 对应 `struct net.loopback_dev`，纯软件环回没有物理线缆帧长限制，因此 MTU 远大于物理以太网的 `1500` 字节；
- 以太网 `mtu 1500` 指的是 IP 层及以上的最大净荷长度，不含 14 字节以太网 MAC 帧头，因此驱动分配接收 `sk_buff` 时需要额外加上链路层首部与对齐空间。

> [!NOTE]
> 在现代 64 位 Linux（如 5.x/6.x 内核）上，`ip -s link show` 会额外显示 `altname`（可预测网卡别名）以及 `missed` 丢包列，且 `lo` 的默认 MTU 已从早期 2.6 的 16436 提升至 65536，但其底层仍对应 `struct net` 中的网络设备链表与 `struct sk_buff` 收发统计模型。

### 实验 2：手工推演 `head / data / tail / end` 字节偏移全流程

假设内核为发送 `"Hello World"`（11 字节）分配了一块 **256 字节** 的线性缓冲区（偏移范围 `0 ~ 256`），让我们一步步追踪四个指针和 `len`、`headroom`、`tailroom` 的精确数值变化：

| 步骤 | 内核操作 | `head` | `data` | `tail` | `end` | `skb->len` | `headroom` | `tailroom` | 说明 |
| --- | --- | :---: | :---: | :---: | :---: | :---: | :---: | :---: | --- |
| 1 | `alloc_skb(256, GFP_KERNEL)` | `0` | `0` | `0` | `256` | `0` | `0` | `256` | 刚分配完，缓冲区为空 |
| 2 | `skb_reserve(skb, 64)` | `0` | `64` | `64` | `256` | `0` | `64` | `192` | 为 MAC(14)+IP(20)+TCP(20)+对齐 预留 64B 头部空间 |
| 3 | `skb_put(skb, 11)` | `0` | `64` | `75` | `256` | `11` | `64` | `181` | 拷贝 `"Hello World"` 到 `[64..75)` |
| 4 | `skb_push(skb, 20)` | `0` | `44` | `75` | `256` | `31` | `44` | `181` | 写入 20B TCP 首部到 `[44..64)`，`transport_header = 44` |
| 5 | `skb_push(skb, 20)` | `0` | `24` | `75` | `256` | `51` | `24` | `181` | 写入 20B IPv4 首部到 `[24..44)`，`network_header = 24` |
| 6 | `skb_push(skb, 14)` | `0` | `10` | `75` | `256` | `65` | `10` | `181` | 写入 14B MAC 首部到 `[10..24)`，`mac_header = 10` |

看看最终结果：`"Hello World"` 从第 3 步被放进 `[64..75)` 后，**一个字节都没有挪动过**！网卡 DMA 最终只需把 `[10..75)` 这 65 字节一口气发出去即可。

---

## 五、双书伴读导航（Dual-Book Reading Guide）

- **主干必读**（《深入 Linux 内核架构》第 12 章）
  - **12.1 互联的计算机** & **12.2 ISO/OSI 和 TCP/IP 参考模型**：快速回顾四层模型与图 12-1。
  - **12.4 网络实现的分层模型**：重点看**图 12-3**（内核数据结构与四层模型的映射关系）和**图 12-5**（以太网帧中的多层首部嵌套）。
  - **12.5 网络命名空间**：重点阅读 `struct net` 与 `struct pernet_operations` 的定义及 `init_net` 机制。
  - **12.6 套接字缓冲区**（含 **12.6.1 使用套接字缓冲区管理数据**、**12.6.2 管理套接字缓冲区数据**）：**本课最核心精读区间**！仔细对照**图 12-6**（指针关联）、**图 12-7**（跨层包头封装）、**表 12-1**（标准操作函数）、**图 12-8**（`sk_buff_head` 双链表）以及 64 位 `sk_buff_data_t` 偏移量技巧。
- **初读可略过**
  - **12.3.2 使用套接字** 中完整的 echo 客户端/服务器用户态 C 代码（如果你熟悉基础 socket 编程可跳过）；
  - **12.5** 中提及的 2.6.25 后续协议命名空间成员（如 `netns_ipv4`）的过渡性说明，初读只需理解 `struct net` 的隔离思想即可。
- **底层补漏**
  - 《深入理解 Linux 内核（第 3 版）》未单独设章讲解网络协议栈（该书重点覆盖进程、内存、中断、同步、块设备与文件系统），因此第 12 章网络子系统全程以《深入 Linux 内核架构》作为主干精读教材。

---

## 六、自测思考题（Checkpoints）

### 思考题 1：如果路由转发后突然要加一个隧道头，发现 `headroom` 不够了怎么办？

在常规发包路径中，内核会提前通过 `skb_reserve()` 预留足够大的 `headroom`。但如果数据包经过路由决策后，被送入一个 GRE 或 IP-in-IP 隧道接口，需要在已有 IP 头前再套一层外层 IP 头 + 隧道头，此时剩余的 `skb_headroom(skb)` 可能小于所需长度。直接调用 `skb_push()` 会发生什么？内核如何优雅兜底？

<details>
<summary>💡 点击展开参考解析</summary>

如果直接调用 `skb_push()`，`skb->data -= len` 会导致 `skb->data < skb->head`，触发 `skb_under_panic()` 导致内核崩溃（Kernel Panic），以防止越界覆盖数据区之前的内核堆元数据。

因此，任何可能在常规预留之外额外封装包头的隧道驱动或协议代码，在调用 `skb_push()` 之前都必须先检查 `skb_headroom(skb) < needed_len`。一旦空间不足，内核会走**慢路径兜底**：调用 `skb_realloc_headroom()`（底层调用 `pskb_expand_head()`），重新分配一块带有更大 `headroom` 的线性缓冲区，把原有数据搬运过去并更新 `head`/`data`/`tail`/`end` 及各层 header 偏移量。虽然这次触发了内存拷贝，但只发生在极少数隧道封装或头部预估不足的异常分支，确保了 99% 的常规路径依然保持零拷贝。

</details>

### 思考题 2：为什么 64 位系统把 `tail`/`end`/`*_header` 改成 4 字节偏移量，却不把 `head` 和 `data` 也改成偏移量？

Linux 2.6.24 在 64 位平台上将 `sk_buff_data_t` 定义为 `unsigned int`（4 字节），成功为每个 `struct sk_buff` 省下了 20 字节。为什么不干脆把 `head` 和 `data` 也变成偏移量呢？

<details>
<summary>💡 点击展开参考解析</summary>

原因有两点：
1. **`head` 是偏移量的基准地址（Base Pointer）**：没有一个 64 位的真实虚拟地址作为基址，所有相对偏移量都无法还原出内存地址，所以 `head` 必须是完整的 8 字节指针 `unsigned char *`。
2. **`data` 是网络栈最高频访问的热路径指针**：几乎每一层协议解析字段、校验和计算、拷贝净荷都要直接解引用 `skb->data`。如果把 `data` 也存成偏移量，每次访问都要多做一次 `skb->head + skb->data` 加法运算，得不偿失；保留 `data` 为直接指针，换取热路径零额外计算开销，是典型的**空间与时间权衡**。同时 4 字节无符号整数最大可表示 4 GiB 偏移，而单个网络分组远不可能达到 4 GiB，因此另外 5 个字段使用偏移量绝对安全。

</details>

### 思考题 3：运行 `tcpdump` 抓包时，为什么内核调用 `skb_clone()` 而不是 `skb_copy()`？如果随后 NAT 模块要修改 IP 头怎么办？

当你在生产服务器执行 `tcpdump -i eth0` 时，内核需要把网卡收到的每个包同时送给正常 TCP/IP 协议栈和 `AF_PACKET` 抓包套接字。为什么内核使用 `skb_clone()`？如果此时防火墙的 NAT 规则需要改写这个包的源 IP 地址，会不会把 `tcpdump` 看到的原始数据也改坏？

<details>
<summary>💡 点击展开参考解析</summary>

1. **为什么用 `skb_clone()`**：`tcpdump` 只需要**只读**地把包内容拷给用户态，正常协议栈在多数场景下也只读包头并滑动自己的 `data` 指针。使用 `skb_clone()` 只分配一个新的 `struct sk_buff` 描述符（大约 200 字节），把原 `skb` 和克隆 `skb` 的 `cloned` 标志都置为 `1`，并把数据区末尾 `skb_shared_info.dataref` 引用计数加 1。两个 `sk_buff` 可以各自独立地调用 `skb_pull()` 滑动自己的 `data` 指针，而完全不拷贝底层数据，避免抓包把服务器内存带宽拖垮。
2. **NAT 要修改 IP 头时的写时拷贝保护**：在 Linux 网络栈中，任何打算**就地修改**数据包内容的模块（如 Netfilter NAT 修改 IP 地址和校验和），都必须先调用 `skb_make_writable()`（或 `skb_cow()`）。该函数会检查 `skb_cloned(skb)`：一旦发现数据区正被共享，就自动触发 `pskb_copy()` / `pskb_expand_head()`，为当前 `skb` 单独复制出一份私有的线性缓冲区，并递减旧缓冲区的 `dataref`。这样 NAT 可以放心修改自己的私有副本，而 `tcpdump` 看到的依然是原汁原味的原始数据包。

</details>

---

> 📚 **课程导航**：[上一课：11-1 扩展属性与 POSIX ACL](../ch11-xattr-and-acl/11-1-xattr-and-posix-acl.md) | [返回总目录](../../README.md) | [下一课：12-2 链路层与 NAPI 轮询](./12-2-netdevice-and-napi.md)

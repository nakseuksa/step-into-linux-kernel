> 📚 **课程导航**：[上一课：12-1 sk_buff 零拷贝设计](./12-1-sk-buff-zero-copy.md) | [返回总目录](../../README.md) | [下一课：12-3 IPv4 路由与 Netfilter](./12-3-ipv4-routing-and-netfilter.md)

# 12-2 链路层收包风暴防御：从硬中断到 NAPI 轮询机制

> **预计阅读时间**：25 分钟 ｜ **内核版本基准**：`Linux 2.6.24` ｜ **核心关键词**：`struct net_device`、`struct napi_struct`、中断活锁（Receive Livelock）、`NET_RX_SOFTIRQ`、`net_rx_action`、`netif_receive_skb`、`ptype_base`、`dev_queue_xmit`、Qdisc

---

## 一、核心矛盾与设计取舍（Why Before How）

上一课我们看到，网络协议栈各层用 `struct sk_buff` 实现了近乎零拷贝的“拆包/封包”传递。但数据包在进入 IP 层和 TCP 层之前，必须先跨过最凶险的一道关卡：**从物理网卡进入内核内存**。

### 1. 朴素思路：每来一个帧，敲一次硬中断

在早期的 10 Mbps / 100 Mbps 以太网时代，Linux 采用的是最直观的**纯中断驱动模型（传统收包 API）**：
1. 网卡收到一个以太网帧，通过 DMA 写入主存后，立刻向 CPU 拉起一次硬件中断（IRQ）。
2. CPU 停下手头工作，跳进网卡驱动的中断处理程序（顶半部），分配并填充 `sk_buff`，调用通用入口 `netif_rx()`，把包塞进当前 CPU 的等待队列 `softnet_data.input_pkt_queue`。
3. `netif_rx()` 标记 `NET_RX_SOFTIRQ` 软中断待执行，退出硬中断上下文。
4. 稍后内核在软中断上下文中运行 `net_rx_action()`，逐个把包从队列取出，上送 IP/TCP 协议栈，最终唤醒等待在 `recv()` 上的用户进程。

在低速网络下，这套设计简单高效：前一个数据包还没走完协议栈，下一个帧根本没到，CPU 游刃有余。

### 2. 高速网络下的灾难：中断活锁（Receive Livelock）

当网卡升级到千兆（1 Gbps）乃至万兆（10 Gbps）时，物理极限发生了质变：按照最小 64 字节以太网帧（加上前导码与帧间隔共 84 字节）计算，千兆线速可达 **148 万包/秒**，万兆线速更是高达 **1488 万包/秒**——平均每不到 0.7 微秒就有一个帧拍在网卡上！

如果继续沿用“一帧一中断”，系统会瞬间跌入著名的**中断活锁（Receive Livelock）**：
- **硬中断优先级碾压一切**：CPU 刚处理完一个硬中断、准备进入 `NET_RX_SOFTIRQ` 消费队列里的包，下一个硬中断立刻抢占进来。
- **有效吞吐归零**：CPU 100% 的算力都花在保存/恢复现场、响应硬中断、往已经爆满的 `input_pkt_queue` 里塞包并丢弃新包上；软中断和用户态业务进程连 1% 的时间片都抢不到，整台机器对外彻底假死。
- **无意义的“旧闻”通知**：队列里明明已经积压了成百上千个待处理的包，网卡再发新中断告诉内核“又有包来了”，根本没有提供任何新信息，纯粹是在火上浇油。

### 3. Linux 2.6 的破局之道：NAPI 混合收包机制

既然纯中断扛不住高负载，那干脆改成纯轮询（Polling）行不行？也不行——网络空闲时 CPU 死循环轮询网卡寄存器会白白烧干算力，而且会拖慢空闲时的首次响应延迟。

Linux 2.6 引入的 **NAPI（New API）** 给出了教科书级的工程折中：**低负载用中断保延迟，高负载切轮询抗风暴，定量预算防饿死**。

| 维度 | 传统纯中断 API | 纯轮询方案 | Linux 2.6 NAPI 混合模型 |
| :--- | :--- | :--- | :--- |
| **低负载延迟** | 极低（即时触发 IRQ） | 较高（受轮询周期影响） | **极低**（首个帧由 IRQ 立即唤醒） |
| **高负载抗风暴** | 极差（触发中断活锁） | 好（无中断开销） | **极好**（临时关 Rx IRQ，批量拉取） |
| **空闲 CPU 开销** | 几乎为 0 | 极高（空转浪费算力） | **几乎为 0**（抽干队列后自动恢复 IRQ） |
| **过载丢包位置** | 内核队列满后才丢（白费 DMA 和内存） | 网卡硬件环形缓冲满直接丢 | **网卡硬件 Rx Ring 直接早丢（Early Drop）** |

NAPI 要求网卡硬件满足两个前提条件：
1. **具备多帧缓存能力**：例如内存中的 DMA 环形缓冲区（Rx Ring），能在关闭中断期间暂存后续到达的帧。
2. **支持独立开关 Rx 中断**：关闭接收（Rx）中断时，不影响发送完成（Tx）等其他硬件中断。

更精妙的是，Linux 2.6 还把**传统非 NAPI 驱动统一嫁接到了 NAPI 框架上**：每个 CPU 的 `softnet_data` 自带一个虚拟的 `backlog` 轮询对象，调用 `netif_rx()` 入队时，本质上是把这个虚拟对象挂上 NAPI 轮询链表，由统一的 `net_rx_action()` 调度 `process_backlog()` 消费。

---

## 二、全景可视化图解（Mermaid Visual Map）

### 1. 网络设备、NAPI 轮询表与协议分发拓扑

```mermaid
flowchart LR
    subgraph NS["网络命名空间 (struct net)"]
        NET_LIST["dev_base_head 链表"]
        NET_HASH["dev_name_head / dev_index_head 哈希表"]
    end

    subgraph DEV["网络设备与驱动私有区"]
        ND["struct net_device (eth0, mtu, hard_start_xmit)"]
        PRIV["驱动私有结构体 (struct nic)"]
        NAPI["内嵌 struct napi_struct (poll_list, weight, poll)"]
        ND -->|"netdev_priv()"| PRIV
        PRIV -->|"包含成员"| NAPI
    end

    subgraph CPU["每 CPU 接收引擎 (struct softnet_data)"]
        PLIST["poll_list 双向循环链表"]
        BACKLOG["伪设备 backlog (poll = process_backlog)"]
        INQ["input_pkt_queue (传统驱动队列)"]
        PLIST -->|"挂载活跃 NAPI"| NAPI
        PLIST -->|"兼容传统驱动"| BACKLOG
        BACKLOG -->|"出队消费"| INQ
    end

    subgraph PROTO["协议层分发表 (net/core/dev.c)"]
        PALL["ptype_all 链表 (tcpdump 等抓包工具)"]
        PBASE["ptype_base[16] 哈希桶 (按 protocol 散列)"]
        PT_IP["struct packet_type (ETH_P_IP: ip_rcv)"]
        PT_ARP["struct packet_type (ETH_P_ARP: arp_rcv)"]
        PBASE --> PT_IP
        PBASE --> PT_ARP
    end

    NET_LIST --> ND
    NET_HASH --> ND
    NAPI -->|"poll() 调用 netif_receive_skb()"| PALL
    NAPI -->|"按协议号分发"| PBASE
```

### 2. NAPI 收包状态机与双预算（Weight / Budget）控制流

```mermaid
flowchart TD
    A["以太网帧写入网卡 DMA Rx Ring"] --> B["网卡拉起硬件 Rx IRQ"]
    B --> C["驱动顶半部: netif_rx_schedule_prep() 置 NAPI_STATE_SCHED"]
    C --> D["临时关闭网卡 Rx 硬中断"]
    D --> E["__netif_rx_schedule(): 挂入 softnet_data.poll_list 并触发 NET_RX_SOFTIRQ"]
    E --> F["软中断入口: net_rx_action() (初始化全局 budget=300, 记录 start_time)"]
    F --> G{"poll_list 非空?"}
    G -->|"否"| Z["退出软中断，CPU 恢复调度用户进程"]
    G -->|"是"| H["取队首 napi_struct，调用 work = poll(n, weight)"]
    H --> I["驱动 poll 循环收包，调用 netif_receive_skb() 上送协议栈"]
    I --> J{"单设备是否抽干: work 小于 weight?"}
    J -->|"是 (Rx Ring 已空)"| K["驱动调 netif_rx_complete() 移出链表，再重开网卡 Rx IRQ"]
    J -->|"否 (work == weight)"| L["该设备移至 poll_list 队尾 (Round-Robin 公平轮转)"]
    K --> M["全局 budget 减去 work"]
    L --> M
    M --> N{"全局 budget 耗尽 或 耗时超过 1 jiffy?"}
    N -->|"否"| G
    N -->|"是 (防软中断饿死用户态)"| O["重新触发 NET_RX_SOFTIRQ (留待下次或 ksoftirqd)"]
    O --> Z
```

---

## 三、核心数据结构与源码切片精讲（Curated Code Tour）

### 切片 1：`struct net_device` 与 2.6.24 独立的 `struct napi_struct`

在 Linux 2.6.24 之前，`poll` 函数指针和 `weight` 曾直接塞在庞大的 `struct net_device` 内部；但在多队列网卡兴起后，一块物理网卡需要多个独立的接收队列并行轮询。因此 **Linux 2.6.24 做了一次里程碑式的重构**：将 NAPI 状态彻底抽离为独立的 `struct napi_struct`。

> 源码路径：[`include/linux/netdevice.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/netdevice.h)（Linux `v2.6.24` 精简切片）

```c
/* 1. 2.6.24 全新独立的 NAPI 轮询上下文，通常嵌入驱动私有结构体中 */
struct napi_struct {
    struct list_head    poll_list;   /* 挂入每 CPU softnet_data->poll_list */
    unsigned long       state;       /* NAPI_STATE_SCHED / NAPI_STATE_DISABLE */
    int                 weight;      /* 单次 poll 最大处理包数 (千兆/万兆通常为 64) */
    int                 (*poll)(struct napi_struct *, int);
};

/* 2. 网络设备核心抽象（原定义超 200 行，此处提取链路层主干） */
struct net_device {
    char                name[IFNAMSIZ];     /* 接口名，如 eth0、lo */
    struct hlist_node   name_hlist;         /* 按名称散列节点 */
    struct list_head    dev_list;           /* 串入所属命名空间的 dev_base_head */
    int                 ifindex;            /* 命名空间内唯一接口索引 */

    unsigned int        mtu;                /* 最大传输单元，以太网默认 1500 */
    unsigned short      type;               /* 硬件类型，如 ARPHRD_ETHER */
    unsigned char       dev_addr[MAX_ADDR_LEN]; /* MAC 地址 */

    const struct header_ops *header_ops;    /* 硬件首部构造/解析，如 eth_header */
    int  (*open)(struct net_device *dev);   /* ifconfig up 时申请 IRQ/DMA */
    int  (*stop)(struct net_device *dev);   /* ifconfig down 时释放资源 */
    int  (*hard_start_xmit)(struct sk_buff *skb, struct net_device *dev);
    struct net_device_stats* (*get_stats)(struct net_device *dev);

    struct Qdisc        *qdisc;             /* 发包排队规则（QoS 与流量整形） */
    struct net          *nd_net;            /* 所属网络命名空间 */
};

/* 3. 每 CPU 软中断接收数据（无需加锁，每 CPU 独享） */
struct softnet_data {
    struct list_head    poll_list;          /* 当前 CPU 待轮询的 napi_struct 链表 */
    struct sk_buff_head input_pkt_queue;    /* 传统非 NAPI 驱动的收包队列 */
    struct napi_struct  backlog;            /* 兼容传统驱动的虚拟 NAPI 对象 */
};
```

**关键结构与注册机制解读**：

| 结构体 / 接口 | 核心职责与设计巧思 |
| :--- | :--- |
| `alloc_etherdev(sizeof_priv)` | 一次性分配 `net_device` 和紧跟其后的驱动私有数据区，并调用 `ether_setup()` 填充以太网默认属性（如 `mtu = 1500`、`header_ops`）。驱动通过 `netdev_priv(dev)` 零开销定位私有区。 |
| `register_netdev(dev)` | 分配唯一 `ifindex`、检查设备特性标志 `NETIF_F_*`、创建 `/sys/class/net/<name>` sysfs 节点，并将设备插入当前 `struct net` 命名空间的链表与名称/索引双哈希表。 |
| `netif_napi_add(dev, napi, poll, weight)` | 网卡初始化时注册 NAPI 回调。10/100M 网卡 `weight` 常设为 16，千兆/万兆设为 64（且不能超过硬件 Rx Ring 容量）。 |
| `container_of(napi, struct nic, napi)` | 内核轮询时只传入 `napi_struct *`，驱动借助第 1 章学过的 `container_of` 宏反查出外层私有结构体 `struct nic`，从而拿到网卡寄存器和 DMA 环形队列地址。 |

---

### 切片 2：驱动侧两段式接力与 `net_rx_action()` 双预算主循环

理解 NAPI 的精髓，必须把**网卡驱动**与**内核通用层 `net/core/dev.c`** 拼在一起看。下面先看驱动侧的经典实现模板，再看内核软中断主循环。

> 源码路径：[`net/core/dev.c`](https://elixir.bootlin.com/linux/v2.6.24/source/net/core/dev.c)（Linux `v2.6.24` 精简切片）

```c
/* --- A. 驱动侧：硬中断顶半部（只做调度，绝不在此解包！） --- */
static irqreturn_t nic_intr(int irq, void *dev_id)
{
    struct net_device *netdev = dev_id;
    struct nic *nic = netdev_priv(netdev);

    /* 1. 原子测试并置位 NAPI_STATE_SCHED，防止重复挂载 */
    if (likely(netif_rx_schedule_prep(netdev, &nic->napi))) {
        nic_disable_rx_irq(nic);                 /* 2. 临时关闭网卡 Rx 中断 */
        __netif_rx_schedule(netdev, &nic->napi); /* 3. 挂入 poll_list 并拉起 NET_RX_SOFTIRQ */
    }
    return IRQ_HANDLED;
}

/* --- B. 驱动侧：软中断轮询回调 --- */
static int nic_poll(struct napi_struct *napi, int budget)
{
    struct nic *nic = container_of(napi, struct nic, napi);
    int work_done = nic_rx_drain_ring(nic, budget); /* 最多收 budget 个包并调 netif_receive_skb */

    if (work_done < budget) {
        /* 硬件 Rx Ring 已抽干！顺序极其关键：先移出链表，再开中断 */
        netif_rx_complete(nic->netdev, napi);
        nic_enable_rx_irq(nic);
    }
    return work_done;
}

/* --- C. 内核通用层：NET_RX_SOFTIRQ 的入口函数 net_rx_action() --- */
static void net_rx_action(struct softirq_action *h)
{
    struct list_head *list = &__get_cpu_var(softnet_data).poll_list;
    unsigned long start_time = jiffies;
    int budget = netdev_budget; /* 全局预算，默认 300，可通过 sysctl 调整 */

    local_irq_disable();
    while (!list_empty(list)) {
        struct napi_struct *n;
        int work = 0, weight;

        /* 双重防饿死护栏：全局包数耗尽 或 运行超过时间片，立刻让出 CPU */
        if (unlikely(budget <= 0 || time_after(jiffies, start_time + 1)))
            goto softnet_break;

        local_irq_enable(); /* 轮询主体在开硬中断状态下执行，不阻塞其他外设 */
        n = list_entry(list->next, struct napi_struct, poll_list);
        weight = n->weight;

        /* 调用驱动 poll()，传入该设备的单次配额 weight */
        if (test_bit(NAPI_STATE_SCHED, &n->state))
            work = n->poll(n, weight);

        budget -= work;
        local_irq_disable();

        /* 若配额全部用完，说明该网卡还有积压包，移到队尾让其他网卡公平轮询 */
        if (unlikely(work == weight)) {
            if (unlikely(napi_disable_pending(n)))
                __napi_complete(n);
            else
                list_move_tail(&n->poll_list, list);
        }
    }
out:
    local_irq_enable();
    return;

softnet_break:
    __get_cpu_var(netdev_rx_stat).time_squeeze++; /* 记录一次预算/时间片耗尽事件！ */
    __raise_softirq_irqoff(NET_RX_SOFTIRQ);       /* 重新拉起软中断，留待下次继续 */
    goto out;
}
```

**逐行精讲**：
1. **为什么 `net_rx_action()` 里要反复 `local_irq_disable()` / `local_irq_enable()`？**
   操作 `softnet_data.poll_list` 链表头时必须关本地硬中断，防止同一 CPU 上其他网卡的硬中断（`__netif_rx_schedule`）并发修改 `poll_list`；而在真正耗时的 `n->poll()` 期间必须保持开中断，避免系统时钟中断和磁盘中断被长时间屏蔽。
2. **两级预算的精妙分工**：
   - `weight`（设备级配额，默认 64）：保证同一 CPU 上有多块网卡时，高速网卡不会把低速网卡饿死；若 `work == weight`，`list_move_tail()` 实现严格的轮转调度（Round-Robin）。
   - `netdev_budget`（全局总预算，默认 300）与 `jiffies` 时间墙：保证整个网络收包软中断不会霸占 CPU 过久，一旦触发 `softnet_break`，立刻累加 `time_squeeze` 计数器、重新标记 `NET_RX_SOFTIRQ`（在多次重试后内核 `do_softirq()` 会将其转交给低优先级的 `ksoftirqd` 线程），从而彻底消灭中断活锁！

---

### 切片 3：协议分发 `netif_receive_skb()` 与发包路径 `dev_queue_xmit()`

驱动在 `poll()` 里把每个以太网帧封装成 `sk_buff`、并用 `eth_type_trans()` 剥离 14 字节以太网首部、填好 `skb->protocol` 后，就会交给 `netif_receive_skb()` 进入网络层；而发包方向则经由 `dev_queue_xmit()` 落到驱动的 `hard_start_xmit()`。

> 源码路径：[`net/core/dev.c`](https://elixir.bootlin.com/linux/v2.6.24/source/net/core/dev.c) 与 [`include/linux/netdevice.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/netdevice.h)（Linux `v2.6.24` 精简切片）

```c
/* 协议处理器描述符：每种三层协议（IPv4/IPv6/ARP）通过 dev_add_pack() 注册一个实例 */
struct packet_type {
    __be16              type;  /* 协议号，如 htons(ETH_P_IP) 或 htons(ETH_P_ALL) */
    struct net_device   *dev;  /* NULL 表示监听所有网卡 */
    int (*func)(struct sk_buff *, struct net_device *,
                struct packet_type *, struct net_device *);
    struct list_head    list;  /* 挂入 ptype_all 或 ptype_base[hash] */
};

/* 收包总分发枢纽：从链路层跃迁至网络层 */
int netif_receive_skb(struct sk_buff *skb)
{
    struct packet_type *ptype, *pt_prev = NULL;
    __be16 type = skb->protocol;

    /* 1. 先遍历通配链表 ptype_all（如 tcpdump 的 PF_PACKET 套接字） */
    list_for_each_entry_rcu(ptype, &ptype_all, list) {
        if (!ptype->dev || ptype->dev == skb->dev) {
            if (pt_prev)
                deliver_skb(skb, pt_prev, orig_dev); /* 内部 atomic_inc(&skb->users) */
            pt_prev = ptype;
        }
    }

    /* 2. 再按协议号低 4 位哈希查找 ptype_base[16]（IPv4 对应 ip_rcv，ARP 对应 arp_rcv） */
    list_for_each_entry_rcu(ptype, &ptype_base[ntohs(type) & 15], list) {
        if (ptype->type == type && (!ptype->dev || ptype->dev == skb->dev)) {
            if (pt_prev)
                deliver_skb(skb, pt_prev, orig_dev);
            pt_prev = ptype;
        }
    }

    /* 3. 最后一个匹配者直接调用，省去一次 skb 引用计数递增与释放开销！ */
    if (pt_prev)
        return pt_prev->func(skb, skb->dev, pt_prev, orig_dev);

    kfree_skb(skb);
    return NET_RX_DROP;
}
```

> [!TIP]
> **细节里的极致优化：`pt_prev` 延迟派发技巧**
> 你可能注意到 `netif_receive_skb()` 并不是找到一个 `ptype` 就立刻调用，而是先暂存在 `pt_prev` 里，等找到**下一个**匹配项时才调用 `deliver_skb()`（增加 `skb->users` 引用计数）。这样，在绝大多数“只有 IPv4 一个处理器匹配且没开 `tcpdump`”的常规路径下，循环结束时直接 `return pt_prev->func(...)`，**连一次原子引用计数加减都省掉了**！

再看**发包路径 `dev_queue_xmit()`**：
当 IP 层查完路由、填充好 MAC 首部后，并不会直接调用网卡驱动的 `dev->hard_start_xmit()`，而是统一调用 `net/core/dev.c` 中的 `dev_queue_xmit(skb)`：
1. **带队列规则（Qdisc）的物理网卡**：数据包先通过 `q->enqueue(skb, q)` 排入该设备的 **Qdisc（Queueing Discipline，默认是三波段优先级队列 `pfifo_fast`）**，再调用 `qdisc_run(dev)` 尝试出队并交给 `dev->hard_start_xmit()` 发送。若网卡硬件发送环已满（驱动返回 `NETDEV_TX_BUSY`），包会安全留在 Qdisc 里，稍后由网卡发完触发 Tx 中断、再借 `NET_TX_SOFTIRQ` 软中断继续发送。
2. **无队列的虚拟设备（如 `lo` 环回口）**：没有 Qdisc，直接跳过排队调用 `dev_hard_start_xmit()`，把包重新塞回本机收包路径。

---

## 四、本机终端小观察（Zero-Setup Hands-on Peek）

不需要安装任何工具，在你的 Linux 终端执行下面三条只读命令，就能亲眼看到 `net_device`、`softnet_data` 和 `NET_RX_SOFTIRQ` 的实时脉搏：

```bash
# 1. 查看各 net_device 通过 get_stats 汇报的收发与丢包统计
cat /proc/net/dev

# 2. 查看前 8 个 CPU 的 softnet_data 运行状态（十六进制！）
head -n 8 /proc/net/softnet_stat

# 3. 查看各 CPU 核心上的收包/发包软中断触发次数
grep -E "CPU|NET_RX|NET_TX" /proc/softirqs
```

**典型输出示例**：

```text
Inter-|   Receive                                                |  Transmit
 face |bytes    packets errs drop fifo frame compressed multicast|bytes    packets errs drop fifo colls carrier compressed
    lo: 77545764   60772    0    0    0     0          0         0 77545764   60772    0    0    0     0       0          0
wlp3s0: 4294057643 3524174  0   78    0     0          0         0 641064612 1782668    0    0    0     0       0          0
---
00052168 00000000 00000000 00000000 00000000 00000000 ...
0001dbb4 00000000 00000000 00000000 00000000 00000000 ...
---
                    CPU0       CPU1       CPU2       CPU3       CPU4       CPU5       CPU6       CPU7       CPU8
      NET_TX:        597        141        610        312        513        178        508        326        338
      NET_RX:       7538       3135       8180       4813       7867       4393       8629       5010     604705
```

**怎么读懂 `/proc/net/softnet_stat` 这堆十六进制数字？**（每一行对应一个 CPU 核心，按列解码前 3 个最核心的指标）：
- **第 1 列（`processed`）**：该 CPU 上 `net_rx_action()` 累计处理的总帧数。例如 `0x00052168` 换算成十进制就是 `336,232` 个包。
- **第 2 列（`dropped`）**：因 `input_pkt_queue` 队列溢出（超过 `/proc/sys/net/core/netdev_max_backlog`）而被丢弃的包数。正常应为 `0`。
- **第 3 列（`time_squeeze`）**：**线上高并发网络排障的黄金指标！** 它精确对应源码切片 2 里 `softnet_break` 处的 `time_squeeze++`，记录了 `net_rx_action()` 因为耗尽全局 `netdev_budget` 或时间片而被迫中断的次数。如果生产环境这一列持续飙升，说明单个 CPU 软中断收包已达瓶颈，常需调大 `/proc/sys/net/core/netdev_budget` 或开启多队列分散中断。
- 同时观察 `/proc/softirqs` 的 `NET_RX` 行：你会发现某一个核心（如上例中的 `CPU8` 达 60 万次）的计数远高于其他核心——这正是网卡中断默认亲和到单一 CPU 的直观体现。

> [!NOTE]
> 在现代 64 位 Linux 内核（如 5.x/6.x）中，`/proc/net/softnet_stat` 在原有基础上往右扩展了多列（用于记录 RPS 跨核中断、流控和 CPU 编号等新特性），但最左侧前 3 列（`processed`、`dropped`、`time_squeeze`）的十六进制格式与底层含义自 Linux 2.6 以来完全一脉相承。

---

## 五、双书伴读导航（Dual-Book Reading Guide）

- **主干必读（《深入 Linux 内核架构》）**：
  - **第 12 章 `12.7.1 网络设备的表示`**：重点掌握 `struct net_device` 的抽象定位、表 12-2 常见设备命名、以及图 12-9 `register_netdevice` 的注册流程图。
  - **第 12 章 `12.7.2 接收分组`（核心必读）**：对比阅读 `1. 传统方法`（图 12-10、图 12-11）与 `2. 对高速接口的支持`（图 12-12 NAPI 循环轮询表概览、图 12-13 `net_rx_action` 流程图），并特别留意文末小节 `在NAPI之上实现旧式API` 的统一抽象。
  - **第 12 章 `12.7.3 发送分组`**：把握 `dev_queue_xmit` 到 `hard_start_xmit` 的上下层职责边界。
- **初读可略过**：
  - `12.7.1` 中涉及 FDDI、Token Ring、AppleTalk、ISDN 等过时传输介质的配置细节，以及繁琐的 `SIOC*` `ioctl` 控制命令。
  - `netif_receive_skb()` 中关于网桥（Bridge）、VLAN 解封装和网卡绑定（Bonding）的边缘分支代码。
- **底层补漏（《深入理解 Linux 内核（第 3 版）》）**：
  - 该书未单设网络协议栈章节，但 NAPI 高度依赖内核的软中断调度与防饿死机制。建议配合回看 **第 4 章《中断和异常》** 中的 **`4.7 软中断及 tasklet`**，深入理解 `do_softirq()` 如何在硬中断返回前触发 `NET_RX_SOFTIRQ`，以及超出重试次数后如何唤醒 `ksoftirqd` 内核线程兜底。

---

## 六、自测思考题（Checkpoints）

### 1. 顺序颠倒的致命竞态
在驱动的 `nic_poll()` 收尾阶段，当 `work_done < budget` 时，内核严格要求**先调用 `netif_rx_complete()` 将自己移出轮询表并清除 `NAPI_STATE_SCHED`，再调用 `nic_enable_rx_irq()` 重新打开网卡 Rx 硬中断**。如果程序员粗心把这两行代码写反了，在高并发下会发生什么极难排查的故障？

<details>
<summary>💡 点击展开参考解析</summary>

如果先打开网卡 Rx 硬中断，再调用 `netif_rx_complete()`，就会出现经典的**丢失中断（Lost Interrupt / 网卡假死）**竞态窗口：

1. 驱动刚执行完 `nic_enable_rx_irq()`，此时 `NAPI_STATE_SCHED` 标志位**尚未清除**。
2. 就在这一微秒的缝隙里，网卡恰好收到一个新帧，立刻触发硬中断进入 `nic_intr()`。
3. `nic_intr()` 调用 `netif_rx_schedule_prep()` 测试并置位 `NAPI_STATE_SCHED`——发现它**已经为 1**，于是认为“NAPI 正在轮询中，不需要重新挂载”，直接 `return IRQ_HANDLED` 什么也没做。
4. 紧接着，之前的 `nic_poll()` 继续往下执行 `netif_rx_complete()`，把 `napi_struct` 从 `poll_list` 移除并清掉了 `NAPI_STATE_SCHED`。
5. 结果：新到达的数据包静静躺在网卡 Rx Ring 里，既没有在 `poll_list` 上等待轮询，也不会再触发新中断（直到下次意外来包或超时），导致连接莫名卡死！

因此，必须先通过 `netif_rx_complete()` 彻底退出 NAPI 调度态，再重新开启硬件中断。

</details>

### 2. 为什么需要“双层预算”？
既然每个设备的 `napi_struct` 已经有单次上限 `weight`（如 64），为什么 `net_rx_action()` 还要在外面再套一层全局的 `netdev_budget`（默认 300）和 `jiffies` 时间上限？如果为了追求极致网络吞吐，把 `/proc/sys/net/core/netdev_budget` 调大到 `100000` 会有什么副作用？

<details>
<summary>💡 点击展开参考解析</summary>

两层预算解决的是**两个完全不同维度的公平性问题**：

1. **`weight`（设备级配额）解决“网卡之间”的公平性**：假设一台路由器有 10 块网卡挂在同一个 CPU 的 `poll_list` 上，每块网卡单次只允许收 `weight` 个包，用完就 `list_move_tail()` 排到队尾，防止 1 号高速网卡把 2~10 号网卡饿死。
2. **`netdev_budget` + `jiffies`（全局配额）解决“软中断与用户进程”的公平性**：如果没有全局上限，只要网卡持续满载，10 块网卡就会在 `while (!list_empty(list))` 里永远轮转下去，`net_rx_action()` 永不返回！这样一来，虽然没有硬中断活锁，却变成了**软中断活锁**——用户态的 Nginx、数据库、甚至负责消费 Socket 缓冲区的业务进程都拿不到 CPU，最终 Socket 接收缓冲区照样爆满丢包。

如果盲目把 `netdev_budget` 调大到 `100000`（假设单次软中断未先触发 `jiffies` 超时），会显著拉长单次软中断霸占 CPU 的时长，导致同核上的实时任务与普通用户进程调度延迟（Scheduling Latency）大幅飙升，表现为系统交互卡顿、尾延迟（P99）恶化。

</details>

### 3. `tcpdump` 抓包的内核代价
结合 `netif_receive_skb()` 的源码切片解释：为什么 `tcpdump` 既能抓取 IPv4 包、也能抓取 ARP 等各种协议包？并且为什么在每秒几十万包的高流量生产服务器上开启 `tcpdump`（尤其是未加过滤条件时），CPU 占用率会明显抬升？

<details>
<summary>💡 点击展开参考解析</summary>

1. **为什么能抓所有协议**：`tcpdump` 底层通过创建 `PF_PACKET` 原始套接字，调用 `dev_add_pack()` 往内核的 **`ptype_all` 全局通配链表**注册了一个 `packet_type`（`type = htons(ETH_P_ALL)`）。在 `netif_receive_skb()` 中，内核会**先遍历 `ptype_all`**，再查 `ptype_base[]` 哈希表，因此所有经过链路层的帧（无论 IPv4、IPv6 还是 ARP）都会先被送到 `tcpdump` 的回调函数（如 `packet_rcv`）。
2. **为什么会推高 CPU 开销**：
   - 首先，原本只有 IPv4 一个匹配项时，内核可以利用 `pt_prev` 延迟派发技巧直接调用 `ip_rcv`，**省去一次 `deliver_skb()`**；一旦 `ptype_all` 非空，每个包都必须额外走一遍 `deliver_skb()`，执行 `atomic_inc(&skb->users)` 并在之后执行 `kfree_skb()` 递减引用计数，增加缓存行同步开销。
   - 其次，每个包都要进入 `packet_rcv()` 执行 BPF 过滤器判定（如果没加过滤条件，则每个包都要 `skb_clone()` 克隆一份元数据并入队到用户态抓包套接字，甚至触发唤醒与内存拷贝），在每秒数十万包的高负载下开销极为可观。

</details>

---

> 📚 **课程导航**：[上一课：12-1 sk_buff 零拷贝设计](./12-1-sk-buff-zero-copy.md) | [返回总目录](../../README.md) | [下一课：12-3 IPv4 路由与 Netfilter](./12-3-ipv4-routing-and-netfilter.md)

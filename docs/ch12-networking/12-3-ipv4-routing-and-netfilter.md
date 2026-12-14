> 📚 **课程导航**：[上一课：12-2 链路层与 NAPI 轮询](./12-2-netdevice-and-napi.md) | [返回总目录](../../README.md) | [下一课：12-4 传输层与 Socket](./12-4-tcp-udp-and-socket-vfs.md)

# 12-3 网络层（IPv4）路由分片与 Netfilter 五大钩子架构

> ⏱️ **预计阅读时间**：20 分钟 | 🐧 **内核版本基准**：Linux 2.6.24 | 🏷️ **核心关键词**：`ip_rcv`、`ip_route_input`、`dst_entry`、`ip_defrag`、`ip_fragment`、`NF_HOOK`、Netfilter 五大钩子、优先级链表

---

## 一、核心矛盾与设计取舍（Why Before How）

上一课我们看到，网卡驱动通过 NAPI 轮询把以太网帧封装成 `struct sk_buff`，再由 `netif_receive_skb()` 依据以太网帧类型（`ETH_P_IP`）递交给 IPv4 协议栈的入口函数 `ip_rcv()`。一进入网络层，Linux 内核就面临一个极其宏大的工程命题：

**同一份 Linux 内核源码，既要跑在普通个人笔记本上做终端主机，又要跑在企业级高速路由器、家用 NAT 网关和状态防火墙（`iptables`）上——内核怎么才能既支持极致的包处理扩展性，又不会把 IP 协议栈写成一个臃肿不堪的“大泥球”？**

让我们先设想一种“教科书式的朴素实现（Strawman）”：
- **朴素方案 A（硬编码分支）**：直接在 `ip_rcv()`、`ip_forward()`、`ip_output()` 里塞满 `if (enable_firewall) { ... } if (enable_nat) { ... } if (enable_conntrack) { ... }`。
  - **灾难后果**：每新增一种安全策略、NAT 算法或隧道插件，都要修改 IPv4 核心代码；而且普通主机即使用不到 NAT 和防火墙，也要为层层判断付出分支预测与指令缓存（I-Cache）开销；更致命的是，不同模块之间的执行先后顺序（比如“先做 DNAT 改目的 IP，再查路由”还是“先查路由再做过滤”）会彻底失控。
- **朴素方案 B（每次收发包都遍历完整路由表）**：每来一个数据包就线性扫描整个前缀路由表（FIB），判断它是发给本机还是发给下一跳网关，再决定调用什么函数。
  - **灾难后果**：在千兆/万兆网络下，每秒涌入数十万甚至上百万个数据包，全表前缀匹配（Longest Prefix Match）会把 CPU 算力消耗殆尽。

面对这两大矛盾，Linux 2.6.24 网络层交出了两张堪称教科书级别的架构答卷：

1. **路由子系统的“缓存 + 函数指针多态”设计**：
   - 将路由查找分为快慢两级：快路径查询哈希结构的**路由缓存（Route Cache，条目为 `struct rtable`）**，未命中时才走慢路径 `ip_route_input_slow()` 查询**转发信息库（FIB）**。
   - 路由查找的结果不是冰冷的枚举值，而是一个内嵌在 `rtable` 中的 `struct dst_entry` 对象，挂到 `skb->dst` 上。内核通过填充 `dst->input` 和 `dst->output` 两个函数指针，将“发往本机（`ip_local_deliver`）”与“路由转发（`ip_forward`）”统一为一句极其优雅的间接调用 `dst_input(skb)`！
2. **Netfilter 的“五钩子 + 零开销宏 + 优先级链表”解耦美学**：
   - 内核不在 IP 协议栈里写任何防火墙或 NAT 业务，只在数据包流经的 **5 个战略咽喉**（`NF_IP_PRE_ROUTING`、`NF_IP_LOCAL_IN`、`NF_IP_FORWARD`、`NF_IP_LOCAL_OUT`、`NF_IP_POST_ROUTING`）精确埋下 `NF_HOOK()` 宏。
   - 每个钩子点把原函数切成“前半段”与“后半段回调（`okfn`）”。如果编译时关闭 `CONFIG_NETFILTER`，`NF_HOOK()` 直接退化为 `(okfn)(skb)`，配合 GCC 尾调用优化（Tail-call Optimization）实现**零运行时开销**。
   - 防火墙（`filter`）、地址转换（`nat`）、报文修改（`mangle`）、连接跟踪（`conntrack`）全部作为独立模块注册到二维数组 `nf_hooks[PF_INET][hooknum]` 的优先级有序链表中，通过 5 种标准化裁决码（`NF_ACCEPT` 等）决定数据包生死。

---

## 二、全景可视化图解（Mermaid Visual Map）

### 图 1：IPv4 收发转发路径与 Netfilter 五大钩子点全景

这张图是整个 Linux 网络层最核心的“地铁线路图”。请重点观察：**接收、本机交付、路由转发、本机发送**四条路径如何通过路由裁决分叉，又如何在 `ip_output()` 处重新汇合，以及 5 个 Netfilter 钩子精准卡在哪些节点上。

```mermaid
flowchart TD
    L2IN["L2 链路层 netif_receive_skb"] --> IPRCV["ip_rcv 头部与校验和检查"]
    IPRCV --> H1["Hook 1: NF_IP_PRE_ROUTING"]
    H1 --> RCVFIN["ip_rcv_finish"]
    RCVFIN --> RTIN{"ip_route_input 路由裁决"}

    RTIN -->|"目的为本机 dst->input"| LOCAL["ip_local_deliver 含 ip_defrag 分片重组"]
    LOCAL --> H2["Hook 2: NF_IP_LOCAL_IN"]
    H2 --> LOCALFIN["ip_local_deliver_finish 查 inet_protos"]
    LOCALFIN --> L4IN["L4 传输层 tcp_v4_rcv / udp_rcv"]

    RTIN -->|"需要转发 dst->input"| FWD["ip_forward 检查并递减 TTL"]
    FWD --> H3["Hook 3: NF_IP_FORWARD"]
    H3 --> FWDFIN["ip_forward_finish 调用 dst_output"]

    L4OUT["L4 传输层发送数据"] --> QXMIT["ip_queue_xmit 路由查找与生成校验和"]
    QXMIT --> H4["Hook 4: NF_IP_LOCAL_OUT"]
    H4 --> DSTOUT["dst_output 调用 skb->dst->output"]

    FWDFIN --> IPOUT["ip_output 本地与转发流量汇合点"]
    DSTOUT --> IPOUT
    IPOUT --> H5["Hook 5: NF_IP_POST_ROUTING"]
    H5 --> FINOUT["ip_finish_output 检查是否大于 MTU"]
    FINOUT -->|"超过 MTU"| FRAG["ip_fragment 按 MTU 切片"]
    FINOUT -->|"未超过 MTU"| FINOUT2["ip_finish_output2 检查 headroom"]
    FRAG --> FINOUT2
    FINOUT2 --> NEIGH["dst->neighbour->output 解析 MAC"]
    NEIGH --> L2OUT["L2 链路层 dev_queue_xmit"]
```

> [!TIP]
> 仔细看 `NF_IP_PRE_ROUTING` 和 `NF_IP_POST_ROUTING` 的位置：
> - **目的地址转换（DNAT）**必须在路由查找**之前**修改目的 IP，否则路由器会选错出口或误以为是发往本机的包——因此 DNAT 挂在 `NF_IP_PRE_ROUTING`！
> - **源地址转换（SNAT / Masquerade）**必须等路由选定最终出口网卡后，才知道该把源 IP 伪装成哪张网卡的公网 IP——因此 SNAT 挂在 `NF_IP_POST_ROUTING`！

### 图 2：`dst_entry` 路由结果多态拓扑与 `nf_hooks` 优先级链表

```mermaid
flowchart LR
    subgraph S1["数据包与路由结果拓扑 (Routing Subsystem)"]
        SKB["struct sk_buff"] -->|"skb->dst"| DST["struct dst_entry (内嵌于 rtable)"]
        DST -->|"dev"| NETDEV["struct net_device (出/入网卡)"]
        DST -->|"input 函数指针"| F_IN["ip_local_deliver 或 ip_forward"]
        DST -->|"output 函数指针"| F_OUT["ip_output 或 ip_rt_bug"]
        DST -->|"neighbour"| NBR["struct neighbour (ARP 邻居表项 ha/output)"]
    end

    subgraph S2["Netfilter 二维钩子表 nf_hooks[PF_INET][hooknum]"]
        ARR["nf_hooks[PF_INET][NF_IP_PRE_ROUTING]"] --> P1["priority -400: CONNTRACK_DEFRAG"]
        P1 --> P2["priority -300: RAW"]
        P2 --> P3["priority -200: CONNTRACK"]
        P3 --> P4["priority -150: MANGLE"]
        P4 --> P5["priority -100: NAT_DST"]
    end
```

---

## 三、核心数据结构与源码切片精讲（Curated Code Tour）

### 切片 1：IPv4 收包入口、路由裁决与本机分片重组

源码路径（Bootlin Elixir `v2.6.24`）：[`net/ipv4/ip_input.c`](https://elixir.bootlin.com/linux/v2.6.24/source/net/ipv4/ip_input.c)

```c
/* net/ipv4/ip_input.c (Linux 2.6.24 精简切片) */

int ip_rcv(struct sk_buff *skb, struct net_device *dev,
           struct packet_type *pt, struct net_device *orig_dev)
{
    struct iphdr *iph;

    /* 1. 丢弃混杂模式下抓取的非本机二层帧 */
    if (skb->pkt_type == PACKET_OTHERHOST)
        goto drop;

    if ((skb = skb_share_check(skb, GFP_ATOMIC)) == NULL)
        goto out;

    /* 2. 确保线性缓冲区至少包含 20 字节的最小 IP 首部 */
    if (!pskb_may_pull(skb, sizeof(struct iphdr)))
        goto inhdr_error;

    iph = ip_hdr(skb);

    /* 3. 验证首部长度(>=5个32位字=20字节)与版本号(IPv4) */
    if (iph->ihl < 5 || iph->version != 4)
        goto inhdr_error;

    /* 4. 汇编级优化的快速首部校验和检查 */
    if (unlikely(ip_fast_csum((u8 *)iph, iph->ihl)))
        goto inhdr_error;

    /* 5. 进入第 1 个 Netfilter 钩子，放行后调用 ip_rcv_finish */
    return NF_HOOK(PF_INET, NF_IP_PRE_ROUTING, skb, dev, NULL,
                   ip_rcv_finish);
}

static int ip_rcv_finish(struct sk_buff *skb)
{
    const struct iphdr *iph = ip_hdr(skb);

    /* 若尚未确定路由，则调用路由子系统查询缓存或 FIB 表 */
    if (skb->dst == NULL) {
        int err = ip_route_input(skb, iph->daddr, iph->saddr,
                                 iph->tos, skb->dev);
        if (unlikely(err))
            goto drop;
    }

    /* 若存在 IP 选项 (ihl > 5)，先处理选项 */
    if (iph->ihl > 5 && ip_rcv_options(skb))
        goto drop;

    /* 多态分发：调用 skb->dst->input(skb) -> ip_local_deliver 或 ip_forward */
    return dst_input(skb);
}

int ip_local_deliver(struct sk_buff *skb)
{
    /* 若 MF(更多分片)标志置位或分片偏移量非 0，则先送入分片缓存重组 */
    if (ip_hdr(skb)->frag_off & htons(IP_MF | IP_OFFSET)) {
        if (ip_defrag(skb, IP_DEFRAG_LOCAL_DELIVER))
            return 0; /* 分片尚未集齐，暂存等待队列并终止当前路径 */
    }

    /* 重组完整后进入第 2 个钩子，放行后调用 ip_local_deliver_finish 递交 L4 */
    return NF_HOOK(PF_INET, NF_IP_LOCAL_IN, skb, skb->dev, NULL,
                   ip_local_deliver_finish);
}
```

**核心逻辑拆解**：
1. **严格的前置防线**：`ip_rcv()` 先检查 `PACKET_OTHERHOST`、IP 版本号、最小首部长度 `ihl >= 5` 以及 `ip_fast_csum()` 校验和，把明显损坏的“垃圾包”挡在路由和防火墙之前。
2. **路由结果即“行动指南”**：`ip_route_input()` 会先查哈希路由缓存；未命中则进入 `ip_route_input_slow()` 调用 `fib_lookup()` 检索 FIB 转发信息库，填充 `struct dst_entry`：
   - **目标为本机**：`dst->input = ip_local_deliver`，`dst->output = ip_rt_bug`（防止代码误把本机包发出去）。
   - **需要转发**：`dst->input = ip_forward`，`dst->output = ip_output`（前提是开启了路由转发开关，否则直接丢弃）。
3. **透明的分片重组（`ip_defrag`）**：传输层（TCP/UDP）绝不应该看到支离破碎的 IP 分片。`ip_defrag()` 内部先调用 `ip_find()`，根据 `{分片 ID, 源 IP, 目的 IP, 协议号}` 四元组哈希定位分片缓存中的等待队列，由 `ip_frag_queue()` 插入队列并启动超时定时器；直到首片、尾片及中间所有字节全部集齐，才由 `ip_frag_reasm()` 拼装成完整的 `sk_buff` 继续进入 `NF_IP_LOCAL_IN`。
4. **交付传输层**：`ip_local_deliver_finish()` 用 `__skb_pull()` 剥掉 IP 首部，再以 `iph->protocol` 为索引查找全局协议表 `inet_protos[]`（存储 `struct net_protocol` 实例），调用 `ipprot->handler(skb)`（如 `tcp_v4_rcv` 或 `udp_rcv`）。

---

### 切片 2：路由结果载体 `dst_entry` 与出向分片发送 `ip_output`

源码路径（Bootlin Elixir `v2.6.24`）：[`include/net/dst.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/net/dst.h)、[`net/ipv4/ip_output.c`](https://elixir.bootlin.com/linux/v2.6.24/source/net/ipv4/ip_output.c)

```c
/* include/net/dst.h (Linux 2.6.24 核心字段精简) */
struct dst_entry {
    struct net_device *dev;                   /* 负责发送/接收的网卡设备 */
    int              (*input)(struct sk_buff *);  /* 入向处理回调 */
    int              (*output)(struct sk_buff *); /* 出向处理回调 */
    struct neighbour *neighbour;              /* ARP 邻居表项，含下一跳 MAC */
    struct hh_cache  *hh;                     /* 硬件首部缓存，加速二层封装 */
};

/* net/ipv4/ip_output.c (Linux 2.6.24 精简切片) */
int ip_output(struct sk_buff *skb)
{
    struct net_device *dev = skb->dst->dev;

    skb->dev = dev;
    skb->protocol = htons(ETH_P_IP);

    /* 本机发送与转发数据包在此汇合，经过第 5 个钩子 NF_IP_POST_ROUTING */
    return NF_HOOK_COND(PF_INET, NF_IP_POST_ROUTING, skb, NULL, dev,
                        ip_finish_output,
                        !(IPCB(skb)->flags & IPSKB_REROUTED));
}

static int ip_finish_output(struct sk_buff *skb)
{
    /* 若数据包总长度超过出口网卡 MTU，必须执行 IP 分片 */
    if (skb->len > ip_skb_dst_mtu(skb) && !skb_is_gso(skb))
        return ip_fragment(skb, ip_finish_output2);
    else
        return ip_finish_output2(skb);
}
```

**关键结构与流程对照表**：

| 组件 / 函数 | 所属位置 | 核心职责与设计意图 |
| :--- | :--- | :--- |
| `struct dst_entry` | `include/net/dst.h` | 内嵌于 IPv4 的 `struct rtable` 中，是路由子系统向协议栈交付结果的统一抽象，用 `input`/`output` 指针消除大量 `if-else` |
| `struct neighbour` | `include/net/neighbour.h` | 由 ARP 协议维护的二层邻居信息，保存下一跳硬件地址 `ha[]` 与发送函数 `output`，在 `ip_finish_output2()` 中完成 L3 到 L2 的最后交接 |
| `ip_forward()` | `net/ipv4/ip_forward.c` | 检查 `TTL <= 1`（超期丢弃并回发 ICMP），调用 `ip_decrease_ttl()` 同步递减 TTL 并增量更新校验和，经 `NF_IP_FORWARD` 后汇入 `ip_output()` |
| `ip_fragment()` | `net/ipv4/ip_output.c` | 按出口 MTU 循环切分原数据包，为每个分片分配新 `sk_buff`、复用相同分片 ID、计算偏移量与 MF 标志（仅尾片置 0），重新计算校验和后逐片交给 `ip_finish_output2()` |

> [!NOTE]
> 在 `ip_finish_output2()` 中，内核还会检查 `skb` 头部剩余空间是否足够塞下以太网等硬件首部；如果不够，会调用 `skb_realloc_headroom()` 重新扩展头部空间，再优先通过硬件首部缓存 `dst->hh` 或 `dst->neighbour->output(skb)` 递交给 `dev_queue_xmit()`。

---

### 切片 3：Netfilter 钩子宏、二维优先级链表与五大裁决码

源码路径（Bootlin Elixir `v2.6.24`）：[`include/linux/netfilter.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/netfilter.h)、[`include/linux/netfilter_ipv4.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/netfilter_ipv4.h)、[`net/netfilter/core.c`](https://elixir.bootlin.com/linux/v2.6.24/source/net/netfilter/core.c)

```c
/* include/linux/netfilter.h (Linux 2.6.24) */
/* 5 种标准钩子裁决码 */
#define NF_DROP   0   /* 丢弃数据包并释放 skb，终止所有后续钩子与协议栈处理 */
#define NF_ACCEPT 1   /* 放行数据包，继续执行下一个钩子或 okfn */
#define NF_STOLEN 2   /* 模块接管该数据包，内核不再触碰或释放它 */
#define NF_QUEUE  3   /* 将数据包排入用户空间队列，交由用户态程序裁决 */
#define NF_REPEAT 4   /* 重新调用当前钩子函数 */

/* 钩子注册项：按 priority 升序挂载到双向链表中 */
struct nf_hook_ops {
    struct list_head list;
    nf_hookfn       *hook;      /* 回调函数指针 */
    struct module   *owner;     /* 所属内核模块 */
    int              pf;        /* 协议族，如 PF_INET */
    int              hooknum;   /* 钩子点编号，如 NF_IP_PRE_ROUTING */
    int              priority;  /* 优先级，数值越小越先执行 */
};

#ifdef CONFIG_NETFILTER
#define NF_HOOK_THRESH(pf, hook, skb, indev, outdev, okfn, thresh)            \
({ int __ret;                                                                 \
   if ((__ret = nf_hook_thresh(pf, hook, &(skb), indev, outdev, okfn,         \
                               thresh, 1)) == 1)                              \
       __ret = (okfn)(skb);                                                   \
   __ret; })

#define NF_HOOK(pf, hook, skb, indev, outdev, okfn)                           \
    NF_HOOK_THRESH(pf, hook, skb, indev, outdev, okfn, INT_MIN)
#else
/* 未编译 Netfilter 时，宏直接退化为尾部调用 okfn，零性能损耗！ */
#define NF_HOOK(pf, hook, skb, indev, outdev, okfn) (okfn)(skb)
#endif

/* net/netfilter/core.c (Linux 2.6.24) */
/* 全局二维钩子表：34 个协议族 x 最多 8 个钩子点 */
struct list_head nf_hooks[NPROTO][NF_MAX_HOOKS] __read_mostly;
```

**优先级机制如何驯服复杂的 `iptables` 规则？**

在 [`include/linux/netfilter_ipv4.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/netfilter_ipv4.h) 的 `enum nf_ip_hook_priorities` 中，内核用整型数值严格规定了同一钩子点上各个子系统的先后次序：
- `NF_IP_PRI_CONNTRACK_DEFRAG`（`-400`）：连接跟踪前先重组分片，防止攻击者用分片绕过防火墙检测；
- `NF_IP_PRI_RAW`（`-300`）：`raw` 表，可在连接跟踪前决定某些流量免于跟踪（`NOTRACK`）；
- `NF_IP_PRI_CONNTRACK`（`-200`）：状态连接跟踪，识别 `NEW` / `ESTABLISHED` / `RELATED` 状态；
- `NF_IP_PRI_MANGLE`（`-150`）：`mangle` 表，修改 TOS、TTL 或打上路由标记（fwmark）；
- `NF_IP_PRI_NAT_DST`（`-100`）：目的地址转换（DNAT）；
- `NF_IP_PRI_FILTER`（`0`）：经典的 `filter` 表防火墙过滤；
- `NF_IP_PRI_NAT_SRC`（`100`）：源地址转换（SNAT）。

当数据包抵达钩子点时，`nf_hook_slow()` 调用 `nf_iterate()` 沿 `nf_hooks[PF_INET][hooknum]` 链表从小到大依次执行回调。**只有当链表上所有钩子都返回 `NF_ACCEPT` 时，`nf_hook_thresh()` 才会返回 `1`，进而触发 `okfn(skb)` 继续协议栈之旅**；只要任意一个钩子返回 `NF_DROP` 或 `NF_STOLEN`，数据包就会在原地被拦截。

---

## 四、本机终端小观察（Zero-Setup Hands-on Peek）

我们无需修改任何系统配置，只需几条只读命令，就能直接窥视 Linux 内核的 FIB 路由表、实时路由裁决以及“普通主机 vs 路由器”的切换开关。

### 1. 查看 FIB 路由表与模拟一次路由裁决

```bash
# 查看当前内核主路由表（来自 FIB）
ip route show

# 让内核实际执行一次路由查询，观察出口网卡、下一跳网关与源 IP 选择
ip route get 8.8.8.8

# 也可以直接查看内核导出的十六进制原始路由表（注意 IP 为小端序十六进制）
head -n 5 /proc/net/route
```

**典型输出示例**：
```text
default via 192.168.1.1 dev eth0 proto dhcp metric 100
192.168.1.0/24 dev eth0 proto kernel scope link src 192.168.1.25 metric 100

8.8.8.8 via 192.168.1.1 dev eth0 src 192.168.1.25 uid 1000
    cache
```
可以看到，访问远端地址 `8.8.8.8` 时，内核并未直接发往 `8.8.8.8`，而是通过默认路由找到了下一跳网关 `192.168.1.1` 和出口设备 `eth0`——随后内核就会通过 `dst->neighbour` 去查 `192.168.1.1` 的 MAC 地址。

### 2. 观察“主机 vs 路由器”的核心开关

```bash
cat /proc/sys/net/ipv4/ip_forward
```

**典型输出**：
```text
0
```
- 输出为 `0`（普通主机默认值）：即使收到目的 IP 不是本机的包，`ip_route_input_slow()` 也不会为它绑定 `ip_forward`，而是直接丢弃。
- 输出为 `1`（路由器 / Docker 宿主机 / NAT 网关）：内核开启转发路径，非本机数据包将踏上 `ip_forward()` → `NF_IP_FORWARD` → `ip_output()` 的高速通道。

> [!NOTE]
> 在现代 64 位 Linux 内核（3.6 之后）中，由于哈希路由缓存容易遭受路由表缓存洪水（Hash Collision DoS）攻击，内核移除了独立的 `rt_hash_table` 路由缓存，改为直接对高效压缩前缀树（FIB Trie）做无锁查询；但 `ip_rcv` → 路由裁决 → `ip_local_deliver` / `ip_forward` 的整体架构以及 Netfilter 五大钩子点（从 2.6.25 起名称统一为 `NF_INET_*`）至今依然是 Linux 网络协议栈的基石。

---

## 五、双书伴读导航（Dual-Book Reading Guide）

- **主干必读**（《深入 Linux 内核架构》）：
  - **第 12 章 12.8.1 ~ 12.8.5 节**（《IPv4》《接收分组》《交付到本地传输层》《分组转发》《发送分组》）：重点精读 **图 12-15（分组穿过互联网络层的路线）**、**图 12-16（`ip_defrag` 流程图）**、**图 12-17（`ip_forward` 流程图）** 与 **图 12-19（`ip_output` 流程图）**，把 `dst_entry` 指针串联收发路径的脉络吃透。
  - **第 12 章 12.8.6 节**（《netfilter》）：必读“调用挂钩函数”“扫描挂钩表”“激活挂钩函数”三个小节，理解 `NF_HOOK` 宏如何通过拆分 `okfn` 实现编译期零开销，以及 `nf_hooks[NPROTO][NF_MAX_HOOKS]` 的优先级遍历。
- **初读可略过**：
  - **第 12 章 12.8.7 节**（《IPv6》）：其收发路径与 Netfilter 架构和 IPv4 高度对称，初学时只需浏览图 12-22 建立概念，不必陷入 128 位扩展首部细节。
  - 路由子系统内部复杂的策略路由（Policy Routing）与多播路由代码实现，第一遍阅读时将 `fib_lookup()` 视为“输入目标 IP，输出 `dst_entry`”的黑盒即可。
- **底层补漏**（《深入理解 Linux 内核（第 3 版）》）：
  - 该书未单设网络协议栈专章，网络层学习请以《深入 Linux 内核架构》第 12 章为主线；若想回顾软中断如何把数据包从网卡推入 `ip_rcv()`，可回看本课程 `12-2` 及《深入理解 Linux 内核》第 4 章“软中断与 Tasklet”相关小节。

---

## 六、自测思考题（Checkpoints）

### 思考题 1：为什么 Netfilter 必须把每个网络函数拆成“前半段 + `okfn` 回调函数”两截，而不是直接写成一个普通的 `if (nf_check(skb) == DROP) return;`？

<details>
<summary>💡 点击展开参考解析</summary>

这一设计同时满足了两个核心工程目标：

1. **支持异步接管与延迟续传（`NF_QUEUE` / `NF_STOLEN`）**：当某个钩子返回 `NF_QUEUE` 时，数据包会被送往用户空间队列（如用户态入侵检测系统），当前内核调用栈必须立刻返回而不能阻塞软中断。等用户空间几毫秒后裁决“放行”时，Netfilter 框架只需调用当初保存好的函数指针 `okfn(skb)`，就能精准地从中断点继续执行后续协议栈逻辑！如果当初用普通 `if` 语句写在同一个函数里，一旦函数 `return` 了，就再也无法从半路恢复执行。
2. **编译期零开销优化**：当内核未启用 `CONFIG_NETFILTER` 时，`NF_HOOK(..., okfn)` 直接宏展开为 `(okfn)(skb)`。借助内联或 GCC 尾调用优化（Tail-call Optimization），两部分代码在机器码层面几乎无缝衔接，既省去了条件判断，又不增加栈帧开销。

</details>

### 思考题 2：在路由器的转发路径中，为什么 `ip_forward()` 不会对分片包调用 `ip_defrag()` 做分片重组，反而是本机交付的 `ip_local_deliver()` 才做重组？

<details>
<summary>💡 点击展开参考解析</summary>

这是 IP 协议著名的**“端到端原则（End-to-End Principle）”**在内核中的直接体现：

1. **路径多样性**：属于同一个大 IP 包的多个分片，在互联网中可能经过不同的动态路由路径到达终点，中间路由器根本不保证能收齐所有分片；如果强行在中间路由器等待重组，分片会永久滞留直到超时丢弃。
2. **路由器内存与性能保护**：核心路由器每秒转发海量流量，若为所有过路流量维护分片缓存（Fragment Cache），极易耗尽内核内存并遭受分片洪水攻击。
3. **唯一例外**：只有当这台路由器本身开启了**状态防火墙或 NAT（`nf_conntrack`）**时，因为需要查看完整的 TCP/UDP 端口号（端口只存在于第一个分片中），连接跟踪模块才会通过挂载在 `NF_IP_PRE_ROUTING` 上优先级为 `-400`（`NF_IP_PRI_CONNTRACK_DEFRAG`）的钩子主动触发重组；发往出口时若再次超过出口 MTU，则由 `ip_finish_output()` 中的 `ip_fragment()` 重新切片。

</details>

### 思考题 3：如果管理员在 `iptables` 中配置了一条 DNAT 规则，把访问公网 `203.0.113.10:80` 的流量转发给内网服务器 `192.168.1.50:8080`，数据包会依次经过哪几个 Netfilter 钩子？为什么不会经过 `NF_IP_LOCAL_IN`？

<details>
<summary>💡 点击展开参考解析</summary>

数据包依次经过：**`NF_IP_PRE_ROUTING` → 路由裁决 → `NF_IP_FORWARD` → `NF_IP_POST_ROUTING`**。

原因在于**钩子点与路由裁决的精准时序**：
1. 数据包进入 `ip_rcv()` 后，在查路由**之前**先触发 `NF_IP_PRE_ROUTING`，此时 DNAT 规则（优先级 `-100`）已经把目的 IP 从本机公网 IP `203.0.113.10` 改写成了内网地址 `192.168.1.50`。
2. 紧接着进入 `ip_rcv_finish()` 执行 `ip_route_input()` 时，路由子系统看到的目的地址已经是 `192.168.1.50`（非本机地址），因此将 `skb->dst->input` 设置为 `ip_forward`，而非 `ip_local_deliver`。
3. 于是数据包直接走转发路径，经过 `NF_IP_FORWARD`（此处可由防火墙控制是否允许转发到内网），最后经 `ip_output()` 和 `NF_IP_POST_ROUTING` 从内网网卡发出，全程不会进入本机传输层，自然也不会触发 `NF_IP_LOCAL_IN`。

</details>

---

> 📚 **课程导航**：[上一课：12-2 链路层与 NAPI 轮询](./12-2-netdevice-and-napi.md) | [返回总目录](../../README.md) | [下一课：12-4 传输层与 Socket](./12-4-tcp-udp-and-socket-vfs.md)

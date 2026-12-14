> 🗂️ **速查导航**：[返回总目录](../README.md) | [02 锁与执行上下文](./02-locking-and-context.md) | [03 内存分配器](./03-memory-allocators.md) | [04 本机观测速查](./04-proc-sys-observability.md)

# 速查手册 01：四大子系统核心结构体关系全景图

> **定位**：Linux `v2.6.24` 内核跨子系统指针拓扑一页通 · **建议用法**：读源码迷路时，随时回到此页定位当前结构体在整棵内核对象图中的坐标。

Linux 内核不是一盘散沙，几乎所有运行时资源都以 **`struct task_struct`（进程描述符）** 为圆心，通过指针向 **进程调度、内存管理、VFS 与页缓存、网络协议栈** 四大子系统辐射展开。理解这张指针网络，就拿到了阅读内核源码的“总地图”。

---

## 一、四大子系统跨界指针拓扑全景（Master Topology）

```mermaid
flowchart LR
    TASK["struct task_struct (进程描述符枢纽)"]

    subgraph S_PROC["1. 进程与调度子系统"]
        TI["struct thread_info (内核栈底)"]
        SE["struct sched_entity (CFS 调度实体)"]
        SC["struct sched_class (调度类策略表)"]
        NSP["struct nsproxy (命名空间代理)"]
        PIDL["struct pid_link (PID 散列挂钩)"]
    end

    subgraph S_MEM["2. 虚拟与物理内存子系统"]
        MM["struct mm_struct (进程地址空间)"]
        VMA["struct vm_area_struct (虚拟内存区 VMA)"]
        PGD["pgd_t *pgd (页全局目录)"]
        PAGE["struct page (物理页帧描述符)"]
        ZONE["struct zone (内存管理区 DMA/NORMAL/HIGHMEM)"]
        PGDAT["pg_data_t (NUMA 节点描述符)"]
    end

    subgraph S_VFS["3. VFS 与页缓存子系统"]
        FILES["struct files_struct (打开文件表包装)"]
        FDT["struct fdtable (RCU 文件描述符表)"]
        FILE["struct file (已打开文件实例)"]
        DENTRY["struct dentry (目录项缓存)"]
        INODE["struct inode (文件元数据索引节点)"]
        SB["struct super_block (文件系统超级块)"]
        ASP["struct address_space (页缓存映射中枢)"]
    end

    subgraph S_NET["4. 网络协议栈子系统"]
        SOCK["struct socket (BSD 通用套接字)"]
        SK["struct sock (网络层传输控制块)"]
        SKQ["sk_receive_queue (接收队列头)"]
        SKB["struct sk_buff (套接字缓冲区报文)"]
        NDEV["struct net_device (网络接口设备)"]
    end

    TASK -- "stack" --> TI
    TI -- "task" --> TASK
    TASK -- "se (内嵌)" --> SE
    TASK -- "sched_class" --> SC
    TASK -- "nsproxy" --> NSP
    TASK -- "pids[]" --> PIDL

    TASK -- "mm / active_mm" --> MM
    MM -- "mmap / mm_rb" --> VMA
    MM -- "pgd" --> PGD
    PGD -- "多级页表映射" --> PAGE
    PAGE -- "flags 编码区号" --> ZONE
    ZONE -- "zone_pgdat" --> PGDAT

    TASK -- "files" --> FILES
    FILES -- "fdt" --> FDT
    FDT -- "fd[i]" --> FILE
    FILE -- "f_path.dentry" --> DENTRY
    DENTRY -- "d_inode" --> INODE
    INODE -- "i_sb" --> SB
    INODE -- "i_mapping" --> ASP
    ASP -- "page_tree (Radix Tree)" --> PAGE

    FILE -- "private_data" --> SOCK
    SOCK -- "sk" --> SK
    SK -- "sk_receive_queue" --> SKQ
    SKQ -- "next / prev" --> SKB
    SKB -- "dev" --> NDEV
```

> [!TIP]
> **抓住两条跨子系统“黄金桥梁”**：
> 1. **`struct page` 是内存管理与 VFS 页缓存的交汇点**：向上被 `mm_struct` 的页表与 `address_space->page_tree`（基数树）共同引用，向下归属于某个 `zone` 与 `pg_data_t`。
> 2. **`struct file` 是 VFS 与网络协议栈的统一入口**：在 UNIX“一切皆文件”哲学下，普通文件经由 `f_path.dentry -> d_inode` 走向磁盘，而套接字则借道伪文件 `struct file` 接入 `struct socket -> struct sock`。

---

## 二、四大子系统核心结构体速查表

### 1. 进程与调度（Process & Scheduling）

| 结构体 | `v2.6.24` 头文件定位 | 核心枢纽字段 | 一句话职责 |
| :--- | :--- | :--- | :--- |
| `struct task_struct` | [`include/linux/sched.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/sched.h) | `state`, `stack`, `se`, `sched_class`, `mm`, `files`, `nsproxy`, `pids[]` | 进程/线程在内核中的总控中心，串联所有资源视图与调度状态。 |
| `struct thread_info` | [`include/asm-x86/thread_info_32.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/asm-x86/thread_info_32.h) | `task`, `flags`, `preempt_count`, `cpu` | 驻留在内核栈底部的轻量结构体，用于通过栈指针快速定位 `current` 与抢占计数。 |
| `struct sched_entity` | [`include/linux/sched.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/sched.h) | `load`, `run_node`, `on_rq`, `vruntime`, `sum_exec_runtime` | CFS 调度器操作的抽象调度实体，凭 `run_node` 挂入红黑树按 `vruntime` 排序。 |
| `struct sched_class` | [`include/linux/sched.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/sched.h) | `next`, `enqueue_task`, `pick_next_task`, `task_tick` | 调度策略函数指针表，按 `rt -> fair -> idle` 链式组织多级调度类。 |
| `struct nsproxy` | [`include/linux/nsproxy.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/nsproxy.h) | `count`, `uts_ns`, `ipc_ns`, `mnt_ns`, `pid_ns`, `net_ns` | 汇集进程关联的各子系统命名空间指针，是轻量级容器隔离的基石。 |
| `struct pid_link` | [`include/linux/pid.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/pid.h) | `node` (`hlist_node`), `pid` (`struct pid *`) | 将进程按 PID、PGID、SID 挂接到内核多命名空间 PID 散列表的桥梁。 |

### 2. 虚拟与物理内存（Virtual & Physical Memory）

| 结构体 | `v2.6.24` 头文件定位 | 核心枢纽字段 | 一句话职责 |
| :--- | :--- | :--- | :--- |
| `struct mm_struct` | [`include/linux/mm_types.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/mm_types.h) | `mmap`, `mm_rb`, `pgd`, `mm_users`, `mm_count`, `start_brk`, `brk` | 描述整个进程的用户态虚拟地址空间布局及页表基址（线程间共享）。 |
| `struct vm_area_struct` | [`include/linux/mm_types.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/mm_types.h) | `vm_mm`, `vm_start`, `vm_end`, `vm_next`, `vm_rb`, `vm_flags`, `vm_ops`, `vm_file` | 描述一段连续且权限一致的虚拟内存区间（代码段、堆、栈或 `mmap` 映射）。 |
| `struct page` | [`include/linux/mm_types.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/mm_types.h) | `flags`, `_count`, `_mapcount`, `mapping`, `index`, `lru` | 每帧物理内存（通常 4 KiB）的唯一身份证，以联合体极限压缩内存开销。 |
| `struct zone` | [`include/linux/mmzone.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/mmzone.h) | `pages_min/low/high`, `free_area[]`, `pageset[]`, `active_list`, `inactive_list` | 按硬件寻址能力划分的物理内存区，负责伙伴系统空闲链表与 LRU 回收。 |
| `pg_data_t` | [`include/linux/mmzone.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/mmzone.h) | `node_zones[]`, `node_zonelists[]`, `node_mem_map`, `node_start_pfn`, `kswapd` | 描述一个 NUMA 内存节点（UMA 架构下全局仅 1 个），统领下属所有 `zone`。 |

### 3. VFS 与页缓存（VFS & Page Cache）

| 结构体 | `v2.6.24` 头文件定位 | 核心枢纽字段 | 一句话职责 |
| :--- | :--- | :--- | :--- |
| `struct files_struct` | [`include/linux/fdtable.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/fdtable.h) | `count`, `fdt`, `fdtab`, `fd_array[]` | 管理单个进程当前打开的所有文件描述符表及其初始静态数组。 |
| `struct fdtable` | [`include/linux/fdtable.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/fdtable.h) | `max_fds`, `fd` (`struct file **`), `open_fds`, `close_on_exec`, `rcu` | 支持动态扩容与 RCU 无锁读取的文件描述符数组映射层。 |
| `struct file` | [`include/linux/fs.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/fs.h) | `f_path` (`dentry`/`mnt`), `f_op`, `f_pos`, `f_flags`, `f_mapping`, `private_data` | 表示进程与文件之间的一次“打开会话”，独立维护读写偏移 `f_pos`。 |
| `struct dentry` | [`include/linux/dcache.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/dcache.h) | `d_name`, `d_inode`, `d_parent`, `d_subdirs`, `d_hash`, `d_sb`, `d_op` | 内存中的路径名缓存节点，加速文件路径字符串到 `inode` 的解析。 |
| `struct inode` | [`include/linux/fs.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/fs.h) | `i_ino`, `i_mode`, `i_size`, `i_op`, `i_fop`, `i_sb`, `i_mapping` | 代表一个具体文件或目录的元数据实体（权限、大小、块映射），与文件名无关。 |
| `struct super_block` | [`include/linux/fs.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/fs.h) | `s_dev`, `s_blocksize`, `s_type`, `s_op`, `s_root`, `s_inodes`, `s_dirty` | 代表一个已挂载的文件系统实例，掌管全局参数与脏 `inode` 链表。 |
| `struct address_space` | [`include/linux/fs.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/fs.h) | `host`, `page_tree` (`radix_tree_root`), `nrpages`, `i_mmap`, `a_ops` | 连接文件 `inode` 与内存页缓存的枢纽，用基数树实现 `O(log N)` 页偏移查找。 |

### 4. 网络协议栈（Networking Stack）

| 结构体 | `v2.6.24` 头文件定位 | 核心枢纽字段 | 一句话职责 |
| :--- | :--- | :--- | :--- |
| `struct socket` | [`include/linux/net.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/net.h) | `state`, `type`, `ops` (`proto_ops`), `file`, `sk` | 面向用户态 BSD Socket API 与 VFS 层的通用抽象外壳。 |
| `struct sock` | [`include/net/sock.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/net/sock.h) | `__sk_common` (`skc_prot`), `sk_receive_queue`, `sk_write_queue`, `sk_data_ready` | 面向传输层/网络层的核心控制块，承载收发队列、状态机与唤醒回调。 |
| `struct sk_buff` | [`include/linux/skbuff.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/skbuff.h) | `next`/`prev`, `sk`, `dev`, `head`/`data`/`tail`/`end`, `len`, `users` | 贯穿协议栈的报文载体，通过移动 `data`/`tail` 指针实现零拷贝封包与拆包。 |
| `struct net_device` | [`include/linux/netdevice.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/netdevice.h) | `name`, `mtu`, `dev_addr`, `open`/`stop`, `hard_start_xmit`, `qdisc`, `nd_net` | 抽象物理或虚拟网络接口（如 `eth0`/`lo`），封装网卡驱动发包与状态管理（NAPI `poll` 在 `2.6.24` 起独立移入 `struct napi_struct`）。 |

---

## 三、看懂内核源码的 3 个高频 C 语言惯用法

1. **侵入式链表 `struct list_head` + `container_of()`**
   - 内核不在链表节点里存 `void *data`，而是把 `struct list_head` 直接嵌入宿主结构体中。
   - 遍历时通过 `container_of(ptr, type, member)`（即把成员指针减去该成员在结构体内的字节偏移），反推出宿主结构体首地址。同一对象可同时挂在多条链表上（如 `task_struct` 同时拥有 `tasks`、`children`、`sibling`）。
   ```c
   /* include/linux/kernel.h (v2.6.24) */
   #define container_of(ptr, type, member) ({                  \
       const typeof( ((type *)0)->member ) *__mptr = (ptr);    \
       (type *)( (char *)__mptr - offsetof(type, member) );})
   ```
2. **对象模型嵌入 `struct kobject` / `struct kref`**
   - 内核用 C 模拟面向对象的“组合优于继承”：把 `kobject`（含引用计数 `kref` 与 `sysfs` 关联）嵌入具体设备或驱动结构体中。
   - 凡共享对象必用原子引用计数 `kref_get()` / `kref_put()` 管理生命周期，计数归零时才触发 `release` 回调释放内存，避免悬空指针。
   ```c
   struct my_device {
       struct kobject kobj;   /* 内嵌而非指针：通过 container_of 反查宿主 */
       int dev_state;
   };
   ```
3. **函数指针虚表 `struct *_operations`（Vtable 多态）**
   - 内核通过函数指针结构体实现多态解耦：上层框架只管调用接口，具体行为交给底层注册的回调函数表。
   - 经典范例：`sched_class`（调度多态）、`vm_operations_struct`（缺页多态）、`file_operations` / `inode_operations` / `super_operations` / `address_space_operations`（VFS 多态）、`proto_ops` / `proto`（网络协议多态）。

---

## 四、关联精读课程直达

- 进程与命名空间：[02-1 `task_struct` 与命名空间隔离](../docs/ch02-process-and-sched/02-1-task-struct-and-namespaces.md)
- 物理内存层级：[03-2 Node、Zone 与 `struct page`](../docs/ch03-memory-management/03-2-node-zone-and-page.md)
- 进程虚拟地址空间：[04-1 `mm_struct` 与 VMA 虚拟内存区域](../docs/ch04-virtual-memory/04-1-mm-struct-and-vma.md)
- 虚拟文件系统四大对象：[08-1 VFS 四大核心对象全景](../docs/ch08-vfs/08-1-vfs-four-core-objects.md)
- 网络零拷贝报文：[12-1 `sk_buff` 与协议栈零拷贝设计](../docs/ch12-networking/12-1-sk-buff-zero-copy.md)
- 页缓存与基数树：[16-1 页缓存、`address_space` 与基数树](../docs/ch16-page-and-block-cache/16-1-page-cache-and-radix-tree.md)

> 🗂️ **速查导航**：[返回总目录](../README.md) | [02 锁与执行上下文](./02-locking-and-context.md) | [03 内存分配器](./03-memory-allocators.md) | [04 本机观测速查](./04-proc-sys-observability.md)

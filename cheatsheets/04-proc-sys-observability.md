> 🗂️ **速查导航**：[返回总目录](../README.md) | [01 核心数据结构](./01-core-data-structures.md) | [02 锁与执行上下文](./02-locking-and-context.md) | [03 内存分配器](./03-memory-allocators.md)

# 速查手册 04：本机零门槛观测命令与 Linux 2.6 子系统映射表

> 📌 **基准版本**：`Linux 2.6.24`（配合现代 Linux 本机只读观测，零编译、零内核模块加载）
> 🎯 **适用场景**：读完某章内核数据结构后，想立刻在自己电脑的终端里"看到"对应的实时状态，把抽象结构体钉进真实系统输出。

---

## 一、内核观测架构全景：用户态命令如何透视内核？

普通用户态工具无法直接解引用内核地址空间的指针，它们本质上是通过 **伪文件系统（`/proc`、`/sys`）** 或 **专用系统调用（`ptrace`、Netlink Socket、`stat`）**，触发内核里的 `seq_file` / `sysfs` 回调，将内部数据结构动态序列化成文本或报文返回给终端。

```mermaid
flowchart LR
    subgraph CLI["用户态只读观测工具 (Ring 3)"]
        U1["cat / head / grep (文本读取)"]
        U2["ps / vmstat / pmap (进程与内存快照)"]
        U3["strace (系统调用拦截追踪)"]
        U4["ip / ss (网络协议栈查询)"]
        U5["lsmod / modinfo / stat / getfacl / readelf"]
    end

    subgraph IFACE["内核观测接口层 (VFS 与系统调用边界)"]
        I1["/proc 伪文件系统 (procfs + seq_file)"]
        I2["/sys 伪文件系统 (sysfs + kobject)"]
        I3["ptrace() 系统调用 (syscall 入口出口挂钩)"]
        I4["Netlink 套接字 (AF_NETLINK 异步消息)"]
        I5["stat() / getxattr() (VFS 元数据接口)"]
    end

    subgraph KERN["Linux 2.6.24 内核核心子系统 (Ring 0)"]
        K1["进程与调度: task_struct / cfs_rq / sched_entity"]
        K2["物理内存: pg_data_t / zone / buddy / kmem_cache"]
        K3["虚拟内存: mm_struct / vm_area_struct / swap_info_struct"]
        K4["文件系统: vfsmount / dentry / inode / address_space"]
        K5["中断与时间: irq_desc / softirq_vec / clocksource / hrtimer"]
        K6["驱动与网络: kobject / gendisk / module / net_device / tcp_sock"]
    end

    U1 --> I1
    U1 --> I2
    U2 --> I1
    U3 --> I3
    U4 --> I4
    U4 --> I1
    U5 --> I1
    U5 --> I2
    U5 --> I5

    I1 --> K1
    I1 --> K2
    I1 --> K3
    I1 --> K4
    I1 --> K5
    I1 --> K6
    I2 --> K5
    I2 --> K6
    I3 --> K1
    I4 --> K6
    I5 --> K4
```

---

## 二、六大子系统只读观测命令速查矩阵

> 💡 **使用约定**：下表命令均为**安全只读操作**；标注 `(root)` 的条目在现代发行版中需 `sudo` 才能看到完整数值或硬件底层字段。

### 2.1 进程与调度（Process & Scheduler）

| 观测命令 / 文件路径 | 透视的核心结构体与机制（`v2.6.24`） | 关键字段解读 | 对应课程 |
| :--- | :--- | :--- | :--- |
| `cat /proc/self/status` | `task_struct`、`signal_struct`、`mm_struct` | `State`（进程态）、`Tgid/Pid`（线程组）、`VmRSS`、`voluntary_ctxt_switches` | [02-1 进程画像](../docs/ch02-process-and-sched/02-1-task-struct-and-namespaces.md) |
| `ls /proc/<pid>/task/` | `task_struct->thread_group` 链表 | 列出同一进程内全部轻量级线程（LWP）的独立 `pid` 目录 | [02-1 进程画像](../docs/ch02-process-and-sched/02-1-task-struct-and-namespaces.md) |
| `cat /proc/self/sched` | `sched_entity`、`cfs_rq`（CFS 调度实体） | `se.vruntime`（虚拟运行时间）、`nr_switches`、`se.load.weight` | [02-5 CFS 与 vruntime](../docs/ch02-process-and-sched/02-5-cfs-and-vruntime.md) |
| `ps -eo pid,ni,pri,cls,comm` | `task_struct->static_prio` / `sched_class` | `NI`（nice 值）、`PRI`（优先级）、`CLS`（`TS`=CFS、`FF`/`RR`=实时） | [02-4 调度类架构](../docs/ch02-process-and-sched/02-4-scheduler-architecture.md) |
| `vmstat 1 3` | 每 CPU `rq` 统计与内核计数器 | `r`（就绪队列长度）、`in`（硬中断/秒）、`cs`（上下文切换/秒） | [02-3 上下文切换](../docs/ch02-process-and-sched/02-3-context-switch-hardware.md) |

### 2.2 物理内存与虚拟内存（Physical & Virtual Memory）

| 观测命令 / 文件路径 | 透视的核心结构体与机制（`v2.6.24`） | 关键字段解读 | 对应课程 |
| :--- | :--- | :--- | :--- |
| `cat /proc/zoneinfo` | `pg_data_t`、`struct zone` 水位线与 PCP | `pages free/min/low/high`（`kswapd` 唤醒水位）、`pagesets`（每 CPU 缓存） | [03-2 Node/Zone/Page](../docs/ch03-memory-management/03-2-node-zone-and-page.md) |
| `cat /proc/buddyinfo` | `zone->free_area[MAX_ORDER]` 伙伴链表 | 按 `order 0..10`（`4KB..4MB`）展示各管理区连续空闲页块数量 | [03-3 伙伴系统](../docs/ch03-memory-management/03-3-buddy-system-and-antifrag.md) |
| `cat /proc/pagetypeinfo` | `free_area->free_list[MIGRATE_TYPES]` | 按 `Unmovable` / `Reclaimable` / `Movable` 分组展示反碎片状态 | [03-3 伙伴系统](../docs/ch03-memory-management/03-3-buddy-system-and-antifrag.md) |
| `cat /proc/slabinfo` `(root)` | `kmem_cache`、`struct slab` 三链表 | 各类内核对象（`task_struct`、`dentry`、`inode_cache`）活跃数与 slab 数 | [03-5 Slab 分配器](../docs/ch03-memory-management/03-5-slab-allocator.md) |
| `cat /proc/meminfo` | 全局物理页计数器、页缓存与 Slab 汇总 | `MemFree`、`Buffers`/`Cached`、`Active`/`Inactive`、`Dirty`、`Slab` | [03-2](../docs/ch03-memory-management/03-2-node-zone-and-page.md) / [18-2](../docs/ch18-page-reclaim-and-swap/18-2-two-list-lru-algorithm.md) |
| `cat /proc/self/maps` | `mm_struct->mmap`（`vm_area_struct` 链表） | 每行对应一个 VMA：起止虚拟地址、`rwxp` 权限、偏移与映射文件 | [04-1 mm_struct 与 VMA](../docs/ch04-virtual-memory/04-1-mm-struct-and-vma.md) |
| `pmap -x $$` | `vm_area_struct` + 页表遍历（`smaps`） | 展示当前 Shell 各 VMA 的虚拟大小 `Kbytes`、实际驻留 `RSS` 与脏页 `Dirty` | [04-1](../docs/ch04-virtual-memory/04-1-mm-struct-and-vma.md) / [04-3](../docs/ch04-virtual-memory/04-3-page-fault-handler.md) |
| `cat /proc/vmstat` | `vm_event_states`（每 CPU 事件计数） | `pgfault`/`pgmajfault`（缺页）、`pgscan_kswapd`/`pgsteal`（页面回收） | [04-3](../docs/ch04-virtual-memory/04-3-page-fault-handler.md) / [18-3](../docs/ch18-page-reclaim-and-swap/18-3-kswapd-and-direct-reclaim.md) |
| `cat /proc/swaps` | `swap_info_struct` 数组 | 已激活交换区类型（分区/文件）、总容量、已用大小与优先级 | [18-1 Swap 与 Swap Cache](../docs/ch18-page-reclaim-and-swap/18-1-swap-area-and-swap-cache.md) |

### 2.3 VFS、磁盘文件系统与页缓存（VFS, FS & Page Cache）

| 观测命令 / 文件路径 | 透视的核心结构体与机制（`v2.6.24`） | 关键字段解读 | 对应课程 |
| :--- | :--- | :--- | :--- |
| `cat /proc/filesystems` | `file_systems` 全局链表（`file_system_type`） | 已注册文件系统清单；带 `nodev` 前缀表示无底层块设备的伪文件系统 | [08-1 VFS 四大天王](../docs/ch08-vfs/08-1-vfs-four-core-objects.md) |
| `cat /proc/self/mountinfo` | `mnt_namespace` 与 `vfsmount` 挂载树 | 挂载 ID、父挂载 ID、主次设备号、挂载点路径与挂载选项 | [08-2 挂载树与路径查找](../docs/ch08-vfs/08-2-mounts-and-path-lookup.md) |
| `grep . /proc/sys/vm/dirty_*` | `pdflush` 回写阈值与 `sysctl` 参数 | `dirty_background_ratio`、`dirty_ratio`、`dirty_expire_centisecs` | [17-1 pdflush 与 fsync](../docs/ch17-data-synchronization/17-1-pdflush-and-fsync.md) |
| `dumpe2fs -h <dev>` `(root)` | `ext2_super_block` / `ext3` 磁盘超级块 | Block size、Inode count、Blocks per group、Journal inode（Ext3 日志） | [09-1 Ext2 布局](../docs/ch09-ext-filesystems/09-1-ext2-disk-layout.md) / [09-2 Ext3](../docs/ch09-ext-filesystems/09-2-ext3-journaling-jbd.md) |
| `stat <file>` | `struct inode` 元数据（`vfs_getattr`） | `Inode` 号、`Links`（硬链接数）、`Blocks`（512B 扇区数）、`atime/mtime/ctime` | [08-1 VFS 四大天王](../docs/ch08-vfs/08-1-vfs-four-core-objects.md) |
| `getfacl <file>` | `inode_operations->getxattr` 与 POSIX ACL | 展示超越传统 `rwx` 三元组的扩展属性 ACL 条目与 `mask` 掩码 | [11-1 xattr 与 POSIX ACL](../docs/ch11-xattr-and-acl/11-1-xattr-and-posix-acl.md) |

### 2.4 系统调用、中断与时间管理（Syscalls, Interrupts & Time）

| 观测命令 / 文件路径 | 透视的核心结构体与机制（`v2.6.24`） | 关键字段解读 | 对应课程 |
| :--- | :--- | :--- | :--- |
| `strace -f -e trace=file ls` | `TIF_SYSCALL_TRACE`、`ptrace` 与 `sys_call_table` | 实时打印进程发出的每次系统调用名、参数与返回值（`-ENOENT` 等） | [13-1 系统调用分发](../docs/ch13-system-calls/13-1-syscall-entry-and-dispatch.md) |
| `cat /proc/interrupts` | `irq_desc[]` 数组与 `irqaction` 链表 | 中断号、每个 CPU 触发次数、中断控制器类型（IO-APIC）与驱动名 | [14-1 硬件中断与 IDT](../docs/ch14-kernel-activities/14-1-hardware-irq-and-idt.md) |
| `cat /proc/softirqs` | `softirq_vec[NR_SOFTIRQS]` 向量表 | `HI`、`TIMER`、`NET_TX`、`NET_RX`、`BLOCK`、`TASKLET`、`RCU` 每 CPU 次数 | [14-2 软中断与下半部](../docs/ch14-kernel-activities/14-2-bottom-halves-and-workqueues.md) |
| `cat /proc/timer_list` `(root)` | `hrtimer_cpu_base` 与 `clock_event_device` | 活跃高分辨率定时器红黑树、当前时钟源与 `NO_HZ` 无滴答事件设备 | [15-2 hrtimer 与 Tickless](../docs/ch15-time-management/15-2-hrtimer-and-tickless.md) |
| `cat /sys/devices/system/clocksource/clocksource0/current_clocksource` | `struct clocksource` 链表与当前时钟源 | 显示当前高精度单调计时源（如 `tsc`、`hpet`、`acpi_pm`） | [15-1 HZ 与时钟源](../docs/ch15-time-management/15-1-hz-jiffies-and-timer-wheel.md) |

### 2.5 设备驱动、块层与内核模块（Drivers & Modules）

| 观测命令 / 文件路径 | 透视的核心结构体与机制（`v2.6.24`） | 关键字段解读 | 对应课程 |
| :--- | :--- | :--- | :--- |
| `cat /proc/devices` | `chrdevs[]` 与 `major_names[]` 哈希表 | 已注册字符设备与块设备的主设备号（Major Number）与驱动名称 | [06-1 字符设备与 dev_t](../docs/ch06-device-drivers/06-1-char-devices-and-devt.md) |
| `cat /proc/ioports` | `ioport_resource` 资源树（`struct resource`） | x86 I/O 端口地址区间分配树（DMA、PIC、PCI 配置空间等） | [06-1 字符设备与 dev_t](../docs/ch06-device-drivers/06-1-char-devices-and-devt.md) |
| `cat /proc/iomem` | `iomem_resource` 资源树（`struct resource`） | 物理地址空间映射布局（System RAM、内核代码段、PCI MMIO 窗口） | [06-1 字符设备与 dev_t](../docs/ch06-device-drivers/06-1-char-devices-and-devt.md) |
| `ls /sys/bus/pci/devices/` | `bus_type`、`device`、`device_driver` 模型 | PCI 总线发现的全部设备节点（`vendor`/`device`/`driver` 符号链接） | [06-3 统一驱动模型](../docs/ch06-device-drivers/06-3-driver-model-bus-device.md) / [10-2 sysfs](../docs/ch10-pseudo-filesystems/10-2-sysfs-and-libfs.md) |
| `cat /sys/block/*/queue/scheduler` | `gendisk` -> `request_queue` -> `elevator_type` | 方括号 `[...]` 标出当前块设备生效的 I/O 电梯调度器（如 `cfq`/`deadline`） | [06-2 块层 bio 与调度](../docs/ch06-device-drivers/06-2-block-layer-bio-and-iosched.md) |
| `lsmod` | `modules` 全局链表（`struct module`） | 已加载模块名、占用内存字节数、引用计数及依赖方列表 | [07-1 内核模块与热插拔](../docs/ch07-modules/07-1-kernel-modules-and-hotplug.md) |
| `modinfo <mod>` | `.ko` ELF 文件的 `.modinfo` 节 | 模块文件路径、`vermagic`（版本魔数）、`depends` 与参数说明 | [07-1 内核模块与热插拔](../docs/ch07-modules/07-1-kernel-modules-and-hotplug.md) |
| `head -n 20 /proc/kallsyms` | 内核符号表与 `EXPORT_SYMBOL` 导出区 | 内核函数/全局变量的虚拟地址、符号类型（`T`/`t`/`D`）与所属模块 | [07-1 内核模块与热插拔](../docs/ch07-modules/07-1-kernel-modules-and-hotplug.md) |

### 2.6 网络协议栈与审计（Networking & Audit）

| 观测命令 / 文件路径 | 透视的核心结构体与机制（`v2.6.24`） | 关键字段解读 | 对应课程 |
| :--- | :--- | :--- | :--- |
| `cat /proc/net/dev` | `net_device` 与 `net_device_stats` | 各网卡接口收发字节数、包数、错误数与丢包（`drop`）统计 | [12-2 net_device 与 NAPI](../docs/ch12-networking/12-2-netdevice-and-napi.md) |
| `cat /proc/net/softnet_stat` | 每 CPU `softnet_data`（NAPI 收包统计） | 十六进制列：第 1 列已处理包数、第 2 列队列满丢包数、第 3 列预算耗尽次数 | [12-2 net_device 与 NAPI](../docs/ch12-networking/12-2-netdevice-and-napi.md) |
| `cat /proc/net/tcp` | `tcp_hashinfo`（`tcp_sock` / `inet_sock`） | 本地/远端 IP:Port（十六进制）、TCP 状态码（`01`=ESTABLISHED、`0A`=LISTEN） | [12-4 TCP/UDP 与 Socket](../docs/ch12-networking/12-4-tcp-udp-and-socket-vfs.md) |
| `cat /proc/net/netlink` | `nl_table`（`AF_NETLINK` 套接字表） | 各 Netlink 协议族（路由、udev、Audit）监听端口与收发队列长度 | [12-4](../docs/ch12-networking/12-4-tcp-udp-and-socket-vfs.md) / [19-1 Audit](../docs/ch19-audit/19-1-kernel-audit-subsystem.md) |
| `ip route show` | `fib_table` / `fib_hash`（IPv4 路由表） | 通过 `NETLINK_ROUTE` 查询默认网关、子网路由与出口 `net_device` | [12-3 IPv4 路由与 Netfilter](../docs/ch12-networking/12-3-ipv4-routing-and-netfilter.md) |
| `ss -tna` | `inet_diag`（Netlink 直接遍历内核哈希表） | 高效列出所有 TCP 套接字状态、接收队列 `Recv-Q` 与发送队列 `Send-Q` | [12-4 TCP/UDP 与 Socket](../docs/ch12-networking/12-4-tcp-udp-and-socket-vfs.md) |
| `cat /proc/self/loginuid` | `task_struct->loginuid`（审计登录 UID） | 记录最初登录会话的不可篡改 UID（未设置时为 `4294967295` 即 `-1`） | [19-1 Audit 子系统](../docs/ch19-audit/19-1-kernel-audit-subsystem.md) |

---

## 三、配套 5 个纯用户态 C 观察实验直达

除单行终端命令外，本仓库在 [examples/README.md](../examples/README.md) 提供了 5 个无需 `root`、无需内核源码的纯用户态 C 实验。在仓库根目录一键编译并运行全部断言校验：

```bash
make -C examples test
```

| 实验源码 | 对应课程 | 核心验证目标 |
| :--- | :--- | :--- |
| [ch00/intrusive_list.c](../examples/ch00/intrusive_list.c) | [00-2 侵入式数据结构](../docs/ch00-onboarding/00-2-intrusive-data-structures.md) | 复刻 `offsetof`、`container_of`、`list_head` 与单对象挂双链表 |
| [ch02/fork_zombie_obs.c](../examples/ch02/fork_zombie_obs.c) | [02-2 进程的诞生与消亡](../docs/ch02-process-and-sched/02-2-fork-exec-and-exit.md) | 观测 `fork()` 写时复制地址隔离与 `waitpid()` 前的僵尸态 (`State: Z`) |
| [ch04/vma_and_pagefault.c](../examples/ch04/vma_and_pagefault.c) | [04-1](../docs/ch04-virtual-memory/04-1-mm-struct-and-vma.md) / [04-3](../docs/ch04-virtual-memory/04-3-page-fault-handler.md) | 对照 `/proc/self/maps` VMA 布局，并用 `getrusage()` 实测按需调页 Minor Fault |
| [ch08/fd_file_inode_share.c](../examples/ch08/fd_file_inode_share.c) | [08-1 VFS 四大天王](../docs/ch08-vfs/08-1-vfs-four-core-objects.md) | 对比 `dup()` 共享 `struct file`（偏移联动）与独立 `open()` 共享 `struct inode` |
| [ch13/raw_syscall_obs.c](../examples/ch13/raw_syscall_obs.c) | [13-1 跨越特权级高墙](../docs/ch13-system-calls/13-1-syscall-entry-and-dispatch.md) | 按系统调用号直调内核，验证 `-EBADF` 到用户态 `errno` 的转换约定 |

---

> [!NOTE]
> **在现代 64 位 Linux（5.x / 6.x）本机执行上述命令时的常见差异速览**：
> 1. **内核指针脱敏（`kptr_restrict`）**：非 `root` 用户查看 `/proc/kallsyms` 时地址列通常显示全 `0`（由 `/proc/sys/kernel/kptr_restrict` 控制），防止泄露内核布局。
> 2. **Slab 信息权限收紧**：现代发行版默认将 `/proc/slabinfo` 权限设为 `0400`（仅 `root` 可读），且底层可能使用 SLUB 合并同类缓存，部分结构体名称会被别名折叠。
> 3. **物理地址布局隐藏（KASLR）**：非 `root` 用户查看 `/proc/iomem` 时，内核代码/数据段起止地址会显示为 `00000000-00000000`，需 `sudo` 方可看到真实物理范围。
> 4. **透明大页（THP）影响缺页计数**：现代系统开启 THP 后，映射大块匿名内存时可能直接分配 `2MB` 大页，导致 `/proc/vmstat` 或 `getrusage()` 中的 Minor Page Fault 次数比 `4KB` 理论值更少。

---

> 🗂️ **速查导航**：[返回总目录](../README.md) | [01 核心数据结构](./01-core-data-structures.md) | [02 锁与执行上下文](./02-locking-and-context.md) | [03 内存分配器](./03-memory-allocators.md)

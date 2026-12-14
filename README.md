# 一步步读懂 Linux 内核：Linux 2.6 经典双书图解伴读指南 (`step-into-linux-kernel`)

> **面向具备基础 C 语言和 Linux 命令行经验、从未读过内核源码的初学者** —— 零内核编译与虚拟机搭建负担，专注通过 **Mermaid 全景图解**、**去噪核心源码切片**、**本机零门槛观察实验** 与 **设计取舍剖析（Why Before How）**，带你系统通关 Linux 2.6 内核架构。

> [!IMPORTANT]
> **版本与双书定位**：本仓库严格忠实于经典 **Linux 2.6 时代（32 位 IA-32 + Linux `v2.6.24` 为主，`v2.6.11` 补硬件底层）**，避免用现代 6.x 内核的庞大历史包袱干扰初学者的核心架构心智模型：
> - **主干书**：《深入 Linux 内核架构》（Wolfgang Mauerer 著，基于 `v2.6.24`）—— 课程目录 `ch01` ~ `ch19` 严格对齐原书章节编号，聚焦架构抽象、CFS 调度、`procfs`/`sysfs`、VFS 与网络协议栈。
> - **补漏书**：《深入理解 Linux 内核（第 3 版）》（Bovet & Cesati 著，基于 `v2.6.11`）—— 在 x86 分段分页、上下文切换汇编、IDT 中断门、信号传递栈帧等硬件交界处提供 `[硬件特写]` 深度补漏。
> - **在线源码直链**：所有代码切片均附 [Bootlin Elixir (`v2.6.24` / `v2.6.11`)](https://elixir.bootlin.com/linux/v2.6.24/source) 精确路径直链，浏览器一点即可跳转符号定义。

---

## 一、 三阶推荐闯关路线图

原书《深入 Linux 内核架构》将 **第 13 章（系统调用）** 与 **第 14 章（中断与下半部）** 排在靠后位置，而将 **第 16~18 章（页缓存/回写/页面回收）** 与内存、VFS 隔开。为了让你**既能按原书编号随时查书，又能按最顺滑的认知坡度入门**，推荐按以下三阶顺序通关：

```mermaid
flowchart TD
    subgraph S1["第一阶：破冰与执行基石 (先搞懂内核如何被驱动运转)"]
        C00["Ch00 内核源码阅读破冰 (4课)"] --> C01["Ch01 内核全局图景与 kobject (2课)"]
        C01 --> C13["Ch13 系统调用：主动进入内核 (1课)"]
        C13 --> C14["Ch14 中断与下半部：硬件异步驱动 (2课)"]
        C14 --> C02["Ch02 进程生命周期与 CFS 调度 (5课)"]
        C02 --> C05["Ch05 内核锁机制与 IPC (3课)"]
    end

    subgraph S2["第二阶：内存与存储大闭环 (打通 RAM ↔ VFS ↔ 磁盘)"]
        C03["Ch03 物理内存：x86寻址 + Buddy + Slab (5课)"] --> C04["Ch04 进程虚拟内存：VMA + mmap + 缺页 (3课)"]
        C04 --> C08["Ch08 虚拟文件系统 VFS (3课)"]
        C08 --> C16["Ch16 页缓存与块缓存 (1课)"]
        C16 --> C17["Ch17 数据同步与 pdflush (1课)"]
        C17 --> C18["Ch18 页面回收、LRU 与 Swap (3课)"]
        C08 --> C09["Ch09 Ext2 / Ext3 磁盘文件系统 (2课)"]
        C08 --> C10["Ch10 伪文件系统 procfs 与 sysfs (2课)"]
    end

    subgraph S3["第三阶：外设、时间、网络与进阶选读"]
        C07["Ch07 内核模块动态扩展 (1课)"] --> C06["Ch06 设备驱动与块层 I/O 调度 (3课)"]
        C15["Ch15 时间管理：时间轮与 hrtimer (2课)"]
        C12["Ch12 网络协议栈全景：sk_buff 到 TCP (4课)"]
        OPT["🌟进阶选读：Ch11 xattr/ACL & Ch19 Audit (2课)"]
    end

    S1 --> S2
    S2 --> S3
```

---

## 二、 全局速查手册与本机观察实验

- **全局防迷路速查表（`cheatsheets/`）**
  - [01 - 四大子系统核心结构体关系全景图](./cheatsheets/01-core-data-structures.md)
  - [02 - 进程上下文 vs 中断上下文 & 内核锁选型速查矩阵](./cheatsheets/02-locking-and-context.md)
  - [03 - 内核内存分配器全景对比 & GFP 掩码速查](./cheatsheets/03-memory-allocators.md)
  - [04 - 本机零门槛观测命令与 Linux 2.6 子系统映射表](./cheatsheets/04-proc-sys-observability.md)
- **零门槛用户态观察实验（`examples/`）**
  - 详见 [examples/README.md](./examples/README.md)，无需内核编译环境，在仓库根目录直接运行 `make -C examples test` 即可验证全部 5 个纯用户态 C 实验。

---

## 三、 全书 20 章（共 49 课）总目录

### 第 0 章：内核源码阅读破冰（前置提炼附录 A/B/C/D/E）
| 课号 | 课程链接 | 核心主题 | 双书对应 |
| :---: | :--- | :--- | :--- |
| `00-1` | [源码树全景与免编译阅读法](./docs/ch00-onboarding/00-1-source-tree-and-reading-guide.md) | 顶层目录划分、Kconfig/Kbuild 解耦、Bootlin 查阅法 | 架构附录B/F；理解第1章 |
| `00-2` | [内核 C 语言黑魔法（上）：侵入式数据结构](./docs/ch00-onboarding/00-2-intrusive-data-structures.md) | `list_head`、`offsetof`、`container_of` 与红黑树/基数树 | 架构第1章/附录C；理解第3章 |
| `00-3` | [内核 C 语言黑魔法（下）：GNU C 扩展与面向对象](./docs/ch00-onboarding/00-3-gnu-c-and-oop-in-c.md) | 函数指针表多态、`likely/unlikely`、`__init`、`per_cpu`、内联汇编 | 架构附录C/A；理解前言 |
| `00-4` | [从按下电源到 `init` 进程：系统启动与 ELF 速览](./docs/ch00-onboarding/00-4-boot-journey-and-elf.md) | 实模式→保护模式→`start_kernel()`→PID 1 与 ELF 结构 | 架构附录D/E；理解附录一 |

### 第 1 章：简介和概述
| 课号 | 课程链接 | 核心主题 | 双书对应 |
| :---: | :--- | :--- | :--- |
| `01-1` | [Linux 内核全局地图：微内核 vs 宏内核的务实折中](./docs/ch01-overview/01-1-kernel-panorama.md) | 模块化宏内核权衡与核心子系统全景咬合 | 架构第1章 1.1~1.3；理解第1章 |
| `01-2` | [内核统一对象模型基石：`kobject`、`kset` 与引用计数](./docs/ch01-overview/01-2-kobject-and-refcount.md) | 生命周期管理、`kref`、`kobject` 与 `/sys` 层次映射 | 架构第1章 1.3.14~1.6；理解第13章 |

### 第 2 章：进程管理和调度
| 课号 | 课程链接 | 核心主题 | 双书对应 |
| :---: | :--- | :--- | :--- |
| `02-1` | [进程的画像：`task_struct`、线程本质与命名空间](./docs/ch02-process-and-sched/02-1-task-struct-and-namespaces.md) | 进程与线程统一抽象、`thread_info`、PID 与 `nsproxy` | 架构第2章 2.1~2.3；理解第3章 |
| `02-2` | [进程的诞生与消亡：`fork`（写时复制）、`exec` 与僵尸态](./docs/ch02-process-and-sched/02-2-fork-exec-and-exit.md) | `do_fork`、COW、`do_execve` 与 `do_exit`/`TASK_ZOMBIE` | 架构第2章 2.4/附录E；理解第3/20章 |
| `02-3` | [[硬件特写] 进程上下文切换：`switch_to` 到底切了什么？](./docs/ch02-process-and-sched/02-3-context-switch-hardware.md) | `context_switch`、CR3 切换与 x86 `switch_to` 汇编拆解 | 架构第2章 2.5.4/附录A；理解第3章 |
| `02-4` | [调度器架构演进与模块化调度类 `sched_class`](./docs/ch02-process-and-sched/02-4-scheduler-architecture.md) | `O(1)` 调度器局限与 `sched_class` 插件化主调度器 | 架构第2章 2.5；理解第7章 |
| `02-5` | [完全公平调度器（CFS）与虚拟运行时间 `vruntime`](./docs/ch02-process-and-sched/02-5-cfs-and-vruntime.md) | 红黑树组织、`vruntime` 加权计算、实时调度与 SMP 均衡 | 架构第2章 2.6~2.9 |

### 第 3 章：物理内存管理
| 课号 | 课程链接 | 核心主题 | 双书对应 |
| :---: | :--- | :--- | :--- |
| `03-1` | [[硬件特写] x86 分段、多级分页与 3G/1G 地址空间划分](./docs/ch03-memory-management/03-1-x86-paging-and-address-split.md) | 弱化分段、四级页表抽象、TLB 与 32 位高端内存成因 | 架构第3章 3.1/3.3/3.4.2；理解第2章 |
| `03-2` | [物理内存的组织层级：Node (`pg_data_t`) → Zone → Page](./docs/ch03-memory-management/03-2-node-zone-and-page.md) | NUMA/UMA 抽象、水位线、bootmem 与 `struct page` 复用艺术 | 架构第3章 3.2/3.4；理解第8章 |
| `03-3` | [伙伴系统（Buddy System）与反碎片设计](./docs/ch03-memory-management/03-3-buddy-system-and-antifrag.md) | `2^order` 分裂合并、`MIGRATE_*` 迁移类型分组与 PCP 缓存 | 架构第3章 3.5.1~3.5.6；理解第8章 |
| `03-4` | [不连续物理页映射：`vmalloc` 与高端内存永久/临时映射](./docs/ch03-memory-management/03-4-vmalloc-and-highmem-mapping.md) | `vmalloc` 区域、`kmap`、`kmap_atomic` 与 TLB 刷新代价 | 架构第3章 3.5.7~3.5.8；理解第8章 |
| `03-5` | [Slab 分配器：内核小对象的“预制件工厂”与缓存着色](./docs/ch03-memory-management/03-5-slab-allocator.md) | `kmem_cache`、三链表、每 CPU 缓存、缓存着色与 `kmalloc` | 架构第3章 3.6~3.8；理解第8章 |

### 第 4 章：进程虚拟内存
| 课号 | 课程链接 | 核心主题 | 双书对应 |
| :---: | :--- | :--- | :--- |
| `04-1` | [进程虚拟地址空间：`mm_struct` 与虚拟内存区域 `vm_area_struct`](./docs/ch04-virtual-memory/04-1-mm-struct-and-vma.md) | 虚拟布局、VMA 链表+红黑树双索引与区域合并 | 架构第4章 4.1~4.5；理解第9章 |
| `04-2` | [内存映射 `mmap`、堆管理 `brk` 与反向映射（rmap）](./docs/ch04-virtual-memory/04-2-mmap-brk-and-rmap.md) | `do_mmap`、`prio_tree`、`anon_vma` 反向映射与 `do_brk` | 架构第4章 4.6~4.9；理解第9/16/17章 |
| `04-3` | [缺页异常处理（Page Fault）全景决策树](./docs/ch04-virtual-memory/04-3-page-fault-handler.md) | `do_page_fault` 分流：按需调页、匿名页、COW 与内核修正表 | 架构第4章 4.10~4.14；理解第9章 |

### 第 5 章：锁与进程间通信
| 课号 | 课程链接 | 核心主题 | 双书对应 |
| :---: | :--- | :--- | :--- |
| `05-1` | [内核并发的根源与忙等锁：原子操作、自旋锁与内存屏障](./docs/ch05-locking-and-ipc/05-1-concurrency-and-spinlocks.md) | 并发源、自旋锁与关中断组合矩阵、内存/优化屏障 | 架构第5章 5.1~5.2.2/5.2.5~5.2.7；理解第5章 |
| `05-2` | [睡眠锁与无锁读巅峰设计：信号量、互斥量与 RCU](./docs/ch05-locking-and-ipc/05-2-sleeping-locks-and-rcu.md) | `semaphore`/`mutex`、RCU 宽限期与每 CPU 计数器 | 架构第5章 5.2.3~5.2.4/5.2.8~5.2.10；理解第5章 |
| `05-3` | [用户态进程间通信（IPC）内核底座：管道、信号与 System V IPC](./docs/ch05-locking-and-ipc/05-3-ipc-pipes-and-signals.md) | System V IPC、管道缓冲区与信号用户栈劫持 `sigreturn` | 架构第5章 5.3~5.5；理解第11/19章 |

### 第 6 章：设备驱动程序
| 课号 | 课程链接 | 核心主题 | 双书对应 |
| :---: | :--- | :--- | :--- |
| `06-1` | [“一切皆文件”如何接通硬件：设备号、字符设备与 `ioctl`](./docs/ch06-device-drivers/06-1-char-devices-and-devt.md) | `dev_t`、`cdev`、I/O 端口与 I/O 内存资源管理 | 架构第6章 6.1~6.4/6.6；理解第13章 |
| `06-2` | [块设备核心架构：`gendisk`、`bio` 与请求队列 `request_queue`](./docs/ch06-device-drivers/06-2-block-layer-bio-and-iosched.md) | 通用块层、`bio` 散列段合并与电梯 I/O 调度器 | 架构第6章 6.5；理解第14章 |
| `06-3` | [统一设备驱动模型：总线（Bus）、设备（Device）与驱动（Driver）](./docs/ch06-device-drivers/06-3-driver-model-bus-device.md) | `bus_type`/`device`/`device_driver` 自动匹配与 PCI/USB 案例 | 架构第6章 6.7~6.8；理解第13章 |

### 第 7 章：模块
| 课号 | 课程链接 | 核心主题 | 双书对应 |
| :---: | :--- | :--- | :--- |
| `07-1` | [动态扩展运行中的内核：`.ko` 重定位、`EXPORT_SYMBOL` 与热插拔](./docs/ch07-modules/07-1-kernel-modules-and-hotplug.md) | `sys_init_module`、内核内动态链接、依赖计数、版本校验与 `kmod` | 架构第7章；理解附录二 |

### 第 8 章：虚拟文件系统（VFS）
| 课号 | 课程链接 | 核心主题 | 双书对应 |
| :---: | :--- | :--- | :--- |
| `08-1` | [VFS 四大天王：`super_block`、`inode`、`dentry` 与 `file`](./docs/ch08-vfs/08-1-vfs-four-core-objects.md) | 通用文件模型、进程 `files_struct` 与 dentry 缓存 | 架构第8章 8.1~8.3；理解第12章 |
| `08-2` | [文件系统挂载树与路径名查找 `do_path_lookup`](./docs/ch08-vfs/08-2-mounts-and-path-lookup.md) | `vfsmount` 挂载命名空间、跨挂载点跳转与符号链接解析 | 架构第8章 8.4.1；理解第12章 |
| `08-3` | [`open` / `read` / `write` 的奇幻漂流：VFS 标准函数桥接层](./docs/ch08-vfs/08-3-vfs-open-read-write.md) | `filp_open`、`vfs_read`/`vfs_write`、通用读写与权限检查 | 架构第8章 8.4.2~8.6；理解第12/16章 |

### 第 9 章：Ext 文件系统族
| 课号 | 课程链接 | 核心主题 | 双书对应 |
| :---: | :--- | :--- | :--- |
| `09-1` | [Ext2 磁盘布局美学：块组（Block Group）、位图与三级间接块寻址](./docs/ch09-ext-filesystems/09-1-ext2-disk-layout.md) | 超级块冗余、局部性块组、多级间接指针与预分配策略 | 架构第9章 9.1~9.2；理解第18章 |
| `09-2` | [从 Ext2 到 Ext3：掉电崩溃一致性与日志（JBD）的三种模式](./docs/ch09-ext-filesystems/09-2-ext3-journaling-jbd.md) | JBD 事务日志、`journal`/`ordered`/`writeback` 权衡 | 架构第9章 9.3~9.4；理解第18章 |

### 第 10 章：无持久存储的文件系统
| 课号 | 课程链接 | 核心主题 | 双书对应 |
| :---: | :--- | :--- | :--- |
| `10-1` | [`procfs` 与 `seq_file`：内核向用户空间敞开的动态透视窗](./docs/ch10-pseudo-filesystems/10-1-procfs-and-seq-file.md) | `proc_dir_entry`、`/proc/<pid>`、`sysctl` 与 `seq_file` 迭代器 | 架构第10章 10.1~10.2.1；理解第12章 |
| `10-2` | [`sysfs` 与 `libfs`：从混乱的 `/proc` 走向结构化的内核对象树](./docs/ch10-pseudo-filesystems/10-2-sysfs-and-libfs.md) | `sysfs_dirent`、`kobject` 属性映射、`libfs` 与 `debugfs` | 架构第10章 10.2.2~10.4；理解第13章 |

### 第 11 章：`[🌟进阶选读]` 扩展属性和访问控制表
| 课号 | 课程链接 | 核心主题 | 双书对应 |
| :---: | :--- | :--- | :--- |
| `11-1` | [[🌟进阶选读] 突破传统 `rwx` 三元组：扩展属性（xattr）与 POSIX ACL 实现](./docs/ch11-xattr-and-acl/11-1-xattr-and-posix-acl.md) | VFS xattr 接口、Ext2/Ext3 扩展属性块与 POSIX ACL 权限校验 | 架构第11章 |

### 第 12 章：网络子系统
| 课号 | 课程链接 | 核心主题 | 双书对应 |
| :---: | :--- | :--- | :--- |
| `12-1` | [网络栈的灵魂载体：`sk_buff`（套接字缓冲区）零拷贝包头设计](./docs/ch12-networking/12-1-sk-buff-zero-copy.md) | 分层模型、网络命名空间与 `head/data/tail/end` 指针滑动 | 架构第12章 12.1~12.6 |
| `12-2` | [链路层收包风暴防御：从硬中断到 NAPI 轮询机制](./docs/ch12-networking/12-2-netdevice-and-napi.md) | `net_device`、中断活锁问题、`NET_RX_SOFTIRQ` 与 NAPI 预算轮询 | 架构第12章 12.7 |
| `12-3` | [网络层（IPv4）路由分片与 Netfilter 五大钩子架构](./docs/ch12-networking/12-3-ipv4-routing-and-netfilter.md) | `ip_rcv`、路由表查找、IP 分片重组与 Netfilter 5 大 Hook | 架构第12章 12.8 |
| `12-4` | [传输层（UDP/TCP 状态机）与 Socket 如何伪装成 VFS 文件](./docs/ch12-networking/12-4-tcp-udp-and-socket-vfs.md) | UDP/TCP 连接队列与重传、`socket`/`sock`/`file` 三层桥接与 Netlink | 架构第12章 12.9~12.12 |

### 第 13 章：系统调用
| 课号 | 课程链接 | 核心主题 | 双书对应 |
| :---: | :--- | :--- | :--- |
| `13-1` | [跨越特权级高墙：从 `int 0x80` / `sysenter` 到系统调用表分发](./docs/ch13-system-calls/13-1-syscall-entry-and-dispatch.md) | Ring 3→Ring 0 切栈、`sys_call_table`、`copy_from_user` 与 `ptrace` | 架构第13章/附录A；理解第10章 |

### 第 14 章：内核活动（中断与下半部）
| 课号 | 课程链接 | 核心主题 | 双书对应 |
| :---: | :--- | :--- | :--- |
| `14-1` | [[硬件特写] 硬件中断与异常：IDT 门描述符、`irq_desc` 与中断流程](./docs/ch14-kernel-activities/14-1-hardware-irq-and-idt.md) | 异常/中断分类、IDT、APIC、`irq_desc`/`irqaction` 与借壳执行 | 架构第14章 14.1；理解第4章 |
| `14-2` | [上半部 vs 下半部的设计哲学：Softirq、Tasklet、工作队列与等待队列](./docs/ch14-kernel-activities/14-2-bottom-halves-and-workqueues.md) | 软中断、`ksoftirqd`、Tasklet、Workqueue、等待队列与完成量 | 架构第14章 14.2~14.5；理解第4章 |

### 第 15 章：时间管理
| 课号 | 课程链接 | 核心主题 | 双书对应 |
| :---: | :--- | :--- | :--- |
| `15-1` | [系统的心跳节拍：`HZ`、`jiffies` 与经典时间轮动态定时器](./docs/ch15-time-management/15-1-hz-jiffies-and-timer-wheel.md) | 周期时钟、5 级级联时间轮、`clocksource` 与 `clock_event_device` | 架构第15章 15.1~15.3；理解第6章 |
| `15-2` | [迈向纳秒级与节能时代：高分辨率定时器 `hrtimer` 与动态无滴答（Tickless）](./docs/ch15-time-management/15-2-hrtimer-and-tickless.md) | 红黑树 `hrtimer`、`NO_HZ` 动态停表、广播模式与进程时间统计 | 架构第15章 15.4~15.9 |

### 第 16 章：页缓存和块缓存
| 课号 | 课程链接 | 核心主题 | 双书对应 |
| :---: | :--- | :--- | :--- |
| `16-1` | [弥合内存与磁盘的鸿沟：`address_space`、基数树（Radix Tree）与 `buffer_head`](./docs/ch16-page-and-block-cache/16-1-page-cache-and-radix-tree.md) | 统一页缓存、基数树索引与标记、预读机制及块缓存融合 | 架构第16章；理解第15章 |

### 第 17 章：数据同步
| 课号 | 课程链接 | 核心主题 | 双书对应 |
| :---: | :--- | :--- | :--- |
| `17-1` | [脏页何时落盘：`pdflush` 回写线程、拥塞控制与 `fsync`](./docs/ch17-data-synchronization/17-1-pdflush-and-fsync.md) | 周期/阈值双触发回写、`backing_dev_info` 拥塞控制与膝上模式 | 架构第17章；理解第15章 |

### 第 18 章：页面回收和页交换
| 课号 | 课程链接 | 核心主题 | 双书对应 |
| :---: | :--- | :--- | :--- |
| `18-1` | [哪些页能丢、哪些页必须换出？Swap 区组织与 Swap Cache](./docs/ch18-page-reclaim-and-swap/18-1-swap-area-and-swap-cache.md) | 可回收页分类、交换区槽位映射与 Swap Cache 防竞态 | 架构第18章 18.1~18.5；理解第17章 |
| `18-2` | [经典双链表近似 LRU 算法：`active_list` 与 `inactive_list`](./docs/ch18-page-reclaim-and-swap/18-2-two-list-lru-algorithm.md) | 二次机会状态机、防单次扫描污染与 `shrink_zone` 隔离回收 | 架构第18章 18.6；理解第17章 |
| `18-3` | [后台回收 `kswapd` vs 直接回收、Shrinker 与换入缺页恢复](./docs/ch18-page-reclaim-and-swap/18-3-kswapd-and-direct-reclaim.md) | 水位线唤醒、`swappiness`、Slab Shrinker 与交换令牌防颠簸 | 架构第18章 18.7~18.11；理解第17章 |

### 第 19 章：`[🌟进阶选读]` 审计
| 课号 | 课程链接 | 核心主题 | 双书对应 |
| :---: | :--- | :--- | :--- |
| `19-1` | [[🌟进阶选读] 内核黑匣子：Audit 子系统与系统调用追踪挂钩](./docs/ch19-audit/19-1-kernel-audit-subsystem.md) | 审计规则树、系统调用入口/出口低开销拦截与 Netlink 上报 | 架构第19章 |

---

## 四、 每节课的“六步伴读闭环”学习法

1. **核心矛盾与设计取舍（Why Before How）**：先想清楚“最直觉的笨办法为什么不行”，再看 Linux 2.6 的解法。
2. **全景可视化图解（Mermaid）**：先看数据结构指针拓扑和状态流转图，建立空间直觉。
3. **核心源码切片精讲**：结合 Bootlin `v2.6.24` / `v2.6.11` 精确直链，读懂 20~50 行最核心的骨架代码。
4. **本机终端小观察**：敲几条只读命令或跑一遍 `examples/`，把抽象概念钉进真实系统输出里。
5. **双书伴读导航**：带着问题去翻《深入 Linux 内核架构》必读小节与《深入理解 Linux 内核》硬件补漏小节。
6. **自测思考题**：合上解析先口头回答，再点开折叠参考答案对照验证。

---

## 五、 开源协议

本仓库采用双协议许可，详见 [LICENSE](./LICENSE)：
- 课程文档与图解：**CC-BY-SA-4.0**
- `examples/` 配套 C 语言源码与构建脚本：**MIT License**

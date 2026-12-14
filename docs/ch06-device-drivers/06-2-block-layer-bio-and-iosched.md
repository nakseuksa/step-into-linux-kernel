> 📚 **课程导航**：[上一课：06-1 字符设备与设备号](./06-1-char-devices-and-devt.md) | [返回总目录](../../README.md) | [下一课：06-3 统一设备驱动模型](./06-3-driver-model-bus-device.md)

# 06-2 块设备核心架构：gendisk、bio 与请求队列 request_queue

> ⏱️ **预计阅读时间**：20~25 分钟
> 🎯 **内核版本基准**：`Linux 2.6.24`（辅以 `Linux 2.6.11` 底层硬件视角）
> 🔑 **核心关键词**：`block_device`、`gendisk`、`hd_struct`、`bio` / `bio_vec`、`request_queue`、队列插拔（Plugging）、I/O 调度器（Noop / Deadline / Anticipatory / CFQ）

---

## 一、核心矛盾与设计取舍（Why Before How）

上一课我们看到，字符设备的 I/O 路径非常干脆：用户态调一次 `read()`，VFS 通过 `file_operations` 直接调进驱动的 `read` 回调，驱动立刻操作硬件寄存器并返回数据。

那么，面对硬盘、U 盘、SSD 这类**块设备（Block Device）**，如果照搬字符设备的“来一个 `read()` 就立刻操作硬件”的朴素思路，会发生什么？答案是**灾难性的性能雪崩与架构失控**，根源在于三大核心矛盾：

1. **毫秒级机械寻道 vs 微秒级连续传输**：机械硬盘（HDD）的物理读写必须移动磁头（寻道）并等待盘片旋转，一次随机寻道耗时高达 **5~10 ms**，而磁头就位后的连续数据传输仅需微秒级。如果内核把来自不同进程的零散 4 KB 读写立刻下发硬件，磁头就会在内外磁道间剧烈“抽风”，磁盘吞吐量暴跌一个数量级以上。
2. **2.4 时代 `buffer_head` 的单块瓶颈与高端内存困境**：在 Linux 2.4 及更早版本中，块层以单个文件系统块（`struct buffer_head`）为单位下发 I/O。它不仅要求每个块都分配沉重的描述符，还习惯用内核虚拟地址指向缓冲区，既难以直接操作 32 位系统下的**高端内存（`ZONE_HIGHMEM`）**，也无法优雅地发挥现代磁盘控制器的**分散-聚集（Scatter-Gather）DMA** 能力（一次把磁盘上连续的扇区读写到物理内存中多段不连续的页框里）。
3. **整盘与分区的抽象割裂**：用户既可以把 `/dev/sda1` 当作独立设备挂载文件系统，也可以直接读写整盘 `/dev/sda`；而底层硬盘驱动只认识整盘从 0 开始的物理扇区号。如何让上层把分区当独立设备用，同时让底层驱动彻底忘记分区的存在？

### Linux 2.6 的工程取舍

为了同时化解上述三大矛盾，Linux 2.6 彻底重构了块设备子系统，确立了三项核心设计取舍：

- **蓄水池批处理 + 电梯调度（Plugging & Elevator）**：读/写请求到达块设备层后**绝不立刻发给硬件**，而是先进入**请求队列（`request_queue`）**。内核甚至会故意把队列“堵住”（Plugging）几毫秒，趁机把相邻扇区的零散 I/O **合并（Merge）**成大块传输，再由**I/O 调度器（电梯算法）**按扇区号**排序（Sort）**，最后一次性“拔塞”（Unplugging）交由驱动策略例程异步执行。
- **三层物理设备拓扑解耦**：用 `struct block_device` 承接 VFS 对整盘或单个分区的访问，用 `struct gendisk` + `struct hd_struct` 统一描述一块物理磁盘及其分区表，再把所有 I/O 汇聚到挂在 `gendisk` 下的同一个 `struct request_queue` 中。分区偏移在通用块层自动换算，底层驱动无需感知分区。
- **全新轻量级容器 `struct bio` + `bio_vec`**：Linux 2.6 引入 `bio` 彻底取代 `buffer_head` 作为通用块层的 I/O 描述单位。它直接持有 `struct page *` 数组，天然支持高端内存与 Scatter-Gather DMA，一次描述多段不连续内存页。

> [!TIP]
> **先理清块设备层最容易混淆的三个“长度单位”**：
>
> | 术语 | 层级 | 典型大小 | 核心含义 |
> | :--- | :--- | :--- | :--- |
> | **扇区（Sector）** | 硬件最小传输单位 | 512 字节（Linux 惯例） | 磁盘控制器寻址的基准单位，内核用 `sector_t` 表示线性扇区号 |
> | **块（Block）** | VFS / 文件系统单位 | 512 / 1024 / 2048 / 4096 字节 | 连续若干个扇区，必须是 2 的幂且不超过一个内存页（IA-32 最大 4 KB） |
> | **段（Segment）** | 通用块层 / DMA 单位 | 一页或页内连续片段 | 由 `struct bio_vec` 描述，是分散-聚集 DMA 传输的内存单元 |

---

## 二、全景可视化图解（Mermaid Visual Map）

### 图 1：块设备三层抽象与 `bio` / `request` 指针拓扑

下面这张图完整描绘了从 VFS 看到的分区/整盘（`block_device`），到通用磁盘（`gendisk`）与分区表（`hd_struct`），再到请求队列（`request_queue`）、请求描述符（`request`）和分散-聚集内存段（`bio` -> `bio_vec` -> `page`）的指针关系：

```mermaid
flowchart TD
    subgraph S1["VFS 视角的块设备入口 (bdev 伪文件系统)"]
        BD1["struct block_device (分区 sda1)"]
        BD0["struct block_device (整盘 sda)"]
        BD1 -->|"bd_contains"| BD0
    end

    subgraph S2["通用磁盘与分区抽象 (genhd.h)"]
        GD["struct gendisk (物理磁盘 sda)"]
        HD1["struct hd_struct (分区1: start_sect, nr_sects)"]
        HD2["struct hd_struct (分区2: start_sect, nr_sects)"]
        GD -->|"part[0]"| HD1
        GD -->|"part[1]"| HD2
    end

    BD1 -->|"bd_disk"| GD
    BD0 -->|"bd_disk"| GD
    BD1 -.->|"bd_part (共享分区描述符)"| HD1

    subgraph S3["请求队列与 I/O 调度层 (blkdev.h)"]
        RQ["struct request_queue (queue_head + elevator)"]
        REQ1["struct request (合并后的相邻扇区请求)"]
        REQ2["struct request (下一个排序请求)"]
        RQ -->|"queue_head"| REQ1
        REQ1 <-->|"queuelist"| REQ2
    end

    GD -->|"queue"| RQ

    subgraph S4["通用块层 BIO 与分散-聚集 DMA (bio.h)"]
        BIO1["struct bio (起始扇区 bi_sector)"]
        BIO2["struct bio (被合并的相邻 bio)"]
        VEC["struct bio_vec 数组 (bi_io_vec)"]
        P1["struct page (物理页框 A)"]
        P2["struct page (物理页框 B, 可不连续)"]
        REQ1 -->|"bio"| BIO1
        REQ1 -.->|"biotail"| BIO2
        BIO1 -->|"bi_next"| BIO2
        BIO1 -->|"bi_io_vec"| VEC
        VEC -->|"bv_page[0]"| P1
        VEC -->|"bv_page[1]"| P2
    end
```

### 图 2：从 `submit_bio()` 到驱动 `request_fn()` 的提交流程与蓄水池插拔

当文件系统或页缓存需要真正读写磁盘时，请求会经历**防递归展开 -> 分区扇区重映射 -> 合并/排序 -> 队列插拔（Plug/Unplug）-> 硬件策略例程**的完整生命周期：

```mermaid
flowchart TD
    A["上层构造 struct bio 并调用 submit_bio()"] --> B["generic_make_request() 展平递归 bio_list"]
    B --> C["__generic_make_request()"]
    C --> D["bdev_get_queue() 获取 request_queue"]
    D --> E["blk_partition_remap() 分区扇区号 + start_sect"]
    E --> F["q->make_request_fn (默认 __make_request)"]
    F --> G{"elv_queue_empty() 队列是否为空?"}

    G -->|"是 (队列空闲)"| H["blk_plug_device() 置 QUEUE_FLAG_PLUGGED 并启动 3ms 定时器"]
    H --> I["get_request_wait() 分配新 struct request 并入队"]

    G -->|"否 (已有待决请求)"| J["elv_merge() 询问电梯能否合并"]
    J -->|"BACK_MERGE / FRONT_MERGE"| K["将 bio 并入已有 request 并更新扇区计数"]
    J -->|"NO_MERGE"| L["分配新 request 并按电梯算法排序插入队列"]

    I --> M{"触发拔塞条件? (同步 BIO_RW_SYNC / 达 unplug_thresh / 3ms 到期)"}
    K --> M
    L --> M

    M -->|"否 (继续蓄水等待合并)"| N["返回上层, 进程按需睡眠等待 I/O 完成"]
    M -->|"是 (拔出队列)"| O["__generic_unplug_device() 清除 PLUGGED 标志"]
    O --> P["调用驱动策略例程 q->request_fn(q) 下发 DMA 命令"]
    P --> Q["硬件中断完成 -> end_request() -> 回调 bio->bi_end_io()"]
```

---

## 三、核心数据结构与源码切片精讲（Curated Code Tour）

### 切片 1：通用磁盘 `struct gendisk` 与分区描述符 `struct hd_struct`

源码位置：[`include/linux/genhd.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/genhd.h)（Linux `v2.6.24` 精简版）

```c
struct hd_struct {
    sector_t start_sect;            /* 该分区在整盘中的起始扇区号 */
    sector_t nr_sects;              /* 该分区包含的扇区总数 */
    struct kobject kobj;            /* 嵌入内核对象，父对象指向所属 gendisk->kobj */
    int policy, partno;             /* policy=1 表示只读；partno 为分区号 */
    /* 省略读写扇区统计字段 */
};

struct gendisk {
    int major;                      /* 磁盘主设备号 */
    int first_minor;                /* 首个次设备号（通常对应整盘） */
    int minors;                     /* 允许的最大次设备号数，=1 表示不可分区 */
    char disk_name[32];             /* 磁盘名，展示在 /sys/block 和 /proc/partitions */
    struct hd_struct **part;        /* 分区指针数组，按分区号索引 */
    struct block_device_operations *fops; /* open/release/ioctl/media_changed 等 */
    struct request_queue *queue;    /* 指向该磁盘的请求队列 */
    void *private_data;             /* 驱动私有数据 */
    sector_t capacity;              /* 整盘总容量（以 512B 扇区计） */
    int flags;                      /* 如 GENHD_FL_UP / GENHD_FL_REMOVABLE */
    struct device *driverfs_dev;    /* 关联统一设备模型中的物理硬件 device */
    struct kobject kobj;            /* 嵌入 kobject，挂入 block_subsys */
};
```

| 关键成员 | 所属结构 | 工程作用 |
| :--- | :--- | :--- |
| `bd_contains` / `bd_disk` / `bd_part` | `struct block_device` | 将分区 `block_device` 链接到整盘 `block_device`、共享的 `gendisk` 以及对应 `hd_struct` |
| `part` | `struct gendisk` | 指向 `hd_struct *` 数组；仅在 `alloc_disk(minors)` 时分配指针槽，扫描出实际分区后由 `add_partition()` 分配实体 |
| `fops` | `struct gendisk` | `block_device_operations` 里**没有 `read`/`write`**！因为块设备读写全部走 VFS 标准 `def_blk_fops` 和请求队列，驱动只提供 `open`/`release`/`ioctl`/`media_changed` 等控制接口 |
| `queue` | `struct gendisk` | 指向该物理磁盘专属的 `request_queue`，所有分区的 I/O 最终都汇入此队列 |

**结构关联精要**：
一块划了 4 个分区的硬盘，在内核中可以有多达 5 个 `struct block_device` 实例（1 个整盘 + 4 个已打开分区，均嵌入在 `bdev` 伪文件系统的 `struct bdev_inode` 中，通过 `bdget()` 按 `dev_t` 索引），但**全局只有 1 个 `struct gendisk` 和 1 个 `struct request_queue`**。驱动初始化磁盘时，必须先用 `alloc_disk(minors)` 分配 `gendisk`，绑定 `queue` 与 `fops`，最后调用 `add_disk()` 完成设备号注册、读取分区表（`rescan_partitions()` -> `add_partition()`）并在 `/sys/block/` 暴露节点。

---

### 切片 2：通用块层 I/O 载体 `struct bio` 与 `struct bio_vec`

源码位置：[`include/linux/bio.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/bio.h)（Linux `v2.6.24` 精简版）

```c
struct bio_vec {
    struct page    *bv_page;        /* 指向数据所在的物理页帧描述符（支持高端内存） */
    unsigned int    bv_len;         /* 本段有效数据的字节长度 */
    unsigned int    bv_offset;      /* 数据在页内的起始字节偏移量 */
};

struct bio {
    sector_t            bi_sector;      /* 本次 I/O 在块设备上的起始扇区号 */
    struct bio          *bi_next;       /* 将合并进同一 request 的多个 bio 串成单链表 */
    struct block_device *bi_bdev;       /* 目标块设备（分区重映射后会改为整盘 bdev） */
    unsigned long       bi_flags;       /* 状态标志（如 BIO_EOF） */
    unsigned long       bi_rw;          /* 读写方向与属性（READ/WRITE、BIO_RW_SYNC 等） */

    unsigned short      bi_vcnt;        /* bi_io_vec 数组中 bio_vec 的总数 */
    unsigned short      bi_idx;         /* 当前正在处理的 bio_vec 数组下标 */
    unsigned short      bi_phys_segments; /* 合并后物理段数 */
    unsigned short      bi_hw_segments;   /* 经 I/O MMU 重映射后的硬件段数 */

    unsigned int        bi_size;        /* 剩余待传输的总字节数 */
    struct bio_vec      *bi_io_vec;     /* 指向分散-聚集段数组 */
    bio_end_io_t        *bi_end_io;     /* 硬件传输完成后的异步回调函数 */
    atomic_t            bi_cnt;         /* 引用计数，归零时由 bi_destructor 释放 */
    void                *bi_private;    /* 上层调用者或驱动的私有上下文 */
};
```

| 关键成员 | 工程作用与设计巧思 |
| :--- | :--- |
| `bv_page` + `bv_offset` + `bv_len` | 放弃裸虚拟地址指针，改用 `struct page *` + 页内偏移，使 DMA 可以直接对接 32 位下的高端内存页（无需永久内核映射），轻松实现用户态零拷贝（`O_DIRECT`） |
| `bi_io_vec` + `bi_vcnt` + `bi_idx` | 一个 `bio` 即可描述磁盘上一片连续扇区与内存中多片**不连续页框**的映射关系；若单次 DMA 只完成了一部分，驱动只需递增 `bi_idx` 即可续传 |
| `bi_next` | 当两个 `bio` 访问的扇区相邻时，I/O 调度器会把它们挂在同一个 `struct request` 的 `bio` ~ `biotail` 链表中，合并成一次大 DMA |
| `bi_end_io` | 块 I/O 全程异步化：磁盘中断到来后，底层调用 `bio_endio()` -> `bi_end_io()` 唤醒在页缓存或同步请求上睡眠的进程 |

---

### 切片 3：请求队列 `request_queue`、防递归提交与蓄水池插拔

源码位置：[`include/linux/blkdev.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/blkdev.h) 与 [`block/ll_rw_blk.c`](https://elixir.bootlin.com/linux/v2.6.24/source/block/ll_rw_blk.c)（Linux `v2.6.24` 精简版）

```c
/* include/linux/blkdev.h */
struct request_queue {
    struct list_head        queue_head;     /* 待处理 struct request 的双向链表头 */
    struct request          *last_merge;    /* 缓存最近一次合并的请求，加速连续 I/O 命中 */
    elevator_t              *elevator;      /* 当前绑定的 I/O 调度器（电梯对象） */
    struct request_list     rq;             /* 请求描述符的内存池与读写配额计数 */

    request_fn_proc         *request_fn;    /* 驱动必须实现的策略例程：真正操作硬件 */
    make_request_fn         *make_request_fn; /* 默认 __make_request；LVM/RAM盘可覆写 */
    unplug_fn               *unplug_fn;     /* 拔出队列的回调，默认 generic_unplug_device */

    struct timer_list       unplug_timer;   /* 自动拔出定时器 */
    int                     unplug_thresh;  /* 累积请求数阈值（默认 4） */
    unsigned long           unplug_delay;   /* 自动拔出延迟（默认 3ms，按 jiffies 计） */
    struct work_struct      unplug_work;    /* 交由 kblockd 内核线程异步执行拔出 */

    unsigned long           queue_flags;    /* 含 QUEUE_FLAG_PLUGGED、拥塞标志等 */
    unsigned long           nr_requests;    /* 单方向允许的最大请求数（默认 128） */
    unsigned short          max_sectors;    /* 单请求最大扇区数 */
    unsigned short          max_phys_segments; /* Scatter-Gather 最大物理段数 */
    unsigned short          hardsect_size;  /* 硬件物理扇区大小（通常 512） */
};
```

再来看 `block/ll_rw_blk.c` 中两个极富工程巧思的实现——**利用 `task_struct` 展平递归提交**与**蓄水池插拔（Plugging）**：

```c
/* block/ll_rw_blk.c：将堆叠设备（如 LVM/RAID）的递归调用压平为迭代循环 */
void generic_make_request(struct bio *bio)
{
    if (current->bio_tail) {
        /* 当前进程已在 generic_make_request 内部，把新 bio 挂到链表尾后立刻返回 */
        *(current->bio_tail) = bio;
        bio->bi_next = NULL;
        current->bio_tail = &bio->bi_next;
        return;
    }

    do {
        current->bio_list = bio->bi_next;
        if (bio->bi_next == NULL)
            current->bio_tail = &current->bio_list;
        else
            bio->bi_next = NULL;
        __generic_make_request(bio);        /* 内部完成分区重映射并调 q->make_request_fn */
        bio = current->bio_list;            /* 取出期间新追加的 bio 继续迭代处理 */
    } while (bio);
    current->bio_tail = NULL;               /* 退出活跃状态 */
}

/* 队列插拔：先“堵住”攒请求，超时或满阈值再“拔塞”调 request_fn */
void blk_plug_device(struct request_queue *q)
{
    if (!test_and_set_bit(QUEUE_FLAG_PLUGGED, &q->queue_flags))
        mod_timer(&q->unplug_timer, jiffies + q->unplug_delay); /* 默认 3ms 后自动拔出 */
}

void __generic_unplug_device(struct request_queue *q)
{
    if (!blk_remove_plug(q))                /* 清除 PLUGGED 标志并取消定时器 */
        return;
    q->request_fn(q);                       /* 激活块设备驱动策略例程，批量下发硬件 */
}
```

**代码精讲**：
1. **为什么 `generic_make_request()` 要用 `current->bio_list`？** LVM、软 RAID（MD）等虚拟块设备会自定义 `make_request_fn`，把发往逻辑卷的 `bio` 拆解/映射后再次调用 `generic_make_request()` 发往底层物理盘。内核栈仅有 4 KB 或 8 KB，多层堆叠很容易栈溢出。借助 `task_struct` 中的 `bio_list` / `bio_tail`，内核把任意深度的递归强行压平为最大深度为 1 的 `do-while` 循环！
2. **蓄水池插拔何时“拔塞”？** 当队列从空变非空时，`__make_request()` 调用 `blk_plug_device()` 堵住队列，给后续相邻 `bio` 留出合并窗口；一旦满足三个条件之一——① 收到带 `BIO_RW_SYNC` 的同步紧急请求、② 积压请求数超过 `unplug_thresh`（默认 4）、③ 3 ms 定时器超时并唤醒 `kblockd` 工作队列——内核立刻调用 `__generic_unplug_device()` -> `q->request_fn(q)` 批量刷向硬件。

---

### Linux 2.6 四大经典 I/O 调度器（Elevator）横向权衡

所有 I/O 调度器都通过 `struct elevator_ops`（定义在 `include/linux/elevator.h`）统一接入 `request_queue`，核心职责是回答两个问题：**新来的 `bio` 能不能和现有 `request` 合并（`elv_merge`）？下一个该把哪个 `request` 派发给驱动（`elevator_dispatch_fn`）？**

| I/O 调度器 | 核心数据结构与机制 | 防饿死 / 优化策略 | 2.6 默认演进与最佳适用场景 |
| :--- | :--- | :--- | :--- |
| **Noop** (`elevator_noop`) | 仅一个 FIFO 队列；**只合并、不排序** | 无复杂排序开销，几乎零 CPU 损耗 | 闪存盘 / SSD（无机械寻道）、自带智能重排缓存的硬件 RAID 卡、虚拟化客户机 |
| **Deadline** (`iosched_deadline`) | 2 条按扇区排序的红黑树队列（读/写）+ 2 条按超时时间排序的 FIFO 队列 | 为每个请求设“最后期限”（默认读 500 ms、写 5 s），超时强制优先派发，彻底防止边缘扇区饿死；写批次受控，读优先 | 2.5 末期曾为默认；**延迟确定性强、实现简洁**，极适合数据库（如 MySQL）和高并发读负载 |
| **Anticipatory (AS)** (`iosched_as`) | 在 Deadline 基础上增加进程 I/O 行为统计与**启发式预测等待** | 刚完成一个同步读后，不急于把磁头切去写盘，而是**原地等待最多 ~6~7 ms**，赌同一进程马上发来相邻的下一个读请求（默认超时：读 125 ms / 写 250 ms） | 2.6.0~2.6.17 默认；适合单盘桌面与大文件顺序读，但在多进程随机并发写/数据库场景下预测等待反而拖慢吞吐 |
| **CFQ** (`iosched_cfq`) | **完全公平排队**：按进程/线程组哈希维护多条独立排序队列（如 64 条） | 给每个进程队列分配 I/O 时间片，按轮转（Round-Robin）方式公平派发，防止单个疯狂写盘的进程独占全部磁盘带宽 | **2.6.18 起成为 Linux 2.6 默认调度器**；兼顾吞吐与多用户公平性，适合通用桌面与多任务服务器 |

---

## 四、本机终端小观察（Zero-Setup Hands-on Peek）

不需要 root 权限，直接在终端运行以下两条只读命令，就能亲眼看到内核中 `gendisk`、`hd_struct` 与 `request_queue` 暴露到用户空间的实时状态：

```bash
# 1. 观察整盘 (gendisk) 与分区 (hd_struct) 的树状拓扑及主/次设备号
lsblk -o NAME,MAJ:MIN,RM,SIZE,RO,TYPE,MOUNTPOINT

# 2. 观察每个块设备请求队列的 I/O 调度器与最大请求深度 (nr_requests)
grep -H "" /sys/block/*/queue/scheduler /sys/block/*/queue/nr_requests 2>/dev/null | head -n 10
```

**典型输出示例**：

```text
NAME        MAJ:MIN RM  SIZE RO TYPE MOUNTPOINT
sda           8:0    0  1.8T  0 disk
├─sda1        8:1    0  1.7T  0 part
├─sda2        8:2    0  256M  0 part /boot/efi
└─sda3        8:3    0   75G  0 part /var
nvme0n1     259:0    0  1.8T  0 disk
├─nvme0n1p1 259:1    0  100M  0 part
└─nvme0n1p5 259:5    0  500G  0 part /home

/sys/block/nvme0n1/queue/scheduler:[none] mq-deadline kyber bfq
/sys/block/sda/queue/scheduler:none [mq-deadline] kyber bfq
/sys/block/nvme0n1/queue/nr_requests:1023
/sys/block/sda/queue/nr_requests:64
```

对照本课知识解读输出：
- `sda`（`8:0`）对应一个 `struct gendisk`，其下的 `sda1`（`8:1`）、`sda2`（`8:2`）共享主设备号 `8`，各自对应 `gendisk->part[]` 中的一个 `struct hd_struct`（也可通过 `cat /proc/partitions` 查看各分区的扇区/块容量）。
- `queue/scheduler` 中用方括号 `[...]` 标出的就是当前该磁盘请求队列生效的电梯算法；`nr_requests` 则直接对应 `struct request_queue` 的队列深度上限。

> [!NOTE]
> 在现代 64 位 Linux（5.x/6.x，已全面迁移至多队列 `blk-mq` 框架）上，`/sys/block/*/queue/scheduler` 显示的名称演进为 `none`（对应 2.6 的 `noop`，NVMe SSD 默认选用）、`mq-deadline`（对应 2.6 的 `deadline`，SATA 盘常用）、`bfq`（演化自 `cfq`）和 `kyber`。但 `gendisk` -> `hd_struct` -> `bio` -> 队列调度的核心分层思想与 Linux 2.6 一脉相承。

---

## 五、双书伴读导航（Dual-Book Reading Guide）

- **主干必读**：《深入 Linux 内核架构》第 6 章 **6.5 块设备操作**
  - **6.5.1 块设备的表示**（重点看图 6-9 块设备层全景及 `bdev_inode` 伪文件系统技巧）
  - **6.5.2 数据结构**（精读 `block_device`、`gendisk`、`hd_struct`、`block_device_operations`、`request_queue`，重点看**图 6-10** 三层结构关联图与表 6-2 硬件特征值）
  - **6.5.3~6.5.4 添加与打开块设备**（理解 `add_disk()` 三阶段流程与 `do_open()` 中 `bd_contains` / `bd_part` 的延迟绑定）
  - **6.5.5~6.5.7 请求结构、BIO 与提交请求**（重点看**图 6-15** BIO 结构、**图 6-16** `submit_bio()` 流程、**图 6-17** `generic_make_request()` 消除递归技巧、**图 6-18** `__make_request()` 与队列插拔机制）
  - **6.5.8 I/O 调度**（掌握 `elevator_ops` 与四种电梯算法的设计权衡）
- **初读可略过**：
  - **6.5.9 `ioctl` 的实现**（常规命令分发，用到时再查）；
  - **6.5.3** 中针对冷门硬件平台的分区表识别细节；
  - **6.5.5** 中 `rq_cmd_type_bits` / `rq_flag_bits` 里涉及电源管理、SCSI 专用命令及回弹缓冲区（Bounce Buffer）的细枝末节。
- **底层补漏**：《深入理解 Linux 内核（第 3 版）》第 14 章 **《块设备驱动程序》**
  - 强烈推荐补读 **“扇区 / 块 / 段”**、**“通用块层”**、**“bio 结构”** 以及 **“I/O 调度程序”** 下的 **“避免请求队列拥塞”**、**“激活块设备驱动程序”** 和 **“I/O 调度算法（Noop / CFQ / 最后期限 / 预期）”**，书中对 4 种调度器的内部队列数量、默认超时阈值（如 500 ms / 5 s、125 ms / 250 ms）以及 `kblockd` 拔塞路径给出了极为精准的底层剖析。

---

## 六、自测思考题（Checkpoints）

### 思考题 1：为什么 `struct bio_vec` 不直接存一个内核虚拟地址指针 `void *`，而要麻烦地拆成 `struct page *bv_page` + `bv_offset` + `bv_len`？

<details>
<summary>💡 点击展开参考解析</summary>

这直接解决 32 位 Linux 2.6 的两个核心痛点：

1. **原生支持高端内存（`ZONE_HIGHMEM`）**：在 32 位 x86 上，内核线性地址空间只有 1 GB，超过 896 MB 的物理内存属于高端内存，平时**没有永久的内核虚拟地址**。如果 `bio` 要求存虚拟地址，就必须先 `kmap()` 临时映射，极易耗尽映射槽位；而用 `struct page *` 直接指向物理页描述符，DMA 控制器只需要页框的物理地址即可直接搬运数据，全程无需占用内核虚拟地址空间。
2. **原生支持分散-聚集（Scatter-Gather）DMA 与零拷贝**：用户态缓冲区或页缓存的多个页在物理内存中往往是不连续的。通过一个 `bio_vec` 数组把多个 `(page, offset, len)` 片段组织在一起，驱动可以直接生成硬件的 Scatter-Gather 列表，让磁盘控制器一次性把磁盘连续扇区直接 DMA 到多个分散的物理页中，甚至直接落盘到用户空间映射的页框（`O_DIRECT` 零拷贝）。

</details>

### 思考题 2：既然电梯排序（如 Deadline / CFQ / Anticipatory）能把机械硬盘吞吐量提升一个数量级，为什么在 NVMe SSD 或带智能缓存的硬件 RAID 卡上，关闭排序改用 `noop`（现代内核中的 `none`）反而更好？

<details>
<summary>💡 点击展开参考解析</summary>

电梯算法的本质是**用 CPU 计算开销和人为延迟（Plugging / 预测等待），去换取机械磁头寻道时间的减少**。这个前提在两类设备上不再成立：

1. **SSD / NVMe 闪存盘**：没有机械磁头和旋转盘片，随机读写与顺序读写的寻道耗时差异极小（微秒级），且 SSD 内部控制器有自己的 FTL（闪存转换层），逻辑扇区号相邻并不代表物理闪存颗粒相邻。操作系统费尽心思做红黑树排序、甚至像 Anticipatory 那样空等 7 ms，只会白白增加 I/O 延迟和 CPU 锁竞争。
2. **智能硬件 RAID 卡 / 存储阵列**：阵列卡本身拥有大容量板载缓存和专用处理器，且掌握底层多块物理盘的条带分布，由硬件自己做重排远比宿主机 OS 在虚拟逻辑盘上“盲目排序”更准确高效。因此这类场景只需 `noop` 做最基础的相邻请求合并、零排序直通即可。

</details>

### 思考题 3：当 LVM 逻辑卷叠加在软 RAID 之上时，一次写操作会连续穿过 3 层块设备，每层都要调用 `generic_make_request()`。内核栈只有 4 KB / 8 KB，Linux 2.6.24 是如何防止递归调用把内核栈打爆的？

<details>
<summary>💡 点击展开参考解析</summary>

Linux 2.6.24 在每个进程的 `struct task_struct` 中专门预留了两个字段：`struct bio *bio_list` 和 `struct bio **bio_tail`。

- 第一次进入 `generic_make_request(bio)` 时，`current->bio_tail` 为 `NULL`，函数将其初始化并进入 `do-while` 循环调用 `__generic_make_request(bio)`。
- 当 LVM 或 RAID 的自定义 `make_request_fn` 把请求拆分或重映射后，**再次递归调用** `generic_make_request(sub_bio)` 时，函数检测到 `current->bio_tail != NULL`，于是**绝不继续向下递归**，而是把 `sub_bio` 追加到当前进程的 `bio_list` 链表末尾后立刻 `return`。
- 等外层的 `__generic_make_request()` 返回后，外层的 `do-while` 循环自动从 `current->bio_list` 取出刚刚追加的 `sub_bio` 继续处理，直到链表为空才将 `current->bio_tail` 复位为 `NULL`。

这种**尾队列化（Tail-Queueing）**技巧把任意深度的堆叠设备递归强行压平为 **O(1) 栈深度**的迭代循环，既保住了有限的内核栈，又保证了所有子 `bio` 一个不漏地按序提交。

</details>

---

> 📚 **课程导航**：[上一课：06-1 字符设备与设备号](./06-1-char-devices-and-devt.md) | [返回总目录](../../README.md) | [下一课：06-3 统一设备驱动模型](./06-3-driver-model-bus-device.md)

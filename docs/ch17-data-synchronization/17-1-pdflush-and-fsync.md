> 📚 **课程导航**：[上一课：16-1 页缓存与块缓存](../ch16-page-and-block-cache/16-1-page-cache-and-radix-tree.md) | [返回总目录](../../README.md) | [下一课：18-1 Swap 区与 Swap Cache](../ch18-page-reclaim-and-swap/18-1-swap-area-and-swap-cache.md)

# 17-1 脏页何时落盘：pdflush 回写线程、拥塞控制与 fsync

> ⏱️ **预计阅读时间**：25~30 分钟
> 🐧 **内核版本基准**：`Linux 2.6.24`（辅以 `Linux 2.6.11` 机制对照）
> 🔑 **核心关键词**：`pdflush`、`writeback_control`、`wb_kupdate`、`background_writeout`、`backing_dev_info`、`congestion_wait`、`laptop_mode`、`sync` / `fsync` / `fdatasync` / `msync`

---

## 一、核心矛盾与设计取舍（Why Before How）

当用户程序调用 `write()` 写文件时，Linux 并不会立刻把数据推向缓慢的机械磁盘，而是把数据拷贝进内存页缓存，将对应 `struct page` 标上 `PG_dirty`（若涉及缓冲区页，则对应的 `buffer_head` 标上 `BH_Dirty`）后便**直接返回成功**。这就是经典的**延迟写（Write-Back）**策略。

延迟写之所以能带来数量级的性能提升，原因有二：其一，多次针对同一文件块的小写操作可以在内存中合并为一次物理磁盘写入；其二，用户进程不必像读操作那样苦等机械磁头寻道。但延迟写立刻把内核推向了**“吞吐量 vs 数据安全 vs 内存空间”的钢丝**：

1. **极端方案 A（每次 `write()` 直写落盘）**：安全了，但磁盘毫秒级延迟与内存纳秒级速度相差 5~6 个数量级，整个系统的写吞吐瞬间退化成龟速同步 I/O。
2. **极端方案 B（无限期延迟写，关机才刷盘）**：速度快了，但一旦掉电或宕机，内存中数小时的修改灰飞烟灭；更糟糕的是，脏页不断堆积最终会吃光全部物理内存，让新任务连一页干净内存都申请不到。
3. **极端方案 C（早期 Linux 的单线程 `bdflush` + `kupdate`）**：即使决定“后台异步刷盘”，单线程架构在多磁盘环境下也会遭遇灾难——假设系统同时挂载了一块高速 SATA 硬盘和一块慢速 U 盘，只要慢速 U 盘的请求队列满载阻塞，唯一的回写守护进程就会卡死在 U 盘上，导致高速硬盘的队列白白空闲。

为了同时破解上述三个困局，Linux 2.6.24 构建了一套**策略与执行分离**的四维回写架构：

- **动态弹性线程池 `pdflush`（2~8 个内核线程）**：不再把线程写死在某个块设备上，而是维护一个全局空闲线程池。连续 1 秒无空闲线程可用时自动扩容（上限 `MAX_PDFLUSH_THREADS = 8`），线程空闲超过 1 秒时自动销毁（下限 `MIN_PDFLUSH_THREADS = 2`），从而让多块块设备的请求队列并行忙碌。
- **双触发策略（时间兜底 + 比例限流）**：
  - **周期超时兜底**：内核低分辨率定时器 `wb_timer` 默认每 **5 秒**（`dirty_writeback_centisecs = 500`）唤醒一个 `pdflush` 执行 `wb_kupdate()`，把变脏超过 **30 秒**（`dirty_expire_centisecs = 3000`）的陈旧脏页刷回磁盘，防止数据长期悬在内存中。
  - **比例阈值与同步限流**：当全系统脏页占**非高端内存（低端内存）**比例超过 `dirty_background_ratio`（默认 **10%**）时，异步唤醒 `pdflush` 执行 `background_writeout()` 后台消峰；若写速率远超磁盘承受力、脏页比例飙升到 `dirty_ratio`（默认 **40%**），VFS 在产生脏页时调用的 `balance_dirty_pages()` 会直接迫使**写数据的用户进程亲自停下来回写并等待**，用反压（Backpressure）把生产速度强行拉回磁盘消费能力之内。
- **按设备隔离的拥塞控制（`backing_dev_info`）**：每条块设备请求队列通过高低双水位（`nr_congestion_on` / `nr_congestion_off`）判定拥塞，并将状态写入对应 `backing_dev_info->state` 的 `BDI_write_congested` 比特位。慢盘拥塞时，非阻塞回写可以跳过该设备或短暂休眠，同时 `BDI_pdflush` 标志保证同一时刻不会有多个 `pdflush` 线程扎堆拥堵在同一条队列上。
- **场景化特例与用户显式契约**：针对电池供电的笔记本提供 `laptop_mode`（反其道而行之：平时尽量憋着不刷盘让硬盘停转省电，一旦因读操作被迫启转，立刻借机全量刷盘）；同时向用户态暴露 `sync()`、`fsync()`、`fdatasync()`、`msync()` 等系统调用，按需提供**数据完整性回写（`WB_SYNC_ALL`）**保障。

---

## 二、全景可视化图解（Mermaid Visual Map）

### 图 1：Linux 2.6.24 脏页回写全景拓扑（触发源、线程池、超级块三链表与 BDI 拥塞反馈）

```mermaid
flowchart TD
  subgraph T1["四大回写触发源"]
    TR1["wb_timer 周期定时器 (每5秒)"] --> FN1["wb_kupdate (超30秒陈旧脏页)"]
    TR2["脏页超10% 或 内存回收"] --> FN2["wakeup_pdflush -> background_writeout"]
    TR3["脏页超40% (VFS写路径)"] --> FN3["balance_dirty_pages (进程同步限流)"]
    TR4["用户态显式调用"] --> FN4["sync / fsync / fdatasync / msync"]
  end

  subgraph T2["pdflush 弹性线程池 (mm/pdflush.c)"]
    POOL["pdflush_list 空闲链表 (2到8个线程)"]
    WBC["struct writeback_control (双向控制块)"]
  end

  subgraph T3["VFS 超级块三链表与单 inode 回写 (fs/fs-writeback.c)"]
    SB["struct super_block"]
    L1["s_dirty (脏inode 按时间逆序)"]
    L2["s_io (本轮选中待回写)"]
    L3["s_more_io (未写完或跳过延后)"]
    SINGLE["__writeback_single_inode -> __sync_single_inode"]
    DATA["do_writepages (数据页写回)"]
    META["write_inode (元数据写回)"]
  end

  subgraph T4["块层 BDI 拥塞控制 (mm/backing-dev.c)"]
    BDI["struct backing_dev_info (BDI_write_congested / BDI_pdflush)"]
    RQ["struct request_queue (nr_congestion_on / nr_congestion_off)"]
    WQH["congestion_wqh 等待队列 (READ / WRITE)"]
  end

  FN1 --> POOL
  FN2 --> POOL
  POOL --> WBC
  FN3 --> WBC
  FN4 --> WBC

  WBC -->|"writeback_inodes / sync_sb_inodes"| SB
  SB --> L1
  L1 -->|"queue_io 批量移入"| L2
  L2 --> SINGLE
  SINGLE -->|"锁定跳过或本轮未写完"| L3
  L3 -->|"下轮补回"| L2
  SINGLE --> DATA
  SINGLE --> META

  DATA --> BDI
  BDI --> RQ
  RQ -->|"在途request达到高水位 nr_congestion_on"| BDI
  BDI -->|"反馈 encountered_congestion=1"| WBC
  WBC -->|"congestion_wait 短暂休眠"| WQH
  RQ -->|"在途request回落低于 nr_congestion_off -> clear_bdi_congested"| WQH
```

### 图 2：`sys_sync()` 两遍法与 `fsync()` / `fdatasync()` 数据完整性落盘流程

```mermaid
flowchart LR
  subgraph S1["sys_sync 全局完全同步 (fs/buffer.c)"]
    A1["do_sync()"] --> A2["wakeup_pdflush(0)"]
    A2 --> A3["第一遍: sync_inodes(0) 使用 WB_SYNC_HOLD"]
    A3 --> A4["sync_supers() + sync_filesystems(0)"]
    A4 --> A5["第二遍: sync_filesystems(1) 阻塞提交日志"]
    A5 --> A6["第二遍: sync_inodes(1) 使用 WB_SYNC_ALL + sync_blockdev()"]
  end

  subgraph S2["fsync / fdatasync 单文件同步 (fs/sync.c)"]
    B1["__do_fsync(fd, datasync)"] --> B2["filemap_fdatawrite() 异步发起页回写"]
    B2 --> B3["f_op->fsync(file, dentry, datasync)"]
    B3 --> B4["sync_mapping_buffers() 写回间接块等私有缓冲"]
    B4 --> B5{"datasync==0 或 I_DIRTY_DATASYNC?"}
    B5 -->|"是"| B6["具体文件系统 sync_inode (如 ext2_sync_inode) 写回元数据"]
    B5 -->|"否 (fdatasync跳过纯时间戳)"| B7["filemap_fdatawait() 等待PG_writeback清零"]
    B6 --> B7
  end
```

---

## 三、核心数据结构与源码切片精讲（Curated Code Tour）

### 切片 1：`pdflush` 工作描述符与任务派发（`mm/pdflush.c`）

源码坐标：[mm/pdflush.c (`v2.6.24`)](https://elixir.bootlin.com/linux/v2.6.24/source/mm/pdflush.c)

```c
/* mm/pdflush.c (Linux 2.6.24 精简切片) */
struct pdflush_work {
    struct task_struct *who;         /* 指向该 pdflush 内核线程的 task_struct */
    void (*fn)(unsigned long);       /* 待执行的回写回调函数，如 wb_kupdate / background_writeout */
    unsigned long arg0;              /* 传递给 fn 的参数，如待刷出的页数 */
    struct list_head list;           /* 空闲时挂入全局 pdflush_list 链表 */
    unsigned long when_i_went_to_sleep; /* 上次进入睡眠的时间戳 (jiffies) */
};

int pdflush_operation(void (*fn)(unsigned long), unsigned long arg0)
{
    unsigned long flags;
    int ret = 0;

    spin_lock_irqsave(&pdflush_lock, flags);
    if (list_empty(&pdflush_list)) {
        spin_unlock_irqrestore(&pdflush_lock, flags);
        ret = -1;                    /* 无空闲线程，由调用方决定稍后重试 */
    } else {
        struct pdflush_work *pdf;

        pdf = list_entry(pdflush_list.next, struct pdflush_work, list);
        list_del_init(&pdf->list);
        if (list_empty(&pdflush_list))
            last_empty_jifs = jiffies; /* 记录空闲链表变空的时刻 */
        pdf->fn = fn;
        pdf->arg0 = arg0;
        wake_up_process(pdf->who);   /* 唤醒沉睡中的 pdflush 线程 */
        spin_unlock_irqrestore(&pdflush_lock, flags);
    }
    return ret;
}
```

**关键机制走读**：
- **为何 `struct pdflush_work` 定义在 `.c` 文件而非头文件？** 这是内核经典的封装手法——外部子系统只能通过 `pdflush_operation(fn, arg0)` 提交任务，无需关心线程池内部调度。
- **弹性伸缩如何零开销实现？** 每个 `pdflush` 线程在 `__pdflush()` 无限循环中处于 `TASK_INTERRUPTIBLE` 睡眠；被 `wake_up_process()` 唤醒后执行 `my_work->fn(my_work->arg0)`。**任务结束时**线程顺手做一次自检：
  - 若 `pdflush_list` 为空已超过 `1 * HZ`（即 `jiffies - last_empty_jifs > 1s`）且 `nr_pdflush_threads < 8`，调用 `start_one_pdflush_thread()` 扩容；
  - 若链表尾部（睡得最久）的空闲线程已休眠超过 `1 * HZ` 且 `nr_pdflush_threads > 2`，当前线程直接跳出循环退出并递减 `nr_pdflush_threads`。

---

### 切片 2：双向回写控制块 `writeback_control` 与强制唤醒（`include/linux/writeback.h` & `mm/page-writeback.c`）

源码坐标：[include/linux/writeback.h (`v2.6.24`)](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/writeback.h) | [mm/page-writeback.c (`v2.6.24`)](https://elixir.bootlin.com/linux/v2.6.24/source/mm/page-writeback.c)

```c
/* include/linux/writeback.h (Linux 2.6.24 精简切片) */
enum writeback_sync_modes {
    WB_SYNC_NONE,    /* 刷出回写：异步发起 I/O，遇到锁定 inode 直接跳过 */
    WB_SYNC_ALL,     /* 数据完整性回写：等待锁定 inode，且必须等待所有页落盘完成 */
    WB_SYNC_HOLD,    /* sys_sync 第一遍专用：发起异步 I/O 后把 inode 留回 s_dirty 供第二遍等待 */
};

struct writeback_control {
    struct backing_dev_info *bdi;    /* 非 NULL 时仅回写该后备存储设备 */
    enum writeback_sync_modes sync_mode;
    unsigned long *older_than_this;  /* 非 NULL 时仅回写 dirtied_when 早于该时刻的 inode */
    long nr_to_write;                /* 本轮最多回写的页数，每写一页递减 */
    long pages_skipped;              /* 回写期间因加锁等原因跳过的页数 */

    unsigned nonblocking:1;          /* 队列拥塞时不阻塞，直接返回并报告 */
    unsigned encountered_congestion:1; /* 输出标志：底层向上层汇报“遇到了拥塞” */
    unsigned for_kupdate:1;          /* 标记本次回写由周期性 wb_kupdate 发起 */
    unsigned for_reclaim:1;          /* 标记本次回写由内存回收 (try_to_free_pages) 发起 */
};

/* mm/page-writeback.c (Linux 2.6.24) */
int wakeup_pdflush(long nr_pages)
{
    if (nr_pages == 0)
        nr_pages = global_page_state(NR_FILE_DIRTY) +
                   global_page_state(NR_UNSTABLE_NFS);
    return pdflush_operation(background_writeout, nr_pages);
}
```

| 核心字段 / 回调 | 所属方向 | 工程语义与设计巧思 |
| :--- | :--- | :--- |
| `nr_to_write` | 双向（入参/出参） | 默认分批上限 `MAX_WRITEBACK_PAGES`（1024 页），防止单次长时间锁住某个大文件 `inode` 饿死其他文件 |
| `older_than_this` | 自顶向下 | `wb_kupdate()` 设为 `jiffies - dirty_expire_interval`（30 秒前）；`background_writeout()` 设为 `NULL`（新旧全刷） |
| `nonblocking` & `encountered_congestion` | 双向协作 | 后台线程以 `nonblocking = 1` 探路，若某块盘满载则底层置位 `encountered_congestion`，上层据此调用 `congestion_wait()` |
| `sync_mode` | 自顶向下 | 区分“追求吞吐的刷出回写（`WB_SYNC_NONE`）”与“承诺不丢数据的完整性回写（`WB_SYNC_ALL`）” |

**核心差异对比**：`wb_kupdate()` 与 `background_writeout()` 底层都调用 `writeback_inodes()`，差别仅在三处：
1. `wb_kupdate()` 一上来会先调用 `sync_supers()` 同步所有脏超级块，而 `background_writeout()` 不碰超级块；
2. `wb_kupdate()` 通过 `older_than_this` 过滤掉刚变脏不到 30 秒的页，而 `background_writeout()` 设为 `NULL` 紧急消峰；
3. `wb_kupdate()` 结束后会重置 `wb_timer` 定时器（若本次执行耗时已超过 `dirty_writeback_centisecs`，则推迟至结束后 1 秒再触发），而 `background_writeout()` 是一次性任务。

---

### 切片 3：BDI 拥塞控制与阻塞等待（`mm/backing-dev.c` & `include/linux/backing-dev.h`）

源码坐标：[include/linux/backing-dev.h (`v2.6.24`)](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/backing-dev.h) | [mm/backing-dev.c (`v2.6.24`)](https://elixir.bootlin.com/linux/v2.6.24/source/mm/backing-dev.c) | [fs/fs-writeback.c (`v2.6.24`)](https://elixir.bootlin.com/linux/v2.6.24/source/fs/fs-writeback.c)

```c
/* mm/backing-dev.c (Linux 2.6.24) */
static wait_queue_head_t congestion_wqh[2] = {
    __WAIT_QUEUE_HEAD_INITIALIZER(congestion_wqh[0]), /* READ  方向拥塞等待队列 */
    __WAIT_QUEUE_HEAD_INITIALIZER(congestion_wqh[1])  /* WRITE 方向拥塞等待队列 */
};

void set_bdi_congested(struct backing_dev_info *bdi, int rw)
{
    enum bdi_state bit;

    bit = (rw == WRITE) ? BDI_write_congested : BDI_read_congested;
    set_bit(bit, &bdi->state);
}

void clear_bdi_congested(struct backing_dev_info *bdi, int rw)
{
    enum bdi_state bit;
    wait_queue_head_t *wqh = &congestion_wqh[rw];

    bit = (rw == WRITE) ? BDI_write_congested : BDI_read_congested;
    clear_bit(bit, &bdi->state);
    if (waitqueue_active(wqh))
        wake_up(wqh);                /* 唤醒在对应方向等待拥塞缓解的线程 */
}

long congestion_wait(int rw, long timeout)
{
    long ret;
    DEFINE_WAIT(wait);
    wait_queue_head_t *wqh = &congestion_wqh[rw];

    prepare_to_wait(wqh, &wait, TASK_UNINTERRUPTIBLE);
    ret = io_schedule_timeout(timeout); /* 让出 CPU，最多睡 timeout 节拍 */
    finish_wait(wqh, &wait);
    return ret;
}
```

**慢盘隔离与笔记本省电模式解析**：
1. **滞后阈值防抖（Hysteresis）**：块层在 `get_request()` 分配请求时，若已分配/在途 `request` 数（`rl->count[rw]`）达到高水位 `nr_congestion_on` 就调用 `blk_set_queue_congested()` / `set_bdi_congested()`；在 `__freed_request()` 归还请求时，必须等到在途请求数回落至低于低水位 `nr_congestion_off` 才调用 `blk_clear_queue_congested()` / `clear_bdi_congested()`，避免队列在临界点高频震荡。
2. **避免拖死全局**：`sync_sb_inodes()` 扫描到拥塞的普通文件系统时，若 `wbc->nonblocking` 为真，立即置位 `wbc->encountered_congestion = 1` 并**直接放弃该超级块本轮剩余 inode**，转而去服务其他不拥塞的快盘；若是裸块设备伪文件系统 `bdev`（不同分区可能对应不同物理队列），则将该 inode 移至 `s_more_io` 后继续扫描下一个。同时，借助 `bdi->state` 中的 `BDI_pdflush` 标志，若已有另一个 `pdflush` 正在刷该设备，当前线程也会礼让跳过。
3. **笔记本省电模式（`laptop_mode`）**：机械硬盘从停转到加速旋转最耗电。开启 `/proc/sys/vm/laptop_mode` 后，系统一方面配合调大 `dirty_writeback_centisecs` / `dirty_expire_centisecs` 尽量推迟写操作让硬盘休眠；另一方面在块层 `end_that_request_last()` 感知到磁盘因不可避免的读请求已启转时，通过 `laptop_io_completion()` 设置 1 秒定时器 `laptop_mode_wb_timer`，到期后由 `pdflush` 执行 `laptop_flush()`（调用 `sys_sync()`）把积攒的脏页**一次性猝发写完**，随后让硬盘安心再次停转。

### 四大同步系统调用语义速查表

| 系统调用 | 内核入口与文件 | 作用范围 | 元数据是否落盘 | 阻塞等待语义 |
| :--- | :--- | :--- | :--- | :--- |
| `sync()` | `sys_sync()` (`fs/buffer.c`) | 全系统所有已挂载文件系统与裸块设备 | 是（含超级块、inode、日志提交） | 两遍法：第一遍 `WB_SYNC_HOLD` 异步发起，第二遍 `WB_SYNC_ALL` + `sync_blockdev()` 同步等待 |
| `fsync(fd)` | `sys_fsync()` (`fs/sync.c`) | 单个打开文件 | 是（`datasync = 0`，调用具体文件系统同步函数如 `ext2_sync_inode`） | `filemap_fdatawrite` -> `f_op->fsync(..., 0)` -> `filemap_fdatawait` 阻塞至落盘 |
| `fdatasync(fd)` | `sys_fdatasync()` (`fs/sync.c`) | 单个打开文件 | 仅同步定位数据必需的元数据（`datasync = 1`，跳过纯 `mtime`/`atime` 等） | 同 `fsync`，阻塞至数据页与必需元数据落盘 |
| `msync(addr, len, flags)` | `sys_msync()` (`mm/msync.c`) | 进程虚拟地址空间指定区间内的文件映射 VMA | 仅 `MS_SYNC` 时通过 `do_fsync()` 同步对应文件 | `MS_ASYNC` 几乎是空操作（交由后台机制异步回写）；`MS_SYNC` 逐 VMA 阻塞等待落盘 |

---

## 四、本机终端小观察（Zero-Setup Hands-on Peek）

在任意 Linux 终端执行以下只读命令，查看当前内核的脏页回写阈值、周期参数与实时脏页统计：

```bash
grep -H "" /proc/sys/vm/dirty_* /proc/sys/vm/laptop_mode
grep -E "^(Dirty|Writeback):" /proc/meminfo
```

**典型输出示例**：

```text
/proc/sys/vm/dirty_background_bytes:268435456
/proc/sys/vm/dirty_background_ratio:0
/proc/sys/vm/dirty_bytes:1073741824
/proc/sys/vm/dirty_expire_centisecs:3000
/proc/sys/vm/dirty_ratio:0
/proc/sys/vm/dirty_writeback_centisecs:500
/proc/sys/vm/laptop_mode:0

Dirty:             28360 kB
Writeback:             0 kB
```

**输出解读**：
- `dirty_writeback_centisecs: 500` 与 `dirty_expire_centisecs: 3000` 延续了 Linux 2.6.24 的经典默认值：**每 5 秒唤醒扫描一次，脏页最多在内存里停留 30 秒**。
- `Dirty` 对应内核统计项 `NR_FILE_DIRTY`（等待回写的脏页总量），`Writeback` 对应 `NR_WRITEBACK`（正在向块设备传输、标记了 `PG_writeback` 的页总量）。当你向磁盘拷贝大文件时，反复观察这两行，可以直观看到 `Dirty` 先攀升、随后 `Writeback` 跃升并把 `Dirty` 压回低位的动态过程。

> [!NOTE]
> 在现代 64 位大内存 Linux 上，你会看到两个额外参数 `dirty_background_bytes` 和 `dirty_bytes`（按绝对字节数设阈值，如上例的 256 MiB / 1 GiB）；当它们为非零值时，会覆盖对应的 `*_ratio`（变为 0），避免在 64 GiB 内存机器上按 10% 攒出 6.4 GiB 脏页导致刷盘卡顿。此外，现代内核已将全局 `pdflush` 线程演进为按设备隔离的 `writeback` 工作队列（`kworker/u*:flush-*`），但其底层的双水位阈值、BDI 拥塞反馈与 `fsync` 数据完整性语义完全一脉相承于 Linux 2.6.24。

---

## 五、双书伴读导航（Dual-Book Reading Guide）

- **主干必读**：《深入 Linux 内核架构》第 17 章（数据同步）
  - **17.1 ~ 17.5 节**（概述、`pdflush` 机制与任务派发）：建立“策略与实现分离”的全局视角，重点精读**图 17-1**（数据同步函数调用全景）与**图 17-3**（`pdflush` 循环流程）。
  - **17.6 ~ 17.8 节**（周期性刷出、`writeback_control`、可调参数与 `wb_kupdate`）：掌握 `vm_stat`、`writeback_control` 双向语义及 4 个核心 sysctl 参数。
  - **17.10 ~ 17.13 节**（inode 同步、拥塞控制、强制回写与膝上模式）：精读 `s_dirty` / `s_io` / `s_more_io` 三链表流转（**图 17-6**、**图 17-8**）与拥塞滞后阈值曲线（**图 17-9**）。
  - **17.14 ~ 17.15 节**（同步系统调用）：精读 `sys_sync` 两遍法（**图 17-10**）与 `fsync`/`fdatasync`/`msync` 的实现差异（**图 17-12**、**图 17-13**）。
- **初读可略过**：`__writeback_single_inode` 中针对网络文件系统（`NR_UNSTABLE_NFS`）和极少数并发锁竞态的细枝末节、`sync_file_range` 的边界参数，以及具体日志文件系统（Ext3）内部事务提交细节（可留待文件系统专题深入）。
- **底层补漏**：《深入理解 Linux 内核（第 3 版）》第 15 章（页高速缓存）
  - 重点阅读“把脏页写入磁盘”、“pdflush 内核线程”、“搜索要刷新的脏页”、“回写陈旧的脏页”及“sync()、fsync() 和 fdatasync() 系统调用”。
  - 注意版本演进细节：2.6.11 中强制唤醒函数名为 `wakeup_bdflush()`，到 2.6.24 已统一更名为 `wakeup_pdflush()`；2.6.11 的 `fdatasync()` 尚未在通用层细分 `datasync` 语义，2.6.24 则通过 `f_op->fsync(..., datasync)` 与 `I_DIRTY_DATASYNC` 实现了更精细的元数据跳过。

---

## 六、自测思考题（Checkpoints）

### 思考题 1
超级块为什么不直接用一个 `s_dirty` 链表完成所有回写，而是额外拆分出 `s_io` 和 `s_more_io` 三个链表？同样，为什么 `sys_sync()` 要专门发明一种 `WB_SYNC_HOLD` 模式来配合“两遍扫描”？

<details>
<summary>💡 点击展开参考解析</summary>

1. **三链表的隔离价值**：
   - `s_dirty` 持续接收 VFS 路径新变脏的 inode（按变脏时间逆序排列）。回写时把待处理批次快照搬入 `s_io`，可以避免边遍历边有新脏 inode 涌入导致活锁或锁竞争。
   - 如果某个大文件在单次 `MAX_WRITEBACK_PAGES`（1024 页）配额内没写完，或遇到加锁被跳过，若直接塞回 `s_io` 头部会堵死后面的小文件，若塞回 `s_dirty` 又会打乱新老时间序；因此引入 `s_more_io` 暂存“本轮未竟之功”，下轮 `queue_io()` 再将其接到 `s_io` 末尾，既保证大文件不会饿死小文件，又确保旧账不会丢。
2. **`WB_SYNC_HOLD` 与两遍法的精妙之处**：
   - `sys_sync()` 第一遍（`wait = 0`）目标是**尽早把所有脏页和脏元数据缓冲区异步发射到块层**，让磁盘立刻开始并行写，同时许多文件系统的 `write_inode` 只是把元数据缓冲区标脏而不立刻发 I/O，第一遍能把零碎元数据攒在一起。
   - 如果第一遍用 `WB_SYNC_NONE`，处理完的 inode 会被移出 `s_dirty`/`s_io`/`s_more_io`，第二遍（`wait = 1`，`WB_SYNC_ALL`）就再也找不到这些 inode 去调用 `filemap_fdatawait()` 等待落盘了。`WB_SYNC_HOLD` 的作用就是在第一遍发起异步写后，**故意把 inode 放回 `s_dirty`**，确保第二遍能重新遍历到它们并逐一阻塞等待所有 I/O（连同 `sync_blockdev()` 刷出的元数据缓冲）彻底落盘。

</details>

### 思考题 2
为什么块设备请求队列的拥塞判定要设计两个不同的阈值 `nr_congestion_on` 和 `nr_congestion_off`？另外，Linux 2.6.24 计算 `dirty_ratio` 时为什么要把 32 位机器上的高端内存（HighMem）排除在外？

<details>
<summary>💡 点击展开参考解析</summary>

1. **双阈值滞后效应（Hysteresis）防抖动**：
   - 如果只设一个阈值（比如 100），当已分配/在途 `request` 数在 99 和 101 之间高频波动时，队列会在“拥塞 / 非拥塞”之间疯狂切换，导致等待队列 `congestion_wqh` 上的线程刚睡下就被唤醒、刚醒来又撞上拥塞继续睡（惊群与频繁上下文切换）。
   - 拉开 `nr_congestion_on` 与 `nr_congestion_off` 的差距（滞后带），确保队列真正消化掉一批请求、腾出足够余量后才解除拥塞警报，系统吞吐更平稳。
2. **排除高端内存（HighMem）的原因**：
   - 在 32 位大内存机器上，物理内存可能远超 4 GiB，其中绝大部分是高端内存，而内核直接映射的低端内存（Normal Zone）不到 1 GiB。
   - 脏页虽然可以存放在高端内存，但管理它们的内核元数据（如 `struct buffer_head` 等）必须分配在宝贵的低端内存中。如果按全部物理内存的 40% 允许攒脏页，海量 `buffer_head` 会瞬间把低端内存撑爆导致 OOM。将高端内存排除在比例基数之外，既保护了低端内存，也简化了内核早年手动回缩比例的复杂逻辑。

</details>

### 思考题 3
某数据库程序在写完预写日志（WAL）后，为了防止断电丢数据，分别尝试了 `msync(addr, len, MS_ASYNC)`、`fdatasync(fd)` 和 `fsync(fd)`。从 Linux 2.6.24 内核实现角度看，哪一种在断电场景下是完全不安全的？剩下两种在性能与安全性上如何取舍？

<details>
<summary>💡 点击展开参考解析</summary>

1. **`msync(..., MS_ASYNC)` 在断电场景下完全不安全**：在 Linux 2.6.24 的 `mm/msync.c` 中，`MS_ASYNC` 几乎什么都不做——因为页缓存本身已经跟踪了脏页，最终自然会被 `pdflush` 异步刷盘。它不发起强制回写，更不等待落盘，函数返回后若立刻断电，WAL 日志大概率丢失（要同步落盘必须传 `MS_SYNC`）。
2. **`fdatasync(fd)` vs `fsync(fd)` 的工程取舍**：
   - `fsync(fd)`（`datasync = 0`）除了把文件数据页和定位数据必需的间接块落盘外，还会强制把 inode 的全部元数据（哪怕只是 `mtime`/`atime` 时间戳变化）写回磁盘，通常多一次额外的随机磁盘元数据写入。
   - `fdatasync(fd)`（`datasync = 1`）只保证**文件数据本身**以及**检索该数据所必需的元数据**（如文件大小增长导致 `I_DIRTY_DATASYNC` 置位）落盘，跳过非必需的时间戳更新。因此高性能数据库常采用“预先分配固定大小的 WAL 文件 + `fdatasync()`”的经典组合，在保证断电不丢日志的同时，将每次提交的磁盘写次数从 2 次降为 1 次。

</details>

---

> 📚 **课程导航**：[上一课：16-1 页缓存与块缓存](../ch16-page-and-block-cache/16-1-page-cache-and-radix-tree.md) | [返回总目录](../../README.md) | [下一课：18-1 Swap 区与 Swap Cache](../ch18-page-reclaim-and-swap/18-1-swap-area-and-swap-cache.md)

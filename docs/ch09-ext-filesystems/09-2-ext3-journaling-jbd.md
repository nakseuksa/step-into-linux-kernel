> 📚 **课程导航**：[上一课：09-1 Ext2 磁盘布局美学](./09-1-ext2-disk-layout.md) | [返回总目录](../../README.md) | [下一课：10-1 procfs 与 seq_file](../ch10-pseudo-filesystems/10-1-procfs-and-seq-file.md)

# 09-2 从 Ext2 到 Ext3：掉电崩溃一致性与日志（JBD）的三种模式

> ⏱️ **预计阅读时间**：18 分钟 ｜ 🐧 **内核版本基准**：Linux 2.6.24（含 2.6.11 JBD 事务机制对照） ｜ 🏷️ **核心关键词**：`Ext3`、`JBD`、`WAL`、`handle_t`、`transaction_t`、`journal_head`、`data=journal`、`data=ordered`、`data=writeback`、`kjournald`

---

## 一、核心矛盾与设计取舍（Why Before How）

上一课我们领略了 Ext2 磁盘布局的工整与优雅：超级块、块组描述符、位图、inode 表与数据块各安其位。但在真实的数据中心和日常电脑上，Ext2 有一块致命的软肋——**突然断电或内核崩溃**。

设想一个最普通的动作：应用程序调用 `write()` 向一个 Ext2 文件末尾追加 4 KB 新数据。这个在用户看来只有一行代码的操作，拆解到磁盘上至少要修改三个分布在不同扇区的结构（在 Ext2/Ext3 中，元数据共有六类：超级块、块组描述符、inode、间接寻址块、数据块位图与 inode 位图）：

1. **改数据块位图（Data Block Bitmap）**：把新分配的空闲块对应比特位从 `0` 置为 `1`；
2. **改文件 inode（及可能涉及的间接块）**：把新块号填入 `i_block[]`，同时更新 `i_size`、`i_blocks` 与修改时间；
3. **写数据块（Data Block）**：把用户的 4 KB 内容真正落盘。

由于页缓存和磁盘调度器会对这三次写操作延迟回写甚至重排顺序，只要在它们全部落盘之前拔掉电源，磁盘就会被撕裂成各种“精神分裂”的不一致状态：

- **空间泄漏（悬空已分配块）**：位图已经置 `1` 落盘，但 inode 还没来得及更新。重启后这个块永远没人引用，却被标记为“已占用”。
- **幽灵旧数据泄露（严重安全隐患）**：inode 先落盘指向了新块号，但新数据块还没来得及写进去。重启后打开文件，末尾竟然露出了这块磁盘扇区以前被其他用户删掉的残留垃圾数据（甚至可能是敏感密码或数据库片段）！
- **重启停机数小时（`e2fsck` 噩梦）**：Ext2 靠磁盘超级块的挂载状态字段判断上次是否正常卸载（若不等于 `EXT2_VALID_FS` 即视为脏盘）。面对几百 GB 的分区，启动脚本必须调用 `e2fsck` 逐一扫描全盘的目录树、inode 表和位图来修补裂缝，动辄耗时数小时，对高可用服务器而言完全不可接受。

为了解决崩溃一致性，如果你从零设计，脑海里可能会闪过两种朴素方案：

1. **朴素方案 A（全同步直写）**：每次修改元数据都禁止缓存，立刻同步落盘。后果是机械硬盘磁头在超级块、位图、inode 表和数据区之间疯狂随机寻道，系统 I/O 吞吐量直接跌穿地板。
2. **朴素方案 B（所有修改全写两遍）**：借鉴数据库的预写日志（Write-Ahead Logging, WAL），先把所有元数据和普通数据都顺序写进日志区，再刷回文件系统原位。虽然安全，但写入一个大文件时磁盘实际要承受**双倍 I/O 带宽开销**，绝大多数场景根本吃不消。

**Linux 2.6 的 Ext3 与 JBD（Journaling Block Device，通用日志块设备层）给出了极其老道的工程取舍**：

1. **向后/向前无缝兼容 Ext2**：Ext3 不推翻 Ext2 的磁盘格式，而是把日志存放在根目录一个隐藏的特殊文件（通常名为 `.journal`，拥有独立的 inode）或独立分区中，只在超级块增加 `EXT3_FEATURE_COMPAT_HAS_JOURNAL` 等兼容标志。正常卸载的 Ext3 可以直接当作 Ext2 挂载，存量 Ext2 也能在几秒内原地升级为 Ext3，无需拷贝任何数据。
2. **WAL 顺序日志 + 三级聚合（日志记录 → 句柄 → 事务）**：JBD 把离散的随机元数据更新打包成原子**事务（Transaction）**，先**顺序写入**连续的磁盘日志区。崩溃重启时，`e2fsck`/内核只需扫描最近几秒的日志：对已经完整提交（`T_FINISHED`）的事务直接重放（Replay），对未提交完的半成品事务直接丢弃，把几小时的全盘检查压缩到**几秒钟**！
3. **三种日志模式按需分级，`data=ordered` 做默认黄金平衡**：既然“双倍写盘”太贵而“不管数据块”又会露出旧垃圾数据，Ext3 把选择权交给管理员，并提供三种日志模式：

| 日志模式（挂载选项） | 元数据写日志 | 普通数据写日志 | 数据与元数据落盘顺序 | 性能表现 | 崩溃后一致性与风险 |
| :--- | :---: | :---: | :--- | :--- | :--- |
| **`data=journal`（日志模式）** | 是 | 是 | 全部先写日志，再回写原位 | 最慢（双倍写入，少数随机小写场景除外） | **最安全**：元数据与文件内容均受事务保护，几乎不会损坏文件内部数据 |
| **`data=ordered`（顺序模式，默认）** | 是 | 否 | **强制先刷数据块落盘，再提交元数据日志** | 较快（接近 Ext2，仅多一次顺序元数据日志） | **黄金平衡**：元数据一致，且追加文件时绝不会露出未初始化的旧垃圾数据 |
| **`data=writeback`（回写模式）** | 是 | 否 | **无顺序约束**，数据块由常规脏页机制异步回写 | 最快（与 XFS/JFS 默认策略类似） | 元数据一致，但崩溃后新追加的文件末尾可能露出旧磁盘残留数据 |

> [!TIP]
> **切记日志的边界**：日志文件系统并不能“创造奇迹”阻止掉电时内存未落盘的数据丢失。它保证的是**系统调用级的原子性**与**文件系统结构（元数据）的秒级自愈**——例如拷贝一个大文件需要多次 `write()`，中途断电后目标文件依然可能比源文件短，但整个磁盘绝不会损坏，也不必花几小时全盘 `fsck`。

---

## 二、全景可视化图解（Mermaid Visual Map）

### 图 1：Ext3 与 JBD 的四层核心数据结构指针拓扑

在内存中，JBD 把“当前正在执行系统调用的进程”、“单次原子操作句柄”、“全局聚合事务”以及“底层块缓冲区”通过四层指针精密串联起来：

```mermaid
flowchart LR
    subgraph S1["进程与原子句柄层"]
        TASK["struct task_struct (当前进程)"]
        HANDLE["handle_t / struct handle_s (单次系统调用原子句柄)"]
        HCRED["h_buffer_credits (剩余可弄脏缓冲区额度)"]
        TASK -->|"journal_info"| HANDLE
        HANDLE --- HCRED
    end

    subgraph S2["Ext3 超级块与全局日志层"]
        ESB["struct ext3_sb_info (Ext3 超级块私有信息)"]
        JRN["journal_t / struct journal_s (JBD 日志控制中心)"]
        ESB -->|"s_journal"| JRN
        ESB -.->|"s_journal_inode / journal_bdev"| JFILE["磁盘日志区 (.journal 文件或独立分区)"]
    end

    subgraph S3["全局事务层 (每 5 秒或空间满切分)"]
        TXN["transaction_t / struct transaction_s (事务描述符)"]
        TSTATE["t_state / t_tid / t_expires / t_handle_count"]
        HANDLE -->|"h_transaction"| TXN
        JRN -->|"j_running_transaction"| TXN
        TXN --- TSTATE
    end

    subgraph S4["日志记录与块缓冲区层"]
        JH["struct journal_head (日志记录外壳)"]
        BH["struct buffer_head (4KB 块缓冲区首部)"]
        TXN -->|"t_buffers (元数据) / t_sync_datalist (ordered 数据)"| JH
        JH -->|"b_transaction"| TXN
        JH -->|"b_bh"| BH
        BH -->|"b_private (置位 BH_JBD)"| JH
    end
```

### 图 2：事务生命周期状态机与 `data=ordered` 提交（Commit）铁律

任何时刻，日志中**只能有一个**处于 `T_RUNNING` 的活动事务接收新句柄；当超时（默认 5 秒）或日志剩余空间不足时，`kjournald` 内核线程接管并将其沿状态机推进至落盘，最后由检查点（Checkpoint）机制回收空间：

```mermaid
flowchart TD
    S_RUN["T_RUNNING: 活动事务接收新 handle_t 与脏缓冲区"]
    S_LOCK["T_LOCKED: 停止接收新句柄，等待已有句柄全部 journal_stop()"]
    S_FLUSH["T_FLUSH: 开始刷盘阶段"]
    D_ORD{"是否为 data=ordered 模式?"}
    W_DATA["强制将 t_sync_datalist 中的普通数据块刷回磁盘原位并等待完成"]
    W_META["将日志描述符块 + 所有元数据脏块 (journal 模式含数据块) 顺序写入日志区"]
    S_COMMIT["T_COMMIT: 等待上述日志块落盘后，写入 Commit 提交块"]
    S_FIN["T_FINISHED: 事务在日志中正式生效 (崩溃恢复分界线)"]
    S_CP["Checkpoint 检查点: 后台将脏元数据刷回文件系统原位，全部完成后回收日志空间"]

    S_RUN -->|"t_expires 到期 (5s) 或空间不足"| S_LOCK
    S_LOCK -->|"t_updates 归零"| S_FLUSH
    S_FLUSH --> D_ORD
    D_ORD -->|"是 (默认)"| W_DATA
    W_DATA --> W_META
    D_ORD -->|"否 (writeback / journal)"| W_META
    W_META --> S_COMMIT
    S_COMMIT -->|"Commit 块落盘"| S_FIN
    S_FIN --> S_CP

    CRASH1["若在 T_COMMIT 完成前断电: 重启时日志中无有效 Commit 块 -> 整笔事务丢弃忽略"]
    CRASH2["若在 T_FINISHED 后、Checkpoint 前断电: 重启时重放日志中的已完成事务 -> 秒级恢复一致"]
    S_COMMIT -.-> CRASH1
    S_FIN -.-> CRASH2
```

---

## 三、核心数据结构与源码切片精讲（Curated Code Tour）

### 切片 1：JBD 三级聚合核心结构体（日志记录、句柄、事务）

- **源码路径**：
  - [`include/linux/jbd.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/jbd.h)
  - [`include/linux/journal-head.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/journal-head.h)
  - [`include/linux/ext3_fs_sb.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/ext3_fs_sb.h)

```c
/* include/linux/jbd.h (Linux 2.6.24 精简切片) */
typedef struct handle_s       handle_t;       /* 单次原子操作句柄 */
typedef struct transaction_s  transaction_t;  /* 复合事务 */

struct handle_s {
    transaction_t  *h_transaction;    /* 所属的活动事务 */
    int             h_buffer_credits; /* 本句柄剩余允许弄脏的块缓冲区数量 */
    int             h_ref;            /* 嵌套引用计数（journal_start 可重入） */
    int             h_err;
    unsigned int    h_sync:1;         /* 结束时是否同步提交事务 */
};

struct transaction_s {
    journal_t      *t_journal;        /* 所属的全局日志对象 */
    tid_t           t_tid;            /* 全局递增的事务 ID */
    enum {
        T_RUNNING,                    /* 正在接受新句柄 */
        T_LOCKED,                     /* 已封口，等待现有句柄结束 */
        T_FLUSH,                      /* 正在刷写数据块与日志记录 */
        T_COMMIT,                     /* 日志记录已落盘，正在写 Commit 块 */
        T_FINISHED                    /* 事务已在日志中完整提交 */
    } t_state;

    struct journal_head *t_buffers;        /* 待写入日志的元数据链表 (journal 模式含数据) */
    struct journal_head *t_sync_datalist;  /* data=ordered 模式须先落盘的普通数据块链表 */
    struct journal_head *t_checkpoint_list; /* 已提交至日志、等待回写原始磁盘位置的缓冲区链表 */
    unsigned long        t_expires;        /* 事务强制提交的超时时间戳（默认 5 秒） */
    int                  t_updates;        /* 当前尚未关闭的活跃句柄数 */
    int                  t_handle_count;   /* 累计加入本事务的句柄总数 */
};

/* include/linux/journal-head.h */
struct journal_head {
    struct buffer_head  *b_bh;          /* 指向对应的 4KB 块缓冲区首部 */
    transaction_t       *b_transaction; /* 所属事务 */
    struct journal_head *b_tnext, *b_tprev; /* 挂入事务各状态链表的双向指针 */
    char                *b_frozen_data; /* 若旧事务正在提交，保存修改前的冻结副本 */
};
```

#### 关键字段与设计解读

| 结构体 / 字段 | 所在文件 | 工程作用与设计巧思 |
| :--- | :--- | :--- |
| `task_struct->journal_info` | `include/linux/sched.h` | `void *` 指针，指向当前进程活跃的 `handle_t`。因为低级磁盘操作随时可能睡眠调度，挂载在进程描述符上即可让深层函数随时通过 `journal_current_handle()` 取回句柄。 |
| `handle_s->h_buffer_credits` | `include/linux/jbd.h` | **预留信用额度**。调用 `journal_start(journal, nblocks)` 时必须提前申报本操作最多弄脏几个块；若日志剩余空间不够，就在入口处直接等待，彻底避免操作做到一半卡死无路可退。 |
| `journal_head` + `BH_JBD` | `include/linux/journal-head.h` | JBD 不记录“改了哪几个字节”，而是直接以**整块 `buffer_head`** 为日志记录粒度，通过 `bh->b_private` 挂接 `journal_head` 并置位 `BH_JBD`。虽多占些日志空间，但直接复用块层缓冲区零拷贝机制，速度极快。 |
| `ext3_sb_info->s_journal_inode` | `include/linux/ext3_fs_sb.h` | 记录日志文件的 inode（或由 `journal_bdev` 记录独立日志分区），以及 `s_commit_interval` 提交周期（默认 `5 * HZ`）。 |

---

### 切片 2：一次 `write()` 如何把修改打包进句柄（三种模式的分岔口）

- **源码路径**：
  - [`fs/ext3/inode.c` (`v2.6.11`, ULK3 对应路径)](https://elixir.bootlin.com/linux/v2.6.11/source/fs/ext3/inode.c)（注：Linux `v2.6.24` 将 VFS `prepare_write`/`commit_write` 重构为 [`ext3_write_begin` / `ext3_*_write_end`](https://elixir.bootlin.com/linux/v2.6.24/source/fs/ext3/inode.c)，三种日志模式的分流语义完全一致）
  - [`fs/jbd/transaction.c` (`v2.6.24`)](https://elixir.bootlin.com/linux/v2.6.24/source/fs/jbd/transaction.c)

当用户态调用 `write()` 写入 Ext3 普通文件时，在 Linux 2.6.11（《深入理解 Linux 内核》基准）中 `generic_file_write()` 会对每一页先调用 `prepare_write`，拷贝完用户数据后再调用 `commit_write`（Linux 2.6.24 起由 `write_begin` / `write_end` 承接相同职责）。Ext3 正是在这里通过三套不同的 `address_space_operations` 回调实现三种日志模式的分流：

```c
/* fs/ext3/inode.c (Linux 2.6.11 精简切片；2.6.24 重构为 ext3_write_begin / ext3_*_write_end) */

/* 1. 准备写入阶段：开启原子句柄，并在分配块时保护元数据 */
static int ext3_prepare_write(struct file *file, struct page *page,
                              unsigned from, unsigned to)
{
    struct inode *inode = page->mapping->host;
    handle_t *handle;
    int needed_blocks = ext3_writepage_trans_blocks(inode);

    /* 开启（或嵌套复用）当前进程的原子句柄，预留 nblocks 日志额度 */
    handle = ext3_journal_start(inode, needed_blocks);
    if (IS_ERR(handle))
        return PTR_ERR(handle);

    /* 准备页内 buffer_head；若需分配新块，回调 ext3_get_block()：
     *   - 修改位图/inode/间接块前先调 journal_get_write_access(handle, bh)
     *   - 修改完毕后立即调 journal_dirty_metadata(handle, bh)
     */
    ret = block_prepare_write(page, from, to, ext3_get_block);

    /* 若是 data=journal 模式，普通数据块也要提前声明写日志权限 */
    if (!ret && ext3_should_journal_data(inode))
        ret = walk_page_buffers(handle, page_buffers(page),
                                from, to, NULL, do_journal_get_write_access);
    return ret;
}

/* 2. 提交写入阶段：三种日志模式的精确分岔口 */

/* (A) data=ordered (默认模式)：数据块不进日志，但挂入事务同步链表 */
static int ext3_ordered_commit_write(struct file *file, struct page *page,
                                     unsigned from, unsigned to)
{
    handle_t *handle = ext3_journal_current_handle();
    /* 把本页所有修改过的数据缓冲区加入事务的 t_sync_datalist，确保先于元数据落盘 */
    walk_page_buffers(handle, page_buffers(page),
                      from, to, NULL, journal_dirty_data_fn);
    /* 走常规 VFS 逻辑把数据页标脏（由常规机制回写，不写日志记录） */
    ret = generic_commit_write(file, page, from, to);
    ext3_journal_stop(handle); /* 结束本次原子句柄 */
    return ret;
}

/* (B) data=journal (全日志模式)：数据块也当作元数据一样写入日志 */
static int ext3_journalled_commit_write(struct file *file, struct page *page,
                                        unsigned from, unsigned to)
{
    handle_t *handle = ext3_journal_current_handle();
    /* 调用 journal_dirty_metadata()，把数据块直接放进日志提交链表 */
    walk_page_buffers(handle, page_buffers(page),
                      from, to, NULL, write_end_fn);
    ext3_journal_stop(handle);
    return 0;
}

/* (C) data=writeback (回写模式)：数据块完全不告知 JBD，最快但无顺序保证 */
static int ext3_writeback_commit_write(struct file *file, struct page *page,
                                       unsigned from, unsigned to)
{
    handle_t *handle = ext3_journal_current_handle();
    ret = generic_commit_write(file, page, from, to);
    ext3_journal_stop(handle);
    return ret;
}
```

**代码走读与隐蔽细节**：

1. **为什么修改元数据前必须先调 `journal_get_write_access()`？**
   试想：旧事务 `T1` 正在把块组 0 的位图块刷入日志，与此同时新事务 `T2` 的某个进程又要分配同一块组的另一个块，必须修改这同一张 4 KB 位图块！如果直接原地改，就会把 `T1` 正在提交的快照给污染了。`journal_get_write_access()` 会检查该 `buffer_head` 是否仍被旧事务占用——若是，立刻在 `journal_head->b_frozen_data` 中**拷贝一份冻结副本**供 `T1` 提交，而 `T2` 放心地修改主缓冲区，完美实现并发隔离。
2. **元数据脱离常规回写路径**：凡是交给 `journal_dirty_metadata()` 托管的元数据缓冲区，不会被加入常规的脏页回写链表，而是全权交由 JBD 控制落盘时机，防止内核的 `pdflush` 线程抢在日志提交前就把脏元数据偷偷写回磁盘原位（破坏 WAL 铁律）。

---

### 切片 3：`kjournald` 提交事务的五步铁律（`journal_commit_transaction`）

- **源码路径**：
  - [`fs/jbd/commit.c`](https://elixir.bootlin.com/linux/v2.6.24/source/fs/jbd/commit.c)
  - [`fs/ext3/super.c`](https://elixir.bootlin.com/linux/v2.6.24/source/fs/ext3/super.c)（挂载时解析 `data=journal`/`data=ordered`/`data=writeback` 并设置 `EXT3_MOUNT_DATA_FLAGS`）

`write()` 返回用户态后，事务往往还在内存中积攒。直到 5 秒定时器到期、日志空间告急，或应用程序显式调用 `fsync()` 时，内核日志守护线程 `kjournald` 就会调用 `journal_commit_transaction()` 执行真正的磁盘提交：

```c
/* fs/jbd/commit.c (Linux 2.6.24 提交流程主干精简切片) */
void journal_commit_transaction(journal_t *journal)
{
    transaction_t *commit_transaction;

    /* 阶段 1: T_RUNNING -> T_LOCKED
     * 把当前活动事务摘下，从此新来的 journal_start() 会自动开启下一个新事务
     */
    commit_transaction = journal->j_running_transaction;
    commit_transaction->t_state = T_LOCKED;
    journal->j_running_transaction = NULL;
    journal->j_committing_transaction = commit_transaction;

    /* 等待已加入本事务的所有活跃句柄调用 journal_stop() */
    while (commit_transaction->t_updates) {
        prepare_to_wait(&journal->j_wait_updates, &wait, TASK_UNINTERRUPTIBLE);
        if (commit_transaction->t_updates)
            schedule();
        finish_wait(&journal->j_wait_updates, &wait);
    }

    /* 阶段 2: T_LOCKED -> T_FLUSH
     * data=ordered 模式的灵魂！先把 t_sync_datalist 里所有关联的数据块
     * 提交到底层块设备刷盘，并等待所有数据块 I/O 彻底完成
     */
    commit_transaction->t_state = T_FLUSH;
    journal_submit_data_buffers(journal, commit_transaction);
    /* 等待上述数据块全部安全落盘，绝不让元数据日志跑在数据前面 */

    /* 阶段 3: 将元数据脏块打包进日志描述符块 (含 journal_block_tag_t) 并顺序写入日志区 */
    /* 循环遍历 commit_transaction->t_buffers，分配日志描述符块，
     * 记录每个块的目标文件系统逻辑块号 (journal_block_tag_t)，
     * 并将冻结副本或主缓冲区顺序写入连续的磁盘日志扇区
     */

    /* 阶段 4: T_FLUSH -> T_COMMIT
     * 等待日志中所有描述符块与元数据块 I/O 完成，然后写入 1 个 Commit 块
     * 只要 Commit 块落盘，这笔事务在磁盘上就拥有了“不可逆的原子合法性”
     */
    commit_transaction->t_state = T_COMMIT;
    journal_write_commit_record(journal, commit_transaction);

    /* 阶段 5: T_COMMIT -> T_FINISHED
     * 事务提交完成！将其挂入检查点链表 (j_checkpoint_transactions)，
     * 后续脏元数据真正写回文件系统原位后，才能回收这段循环日志空间
     */
    commit_transaction->t_state = T_FINISHED;
    __journal_insert_checkpoint(jh, commit_transaction);
}
```

这段不到 50 行的骨架，清晰揭示了为什么 **`data=ordered` 既快又稳**：
- 在阶段 2，它把新写入的普通数据块直接发往文件系统原位落盘，**完全绕开了日志区**，省下了整整一倍的磁盘写入量；
- 在阶段 3 和阶段 4，只有当阶段 2 的数据块全部安全落地后，它才把元数据日志和最终的 Commit 块写进日志。因此，无论在哪个微秒断电，重启后都**绝不可能出现“inode 已生效但数据块里还是旧垃圾”**的局面！

---

## 四、本机终端小观察（Zero-Setup Hands-on Peek）

不需要编译任何内核模块，也不需要特权操作，你可以在自己的 Linux 终端运行下面两条只读命令，亲眼看看当前系统挂载的 Ext 系列文件系统日志模式，以及后台默默提交事务的日志守护线程：

```bash
# 1. 查看已挂载的 Ext2/Ext3/Ext4 分区及其挂载选项（观察是否显式或默认使用 data=ordered）
mount | grep -E "ext[234]"

# 2. 查看正在后台运行的内核日志守护线程（Linux 2.6 Ext3 为 kjournald，现代 Ext4 为 jbd2）
ps -ef | grep -E "kjournald|jbd2" | grep -v grep
```

在常见的 Ext3/Ext4 桌面或服务器 Linux 环境上，你会看到类似下面的输出：

```text
/dev/sda1 on / type ext4 (rw,relatime,errors=remount-ro,data=ordered)
root       182     2  0 09:00 ?        00:00:01 [jbd2/sda1-8]
```

- 第一行中可以看到 `data=ordered`（部分发行版因为 `ordered` 是默认值会省略不打印，可通过 `cat /proc/mounts` 进一步核对）。
- 第二行中方括号括起来的 `[jbd2/sda1-8]`（在 Linux 2.6 Ext3 上名称为 `[kjournald]`）就是父进程 PID 为 `2`（`kthreadd`）的内核日志线程，它负责定时唤醒并执行 `journal_commit_transaction()`。

> [!NOTE]
> **现代 64 位 Linux 环境的细微差异说明**：现代 Linux 发行版通常已从 Ext3 演进为 **Ext4**（日志层对应升级为支持 64 位块号的 `jbd2`，守护线程名也由 `[kjournald]` 变为 `[jbd2/<设备名>-8]`），或者根分区采用了 Btrfs / XFS（此时上述两条命令可能输出为空，这完全正常）。尽管演进到了 `jbd2`，但 Ext4 默认的 `data=ordered` 模式、5 秒提交间隔以及 `handle` / `transaction` / `checkpoint` 三级架构几乎原封不动地继承自本课剖析的 Linux 2.6 Ext3 与 JBD。

---

## 五、双书伴读导航（Dual-Book Reading Guide）

阅读原书时，建议按以下坐标对照本课图解与源码切片推进：

- **主干必读（《深入 Linux 内核架构》第 9 章《Ext 文件系统族》）**：
  - **9.3 Ext3 文件系统 → 9.3.1 概念**：重点精读三种日志模式（writeback / ordered / journal）的取舍、Ext2 双向兼容原理，以及**图 9-22（事务、日志记录和句柄的交互）**。
  - **9.3.2 数据结构**：对照本课切片 1，串联 `task_struct->journal_info`、`handle_t`、`journal_head`、`transaction_t` 状态枚举以及 `ext3_sb_info` 的日志扩展字段。
  - **9.4 小结**：回顾整章从 Ext2 磁盘布局到 Ext3 日志机制的演进脉络。
- **初读可略过**：
  - 将日志存放在独立外部块设备（`journal_bdev`）时的 UUID 匹配细节；`journal_t` 内部大量用于并发控制的自旋锁、撤销记录表（revoke table）及哈希链表实现。
- **底层补漏（《深入理解 Linux 内核（第3版）》第 18 章《Ext2 和 Ext3 文件系统》）**：
  - **Ext3 文件系统 / 日志文件系统 / Ext3 日志文件系统**：非常清晰地列出了 Ext2/Ext3 的 6 种元数据块，并从 `e2fsck` 视角拆解了“提交前崩溃 vs 提交后崩溃”的恢复逻辑。
  - **日志块设备层 / 日志记录 / 原子操作处理 / 事务**：补齐了《深入 Linux 内核架构》中略去的 `T_LOCKED` 事务状态与 `journal_block_tag_t` 块标签机制。
  - **日志如何工作**：强烈推荐精读这 11 步实战剧本，它把一次普通 `write()` 在三种日志模式下的完整调用链讲得丝丝入扣。

---

## 六、自测思考题（Checkpoints）

### 思考题 1
在 `data=ordered` 模式下，普通文件的数据块并没有写入日志区，它为什么依然能彻底杜绝“文件追加写入时突然断电，重启后末尾露出磁盘旧垃圾数据”的问题？反过来思考：如果程序不是在文件末尾追加新块，而是**原地覆盖（overwrite）**一个已有文件的中间内容，`data=ordered` 能保证断电后不出现“一半新数据、一半旧数据”吗？

<details>
<summary>💡 点击展开参考解析</summary>

1. **为什么追加写入不会露出旧垃圾数据**：
   因为 `data=ordered` 在 `journal_commit_transaction()` 的 `T_FLUSH` 阶段强制执行了一道屏障——**必须先把关联的新数据块刷回磁盘原位并等待 I/O 完成，然后才提交包含“inode 长度变大、块指针指向新块”的元数据日志**。
   - 如果数据块还没写完就断电：元数据日志尚未提交，重启后被丢弃，文件保持原来的大小，新块对用户不可见；
   - 如果元数据日志提交后才断电：说明新数据块早已安全落盘，重启重放元数据后，文件末尾读到的必然是完整的新数据。
2. **原地覆盖（overwrite）能否防止撕裂**：
   **不能！** 原地覆盖已有数据块时，文件的块映射和大小可能根本没有发生元数据变化（或者即使修改了 `mtime`，旧块内容在阶段 2 刷盘时就已经直接覆写了原扇区）。如果覆盖到一半断电，磁盘上该块就可能处于“前一半新数据、后一半旧数据”的撕裂状态。只有 **`data=journal` 模式**（数据块也先写日志副本，Commit 后才覆盖原位）才能在文件系统层防止原地覆盖撕裂；数据库系统（如 PostgreSQL、InnoDB）则通常在应用层用自己的 WAL/Doublewrite 机制来解决这一问题。

</details>

### 思考题 2
既然每次系统调用的修改已经打包成了一个原子句柄（`handle_t`），为什么 JBD 不直接以句柄为单位立刻顺序写日志并提交，而是非要把多个进程的多个句柄聚合进同一个持续 5 秒的复合事务（`transaction_t`）中批量提交？

<details>
<summary>💡 点击展开参考解析</summary>

这里有两个核心的性能与物理约束考量：
1. **摊薄磁盘刷写与 Commit 同步开销**：每个独立事务提交时，都需要写入至少 1 个日志描述符块、若干元数据块以及 1 个 Commit 块，并等待磁盘屏障（flush）确保落盘。如果每个 `mkdir()`、`write()` 或 `unlink()` 都单独提交一次事务，高并发下磁盘每秒就会被成千上万次小事务和同步等待拖垮。把 5 秒内的多个句柄打包成一个复合事务，只需**一次顺序写 + 一次 Commit 落盘**即可一次性持久化成百上千次系统调用！
2. **元数据热点合并（Write Coalescing）**：同一目录下连续创建 100 个文件，会反复修改同一张 inode 位图块、同一个目录数据块和同一个块组描述符。在复合事务的 5 秒窗口内，这 100 次修改全部在内存中的同一份 `buffer_head` 上直接叠加，最终写入日志区时**只需要写 1 个 4 KB 块，而不是写 100 遍**，极大地压缩了日志空间占用与磁盘 I/O 流量。

</details>

### 思考题 3
在 `ext3_get_block()` 修改某个块组的数据块位图前，为什么要先调用 `journal_get_write_access()`？假如该位图块此时正好属于上一个正在提交（`T_COMMIT`）的旧事务，而当前新事务又要修改这个位图块的另一个比特位，直接原地修改会发生什么灾难？JBD 是如何化解的？

<details>
<summary>💡 点击展开参考解析</summary>

1. **直接原地修改的灾难**：
   旧事务 `T1` 已经封口准备提交，它代表的是“时刻 1”的一致性快照（例如只分配了块 #100）。如果新事务 `T2` 在 `T1` 把位图块写入日志之前，直接把同一个内存 `buffer_head` 里的块 #101 也置为 `1`，那么 `T1` 写进日志的位图就会**提前混入 `T2` 的修改**！万一 `T1` 提交成功而 `T2` 还没提交就断电，重启重放 `T1` 后，块 #101 在位图里变成了已占用，但 `T2` 对应的文件 inode 却根本没提交——磁盘立刻产生空间泄漏，原子性彻底崩塌。
2. **JBD 的化解之道（写时冻结副本）**：
   `journal_get_write_access()` 就像元数据修改前的“门禁”：一旦发现该缓冲区正挂在正在提交的旧事务上，JBD 会立刻分配一块内存，把缓冲区当前属于 `T1` 的旧内容拷贝到 `journal_head->b_frozen_data` 中冻结起来。此后 `T1` 专门把 `b_frozen_data` 写入日志，而 `T2` 可以毫无阻塞地修改主 `buffer_head`，既保住了事务间的严格隔离，又避免了漫长的加锁等待。

</details>

---

> 📚 **课程导航**：[上一课：09-1 Ext2 磁盘布局美学](./09-1-ext2-disk-layout.md) | [返回总目录](../../README.md) | [下一课：10-1 procfs 与 seq_file](../ch10-pseudo-filesystems/10-1-procfs-and-seq-file.md)

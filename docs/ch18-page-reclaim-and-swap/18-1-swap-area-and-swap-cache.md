> 📚 **课程导航**：[上一课：17-1 脏页回写与数据同步](../ch17-data-synchronization/17-1-pdflush-and-fsync.md) | [返回总目录](../../README.md) | [下一课：18-2 双链表近似 LRU 算法](./18-2-two-list-lru-algorithm.md)

# 18-1 哪些页能丢、哪些页必须换出？Swap 区组织与 Swap Cache

> **预计阅读时间**：20 分钟 | **内核版本基准**：`Linux 2.6.24`（辅以 `Linux 2.6.11` 底层同步与 x86 PTE 编码补漏）
> **核心关键词**：`PFRA`、匿名页（`Anonymous Page`）、`swap_info_struct`、`swap_extent`、`swp_entry_t`、`swapper_space`、`Swap Cache`

---

## 一、核心矛盾与设计取舍（Why Before How）

上一章我们看到，内核会尽可能把空闲物理内存用来做页高速缓存（Page Cache），并且 `pdflush` 会定期把脏数据同步回磁盘。但问题随之而来：**磁盘缓存和用户进程只会不断向伙伴系统申请页框，却很少主动归还**。物理内存迟早会被吃光，内核必须启动**页框回收算法（PFRA，Page Frame Reclaiming Algorithm）**，从已有页框中“腾挪”出空间。

在动手回收之前，内核面临三个绕不开的核心架构矛盾。

### 矛盾 1：内存耗尽时，为什么不能“一刀切”地全部丢弃或全部写盘？

一个朴素的想法是：“既然内存不够，把很久没用的页直接丢掉不就行了？”或者反过来：“为了安全，把要回收的页统统备份到磁盘上。”

这两种极端都会立刻引发灾难：
- **全部丢弃**：进程堆（`malloc`/`brk`）和栈里的变量在磁盘上根本没有对应的文件，一旦丢弃，进程数据就永久蒸发了；如果丢弃了内核自身的代码页或内核栈，连执行回收算法的内核自己都会崩溃。
- **全部写盘**：可执行文件的只读代码段、未修改的磁盘文件缓存，在磁盘上本来就有原封不动的副本，再写一遍纯属浪费极其昂贵的磁盘 I/O。

因此，Linux 2.6 按照页框的**后备存储属性**，把内存页精细地划分为四大类，区别对待：

| 页框类别 | 典型代表 | 磁盘上有无原件？ | 回收策略 |
| :--- | :--- | :--- | :--- |
| **不可回收页** | 空闲页、`PG_reserved` 页、内核动态分配页（使用中的 Slab/内核栈）、`PG_locked`/`VM_LOCKED` 页、外设 MMIO 映射页 | 无（且不可移动） | **绝对不回收**。换出内核自身会带来灾难性复杂度（死锁与递归缺页），收益极低 |
| **可丢弃页** | 干净的只读文件页/二进制代码段、未使用的 dentry/inode/Slab 缓存对象 | 有（或可重建） | **直接释放**，零磁盘 I/O |
| **可同步页** | 脏文件页（`MAP_SHARED` 或普通读写 Page Cache）、块设备缓冲区页 | 有（原文件） | **先写回原文件**，变干净后再释放页框 |
| **可交换页** | 用户态堆/栈**匿名页**（`MAP_ANONYMOUS`）、写时复制变脏的 `MAP_PRIVATE` 私有映射页、`tmpfs`/IPC 共享内存页 | **无对应文件** | **必须换出到专用 Swap 交换区**，再释放页框 |

这就是 **Swap（交换区）** 存在的根本意义：它为“无家可归”的匿名页临时充当磁盘上的后备存储，让 PFRA 能够合法地回收用户进程的堆与栈。

### 矛盾 2：匿名页换出到磁盘后，下次缺页凭什么精准找回来？

对于文件页，内核可以通过 `vma->vm_file` 和页偏移量轻松找到它在磁盘原文件中的位置。但匿名页换出到 Swap 分区或 Swap 文件后，物理页框已经被伙伴系统收走另作他用了，内核把“它被藏在哪个交换区的第几个槽位”记在哪里呢？

如果再额外维护一张庞大的全局哈希表，内存紧缺时反而还要消耗更多内存。Linux 2.6 做了一个极其巧妙的**空间复用设计**：
- 当一个页在物理内存中时，进程页表项（PTE）的最低位 `Present = 1`，高 20 位存放物理页帧号。
- 当该页被换出后，内核把 `Present` 位清 `0`。对于硬件 MMU 而言，只要 `Present == 0`，访问该虚拟地址就会直接触发缺页异常，**CPU 根本不管其余 31 位（32 位架构）存了什么**！
- 于是内核把剩余比特位编码成**换出页标识符 `swp_entry_t`**，里面塞进两个数字：**交换区编号 `type`** 和 **槽位偏移 `offset`**。

更有意思的是，内核把每个交换区的**第 0 号槽位**永久留作元数据头（`swap_header`），绝不存放换出页。这样一来，任何合法换出页的 `offset` 都大于等于 1，PTE 的高 31 位必然不全为 0。缺页异常处理程序只需看一眼 PTE，就能瞬间分辨三种状态：
1. **全 0**：从未映射（请求调页，分配零页）。
2. **`Present == 0` 且高 31 位不全为 0**：已被换出，解码 `swp_entry_t` 从 Swap 读回！
3. **`Present == 1`**：页就在物理内存中（可能是写时复制等权限异常）。

### 矛盾 3：多进程共享匿名页并发换入/换出，为何必须引入 Swap Cache？

设想父进程 `fork()` 出子进程后，父子进程 A、B 共享同一物理匿名页 P（写时复制前）。如果没有中间协调层，直接读写磁盘交换区，就会爆发两个致命竞态：
1. **多重换入（Multiple Swap-in）**：页 P 已被换出，A 和 B 的 PTE 都指向同一个 `swp_entry_t`。若 A、B 同时访问该页并触发缺页，双方若各自向伙伴系统要一个新页框并从磁盘读取，原本共享的一页就会分裂成两份物理副本，浪费内存甚至破坏共享语义（如 IPC 共享内存）。
2. **同时换入换出（Concurrent Swap-in & Swap-out）**：PFRA 正准备换出页 P，已经通过反向映射把 A 和 B 的 PTE 都改成了 `swp_entry_t`，并提交了异步磁盘写请求（数据还没落盘）。就在这毫秒之间，进程 B 突然访问该页触发缺页！若直接去读磁盘，读回来的将是尚未写完的垃圾数据！

Linux 2.6 的解决方案堪称教科书级的“复用与解耦”——引入**交换高速缓存（Swap Cache，`swapper_space`）**：
- 它本质上就是一个特殊的 **Page Cache**，底层复用同一套基数树（Radix Tree）和页锁（`PG_locked`），只不过键值不再是文件内偏移，而是 **`swp_entry_t.val`**。
- **铁律**：无论是换出还是换入，**任何操作都必须先经过 `swapper_space` 中转**。所有针对同一换出页的并发操作，都会在基数树里撞到**同一个 `struct page`** 上，从而自然地借助 `PG_locked` 标志串行化，彻底消除竞态。

---

## 二、全景可视化图解（Mermaid Visual Map）

### 图 1：Swap 交换区组织与 `swapper_space` 指针拓扑

这张图串联了交换区管理（`swap_info`、`swap_map`、`swap_extent`）与交换缓存（`swapper_space` 基数树、`swp_entry_t`）之间的核心指针关系。

```mermaid
flowchart LR
    subgraph Swaps["交换区全局管理 (mm/swapfile.c)"]
        SL["swap_list (head / next 优先级入口)"] -->|"按 prio 索引"| SI0["swap_info[0] (struct swap_info_struct)"]
        SI0 -->|"next 数组下标"| SI1["swap_info[1] (次高优先级)"]
        SI0 -->|"swap_map"| SM["unsigned short 计数数组 (0空闲 / 1..N共享计数 / 32768坏槽)"]
        SI0 -->|"extent_list / curr_swap_extent"| SE1["swap_extent 1 (start_page=0, nr=3, start_block=A)"]
        SE1 --> SE2["swap_extent 2 (start_page=3, nr=10, start_block=B)"]
    end

    subgraph PTE_ENC["进程页表与标识符"]
        PTE["进程 PTE (Present=0, 非全0)"] -->|"pte_to_swp_entry()"| SWP["swp_entry_t.val (高5位 type + 低位 offset)"]
    end

    subgraph SwapCache["交换高速缓存 (mm/swap_state.c)"]
        SS["swapper_space (struct address_space)"] -->|"page_tree"| RT["Radix Tree (以 swp_entry_t.val 为键)"]
        SS -->|"a_ops"| AOPS["swap_aops (writepage=swap_writepage)"]
        RT -->|"lookup_swap_cache()"| PG["struct page (PG_swapcache=1, private=entry.val)"]
    end

    SWP -->|"type 定位 swap_info[type]"| SI0
    SWP -->|"作为基数树键值检索"| RT
    AOPS -->|"map_swap_page() 查区间"| SE2
```

### 图 2：父子共享匿名页经由 Swap Cache 换出与并发换入的生命周期

结合《深入理解 Linux 内核》图 17-8 的经典场景，展示进程 A、B 共享页 P 在换出期间遭遇 B 并发访问时，Swap Cache 如何充当“安全中转站”。

```mermaid
flowchart TD
    S1["1. 初始态: 进程 A 和 B 的 PTE 均指向物理页 P (page count=2)"] --> S2["2. 准备换出: add_to_swap() 分配槽位并插入 swapper_space (PG_swapcache=1, page count=3, swap_map=1)"]
    S2 --> S3["3. 解除映射: try_to_unmap() 改写 A 和 B 的 PTE 为 swp_entry_t (page count=1, swap_map=3)"]
    S3 --> S4["4. 异步写盘: swap_writepage() 设 PG_writeback 并提交 BIO 到块层"]
    S4 -->|"分支一: 写盘期间进程 B 突然缺页"| S5["5a. 并发换入: do_swap_page() 调 lookup_swap_cache() 直接命中页 P"]
    S5 --> S6["6a. 等待 PG_locked 释放后, 恢复 B 的 PTE 指向页 P (避免读未写完的盘, 零冗余 I/O)"]
    S4 -->|"分支二: 写盘完成且无人并发访问"| S7["5b. 清理释放: delete_from_swap_cache() 移出基数树, page count 归 0 归还伙伴系统"]
    S7 --> S8["6b. 仅剩磁盘槽位保存数据 (swap_map=2, 分别对应 A 和 B 的 PTE)"]
```

---

## 三、核心数据结构与源码切片精讲（Curated Code Tour）

### 切片 1：交换区描述符与非连续区间映射

Linux 同时支持**专用交换分区**和**普通文件系统上的交换文件**，最多可激活 `MAX_SWAPFILES`（通常为 `2^5 = 32`）个交换区，存放在全局数组 `swap_info[MAX_SWAPFILES]` 中。

> 📍 源码路径：[`include/linux/swap.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/swap.h)（`Linux v2.6.24`）

```c
/* 单个交换区的核心描述符 */
struct swap_info_struct {
	unsigned int flags;          /* SWP_USED | SWP_WRITEOK (= SWP_ACTIVE) */
	int prio;                    /* 交换区优先级（越高越优先，默认递减负值） */
	struct file *swap_file;      /* 关联的设备文件或普通交换文件 */
	struct block_device *bdev;   /* 底层块设备描述符 */
	struct list_head extent_list;/* 槽位到磁盘物理扇区的映射区间链表 */
	struct swap_extent *curr_swap_extent; /* 缓存上次命中的区间，加速下次查找 */
	unsigned short *swap_map;    /* 槽位引用计数数组（每槽位 2 字节） */
	unsigned int lowest_bit;     /* 空闲槽位搜索下界（加速 scan_swap_map） */
	unsigned int highest_bit;    /* 空闲槽位搜索上界 */
	unsigned int cluster_next;   /* 当前聚集（cluster）下一个待分配槽位 */
	unsigned int cluster_nr;     /* 当前聚集剩余可用槽位数（默认 256） */
	unsigned int pages;          /* 可用槽位总数（不含第0页头和坏槽） */
	unsigned int max;            /* 交换区总页数（通常等于 pages + 1） */
	unsigned int inuse_pages;    /* 当前已占用槽位数 */
	int next;                    /* 按优先级串联的下一个 swap_info[] 数组下标 */
};

/* 描述交换区内一段物理连续的磁盘块区间 */
struct swap_extent {
	struct list_head list;       /* 挂入 extent_list 双链表 */
	pgoff_t start_page;          /* 该区间覆盖的起始槽位号 */
	pgoff_t nr_pages;            /* 该区间包含的连续槽位数 */
	sector_t start_block;        /* 对应的底层磁盘起始块号 */
};

/* 优先级队列入口类型（全局变量 swap_list 定义在 mm/swapfile.c） */
struct swap_list_t {
	int head;                    /* 最高优先级交换区在 swap_info[] 中的下标 */
	int next;                    /* 同优先级轮询（Round-Robin）的下一个下标 */
};
```

**核心字段与工程设计拆解**：

| 关键机制 | 涉及字段 | 设计意图与精妙之处 |
| :--- | :--- | :--- |
| **槽位引用计数** | `swap_map[]` | 每个槽位用 `unsigned short` 计数：`0` 表示空闲；`1..32766` 表示共享该换出页的进程 PTE 数 + Swap Cache 占用数；`SWAP_MAP_MAX (32767)` 表示永久槽位（防溢出）；`SWAP_MAP_BAD (32768)` 表示磁盘坏槽。 |
| **优先级与轮询** | `prio`、`next`、`swap_list` | 不同优先级的交换区按 `prio` 降序用数组下标 `next` 串成链；**相同优先级**的多个交换区（例如分布在不同物理磁盘上）通过 `swap_list.next` 轮询分配，天然实现磁盘 I/O 并发负载均衡。 |
| **聚集分配（Clustering）** | `cluster_next`、`cluster_nr`、`lowest_bit`、`highest_bit` | 机械硬盘随机寻道极慢。`scan_swap_map()` 优先寻找连续 `SWAPFILE_CLUSTER`（256）个空闲槽位组成一个“聚集”，让连续换出的页顺序落盘，大幅减少换出与后续预读时的磁头寻道。 |
| **统一分区与文件** | `extent_list`、`curr_swap_extent` | 交换分区物理连续，只需 **1 个** `swap_extent`；交换文件可能存在磁盘碎片，拆分为多个 `swap_extent`。由于访问具有局部性，`curr_swap_extent` 记住上次命中的节点，实测平均仅需 **0.3 次**链表步进即可完成槽位到扇区的映射。 |

---

### 切片 2：换出页标识符 `swp_entry_t` 的位编码与跨平台抽象

为了不让页交换核心代码陷入各 CPU 架构不同的 PTE 位域泥潭，Linux 2.6 定义了体系结构无关的 `swp_entry_t`（本质是包装了一层 `struct` 的 `unsigned long`，防止被误当成普通整数直接运算）。

> 📍 源码路径：[`include/linux/swapops.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/swapops.h)（`Linux v2.6.24`）

```c
/* MAX_SWAPFILES_SHIFT 固定为 5（最多 32 个交换区） */
/* 32 位系统上 SWP_TYPE_SHIFT = 27（高 5 位存 type，低 27 位存 offset） */
/* 64 位系统上 SWP_TYPE_SHIFT = 59（高 5 位存 type，低 59 位存 offset） */
#define SWP_TYPE_SHIFT(e)	(sizeof(e.val) * 8 - MAX_SWAPFILES_SHIFT)
#define SWP_OFFSET_MASK(e)	((1UL << SWP_TYPE_SHIFT(e)) - 1)

/* 提取交换区编号 type（即 swap_info[] 的数组下标） */
static inline unsigned swp_type(swp_entry_t entry)
{
	return (entry.val >> SWP_TYPE_SHIFT(entry));
}

/* 提取该交换区内的页槽偏移 offset */
static inline pgoff_t swp_offset(swp_entry_t entry)
{
	return entry.val & SWP_OFFSET_MASK(entry);
}

/* 将 (type, offset) 打包成体系结构无关的 swp_entry_t */
static inline swp_entry_t swp_entry(unsigned long type, pgoff_t offset)
{
	swp_entry_t ret;

	ret.val = (type << SWP_TYPE_SHIFT(ret)) |
		(offset & SWP_OFFSET_MASK(ret));
	return ret;
}

/* 将硬件相关的 PTE 转换为体系结构无关的 swp_entry_t */
static inline swp_entry_t pte_to_swp_entry(pte_t pte)
{
	swp_entry_t arch_entry;

	arch_entry = __pte_to_swp_entry(pte);
	return swp_entry(__swp_type(arch_entry), __swp_offset(arch_entry));
}
```

> [!IMPORTANT]
> **为何要分“硬件相关”和“体系结构无关”两套位布局？**
> 在硬件 PTE 中（例如 32 位 x86），第 0 位必须留给 `Present = 0`，某些位还可能被非线性文件映射标志（`_PAGE_FILE`）占用，留给交换区编号和偏移量的位置因 CPU 而异（例如 32 位 x86 上 offset 可用 24 位，单交换区上限 `2^24` 页 = 64 GiB）。而转换为体系结构无关的 `swp_entry_t` 后，`entry.val` 直接被当作 **`swapper_space` 基数树的搜索键**，让整个 `mm/swap_state.c` 与硬件彻底解耦！

---

### 切片 3：交换高速缓存 `swapper_space` 与扇区映射回写

虽然系统可以有多个交换区，但整个内核**只有一个全局的交换高速缓存对象 `swapper_space`**。在页真正写入块设备之前，所有交换页都以 `swp_entry_t.val` 为索引统一托管在它的基数树中。

> 📍 源码路径：[`mm/swap_state.c`](https://elixir.bootlin.com/linux/v2.6.24/source/mm/swap_state.c)、[`mm/swapfile.c`](https://elixir.bootlin.com/linux/v2.6.24/source/mm/swapfile.c) 与 [`mm/page_io.c`](https://elixir.bootlin.com/linux/v2.6.24/source/mm/page_io.c)（`Linux v2.6.24`）

```c
/* mm/swap_state.c：全局唯一的交换高速缓存地址空间 */
struct address_space swapper_space = {
	.page_tree		= RADIX_TREE_INIT(GFP_ATOMIC|__GFP_NOWARN),
	.tree_lock		= RW_LOCK_UNLOCKED(swapper_space.tree_lock),
	.a_ops			= &swap_aops,
	.i_mmap_nonlinear	= LIST_HEAD_INIT(swapper_space.i_mmap_nonlinear),
	.backing_dev_info	= &swap_backing_dev_info,
};

/* 按 swp_entry_t 在交换高速缓存中查找页（核心就是标准页缓存查找！） */
struct page * lookup_swap_cache(swp_entry_t entry)
{
	struct page *page;

	page = find_get_page(&swapper_space, entry.val);
	return page;
}
```

再看它向下的回写操作表 `swap_aops` 以及将槽位转换为物理扇区的 `map_swap_page()`：

```c
/* mm/swap_state.c：交换高速缓存的“向下”块层接口（writepage 指向 mm/page_io.c 的 swap_writepage） */
static const struct address_space_operations swap_aops = {
	.writepage	= swap_writepage,
	.sync_page	= block_sync_page,
	.set_page_dirty	= __set_page_dirty_nobuffers,
};

/* mm/swapfile.c：将交换区内的逻辑槽位号 offset 映射为底层块设备起始块号 */
sector_t map_swap_page(struct swap_info_struct *sis, pgoff_t offset)
{
	struct swap_extent *se = sis->curr_swap_extent;
	struct swap_extent *start_se = se;

	for ( ; ; ) {
		struct list_head *lh;

		if (se->start_page <= offset &&
				offset < (se->start_page + se->nr_pages)) {
			return se->start_block + (offset - se->start_page);
		}
		lh = se->list.next;
		if (lh == &sis->extent_list)
			lh = lh->next;
		se = list_entry(lh, struct swap_extent, list);
		sis->curr_swap_extent = se;
		BUG_ON(se == start_se);
	}
}
```

**源码逐行精要**：
1. **入驻 Swap Cache 的标记**：当 `add_to_swap()`（主动换出路径，先调 `get_swap_page()` 分配槽位并将 `swap_map[offset]` 置 `1`）或 `add_to_swap_cache()`（缺页换入/预读路径，先调 `swap_duplicate()` 将 `swap_map[offset]` 加 `1`）把一页塞进 `swapper_space` 时，底层 `__add_to_swap_cache()` 负责将该页插入 `swapper_space.page_tree`、递增页引用计数与 `total_swapcache_pages`、设置 **`PG_swapcache`** 标志，并将 `swp_entry_t.val` 存入 **`page->private`**。
2. **`add_to_swap()` 与 `add_to_swap_cache()` 的关键区别**：前者用于换出，会新分配槽位并调用 `SetPageUptodate` 和 `SetPageDirty`（因为磁盘槽位里还没有数据，必须触发后续回写）；后者用于换入，槽位早已存在且内存数据刚从磁盘读回，因此**不设脏标志**。
3. **为什么 `set_page_dirty` 必须用 `__set_page_dirty_nobuffers`？**：普通文件页标脏时往往会分配 `buffer_head` 来支持按块回写；但交换页一定是**整页换出**，而且触发换出时系统正处于**极度内存紧缺**状态——如果为了释放内存反而去申请 `buffer_head` 内存，极易造成内存分配死锁！
4. **回写链路**：`swap_writepage()` 先检查该页是否已仅被 Swap Cache 独占（若是则直接丢弃省去写盘），否则调用 `get_swap_bio()` + `map_swap_page()` 组装 `struct bio`，置位 `PG_writeback` 后调用 `submit_bio()` 交给通用块层落盘。

---

## 四、本机终端小观察（Zero-Setup Hands-on Peek）

无需 root 权限，在任意 Linux 终端执行以下两条安全只读命令，就能亲眼看到内核维护的 `swap_info[]` 与 `swapper_space` 实时状态：

```bash
cat /proc/swaps
grep -E "^(AnonPages|Cached|SwapCached|SwapTotal|SwapFree):" /proc/meminfo
```

**代表性输出示例**：

```text
Filename                                Type            Size            Used            Priority
/dev/sda5                               partition       57510976        0               -1
---
Cached:         14083428 kB
SwapCached:            0 kB
SwapTotal:      57510976 kB
SwapFree:       57510976 kB
AnonPages:       4594328 kB
```

**如何对照内核数据结构来读懂它？**
- `/proc/swaps` 实际上就是内核遍历 `swap_info[]` 数组打印出来的快照：
  - `Type` 为 `partition` 表示底层只有 1 个 `swap_extent`；若你配置了交换文件，这里会显示 `file`。
  - `Size`（单位 KiB）对应 `swap_info_struct.pages * (PAGE_SIZE / 1024)`，`Used` 对应 `inuse_pages`。
  - `Priority` 为 `-1`，正是 `sys_swapon()` 在未显式指定优先级时的默认起始值（若再挂载第二个交换区，会自动递减为 `-2`）。
- `/proc/meminfo` 则直观展示了今天讨论的页框分类：
  - `Cached`：文件页高速缓存（可丢弃或回写原文件）。
  - `AnonPages`：用户进程堆/栈匿名页（内存紧张时只能走向 Swap）。
  - `SwapCached`：当前正停留在 `swapper_space` 基数树中的页总量（即 `total_swapcache_pages`）。在内存充裕的机器上它通常是 `0 kB`；一旦系统发生换出或共享页换入，这个数值就会明显跳动。

> [!NOTE]
> 在现代 64 位 Linux（如 5.x/6.x 内核）上，`swapon --show` 可以替代 `cat /proc/swaps` 提供更友好的单位显示，且默认自动优先级可能从 `-2` 开始递减；但 `/proc/swaps` 与 `/proc/meminfo` 中 `AnonPages`、`SwapCached` 的核心语义与 Linux 2.6 一脉相承。

---

## 五、双书伴读导航（Dual-Book Reading Guide）

- **主干必读（《深入 Linux 内核架构》第 18 章《页面回收和页交换》）**
  - `18.1 概述`（特别是 `18.1.1 可换出页`）：厘清哪些页能换出到 Swap、哪些页直接同步回文件、哪些内核页永不换出。
  - `18.2.1 交换区的组织` & `18.3.1 数据结构`：精读 `swap_info_struct`、`swap_list_t` 与 `swap_extent`，重点看 **图 18-1（用于管理非连续交换区的区间）**。
  - `18.4 交换缓存`（`18.4.1 标识换出页` ~ `18.4.4 搜索一页`）：本章最核心部分！重点看 **图 18-4（交换缓存交互）**、**图 18-5（通过交换缓存换入共享页）**、**图 18-6（`swp_entry_t` 位布局）** 以及 **图 18-8（`add_to_swap` 流程）**。
  - `18.5 数据回写`：精读 **图 18-10（`swap_writepage` 流程）** 和 `map_swap_page()` 源码。
- **初读可略过**
  - `18.3.2 创建交换区`（`mkswap` 坏块扫描细节）与 `18.3.3 激活交换区` 中 `swap_header` 的 `bootbits`/`padding` 历史兼容字段。
  - `18.4.3` 第 1 小节 `scan_swap_map()` 中穿插的调度器让出逻辑与边界细节，初读只需掌握“优先找 256 页连续聚集，找不到再降级逐槽扫描”的主思路即可。
- **底层补漏（《深入理解 Linux 内核（第 3 版）》第 17 章《回收页框》）**
  - `选择目标页`：强烈建议精读 **表 17-1（PFRA 处理的页框类型）**，四分类极其清晰。
  - `交换` → `交换区描述符` & `换出页标识符`：重点对照 **图 17-6（交换区数据结构）** 与 **图 17-7（x86 32 位换出页标识符）**，看清 PTE 全 0、已换出、在内存三种状态的硬件位区分。
  - `交换高速缓存`：必读！作者用 **图 17-8（交换高速缓存的作用）** 将 A/B 共享页并发换入换出的竞态拆解为 (a)~(e) 五步，比主干书更直击并发同步本质。

---

## 六、自测思考题（Checkpoints）

**1. 为什么交换区的第 0 号页槽永远留给 `swap_header`，绝不存放用户换出页？如果把它也开放给换出页使用，PTE 解析会出现什么致命歧义？**

<details>
<summary>💡 点击展开参考解析</summary>

在 x86 等体系结构中，当一个虚拟页**从未被映射过**（或刚通过 `mmap`/`brk` 申请、尚未触发首次缺页分配物理页框）时，它对应的页表项 PTE 的全部 32 位均为 `0`。

而当一个页被换出时，PTE 的最低位 `Present` 也会被清为 `0`，高 31 位用来编码 `type`（交换区编号）和 `offset`（槽位偏移）。如果第 0 号交换区（`type = 0`）的第 0 号槽位（`offset = 0`）也允许存放换出页，那么编码出来的整个 PTE 将会是全 `0`！缺页异常处理程序将彻底无法区分“这是一页从未分配的全新匿名页（应分配零页）”还是“这是一页存放在 0 号交换区 0 号槽位的老数据（应从磁盘读回）”。

把第 0 号槽位永久保留给 `swap_header`（存放魔数 `SWAPSPACE2` 与坏块表），既解决了交换区识别与元数据存储问题，又在数学上保证了所有合法换出页的 `offset >= 1`，使换出页的 PTE 永远非零，一举两得。

</details>

**2. 同样是基于 `address_space` 和基数树的页缓存，为什么 `swap_aops.set_page_dirty` 必须选用 `__set_page_dirty_nobuffers`，而不能像普通文件系统那样为脏页分配 `buffer_head`？**

<details>
<summary>💡 点击展开参考解析</summary>

有两个核心工程原因：
1. **避免内存紧缺时的分配死锁**：普通文件页标脏时分配 `buffer_head` 需要向 Slab 申请额外内存；但触发 Swap 换出恰恰意味着系统正处于**极度内存紧缺**状态。如果为了“释放一个页框”反而要“先申请新内存”，系统很容易陷入死锁僵局。
2. **语义上完全不需要**：普通文件系统可能需要追踪一个 4 KiB 页内哪几个 512B/1KiB 扇区变脏，以便按块回写；但 Swap 交换区的最小管理粒度就是整页（一个槽位 = 一个 `PAGE_SIZE`），换出和换入永远是整页 I/O，根本用不到细粒度的 `buffer_head`，直接通过 `bio` 提交整页传输既省内存又高效。

</details>

**3. `fork()` 之后父子进程 A、B 共享一个匿名页，该页被换出到 Swap 后，父进程 A 率先触发缺页将其换入内存。此时内核能立刻把该页从 Swap Cache（`swapper_space`）删除，并释放磁盘上的交换槽位吗？为什么？**

<details>
<summary>💡 点击展开参考解析</summary>

**绝对不能！** 原因如下：
- 当父进程 A 触发缺页换入该页时，内核只能顺着 A 的页表把 **A 的 PTE** 更新为新的物理页帧地址；但此时内核并不知道子进程 B 的页表在哪里（甚至不知道有哪些进程还指向这个 `swp_entry_t`，只知道 `swap_map[offset]` 的引用计数还大于 1），所以 **B 的 PTE 仍然是指向磁盘交换区的 `swp_entry_t`**。
- 如果此时立刻释放磁盘槽位并把页移出 Swap Cache，接下来子进程 B 访问该页触发缺页时，要么读到被复用的脏槽位数据，要么即使槽位没复用也要白白再做一次磁盘 I/O 并分配第二个重复页框，破坏父子进程共享同一物理页的语义。
- 正确做法是：将该页继续留在 `swapper_space` 中（同时磁盘槽位保留），直到子进程 B 也发生缺页、通过 `lookup_swap_cache()` 直接命中内存中的同一页框并更新自己的 PTE 后，当所有共享进程都已换入（或进程退出释放了映射），引用计数降到位，才能安全地将其移出 Swap Cache 并回收磁盘槽位。

</details>

---

> 📚 **课程导航**：[上一课：17-1 脏页回写与数据同步](../ch17-data-synchronization/17-1-pdflush-and-fsync.md) | [返回总目录](../../README.md) | [下一课：18-2 双链表近似 LRU 算法](./18-2-two-list-lru-algorithm.md)

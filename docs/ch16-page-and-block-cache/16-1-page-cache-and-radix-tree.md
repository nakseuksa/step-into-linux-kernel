> 📚 **课程导航**：[上一课：15-2 高分辨率定时器与无滴答](../ch15-time-management/15-2-hrtimer-and-tickless.md) | [返回总目录](../../README.md) | [下一课：17-1 脏页回写与数据同步](../ch17-data-synchronization/17-1-pdflush-and-fsync.md)

# 16-1 弥合内存与磁盘的鸿沟：address_space、基数树（Radix Tree）与 buffer_head

> **预计阅读时间**：25 分钟 ｜ **内核版本基准**：`Linux 2.6.24`（辅以 `Linux 2.6.11` 底层结构对照）
> **核心关键词**：`Page Cache`、`struct address_space`、`radix_tree_root`、`PAGECACHE_TAG_DIRTY`、`struct buffer_head`、`file_ra_state`、`ondemand_readahead`

---

## 一、核心矛盾与设计取舍（Why Before How）

现代计算机体系结构中，最悬殊的性能断层位于 **主存（RAM）** 与 **块设备（磁盘）** 之间：一次 DRAM 访问大约只需要 **100 纳秒**，而机械硬盘的一次随机寻道与旋转延迟高达 **10 毫秒**——二者相差整整 **5 个数量级**。面对这道鸿沟，Linux 奉行一条极其激进的内存哲学：**“空闲的内存就是浪费的内存”**。只要物理内存还有富余，内核就会把从磁盘读入的文件数据、目录内容与元数据尽可能留在内存中，形成 **页缓存（Page Cache）**；同时将写操作先落入页缓存并延迟批量回写，把零碎的随机写合并为连续的磁盘 I/O。只有当应用程序急需内存时，内核才会按 LRU 策略回收这些缓存页（干净页直接丢弃，脏页刷盘后回收）。除了大型数据库为使用自研缓存而显式指定 `O_DIRECT` 绕过页缓存外，几乎所有文件 I/O 都透明地受益于页缓存。

然而，把“用空闲内存做缓存”这句话真正落到操作系统内核里，工程师必须连续解决四个棘手的核心矛盾：

### 矛盾 1：两套缓存割裂导致的双份拷贝与一致性噩梦
- **早期朴素方案（Linux 2.2 及以前）**：沿袭传统 UNIX 思路，内核维护两套互相独立的磁盘缓存——**页缓存（Page Cache）** 服务于 `mmap` 内存映射和页级文件读取，**块缓冲区缓存（Buffer Cache）** 服务于 `read`/`write` 系统调用和文件系统元数据块访问。
- **致命缺陷**：同一个文件的数据可能同时存在于两套缓存中，直接浪费一半物理内存；更灾难的是，如果进程 A 通过 `write()` 修改了块缓存中的某个块，而进程 B 通过 `mmap()` 映射了页缓存中的同一页，内核必须编写极其复杂的双向同步代码才能防止数据撕裂。
- **Linux 2.6 的统一取舍**：彻底废除独立的数据块缓存，**将一切磁盘缓存统一到以 `struct address_space` 为核心的页缓存中**。无论是普通文件的 `read`/`write`、`mmap`，还是裸块设备（`bdev` 伪文件系统）的原始扇区访问，数据实体一律以 `struct page` 为单位存放在页缓存里。原来独立的 `buffer_head` 不再拥有独立数据内存，而是退化为挂载在物理页上的“页内切片描述头”，两套视角共享同一份物理页帧，一致性问题自然消失。

### 矛盾 2：单文件可达数 TB，按文件页偏移量索引该用什么数据结构？
页缓存中的一页无法用“设备号 + 物理块号”作为唯一键（因为一个 4KB 文件页对应的 4 个 1KB 磁盘块在物理盘面上未必连续，甚至可能是稀疏文件空洞），必须用 **`(address_space, 文件内页偏移量 index)`** 来定位。针对每个 `address_space`，如果文件高达数 TB，缓存在内存里的页可达数百万个，用什么数据结构索引？
- **朴素方案 A：全局哈希表**。虽然单页查找平均 `O(1)`，但哈希打散了文件的空间局部性：顺序批量查找相邻页（如 `find_get_pages`）无法顺序遍历；更糟的是，后台线程 `pdflush` 要扫描某个文件的脏页时，只能遍历整个哈希表或额外维护沉重的脏页链表。
- **朴素方案 B：红黑树（RB-Tree）**。虽然按 `index` 有序，但二叉树在百万级节点时高度约 20 层，指针跳转导致严重的 CPU 缓存未命中（Cache Miss）；此外，插入删除时的旋转变色会破坏并发读取，难以用无锁 RCU 保护。
- **Linux 2.6 的取舍：64 叉基数树（Radix Tree）+ 向上聚合的标记位图**。
  - 每个内部节点是一个固定包含 64 个槽位（`RADIX_TREE_MAP_SHIFT = 6`，小型系统为 4）的指针数组，像硬件多级页表一样把 `index` 每 6 bit 切一段直接做数组下标。32 位系统下树高最多 **6 层** 即可覆盖 **16 TB** 文件，16 MB 以内的常规文件仅需 **2 层**！树形结构绝不旋转，读路径只需极轻量的 `rcu_read_lock()` 即可无锁查找。
  - 更精妙的是每个节点内置的二维位图 `tags[2][]`，分别记录 **`PAGECACHE_TAG_DIRTY`（脏页）** 和 **`PAGECACHE_TAG_WRITEBACK`（正在回写）**。只要底层某一页被标脏，从叶到根路径上所有父节点对应的比特位都会向上传播置 1。`pdflush` 扫描脏页时，如果高层某槽位对应 tag 为 0，整棵子树直接跳过，实现了 `O(1)` 级别的整枝剪枝，彻底取代了早期繁琐的脏页链表。

### 矛盾 3：内存页（4KB）与文件系统块（如 1KB）的粒度失配
内核内存管理与现代 BIO 块层都偏好以整页（4KB）为单位传输，但文件系统块大小往往小于页长（如 Ext2/Ext3 常见的 1KB 块，或硬件最小 512B 扇区）。如果一个 4KB 文件页的 4 个 1KB 块在磁盘上并不连续，或者进程只改写了其中 1KB，难道每次都要把未改动的另外 3KB 也一起写回磁盘？
- **Linux 2.6 的取舍**：当需要细粒度映射或局部回写时，内核为该页分配若干 **`struct buffer_head`**，用单向环形链表（`b_this_page`）串起来并挂到 `page->private` 上（同时置位 `PG_private`）。每个 `buffer_head` 像一张贴在页帧内部的便签，记录该切片的 `b_bdev`、`b_blocknr`、`b_data` 以及 `BH_Uptodate` / `BH_Dirty` / `BH_Mapped` 状态位。于是写回时只需提交标脏的切片，而不必破坏页缓存的整体抽象。

### 矛盾 4：按需同步读导致的 I/O 停顿 → 自适应预读窗口
如果进程顺序读取大文件，每次都在缺页时才同步向磁盘发请求，CPU 就会不断停下来等待磁盘寻道。Linux 2.6.24 在页缓存之上设计了 **按需自适应预读（On-demand Readahead）**：首次读取先顺手多读几页，并在预读窗口中提前插上一面 **`PG_readahead` 哨兵旗帜**；一旦进程顺序读撞到这面旗帜，内核立刻在后台异步发起下一批预读，同时按顺序度指数倍增窗口大小（直至 `ra_pages` 上限，默认 32 页 = 128 KiB），让 CPU 处理当前数据与磁盘 DMA 传输后续数据完美重叠。

---

## 二、全景可视化图解（Mermaid Visual Map）

### 图 1：页缓存、64 叉基数树与 `buffer_head` 指针拓扑全景

这张图展示了从 VFS `struct inode` 出发，经由 `struct address_space` 和 64 叉基数树，最终定位到物理页帧 `struct page` 及其页内 `buffer_head` 环形切片链表的完整指针拓扑。

```mermaid
flowchart TD
    subgraph S1["VFS 与地址空间宿主"]
        INODE["struct inode (i_mapping 指向 i_data)"]
        AS["struct address_space (host 指回 inode)"]
        AOPS["struct address_space_operations (readpage / writepage / readpages)"]
        BDI["struct backing_dev_info (ra_pages 预读上限 / 回写能力)"]
        INODE -->|"i_mapping"| AS
        AS -->|"host"| INODE
        AS -->|"a_ops"| AOPS
        AS -->|"backing_dev_info"| BDI
    end

    subgraph S2["64 叉基数树与向上聚合标记"]
        ROOT["struct radix_tree_root (height=2, rnode)"]
        N1["Layer 1 radix_tree_node (slots[64], tags: DIRTY 位0置1)"]
        N2A["Layer 2 radix_tree_node (index 0..63, tags: DIRTY 位2置1)"]
        N2B["Layer 2 radix_tree_node (index 64..127, tags 全为 0 直接剪枝)"]
        AS -->|"page_tree"| ROOT
        ROOT -->|"rnode"| N1
        N1 -->|"slots[0] (高 6 bit)"| N2A
        N1 -->|"slots[1] (高 6 bit)"| N2B
    end

    subgraph S3["页缓存实体与页内 buffer_head 环形切片"]
        PAGE["struct page (index=2, PG_dirty=1, PG_private=1)"]
        BH0["buffer_head 0 (b_blocknr=100, BH_Uptodate)"]
        BH1["buffer_head 1 (b_blocknr=101, BH_Dirty)"]
        BH2["buffer_head 2 (b_blocknr=205, 非连续磁盘块)"]
        BH3["buffer_head 3 (b_blocknr=206, BH_Uptodate)"]
        FRAME["4KB 物理页帧数据区 (切片0 1KB | 切片1 1KB | 切片2 1KB | 切片3 1KB)"]

        N2A -->|"slots[2] (低 6 bit)"| PAGE
        PAGE -->|"mapping 指回"| AS
        PAGE -->|"private 指向首节点"| BH0
        BH0 -->|"b_this_page"| BH1
        BH1 -->|"b_this_page"| BH2
        BH2 -->|"b_this_page"| BH3
        BH3 -->|"b_this_page 闭环"| BH0
        BH0 -->|"b_data"| FRAME
        BH1 -->|"b_data + 1KB"| FRAME
        BH2 -->|"b_data + 2KB"| FRAME
        BH3 -->|"b_data + 3KB"| FRAME
    end
```

### 图 2：文件读取命中检测与自适应预读流水线

下面展示 `do_generic_mapping_read()` 在顺序读文件时，如何将页缓存查找与同步/异步预读编织成流水线。

```mermaid
flowchart TD
    START["VFS 读请求 do_generic_mapping_read (文件偏移 ppos)"]
    CALC["计算页索引 index = ppos 右移 PAGE_CACHE_SHIFT"]
    LOOKUP["find_get_page (读锁保护查基数树)"]
    HIT{"缓存页是否命中?"}

    SYNC_RA["page_cache_sync_readahead (触发同步预读窗口)"]
    ALLOC["ondemand_readahead 调用 get_init_ra_size / get_next_ra_size"]
    SUBMIT["ra_submit 调用 __do_page_cache_readahead (批量分配页并提交 BIO)"]
    MARK_SENTINEL["在窗口靠后位置标记 PG_readahead 哨兵页"]
    RELOOKUP["重新查找并 wait_on_page_locked 等待 I/O 完成"]

    CHECK_RA{"命中页是否带有 PG_readahead 标记?"}
    ASYNC_RA["page_cache_async_readahead (后台异步预读下一窗口并扩张 size)"]
    MARK_ACC["mark_page_accessed (更新 LRU 活跃度)"]
    COPY["copy_to_user 拷贝数据到用户缓冲区"]
    NEXT["推进偏移量继续读取下一页"]

    START --> CALC --> LOOKUP --> HIT
    HIT -->|"未命中 (Cache Miss)"| SYNC_RA --> ALLOC --> SUBMIT --> MARK_SENTINEL --> RELOOKUP --> MARK_ACC
    HIT -->|"命中 (Cache Hit)"| CHECK_RA
    CHECK_RA -->|"是 (撞上预读哨兵)"| ASYNC_RA --> MARK_ACC
    CHECK_RA -->|"否 (正常消费缓存)"| MARK_ACC
    MARK_ACC --> COPY --> NEXT
```

---

## 三、核心数据结构与源码切片精讲（Curated Code Tour）

### 切片 1：`struct address_space` 与 `address_space_operations`

**源码位置**：[`include/linux/fs.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/fs.h)（Linux `v2.6.24`）

```c
struct address_space {
	struct inode		*host;		/* 宿主：普通文件 inode 或 bdev 主 inode */
	struct radix_tree_root	page_tree;	/* 索引所有缓存页的 64 叉基数树根 */
	rwlock_t		tree_lock;	/* 保护 page_tree 的读写自旋锁 */
	unsigned int		i_mmap_writable;/* VM_SHARED 共享映射计数 */
	struct prio_tree_root	i_mmap;		/* 关联的普通虚拟内存区 (VMA) 优先搜索树 */
	struct list_head	i_mmap_nonlinear;/* 非线性映射 VMA 链表 */
	spinlock_t		i_mmap_lock;	/* 保护 i_mmap 的自旋锁 */
	unsigned int		truncate_count;	/* 文件截断顺序计数，防止截断与缺页竞态 */
	unsigned long		nrpages;	/* 当前缓存的物理页总数 */
	pgoff_t			writeback_index;/* 上次回写结束位置，下次由此续写 */
	const struct address_space_operations *a_ops; /* 与后备存储交互的方法表 */
	unsigned long		flags;		/* GFP 分配掩码 + 异步错误标志 (AS_EIO/AS_ENOSPC) */
	struct backing_dev_info *backing_dev_info; /* 后备块设备的预读上限与能力描述 */
	spinlock_t		private_lock;	/* 保护 private_list 的自旋锁 */
	struct list_head	private_list;	/* 文件系统私有脏元数据缓冲区链表 (如间接块) */
	struct address_space	*assoc_mapping;	/* 关联的块设备地址空间 */
} __attribute__((aligned(sizeof(long))));

struct address_space_operations {
	int (*writepage)(struct page *page, struct writeback_control *wbc);
	int (*readpage)(struct file *, struct page *);
	void (*sync_page)(struct page *);
	int (*writepages)(struct address_space *, struct writeback_control *);
	int (*set_page_dirty)(struct page *page);
	int (*readpages)(struct file *filp, struct address_space *mapping,
			struct list_head *pages, unsigned nr_pages);
	int (*write_begin)(struct file *, struct address_space *mapping,
			loff_t pos, unsigned len, unsigned flags,
			struct page **pagep, void **fsdata);
	int (*write_end)(struct file *, struct address_space *mapping,
			loff_t pos, unsigned len, unsigned copied,
			struct page *page, void *fsdata);
	int (*invalidatepage)(struct page *, unsigned long);
	int (*releasepage)(struct page *, gfp_t);
	ssize_t (*direct_IO)(int, struct kiocb *, const struct iovec *iov,
			loff_t offset, unsigned long nr_segs);
};
```

| 关键字段 / 方法 | 类型与职责 | 架构设计要点 |
| --- | --- | --- |
| `host` 与 `inode->i_mapping` | 宿主双向纽带 | 普通文件的 `address_space` 直接嵌入在 `inode->i_data` 中，`inode->i_mapping` 指向自身 `i_data`；而块设备文件则指向 `bdev` 伪文件系统的“主 inode”中的 `address_space`，确保多个设备节点共享同一份块设备缓存。 |
| `i_mmap` / `i_mmap_writable` | 反向映射（RMAP）桥梁 | 记录所有 `mmap` 映射了本文件的 VMA。当内存回收（Swap/Reclaim）想换出某个缓存页时，正是顺着 `page->mapping->i_mmap` 找到所有进程页表项并解除映射。 |
| `a_ops->readpages` / `writepages` | 整页批量 I/O 接口 | 现代文件系统（如 Ext3）通常不自己手写，而是直接委托给内核通用辅助函数 `mpage_readpages()` 与 `block_write_full_page()`，将相邻物理块合并为单个 `struct bio` 提交给块层。 |
| `write_begin` / `write_end` | 写操作两段式钩子 | Linux 2.6.24 新增，用于取代旧的 `prepare_write`/`commit_write`，专门照顾 Ext3 等日志文件系统在写数据前后包裹日志事务的需求，且不直接发起磁盘 I/O，只把页标脏。 |

> [!TIP]
> 切勿把 `struct address_space` 与进程的“虚拟地址空间（`mm_struct`）”混为一谈！`address_space` 是内核在 **内存页缓存** 与 **后备存储介质（文件/块设备/交换区）** 之间建立的抽象转换层，它的重要性堪比 `task_struct` 与 `inode`。

---

### 切片 2：64 叉基数树节点与页缓存插入/查找

**源码位置**：[`include/linux/radix-tree.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/radix-tree.h)、[`lib/radix-tree.c`](https://elixir.bootlin.com/linux/v2.6.24/source/lib/radix-tree.c) 与 [`mm/filemap.c`](https://elixir.bootlin.com/linux/v2.6.24/source/mm/filemap.c)（Linux `v2.6.24`）

```c
/* include/linux/radix-tree.h */
#define RADIX_TREE_MAX_TAGS 2
#define RADIX_TREE_MAP_SHIFT	(CONFIG_BASE_SMALL ? 4 : 6)
#define RADIX_TREE_MAP_SIZE	(1UL << RADIX_TREE_MAP_SHIFT) /* 默认 64 叉 */
#define RADIX_TREE_TAG_LONGS	\
	((RADIX_TREE_MAP_SIZE + BITS_PER_LONG - 1) / BITS_PER_LONG)

struct radix_tree_root {
	unsigned int		height;		/* 当前树高（不含叶子 page 本身） */
	gfp_t			gfp_mask;	/* 分配中间节点时的内存域标志 */
	struct radix_tree_node	*rnode;		/* 指向顶层节点（树高为 0 时直接指数据） */
};

/* lib/radix-tree.c */
struct radix_tree_node {
	unsigned int	height;		/* 自底向上的高度（1 表示直接挂 struct page） */
	unsigned int	count;		/* 当前非空 slots 计数，归零即回收节点 */
	struct rcu_head	rcu_head;	/* RCU 延迟释放句柄，支持无锁读 */
	void		*slots[RADIX_TREE_MAP_SIZE];
	unsigned long	tags[RADIX_TREE_MAX_TAGS][RADIX_TREE_TAG_LONGS];
};

/* mm/filemap.c : 页缓存核心查找与插入（精简锁与统计） */
struct page *find_get_page(struct address_space *mapping, unsigned long offset)
{
	struct page *page;

	read_lock_irq(&mapping->tree_lock); /* 2.6.24 中高并发路径亦逐步采用 RCU 保护 */
	page = radix_tree_lookup(&mapping->page_tree, offset);
	if (page)
		page_cache_get(page);       /* 命中则递增 page->_count 引用计数 */
	read_unlock_irq(&mapping->tree_lock);
	return page;
}

int add_to_page_cache(struct page *page, struct address_space *mapping,
		pgoff_t offset, gfp_t gfp_mask)
{
	int error = radix_tree_preload(gfp_mask & ~__GFP_HIGHMEM);
	if (error == 0) {
		write_lock_irq(&mapping->tree_lock);
		error = radix_tree_insert(&mapping->page_tree, offset, page);
		if (!error) {
			page_cache_get(page);
			SetPageLocked(page); /* 新页内容尚无效，加 PG_locked 防止并发读取 */
			page->mapping = mapping;
			page->index = offset;
			mapping->nrpages++;
		}
		write_unlock_irq(&mapping->tree_lock);
		radix_tree_preload_end();    /* 重新开启内核抢占 */
	}
	return error;
}
```

| 关键机制 | 实现方式 | 为什么这样设计？ |
| --- | --- | --- |
| **按 6-bit 切分索引** | 树高为 1 覆盖 `0..63`（256 KB）；树高为 2 覆盖 `0..4095`（16 MB）；树高为 6 覆盖 32 位全范围（16 TB）。 | 查找只做移位与数组寻址，指令数极少且无分支预测惩罚；小文件树高仅 1~2 层，大文件自动调用 `radix_tree_extend()` 动态拔高。 |
| **`tags[2][]` 向上聚合** | `tags[0]` = `PAGECACHE_TAG_DIRTY`，`tags[1]` = `PAGECACHE_TAG_WRITEBACK`。`radix_tree_tagged()` 只需检查顶层节点 `rnode->tags[tag]` 是否非零。 | `find_get_pages_tag()` 搜索脏页时，一次按字长（32/64 位）检测即可跳过整片干净子树，彻底告别全树扫描。 |
| **`radix_tree_preload()`** | 在拿 `tree_lock` 自旋锁之前，关闭抢占并向每 CPU 预分配池填充 `radix_tree_node`。 | 持有自旋锁期间严禁睡眠（不能触发慢速内存回收分配），预分配保证了持锁期间 `radix_tree_insert()` 即使扩展树高也不会因缺内存而失败或睡眠。 |
| **`SetPageLocked(page)`** | 插入新页时立刻置位 `PG_locked`，待磁盘 I/O 读完设置 `PG_uptodate` 后才 `unlock_page()`。 | 防止第二个进程在磁盘数据尚未读入完毕前，通过 `find_get_page()` 读到半成品脏数据（其他进程会通过 `wait_on_page_locked()` 优雅休眠等待）。 |

---

### 切片 3：页内切片 `struct buffer_head` 与自适应预读 `struct file_ra_state`

**源码位置**：[`include/linux/buffer_head.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/buffer_head.h)、[`fs/buffer.c`](https://elixir.bootlin.com/linux/v2.6.24/source/fs/buffer.c) 与 [`mm/readahead.c`](https://elixir.bootlin.com/linux/v2.6.24/source/mm/readahead.c)（Linux `v2.6.24`）

```c
/* include/linux/buffer_head.h */
struct buffer_head {
	unsigned long b_state;		/* 状态位图：BH_Uptodate / BH_Dirty / BH_Lock / BH_Mapped */
	struct buffer_head *b_this_page;/* 同一物理页内所有切片组成的单向环形链表 */
	struct page *b_page;		/* 指向所属的页缓存页描述符 */
	sector_t b_blocknr;		/* 该切片在底层块设备上的起始逻辑块号 */
	size_t b_size;			/* 块长度（如 1024 字节，最小 512 字节） */
	char *b_data;			/* 指向页帧内数据起始位置（高端内存时为页内偏移） */
	struct block_device *b_bdev;	/* 所属块设备描述符 */
	bh_end_io_t *b_end_io;		/* 块层 I/O 完成回调函数（如 end_buffer_async_read） */
	void *b_private;		/* 留给 b_end_io 或日志文件系统使用 */
	struct list_head b_assoc_buffers;/* 链接到 inode 的间接块元数据链表 */
	atomic_t b_count;		/* 引用计数 */
};

/* fs/buffer.c : 将一组新分配的 buffer_head 闭环挂载到物理页 */
void create_empty_buffers(struct page *page,
			unsigned long blocksize, unsigned long b_state)
{
	struct buffer_head *bh, *head, *tail;

	head = alloc_page_buffers(page, blocksize, 1); /* 从 bh_cachep slab 分配 */
	bh = head;
	do {
		bh->b_state |= b_state;
		tail = bh;
		bh = bh->b_this_page;
	} while (bh);
	tail->b_this_page = head;	/* 尾连头，形成环形单链表 */

	if (PageUptodate(page) || PageDirty(page)) {
		bh = head;
		do {
			if (PageDirty(page))
				set_buffer_dirty(bh);
			if (PageUptodate(page))
				set_buffer_uptodate(bh);
			bh = bh->b_this_page;
		} while (bh != head);
	}
	attach_page_buffers(page, head);/* 置位 PG_private，并设 page->private = head */
}

/* include/linux/fs.h : 每个打开的 struct file 独占的自适应预读窗口状态 */
struct file_ra_state {
	pgoff_t start;			/* 当前预读窗口起始页索引 */
	unsigned int size;		/* 当前预读窗口总页数 */
	unsigned int async_size;	/* 提前触发下一次异步预读的剩余页阈值 */
	unsigned int ra_pages;		/* 允许的最大预读页数（默认 32 页 = 128 KiB） */
	loff_t prev_pos;		/* 上一次 read() 结束的字节偏移，用于判断顺序性 */
};
```

**核心逻辑拆解**：
1. **`page->private` 与 `PG_private` 的协同**：内核通过 `page_has_buffers(page)`（本质是检查 `PG_private` 标志位）判断一页是否挂载了 `buffer_head`。当整页在磁盘上完全连续且整页读取时，Ext3 等文件系统直接走 `mpage_readpage()` 构造 `struct bio`，**甚至根本不需要分配 `buffer_head`**，把元数据开销降为零；只有遇到非连续块、文件空洞、局部修改，或通过 `sb_bread()` / `__getblk()` 单独读取超级块/inode 元数据块时，才会调用 `create_empty_buffers()` 挂上环形链表（同时 `__getblk()` 利用每 CPU 8 项的 `bh_lru` 数组加速热点元数据块查找）。
2. **`ondemand_readahead()` 的窗口自适应扩张**（位于 `mm/readahead.c`）：
   - 首次读取或缓存失效时，调用 `get_init_ra_size()` 根据本次请求页数分配初始窗口（例如请求 1 页则预读 4 页，请求 4 页则预读 16 页），并把 `async_size` 设为窗口内靠后的一段，在该分界页上打上 **`PG_readahead`** 标记。
   - 进程继续顺序读，撞上 `PG_readahead` 页时，立即调用 `page_cache_async_readahead()`，并通过 `get_next_ra_size()` 将窗口按 2 倍（小窗口可 4 倍）放大，直至触及 `ra_pages` 上限（不动点，通常 32 页）。
   - 如果进程突然变成随机读（不命中 `PG_readahead` 也不连续），窗口自动收窄或停止异步预读，避免“读放大”污染页缓存。

---

## 四、本机终端小观察（Zero-Setup Hands-on Peek）

无需 root 权限、无需编译内核，在任意 Linux 终端执行下面两组只读命令，就能直接透视当前内核的页缓存与脏页状态。

### 观察 1：查看页缓存、块缓冲区与脏页实时水位

```bash
free -h
grep -E "^(Cached|Buffers|Dirty|Writeback):" /proc/meminfo
```

典型输出示例：

```text
               total        used        free      shared  buff/cache   available
Mem:            58Gi       7.0Gi        39Gi       499Mi        13Gi        51Gi
Swap:           54Gi          0B        54Gi

Buffers:            3348 kB
Cached:         14094200 kB
Dirty:             38280 kB
Writeback:             0 kB
```

对照本课内核结构来读懂这四个数字：
- **`Cached`（14 GB）**：普通文件与目录的页缓存主体，挂在各自文件 `inode->i_mapping` 的基数树下。
- **`Buffers`（3.3 MB）**：块设备原始元数据缓冲区页（如超级块、块位图、inode 表），挂在 `bdev` 伪文件系统主 inode 的 `address_space` 下，挂载着 `buffer_head`。你会发现它比 `Cached` 小得多——这正是“缓存统一到页缓存”后的真实写照。
- **`Dirty` / `Writeback`**：分别对应页缓存基数树中打了 `PAGECACHE_TAG_DIRTY`（已改写待回写）和 `PAGECACHE_TAG_WRITEBACK`（正在落盘中）标记的页总量。

### 观察 2：亲眼见证页缓存热命中的数量级加速

挑选一个体积较大、近期未被读取过的系统可执行文件或库文件（例如 `/usr/bin/gcc` 或 `/usr/lib/x86_64-linux-gnu/libLLVM*`，或任意 50MB 以上的只读文件），连续两次将其读入 `/dev/null` 并计时：

```bash
# 找一个系统中 10MB 以上的可读文件，连续读取两次对比耗时
TARGET=$(find /usr/lib /usr/bin -maxdepth 3 -type f -size +10M -readable 2>/dev/null | head -n 1)
echo "测试文件: $TARGET ($(du -h "$TARGET" | cut -f1))"
time cat "$TARGET" > /dev/null
time cat "$TARGET" > /dev/null
```

典型现象：
- **第一次读取（冷缓存）**：触发大量 `Cache Miss` → `page_cache_sync_readahead` + `page_cache_async_readahead` 从磁盘将页读入基数树，耗时可能在 `30ms ~ 200ms`（机械硬盘可达秒级）。
- **第二次读取（热缓存）**：全部命中 `find_get_page()`，数据直接从 RAM 拷贝，耗时骤降至几毫秒，且期间无任何磁盘 I/O。

> [!NOTE]
> 在现代 64 位 Linux（4.20+）上，`/proc/meminfo` 的统计口径与 `free -h` 中的 `buff/cache` 概念与 Linux 2.6 一脉相承（只是新版 `free` 额外贴心地算出了包含可回收页缓存在内的 `available` 列）；内核内部则在 4.20 中将 `radix_tree` 演进为更易用的 `XArray`，但底层的 64 叉基数树结构与向上聚合的标记位图思想完全延续自 Linux 2.6。

---

## 五、双书伴读导航（Dual-Book Reading Guide）

- **主干必读**：《深入 Linux 内核架构》（PLKA）**第 16 章「页缓存和块缓存」**
  - `16.1 页缓存的结构` & `16.2 块缓存的结构`（必读：建立统一缓存与页内切片直觉，精读 **图 16-1 基数树** 与 **图 16-2 页与缓冲链接**）
  - `16.3 地址空间`（核心必读：`16.3.1 数据结构`、`16.3.2 页树`、`16.3.3 地址空间操作`，重点看 **图 16-3 地址空间全景**）
  - `16.4 页缓存的实现`（重点读 `16.4.1`、`16.4.2`、`16.4.4 对整页的操作`、`16.4.5 页缓存预读` 及 **图 16-4 / 16-6 预读窗口曲线**）
  - `16.5 块缓存的实现`（重点读 `16.5.1 数据结构`、`16.5.3.1 页和缓冲头的关联` 及 `16.5.4 独立的缓冲区` 的 `__getblk` / `__bread`）
- **初读可略过**：
  - `16.3.3` 中 `get_xip_page`、`migratepage`、`launder_page` 等冷门回调说明；
  - `16.5.3` 中 `__block_write_full_page` 三次遍历链表的边角错误处理细节；
  - 附录 C 中基数树全部底层的位运算源码实现（先掌握 6-bit 切片与向上聚合原理即可）。
- **底层补漏**：《深入理解 Linux 内核（第 3 版）》（ULK3）**第 15 章「页高速缓存」**
  - 重点精读「`address_space` 对象」（清晰解释了普通文件 inode 与 `bdev` 主 inode 的映射差异）、「基树」（**表 15-3** 给出了 32 位下树高 0~6 与最大文件长度 0B~16TB 的精确对应）、「基树的标记」以及「把块存放在页高速缓存中」（**图 15-2** 非常直观地画出了 4 块缓冲区页与 `b_this_page`/`b_page`/`b_data` 的关系）。

---

## 六、自测思考题（Checkpoints）

### 思考题 1：缓存统一后，页缓存里还会出现同一磁盘块的“两份拷贝”吗？
早期 Linux 分离 Page Cache 和 Buffer Cache 会引发双份拷贝与一致性灾难。Linux 2.6 统一为页缓存后，如果进程 A 通过普通文件 `/data/a.txt` 读取了某 4KB 数据，同时进程 B（例如 `dd if=/dev/sda1`）直接读取该文件所在的底层分区块设备文件，页缓存中会出现几份拷贝？为什么内核允许这种情况？

<details>
<summary>💡 点击展开参考解析</summary>

页缓存中会同时存在 **两份独立的物理页拷贝**！

1. **原因**：页缓存的索引键是 `(address_space, index)` 而不是物理磁盘块号。进程 A 读普通文件时，缓存页挂在 `/data/a.txt` 对应 `inode->i_data` 的 `address_space` 基数树下；进程 B 直接读 `/dev/sda1` 时，缓存页挂在 `bdev` 伪文件系统主 inode 的 `address_space` 基数树下。二者属于不同的 `address_space` 宿主，因此各自拥有独立的 `struct page`。
2. **为什么不强行去重**：普通文件的一页对应的底层磁盘块可能是碎片化、不连续的，且文件页偏移与分区逻辑块号没有固定线性关系；要在两者间强行按物理扇区去重，会导致极高的锁开销和复杂度。而文件系统正常挂载运行时，用户态本就不应该直接绕过文件系统去写底层块设备（这也是为什么 `fsck` 要求卸载或只读挂载分区）。

</details>

### 思考题 2：为什么 `add_to_page_cache()` 必须在拿自旋锁之前调用 `radix_tree_preload()`？
观察切片 2 中的 `add_to_page_cache()`：它先调用 `radix_tree_preload()`，再调用 `write_lock_irq(&mapping->tree_lock)`，最后 `radix_tree_preload_end()`。如果把 `radix_tree_preload()` 删掉，直接让 `radix_tree_insert()` 在持锁期间按需从 slab 分配 `radix_tree_node`，会引发什么严重后果？

<details>
<summary>💡 点击展开参考解析</summary>

会导致 **持锁睡眠引发死锁（或内核 panic）**，或导致不必要的插入失败：

1. **自旋锁上下文禁止睡眠**：`mapping->tree_lock` 是读写自旋锁（且关本地中断）。如果持锁期间内存紧张，普通的 `GFP_KERNEL` 分配会触发直接内存回收（Direct Reclaim）并可能睡眠调度，这在持有自旋锁时是绝对禁止的内核致命错误。
2. **退而求其次用 `GFP_ATOMIC` 的缺陷**：如果在持锁期间改用不可睡眠的 `GFP_ATOMIC`，一旦原子内存池耗尽，即使系统通过回收页缓存完全可以腾出内存，插入也会直接报 `-ENOMEM` 失败。
3. **`radix_tree_preload()` 的巧妙解法**：它在**拿锁之前**允许按调用者指定的 `gfp_mask` 正常睡眠回收内存，把本次插入最坏情况下（树高扩展到最大）所需的若干个 `radix_tree_node` 预先塞进当前 CPU 的每 CPU 缓存池 `radix_tree_preloads`，同时关闭内核抢占（防止被切到其他 CPU）。这样进入临界区后，如果正常分配失败，可直接从每 CPU 预留池零等待取出节点，既绝不睡眠，又保证了插入成功。

</details>

### 思考题 3：既然 `struct bio` 已经取代 `buffer_head` 成为块层 I/O 标准，为什么不彻底删掉 `buffer_head`？
Linux 2.6 引入了更轻量的 `struct bio` 来执行块设备传输，并且 `mpage_readpages()` 甚至可以在不创建 `buffer_head` 的情况下直接完成整页读取。那 `buffer_head` 存在的不可替代价值是什么？

<details>
<summary>💡 点击展开参考解析</summary>

`struct bio` 描述的是**“一次正在进行的磁盘 I/O 传输请求”**，它是短暂的、面向传输通道的；而 `struct buffer_head` 描述的是**“内存中一个小于页长的磁盘块切片的长期映射与脏状态缓存”**。它有三个不可替代的作用：

1. **缓存“页内切片 → 磁盘物理块”的映射关系**：当文件系统块大小（如 1KB）小于内存页（4KB），或文件块在磁盘上不连续/存在空洞时，`buffer_head` 缓存了 `b_blocknr` 和 `BH_Mapped`，下次读写无需再重复调用文件系统的 `get_block()` 解析间接块。
2. **细粒度局部脏标记与回写**：当进程只修改了 4KB 页中的 100 字节时，借助 `buffer_head` 上的 `BH_Dirty`，回写时可以只写回对应的那个 1KB 块，避免放大写流量。
3. **高效承载文件系统元数据小块操作**：超级块、块组描述符、inode 位图、日志块等元数据天然按单个文件系统块操作，通过 `sb_bread()` / `__getblk()` + `bh_lru` 直接按块索引非常轻便。

</details>

---

> 📚 **课程导航**：[上一课：15-2 高分辨率定时器与无滴答](../ch15-time-management/15-2-hrtimer-and-tickless.md) | [返回总目录](../../README.md) | [下一课：17-1 脏页回写与数据同步](../ch17-data-synchronization/17-1-pdflush-and-fsync.md)

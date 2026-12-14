> 📚 **课程导航**：[上一课：08-3 open/read/write 桥接层](../ch08-vfs/08-3-vfs-open-read-write.md) | [返回总目录](../../README.md) | [下一课：09-2 Ext3 日志文件系统](./09-2-ext3-journaling-jbd.md)

# 09-1 Ext2 磁盘布局美学：块组（Block Group）、位图与三级间接块寻址

> ⏱️ **预计阅读时间**：25 分钟 | 🐧 **内核版本基准**：Linux 2.6.24（辅以 2.6.11 磁盘寻址剖析） | 🔑 **核心关键词**：`Block Group`、`ext2_super_block`、`ext2_group_desc`、`i_block[15]`、三级间接寻址、`ext2_inode_info`、红黑树预留窗口

在上一章，我们看到了 VFS（虚拟文件系统）如何用 `super_block`、`inode`、`dentry`、`file` 四大对象在内存中织出一张统一的文件访问大网。但内存断电即失，VFS 本身并不管字节究竟怎么落盘。从本章开始，我们下沉到 Linux 最具代表性的原生磁盘文件系统——**Ext2**，看看它如何把抽象的文件树，优雅地安放在冰冷的线性扇区阵列上。

---

## 一、核心矛盾与设计取舍（Why Before How）

设计一个基于机械硬盘（HDD）的块文件系统，最绕不开三个经典矛盾。理解了这三个矛盾的“朴素方案为何会翻车”，Ext2 的每一处磁盘布局都会变得顺理成章。

### 矛盾 1：元数据放盘头、数据放盘尾？——磁头往返寻道灾难

- **朴素方案（早期 Minix / 经典教学布局）**：把整个分区切成两半——最前面统一放超级块、位图和所有 inode，后面全部放数据块。
- **工程痛点**：
  1. **剧烈的长距离寻道**：机械硬盘的磁头移动耗时高达毫秒级。每次打开并读写一个位于分区后半段的文件，磁头都要先跑到盘头读 inode，再狂奔到盘尾读写数据块，更新 `mtime` 时又要跑回盘头写 inode，I/O 吞吐量断崖式暴跌。
  2. **单点灾难**：整个分区只有一个超级块，一旦对应扇区出现坏道，整块磁盘的文件系统结构瞬间变成天书。
- **Ext2 的取舍——块组（Block Group）分治**：
  借鉴 BSD FFS（Fast File System）的柱面组思想，Ext2 在保留分区最开头的引导块（Boot Block）后，把剩余空间横切成若干个等大的**块组**。每个块组都是一个“微缩文件系统”，自带本地的**块位图、inode 位图、inode 表和数据块**。分配器尽量把同一目录下的文件及其数据块聚合在**同一个块组**内，大幅缩短磁头寻道距离。同时，核心的**超级块**与**组描述符表**会在多个块组中保留冗余副本（启用 `sparse_super` 稀疏超级块特性后，仅在块组 `0`、`1` 及 `3`、`5`、`7` 的幂次编号块组中备份，兼顾容灾与空间开销）。

### 矛盾 2：inode 里怎么记录文件占用了哪些块？——空间浪费 vs 随机访问

- **朴素方案 A（固定大数组）**：在每个 inode 中预留 10 万个块号。结果磁盘上 90% 的小配置文件只有几 KB，inode 表自身却膨胀到吞噬大半个硬盘。
- **朴素方案 B（纯链表，类似 FAT）**：每个块指向下一个块。虽然节省 inode 空间，但想随机 `lseek()` 到一个大文件的第 10000 块，必须沿着链表顺序读盘 10000 次，随机读性能灾难。
- **Ext2 的取舍——`i_block[15]` 多级混合索引**：
  磁盘上的 `struct ext2_inode` 固定为紧凑的 **128 字节**，内部的块指针数组 `i_block[15]` 采用非对称设计：**12 个直接指针 + 1 个一级间接 + 1 个二级间接 + 1 个三级间接指针**。
  - **小文件极速**：以常见的 4 KiB 块为例，12 个直接块覆盖 `48 KiB`，绝大多数配置文件与源码文件 **0 次额外间接块读盘**即可直达数据。
  - **大文件平滑扩展**：每个块号占 4 字节，一个 4 KiB 间接块可容纳 `4096 / 4 = 1024` 个块号：
    - 一级间接：再覆盖 `1024 * 4 KiB = 4 MiB`；
    - 二级间接：再覆盖 `1024^2 * 4 KiB = 4 GiB`；
    - 三级间接：理论上再覆盖 `1024^3 * 4 KiB = 4 TiB`（受 32 位块号与文件系统上限约束，Linux 2.6 下 4 KiB 块单文件上限为 `2 TiB`）。

### 矛盾 3：多进程并发写文件如何抗碎片？——硬分配 vs 软预留

- **朴素方案**：文件每追加 1 个块，就去块位图里找 1 个空闲位并立即分配。当多个进程同时向不同文件追加写日志时，它们的数据块会在磁盘上像洗牌一样交替穿插，造成严重的外碎片。
- **Ext2 2.6.24 的取舍——红黑树预留窗口（Reservation Window）**：
  早期 Ext2（如 2.6.11）采用直接预分配最多 8 个物理块的做法；而在 Linux 2.6.24 中，Ext2 反向移植了 Ext3 的**预留窗口**机制：所有活跃写入文件的预留区间挂在 `ext2_sb_info->s_rsv_window_root` 红黑树上，内核保证不同文件的窗口互不重叠。这只是一种**内存级的软预约**（不会在磁盘位图中提前置位），既能让并发写入的块各自连续排列，又能在磁盘空间吃紧时随时撤销预留，绝不降低空间利用率。

---

## 二、全景可视化图解（Mermaid Visual Map）

### 图 1：Ext2 磁盘块组布局与内存 VFS 桥接拓扑

下面这张图展示了 Ext2 从磁盘扇区到内核内存的完整映射：磁盘按块组切分，内存侧则由 `ext2_sb_info` 缓存超级块与组描述符表，由 `ext2_inode_info` 反向包裹 VFS `struct inode`。

```mermaid
flowchart TD
    subgraph DISK["磁盘分区线性视图 (Ext2 Partition)"]
        BOOT["引导块 (Boot Block, 1024 B)"]
        BG0["块组 0 (主超级块 + 主组描述符)"]
        BG1["块组 1 (备份超级块)"]
        BGN["块组 N (稀疏备份或无备份)"]
        BOOT --- BG0 --- BG1 --- BGN
    end

    subgraph GROUP0["块组 0 内部结构 (Block Group 0)"]
        SB["超级块 (1024 B, ext2_super_block)"]
        GDT["组描述符表 (k 块, ext2_group_desc 数组)"]
        BBM["数据块位图 (1 块, 每 bit 管 1 块)"]
        IBM["inode 位图 (1 块, 每 bit 管 1 inode)"]
        IT["inode 表 (n 块, ext2_inode 数组)"]
        DATA["数据块区 (m 块, 文件内容与间接块)"]
        SB --> GDT --> BBM --> IBM --> IT --> DATA
    end

    BG0 -.->|"展开内部"| SB

    subgraph MEM["内核内存 VFS 桥接视图 (RAM)"]
        VFS_SB["VFS struct super_block"]
        EXT2_SB["struct ext2_sb_info (s_fs_info)"]
        SB_BH["s_sbh / s_es (指向超级块缓冲区)"]
        GDT_BH["s_group_desc[] (组描述符缓冲区数组)"]
        RSV_TREE["s_rsv_window_root (预留窗口红黑树)"]

        EXT2_INODE["struct ext2_inode_info (slab 分配)"]
        VFS_INODE["内嵌 struct inode vfs_inode"]
        ALLOC_INFO["i_block_alloc_info (指向本文件预留窗口)"]

        VFS_SB -->|"s_fs_info"| EXT2_SB
        EXT2_SB --> SB_BH
        EXT2_SB --> GDT_BH
        EXT2_SB --> RSV_TREE

        EXT2_INODE --> VFS_INODE
        EXT2_INODE -->|"i_block_alloc_info"| ALLOC_INFO
        ALLOC_INFO -.->|"rsv_node 挂入"| RSV_TREE
    end

    SB_BH -.->|"buffer_head 映射"| SB
    GDT_BH -.->|"buffer_head 映射"| GDT
    EXT2_INODE -.->|"加载磁盘元数据"| IT
```

### 图 2：`i_block[15]` 三级间接寻址与 `ext2_get_blocks()` 执行流程

当 VFS 需要读写文件内第 `iblock` 个逻辑块时，Ext2 通过 `ext2_block_to_path()` 在纯内存中算出寻址路径，再由 `ext2_get_branch()` 沿指针链逐级下钻。

```mermaid
flowchart LR
    subgraph IBLOCK["ext2_inode.i_block[15] 混合索引结构"]
        D0["i_block[0..11] (12 个直接块指针)"]
        I1["i_block[12] (一级间接指针)"]
        I2["i_block[13] (二级间接指针)"]
        I3["i_block[14] (三级间接指针)"]

        D0 -->|"0 次额外读盘"| DB0["数据块 (0 ~ 11)"]
        I1 -->|"1 次间接读"| IND1["一级间接块 (1024 项)"]
        IND1 --> DB1["数据块 (12 ~ 1035)"]
        I2 -->|"2 次间接读"| IND2A["二级间接块"] --> IND2B["一级间接块"] --> DB2["数据块 (最高 4 GiB)"]
        I3 -->|"3 次间接读"| IND3A["三级间接块"] --> IND3B["二级间接块"] --> IND3C["一级间接块"] --> DB3["数据块 (最高 2 TiB)"]
    end

    subgraph FLOW["ext2_get_blocks() 核心执行链路"]
        START["VFS 调用 ext2_get_block()"]
        PATH["ext2_block_to_path() 纯算术计算 offsets[4]"]
        BRANCH["ext2_get_branch() 沿链 sb_bread() 读取间接块"]
        CHECK{"partial == NULL ? (块已存在)"}
        HIT["直接映射 bh_result 返回"]
        MISS{"create == 1 ? (写操作需要分配)"}
        HOLE["文件洞: 返回未映射 bh (读作全 0)"]
        GOAL["ext2_find_goal() 选定理想物理块"]
        ALLOC["ext2_alloc_branch() 借助预留窗口分配块"]
        SPLICE["ext2_splice_branch() 挂接新分支到间接链"]

        START --> PATH --> BRANCH --> CHECK
        CHECK -->|"是"| HIT
        CHECK -->|"否"| MISS
        MISS -->|"否 (读)"| HOLE
        MISS -->|"是 (写)"| GOAL --> ALLOC --> SPLICE --> HIT
    end
```

---

## 三、核心数据结构与源码切片精讲（Curated Code Tour）

### 切片 1：磁盘布局核心结构体——`ext2_group_desc` 与 `ext2_inode`

源码位置：[`include/linux/ext2_fs.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/ext2_fs.h)

```c
/* 块组描述符：固定 32 字节，全部分区的组描述符紧密排成一个表 */
struct ext2_group_desc {
	__le32	bg_block_bitmap;	/* 本组数据块位图所在的物理块号 */
	__le32	bg_inode_bitmap;	/* 本组 inode 位图所在的物理块号 */
	__le32	bg_inode_table;		/* 本组 inode 表起始物理块号 */
	__le16	bg_free_blocks_count;	/* 本组空闲数据块计数 */
	__le16	bg_free_inodes_count;	/* 本组空闲 inode 计数 */
	__le16	bg_used_dirs_count;	/* 本组已分配目录数（供 Orlov 分配器均衡用） */
	__le16	bg_pad;
	__le32	bg_reserved[3];
};

#define	EXT2_NDIR_BLOCKS	12
#define	EXT2_IND_BLOCK		EXT2_NDIR_BLOCKS
#define	EXT2_DIND_BLOCK		(EXT2_IND_BLOCK + 1)
#define	EXT2_TIND_BLOCK		(EXT2_DIND_BLOCK + 1)
#define	EXT2_N_BLOCKS		(EXT2_TIND_BLOCK + 1)	/* 总计 15 个块指针 */

/* 磁盘上的 inode：默认固定 128 字节 */
struct ext2_inode {
	__le16	i_mode;		/* 文件类型与 POSIX 权限位 */
	__le16	i_uid;		/* 所有者 UID 低 16 位（高 16 位藏在 osd2 中） */
	__le32	i_size;		/* 文件逻辑长度（字节，大文件高 32 位借用 i_dir_acl） */
	__le32	i_atime;	/* 最近访问时间 */
	__le32	i_ctime;	/* inode 元数据最近修改时间 */
	__le32	i_mtime;	/* 文件内容最近修改时间 */
	__le32	i_dtime;	/* 文件删除时间 */
	__le16	i_gid;		/* 组 ID 低 16 位 */
	__le16	i_links_count;	/* 硬链接计数 */
	__le32	i_blocks;	/* 实际占用的 512 字节扇区数（注意单位恒为 512B！） */
	__le32	i_flags;	/* 扩展标志，如 EXT2_IMMUTABLE_FL 不可修改 */
	union { /* osd1: 特定于 OS 的扩展联合 */ } osd1;
	__le32	i_block[EXT2_N_BLOCKS];	/* 15 个块号指针（短符号链接直接复用这 60 字节！） */
	__le32	i_generation;	/* 文件版本号（供 NFS 校验） */
	__le32	i_file_acl;	/* 扩展属性 / ACL 块号 */
	__le32	i_dir_acl;	/* 普通文件借用此字段作 i_size_high，突破 4 GiB 限制 */
	__le32	i_faddr;	/* 碎片地址（未启用） */
	union { /* osd2: Linux 下包含 l_i_uid_high 与 l_i_gid_high */ } osd2;
};
```

**关键工程细节拆解**：
- **为什么全用 `__le32` / `__le16`？** 磁盘镜像可能从 x86（小端）拔下来插到 SPARC/PowerPC（大端）机器上读取。Ext2 强制磁盘格式统一采用**小端序**，内存读取时通过 `le32_to_cpu()` 转换（在 x86 上直接编译为空操作，零开销）。
- **快速符号链接（Fast Symlink）的巧思**：如果一个符号链接的目标路径长度 `<= 60` 字节，Ext2 压根不分配数据块，而是直接把路径字符串塞进 `i_block[15]` 占用的 `15 * 4 = 60` 字节空间里，读取符号链接零额外 I/O！
- **目录项的“原地跳删”**：目录本身也是普通数据块，存放变长的 `struct ext2_dir_entry_2`（4 字节对齐）。删除某个文件时，Ext2 不必搬移后面的目录项，只需把被删项的 `inode` 置 `0`，并把前一项的 `rec_len` 加上被删项的长度，遍历时直接跨过即可。

---

### 切片 2：内存桥接与预留窗口——`ext2_inode_info` 与红黑树节点

源码位置：[`fs/ext2/ext2.h`](https://elixir.bootlin.com/linux/v2.6.24/source/fs/ext2/ext2.h) 与 [`include/linux/ext2_fs_sb.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/ext2_fs_sb.h)

```c
/* fs/ext2/ext2.h: 内存中的 Ext2 私有 inode，反向包裹 VFS 通用 inode */
struct ext2_inode_info {
	__le32	i_data[15];		/* 磁盘 i_block[15] 的内存缓存副本 */
	__u32	i_flags;
	__u32	i_block_group;		/* 本 inode 所属的块组编号，分配数据块时的首选组 */
	/* 块预留窗口信息：写文件时按需分配，避免只读文件浪费内存 */
	struct ext2_block_alloc_info *i_block_alloc_info;
	__u32	i_dir_start_lookup;
	struct rw_semaphore xattr_sem;
	struct mutex truncate_mutex;
	struct inode	vfs_inode;	/* 关键：直接内嵌 VFS 通用 struct inode！ */
};

static inline struct ext2_inode_info *EXT2_I(struct inode *inode)
{
	return container_of(inode, struct ext2_inode_info, vfs_inode);
}

/* include/linux/ext2_fs_sb.h: 预留窗口数据结构 */
struct ext2_reserve_window {
	ext2_fsblk_t	_rsv_start;	/* 预留区间起始物理块号 */
	ext2_fsblk_t	_rsv_end;	/* 预留区间结束物理块号（或为 0 表示空窗口） */
};

struct ext2_reserve_window_node {
	struct rb_node	rsv_node;	/* 挂入 ext2_sb_info->s_rsv_window_root 红黑树 */
	__u32		rsv_goal_size;	/* 期望预留窗口大小（最大 EXT2_MAX_RESERVE_BLOCKS） */
	__u32		rsv_alloc_hit;	/* 在预留窗口内成功命中的分配次数统计 */
	struct ext2_reserve_window rsv_window;
};

struct ext2_block_alloc_info {
	struct ext2_reserve_window_node rsv_window_node;
	__u32		last_alloc_logical_block;	/* 上次分配的文件内逻辑块号 */
	ext2_fsblk_t	last_alloc_physical_block;	/* 上次分配的磁盘物理块号 */
};
```

| 结构体 / 字段 | 所在位置 | 核心作用 |
| --- | --- | --- |
| `ext2_inode_info.vfs_inode` | 内存（`ext2_inode_cachep` slab） | 通过 `container_of` 实现“面向对象继承”，一次 slab 分配同时得到 VFS `inode` 与 Ext2 私有字段 |
| `ext2_inode_info.i_block_group` | 内存 | 记住本文件所属块组，新写数据块优先就近分配在同一块组，减少磁头寻道 |
| `ext2_sb_info.s_rsv_window_root` | 内存（挂载期间常驻） | 红黑树树根，按物理块号有序组织全部分区所有活跃文件的预留窗口，保证互不重叠 |
| `last_alloc_logical/physical_block` | `ext2_block_alloc_info` | 判断新写入是否顺序紧跟上次写入；若是，则直接把 `last_alloc_physical_block + 1` 设为 `goal` |

---

### 切片 3：纯内存算术寻址——`ext2_block_to_path()`

源码位置：[`fs/ext2/inode.c`](https://elixir.bootlin.com/linux/v2.6.24/source/fs/ext2/inode.c)

```c
static int ext2_block_to_path(struct inode *inode,
			long i_block, int offsets[4], int *boundary)
{
	int ptrs = EXT2_ADDR_PER_BLOCK(inode->i_sb);        /* 每块能装多少个块号，4KiB块为 1024 */
	int ptrs_bits = EXT2_ADDR_PER_BLOCK_BITS(inode->i_sb); /* 对应移位位数，1024 即 10 */
	const long direct_blocks = EXT2_NDIR_BLOCKS,        /* 12 */
		indirect_blocks = ptrs,                     /* 1024 */
		double_blocks = (1 << (ptrs_bits * 2));     /* 1024 * 1024 = 1,048,576 */
	int n = 0;
	int final = 0;

	if (i_block < 0) {
		ext2_warning(inode->i_sb, "ext2_block_to_path", "block < 0");
	} else if (i_block < direct_blocks) {
		/* 0 ~ 11：直接块，路径深度 n = 1 */
		offsets[n++] = i_block;
		final = direct_blocks;
	} else if ((i_block -= direct_blocks) < indirect_blocks) {
		/* 一级间接：先走 i_block[12]，再在间接块内取偏移，深度 n = 2 */
		offsets[n++] = EXT2_IND_BLOCK;
		offsets[n++] = i_block;
		final = ptrs;
	} else if ((i_block -= indirect_blocks) < double_blocks) {
		/* 二级间接：i_block[13] -> 高 10 位索引 -> 低 10 位索引，深度 n = 3 */
		offsets[n++] = EXT2_DIND_BLOCK;
		offsets[n++] = i_block >> ptrs_bits;
		offsets[n++] = i_block & (ptrs - 1);
		final = ptrs;
	} else if (((i_block -= double_blocks) >> (ptrs_bits * 2)) < ptrs) {
		/* 三级间接：i_block[14] -> 拆成三段 10 位索引，深度 n = 4 */
		offsets[n++] = EXT2_TIND_BLOCK;
		offsets[n++] = i_block >> (ptrs_bits * 2);
		offsets[n++] = (i_block >> ptrs_bits) & (ptrs - 1);
		offsets[n++] = i_block & (ptrs - 1);
		final = ptrs;
	} else {
		ext2_warning(inode->i_sb, "ext2_block_to_path", "block > big");
	}
	if (boundary)
		*boundary = final - 1 - (i_block & (ptrs - 1));
	return n;
}
```

**代码精读要点**：
1. **零 I/O 纯位移运算**：整个函数不碰磁盘，仅利用“每块指针数 `ptrs` 必为 2 的幂”这一性质，把除法和取模全部替换成右移（`>>`）和按位与（`&`），把文件逻辑块号 `i_block` 精准翻译成长度为 `1~4` 的导航坐标 `offsets[]`。
2. **`*boundary` 的隐藏优化**：`boundary` 记录当前块距离本间接块末尾还剩多少槽位；当 `boundary == 0` 时，说明下一个逻辑块将跨入新的间接块，提示上层 I/O 调度器提前预读元数据块。
3. **后续接力**：拿到 `offsets[]` 和深度 `n` 后，`ext2_get_branch()` 沿着 `offsets[0..n-1]` 逐层调用 `sb_bread()` 读取间接块（缓存于 Page Cache 中）。如果中途发现某个槽位为 `0`，说明目标块尚未分配——读操作直接当作**文件洞**返回全 0，写操作则调用 `ext2_alloc_branch()` 申请新块并由 `ext2_splice_branch()` 拼接到间接链上。

---

## 四、本机终端小观察（Zero-Setup Hands-on Peek）

无需 `root` 权限、无需挂载分区，我们可以直接在 `/tmp` 下生成一个 10 MiB 的空镜像文件，将其格式化为真正的 Ext2 文件系统，然后用 `dumpe2fs` 透视它的超级块和块组布局：

```bash
dd if=/dev/zero of=/tmp/demo_ext2.img bs=1M count=10 2>/dev/null \
  && /sbin/mke2fs -t ext2 -F /tmp/demo_ext2.img >/dev/null 2>&1 \
  && /sbin/dumpe2fs /tmp/demo_ext2.img 2>/dev/null | head -n 52 \
  && rm -f /tmp/demo_ext2.img
```

**典型输出节选**：

```text
Filesystem magic number:  0xEF53
Filesystem revision #:    1 (dynamic)
Filesystem features:      ext_attr resize_inode dir_index filetype sparse_super large_file
Filesystem state:         clean
Inode count:              2560
Block count:              10240
Reserved block count:     512
First block:              1
Block size:               1024
Blocks per group:         8192
Inodes per group:         1280
Inode blocks per group:   320
First inode:              11
Inode size:               256

组 0：(块 1-8192)
  主 超级块位于 1，组描述符位于 2-2
  保留的 GDT 块位于 3-41
  块位图位于 42 (+41)
  inode 位图位于 43 (+42)
  inode 表位于 44-363 (+43)
  7815 个可用块，1269 个可用 inode，2 个目录
组 1：(块 8193-10239)
  备份 超级块位于 8193，组描述符位于 8194-8194
  块位图位于 8234 (+41)
```

把输出里的几个数字和我们刚学的内核结构一一对号入座：
- `Magic number: 0xEF53`：正是 `EXT2_SUPER_MAGIC`。
- `Block size: 1024` 且 `Blocks per group: 8192`：因为 1 块位图固定只占 1 个数据块，`1024 字节 * 8 bit = 8192`，所以每组最多管 8192 个块！10 MiB（10240 块）自然被切成 **组 0**（8192 块）和 **组 1**（2047 块）。
- `Reserved block count: 512`：正好是总块数 `10240` 的 **5%**（`s_r_blocks_count`），默认留给 `root` 用户的“救命粮”，防止磁盘写满导致管理员无法登录。
- `First block: 1`：当块大小为 1024 字节时，块 0 留作引导扇区，块 1 存放主超级块（若块大小为 4096 字节，引导区和超级块共处块 0 内，`First block` 为 `0`）。

> [!NOTE]
> 现代 Linux 发行版的 `mke2fs` 默认将 `Inode size` 设为 `256` 字节（并预留了 `Reserved GDT blocks` 支持在线扩容），而 Linux 2.6 时期默认是 `128` 字节。你可以通过给 `mke2fs` 加上 `-I 128` 参数来复现经典的 128 字节布局，核心块组与间接寻址原理完全一致。

---

## 五、双书伴读导航（Dual-Book Reading Guide）

- **主干必读**（《深入 Linux 内核架构》）：
  - **第 9 章 9.1 简介 & 9.2.1 物理结构**：重点看图 9-2（块组结构）、图 9-4（多级间接）与表 9-1（不同块长下的最大文件长度）。
  - **第 9 章 9.2.2 数据结构**：精读 `ext2_super_block` 的特性位图分级（`compat` / `ro_compat` / `incompat`）、`ext2_group_desc`、`ext2_inode`、`ext2_sb_info` 以及“预分配”小节（图 9-7）。
  - **第 9 章 9.2.4.2 读取并产生数据块和间接块**：对照图 9-9、图 9-10 理解 `ext2_get_blocks` → `ext2_block_to_path` → `ext2_get_branch` → `ext2_try_to_allocate_with_rsv` 的完整链路。
- **初读可略过**：
  - 9.2.3 创建文件系统（`mke2fs` 工具内部流程）与 9.2.4.1 装载选项解析细节；
  - Orlov 目录分配器中 `s_debts` 数组的启发式微调公式，以及扩展属性（xattr）/ ACL 块内部排序细节，留待需要时查阅即可。
- **底层补漏**（《深入理解 Linux 内核（第3版）》）：
  - **第 18 章“Ext2 磁盘数据结构”与“Ext2 的内存数据结构”**：对照表 18-6（磁盘结构 vs 内存结构 vs 缓存模式）和图 18-4（`ext2_sb_info` 与 `buffer_head` 的指针关系），一目了然。
  - **第 18 章“数据块寻址”与“文件的洞”**：表 18-11 精确列出了 1K/2K/4K 块长下各级间接寻址的文件大小上界，图 18-6 直观演示了稀疏文件（file hole）如何实现“大 `i_size`、小 `i_blocks`”。

---

## 六、自测思考题（Checkpoints）

### 思考题 1：为什么 Ext2 的单个块组最大容量被块大小死死锁死？
以 4 KiB 块为例，为什么 Ext2 一个块组最多只能包含 `32768` 个块（即 `128 MiB`）？如果设计者当初允许块位图跨越多个数据块，会带来什么连锁问题？

<details>
<summary>💡 点击展开参考解析</summary>

1. **硬性约束来源**：Ext2 规定每个块组的**数据块位图（Block Bitmap）必须且只能存放在 1 个单独的数据块中**。对于 4 KiB（`4096` 字节）的块，总比特数为 `4096 * 8 = 32768` bit，因此单组最多管理 `32768` 个块（`32768 * 4 KiB = 128 MiB`）。同理，1 KiB 块每组最多管 `8192` 块（`8 MiB`）。
2. **为何不让位图跨多块**：
   - `struct ext2_group_desc` 中只用了一个 32 位字段 `bg_block_bitmap` 指向位图块号，单块设计让位图读写恰好对应一次块设备 I/O（一个 `buffer_head`）和一把块组级锁，实现极其紧凑高效；
   - 块组太大反而会削弱局部性（同一块组内磁头寻道范围变大）；如果真的需要管理超大容量分区且减少块组数量，Ext4 后来是通过 `flex_bg`（把多个块组的元数据聚合存放）而不是拉长单块位图来解决的。

</details>

### 思考题 2：稀疏文件（File Hole）的 `i_size` 与 `i_blocks` 为何会“货不对板”？
如果用户执行 `dd if=/dev/zero of=/tmp/hole bs=1 count=1 seek=1048576`，生成的 `/tmp/hole` 逻辑大小约 1 MiB，但磁盘实际只占了 1 个数据块。请问 Ext2 在 `ext2_inode` 中是如何记录这种状态的？当进程从头顺序读取这个文件时，内核会去读磁盘吗？

<details>
<summary>💡 点击展开参考解析</summary>

1. **双字段分离记录**：`i_size` 记录的是文件逻辑长度（约 `1048577` 字节），而 `i_blocks` 记录的是**实际已分配给文件的 512 字节扇区数**（假设块大小为 4 KiB，只分配了末尾 1 个数据块，加上可能用到的间接块，远小于 `1048577 / 512`）。在 `i_block[]` 或间接块中，未写入过的空洞区域对应的块指针保持为 **`0`**。
2. **读洞不读盘**：进程读取空洞偏移时，VFS 调用 `ext2_get_block(..., create=0)`，`ext2_get_branch()` 发现对应槽位为 `0`，直接返回未映射的 `buffer_head`（不触发任何块设备读 I/O），由 VFS/Page Cache 层直接将对应的内存页清零（`memset(0)`）返回给用户态。只有真正向空洞写入数据时（`create=1`），才会动态分配物理块。

</details>

### 思考题 3：为什么 `ext2_inode_info` 要把 `struct inode vfs_inode` 嵌在内部，而不是用指针互相指向？
观察切片 2：`struct super_block` 用指针 `s_fs_info` 指向 `ext2_sb_info`，但 `ext2_inode_info` 却是直接内嵌了 `struct inode vfs_inode`。这两种桥接方式为何不同？

<details>
<summary>💡 点击展开参考解析</summary>

1. **数量级差异决定内存分配策略**：一个系统同时挂载的文件系统（`super_block`）通常只有几个到几十个，分开分配两次内存的开销微不足道；但系统中同时缓存的 `inode` 动辄几十万个！
2. **内嵌 + `container_of` 的三大收益**：
   - **合并 slab 分配**：`ext2_alloc_inode()` 只需从 `ext2_inode_cachep` 专有 slab 中执行 **1 次分配**，就同时拿到 VFS 通用部分与 Ext2 私有部分，分配/释放速度翻倍，且省去了一个双向指针的内存开销；
   - **CPU 缓存局部性更佳**：`vfs_inode` 与 `i_data[15]`、`i_block_group` 在物理内存上紧挨着，访问 VFS 字段后再读 Ext2 私有字段极易命中同一批 CPU Cache Line；
   - **类型安全的静态偏移转换**：`EXT2_I(inode)` 展开为 `container_of`，在编译期就能算出固定字节偏移，运行时只是一条减法指令，无需额外的指针解引用。

</details>

---

> 📚 **课程导航**：[上一课：08-3 open/read/write 桥接层](../ch08-vfs/08-3-vfs-open-read-write.md) | [返回总目录](../../README.md) | [下一课：09-2 Ext3 日志文件系统](./09-2-ext3-journaling-jbd.md)

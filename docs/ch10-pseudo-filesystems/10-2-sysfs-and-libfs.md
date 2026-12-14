> 📚 **课程导航**：[上一课：10-1 procfs 与 seq_file](./10-1-procfs-and-seq-file.md) | [返回总目录](../../README.md) | [下一课：11-1 扩展属性与 POSIX ACL](../ch11-xattr-and-acl/11-1-xattr-and-posix-acl.md)

# 10-2 sysfs 与 libfs：从混乱的 /proc 走向结构化的内核对象树

> ⏱️ **预计阅读时间**：18 分钟  
> 🐧 **内核版本基准**：`Linux 2.6.24`（`sysfs_dirent` 解耦架构与 `libfs` 主干） / `Linux 2.6.11`（设备模型早期直连 `dentry` 演进对照）  
> 🔑 **核心关键词**：`sysfs`、`One Value Per File`、`struct sysfs_dirent`、`s_active`、`struct sysfs_ops`、`libfs`、`simple_fill_super`、`debugfs`、`get_sb_pseudo`

---

## 一、核心矛盾与设计取舍（Why Before How）

学完上一课的 `/proc`，你可能会产生一个非常自然的疑问：既然内核已经有了 `/proc` 这扇面向用户空间的“信息窗口”，为什么 Linux 2.6 还要大费周章地另起炉灶，在 `/sys` 下再造一个 `sysfs`？

这背后藏着 Linux 2.6 演进史上三个极具代表性的工程矛盾。

### 矛盾一：`/proc` 沦为“杂物间” vs. 机器友好的结构化对象树

如果采用最省事的**朴素方案**，继续把 2.6 新引入的总线、设备、驱动程序和电源管理信息统统塞进 `/proc` 会怎样？

1. **格式失控，脚本脆弱**：`/proc` 早期缺乏强制规范，各子系统各自为政。有的文件输出带单位的多行键值对（如 `/proc/meminfo`），有的输出空格对齐的多列表格（如 `/proc/net/dev`）。用户态工具或 Shell 脚本为了提取一个数字，不得不写复杂的 `awk`/`sed` 正则，内核稍微加一列就会把脚本震碎。
2. **丢失硬件拓扑关系**：现代计算机的电源管理要求严格的依赖顺序——系统进入待机（Suspend）时，必须先让硬盘进入低功耗，再关闭其所属的磁盘控制器；顺序颠倒就会导致控制器无法向硬盘下发命令。平面化的 `/proc` 无法自然表达“总线 -> 控制器 -> 设备 -> 分区”的树状从属与跨层级引用。
3. **`ioctl` 的自描述困境**：过去配置驱动参数常依赖神秘的 `ioctl` 魔数，必须专门编写 C 程序调用，运维人员无法通过 `ls` 一眼看出某个设备支持哪些可调项。

**Linux 2.6 的架构取舍**：另辟 `sysfs`（挂载于 `/sys`），并立下两条铁律：
- **铁律一（One Value Per File）**：每个普通属性文件**只放一个纯文本属性值**，不加冗余表头、不拼装复杂表格，读出来直接可用，写进去（`echo 1 > ...`）即可生效，彻底替代大量晦涩的 `ioctl`。
- **铁律二（与 `kobject` 模型一一映射）**：在 `01-2` 中学过的内核对象模型（`kobject` / `kset`）直接投影为 `/sys` 目录树——**一个 `kobject` 就是一个目录，对象的属性就是目录下的文件，对象间的跨子树关联（如块设备指向其 PCI 控制器）用符号链接表达**。

### 矛盾二：早期 `sysfs` 的内存黑洞 vs. `sysfs_dirent` 轻量解耦

在 Linux 2.6.11（《深入理解 Linux 内核》所剖析的版本）的早期实现中，`sysfs` 脱胎于 `ramfs`，采用了一个直观但昂贵的方案：每注册一个 `kobject` 或属性，就在内存中永久分配一对 VFS 的 `struct dentry` 与 `struct inode`（当时 `struct kobject` 里甚至直接存着 `struct dentry *dentry` 指针）。

这在大型服务器上酿成了两个灾难：
1. **几十 MB 的常驻内存浪费**：VFS 的 `dentry` 和 `inode` 是为通用文件系统设计的重量级结构体（两者合计动辄数百字节）。一台插满磁盘与网卡的服务器在 `/sys` 下轻松拥有数万个节点，即使用户开机后**从未访问过 `/sys`**，这些沉重的 VFS 对象也会把几十 MB 不可回收的内核内存永久钉死。
2. **热插拔卸载死锁**：如果一个用户进程 `open()` 了某个 USB 设备的 `/sys` 属性文件后迟迟不关闭，普通引用计数会阻止内核销毁底层 `kobject`，导致设备拔出后内核资源无法回收。

**Linux 2.6.24 的重构取舍**：彻底解耦 `sysfs` 内部树与 VFS 缓存！
- 内核引入极轻量的 `struct sysfs_dirent` 常驻内存来维护整棵 `/sys` 拓扑；沉重的 VFS `dentry`/`inode` **只在用户实际访问路径（`sysfs_lookup`）时按需动态创建**，通过 `dentry->d_fsdata` 指向 `sysfs_dirent`，内存吃紧时 VFS 可随时回收它们。
- 为 `struct sysfs_dirent` 引入**双引用计数（`s_count` 与 `s_active`）**：`s_count` 管目录项结构体本身的内存释放，`s_active` 管底层 `kobject` 的“活跃可访问性”。设备热拔除时，内核将 `s_active` 置为负值，立刻阻断后续对 `kobject` 的访问，无需等待用户关闭文件句柄即可安全销毁设备对象！

### 矛盾三：微型内存文件系统遍地开花 vs. `libfs` 通用脚手架

除了 `/proc` 和 `/sys`，内核中还有大量不需要磁盘后备存储的小型文件系统（如内核开发调试专用的 `debugfs`，以及供内核内部归拢 `inode` 的 `bdev`、`pipefs`、`sockfs`）。如果每个都从零手写 `readdir`、`lookup`、`fill_super`，内核里将充斥大量重复代码。

**Linux 2.6 的工程复用**：将无后备存储的通用 VFS 样板逻辑抽离进 `fs/libfs.c`（以 `simple_*` 为前缀），任何小型内存文件系统只需把目录树交给 dcache，再调用 `simple_fill_super` 或 `get_sb_pseudo`，几十行代码即可跑通一套标准文件系统。

---

## 二、全景可视化图解（Mermaid Visual Map）

### 图 1：VFS、轻量 `sysfs_dirent` 树与 `kobject` 的三层解耦拓扑

```mermaid
flowchart LR
    subgraph VFS["VFS 层（按需创建，可回收）"]
        F1["struct file (用户打开实例)"]
        D1["struct dentry (d_fsdata)"]
        I1["struct inode (i_fop = sysfs_file_operations)"]
    end

    subgraph SYSFS["sysfs 轻量骨架层（常驻内存）"]
        SD_DIR["struct sysfs_dirent (SYSFS_DIR)"]
        SD_ATTR["struct sysfs_dirent (SYSFS_KOBJ_ATTR)"]
        SD_SIB["struct sysfs_dirent (同级兄弟属性)"]
        OPEN_SD["struct sysfs_open_dirent (buffers链表头)"]
        BUF["struct sysfs_buffer (1页 PAGE_SIZE 缓冲)"]
    end

    subgraph KOBJ["设备模型层 (kobject / 子系统)"]
        KO["struct kobject (例如 gendisk)"]
        KT["struct kobj_type (sysfs_ops)"]
        ATTR["struct attribute (name / mode)"]
    end

    F1 -->|"f_path.dentry"| D1
    F1 -->|"private_data"| BUF
    D1 -->|"d_inode"| I1
    D1 -->|"d_fsdata"| SD_ATTR
    SD_DIR -->|"s_dir.children"| SD_ATTR
    SD_ATTR -->|"s_sibling"| SD_SIB
    SD_ATTR -->|"s_parent"| SD_DIR
    SD_ATTR -->|"s_attr.open"| OPEN_SD
    OPEN_SD <-->|"buffers / list"| BUF
    SD_DIR -->|"s_dir.kobj"| KO
    SD_ATTR -->|"s_attr.attr"| ATTR
    KO -->|"ktype / kset->ktype"| KT
    BUF -->|"ops"| KT
```

### 图 2：读取 `/sys/block/sda/size` 时的完整执行路径

```mermaid
flowchart TD
    U1["用户态 open() + read()"] --> L1["VFS 路径查找触发 sysfs_lookup()"]
    L1 --> L2["sysfs_find_dirent() 遍历 s_dir.children"]
    L2 --> L3["按需调用 sysfs_get_inode() 并绑定 dentry->d_fsdata"]
    L3 --> O1["sysfs_open_file() 打开属性文件"]
    O1 --> O2["sysfs_get_active_two() 获取属性与父目录的 s_active"]
    O2 --> O3{"s_active 有效且权限与 show 均匹配?"}
    O3 -->|"否 (设备已拔除或无权限)"| ERR["返回 -ENODEV 或 -EACCES"]
    O3 -->|"是"| O4["分配 sysfs_buffer 并设 needs_read_fill = 1"]
    O4 --> O5["sysfs_put_active_two() 释放活跃引用"]
    O5 --> R1["sysfs_read_file() 执行读取"]
    R1 --> R2{"needs_read_fill == 1?"}
    R2 -->|"是"| R3["fill_read_buffer() 分配 1 页清零内存"]
    R3 --> R4["调用 ops->show() 如 disk_attr_show()"]
    R4 --> R5["container_of() 还原出具体属性回调并写入纯文本值"]
    R2 -->|"否"| R6["simple_read_from_buffer() 拷贝到用户空间"]
    R5 --> R6
```

---

## 三、核心数据结构与源码切片精讲（Curated Code Tour）

### 切片 1：`struct sysfs_dirent`——省下几十 MB 内存的轻量骨架

在 2.6.24 中，每个 `/sys` 节点（目录、普通属性、二进制属性或符号链接）在常驻内存中都只对应一个精简的 `struct sysfs_dirent`。

> 📍 源码路径：[`fs/sysfs/sysfs.h`](https://elixir.bootlin.com/linux/v2.6.24/source/fs/sysfs/sysfs.h)（Linux `v2.6.24`）

```c
struct sysfs_elem_dir {
	struct kobject		*kobj;
	/* 子节点单链表表头，按 s_ino 递减顺序通过 s_sibling 串联 */
	struct sysfs_dirent	*children;
};

struct sysfs_elem_symlink {
	struct sysfs_dirent	*target_sd;
};

struct sysfs_elem_attr {
	struct attribute	*attr;
	struct sysfs_open_dirent *open;
};

struct sysfs_elem_bin_attr {
	struct bin_attribute	*bin_attr;
};

struct sysfs_dirent {
	atomic_t		s_count;
	atomic_t		s_active;
	struct sysfs_dirent	*s_parent;
	struct sysfs_dirent	*s_sibling;
	const char		*s_name;

	union {
		struct sysfs_elem_dir		s_dir;
		struct sysfs_elem_symlink	s_symlink;
		struct sysfs_elem_attr		s_attr;
		struct sysfs_elem_bin_attr	s_bin_attr;
	};

	unsigned int		s_flags;
	ino_t			s_ino;
	umode_t			s_mode;
	struct iattr		*s_iattr;
};
```

| 关键字段 | 类型 | 核心职责与设计意图 |
| :--- | :--- | :--- |
| `s_count` | `atomic_t` | **普通引用计数**：保护 `sysfs_dirent` 结构体自身的内存不被提前释放。 |
| `s_active` | `atomic_t` | **活跃引用计数**：访问底层 `kobject` 前必须获取；删除节点时被置为负值，立刻阻断新访问，实现热拔除安全解耦。 |
| `s_parent` / `s_sibling` | `struct sysfs_dirent *` | 用单链表而非笨重的双向 `list_head` 维护父子与兄弟关系（省去一半指针开销），子节点链表按 `s_ino` 递减排列。 |
| 匿名 `union` | 4 种元素体 | 一个节点只能是目录、符号链接、普通属性或二进制属性之一，使用联合体把结构体压榨到极致紧凑。 |
| `s_flags` | `unsigned int` | 低 8 位存节点类型（`SYSFS_DIR`、`SYSFS_KOBJ_ATTR`、`SYSFS_KOBJ_BIN_ATTR`、`SYSFS_KOBJ_LINK`），高位存状态标志（如 `SYSFS_FLAG_REMOVED`）。 |
| `s_iattr` | `struct iattr *` | 指向非默认属性（如用户 `chmod`/`chown` 修改过的权限）；大多数节点保持默认 `root:root`，此指针为 `NULL`，零额外内存开销。 |

**精讲要点**：
- 挂载 `/sys` 时，`sysfs_fill_super()` 仅把根目录 `dentry->d_fsdata` 指向静态定义的 `sysfs_root`（`s_ino = 1`）。其余成千上万个子目录与属性文件，只有被进程路径遍历触发 `sysfs_lookup()` 时，才会调用 `sysfs_find_dirent()` 扫一遍单链表 `parent_sd->s_dir.children`，再通过 `sysfs_get_inode()` 动态组装 VFS `inode`（根据 `sysfs_type(sd)` 挂上不同的 `i_op`/`i_fop`，其中普通属性文件固定设置 `inode->i_size = PAGE_SIZE`）。

---

### 切片 2：`sysfs_open_file` 与子系统 `container_of` 胶水层

当用户打开一个普通属性文件（如 `/sys/block/sda/size`）时，VFS 会调用 `sysfs_file_operations.open`，即 `sysfs_open_file()`。它承担着“安全校验 + 寻找子系统回调 + 挂载单页缓冲区”的三重职责。

> 📍 源码路径：[`fs/sysfs/file.c`](https://elixir.bootlin.com/linux/v2.6.24/source/fs/sysfs/file.c) 与 [`include/linux/sysfs.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/sysfs.h)（Linux `v2.6.24`）

```c
/* include/linux/sysfs.h: 同一类 kobject 共享的操作分发入口 */
struct sysfs_ops {
	ssize_t	(*show)(struct kobject *, struct attribute *, char *);
	ssize_t	(*store)(struct kobject *, struct attribute *, const char *, size_t);
};

/* fs/sysfs/file.c: 打开 sysfs 属性文件 */
static int sysfs_open_file(struct inode *inode, struct file *file)
{
	struct sysfs_dirent *attr_sd = file->f_path.dentry->d_fsdata;
	struct kobject *kobj = attr_sd->s_parent->s_dir.kobj;
	struct sysfs_buffer *buffer;
	struct sysfs_ops *ops = NULL;
	int error;

	/* 1. 对属性自身及其父目录 kobj 获取活跃引用，防止中途被热拔除 */
	if (!sysfs_get_active_two(attr_sd))
		return -ENODEV;

	/* 2. 按 kset->ktype -> kobj->ktype -> 默认子系统顺序解析 sysfs_ops */
	if (kobj->kset && kobj->kset->ktype)
		ops = kobj->kset->ktype->sysfs_ops;
	else if (kobj->ktype)
		ops = kobj->ktype->sysfs_ops;
	else
		ops = &subsys_sysfs_ops;

	/* 3. 双重校验：不仅 inode 权限位要允许，ops 还必须提供对应方法 */
	error = -EACCES;
	if (file->f_mode & FMODE_WRITE) {
		if (!(inode->i_mode & S_IWUGO) || !ops->store)
			goto err_out;
	}
	if (file->f_mode & FMODE_READ) {
		if (!(inode->i_mode & S_IRUGO) || !ops->show)
			goto err_out;
	}

	/* 4. 分配本次打开实例专属的 sysfs_buffer，延后到首次 read 再分配物理页 */
	error = -ENOMEM;
	buffer = kzalloc(sizeof(struct sysfs_buffer), GFP_KERNEL);
	if (!buffer)
		goto err_out;

	mutex_init(&buffer->mutex);
	buffer->needs_read_fill = 1;
	buffer->ops = ops;
	file->private_data = buffer;

	/* 挂入 attr_sd->s_attr.open 的 buffers 链表，便于支持 poll/删除清理 */
	error = sysfs_get_open_dirent(attr_sd, buffer);
	if (error)
		goto err_free;

	/* 5. open 完毕立刻释放活跃引用，避免长开 fd 阻塞设备卸载 */
	sysfs_put_active_two(attr_sd);
	return 0;
```

**为什么 `struct attribute` 里不直接放 `show`/`store` 函数指针？**
观察 [`block/genhd.c`](https://elixir.bootlin.com/linux/v2.6.24/source/block/genhd.c) 的经典设计：每个子系统（如通用硬盘 `gendisk`）会用“外层结构体包裹 `struct attribute`”的方式定义专属属性 `struct disk_attribute`，并在 `disk_sysfs_ops.show`（即 `disk_attr_show`）里利用 `container_of(attr, struct disk_attribute, attr)` 还原出强类型的 `disk_attribute` 和 `struct gendisk *`，再调用具体属性的回调。这样 `sysfs` 核心层完全无需关心底层对象究竟是硬盘、网卡还是 PCI 总线，做到了极致的类型解耦！

而在真正执行 `read()` 时，`sysfs_read_file()` 会先检查 `buffer->needs_read_fill`：若为 1，则由 `fill_read_buffer()` 分配一个清零的物理页（`PAGE_SIZE`），再次短暂获取活跃引用并调用 `ops->show()` 填充纯文本，最后交由 `libfs` 提供的 `simple_read_from_buffer()` 安全拷贝到用户空间。写入时（`sysfs_write_file()`）同理：`fill_write_buffer()` 先拷入一页缓冲并置位 `needs_read_fill`，再由 `flush_write_buffer()` 调用 `ops->store()`。

---

### 切片 3：`libfs` 脚手架、`debugfs` 与内核伪文件系统

既然提到 `simple_read_from_buffer()`，我们顺势展开 `fs/libfs.c` 这套内核“微型文件系统兵工厂”。

> 📍 源码路径：[`fs/libfs.c`](https://elixir.bootlin.com/linux/v2.6.24/source/fs/libfs.c)、[`include/linux/debugfs.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/debugfs.h) 与 [`fs/block_dev.c`](https://elixir.bootlin.com/linux/v2.6.24/source/fs/block_dev.c)（Linux `v2.6.24`）

```c
/* fs/libfs.c: 直接基于内存 dcache 树实现的通用目录操作模板 */
const struct file_operations simple_dir_operations = {
	.open		= dcache_dir_open,
	.release	= dcache_dir_close,
	.llseek		= dcache_dir_lseek,
	.read		= generic_read_dir,
	.readdir	= dcache_readdir,
	.fsync		= simple_sync_file,
};

const struct inode_operations simple_dir_inode_operations = {
	.lookup		= simple_lookup,
};

/* include/linux/fs.h: 一键填充超级块与静态初始文件列表（注意没有 libfs.h！） */
struct tree_descr { char *name; const struct file_operations *ops; int mode; };
int simple_fill_super(struct super_block *s, int magic, struct tree_descr *files);

/* include/linux/debugfs.h: 基于 libfs 搭建的开发者调试接口（仅 CONFIG_DEBUG_FS 生效） */
struct dentry *debugfs_create_file(const char *name, mode_t mode,
				   struct dentry *parent, void *data,
				   const struct file_operations *fops);
struct dentry *debugfs_create_dir(const char *name, struct dentry *parent);
struct dentry *debugfs_create_u32(const char *name, mode_t mode,
				  struct dentry *parent, u32 *value);
struct dentry *debugfs_create_blob(const char *name, mode_t mode,
				   struct dentry *parent,
				   struct debugfs_blob_wrapper *blob);

/* fs/block_dev.c: 利用 get_sb_pseudo 创建对用户态不可见的伪文件系统 bdev */
static int bd_get_sb(struct file_system_type *fs_type,
	int flags, const char *dev_name, void *data, struct vfsmount *mnt)
{
	return get_sb_pseudo(fs_type, "bdev:", &bdev_sops, 0x62646576, mnt);
}
```

让我们用一张对比表收束第 10 章所有无持久存储的文件系统家族：

| 文件系统 | 典型挂载点 | 底层骨架机制 | 设计规则与定位 |
| :--- | :--- | :--- | :--- |
| **`procfs`** | `/proc` | `proc_dir_entry` + `seq_file` | 历史最悠久；核心用于进程信息（`/proc/<pid>`）与 `sysctl` 调参，格式自由但杂乱。 |
| **`sysfs`** | `/sys` | 轻量 `sysfs_dirent` + 按需 VFS 缓存 | **严守单文件单值**；严格映射 `kobject` 设备树拓扑，构成稳定 ABI，支持热插拔安全撤销。 |
| **`debugfs`** | `/sys/kernel/debug` | 直接复用 `libfs`（`dcache` 常驻） | **没有任何格式约束、不保证 ABI 稳定**；专为内核开发者导出调试变量（`u32`/`bool`/`blob`）或 `kprobes` 信息，生产内核可关闭 `CONFIG_DEBUG_FS`。 |
| **伪文件系统**（`bdev`、`pipefs`、`sockfs`） | 无（用户不可挂载） | `libfs` 的 `get_sb_pseudo()`（设 `MS_NOUSER`） | 仅由内核通过 `kern_mount()` 内部挂载，用来把块设备、管道或套接字对应的 `inode` 统一归拢到 VFS 框架中管理，省去另造独立数据结构。 |

---

## 四、本机终端小观察（Zero-Setup Hands-on Peek）

不需要写任何内核模块，直接在终端执行以下只读命令，就能亲眼见证 `/proc` 与 `/sys` 的风格反差，以及内核中潜伏的伪文件系统：

```bash
# 1. 观察 /proc 的多字段、带单位混合排版（需要 awk/grep 解析）
head -n 6 /proc/meminfo

# 2. 观察 /sys 严守的“单文件单值（One Value Per File）”铁律
cat /sys/devices/system/cpu/online
for f in /sys/block/*/queue/logical_block_size; do echo "$f: $(cat "$f")"; done

# 3. 查看内核注册的无块设备（nodev）文件系统与不可挂载的伪文件系统
grep -E "sysfs|debugfs|pipefs|sockfs" /proc/filesystems
```

典型输出参考：

```text
MemTotal:       61628104 kB
MemFree:        41143960 kB
MemAvailable:   54249932 kB
Buffers:            3348 kB
Cached:         14056500 kB
SwapCached:            0 kB

0-15
/sys/block/nvme0n1/queue/logical_block_size: 512
/sys/block/sda/queue/logical_block_size: 512

nodev	sysfs
nodev	debugfs
nodev	sockfs
nodev	pipefs
```

可以看到：`/sys/devices/system/cpu/online` 只吐出干净的 `0-15`，`logical_block_size` 只吐出纯数字 `512`，没有任何多余文字；而 `/proc/filesystems` 中的 `nodev` 标记明确宣示了它们都不依赖物理块设备，其中 `pipefs` 和 `sockfs` 即便你用 `root` 权限执行 `mount -t pipefs`，也会因为内核设置了 `MS_NOUSER` 标志而被直接拒绝。

> [!NOTE]
> 在现代 64 位 Linux（如 5.x/6.x）上运行上述命令时，`/sys/block/*` 下的目录大多已演变为指向 `/sys/devices/...` 的符号链接，且 `sysfs` 底层在 3.14 之后抽象为了通用的 `kernfs`（`bdev` 在部分新内核配置下也不再列于 `/proc/filesystems`），但“单文件单值”的 ABI 铁律、`nodev` 伪文件系统分类以及 `kobject` 映射思想与 Linux 2.6.24 一脉相承。

---

## 五、双书伴读导航（Dual-Book Reading Guide）

- **主干必读**：《深入 Linux 内核架构》第 10 章
  - `10.2.2 用 libfs 编写文件系统`（重点理解 `simple_dir_operations` 与 `simple_fill_super` 如何依靠常驻 `dentry` 树省去大量样板代码）
  - `10.2.3 调试文件系统` 与 `10.2.4 伪文件系统`（重点关注 `debugfs_create_*` 便捷接口与 `get_sb_pseudo` 的 `MS_NOUSER` 技巧）
  - `10.3 sysfs`（`10.3.1 概述` 至 `10.3.5 向 sysfs 添加内容`，精读 **图 10-9** `sysfs_dirent` 层次、**图 10-12** `sysfs_buffer` 关联与 **图 10-13** `sysfs_open_file` 流程图）及 `10.4 小结`
- **初读可略过**：
  - `10.3.3` 中 `sysfs_setattr` 的属性覆盖细节；`10.3.5` 中 `block/genhd.c` 注册宏的繁琐展开（抓住 `kobj_type` + `sysfs_ops` + `container_of` 的二次分发套路即可）。
- **底层补漏**：《深入理解 Linux 内核（第 3 版）》第 13 章《I/O 体系结构和设备驱动程序》
  - 阅读《sysfs 文件系统》与《kobject、kset 和 subsystem》小节。强烈建议将 **表 13-2**（2.6.11 时代 `struct kobject` 直接持有 `struct dentry *dentry` 的旧设计）与本书 2.6.24 引入 `sysfs_dirent` 解耦后的新架构对照阅读，你能直观体会到内核演进的真实驱动力。

---

## 六、自测思考题（Checkpoints）

### 思考题 1：为什么 `struct sysfs_dirent` 需要拆出 `s_count` 和 `s_active` 两个引用计数？

如果只保留传统的 `s_count`，当用户进程打开某个 USB 设备的 `/sys` 属性文件且一直不关闭时，突然拔掉该 USB 设备会发生什么？

<details>
<summary>💡 点击展开参考解析</summary>

如果只用单一引用计数 `s_count`，只要用户进程还持有打开的文件描述符（`struct file`），`s_count` 就大于 0，内核就无法区分“只是 VFS 还在引用这个目录项外壳”与“正在执行 `show()`/`store()` 访问底层硬件驱动数据结构”。结果要么被迫无限期推迟释放底层 `kobject`（引发设备卸载卡死或内存泄漏），要么强行释放导致后续 `read()` 触发悬空指针崩溃（Use-After-Free）。

拆出 `s_active` 后，普通 `open()` 成功后就会立刻 `sysfs_put_active_two()`，只有在真正执行 `show()`/`store()` 的极短窗口内才持有 `s_active`。设备热拔除时，内核把 `s_active` 置为负值并等待当前正在运行的极少数回调结束，随后即可安全销毁底层 `kobject`；而那个用户进程手里滞留的 `sysfs_dirent` 外壳（由 `s_count` 保活）虽然还存在，但后续任何读写都会因获取 `s_active` 失败而安全返回 `-ENODEV`。

</details>

### 思考题 2：`sysfs` 普通属性文件的 `inode->i_size` 为何固定设为 `PAGE_SIZE`，且读缓冲只给一页？

这与上一课学过的 `seq_file`（支持任意长度输出）以及 `struct bin_attribute`（二进制属性）形成了怎样的设计分工？

<details>
<summary>💡 点击展开参考解析</summary>

`sysfs` 普通属性刻意把单次缓冲区限制在 1 个页帧（`PAGE_SIZE`，通常 4096 字节），本质上是从机制上**倒逼开发者遵守“One Value Per File”铁律**——既然一个文件只导出一个简单属性值（如 `512` 或 `0-15`），4 KB 绰绰有余，也完全不需要像 `/proc` 那样引入复杂的 `seq_file` 状态机迭代多页输出。

而对于确实需要传输超过一页或原始字节流的特殊场景（例如 PCI 配置空间、硬件固件映像），内核专门设计了独立的 `struct bin_attribute`（带有支持偏移量 `loff_t` 的 `read`/`write` 及 `mmap` 方法），将其与普通文本属性彻底隔离，避免污染常规 `sysfs` 的简洁性。

</details>

### 思考题 3：为什么 `libfs` 敢让所有 `dentry` 常驻内存，而 2.6.24 的 `sysfs` 却拼命要与 `dentry` 解耦？

两者都是无磁盘后备存储的内存文件系统，为何在内存管理策略上截然相反？

<details>
<summary>💡 点击展开参考解析</summary>

核心差异在于**节点规模与使用场景**：
- 基于 `libfs` 构建的文件系统（如 `debugfs` 或小型专用文件系统）文件数量通常很少，且很多节点是临时创建、用完即删的；直接复用 VFS 的 `dcache` 树来保存目录结构（只需维持正引用计数防止回收），可以零成本白嫖 `dcache_readdir`、`simple_lookup` 等全套现成目录操作，把代码量降到最低。
- 而 `sysfs` 承载了整个操作系统所有的总线、设备、驱动、类、模块与电源属性，节点规模可达数万甚至十万级，且绝大部分节点在系统运行期间从未被用户访问过。如果像 `libfs` 那样让每个节点永久占用一对重量级的 `dentry` + `inode`，内存开销不可接受；因此 `sysfs` 宁可自己维护一套极轻量的 `sysfs_dirent` 单链表树，把重量级 VFS 对象变成按需加载、用完可回收的“视图缓存”。

</details>

---

> 📚 **课程导航**：[上一课：10-1 procfs 与 seq_file](./10-1-procfs-and-seq-file.md) | [返回总目录](../../README.md) | [下一课：11-1 扩展属性与 POSIX ACL](../ch11-xattr-and-acl/11-1-xattr-and-posix-acl.md)

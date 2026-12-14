> 📚 **课程导航**：[上一课：08-1 VFS 四大天王](./08-1-vfs-four-core-objects.md) | [返回总目录](../../README.md) | [下一课：08-3 open/read/write 桥接层](./08-3-vfs-open-read-write.md)

# 08-2 文件系统挂载树与路径名查找 do_path_lookup

> **预计阅读时间**：25 分钟 ｜ **内核版本基准**：`Linux 2.6.24`（辅以 `Linux 2.6.11` 路径解析细节） ｜ **核心关键词**：`file_system_type`、`vfsmount`、`mount_hashtable`、`nameidata`、`do_path_lookup`、`__link_path_walk`、`__follow_mount`、`follow_dotdot`、`do_follow_link`

---

## 一、核心矛盾与设计取舍（Why Before How）

在上一课中，我们认识了 VFS 的四大对象（`super_block`、`inode`、`dentry`、`file`）。但只要你真正开始在机器上插入第二块硬盘、U 盘或光盘，一个更宏观的架构问题就会迎面撞来：**多个独立的文件系统，应该如何组织成用户看得见的路径空间？**

### 1. 盘符隔离的痛点 vs 单一全局目录树

Windows 采用了**按盘符隔离**的方案（`C:\`、`D:\`、`E:\`），每个分区都是一棵互不相干的树。这种设计直观，但把物理设备的拓扑结构直接泄漏给了用户态路径——一旦 `/home` 目录所在的磁盘满了，你换一块更大的磁盘并挂成 `D:`，所有硬编码了 `C:\Users\...` 的脚本和配置都会瞬间失效。

Unix 与 Linux 则选择了**单一全局目录树 + 挂载（`mount`）**的哲学：整个系统（准确地说，是每个挂载命名空间 `mnt_namespace`）只有唯一一棵以 `/` 为起点的逻辑目录树。任何新分区、光盘、U 盘甚至内存伪文件系统（如 `proc`、`sysfs`），都通过 `mount` 系统调用“嫁接”到现有目录树的某个空目录（挂载点，如 `/mnt/cdrom`）上。逻辑路径与底层物理设备彻底解耦。

### 2. 朴素设计的三连败：为什么不能把挂载信息写死在 `super_block` 或 `dentry` 上？

既然挂载是把文件系统 B 接到文件系统 A 的某个目录上，初学者最容易想到两种“省事”的朴素方案，但它们在真实工程场景下会全部崩塌：

- **败局一：把挂载点写死在 `struct super_block` 上**。Linux 允许将**同一个块设备或目录子树多次挂载**到不同位置（例如 `mount --bind /data /srv/data`）。无论挂载几次，底层文件系统实例是唯一的，内存中只有**一个** `super_block`。如果 `super_block` 里只存一个 `mountpoint` 指针，第二次挂载就会直接覆盖第一次的位置，系统根本无法表达“一盘多挂”。
- **败局二：直接覆写父目录的 `dentry`（就地替换）**。挂载新文件系统到 `/mnt` 后，原 `/mnt` 目录下的旧内容会被“遮盖”，而且 Linux 允许在**同一个挂载点上连续堆叠多次挂载**。如果内核粗暴地删改原 `dentry` 的子链表，那么在 `umount` 卸载时就再也无法恢复被遮盖的旧目录，且早已 `cd` 进入旧目录的进程会瞬间陷入悬空状态。
- **败局三：无法为不同挂载点设置独立策略与命名空间**。哪怕是同一个磁盘分区，管理员也可能希望在 `/mnt/ro` 挂载为只读且禁止执行（`MNT_NOEXEC | MNT_NOSUID`），而在 `/mnt/rw` 允许正常读写执行；在容器/命名空间场景下，不同进程看到的挂载视图更是完全不同。这些属性既不属于 `super_block`，也不属于 `dentry`。

### 3. Linux 2.6 的核心取舍：分离“文件系统本体”与“挂载实例”

为了彻底解决上述矛盾，Linux 2.6 引入了一个专门的抽象层——**挂载描述符 `struct vfsmount`**，并与 `dentry` 形成了精妙的分工：

1. **`super_block` 只管文件系统本体**：一块磁盘分区对应唯一一个 `super_block`；每执行一次 `mount`，内核都会分配一个新的 `struct vfsmount` 实例指向这个 `super_block`，独立保存本次挂载的父挂载点、根目录 `dentry`、挂载标志（`mnt_flags`）和所属命名空间（`mnt_ns`）。
2. **`dentry` 只留轻量级哨兵计数**：当一个目录被当成挂载点时，父文件系统的 `dentry` 不会被销毁或篡改，内核仅仅将其 `d_mounted` 计数器加 1。真正的挂载映射关系 `(父 vfsmount, 挂载点 dentry) -> 子 vfsmount` 存放在全局哈希表 `mount_hashtable` 中。
3. **路径定位必须成对携带 `(mnt, dentry)`**：因为同一棵 `dentry` 树可能通过绑定挂载出现在多个 `vfsmount` 下，**单个 `dentry *` 已经无法唯一确定你在全局目录树中的位置**。因此，内核在路径查找时必须把 `vfsmount *` 和 `dentry *` 打包进 `struct nameidata`（以及 `struct path`），如影随形地向前推进。

---

## 二、全景可视化图解（Mermaid Visual Map）

### 图 1：挂载树拓扑与 `vfsmount` / `dentry` / `super_block` 指针关系

假设根文件系统（Ext2）挂载在 `/`，Reiserfs 挂载在 `/mnt`，而 ISO9660 光盘又嵌套挂载在 `/mnt/cdrom`。下图展示了三层 `vfsmount` 如何通过 `mnt_parent`、`mnt_mountpoint`、`mnt_root` 与 `mount_hashtable` 编织成一棵可随时“遮盖与还原”的挂载树：

```mermaid
flowchart TD
    subgraph S1["struct nameidata (路径查找游标)"]
        ND["nd (mnt + dentry 必须成对携带)"]
    end

    subgraph S2["根文件系统 (Ext2)"]
        M0["vfsmount #0 (根挂载)"]
        SB0["super_block (Ext2)"]
        D_ROOT["dentry '/'"]
        D_MNT["dentry 'mnt' (d_mounted = 1)"]
    end

    subgraph S3["子挂载 #1 (/mnt, Reiserfs)"]
        M1["vfsmount #1 (mnt_flags = rw)"]
        SB1["super_block (Reiserfs)"]
        D_M1_ROOT["dentry '/' (Reiserfs 相对根)"]
        D_CDROM["dentry 'cdrom' (d_mounted = 1)"]
    end

    subgraph S4["子挂载 #2 (/mnt/cdrom, ISO9660)"]
        M2["vfsmount #2 (mnt_flags = ro,noexec)"]
        SB2["super_block (ISO9660)"]
        D_M2_ROOT["dentry '/' (光盘相对根)"]
    end

    HT["全局哈希表 mount_hashtable (键: parent_mnt + mountpoint_dentry)"]

    M0 -->|"mnt_root"| D_ROOT
    M0 -->|"mnt_sb"| SB0
    D_ROOT -->|"子目录"| D_MNT

    M1 -->|"mnt_parent"| M0
    M1 -->|"mnt_mountpoint"| D_MNT
    M1 -->|"mnt_root"| D_M1_ROOT
    M1 -->|"mnt_sb"| SB1
    D_M1_ROOT -->|"子目录"| D_CDROM

    M2 -->|"mnt_parent"| M1
    M2 -->|"mnt_mountpoint"| D_CDROM
    M2 -->|"mnt_root"| D_M2_ROOT
    M2 -->|"mnt_sb"| SB2

    D_MNT -.->|"lookup_mnt(M0, D_MNT)"| HT
    HT -.->|"返回 M1"| M1
    ND -.->|"跨挂载后更新为 (M2, D_M2_ROOT)"| M2
```

### 图 2：`do_path_lookup()` → `__link_path_walk()` 路径逐级解析流程

当进程打开 `/home/user/a.txt`（或包含 `.`、`..`、挂载点、符号链接的复杂路径）时，内核按以下状态机逐个分量推进：

```mermaid
flowchart TD
    START["do_path_lookup(dfd, name, flags, nd)"] --> INIT["确定起点: '/' 取 fs->root/rootmnt, 相对路径取 fs->pwd/pwdmnt; total_link_count = 0"]
    INIT --> WALK["__link_path_walk(name, nd) 主循环"]
    WALK --> PERM["1. 目录执行权限检查: exec_permission_lite / vfs_permission"]
    PERM --> HASH["2. 切分下一个分量并计算 qstr 哈希 (跳过多余 '/')"]
    HASH --> CHECK_DOT{"分量为 '.' 或 '..' ?"}

    CHECK_DOT -->|"'.'"| STAY["原地不动 (保持当前目录)"]
    STAY --> DONE_CHECK
    CHECK_DOT -->|"'..'"| DOTDOT["follow_dotdot(): 遇到挂载根则跳回 mnt_parent + mnt_mountpoint; 否则 d_parent + follow_mount"]
    DOTDOT --> DONE_CHECK

    CHECK_DOT -->|"普通分量"| LOOKUP["3. do_lookup(): 先查 dcache (__d_lookup), 未命中则 real_lookup() 调底层 i_op->lookup"]
    LOOKUP --> MOUNT{"4. d_mountpoint(next.dentry) > 0 ?"}
    MOUNT -->|"是 (触发挂载点)"| FMOUNT["__follow_mount() while 循环: 查 mount_hashtable 跳转到最顶层 mnt_root"]
    FMOUNT --> SYMLINK
    MOUNT -->|"否"| SYMLINK{"5. 存在 i_op->follow_link (符号链接) ?"}

    SYMLINK -->|"是"| FLINK["do_follow_link(): 检查 link_count 与 total_link_count 阈值, 递归解析目标路径"]
    FLINK --> DONE_CHECK
    SYMLINK -->|"否"| UPDATE["更新 nd->mnt 与 nd->dentry"]
    UPDATE --> DONE_CHECK{"是否已到达最后一个分量 ?"}

    DONE_CHECK -->|"否 (LOOKUP_CONTINUE)"| WALK
    DONE_CHECK -->|"是"| FINISH["返回 0, nd->mnt 与 nd->dentry 指向目标对象"]
```

---

## 三、核心数据结构与源码切片精讲（Curated Code Tour）

### 1. 挂载描述符 `struct vfsmount` 与嫁接挂载树

在挂载任何文件系统之前，该文件系统类型必须先通过 `register_filesystem()` 将自身的 `struct file_system_type` 注册到内核的单链表 `file_systems` 中（核心成员是 `name`、`fs_flags`、`get_sb()` 回调和同类超级块链表 `fs_supers`）。执行 `mount` 系统调用时，`sys_mount()` → `do_mount()` → `do_new_mount()` 先通过 `do_kern_mount()` 调用底层 `get_sb()` 读取超级块并分配 `vfsmount`，随后由 `do_add_mount()` → `graft_tree()` → `attach_recursive_mnt()` 将新挂载正式嫁接到目录树中。

- 源码路径（`Linux 2.6.24`）：[`include/linux/mount.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/mount.h) / [`fs/namespace.c`](https://elixir.bootlin.com/linux/v2.6.24/source/fs/namespace.c)

```c
/* include/linux/mount.h (v2.6.24 精简版) */
struct vfsmount {
	struct list_head mnt_hash;      /* 链入全局 mount_hashtable 的冲突链表 */
	struct vfsmount *mnt_parent;    /* 父文件系统的 vfsmount */
	struct dentry *mnt_mountpoint;  /* 挂载点在父文件系统中的 dentry */
	struct dentry *mnt_root;        /* 当前被挂载文件系统自身的根目录 dentry */
	struct super_block *mnt_sb;     /* 指向底层超级块 (多次挂载共享同一个 sb) */
	struct list_head mnt_mounts;    /* 本文件系统下所有子挂载的链表头 */
	struct list_head mnt_child;     /* 作为子元素链入父节点的 mnt_mounts */
	int mnt_flags;                  /* MNT_NOSUID / MNT_NODEV / MNT_NOEXEC 等 */
	char *mnt_devname;              /* 设备名字符串，如 "/dev/sda1" */
	struct list_head mnt_list;      /* 链入所属 mnt_namespace->list */
	struct list_head mnt_expire;    /* 自动过期链表元素 */
	struct list_head mnt_share;     /* 共享子树 (shared mount) 循环链表 */
	struct list_head mnt_slave_list;/* 从属挂载链表头 */
	struct list_head mnt_slave;     /* 链入主挂载的 mnt_slave_list */
	struct vfsmount *mnt_master;    /* 指向主挂载 */
	struct mnt_namespace *mnt_ns;   /* 所属的挂载命名空间 */
	/*
	 * 刻意将高频修改的引用计数放到结构体末尾，使其与只读字段分处不同缓存行，
	 * 防止 SMP 多核读取 mnt_flags 时发生伪共享 (false sharing) 缓存行颠簸。
	 */
	atomic_t mnt_count;
	int mnt_expiry_mark;
};

/* fs/namespace.c (v2.6.24) */
void mnt_set_mountpoint(struct vfsmount *mnt, struct dentry *dentry,
			struct vfsmount *child_mnt)
{
	child_mnt->mnt_parent = mntget(mnt);
	child_mnt->mnt_mountpoint = dget(dentry);
	dentry->d_mounted++;            /* 仅递增计数，绝不破坏父 dentry 原有结构 */
}

static void commit_tree(struct vfsmount *mnt)
{
	struct vfsmount *parent = mnt->mnt_parent;
	/* ... 省略 namespace 链表拼接 ... */
	list_add_tail(&mnt->mnt_hash,
		      mount_hashtable + hash(parent, mnt->mnt_mountpoint));
	list_add_tail(&mnt->mnt_child, &parent->mnt_mounts);
}
```

**关键字段与设计要点速查**：

| 成员 / 函数 | 核心职责 | 工程设计意图 |
| :--- | :--- | :--- |
| `mnt_mountpoint` vs `mnt_root` | 前者是父目录树里的挂载点 `dentry`，后者是被挂文件系统的根 `dentry` | 两个 `dentry` 代表逻辑上的同一位置；保留前者使 `umount` 时能瞬间还原被遮盖的旧目录 |
| `dentry->d_mounted++` | 标记该目录上挂载了多少层文件系统 | 路径查找时只需做一次极快的整型判断 `d_mountpoint(dentry)`，非挂载点零开销 |
| `mount_hashtable` | 以 `(parent_mnt, mnt_mountpoint)` 为键的全局哈希表 | 在 `O(1)` 时间内完成从“父挂载点”到“子挂载 `vfsmount`”的跳转 |
| `mnt_count` 置于末尾 | 记录正在引用该 `vfsmount` 的路径/打开文件数 | 隔离高频原子写与高频只读字段，避免 SMP 缓存行抖动 |

### 2. 路径查找暂存器 `struct nameidata` 与起点初始化

路径名查找由 `path_lookup()` / `do_path_lookup()` 发起，它需要一个临时工作区 `struct nameidata` 来记录当前走到的位置、查找标志，以及在 `LOOKUP_PARENT`（创建/删除文件时只需要定位父目录）模式下保存最后一个分量的名字和类型。

- 源码路径（`Linux 2.6.24`）：[`include/linux/namei.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/namei.h) / [`fs/namei.c`](https://elixir.bootlin.com/linux/v2.6.24/source/fs/namei.c)

```c
/* include/linux/namei.h (v2.6.24 精简版) */
struct nameidata {
	struct dentry   *dentry;        /* 当前解析到的目录项 */
	struct vfsmount *mnt;           /* 当前所在的挂载描述符 */
	struct qstr     last;           /* 最后一个路径分量 (含字符串、长度与哈希值) */
	unsigned int    flags;          /* LOOKUP_FOLLOW / LOOKUP_PARENT / LOOKUP_DIRECTORY 等 */
	int             last_type;      /* LAST_NORM / LAST_ROOT / LAST_DOT / LAST_DOTDOT */
	unsigned        depth;          /* 当前符号链接嵌套深度 */
	char *saved_names[MAX_NESTED_LINKS + 1]; /* 保存递归展开的符号链接路径 */
	union {
		struct open_intent open;
	} intent;                       /* 告知底层文件系统此次查找的意图 (如打开/创建) */
};

/* fs/namei.c (v2.6.24 精简版) */
static int fastcall do_path_lookup(int dfd, const char *name,
				   unsigned int flags, struct nameidata *nd)
{
	struct fs_struct *fs = current->fs;

	nd->last_type = LAST_ROOT;      /* 默认应对纯 "/" 路径 */
	nd->flags = flags;
	nd->depth = 0;

	if (*name == '/') {             /* 绝对路径：从当前进程根目录起步 (兼容 chroot) */
		read_lock(&fs->lock);
		nd->mnt = mntget(fs->rootmnt);
		nd->dentry = dget(fs->root);
		read_unlock(&fs->lock);
	} else if (dfd == AT_FDCWD) {   /* 相对路径：从当前工作目录起步 */
		read_lock(&fs->lock);
		nd->mnt = mntget(fs->pwdmnt);
		nd->dentry = dget(fs->pwd);
		read_unlock(&fs->lock);
	} else {
		/* openat() 等 *at 系列系统调用：从指定目录 fd 起步 */
	}

	/* 进入 path_walk() 内部先将 current->total_link_count 清零，再调 link_path_walk() -> __link_path_walk() */
	return path_walk(name, nd);
}
```

**逐行脉络拆解**：
1. **起点选择与引用计数**：无论是根目录（`fs->rootmnt` / `fs->root`）还是当前目录（`fs->pwdmnt` / `fs->pwd`），都必须在 `fs->lock` 读锁保护下成对取出，并立即通过 `mntget()` / `dget()` 递增引用计数，防止查找中途目录被卸载或回收。
2. **核心主循环 `__link_path_walk()`**：进入主循环后，内核按 `/` 切分路径分量，顺手用 `partial_name_hash()` 边扫字符边算出 32 位哈希值。对每个普通分量调用 `do_lookup()`：**先查 dcache（`__d_lookup()`）**，若命中且 `d_revalidate()` 校验有效则零磁盘 I/O 直接返回；否则退回慢路径 `real_lookup()`，调用底层文件系统的 `i_op->lookup()` 从磁盘读取目录项并填充 dcache。

### 3. 跨挂载跳转 `__follow_mount()`、`..` 越界与防死循环 `do_follow_link()`

路径解析中最容易踩坑的三大边界条件，全集中在下面这两个短小却精悍的函数以及 `follow_dotdot()` 中：

- 源码路径（`Linux 2.6.24`）：[`fs/namei.c`](https://elixir.bootlin.com/linux/v2.6.24/source/fs/namei.c)

```c
/* fs/namei.c (v2.6.24) —— 1. 向下跨越多层挂载点 */
static int __follow_mount(struct path *path)
{
	int res = 0;
	while (d_mountpoint(path->dentry)) {
		struct vfsmount *mounted = lookup_mnt(path->mnt, path->dentry);
		if (!mounted)
			break;
		dput(path->dentry);
		mntput(path->mnt);
		path->mnt = mounted;
		path->dentry = dget(mounted->mnt_root);
		res = 1;
	}
	return res;
}

/* fs/namei.c (v2.6.24 精简版) —— 2. 符号链接递归与防环路保护 */
static inline int do_follow_link(struct path *path, struct nameidata *nd)
{
	int err = -ELOOP;
	if (current->link_count >= MAX_NESTED_LINKS)   /* 防止内核栈递归溢出 (2.6.24 默认为 8) */
		goto loop;
	if (current->total_link_count >= 40)           /* 防止超长串行链拖垮 CPU (硬编码 40) */
		goto loop;
	cond_resched();
	current->link_count++;
	current->total_link_count++;
	err = __do_follow_link(path, nd);              /* 调用 i_op->follow_link + __vfs_follow_link */
	current->link_count--;                         /* 递归返回时递减深度，但 total 不清零 */
	return err;
loop:
	dput_path(path, nd);
	path_release(nd);
	return err;
}
```

**三大边界条件精讲**：

1. **为什么 `__follow_mount()` 要用 `while` 而不是 `if`？**
   因为同一个挂载点上可以**连续堆叠挂载**多个文件系统（A 挂在 `/mnt`，B 又挂在 `/mnt` 上把 A 遮住）。`while (d_mountpoint(path->dentry))` 会顺着 `mount_hashtable` 一路向上穿透，直到抵达最顶层可见文件系统的 `mnt_root`。
2. **`follow_dotdot()` 如何处理 `..` 越过挂载边界？**
   遇到 `..` 时，内核按顺序处理三种边界：
   - **触顶拦截**：若当前 `(nd->mnt, nd->dentry)` 已经等于进程根目录 `(fs->rootmnt, fs->root)`（兼容 `chroot` 牢笼），或当前文件系统没有父挂载（`mnt == mnt->mnt_parent`），则禁止继续向上，停留在原地。
   - **跨挂载点向上回退**：若当前 `nd->dentry == nd->mnt->mnt_root`（正处于子文件系统的相对根目录），则不能用 `d_parent`（子文件系统根的 `d_parent` 指向自己！），而是把 `(nd->mnt, nd->dentry)` 切换为 `(nd->mnt->mnt_parent, nd->mnt->mnt_mountpoint)`，并**循环继续检查**——因为可能存在堆叠挂载，需要穿透所有叠在同一处的挂载点后，再跳到父目录！
   - **常规回退**：若不在挂载根，直接取 `nd->dentry = nd->dentry->d_parent`，随后调用 `follow_mount()`（防止进程原本藏在某个被后来挂载遮盖的旧目录里，往上一退应当看到当前可见的最新挂载视图）。
3. **符号链接的“双计数器防线”与跨文件系统递归**：
   如果路径分量对应的 `inode` 定义了 `i_op->follow_link`，说明它是一个符号链接。`__do_follow_link()` 会读取链接目标字符串，如果目标以 `/` 开头就重置 `nd` 到进程根目录，然后**递归调用 `link_path_walk()`**。为了防止 `a -> b -> c -> a` 构成死循环或恶意构造超长链耗尽内核栈，Linux 2.6 在 `task_struct` 中设置了两道防线：`link_count` 限制递归嵌套深度（`Linux 2.6.24` 中 `MAX_NESTED_LINKS` 为 `8`，`Linux 2.6.11` 中上限为 `5`），`total_link_count` 限制单次路径查找累计展开的符号链接总数（硬编码 `40`），任一越界立即返回 `-ELOOP`（用户态报错 `Too many levels of symbolic links`）。

---

## 四、本机终端小观察（Zero-Setup Hands-on Peek）

我们可以在任意 Linux 终端上用两条完全只读的命令，直接“透视”内核当前的 `file_system_type` 注册链表和 `vfsmount` 挂载树。

### 1. 查看内核已注册的 `file_system_type` 链表

```bash
cat /proc/filesystems
```

典型输出节选：

```text
nodev   sysfs
nodev   tmpfs
nodev   proc
nodev   devtmpfs
nodev   sockfs
nodev   pipefs
nodev   ramfs
        btrfs
        vfat
```

- 第一列带 `nodev` 的（如 `proc`、`sysfs`、`pipefs`、`sockfs`），说明该 `file_system_type` 未设置 `FS_REQUIRES_DEV` 标志，是不依赖物理块设备的**虚拟/伪文件系统**（其中 `pipefs`、`sockfs` 甚至没有用户可见挂载点，仅在内核内部服务于管道和套接字）。
- 第一列为空的（如 `ext4`、`btrfs`、`vfat`），则是需要后端物理块设备的真实磁盘文件系统。

### 2. 透视当前进程的 `vfsmount` 挂载树拓扑

```bash
cat /proc/self/mountinfo | head -n 8
```

典型输出节选：

```text
47 1 0:42 / / rw,relatime shared:1 - btrfs /dev/sda3 rw,ssd
42 47 0:9 / /dev rw,nosuid shared:2 - devtmpfs devtmpfs rw,mode=755
45 42 0:29 / /dev/shm rw,nosuid,nodev shared:3 - tmpfs tmpfs rw
48 42 0:30 / /dev/pts rw,nosuid,noexec,relatime shared:4 - devpts devpts rw
49 47 0:28 / /sys rw,nosuid,nodev,noexec,relatime shared:5 - sysfs sysfs rw
56 47 0:27 / /proc rw,nosuid,nodev,noexec,relatime shared:12 - proc proc rw
```

每一行恰好对应内核里的一个 `struct vfsmount` 实例：
- **第 1 列与第 2 列**（如 `42 47`、`45 42`）：分别是本挂载的 ID 与父挂载的 ID（`mnt_parent`），清晰地勾勒出 `/dev/shm (45)` → `/dev (42)` → `/ (47)` 的父子挂载树！
- **第 3 列**（如 `0:29`）：对应 `super_block->s_dev` 的主次设备号。
- **第 4 列与第 5 列**（如 `/` 与 `/dev/shm`）：分别对应本次挂载的根路径（`mnt_root`）与在父目录树中的挂载点（`mnt_mountpoint`）。
- **第 6 列**（如 `rw,nosuid,noexec`）：直接反映 `vfsmount->mnt_flags` 上的独立挂载选项；`-` 之后则是文件系统类型（`s_type->name`）与源设备名（`mnt_devname`）。

> [!NOTE]
> `/proc/self/mountinfo` 是在 Linux `2.6.26` 才正式合入的接口；在纯 `2.6.24` 内核中，通常通过 `cat /proc/mounts` 或 `mount` 命令观察挂载表。现代 64 位 Linux 虽然新增了 `btrfs`、`cgroup2` 等文件系统类型，但底层 `vfsmount` 父子树与 `nodev` 伪文件系统的架构脉络与 `2.6.24` 一脉相承。

---

## 五、双书伴读导航（Dual-Book Reading Guide）

- **主干必读**：《深入 Linux 内核架构》第 8 章
  - `8.4.1 文件系统操作`：重点精读“1. 注册文件系统”、“2. 装载和卸载（`vfsmount` 结构、`mount` 系统调用与 `attach_recursive_mnt` / `commit_tree`）”，对照**图 8-4**（挂载层次树）与**图 8-6**（`do_new_mount` 流程图）理解 `d_mounted` 与 `mount_hashtable` 的协作。
  - `8.4.2 文件操作` 第 1 节“查找 inode”：精读 `nameidata`、`__link_path_walk`（**图 8-9**）、`do_lookup`、`__follow_mount` 与 `do_follow_link`（**图 8-10**）。
- **初读可略过**：
  - `8.4.1` 中的“共享子树（`MNT_SHARED` / 从属挂载传播算法）”与“自动过期（`mnt_expiry_mark`）”，以及 `8.5.3` 中涉及复杂 ACL 的权限检查细节；第一遍先牢牢掌握标准挂载树与路径查找主干。
- **底层补漏**：《深入理解 Linux 内核（第 3 版）》第 12 章《虚拟文件系统》
  - 阅读“文件系统处理（命名空间、文件系统安装、安装普通文件系统）”和“路径名查找（标准路径名查找、父路径名查找 `LOOKUP_PARENT`、符号链接的查找）”。ULK3 对 `link_path_walk()` 的每一步骤以及 `..` 跨越挂载边界的 4 种细分情形给出了近乎伪代码级的拆解，极适合与 PLKA 交叉对照。

---

## 六、自测思考题（Checkpoints）

### 思考 1：为什么 `follow_dotdot()` 在沿着 `mnt_parent` 退回父挂载点后，还需要继续循环，且退回普通 `d_parent` 后还要调用 `follow_mount()`？

<details>
<summary>💡 点击展开参考解析</summary>

这里藏着两个经典边界场景：

1. **为什么跨挂载回退要循环？** 假设我们在 `/mnt` 这个同一个挂载点上**连续堆叠挂载**了文件系统 A 和文件系统 B（B 遮住了 A）。当进程位于 B 的根目录执行 `..` 时，第一次把 `(mnt, dentry)` 切换为 `(B->mnt_parent, B->mnt_mountpoint)`，落到的其实是 **A 的根目录**（依然满足 `dentry == mnt->mnt_root`），而不是 `/mnt` 的父目录 `/`！因此必须继续循环，再次通过 `(A->mnt_parent, A->mnt_mountpoint)` 退回到根文件系统的 `/mnt` 目录项，最后再取 `d_parent` 才能正确回到 `/`。
2. **为什么取完 `d_parent` 后还要调 `follow_mount()`？** 设想一个进程早先 `cd` 进了 `/mnt/old_sub`，之后管理员把一块新硬盘挂载到了 `/mnt` 上，遮盖了旧的 `/mnt`。此时该进程在被遮盖的 `/mnt/old_sub` 里访问 `..`，按 `d_parent` 会退到旧 `/mnt` 的 `dentry`——而它现在已经是一个挂载点（`d_mounted > 0`）！调用 `follow_mount()` 会把进程平滑地“顶”到当前挂载在 `/mnt` 上的最顶层新文件系统根目录，保证命名空间视图的一致性。

</details>

### 思考 2：既然 `current->link_count` 已经能阻止符号链接死循环递归爆栈，为什么内核还要多此一举维护 `current->total_link_count`（上限 40）？

<details>
<summary>💡 点击展开参考解析</summary>

`link_count` 只统计**当前尚未返回的递归嵌套深度**（每次递归进入 `+1`，返回时 `-1`），它无法防住**串行展开的恶意长路径**。

举个例子：假设攻击者在当前目录创建了 50 个普通符号链接 `s1 -> dir`、`s2 -> dir`……或者一条包含上百个串联符号链接分量的路径 `s1/s2/s3/.../s100`。解析 `s1` 时 `link_count` 从 `0` 变 `1` 再变回 `0`，解析 `s2` 时又是 `0 -> 1 -> 0`，嵌套深度永远只有 `1`，完全绕过了 `link_count < MAX_NESTED_LINKS` 的检查！如果没有 `total_link_count`（在整次 `do_path_lookup()` 期间只增不减、上限硬编码为 40），恶意构造的串行链接链会让内核在单次系统调用中消耗大量 CPU 与 I/O 时间，构成拒绝服务风险。

</details>

### 思考 3：`struct vfsmount` 刻意把 `mnt_count` 放到结构体末尾，这和 `do_path_lookup()` 的高频执行有什么直接关系？

<details>
<summary>💡 点击展开参考解析</summary>

`do_path_lookup()` 是 Linux 内核中调用频率最高的路径之一（几乎每次 `open`/`stat`/`execve` 都要执行），每次查找起点都要对根挂载或工作目录挂载执行 `mntget()`（修改 `mnt_count`），查找结束再执行 `mntput()`。

在多核（SMP）CPU 上，如果高频原子修改的 `mnt_count` 与高频只读的 `mnt_flags`、`mnt_root`、`mnt_sb` 落在**同一个 CPU 缓存行（通常 64 字节）**内，那么 A 核执行 `mntget()` 写 `mnt_count` 时，会通过 MESI 缓存一致性协议使 B、C、D 核上包含 `mnt_flags` 的整个缓存行全部失效，引发严重的**伪共享（False Sharing）缓存行颠簸**。把 `mnt_count` 挪到结构体末尾，让它与前面的只读字段自然分隔在不同的缓存行里，是一个典型的用几行布局调整换取多核扩展性的内核工程技巧。

</details>

---

> 📚 **课程导航**：[上一课：08-1 VFS 四大天王](./08-1-vfs-four-core-objects.md) | [返回总目录](../../README.md) | [下一课：08-3 open/read/write 桥接层](./08-3-vfs-open-read-write.md)

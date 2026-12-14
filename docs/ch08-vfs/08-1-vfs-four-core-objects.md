> 📚 **课程导航**：[上一课：07-1 内核模块与热插拔](../ch07-modules/07-1-kernel-modules-and-hotplug.md) | [返回总目录](../../README.md) | [下一课：08-2 挂载树与路径名查找](./08-2-mounts-and-path-lookup.md)

# 08-1 VFS 四大天王：super_block、inode、dentry 与 file

> ⏱️ **预计阅读时间**：25 分钟
> 🐧 **内核版本基准**：`Linux 2.6.24`（底层机制与概念对照 `Linux 2.6.11`）
> 🔑 **核心关键词**：`VFS`、`super_block`、`inode`、`dentry`、`struct file`、`dcache`、`negative dentry`、`files_struct`

---

## 一、核心矛盾与设计取舍（Why Before How）

在 Linux 上执行一句平平无奇的 `cp /mnt/usb/TEST /tmp/test`，背后的底层世界可能天差地别：`/mnt/usb` 也许是 Windows 的 FAT32 U 盘，`/tmp` 是 Linux 原生的 Ext3 磁盘分区；甚至你还可以把 `/proc/version` 里的内核内存数据、或者远端服务器上的 NFS 文件，用完全相同的 `open()`、`read()`、`write()`、`close()` 系统调用来读写。

Linux 2.6 内核支持超过 40 种截然不同的文件系统，大致分为三类：
1. **基于磁盘的文件系统**：Ext2/Ext3、ReiserFS、XFS、FAT、ISO9660 等，管理本地块设备上的持久化存储；
2. **网络文件系统**：NFS、CIFS、Coda 等，把文件操作转化为网络协议报文；
3. **特殊/虚拟文件系统**：`procfs`、`sysfs`、`pipefs`、`sockfs` 等，根本不占任何磁盘块，内容由内核数据结构动态生成。

面对如此悬殊的底层实现，内核设计者必须做出三个逐层深入的关键抉择。

### 抉择 1：为什么不能取“最小公约数”，而要建立 VFS 通用文件模型？

- **朴素想法（Strawman）**：要么在 `sys_read()` 里写满 `if (fs == EXT3) ... else if (fs == FAT) ...` 的硬编码分支；要么只抽象出所有文件系统都共同支持的“最小交集”特性（例如因为 FAT 不支持权限位、符号链接和设备文件，就干脆让通用层都不支持它们）。
- **致命缺陷**：硬编码分支会让内核与具体文件系统死死耦合，每新增一种文件系统都要改动核心系统调用；而“最小交集”会让 Unix 最强大的特性（权限、硬链接、一切皆文件）荡然无存。
- **Linux 2.6 的取舍**：在用户空间与具体文件系统之间插入**虚拟文件系统（Virtual File System，VFS，又称 Virtual Filesystem Switch）**。VFS 采用的不是“最小交集”，而是**“最大通用文件模型（Common File Model）”**——以经典 Unix/Ext2 为蓝本定义完整的面向对象抽象（用 C 结构体 + 函数指针表模拟虚函数表）。原生 Ext2/Ext3 与 VFS 结构高度契合，转换几乎零开销；而像 FAT 这类磁盘上原本没有 `inode` 概念的文件系统，则由其驱动在内存中动态拼装出符合 VFS 规范的 `inode` 与函数指针表，彻底抹平底层差异。

### 抉择 2：为什么不把“文件名”直接存进 `struct inode` 里？

这是 VFS 架构中**最精妙也最容易让初学者困惑的设计**。既然 `struct inode` 代表一个文件，为什么它里面存了权限、大小、时间戳、数据块位置，偏偏唯独**没有文件名**，反而专门拆出一个纯内存对象 `struct dentry`（目录项对象）？

- **朴素想法（Strawman）**：直接在 `struct inode` 里加一个 `char i_name[256]` 字段，省去 `dentry` 这一层岂不更简单？
- **三大崩盘场景**：
  1. **硬链接（Hard Link）直接失效**：在 Unix 中，`/dirA/report.txt` 和 `/dirB/backup.txt` 可以通过硬链接指向**完全同一个文件实体**（同一个 `inode`，引用计数 `i_nlink == 2`），两者地位完全平等，删掉其中一个，另一个依然正常可读。如果文件名写死在 `inode` 里，一个 `inode` 就无法同时拥有多个合法路径名。
  2. **路径解析性能灾难**：解析 `/usr/bin/emacs` 时，如果每次 `open()` 都要从根目录开始，逐级读取目录数据块并在里面线性扫描字符串，即使数据块在页缓存里，高频打开文件也会慢得不可接受。
  3. **“查无此文件”的无底洞开销**：Shell 查找命令要顺着 `$PATH` 试探一串目录，动态链接器加载 `.so` 也要试探多个路径，大量查找最终返回 `ENOENT`。如果不在名称层做缓存，每次失败都要反复穿透到底层文件系统做无用功。
- **Linux 2.6 的取舍**：将“**文件实体**（`struct inode`）”与“**路径名称**（`struct dentry`）”彻底解耦！
  - `struct dentry` 在磁盘上没有一一对应的持久化格式，它是纯内存的“名称-索引节点粘合剂”，用 `d_name` 保存当前路径分量（如 `emacs`），用 `d_inode` 指向文件实体。
  - 多个硬链接对应多个 `dentry`，它们通过 `d_alias` 挂载到同一个 `inode->i_dentry` 链表上，实现“多路径 → 单 `inode`”。
  - 所有活跃和最近用过的 `dentry` 组成**目录项高速缓存（`dcache`）**，通过全局哈希表 `dentry_hashtable` 将路径解析加速到 O(1) 哈希查找。
  - 当查找一个不存在的文件时，VFS 依然为其分配一个 `dentry`，把 `d_inode` 设为 `NULL`——这就是**负目录项（Negative Dentry）**。下次再查同一个不存在的路径，直接在内存 `dcache` 命中并秒返 `ENOENT`，无需骚扰底层文件系统。

### 抉择 3：为什么在进程 fd 数组与 `dentry`/`inode` 之间，还要多一层 `struct file`？

- **朴素想法（Strawman）**：让进程的 fd 数组直接指向 `struct inode`，把当前读写偏移量 `f_pos` 存在 `inode` 里，或者直接存在进程的 fd 数组槽位里。
- **两难死局**：
  - 如果 `f_pos` 放在 `inode` 里：进程 A 和进程 B 各自独立 `open("/var/log/app.log")`，A 读了 100 字节，B 的读取位置也被莫名其妙推到了 100，彻底乱套！
  - 如果 `f_pos` 放在进程的 fd 槽位里：那么 `dup()`、`dup2()`（比如 Shell 里的 `2>&1` 重定向）以及 `fork()` 之后的父子进程，就无法共享同一个读写偏移量，导致输出互相覆盖。
- **Linux 2.6 的取舍**：引入**文件对象 `struct file`**，代表“**一次打开文件的会话状态（Open File Description）**”。每次独立 `open()` 都会创建一个全新的 `struct file`，独占一份 `f_pos`、`f_flags`、`f_mode`；而 `dup()` 或 `fork()` 只是复制了指向同一个 `struct file` 的指针，并把 `file->f_count` 引用计数加 1。

至此，VFS 的“四大天王”各司其职、边界清晰：
- **`super_block`**：代表一个**已挂载的文件系统实例**（管全局参数、脏 inode 链表、所有打开文件链表）；
- **`inode`**：代表一个**静态的文件实体**（管元数据、权限、大小、数据映射，不含文件名）；
- **`dentry`**：代表路径中的一个**命名分量与缓存节点**（管父子目录树、`dcache` 加速、硬链接别名、负目录项）；
- **`file`**：代表进程视角下的**一次打开文件交互会话**（管 `f_pos` 偏移量、打开标志、文件操作表 `f_op`）。

---

## 二、全景可视化图解（Mermaid Visual Map）

### 图 1：四层指针拓扑与 `dup()` / `fork()` / 独立 `open()` / 硬链接对照

下面这张拓扑图把进程、文件描述符、`file`、`dentry`、`inode` 与 `super_block` 之间的所有核心指针关系一次画透。重点观察：
- 进程 1 的 `fd[3]` 与 `fd[4]`（`dup()`）以及进程 2 的 `fd[3]`（`fork()`）共享 **同一个 `struct file A`**，因此共享同一份 `f_pos`；
- 进程 1 的 `fd[5]`（二次独立 `open()`）拥有 **全新的 `struct file B`**，独立维护 `f_pos`；
- 硬链接 `dentry 1 (a.txt)` 与 `dentry 2 (b.txt)` 指向 **同一个 `struct inode`**，并通过 `d_alias` 串入 `inode->i_dentry`。

```mermaid
flowchart LR
    subgraph P1["进程 1 (task_struct)"]
        FS1["files_struct / fdtable"]
        FD3["fd[3] (open a.txt)"]
        FD4["fd[4] (dup fd3)"]
        FD5["fd[5] (再次 open b.txt)"]
        FS1 --> FD3
        FS1 --> FD4
        FS1 --> FD5
    end

    subgraph P2["进程 2 (fork 自进程 1)"]
        FS2["files_struct / fdtable"]
        P2FD3["fd[3] (继承自父进程)"]
        FS2 --> P2FD3
    end

    subgraph FILE_LAYER["打开文件会话层 (struct file)"]
        FA["struct file A (f_pos=4, f_count=3, f_op)"]
        FB["struct file B (f_pos=0, f_count=1, f_op)"]
    end

    subgraph DENTRY_LAYER["目录项缓存层 (struct dentry / dcache)"]
        DA["struct dentry 1 (d_name='a.txt', d_alias)"]
        DB["struct dentry 2 (d_name='b.txt', d_alias)"]
        DNEG["Negative dentry (d_name='missing', d_inode=NULL)"]
    end

    subgraph INODE_LAYER["文件实体层 (struct inode)"]
        IN["struct inode (i_ino=826, i_nlink=2, i_op, i_fop, i_dentry)"]
    end

    subgraph SB_LAYER["文件系统实例层 (struct super_block)"]
        SB["struct super_block (s_dev, s_blocksize, s_op, s_dirty, s_files)"]
    end

    FD3 --> FA
    FD4 --> FA
    P2FD3 --> FA
    FD5 --> FB

    FA -->|"f_path.dentry"| DA
    FB -->|"f_path.dentry"| DB

    DA -->|"d_inode"| IN
    DB -->|"d_inode"| IN
    IN -.->|"i_dentry 双向链表"| DA
    IN -.->|"i_dentry 双向链表"| DB

    IN -->|"i_sb"| SB
    DA -.->|"d_sb"| SB
```

### 图 2：`struct dentry` 生命周期与 `dcache` 四态流转

`dentry` 对象从名为 `dentry_cache` 的 slab 缓存中分配，生命周期严格遵循四种状态（`free`、`in use`、`unused`、`negative`）。注意：`unused` 和 `negative` 的 `dentry` 依然留在全局散列表 `dentry_hashtable` 中以便秒级复用，同时挂在全局 LRU 链表 `dentry_unused` 上等待内存紧张时由 `prune_dcache()` 从链表尾部淘汰。

```mermaid
stateDiagram-v2
    [*] --> Free: slab 分配器 dentry_cache
    Free --> InUse: d_alloc + d_add 绑定有效 inode (d_count 大于 0)
    Free --> Negative: 路径查找失败 (d_inode 为 NULL, 挂入 dentry_hashtable)
    InUse --> Unused: dput 使 d_count 降为 0 (移入 LRU 链表 dentry_unused 头部)
    Unused --> InUse: d_lookup 哈希命中 + dget (d_count 恢复大于 0)
    InUse --> Negative: unlink 删除文件后 d_delete 断开 d_inode
    Negative --> InUse: create 创建同名文件并 d_instantiate 绑定新 inode
    Unused --> Free: 内存紧张时 prune_dcache 从 LRU 尾部淘汰
    Negative --> Free: prune_dcache 从 LRU 尾部淘汰并回收至 slab
```

---

## 三、核心数据结构与源码切片精讲（Curated Code Tour）

以下所有源码切片均严格取自 **Linux 2.6.24**，并剔除了调试宏、审计与安全钩子等非主干噪音，方便直击指针骨架。

### 切片 1：`struct super_block` 与 `struct inode`

源码路径：[`include/linux/fs.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/fs.h)

```c
struct super_block {
    struct list_head        s_list;         /* 链入全局 super_blocks 链表 */
    dev_t                   s_dev;          /* 底层设备号（虚拟 FS 也有匿名编号） */
    unsigned long           s_blocksize;    /* 文件系统块大小（字节，如 4096） */
    unsigned char           s_blocksize_bits; /* log2(s_blocksize) */
    unsigned char           s_dirt;         /* 超级块自身是否已脏 */
    unsigned long long      s_maxbytes;     /* 支持的最大单文件字节数 */
    struct file_system_type *s_type;        /* 所属文件系统类型（如 ext3_fs_type） */
    const struct super_operations *s_op;    /* 超级块方法表（alloc/write/sync 等） */
    struct dentry           *s_root;        /* 该文件系统根目录的 dentry */

    struct list_head        s_inodes;       /* 本文件系统所有 inode 链表 */
    struct list_head        s_dirty;        /* 脏 inode 链表（回写时无需扫描全部） */
    struct list_head        s_io;           /* 已选中待回写的 inode 链表 */
    struct list_head        s_files;        /* 本文件系统所有已打开的 struct file */
    struct block_device     *s_bdev;        /* 底层块设备（虚拟 FS 为 NULL） */
    void                    *s_fs_info;     /* 具体文件系统私有数据指针 */
};

struct inode {
    struct hlist_node       i_hash;         /* 链入全局 inode_hashtable 散列表 */
    struct list_head        i_list;         /* 按状态链入 unused / in_use / s_dirty */
    struct list_head        i_sb_list;      /* 链入所属 super_block->s_inodes */
    struct list_head        i_dentry;       /* 指向本 inode 的所有硬链接 dentry 表头 */
    unsigned long           i_ino;          /* 本文件系统内唯一的 inode 编号 */
    atomic_t                i_count;        /* 内核内存引用计数（dentry/进程持有） */
    unsigned int            i_nlink;        /* 磁盘上的硬链接计数（归 0 才释放数据） */
    uid_t                   i_uid;          /* 所有者 UID */
    gid_t                   i_gid;          /* 所属组 GID */
    loff_t                  i_size;         /* 文件长度（字节） */
    umode_t                 i_mode;         /* 文件类型（普通/目录/链接/设备）与权限 */

    const struct inode_operations *i_op;    /* 结构/元数据操作：lookup/create/unlink */
    const struct file_operations  *i_fop;   /* 默认文件数据操作：打开时赋给 file->f_op */
    struct super_block      *i_sb;          /* 所属文件系统的超级块 */
    struct address_space    *i_mapping;     /* 指向页缓存基数树（管理文件数据页） */
    union {
        struct pipe_inode_info *i_pipe;     /* 管道专用信息 */
        struct block_device    *i_bdev;     /* 块设备文件专用信息 */
        struct cdev            *i_cdev;     /* 字符设备文件专用信息 */
    };
};
```

**关键设计亮点解析**：
- **为什么 `inode` 同时有 `i_count` 和 `i_nlink` 两个计数器？**
  - `i_nlink` 记录磁盘目录树中有多少个硬链接指向它；`i_count` 记录内存中有多少个打开的 `file` 或内核路径正在使用它。
  - 这解释了 Linux 一个经典现象：**进程打开一个大日志文件后，管理员执行 `rm` 删除了它，磁盘空间却没有立刻释放！** 原因正是 `unlink()` 只把 `i_nlink` 减到了 0，但只要进程还没 `close()`，`i_count` 依然大于 0，内核就会推迟调用 `delete_inode` 释放磁盘块，直到进程关闭文件使两者双双归零。
- **`i_op` 与 `i_fop` 的分工**：`inode_operations` 负责**目录结构与元数据操作**（如 `lookup`、`create`、`mkdir`、`unlink`、`rename`）；而 `file_operations` 负责**文件数据流操作**（如 `read`、`write`、`llseek`、`mmap`）。打开文件时，VFS 会把 `inode->i_fop` 拷贝给新创建的 `file->f_op`。

### 切片 2：`struct dentry` 与 `struct dentry_operations`

源码路径：[`include/linux/dcache.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/dcache.h)

```c
struct dentry {
    atomic_t                d_count;        /* 引用计数（归 0 后进入 LRU 链表） */
    unsigned int            d_flags;        /* 标志，如 DCACHE_UNHASHED */
    spinlock_t              d_lock;         /* 保护本 dentry 的细粒度自旋锁 */
    struct inode            *d_inode;       /* 关联的 inode；NULL 表示负目录项 */

    /* 以下 3 个字段由 __d_lookup 高频访问，刻意紧邻以落入同一 CPU 缓存行 */
    struct hlist_node       d_hash;         /* 链入全局 dentry_hashtable 散列表 */
    struct dentry           *d_parent;      /* 父目录 dentry（根目录指向自身） */
    struct qstr             d_name;         /* 当前路径分量（字符串 + 长度 + 哈希值） */

    struct list_head        d_lru;          /* 链入全局 LRU 链表 dentry_unused */
    union {
        struct list_head    d_child;        /* 链入父目录的 d_subdirs 子项链表 */
        struct rcu_head     d_rcu;          /* RCU 延迟释放钩子 */
    } d_u;
    struct list_head        d_subdirs;      /* 若自身为目录，保存所有子 dentry 链表 */
    struct list_head        d_alias;        /* 链入 inode->i_dentry（串联硬链接别名） */
    struct dentry_operations *d_op;   /* 文件系统自定义 dentry 回调 */
    struct super_block      *d_sb;          /* 所属文件系统的超级块 */
    int                     d_mounted;      /* 若为挂载点，记录挂载于此的文件系统数 */
    unsigned char           d_iname[DNAME_INLINE_LEN_MIN]; /* 短文件名内联缓冲区 */
};

struct dentry_operations {
    int  (*d_revalidate)(struct dentry *, struct nameidata *); /* NFS 校验缓存有效性 */
    int  (*d_hash)(struct dentry *, struct qstr *);            /* 自定义哈希函数 */
    int  (*d_compare)(struct dentry *, struct qstr *, struct qstr *); /* FAT 忽略大小写 */
    int  (*d_delete)(struct dentry *);                         /* d_count 归 0 时调用 */
    void (*d_release)(struct dentry *);                        /* 释放回 slab 前调用 */
    void (*d_iput)(struct dentry *, struct inode *);           /* 解绑 inode 时调用 */
};
```

**关键设计亮点解析**：
- **缓存行亲和（Cacheline Alignment）**：内核开发者把 `__d_lookup()` 每次必读的 `d_hash`、`d_parent`、`d_name` 紧挨着排布，让热路径查找尽量在一次 L1 Cache 读取内完成。
- **短文件名内联优化（`d_iname`）**：绝大多数文件名不超过 16~36 字节，如果每个 `dentry` 都要额外 `kmalloc()` 一次字符串内存，既慢又碎。因此短文件名直接塞进 `dentry` 尾部的 `d_iname` 数组，让 `d_name.name` 指向它，零额外分配！
- **只存当前分量**：路径 `/usr/bin/emacs` 对应的最末级 `dentry` 中，`d_name` 只存 `"emacs"`，父目录关系完全由 `d_parent` 指针向上串联。

### 切片 3：`files_struct`、`fdtable` 与 `struct file`

源码路径：[`include/linux/file.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/file.h) 与 [`include/linux/fs.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/fs.h)

```c
/* include/linux/file.h */
struct fdtable {
    unsigned int            max_fds;        /* 当前 fd 数组容量上限 */
    struct file             **fd;           /* 指针数组：fd 号即下标，指向 struct file */
    fd_set                  *close_on_exec; /* exec() 时自动关闭的 fd 位图 */
    fd_set                  *open_fds;      /* 当前已分配 fd 的位图 */
    struct rcu_head         rcu;            /* 支持 RCU 无锁读取扩容 */
};

struct files_struct {
    atomic_t                count;          /* 共享该表的线程数（多线程 CLONE_FILES） */
    struct fdtable          *fdt;           /* 当前生效的 fdtable（RCU 指针） */
    struct fdtable          fdtab;          /* 内嵌初始 fdtable，避免小进程额外分配 */
    int                     next_fd;        /* 下一个待分配的最小空闲 fd 提示 */
    struct embedded_fd_set  close_on_exec_init;
    struct embedded_fd_set  open_fds_init;
    struct file             *fd_array[NR_OPEN_DEFAULT]; /* 初始内嵌数组（32位为32，64位为64） */
};

/* include/linux/fs.h */
struct file {
    union {
        struct list_head    fu_list;        /* 链入 super_block->s_files */
        struct rcu_head     fu_rcuhead;
    } f_u;
    struct path             f_path;         /* 封装 vfsmount 与 dentry 指针 */
#define f_dentry            f_path.dentry
#define f_vfsmnt            f_path.mnt
    const struct file_operations *f_op;     /* 文件操作方法表（read/write/llseek 等） */
    atomic_t                f_count;        /* 引用计数（dup/fork 递增，归 0 触发 release） */
    unsigned int            f_flags;        /* open() 标志：O_RDONLY/O_NONBLOCK 等 */
    mode_t                  f_mode;         /* 读写权限模式：FMODE_READ/FMODE_WRITE */
    loff_t                  f_pos;          /* 当前文件读写偏移量（核心状态！） */
    struct file_ra_state    f_ra;           /* 顺序预读（readahead）状态机 */
    struct address_space    *f_mapping;     /* 通常指向 inode->i_mapping */
};
```

### 四大核心对象与三种共享场景速查表

| 场景 | `files_struct` / `fd` 槽位 | `struct file`（及 `f_pos`） | `struct dentry` | `struct inode` |
| :--- | :--- | :--- | :--- | :--- |
| **`dup(fd1)` / `dup2()`** | 同一进程内新增不同 fd 号 | **共享同一个**（`f_count++`，偏移量联动） | 共享同一个 | 共享同一个 |
| **`fork()` 子进程** | 复制一份独立 `files_struct`，同 fd 号 | **共享同一个**（`f_count++`，偏移量联动） | 共享同一个 | 共享同一个 |
| **同路径二次 `open()`** | 新增不同 fd 号 | **各自独立创建**（`f_pos` 互不干扰） | 共享同一个 | 共享同一个 |
| **不同硬链接各自 `open()`** | 新增不同 fd 号 | **各自独立创建** | **各自独立**（`d_name` 不同） | **共享同一个**（`i_ino` 相同） |

---

## 四、本机终端小观察（Zero-Setup Hands-on Peek）

### 实验 1：运行本仓库实测程序验证 `fd -> file -> inode` 三层关系

我们已经在 [`examples/ch08/fd_file_inode_share.c`](../../examples/ch08/fd_file_inode_share.c) 中编写了一个 80 行的纯用户态 C 实验程序：它先创建临时文件写入 16 字节并回到文件头，随后分别通过 `dup(fd1)` 得到 `fd_dup`，通过再次 `open()` 得到 `fd_new`，最后从 `fd1` 读取 4 字节并观察三个描述符的当前偏移量 `f_pos` 与底层 `st_ino`。

在仓库根目录直接编译并运行：

```bash
make -C examples bin/fd_file_inode_share && ./examples/bin/fd_file_inode_share
```

典型输出如下（fd 编号与 inode 号会因当前环境略有不同）：

```text
=== 1. 验证两个独立 open() 共享同一个 inode ===
  fd1    (3) -> ino=826
  fd_new (5) -> ino=826

=== 2. 通过 fd1 读取前 4 字节: "0123" ===
  fd1    当前偏移量 f_pos = 4
  fd_dup 当前偏移量 f_pos = 4 (与 fd1 联动：共享同一 struct file!)
  fd_new 当前偏移量 f_pos = 0 (独立为 0：各自拥有 struct file!)
[PASS] VFS fd -> struct file -> struct inode 层次关系验证通过！
```

### 实验 2：用 `stat` 直观对比硬链接与符号链接的 `dentry` / `inode` 差异

在 `/tmp` 下创建一对硬链接与符号链接，用 `stat` 观察 `Inode` 和 `Links` 字段（实验后自动清理）：

```bash
mkdir -p /tmp/vfs_link_peek && cd /tmp/vfs_link_peek
echo "hello vfs" > orig.txt
ln orig.txt hard.txt
ln -s orig.txt soft.txt
stat -c '%n | Inode=%i | Links=%h | Type=%F' orig.txt hard.txt soft.txt
rm -rf /tmp/vfs_link_peek
```

典型输出：

```text
orig.txt | Inode=918273 | Links=2 | Type=regular file
hard.txt | Inode=918273 | Links=2 | Type=regular file
soft.txt | Inode=918274 | Links=1 | Type=symbolic link
```

- `orig.txt` 与 `hard.txt` 拥有**完全相同的 `Inode` 号**且 `Links=2`：对应两个 `dentry` 指向同一个 `inode`。
- `soft.txt` 拥有**独立的 `Inode` 号**（`918274`），文件类型为 `symbolic link`：它的 `inode` 数据段里存的只是目标路径字符串 `"orig.txt"`。

> [!NOTE]
> 在现代 64 位 Linux（如 5.x/6.x）上运行上述实验，VFS 四大核心对象的语义和拓扑关系与 Linux 2.6.24 **完全一致**。细微差异在于：`NR_OPEN_DEFAULT` 在 64 位架构上为 64（32 位架构为 32）；此外若想在 `/proc/slabinfo` 中直接查看 `dentry` 和 `inode_cache` 的对象数量，现代发行版通常需要 `sudo` 权限。

---

## 五、双书伴读导航（Dual-Book Reading Guide）

- **主干必读**：《深入 Linux 内核架构》第 8 章
  - `8.1 文件系统类型` & `8.2 通用文件模型`（含 `8.2.1 inode`、`8.2.2 链接`、`8.2.3 编程接口`、`8.2.4 将文件作为通用接口`）：建立 VFS 抽象层直觉，重点看**图 8-1**（VFS 抽象层）与**图 8-2**（`/usr/bin/emacs` 查找过程）。
  - `8.3 VFS 的结构`（`8.3.1 结构概观` ~ `8.3.5 目录项缓存`）：本章核心！精读**图 8-3**（VFS 各组件相互关系），吃透 `inode`、`files_struct`/`fdtable`/`file`、`file_operations`、`dentry` 与 `dcache` 的组织方式。
  - `8.4.1 文件系统操作` 中的「超级块管理」小节：配合本课查阅 `struct super_block` 与 `struct super_operations` 的完整定义。
- **初读可略过**：
  - `8.3.4 节` 中的 `altroot` / `altrootmnt`（早期 Sparc 上仿真 SunOS 个性的历史遗留字段）；
  - `8.3.5 节` 中 `d_alloc_anon`（主要用于 NFS 无状态文件句柄反向构造 dentry）以及 RCU 延迟释放的锁细节；
  - `super_operations` 中针对特定日志/网络文件系统的冷门回调（如 `unlockfs`、`umount_begin`、`show_options`）。
- **底层补漏**：《深入理解 Linux 内核（第 3 版）》第 12 章「虚拟文件系统」
  - 强烈推荐精读「`通用文件模型`」（**图 12-2** 极简明了地画出了多进程/硬链接与四大对象的关系）、「`目录项对象`」与「`目录项高速缓存`」（对 dentry 的**四种状态**归纳得最为透彻），以及「`与进程相关的文件`」（**图 12-3** fd 数组与 `fget()`/`fput()` 引用计数逻辑）。

---

## 六、自测思考题（Checkpoints）

### 思考题 1：删除正在被写入的日志文件，磁盘空间为什么没有立即释放？
某线上服务的 `/var/log/app.log` 占用了 20GB 磁盘空间，运维同学直接执行 `rm /var/log/app.log` 后，用 `ls` 已经看不到该文件，但 `df -h` 发现磁盘占用纹丝不动。请结合 `dentry`、`inode->i_nlink` 和 `inode->i_count` 的变化过程解释原因，并说明为什么用 `> /var/log/app.log` 清空文件反而能立刻释放空间。

<details>
<summary>💡 点击展开参考解析</summary>

1. **`rm`（底层调用 `unlink`）做了什么**：它只是把父目录中指向 `app.log` 的目录项移除（对应内存 `dentry` 变为负目录项或被释放），并将 `inode->i_nlink` 从 1 减为 0。由于服务进程仍持有打开该文件的 `struct file`，进而持有 `inode->i_count > 0`，VFS 在 `iput()` 中发现对象仍在被使用，**不会**调用 `super_operations->delete_inode` 去回收磁盘数据块。只有当服务进程关闭该 fd（或重启进程）使 `i_count` 也归零时，磁盘空间才会真正释放。
2. **为什么 `> /var/log/app.log` 能立刻释放空间**：Shell 重定向会以 `O_TRUNC` 标志打开原文件，触发 `inode_operations->truncate` 将 `inode->i_size` 截断为 0 并立即释放对应的数据块，同时不破坏原有路径与 `inode` 绑定关系。

</details>

### 思考题 2：如果一个程序频繁尝试打开大量随机生成的不存在的文件名，会对 `dcache` 造成什么影响？
我们知道负目录项（Negative Dentry）可以加速重复查找不存在文件的速度。但如果有恶意或异常程序不断 `stat("/tmp/rand_1")`, `stat("/tmp/rand_2")`, ..., `stat("/tmp/rand_1000000")`，内核内存会被无限耗尽吗？VFS 是如何应对的？

<details>
<summary>💡 点击展开参考解析</summary>

不会被无限耗尽，但会带来显著的内存压力和 LRU 抖动：
1. 每次查找不存在的路径，VFS 确实会创建一个 `d_inode == NULL` 的负目录项并放入 `dentry_hashtable`。
2. 但负目录项在查找结束后引用计数 `d_count` 立刻降为 0，并被放入全局 LRU 链表 `dentry_unused` 中。
3. 当物理内存紧张触发内存回收（`shrink_slab` → `prune_dcache`）时，内核会从 `dentry_unused` 的尾部批量回收最久未使用的 `unused` 和 `negative` 目录项，归还给 slab 分配器。不过极端情况下大量一次性负目录项仍会冲刷掉原本热点的有效 `dentry`，降低缓存命中率。

</details>

### 思考题 3：为什么目录（directory）通常不允许用户随意创建硬链接？
硬链接本质上只是多建一个 `dentry` 指向同一个 `inode`。既然普通文件可以有多个硬链接，为什么 POSIX 和 Linux 禁止对目录创建硬链接？如果允许，会对 VFS 的数据结构和遍历带来什么灾难？

<details>
<summary>💡 点击展开参考解析</summary>

允许目录硬链接会把文件系统的**有向无环树（Tree）破坏成带环图（Cycle）**，引发三大灾难：
1. **父目录指针 `d_parent` 与 `..` 语义崩塌**：目录必须有唯一的父目录（`..` 指向谁？`dentry->d_parent` 指向谁？）。如果 `/a/dir` 和 `/b/dir` 指向同一个目录 `inode`，`cd /a/dir && cd ..` 到底该回到 `/a` 还是 `/b` 就会产生歧义。
2. **遍历死循环**：`find`、`tar`、`du` 等递归工具会陷入无限循环。
3. **孤立环导致空间泄漏**：如果子目录硬链接指向祖先目录，即使断开外部入口，环内各目录的 `i_nlink` 依然互相引用大于 0，导致磁盘空间永久无法回收（类似无 GC 的引用计数循环引用问题）。因此 Linux 在 `vfs_link()` 中明确拒绝目录硬链接，而改用**符号链接**或**绑定挂载（bind mount）**来满足跨路径访问目录的需求。

</details>

---

> 📚 **课程导航**：[上一课：07-1 内核模块与热插拔](../ch07-modules/07-1-kernel-modules-and-hotplug.md) | [返回总目录](../../README.md) | [下一课：08-2 挂载树与路径名查找](./08-2-mounts-and-path-lookup.md)

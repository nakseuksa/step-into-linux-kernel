> 📚 **课程导航**：[上一课：08-2 挂载树与路径名查找](./08-2-mounts-and-path-lookup.md) | [返回总目录](../../README.md) | [下一课：09-1 Ext2 磁盘布局美学](../ch09-ext-filesystems/09-1-ext2-disk-layout.md)

# 08-3 open / read / write 的奇幻漂流：VFS 标准函数桥接层

> ⏱️ **预计阅读时间**：18 分钟 ｜ 🐧 **内核版本基准**：Linux 2.6.24（含 2.6.11 底层机制对照） ｜ 🏷️ **核心关键词**：`sys_open`、`fd_install`、`vfs_read`、`do_sync_read`、`generic_file_aio_read`、`do_generic_mapping_read`、`permission`

---

## 一、核心矛盾与设计取舍（Why Before How）

上一课我们已经跟着 `path_lookup()` 穿过了挂载树和目录项缓存，终于拿到了目标文件的 `dentry` 和 `inode`。但对应用程序而言，它每天打交道的是最朴素的三板斧：`open()`、`read()`、`write()`。

如果让你从零设计 VFS 层的系统调用桥接逻辑，直觉上很容易写出下面这套“教科书式”的朴素方案：

1. **打开文件**：`open()` 时先顺着路径找到 `inode`，新建一个文件对象，最后再找个空闲的文件描述符（fd）填进去。
2. **读写分发**：给每个文件系统（Ext2、Ext3、ReiserFS、XFS、FAT、块设备……）各自实现一套完整的 `read()`、`write()`、`readv()`、`writev()`、`aio_read()`、`aio_write()`，并各自编写一套“查页缓存 → 预读 → 缺失分配页 → 拷贝到用户态”的循环。
3. **权限检查**：直接对比 `current->uid == inode->i_uid`，如果是 `root`（UID 0）就无条件放行一切操作。

这套朴素方案在真实生产内核中会立刻撞上三堵硬墙：

- **并发竞态与资源浪费（`open` 的顺序陷阱）**：如果等路径查找甚至创建磁盘文件（`O_CREAT`）全部做完之后，才发现进程的 fd 表已经满了（达到 `RLIMIT_NOFILE`），就得痛苦地回滚刚创建的文件；反过来，如果在 `struct file` 还没初始化完时就把它塞进 `current->files->fdt->fd[fd]`，多线程共享同一个 `files_struct` 时，另一个线程就可能拿着这个 fd 读到半成品对象导致内核崩溃。
- **代码爆炸与接口碎片化（读写路径的重复造轮子）**：Linux 2.6 支持几十种文件系统，但对于“常规文件经由页缓存读写”这件事，90% 的逻辑（按页切分偏移量、查页缓存、触发同步/异步预读、处理 `O_DIRECT`、拷贝至用户空间）完全相同！如果每个文件系统都抄一遍，不仅维护是一场灾难，而且当内核引入分散-聚集 I/O（`readv`/`writev`）和异步 I/O（AIO）时，所有文件系统都得跟着大改。
- **粗粒度特权的失控（权限模型的漏洞）**：真实世界不仅有传统 POSIX 的 `rwx`（自主访问控制 DAC），还有只读挂载（`ROFS`）、不可变属性（`chattr +i`）、POSIX ACL、细粒度 Linux 能力（Capabilities）以及 SELinux/AppArmor 等强制访问控制（LSM）。如果简单按“UID 0 放行”硬编码，就连“不能把一个没有 `x` 位的普通文本文件当程序执行”这种基本安全底线都会被击穿。

**Linux 2.6.24 的架构取舍非常优雅，可以概括为三条“桥接法则”**：

1. **先占坑、后装配、最后发布**：`do_sys_open()` 先用 `get_unused_fd_flags()` 占住最小的空闲 fd 槽位（快速失败），再通过 `do_filp_open()` 完成路径查找、权限校验、`struct file` 初始化以及 `inode->i_fop` 挂载，直到一切就绪后才调用 `fd_install()` 将其对进程（及其所有共享线程）可见。
2. **同步向异步收敛、具体向通用汇聚**：`vfs_read()` / `vfs_write()` 既兼容老式同步方法 `f_op->read`，又提供标准适配器 `do_sync_read()`，将单缓冲区包装成长度为 1 的 `iovec` 与同步 `kiocb`，统一路由到 `f_op->aio_read`（常规文件几乎都直接复用 `generic_file_aio_read()`）。文件系统只需实现最底层的 `address_space_operations->readpage`（告诉内核“文件第 N 页在磁盘哪个块”），就能白嫖整套页缓存与预读引擎。
3. **分层漏斗式权限裁决**：`permission()` 按“硬件/只读与不可变硬拦截 → 文件系统定制/通用 DAC（UID/ACL/GID） → Capabilities 细粒度豁免 → LSM 安全钩子终审”的严格顺序逐级裁决，把策略与机制解耦得清清楚楚。

---

## 二、全景可视化图解（Mermaid Visual Map）

### 图 1：`sys_open()` 如何将 fd 槽位、`struct file` 与 `inode->i_fop` 组装成型

```mermaid
flowchart LR
    subgraph S1["进程打开文件表 (current->files)"]
        FDT["fdtable->fd 数组"]
        FD3["fd[3] (get_unused_fd_flags 占位)"]
        FDT --> FD3
    end

    subgraph S2["打开文件实例 (struct file)"]
        FILE["struct file (get_empty_filp 分配)"]
        FPOS["f_pos / f_flags / f_mode"]
        FOP["f_op (文件操作函数表)"]
        FMAPPING["f_mapping (指向页缓存)"]
        FRA["f_ra (预读状态机)"]
        FILE --- FPOS
        FILE --- FOP
        FILE --- FMAPPING
        FILE --- FRA
    end

    subgraph S3["VFS 命名与存储对象"]
        DENTRY["struct dentry + struct vfsmount"]
        INODE["struct inode (open_namei 定位)"]
        IFOP["inode->i_fop (如 ext3_file_operations)"]
        ADDR["inode->i_mapping (struct address_space)"]
        SB["sb->s_files (超级块打开文件链表)"]
        DENTRY --> INODE
        INODE --> IFOP
        INODE --> ADDR
    end

    FD3 -->|"最后一步 fd_install() 发布"| FILE
    FILE -->|"f_path.dentry / f_path.mnt"| DENTRY
    FOP -->|"fops_get(inode->i_fop)"| IFOP
    FMAPPING -->|"关联同一地址空间"| ADDR
    FILE -->|"file_move() 挂入"| SB
```

### 图 2：`sys_read()` 经由同步/异步统一桥接层滑向页缓存的执行流

```mermaid
flowchart TD
    A["用户态 read(fd, buf, count)"] --> B["sys_read() (fs/read_write.c)"]
    B --> C["fget_light(fd) 快速定位 struct file"]
    C --> D["file_pos_read() 读取当前 f_pos"]
    D --> E["vfs_read() 检查 FMODE_READ / access_ok / rw_verify_area"]
    E --> F{"file->f_op->read 存在吗?"}
    F -->|"是 (如特殊设备或指向 do_sync_read)"| G["调用 file->f_op->read()"]
    F -->|"否 (留空则自动回退)"| H["do_sync_read() 封装 iovec 与 sync kiocb"]
    G -->|"常规文件系统大多直接指向"| H
    H --> I["filp->f_op->aio_read() (通常为 generic_file_aio_read)"]
    I --> J{"是否设置了 O_DIRECT 标志?"}
    J -->|"是"| K["generic_file_direct_IO() 绕过页缓存直达块层"]
    J -->|"否"| L["do_generic_file_read() -> do_generic_mapping_read()"]
    L --> M["find_get_page() 查询页缓存 Radix 树"]
    M --> N{"页已在缓存且 PageUptodate?"}
    N -->|"未命中"| O["page_cache_sync_readahead() 同步预读或分配冷页"]
    O --> P["mapping->a_ops->readpage() 从磁盘加载数据页"]
    N -->|"命中但带 PG_readahead"| Q["page_cache_async_readahead() 触发后台异步预读"]
    N -->|"命中且最新"| R["mark_page_accessed() 标记活跃度"]
    P --> R
    Q --> R
    R --> S["file_read_actor() 执行 copy_to_user 拷贝至用户态"]
    S --> T["若返回 -EIOCBQUEUED 则 wait_on_sync_kiocb() 睡眠等待"]
    T --> U["file_pos_write() 更新 f_pos 并 fput_light() 返回"]
```

### 图 3：`permission()` 权限检查的分层裁决漏斗

```mermaid
flowchart TD
    P0["permission(inode, mask, nd) (fs/namei.c)"] --> P1{"请求 MAY_WRITE?"}
    P1 -->|"是"| P2{"IS_RDONLY(inode) 或 IS_IMMUTABLE(inode)?"}
    P2 -->|"是"| P3["硬拦截: 返回 -EROFS 或 -EACCES (root 也无法绕过)"]
    P2 -->|"否"| P4["清除 MAY_APPEND 得 submask"]
    P1 -->|"否"| P4
    P4 --> P5{"inode->i_op->permission 存在?"}
    P5 -->|"是"| P6["调用文件系统自定义权限检查"]
    P5 -->|"否"| P7["调用 generic_permission(inode, submask, check_acl)"]
    P7 --> P8{"current->fsuid == inode->i_uid?"}
    P8 -->|"是"| P9["mode 右移 6 位 (取所有者 rwx)"]
    P8 -->|"否"| P10{"存在 POSIX ACL 且设置了组掩码?"}
    P10 -->|"是"| P11["check_acl(): 拒绝则转能力检查, 通过则返回 0"]
    P10 -->|"否"| P12{"in_group_p(inode->i_gid)?"}
    P12 -->|"是"| P13["mode 右移 3 位 (取所属组 rwx)"]
    P12 -->|"否"| P14["保留低 3 位 (取其他用户 rwx)"]
    P9 --> P15{"(mode & mask & RWX) == mask?"}
    P13 --> P15
    P14 --> P15
    P15 -->|"是"| P18["进入 LSM 终审: security_inode_permission()"]
    P15 -->|"否"| P16["check_capabilities: 检查 CAP_DAC_OVERRIDE 与 CAP_DAC_READ_SEARCH"]
    P11 -->|"返回 -EACCES"| P16
    P16 -->|"具备豁免能力"| P18
    P16 -->|"无权"| P17["返回 -EACCES"]
    P6 -->|"返回 0"| P18
```

---

## 三、核心数据结构与源码切片精讲（Curated Code Tour）

### 切片 1：`do_sys_open()` 与 `__dentry_open()` —— fd 与 `struct file` 的装配线

> 🔗 源码位置：[`fs/open.c`](https://elixir.bootlin.com/linux/v2.6.24/source/fs/open.c)（Linux `v2.6.24`）

```c
long do_sys_open(int dfd, const char __user *filename, int flags, int mode)
{
    char *tmp = getname(filename);
    int fd = PTR_ERR(tmp);

    if (!IS_ERR(tmp)) {
        fd = get_unused_fd_flags(flags);
        if (fd >= 0) {
            struct file *f = do_filp_open(dfd, tmp, flags, mode);
            if (IS_ERR(f)) {
                put_unused_fd(fd);
                fd = PTR_ERR(f);
            } else {
                fsnotify_open(f->f_path.dentry);
                fd_install(fd, f);
            }
        }
        putname(tmp);
    }
    return fd;
}
```

而在 `do_filp_open()` 经由 `open_namei()` 找到目标 `dentry` 和 `vfsmount` 后，真正把 `inode` 与 `struct file` 焊接在一起的是 `nameidata_to_filp()` 内部的 `__dentry_open()`：

```c
static struct file *__dentry_open(struct dentry *dentry, struct vfsmount *mnt,
                                  int flags, struct file *f,
                                  int (*open)(struct inode *, struct file *))
{
    struct inode *inode;
    int error;

    f->f_flags = flags;
    f->f_mode = ((flags + 1) & O_ACCMODE) | FMODE_LSEEK | FMODE_PREAD | FMODE_PWRITE;
    inode = dentry->d_inode;

    f->f_mapping = inode->i_mapping;
    f->f_path.dentry = dentry;
    f->f_path.mnt = mnt;
    f->f_pos = 0;
    f->f_op = fops_get(inode->i_fop);          /* 关键桥接：复制 inode 的文件操作表 */
    file_move(f, &inode->i_sb->s_files);       /* 挂入超级块的已打开文件链表 */

    if (!open && f->f_op)
        open = f->f_op->open;
    if (open) {
        error = open(inode, f);                /* 调用底层文件系统或设备的 open 钩子 */
        if (error)
            goto cleanup_all;
    }

    f->f_flags &= ~(O_CREAT | O_EXCL | O_NOCTTY | O_TRUNC);
    file_ra_state_init(&f->f_ra, f->f_mapping->host->i_mapping); /* 初始化预读状态 */
    return f;
}
```

#### 关键步骤与字段速查

| 关键调用 / 字段 | 所在角色 | 核心职责与设计意图 |
| :--- | :--- | :--- |
| `force_o_largefile()` | `sys_open()` 入口 | 在 64 位架构上强制置位 `O_LARGEFILE`，避免 32 位 2GB 文件大小限制 |
| `get_unused_fd_flags(flags)` | `files_struct` 位图 | 扫描 `open_fds` 位图分配最小空闲整数 fd（同时按需设置 `O_CLOEXEC`） |
| `open_namei()` | `fs/namei.c` | 执行路径查找、处理 `O_CREAT`（结合 `current->fs->umask`）、调用 `permission()` 校验权限 |
| `f->f_op = fops_get(inode->i_fop)` | VFS 多态核心 | 把具体文件系统或设备驱动的操作表挂到 `struct file` 上，并增加所属模块引用计数 |
| `f->f_op->open(inode, f)` | 动态二次绑定 | 普通文件通常执行 `generic_file_open`；字符/块设备（`chrdev_open`/`blkdev_open`）甚至可在此把 `f->f_op` 替换为具体硬件驱动的操作表 |
| `fd_install(fd, f)` | 最终发布点 | 将构造完毕的 `struct file *` 填入 `current->files->fdt->fd[fd]`，此前若任何步骤失败则 `put_unused_fd(fd)` 无损回收 |

---

### 切片 2：`vfs_read()` 与 `do_sync_read()` —— 同步到异步矢量 I/O 的统一桥梁

> 🔗 源码位置：[`fs/read_write.c`](https://elixir.bootlin.com/linux/v2.6.24/source/fs/read_write.c) 与 [`mm/filemap.c`](https://elixir.bootlin.com/linux/v2.6.24/source/mm/filemap.c)（Linux `v2.6.24`）

```c
/* fs/read_write.c */
ssize_t vfs_read(struct file *file, char __user *buf, size_t count, loff_t *pos)
{
    ssize_t ret;

    if (!(file->f_mode & FMODE_READ))
        return -EBADF;
    if (!file->f_op || (!file->f_op->read && !file->f_op->aio_read))
        return -EINVAL;
    if (unlikely(!access_ok(VERIFY_WRITE, buf, count)))
        return -EFAULT;

    ret = rw_verify_area(READ, file, pos, count);
    if (ret >= 0) {
        count = ret;
        if (file->f_op->read)
            ret = file->f_op->read(file, buf, count, pos);
        else
            ret = do_sync_read(file, buf, count, pos);
        if (ret > 0) {
            fsnotify_access(file->f_path.dentry);
            add_rchar(current, ret);
        }
        inc_syscr(current);
    }
    return ret;
}
```

紧接着，绝大多数磁盘文件系统（如 `ext3_file_operations`、`def_blk_fops`）都会把 `.read` 直接设为 `do_sync_read`、把 `.aio_read` 设为 `generic_file_aio_read`（写操作同理，`.write = do_sync_write`）。来看看 `do_sync_read()` 是如何用不到 20 行代码完成“同步转异步矢量”桥接的：

```c
/* fs/read_write.c */
ssize_t do_sync_read(struct file *filp, char __user *buf, size_t len, loff_t *ppos)
{
    struct iovec iov = { .iov_base = buf, .iov_len = len };
    struct kiocb kiocb;
    ssize_t ret;

    init_sync_kiocb(&kiocb, filp);
    kiocb.ki_pos = *ppos;
    kiocb.ki_left = len;

    for (;;) {
        ret = filp->f_op->aio_read(&kiocb, &iov, 1, kiocb.ki_pos);
        if (ret != -EIOCBRETRY)
            break;
        wait_on_retry_sync_kiocb(&kiocb);
    }

    if (-EIOCBQUEUED == ret)
        ret = wait_on_sync_kiocb(&kiocb);
    *ppos = kiocb.ki_pos;
    return ret;
}
```

#### 逐步拆解：为什么这一层设计极其精妙？

1. **`fget_light()` 的无锁快路径**：在 `sys_read()` 进入 `vfs_read()` 之前，内核通过 `fget_light(fd, &fput_needed)` 查表。如果当前进程不是多线程共享 `files_struct`（`atomic_read(&files->count) == 1`），它连 `atomic_inc(&file->f_count)` 都省了！这对高频小块 `read`/`write` 是巨大的性能红利。
2. **用 1 个 `iovec` 统一 `read` / `readv` / `aio_read`**：`do_sync_read()` 在栈上构造了一个只有 1 个元素的 `struct iovec` 和一个标记为 `KIOCB_SYNC_KEY` 的控制块 `kiocb`，然后直接调用 `filp->f_op->aio_read()`。如果底层异步接口返回 `-EIOCBQUEUED`（请求已入队尚未完成），`wait_on_sync_kiocb()` 会让当前进程优雅地睡眠，直到 I/O 完成被唤醒——这样就向用户态完美兑现了 `read()` 的同步阻塞语义。
3. **平滑滑入页缓存（衔接第 16 章）**：对于普通文件，`f_op->aio_read` 指向 `mm/filemap.c` 中的 `generic_file_aio_read()`：
   - 先做 `generic_segment_checks()` 检查 `iov` 合法性；
   - 若文件以 `O_DIRECT` 打开，则走 `generic_file_direct_IO()` 绕过页缓存直接与块层交互；
   - 否则进入 `do_generic_file_read()` → `do_generic_mapping_read()`：按 `4KB` 页边界把文件偏移量拆成 `(index, offset)`，用 `find_get_page()` 检索 `filp->f_mapping` 对应的页缓存 Radix 树；未命中则触发 `page_cache_sync_readahead()` 同步预读（或在 `no_cached_page` 分支调用 `page_cache_alloc_cold()` + `add_to_page_cache_lru()` + `mapping->a_ops->readpage()` 落盘读取）；命中带 `PG_readahead` 标志的页则顺手触发 `page_cache_async_readahead()` 异步预读；最后通过 `mark_page_accessed()` 更新 LRU 活跃度，并由回调 `file_read_actor()`（内部执行 `kmap` + `__copy_to_user` + `kunmap`）把数据送进用户缓冲区。

> [!TIP]
> 内存映射（`mmap`）缺页时调用的 `filemap_fault()`（同样位于 `mm/filemap.c`）与 `do_generic_mapping_read()` 共享同一套页缓存与预读逻辑，只是前者把页直接映射到进程页表，而后者通过 `file_read_actor()` 拷贝到用户缓冲区。我们将在第 16 章把页缓存和预读窗口彻底拆开。

---

### 切片 3：`permission()` 与 `generic_permission()` —— 权限判定的真实顺序

> 🔗 源码位置：[`fs/namei.c`](https://elixir.bootlin.com/linux/v2.6.24/source/fs/namei.c)（Linux `v2.6.24`）

```c
int permission(struct inode *inode, int mask, struct nameidata *nd)
{
    int retval, submask;

    if (mask & MAY_WRITE) {
        umode_t mode = inode->i_mode;

        /* 没人能以写模式访问只读文件系统上的普通文件、目录或符号链接 */
        if (IS_RDONLY(inode) &&
            (S_ISREG(mode) || S_ISDIR(mode) || S_ISLNK(mode)))
            return -EROFS;

        /* 没人能以写模式访问设置了不可变标志的文件 */
        if (IS_IMMUTABLE(inode))
            return -EACCES;
    }

    /* 常规权限函数不理解 MAY_APPEND，先剥离 */
    submask = mask & ~MAY_APPEND;
    if (inode->i_op && inode->i_op->permission)
        retval = inode->i_op->permission(inode, submask, nd);
    else
        retval = generic_permission(inode, submask, NULL);

    if (retval)
        return retval;

    return security_inode_permission(inode, mask, nd);
}
```

再看 `generic_permission()` 如何利用位运算移位与 Linux Capabilities 完成精妙的判定：

```c
int generic_permission(struct inode *inode, int mask,
                       int (*check_acl)(struct inode *inode, int mask))
{
    umode_t mode = inode->i_mode;

    if (current->fsuid == inode->i_uid)
        mode >>= 6;                                /* 取 owner 权限位 (bit 8..6) */
    else {
        if (IS_POSIXACL(inode) && (mode & S_IRWXG) && check_acl) {
            int error = check_acl(inode, mask);
            if (error == -EACCES)
                goto check_capabilities;
            else if (error != -EAGAIN)
                return error;
        }
        if (in_group_p(inode->i_gid))
            mode >>= 3;                            /* 取 group 权限位 (bit 5..3) */
    }

    if (((mode & mask & (MAY_READ | MAY_WRITE | MAY_EXEC)) == mask))
        return 0;

check_capabilities:
    /* 读写 DAC 权限可被 CAP_DAC_OVERRIDE 豁免；执行权限则要求是目录或至少有一个 x 位 */
    if (!(mask & MAY_EXEC) ||
        (inode->i_mode & S_IXUGO) || S_ISDIR(inode->i_mode))
        if (capable(CAP_DAC_OVERRIDE))
            return 0;

    /* CAP_DAC_READ_SEARCH 仅豁免读文件与遍历目录 */
    if (mask == MAY_READ || (S_ISDIR(inode->i_mode) && !(mask & MAY_WRITE)))
        if (capable(CAP_DAC_READ_SEARCH))
            return 0;

    return -EACCES;
}
```

注意一个经典的“反直觉”细节：**当 `current->fsuid == inode->i_uid` 时，内核只会检查所有者权限位，哪怕所属组或其他用户有权限也不会再去匹配！** 比如文件权限为 `0044`（所有者无读权限，但同组和其他人可读），文件所有者自己去 `cat` 反而会得到 `Permission denied`（除非具备 `CAP_DAC_OVERRIDE`）。这正是上述 `if / else` 互斥分支的直接结果。

---

## 四、本机终端小观察（Zero-Setup Hands-on Peek）

无需编写任何代码，直接用 `strace` 跟踪一条最简单的只读命令 `head -n 1 /etc/hostname`，就能亲眼看到 VFS 的 `open` → `read` → `write` → `close` 完整生命周期：

```bash
LC_ALL=C strace -e trace=openat,open,read,write,close head -n 1 /etc/hostname
```

在标准桌面/服务器 Linux 环境下的典型尾部输出如下（前几行为动态链接器加载 `libc.so.6` 等共享库）：

```text
openat(AT_FDCWD, "/etc/hostname", O_RDONLY) = 3
read(3, "ubuntu-dev\n", 8192)               = 11
write(1, "ubuntu-dev\n", 11)                = 11
close(3)                                    = 0
close(1)                                    = 0
close(2)                                    = 0
+++ exited with 0 +++
```

把这四行输出与本课源码一一对应：
1. `openat(AT_FDCWD, "/etc/hostname", O_RDONLY) = 3`：`0/1/2` 已被标准输入/输出/错误占用，`get_unused_fd_flags()` 分配了最小空闲槽位 `3`，`do_filp_open()` 绑定好 `struct file` 与底层文件系统的 `i_fop` 后由 `fd_install(3, f)` 发布。
2. `read(3, "ubuntu-dev\n", 8192) = 11`：经 `sys_read` → `vfs_read` → `do_sync_read` → `generic_file_aio_read` → `do_generic_mapping_read`，即使只请求 8192 字节，读到 EOF 后也安全返回实际字节数 `11` 并推进 `f_pos`。
3. `write(1, "ubuntu-dev\n", 11) = 11`：向终端设备（fd `1`）发起写入，此时 `f->f_op->write` 指向终端驱动（TTY）的写操作，而非磁盘文件系统——这就是 VFS“万物皆文件”的威力。
4. `close(3) = 0`：`sys_close()` 清空 `fd[3]` 槽位并调用 `filp_close()` 触发 `f_op->flush` 与 `fput()` 递减引用计数。

> [!NOTE]
> 在现代 64 位 Linux（glibc 2.26+）上，用户态 `open()` 库函数默认通过 `openat(AT_FDCWD, ...)` 系统调用进入内核，它与 Linux 2.6.24 中的 `sys_open()` 最终汇入同一个核心函数 `do_sys_open()`。另外，如果当前 shell 继承了额外的打开描述符，分配到的首个空闲 fd 也可能大于 `3`。

---

## 五、双书伴读导航（Dual-Book Reading Guide）

- **主干必读（《深入 Linux 内核架构》）**：
  - **第 8 章 8.3.4 节《文件操作》**：重点浏览 `struct file_operations` 定义，对比 `def_blk_fops` 与 `ext3_file_operations` 如何共同复用 `do_sync_read`、`generic_file_aio_read` 等通用函数。
  - **第 8 章 8.4.2 节《文件操作》第 2、3 小节（打开文件、读取和写入）**：结合图 8-11（`sys_open` 代码流程图）与图 8-12（`sys_read` 代码流程图）梳理顶层入口。
  - **第 8 章 8.5 节《标准函数》（8.5.1 通用读取例程、8.5.3 权限检查）**：精读图 8-13 至图 8-15 的 `do_generic_mapping_read` 流程，以及 `permission()` 与 `generic_permission()` 的源码剖析。
  - **第 8 章 8.6 节《小结》**：收束整个 VFS 架构全景，为第 9 章进入 Ext2/Ext3 做好过渡。
- **初读可略过**：
  - **第 8 章 8.5.2 节《失效机制》** 中的 `filemap_fault()` 细节与 `goto` 重试分支初读只需知道它与 `do_generic_mapping_read` 共享预读机制即可，待学习第 16 章页缓存后再回头细嚼。
- **底层补漏（《深入理解 Linux 内核（第3版）》）**：
  - **第 12 章《VFS 系统调用的实现》**：对照阅读 `open()`、`read()` 和 `write()`、`close()` 四个小节，特别是表 12-18 的打开标志汇总，以及 `close()` 释放强制锁与调用 `flush` 的步骤。
  - **第 16 章《访问文件》前两节（访问模式与《从文件中读取数据》）**：补充理解 `struct kiocb`（表 16-1）、`read_descriptor_t`（表 16-2）以及 `file_read_actor()` 内部 `kmap()` + `__copy_to_user()` 的完整数据搬运细节（注意 2.6.11 中标准入口还叫 `generic_file_read()`，2.6.24 已演进为 `do_sync_read()`）。

---

## 六、自测思考题（Checkpoints）

### 思考题 1：为什么 `do_sys_open()` 要把“占 fd 槽位”和“把 `struct file` 填入 fd 槽位”拆成一头一尾两步？

<details>
<summary>💡 点击展开参考解析</summary>

这一前一后（`get_unused_fd_flags()` 在前，`fd_install()` 在后）同时解决了两个工程难题：

1. **快速失败（Fail-Fast）**：分配空闲 fd 只是纯内存的位图扫描，开销极小。如果进程已经达到 `RLIMIT_NOFILE` 上限，立刻返回 `-EMFILE`，避免了白白执行昂贵的磁盘路径查找、`O_CREAT` 创建新 inode 或调用设备驱动 `open()` 后再去痛苦回滚。
2. **多线程安全发布（Safe Publication）**：同一进程下的多个线程共享同一个 `struct files_struct`。在 `do_filp_open()` 返回之前，`struct file` 尚未构造完毕（例如 `f_op`、`f_pos`、驱动私有数据还没就绪）。把 `fd_install(fd, f)` 放到最后一步，可以确保其他线程绝对不会提前通过这个 fd 访问到一个半初始化的 `struct file`；一旦 `do_filp_open()` 失败，只需调用 `put_unused_fd(fd)` 把位图清零即可。

</details>

### 思考题 2：为什么说即便以 `root` 身份运行，有时依然会遇到 `Read-only file system` 或 `Permission denied`？

<details>
<summary>💡 点击展开参考解析</summary>

结合 `permission()` 和 `generic_permission()` 的源码逻辑可以看到三道连 `root`（拥有 `CAP_DAC_OVERRIDE`）也无法凭空跨过的关卡：

1. **只读文件系统与不可变标志**：`permission()` 在最开头就检查了 `IS_RDONLY(inode)`（返回 `-EROFS`）和 `IS_IMMUTABLE(inode)`（返回 `-EACCES`），此时根本还没走到 `generic_permission()` 的能力检查。
2. **无任何执行位的普通文件**：在 `check_capabilities` 中，`CAP_DAC_OVERRIDE` 要豁免 `MAY_EXEC` 必须满足 `(inode->i_mode & S_IXUGO) || S_ISDIR(inode->i_mode)`。如果一个普通文件的权限是 `0644`（三个 `x` 位全为 0），即便你是 `root`，尝试直接执行它也会收到 `-EACCES`。
3. **LSM 终审否决**：即便 DAC 和 Capabilities 全部放行，最后还有 `security_inode_permission()`（如 SELinux 策略），同样可以对 `root` 进程一票否决。

</details>

### 思考题 3：如果一个新文件系统只实现了 `address_space_operations->readpage`，而不自己写 `file_operations->read`，用户态调用 `read()` 能正常工作吗？

<details>
<summary>💡 点击展开参考解析</summary>

可以，只需在它的 `file_operations` 中把 `.aio_read` 设为 `generic_file_aio_read`（`.read` 可以设为 `do_sync_read`，甚至直接留 `NULL` 让 `vfs_read()` 自动回退到 `do_sync_read()`）。

因为 `vfs_read()` → `do_sync_read()` → `generic_file_aio_read()` → `do_generic_mapping_read()` 这一整条 VFS 标准函数链已经把偏移量计算、页缓存查找、同步/异步预读、页锁同步以及 `copy_to_user` 全部包办了。底层文件系统只需要通过 `mapping->a_ops->readpage` 回答最后一个与磁盘布局相关的问题——“这个文件的第 `index` 页存放在块设备的哪些扇区上，并把它们读进这个 `struct page`”。这就是下一章 Ext2 文件系统之所以如此清爽的秘密。

</details>

---

> 📚 **课程导航**：[上一课：08-2 挂载树与路径名查找](./08-2-mounts-and-path-lookup.md) | [返回总目录](../../README.md) | [下一课：09-1 Ext2 磁盘布局美学](../ch09-ext-filesystems/09-1-ext2-disk-layout.md)

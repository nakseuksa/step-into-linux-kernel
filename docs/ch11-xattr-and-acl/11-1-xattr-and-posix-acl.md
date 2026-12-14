> 📚 **课程导航**：[上一课：10-2 sysfs 与 libfs](../ch10-pseudo-filesystems/10-2-sysfs-and-libfs.md) | [返回总目录](../../README.md) | [下一课：12-1 sk_buff 零拷贝设计](../ch12-networking/12-1-sk-buff-zero-copy.md)

# 11-1 [🌟进阶选读] 突破传统 rwx 三元组：扩展属性（xattr）与 POSIX ACL 实现

> - **预计阅读时间**：20 ~ 25 分钟
> - **内核版本基准**：`Linux 2.6.24`（核心源码：`include/linux/xattr.h`、`fs/xattr.c`、`fs/ext3/xattr.[ch]`、`include/linux/posix_acl.h`、`fs/posix_acl.c`、`fs/ext3/acl.[ch]`）
> - **核心关键词**：`xattr`、`xattr_handler`、`ext3_xattr_header`、`i_file_acl`、`mbcache`、`posix_acl`、`ACL_MASK`、`generic_permission`

---

## 一、核心矛盾与设计取舍（Why Before How）

经典 UNIX 的自主访问控制（DAC）模型极度简洁：每个 inode 的 `i_mode` 中只留了 **9 个比特**，划分出 **Owner（属主）/ Group（属组）/ Other（其他）** 三个身份，每组各 3 比特（`rwx`）。在 1970 年代的分时主机上，这 9 个比特优雅得像艺术品；但在现代企业级服务器与安全场景中，它很快撞上了两堵硬墙：

1. **权限表达力不足**：如果一份项目文档需要“属主可读写、张三只读、李四可读写、审计组只读、其他人禁止访问”，仅靠 3 组 `rwx` 根本无法表达——总不能为每一种临时人员组合都去 `/etc/group` 新建一个用户组。
2. **安全与业务元数据无处安放**：SELinux 需要给每个文件打上强制访问控制标签（如 `system_u:object_r:httpd_sys_content_t`），桌面环境或备份工具想给文件附加 MIME 类型、校验和等任意键值对。

面对这个需求，最直觉的“教科书式”拍脑袋方案往往会踩进两个大坑：

- **朴素方案 A：直接扩充磁盘 `ext2_inode` / `ext3_inode` 结构，在里面新增 ACL 数组和 SELinux 字符串字段。**
  - **致命缺陷**：传统 Ext2/Ext3 磁盘 inode 是固定 **128 字节**的紧凑结构，直接改大字段会彻底破坏磁盘格式向后兼容性；更糟的是，磁盘上 95% 以上的文件根本没有复杂 ACL 或用户自定义属性，若在每个 inode 里静态预留空间，会造成巨额磁盘空间与内核 `inode` 缓存浪费。
- **朴素方案 B：在同目录下为每个文件创建一个隐藏伴随文件（如 `.report.pdf.acl`）存额外元数据。**
  - **致命缺陷**：重命名、硬链接、原子删除时的元数据一致性立刻变成噩梦，每次 `open()` 权限检查还要额外走一遍路径查找与文件读取，性能雪崩。

**Linux 2.6 的核心架构取舍：两层正交解耦 + 按需分配共享**

1. **底座层 —— 通用扩展属性（Extended Attributes / xattr）**：内核不针对每一种新需求发明新的磁盘结构或系统调用，而是提供统一的 **`namespace.name = value`** 键值对抽象（`user.`、`system.`、`security.`、`trusted.`、`os2.`）。VFS 通过 `super_block->s_xattr` 挂接 `xattr_handler` 指针数组，按命名空间前缀分发给底层文件系统，把“存储机制”与“业务语义”彻底解耦。
2. **存储层 —— Inline 缝隙塞入 + 单外部块 + 哈希去重共享**：
   - Ext3 若采用动态 inode 大小格式（`EXT3_DYNAMIC_REV`，例如 256 字节 inode），优先把小体积 xattr 直接塞进 inode 末尾未使用的空闲空间（`i_extra_isize` 之后），读取 inode 时顺带读出，**零额外磁盘 I/O**。
   - 若 inode 塞不下（或 Ext2 固定 128 字节 inode），再通过 `i_file_acl` 指向**最多 1 个**独立的外部磁盘块；块内采用**对向生长布局**（属性条目表从低地址向下长，属性值从高地址向上长），并用全局哈希 `h_hash` + 引用计数 `h_refcount` + `mbcache` 元数据块缓存，让属性集合完全相同的成千上万个文件**共享同一个外部块**！
3. **上层业务 —— POSIX ACL 寄生于 `system.*` xattr**：POSIX ACL 不再发明新系统调用，直接以 `system.posix_acl_access` 和 `system.posix_acl_default` 两个扩展属性存取；仅在内存 `ext3_inode_info` 中做懒加载缓存（`i_acl` / `i_default_acl`），并通过 `generic_permission()` 的 `check_acl` 回调无缝嵌入 VFS 权限检查热路径，同时借助 `ACL_MASK` 机制兼容老旧程序调用 `chmod` 的行为。

---

## 二、全景可视化图解（Mermaid Visual Map）

### 图 1：VFS xattr 分发与 Ext3 磁盘/内存双层存储拓扑

下面的拓扑图展示了扩展属性如何从 VFS 的 `super_block` 路由到 Ext3，以及 Ext3 如何利用“inode 内部空闲区 + 可共享外部块 + 内存 ACL 懒缓存”三者协同工作：

```mermaid
flowchart TD
    subgraph VFS["VFS 通用抽象层"]
        SB["struct super_block (s_xattr 指针数组)"]
        H1["ext3_xattr_user_handler (prefix: user.)"]
        H2["ext3_xattr_acl_access_handler (system.posix_acl_access)"]
        H3["ext3_xattr_security_handler (prefix: security.)"]
        SB --> H1
        SB --> H2
        SB --> H3
    end

    subgraph MEM["内存态 struct ext3_inode_info"]
        INODE["ext3_inode_info (含 vfs_inode)"]
        IACL["i_acl 懒缓存 (posix_acl / EXT3_ACL_NOT_CACHED)"]
        IDACL["i_default_acl 懒缓存 (目录继承用)"]
        IFILEACL["i_file_acl (外部 xattr 块号)"]
        IEXTRA["i_extra_isize (动态 inode 扩展区偏移)"]
        INODE --> IACL
        INODE --> IDACL
        INODE --> IFILEACL
        INODE --> IEXTRA
    end

    subgraph DISK["Ext3 磁盘存储布局"]
        subgraph IBODY["方案 1: 磁盘 inode 末尾空闲区 (Inline)"]
            IB_HDR["ext3_xattr_ibody_header (魔数)"]
            IB_ENT["ext3_xattr_entry 列表 (向下生长)"]
            IB_VAL["属性值区 (从末尾向上生长)"]
            IB_HDR --> IB_ENT
            IB_ENT -. "e_value_offs 指向" .-> IB_VAL
        end

        subgraph BLK["方案 2: 独立外部 xattr 块 (最多 1 块, 可多文件共享)"]
            B_HDR["ext3_xattr_header (h_magic / h_refcount / h_hash)"]
            B_ENT["ext3_xattr_entry 列表 (低地址向下生长)"]
            B_FREE["空闲缝隙 (Free Space)"]
            B_VAL["属性值二进制区 (高地址向上生长)"]
            B_HDR --> B_ENT
            B_ENT --- B_FREE
            B_FREE --- B_VAL
            B_ENT -. "e_value_offs 指向" .-> B_VAL
        end
    end

    MBC["mbcache (fs/mbcache.c 按 h_hash 去重共享)"]
    OTHER_INODE["另一个同属性文件的 ext3_inode_info"]

    H1 -. "按 e_name_index 映射" .-> INODE
    H2 -. "转换读写" .-> IACL
    IEXTRA --> IB_HDR
    IFILEACL --> B_HDR
    OTHER_INODE -- "i_file_acl 指向同一块 (h_refcount++)" --> B_HDR
    MBC -. "索引缓存" .-> B_HDR
```

### 图 2：VFS 权限检查与 POSIX ACL 完整决策流

当进程尝试打开或访问 Ext3 上的文件时，VFS 会通过 `inode->i_op->permission` 进入 `ext3_permission()`，随后与 `generic_permission()` 及 `posix_acl_permission()` 协作完成细粒度裁决：

```mermaid
flowchart TD
    START["VFS permission() 入口"] --> EXT3P["ext3_permission()"]
    EXT3P --> GENP["generic_permission(inode, mask, ext3_check_acl)"]
    GENP --> OWNER{"current.fsuid 等于 inode.i_uid ?"}
    OWNER -- "是 (属主直接用高位 rwx)" --> BASIC_CHK["校验属主位 rwx 与 mask"]
    OWNER -- "否" --> HAS_ACL{"IS_POSIXACL(inode) 且 (mode & S_IRWXG) 非零?"}
    HAS_ACL -- "否 (跳过 ACL)" --> GRP_OTH["传统 Group / Other 位校验"]
    HAS_ACL -- "是" --> CHK_ACL["回调 ext3_check_acl(inode, mask)"]

    CHK_ACL --> GET_ACL["ext3_get_acl(inode, ACL_TYPE_ACCESS)"]
    GET_ACL --> CACHED{"i_acl != EXT3_ACL_NOT_CACHED ?"}
    CACHED -- "已缓存" --> ACL_NULL{"i_acl == NULL ?"}
    CACHED -- "未缓存" --> XGET["ext3_xattr_get() 读磁盘 + ext3_acl_from_disk()"]
    XGET --> UPDATE_CACHE["写入 i_acl 缓存"]
    UPDATE_CACHE --> ACL_NULL

    ACL_NULL -- "无扩展 ACL (返回 -EAGAIN)" --> GRP_OTH
    ACL_NULL -- "存在有效 posix_acl" --> POSIX_P["posix_acl_permission(inode, acl, mask)"]

    POSIX_P --> MATCH["按序扫描 ACL 条目: USER_OBJ / USER / GROUP_OBJ / GROUP / OTHER"]
    MATCH --> MASK_CHK{"命中 USER 或 GROUP 项?"}
    MASK_CHK -- "是" --> APPLY_MASK["与 ACL_MASK 按位与: (e_perm & mask_perm & want) == want"]
    MASK_CHK -- "否 (USER_OBJ / OTHER)" --> DIRECT_CHK["直接校验 (e_perm & want) == want"]

    APPLY_MASK -- "通过" --> ALLOW["返回 0 (允许访问)"]
    APPLY_MASK -- "拒绝" --> DENY["返回 -EACCES (再检查 CAP_DAC_OVERRIDE)"]
    DIRECT_CHK -- "通过" --> ALLOW
    DIRECT_CHK -- "拒绝" --> DENY
```

---

## 三、核心数据结构与源码切片精讲（Curated Code Tour）

### 切片 1：VFS 扩展属性命名空间与 `xattr_handler` 分发框架

- **源码定位**：[`include/linux/xattr.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/xattr.h) 与 [`fs/xattr.c`](https://elixir.bootlin.com/linux/v2.6.24/source/fs/xattr.c)（Linux `v2.6.24`）

内核对扩展属性不定义复杂的统一对象封装，而是直接用“C 字符串键名 + `void *` 二进制值指针 + 长度”传递，并通过 `xattr_handler` 按前缀路由：

```c
/* include/linux/xattr.h (Linux v2.6.24 精简) */
#define XATTR_OS2_PREFIX "os2."
#define XATTR_SECURITY_PREFIX "security."
#define XATTR_SECURITY_PREFIX_LEN (sizeof(XATTR_SECURITY_PREFIX) - 1)
#define XATTR_SYSTEM_PREFIX "system."
#define XATTR_SYSTEM_PREFIX_LEN (sizeof(XATTR_SYSTEM_PREFIX) - 1)
#define XATTR_TRUSTED_PREFIX "trusted."
#define XATTR_TRUSTED_PREFIX_LEN (sizeof(XATTR_TRUSTED_PREFIX) - 1)
#define XATTR_USER_PREFIX "user."
#define XATTR_USER_PREFIX_LEN (sizeof(XATTR_USER_PREFIX) - 1)

struct xattr_handler {
    char *prefix;
    size_t (*list)(struct inode *inode, char *list, size_t list_size,
                   const char *name, size_t name_len);
    int (*get)(struct inode *inode, const char *name, void *buffer,
               size_t size);
    int (*set)(struct inode *inode, const char *name, const void *buffer,
               size_t size, int flags);
};

/* fs/xattr.c (Linux v2.6.24 精简) */
static int xattr_permission(struct inode *inode, const char *name, int mask)
{
    /* VFS 不拦截 security.* 和 system.*，交由底层文件系统或 LSM 安全模块裁决 */
    if (!strncmp(name, XATTR_SECURITY_PREFIX, XATTR_SECURITY_PREFIX_LEN) ||
        !strncmp(name, XATTR_SYSTEM_PREFIX, XATTR_SYSTEM_PREFIX_LEN))
        return 0;

    /* trusted.* 仅限拥有 CAP_SYS_ADMIN 能力的特权进程读写 */
    if (!strncmp(name, XATTR_TRUSTED_PREFIX, XATTR_TRUSTED_PREFIX_LEN))
        return (capable(CAP_SYS_ADMIN) ? 0 : -EPERM);

    /* user.* 仅允许附着在普通文件和目录上；粘着位目录的写操作仅限属主或特权用户 */
    if (!strncmp(name, XATTR_USER_PREFIX, XATTR_USER_PREFIX_LEN)) {
        if (!S_ISREG(inode->i_mode) && !S_ISDIR(inode->i_mode))
            return -EPERM;
        if (S_ISDIR(inode->i_mode) && (inode->i_mode & S_ISVTX) &&
            (mask & MAY_WRITE) && !is_owner_or_cap(inode))
            return -EPERM;
    }

    return permission(inode, mask, NULL);
}

int generic_setxattr(struct dentry *dentry, const char *name,
                     const void *value, size_t size, int flags)
{
    struct xattr_handler *handler;
    struct inode *inode = dentry->d_inode;

    if (size == 0)
        value = "";  /* 长度为 0 的合法空属性值，区别于 value==NULL 的删除操作 */
    handler = xattr_resolve_name(inode->i_sb->s_xattr, &name);
    if (!handler)
        return -EOPNOTSUPP;
    return handler->set(inode, name, value, size, flags);
}
```

#### 四大核心命名空间语义对比

| 命名空间前缀 | 访问权限控制策略 | 典型用途 |
| :--- | :--- | :--- |
| `user.` | 遵循普通文件 DAC/ACL 权限；仅限普通文件与目录（防符号链接/设备节点绕过配额），粘着位目录（如 `/tmp`）禁止非属主写入 | 应用层自定义元数据（如 `user.mime_type`、文件校验和） |
| `system.` | VFS 放行，交由底层文件系统自身的 `xattr_handler` 校验 | 内核级系统属性，最典型即 `system.posix_acl_access` 与 `system.posix_acl_default` |
| `security.` | VFS 放行，交由 LSM 安全模块（如 SELinux）裁决；即使底层文件系统不支持 xattr，仍可委托安全模块处理 | SELinux 安全上下文标签（`security.selinux`）、文件能力位（`security.capability`） |
| `trusted.` | 强制要求 `capable(CAP_SYS_ADMIN)`，普通用户不可见亦不可写 | 仅特权守护进程可见的受信任元数据（如分布式存储/备份标记） |

> [!TIP]
> 注意 `vfs_setxattr()` 与 `setxattr()` 系统调用的防滥用护栏：在将用户态键值对拷入内核之前，内核会用 `include/linux/limits.h` 中的 `XATTR_NAME_MAX`（255 字节）和 `XATTR_SIZE_MAX`（65536 字节，即 64 KiB）限制名称与值长度；并且 `setxattr` / `lsetxattr` / `fsetxattr` 三个系统调用变体在解析出 `dentry` 后全部汇总到同一个通用路径，避免了代码重复。

---

### 切片 2：Ext3 扩展属性磁盘布局与变长条目遍历

- **源码定位**：[`fs/ext3/xattr.h`](https://elixir.bootlin.com/linux/v2.6.24/source/fs/ext3/xattr.h) 与 [`fs/ext3/xattr.c`](https://elixir.bootlin.com/linux/v2.6.24/source/fs/ext3/xattr.c)（Linux `v2.6.24`）

为了在有限的磁盘空间里尽可能紧凑地存储变长属性名与二进制属性值，并支持跨文件去重共享，Ext3 设计了极其精巧的磁盘头与变长条目结构：

```c
/* fs/ext3/xattr.h (Linux v2.6.24) */
struct ext3_xattr_header {
    __le32  h_magic;        /* 魔数 EXT3_XATTR_MAGIC (0xEA020000) */
    __le32  h_refcount;     /* 引用计数：有多少个 inode 共享此外部块 */
    __le32  h_blocks;       /* 占用的磁盘块数（Linux 2.6 中恒为 1） */
    __le32  h_hash;         /* 整个块所有属性的综合哈希值，用于 mbcache 去重 */
    __u32   h_reserved[4];  /* 保留填 0 */
};

struct ext3_xattr_entry {
    __u8    e_name_len;     /* 属性名（不含前缀）长度 */
    __u8    e_name_index;   /* 命名空间前缀索引号，压缩存储空间 */
    __le16  e_value_offs;   /* 属性值在块内/区域内的字节偏移量 */
    __le32  e_value_block;  /* 存储值的块号（当前恒为 0，表示在本块内） */
    __le32  e_value_size;   /* 属性值字节长度 */
    __le32  e_hash;         /* 单个属性名+值的哈希值 */
    char    e_name[0];      /* 柔性数组：紧随其后的属性名字符串（不含前缀） */
};

#define EXT3_XATTR_NEXT(entry) \
    ((struct ext3_xattr_entry *)( \
        (char *)(entry) + EXT3_XATTR_LEN((entry)->e_name_len)))

/* fs/ext3/xattr.c (Linux v2.6.24 精简) */
static int ext3_xattr_find_entry(struct ext3_xattr_entry **pentry,
                                 int name_index, const char *name,
                                 size_t size, int sorted)
{
    struct ext3_xattr_entry *entry;
    size_t name_len;
    int cmp = 1;

    if (name == NULL)
        return -EINVAL;
    name_len = strlen(name);
    entry = *pentry;
    for (; !IS_LAST_ENTRY(entry); entry = EXT3_XATTR_NEXT(entry)) {
        cmp = name_index - entry->e_name_index;
        if (!cmp)
            cmp = name_len - entry->e_name_len;
        if (!cmp)
            cmp = memcmp(name, entry->e_name, name_len);
        if (cmp <= 0 && (sorted || cmp == 0))
            break;
    }
    *pentry = entry;
    return cmp ? -ENODATA : 0;
}
```

#### 关键字段与工程巧思拆解

| 结构与字段 | 设计意图与底层细节 |
| :--- | :--- |
| `e_name_index`（1 字节） | 磁盘上绝不重复存 `"system.posix_acl_access"` 这样冗长的前缀字符串，而是映射为 `ext3_xattr_handler_map[]` 的下标（如 `EXT3_XATTR_INDEX_USER`、`EXT3_XATTR_INDEX_POSIX_ACL_ACCESS`），每个条目立省十几个字节。 |
| `e_name[0]` + `EXT3_XATTR_NEXT` | 变长属性名紧跟在条目头后，按 4 字节对齐填充；列表末尾以全 0 标记（`IS_LAST_ENTRY` 判断），查找时先比 `e_name_index`、再比 `e_name_len`、最后才 `memcmp`，快速剪枝。 |
| `h_refcount` + `h_hash` | 当多个文件拥有完全相同的扩展属性（例如目录下几万个文件共享同一组 SELinux 标签或默认 ACL）时，Ext3 利用 `fs/mbcache.c` 元数据块缓存按 `h_hash` 查找已有外部块；若内容完全一致，直接递增 `h_refcount` 并让 `i_file_acl` 指向同一块；修改时若 `h_refcount > 1`，则触发写时复制分配新块。 |
| **ibody 与 block 协作** | 读取时 `ext3_xattr_get()` 先查 inode 内部空闲区（`ext3_xattr_ibody_get`），未命中再读 `i_file_acl` 指向的外部块（`ext3_xattr_block_get`）。注意 **Ext2** 因不支持动态 inode 大小，所有 xattr 只能放外部块，且无需 JBD 日志句柄包装。 |

---

### 切片 3：POSIX ACL 内存结构、VFS 权限校验与 `chmod` 兼容魔法

- **源码定位**：[`include/linux/posix_acl.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/posix_acl.h)、[`fs/posix_acl.c`](https://elixir.bootlin.com/linux/v2.6.24/source/fs/posix_acl.c) 与 [`fs/ext3/acl.c`](https://elixir.bootlin.com/linux/v2.6.24/source/fs/ext3/acl.c)（Linux `v2.6.24`）

内核把“用户态/磁盘字节序无关的交换格式（`posix_acl_xattr_entry`，使用 `__le16`/`__le32`）”与“内存态高效校验结构（`struct posix_acl`）”清晰分离。以下切片展示了 ACL 如何挂接进 VFS `permission()` 并在 `posix_acl_permission()` 中裁决权限：

```c
/* include/linux/posix_acl.h (Linux v2.6.24) */
struct posix_acl_entry {
    short           e_tag;   /* ACL_USER_OBJ / ACL_USER / ACL_GROUP_OBJ / ACL_GROUP / ACL_MASK / ACL_OTHER */
    unsigned short  e_perm;  /* ACL_READ(4) | ACL_WRITE(2) | ACL_EXECUTE(1) */
    unsigned int    e_id;    /* 具体的 UID 或 GID（仅 ACL_USER / ACL_GROUP 有效） */
};

struct posix_acl {
    atomic_t                a_refcount;
    unsigned int            a_count;      /* ACL 条目数 */
    struct posix_acl_entry  a_entries[0]; /* 按 e_tag 升序排列的柔性数组 */
};

/* fs/ext3/acl.c (Linux v2.6.24) */
int ext3_permission(struct inode *inode, int mask, struct nameidata *nd)
{
    return generic_permission(inode, mask, ext3_check_acl);
}

/* fs/posix_acl.c (Linux v2.6.24 精简) */
int posix_acl_permission(struct inode *inode, const struct posix_acl *acl, int want)
{
    const struct posix_acl_entry *pa, *pe, *mask_obj;
    int found = 0;

    FOREACH_ACL_ENTRY(pa, acl, pe) {
        switch (pa->e_tag) {
        case ACL_USER_OBJ:
            if (inode->i_uid == current->fsuid)
                goto check_perm;      /* 属主不受 ACL_MASK 限制 */
            break;
        case ACL_USER:
            if (pa->e_id == current->fsuid)
                goto mask;            /* 命名用户必须接受 ACL_MASK 过滤 */
            break;
        case ACL_GROUP_OBJ:
            if (in_group_p(inode->i_gid)) {
                found = 1;
                if ((pa->e_perm & want) == want)
                    goto mask;
            }
            break;
        case ACL_GROUP:
            if (in_group_p(pa->e_id)) {
                found = 1;
                if ((pa->e_perm & want) == want)
                    goto mask;
            }
            break;
        case ACL_MASK:
            break;
        case ACL_OTHER:
            if (found)                /* 曾匹配过组项但权限不足，不得回退到 OTHER */
                return -EACCES;
            else
                goto check_perm;
        default:
            return -EIO;
        }
    }
    return -EIO;

mask:
    for (mask_obj = pa + 1; mask_obj != pe; mask_obj++) {
        if (mask_obj->e_tag == ACL_MASK) {
            if ((pa->e_perm & mask_obj->e_perm & want) == want)
                return 0;
            return -EACCES;
        }
    }
check_perm:
    if ((pa->e_perm & want) == want)
        return 0;
    return -EACCES;
}
```

#### 核心机制逐行解读

1. **懒加载缓存与哨兵值**：`struct ext3_inode_info` 新增了 `i_acl` 和 `i_default_acl` 两个指针。刚从磁盘读入 inode 时，内核**不会**立刻去读 xattr 块，而是将它们初始化为哨兵值 `EXT3_ACL_NOT_CACHED`（即 `(void *)-1`）。只有首次触发权限检查调用 `ext3_get_acl()` 时，才调用 `ext3_xattr_get()` 读取并经 `ext3_acl_from_disk()` 转换后缓存；若文件本就没有 ACL，则缓存为 `NULL`，后续检查直接零开销短路。
2. **目录默认 ACL 继承（`ext3_init_acl`）**：在有 `system.posix_acl_default` 的目录下新建子目录或文件时，`ext3_new_inode()` 会调用 `ext3_init_acl()`：子目录会继承父目录的默认 ACL，而新建文件则用 `posix_acl_create_masq()` 将默认 ACL 与创建 `mode` 取交集，此时会忽略进程的 `umask`！
3. **`ACL_MASK` 与 `chmod` 的双向同步（`posix_acl_chmod_masq`）**：不懂 ACL 的老程序调用 `chmod 600 file` 时，会通过 `ext3_setattr() -> ext3_acl_chmod() -> posix_acl_chmod_masq()` 更新 ACL：当 ACL 中存在 `ACL_MASK` 项时，传统 `mode` 的**组权限位（`S_IRWXG`）不再映射给 `ACL_GROUP_OBJ`，而是直接覆写 `ACL_MASK`**！于是 `chmod 600` 把 `ACL_MASK` 置零后，所有扩展的 `ACL_USER` 和 `ACL_GROUP` 有效权限瞬间归零，既保证了安全不越权，又没有丢失原来的 ACL 条目配置。

---

## 四、本机终端小观察（Zero-Setup Hands-on Peek）

我们可以在任意 Linux 终端上执行以下**纯只读命令**，观察 `/tmp` 目录的传统权限位、粘着位（`S_ISVTX`）以及 POSIX ACL 视图：

```bash
ls -ld /tmp
stat /tmp
getfacl /tmp 2>/dev/null || echo "当前环境未安装 acl 工具包，仅展示 ls -ld /tmp"
```

在典型 Linux 机器上，你会看到类似下面的输出：

```text
drwxrwxrwt 29 root root 760 12月14日 22:53 /tmp
  文件：/tmp
  大小：760       	块：0          IO 块大小：4096   目录
设备：0,50	Inode: 1           硬链接：29
权限：(1777/drwxrwxrwt)  Uid: (    0/    root)   Gid: (    0/    root)
...
# file: tmp
# owner: root
# group: root
# flags: --t
user::rwx
group::rwx
other::rwx
```

**结合源码解读现象**：
1. **`drwxrwxrwt` 中的 `t`（`1777` 的最高位 `1`）**：对应内核中的粘着位 `S_ISVTX`。回顾切片 1 中的 `xattr_permission()`，如果普通用户在 `/tmp` 这个目录本身写入 `user.*` 扩展属性，会被 `S_ISDIR && S_ISVTX && (mask & MAY_WRITE) && !is_owner_or_cap` 这一行精准拦截并返回 `-EPERM`。
2. **`getfacl` 的三行基础输出**：当文件没有扩展 ACL 时，`user::rwx`、`group::rwx`、`other::rwx` 只是由 `inode->i_mode` 动态映射出的最小 ACL（`ACL_USER_OBJ` / `ACL_GROUP_OBJ` / `ACL_OTHER`）；一旦对某个文件执行 `setfacl -m u:alice:r-- demo.txt`，内核便会写入 `system.posix_acl_access` xattr，此时 `ls -l demo.txt` 的权限列末尾会出现一个 **`+` 号**（如 `-rw-r--r--+`），提示用户该文件存在扩展 ACL。
3. **底层透视扩展属性**：如果系统安装了 `attr` 工具包，运行只读命令 `getfattr -d -m - <文件路径>`（`-m -` 表示匹配所有命名空间而非默认仅 `user.`），即可直接看到内核通过 `listxattr()` / `getxattr()` 返回的原始键值对（例如 `security.selinux`、`user.*` 或 base64 编码的 `system.posix_acl_access`）。

> [!NOTE]
> 在现代 64 位 Linux（5.x/6.x 内核）上，`/tmp` 通常挂载为内存文件系统 `tmpfs`（它在内存中直接维护 xattr/ACL 链表，不经过磁盘块）；而磁盘上的主流 Ext4 文件系统默认采用 256 字节大 inode（默认启用 `i_extra_isize` 内联存储），并在大属性场景下新增了 `EA_INODE` 特性突破了 Linux 2.6 中“最多 1 个外部块”的限制，但 VFS 层的 `xattr_handler` 与 POSIX ACL 的 `ACL_MASK` 核心语义与 Linux 2.6 一脉相承。

---

## 五、双书伴读导航（Dual-Book Reading Guide）

- **主干必读**：《深入 Linux 内核架构》（PLKA）第 11 章「扩展属性和访问控制表」
  - **11.1 扩展属性**：精读 `11.1.1 到虚拟文件系统的接口`（重点看 `xattr_handler`、`xattr_permission`、图 11-3 `vfs_setxattr` 流程）与 `11.1.2 Ext3 中的实现`（重点看图 11-4 磁盘布局、`ext3_xattr_header`/`ext3_xattr_entry`、图 11-5 与图 11-9 的查/写路径）。
  - **11.2 访问控制表**：精读 `11.2.1 通用实现`（重点看 `posix_acl` 结构、`generic_permission` 回调与 `posix_acl_permission` 校验逻辑）与 `11.2.2 Ext3 中的实现`（重点看 `i_acl` 懒缓存、图 11-10 `ext3_get_acl` 与 `posix_acl_chmod_masq`）。
- **初读可略过**：
  - `11.1.2` 末尾的 `ext3_xattr_list_entries` 缓冲区长度两次试探细节；
  - `11.1.3 Ext2 中的实现` 与 `11.2.3 Ext2 中的实现`（记住“Ext2 无动态 inode 内联区、无日志句柄包装”两条差异即可）；
  - `fs/mbcache.c` 内部双向链表与哈希桶维护代码。
- **底层补漏**：
  - 《深入理解 Linux 内核（第 3 版）》（ULK3）未单设章节展开 xattr/ACL，建议对照阅读 ULK3 **第 12 章「虚拟文件系统」**中的权限检查机制与 **第 18 章「Ext2 和 Ext3 文件系统」**中的磁盘 `ext2_inode` 结构（留意 `i_file_acl` 字段的原始位置），从而将本课与底层磁盘布局彻底打通。

---

## 六、自测思考题（Checkpoints）

### 思考题 1：`chmod 600` 为何能瞬间“封死”所有扩展 ACL 用户？

回顾 `generic_permission()` 中的触发条件：`if (IS_POSIXACL(inode) && (mode & S_IRWXG) && check_acl)`。假设文件 `secret.txt` 原本通过 ACL 赋予了用户张三 `rwx` 权限，随后属主执行了 `chmod 600 secret.txt`。请问：张三此时还能读该文件吗？`generic_permission()` 为什么要加 `(mode & S_IRWXG)` 这个看似奇怪的短路判断？

<details>
<summary>💡 点击展开参考解析</summary>

1. **张三无法再读该文件**。当执行 `chmod 600` 时，`ext3_setattr() -> ext3_acl_chmod() -> posix_acl_chmod_masq()` 会把新 `mode` 中的组权限位 `S_IRWXG`（此处为 `000`）同步写入 `ACL_MASK`（如果存在 `ACL_MASK` 条目）。因此即便去执行 `posix_acl_permission()`，张三的 `ACL_USER` 权限与 `ACL_MASK`（0）按位与之后结果也是 0，必然返回 `-EACCES`。
2. **`(mode & S_IRWXG)` 是极妙的性能短路优化**：因为对任何带扩展 ACL 的文件而言，`inode->i_mode` 的 `S_IRWXG` 位始终与 `ACL_MASK` 保持同步，代表了所有非属主、非 Other 身份（即 `ACL_USER`、`ACL_GROUP_OBJ`、`ACL_GROUP`）所能获得的**权限上限**。一旦 `mode & S_IRWXG` 为 0，内核无需再调用 `check_acl`（省去查缓存甚至读磁盘 xattr 块的开销），直接就可以跳过 ACL 检查，转去按 `Other` 位裁决！

</details>

---

### 思考题 2：为什么 Ext3 外部 xattr 块要采用“条目向下、值向上”的对向生长布局？

在 `ext3_xattr_header` 所在的 4 KiB 块（或 inline 区）中，为什么不把每个属性的值直接紧跟在 `ext3_xattr_entry->e_name` 后面，而是把所有 `ext3_xattr_entry` 挤在头部、所有属性值堆在尾部对向生长？

<details>
<summary>💡 点击展开参考解析</summary>

这背后有三个核心工程考量：
1. **查找局部性与遍历速度**：`ext3_xattr_find_entry()` 需要按名称线性遍历属性项。如果把动辄几百字节甚至几 KB 的二进制 `value` 穿插在条目之间，每跳过一个属性都要跨过大量无关的缓存行（Cache Line），严重污染 CPU L1/L2 Cache；把所有紧凑的 `ext3_xattr_entry` 连续排在块头，查找时几乎只命中前几个 Cache Line。
2. **零碎片空间管理**：对向生长让整个块只维护**一整块连续的中间空闲区**（`Free Space`）。新增条目或新增属性值时，只需分别向中间推进并检查两个边界是否相撞，无需复杂的块内空闲链表分配器。
3. **支持同值去重与原地重排**：因为条目通过 `e_value_offs` 间接寻址属性值，修改单个属性的值大小时，只需要在尾部紧凑区域局部搬移属性值并更新对应 `e_value_offs`，甚至多个条目若值相同还可以直接指向同一个偏移量。

</details>

---

### 思考题 3：为什么 `generic_setxattr()` 在 `size == 0` 时要把 `value` 设为 `""`？

在切片 1 的 `generic_setxattr()` 中有这样两行代码：`if (size == 0) value = "";`，注释写着 `/* empty EA, do not remove */`。为什么要多此一举把 `value` 改成空字符串指针，而不是直接把 `NULL` 透传给底层 `handler->set()`？

<details>
<summary>💡 点击展开参考解析</summary>

因为在 Linux 2.6 的 `xattr_handler` 接口设计中，**“设置属性”和“删除属性”复用了同一个 `handler->set()` 回调函数**（`struct xattr_handler` 里并没有单独的 `remove` 函数指针）：
- `generic_removexattr()` 通过传入 **`value = NULL, size = 0`** 通知底层文件系统“删除该属性”。
- 但扩展属性语义明确允许**“存在一个属性，但其值为空（0 字节）”**（例如把某个属性当成布尔开关标记来用）。如果用户态调用 `setxattr(path, "user.flag", NULL, 0, 0)`，如果不把 `value` 改写为非空的 `""`，底层 `ext3_xattr_set_handle()` 看到 `value == NULL` 就会误以为是要**删除**该属性！通过强制将 `value` 设为 `""`（非 NULL 指针）且 `size == 0`，内核用极低的成本清晰区分了“空值属性”与“删除属性”两种语义。

</details>

---

> 📚 **课程导航**：[上一课：10-2 sysfs 与 libfs](../ch10-pseudo-filesystems/10-2-sysfs-and-libfs.md) | [返回总目录](../../README.md) | [下一课：12-1 sk_buff 零拷贝设计](../ch12-networking/12-1-sk-buff-zero-copy.md)

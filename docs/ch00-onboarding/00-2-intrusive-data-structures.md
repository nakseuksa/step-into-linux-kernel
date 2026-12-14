> 📚 **课程导航**：[上一课：00-1 源码树全景](./00-1-source-tree-and-reading-guide.md) | [返回总目录](../../README.md) | [下一课：00-3 GNU C 扩展与面向对象](./00-3-gnu-c-and-oop-in-c.md)

# 00-2 内核 C 语言黑魔法（上）：侵入式数据结构

> **预计阅读时间**：25 分钟 ｜ **内核版本基准**：`Linux 2.6.24`（辅以 `2.6.11` 进程链表视角）｜ **核心关键词**：`list_head`、`offsetof`、`container_of`、`hlist_head`、`rb_node`、`radix_tree_root`

刚翻开 Linux 2.6 内核源码的新手，通常在十分钟内就会被一种“反直觉”的写法拦住去路：内核的链表结构体 `struct list_head` 里只有 `next` 和 `prev` 两个指针，**压根没有 `void *data` 字段**；而像 `struct task_struct` 这样庞大的结构体内部，竟然塞了好几个 `struct list_head` 成员。这并非内核黑客在炫技，而是操作系统级编程在内存分配、CPU 缓存与多维索引压力下的必然选择。

---

## 一、核心矛盾与设计取舍（Why Before How）

### 1.1 教科书方案的“四重崩塌”

在大学《数据结构》课上，为了让链表能存放任意类型的数据，我们习惯写一个“外置包装节点（Non-intrusive Node）”：

```c
/* 教科书式泛用链表：链表节点“包裹”业务数据 */
struct list_node {
    void *data;
    struct list_node *prev;
    struct list_node *next;
};
```

这套写法在用户态业务程序里相安无事，但一旦搬进 Linux 内核，就会立刻触发四个致命瓶颈：

1. **二次内存分配与 OOM 死锁风险**：当内核要把一个已经存在的进程描述符 `task_struct` 挂进运行队列时，外置链表还必须额外 `kmalloc()` 一个 `struct list_node` 壳子。这不仅多了一次堆分配开销，更致命的是——在中断上下文或内存回收路径（内存已经耗尽）中，这次额外的 `kmalloc()` 可能直接失败！
2. **CPU 缓存局部性灾难（Pointer Chasing）**：遍历外置链表时，CPU 先读 `list_node`（一次 Cache Miss），再顺着 `node->data` 跳到另一块毫不相干的物理内存去读真正的业务字段（第二次 Cache Miss）。在高频调度的热路径上，这种“双重间接寻址”会白白浪费大量 CPU 周期。
3. **同一对象难以同时归属多条链表**：内核里的一个进程，同一时刻既在全局进程链表里，又可能在就绪队列、某个文件的等待队列、父进程的子进程链表里。若用外置节点，你不仅要为它维护 4 个壳子，而且当手头只有一个 `task_struct *p` 指针、想把它从某条链表删掉时，你甚至找不到对应的壳子在哪里——要么退化成 O(n) 扫描，要么在 `task_struct` 里反向存一堆壳子指针。
4. **代码重复与类型安全两难**：如果不写 `void *data`，而是为每种结构体单独手写 `task_list_add()`、`file_list_add()`、`inode_list_add()`，全内核几百种结构体将催生上万行重复的指针操作代码。

### 1.2 Linux 2.6 的反转哲学：侵入式设计（Intrusive Design）

Linux 内核把“谁包含谁”的关系**彻底颠倒**了过来：

- **不是链表节点包裹数据，而是数据对象把链表骨架直接嵌入自己体内**。
- 链表操作函数（插入、删除、拼接）只认极简的 `struct list_head`，完全不关心宿主是谁；需要读写业务字段时，再利用 C 语言结构体成员在编译期偏移量固定的特性，通过 `offsetof` 与 `container_of` 从成员地址**向上反推**出宿主对象的起始地址。

这一反转一次性解决了上述全部矛盾：**入链/脱链零动态内存分配**、**手握对象指针即可 O(1) 原地摘除**、**嵌入 N 个 `list_head` 就能同时挂入 N 条链表**、且链表节点与宿主数据紧挨在同一块内存（甚至同一个 Cache Line）中。

### 1.3 内核数据结构家族的“按需选型”

除了最通用的双向循环链表，Linux 2.6 还为不同访问模式准备了另外三大核心武器，它们的共性与取舍一目了然：

| 数据结构 | 头文件基准 | 侵入式？ | 时间复杂度（查找） | 核心工程取舍 | 典型内核应用 |
| :--- | :--- | :--- | :--- | :--- | :--- |
| `list_head` | `include/linux/list.h` | 是 | O(n) | 双向循环，头尾操作 O(1)，最通用 | 全局进程链表 `tasks`、打开文件链表 `s_files` |
| `hlist_head` / `hlist_node` | `include/linux/list.h` | 是 | O(1) 均摊 | 非循环，表头仅 1 个指针（省一半桶数组内存） | PID 散列表、dentry 目录项缓存哈希表 |
| `rb_node` / `rb_root` | `include/linux/rbtree.h` | 是 | O(log n) | 自平衡有序树；把颜色位塞进父指针低位省空间 | 虚拟内存区域 VMA、CFS 红黑树、Ext3 目录项 |
| `radix_tree_root` | `include/linux/radix-tree.h` | **否** | O(树高) | 64 叉稀疏整数索引树；支持 RCU 无锁读与位图 Tag | 文件页高速缓存（Page Cache）按页号索引 |

---

## 二、全景可视化图解（Mermaid Visual Map）

### 图 1：同一对象嵌入双 `list_head`，同时编织进两条独立循环链表

仔细观察箭头落点：`list_head.next` 指向的**永远是下一个对象的同名 `list_head` 成员地址**，而不是对象的起始地址。当内核沿着 `run_queue` 遍历到 `t2->run_list` 时，只需减去 `offsetof(mini_task, run_list)`，就能精准跳回 `t2` 的首地址。

```mermaid
flowchart LR
    subgraph H1["全局链表头 (all_tasks)"]
        AT["struct list_head all_tasks"]
    end

    subgraph H2["运行队列头 (run_queue)"]
        RQ["struct list_head run_queue"]
    end

    subgraph T1["mini_task t1 (pid=1 init)"]
        T1_BASE["首地址: pid / comm / prio"]
        T1_TASKS["offset 24: tasks (next, prev)"]
        T1_RUN["offset 40: run_list (未入队)"]
    end

    subgraph T2["mini_task t2 (pid=42 bash)"]
        T2_BASE["首地址: pid / comm / prio"]
        T2_TASKS["offset 24: tasks (next, prev)"]
        T2_RUN["offset 40: run_list (next, prev)"]
    end

    subgraph T3["mini_task t3 (pid=99 sshd)"]
        T3_BASE["首地址: pid / comm / prio"]
        T3_TASKS["offset 24: tasks (next, prev)"]
        T3_RUN["offset 40: run_list (next, prev)"]
    end

    AT <--> T1_TASKS
    T1_TASKS <--> T2_TASKS
    T2_TASKS <--> T3_TASKS
    T3_TASKS -. "循环闭环" .-> AT

    RQ <--> T2_RUN
    T2_RUN <--> T3_RUN
    T3_RUN -. "循环闭环" .-> RQ

    T2_RUN -. "container_of 减去 40 字节" .-> T2_BASE
```

### 图 2：`container_of` 的编译期类型检查与地址反推流水线

```mermaid
flowchart TD
    S0["输入: ptr (&t2->run_list), type (struct mini_task), member (run_list)"]
    S1["第 1 步: const typeof(((type *)0)->member) *__mptr = (ptr)"]
    S2["编译期检查: ptr 类型是否与 member 匹配? 不匹配则触发编译器警告"]
    S3["第 2 步: offsetof(type, member) -> (size_t)&((type *)0)->member"]
    S4["编译期求值: 仅取地址不解引用 0 号地址, 直接算出常量偏移 40"]
    S5["第 3 步: (char *)__mptr - 40"]
    S6["按字节步长回退 40 字节, 避免按结构体步长错误缩放"]
    S7["第 4 步: 强转为 (struct mini_task *), 精准指向 t2 首地址"]

    S0 --> S1
    S1 --> S2
    S2 --> S3
    S3 --> S4
    S4 --> S5
    S5 --> S6
    S6 --> S7
```

---

## 三、核心数据结构与源码切片精讲（Curated Code Tour）

### 3.1 双向循环链表核心原语与“投毒”调试

源码位置：[`include/linux/list.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/list.h)（`Linux v2.6.24`）

```c
struct list_head {
    struct list_head *next, *prev;
};

#define LIST_HEAD_INIT(name) { &(name), &(name) }
#define LIST_HEAD(name) \
    struct list_head name = LIST_HEAD_INIT(name)

/* 在已知相邻的 prev 和 next 之间插入新节点 new */
static inline void __list_add(struct list_head *new,
                              struct list_head *prev,
                              struct list_head *next)
{
    next->prev = new;
    new->next = next;
    new->prev = prev;
    prev->next = new;
}

static inline void list_add(struct list_head *new, struct list_head *head)
{
    __list_add(new, head, head->next);       /* 头插法：适合实现栈 */
}

static inline void list_add_tail(struct list_head *new, struct list_head *head)
{
    __list_add(new, head->prev, head);       /* 尾插法：适合实现 FIFO 队列 */
}

/* 故意填入非法地址，用于捕获“删除后继续访问”的野指针 Bug */
#define LIST_POISON1  ((void *) 0x00100100)
#define LIST_POISON2  ((void *) 0x00200200)

static inline void __list_del(struct list_head *prev, struct list_head *next)
{
    next->prev = prev;
    prev->next = next;
}

static inline void list_del(struct list_head *entry)
{
    __list_del(entry->prev, entry->next);
    entry->next = LIST_POISON1;
    entry->prev = LIST_POISON2;
}

#define list_entry(ptr, type, member) \
    container_of(ptr, type, member)

#define list_for_each_entry(pos, head, member)                          \
    for (pos = list_entry((head)->next, typeof(*pos), member);          \
         prefetch(pos->member.next), &pos->member != (head);            \
         pos = list_entry(pos->member.next, typeof(*pos), member))
```

**关键设计拆解**：
- **哑表头（Dummy Head）消除边界判断**：空链表时 `head->next == head` 且 `head->prev == head`。无论链表为空还是只有一个元素，`__list_add` 和 `__list_del` 都**不需要任何 `if (head == NULL)` 分支判断**，指令流极度干净。
- **为什么 `list_del` 不把指针置 `NULL`，而要写 `LIST_POISON1/2`？** 这两个魔数是特意挑选的未映射非法虚拟地址。如果内核某处误对已删除节点再次解引用，CPU 会立即触发 Page Fault，内核 Oops 日志里直接打印出 `0x00100100`，开发者一眼就能断定是“链表脱链后误用（Use-after-del）”Bug，而不是普通的空指针解引用。
- **逗号表达式里的 `prefetch(pos->member.next)`**：在循环条件判断的同时，主动提示 CPU 把下一个节点提前预取进高速缓存，把链表遍历的 Cache Miss 隐藏在当前循环体的计算时间里。

### 3.2 `offsetof` 与 `container_of` 的指针算术魔法

源码位置：[`include/linux/stddef.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/stddef.h) 与 [`include/linux/kernel.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/kernel.h)（`Linux v2.6.24`）

```c
/* include/linux/stddef.h */
#define offsetof(TYPE, MEMBER) ((size_t) &((TYPE *)0)->MEMBER)

/* include/linux/kernel.h */
#define container_of(ptr, type, member) ({                      \
        const typeof( ((type *)0)->member ) *__mptr = (ptr);    \
        (type *)( (char *)__mptr - offsetof(type,member) );})
```

| 拆解片段 | 语法/编译器机制 | 为什么要这样写？ |
| :--- | :--- | :--- |
| `(type *)0` | 假想一个位于 0 号地址的 `type` 实例 | 配合 `->member` 与 `&` 取地址，并不真正读写内存，编译器在编译期直接折叠为常量整数 |
| `({ ... })` | GNU C 语句表达式（Statement Expression） | 允许在宏内部定义局部变量 `__mptr`，并以最后一条表达式作为整个宏的返回值 |
| `const typeof(...) *__mptr = (ptr);` | GNU C `typeof` 关键字 | **编译期类型防火墙** + 防止宏参数 `ptr` 带有副作用（如 `ptr++`）时被求值两次 |
| `(char *)__mptr - offsetof(...)` | 指针运算按元素大小缩放 | C 语言中指针减法会乘以 `sizeof(*p)`；必须先转为 1 字节步长的 `char *`，再按字节精准回退 |

> [!TIP]
> 在 C 语言中，`->` 运算符的优先级高于 `&`。因此 `&((TYPE *)0)->MEMBER` 等价于 `&(((TYPE *)0)->MEMBER)`：编译器完全不会生成访问 `0x0` 内存的机器指令，只会在编译阶段把该成员的字节偏移量直接算成常数。

### 3.3 哈希链表、红黑树与基数树全景速览

源码位置：[`include/linux/list.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/list.h)、[`include/linux/rbtree.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/rbtree.h) 与 [`include/linux/radix-tree.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/radix-tree.h)（`Linux v2.6.24`）

```c
/* 1. 哈希桶专用链表 (include/linux/list.h) */
struct hlist_head {
    struct hlist_node *first;        /* 仅 1 个指针！百万级哈希桶直接省一半内存 */
};
struct hlist_node {
    struct hlist_node *next, **pprev; /* 二级指针：指向前驱节点的 next 字段或表头的 first 字段 */
};

/* 2. 侵入式红黑树 (include/linux/rbtree.h) */
struct rb_node {
    unsigned long  rb_parent_color;  /* 高位存父节点指针，最低位(bit 0)存红黑颜色！ */
#define RB_RED     0
#define RB_BLACK   1
    struct rb_node *rb_right;
    struct rb_node *rb_left;
} __attribute__((aligned(sizeof(long)))); /* 强制对齐，确保父指针最低两位恒为 0 */

struct rb_root {
    struct rb_node *rb_node;
};

#define rb_parent(r)   ((struct rb_node *)((r)->rb_parent_color & ~3))
#define rb_color(r)    ((r)->rb_parent_color & 1)
#define rb_entry(ptr, type, member) container_of(ptr, type, member)

/* 3. 非侵入式基数树 (include/linux/radix-tree.h & lib/radix-tree.c) */
struct radix_tree_root {
    unsigned int            height;   /* 树当前高度 */
    gfp_t                   gfp_mask; /* 分配内部节点时的内存标志 */
    struct radix_tree_node  *rnode;   /* 指向根节点 */
};
/* lib/radix-tree.c 中的内部节点（对调用者隐藏，默认 64 叉树） */
struct radix_tree_node {
    unsigned int    height;           /* 自底向上的高度 */
    unsigned int    count;            /* 非空槽位计数 */
    struct rcu_head rcu_head;         /* 支持 RCU 无锁并发读取 */
    void            *slots[RADIX_TREE_MAP_SIZE]; /* 默认 2^6 = 64 个子指针或数据指针 */
    unsigned long   tags[RADIX_TREE_MAX_TAGS][RADIX_TREE_TAG_LONGS]; /* 脏页/回写位图标记 */
};
```

这三段短小精悍的定义里藏着 Linux 2.6 最经典的三个空间/时间优化技巧：
1. **`hlist_node` 的 `**pprev` 二级指针**：哈希表不需要 O(1) 访问链表尾，所以 `hlist_head` 砍掉 `prev` 指针省下一半桶数组空间；为了删第一个节点时不需要特殊判断“前驱是 `hlist_head` 还是 `hlist_node`”，`pprev` 统一指向“指向自己的那个指针变量的地址”（无论是 `head->first` 还是 `prev->next`），删除时只需 `*pprev = next` 一行搞定！
2. **`rb_node` 的指针低位偷色（Pointer Tagging）**：由于 `__attribute__((aligned(sizeof(long))))` 保证了所有 `rb_node` 地址至少 4 字节（64 位下 8 字节）对齐，地址最低两位永远是 `00`。内核干脆把红黑颜色塞进 `rb_parent_color` 的最低位，省掉一个独立的 `int color` 字段——当系统里有几十万个 VMA 或目录项节点时，省下的内存相当可观。
3. **`radix_tree_node` 的自顶向下 Tag 传播**：基数树把 32/64 位整数键值每 6 位切一段作为 `slots[64]` 的数组下标，查找不需要比较完整键值；更妙的是 `tags` 位图从叶子一路向上置位到根，内核扫描脏页回写磁盘时，只要看一眼上层节点的 `tags` 位为 0，就能整棵子树跳过！

---

## 四、本机终端小观察（Zero-Setup Hands-on Peek）

无需搭建内核编译环境，我们已经在仓库的 [`examples/ch00/intrusive_list.c`](../../examples/ch00/intrusive_list.c) 中用标准用户态 C 完整复刻了 Linux 2.6 的 `list_head`、`my_container_of`、`list_for_each_entry` 与 `list_for_each_entry_safe`。它构造了 3 个极简进程 `struct mini_task`（`init`、`bash`、`sshd`），将全部 3 个挂入 `all_tasks`，同时仅将后 2 个挂入 `run_queue`。

在仓库根目录执行以下命令编译并运行：

```bash
make -C examples bin/intrusive_list && ./examples/bin/intrusive_list
# 或者一键运行全部示例测试：
make -C examples test
```

典型终端输出如下：

```text
=== 1. 结构体成员偏移量观察 ===
offsetof(mini_task, tasks)    = 24 字节
offsetof(mini_task, run_list) = 40 字节
t2 起始地址=0x1b940050, &t2->run_list=0x1b940078, container_of 反推=0x1b940050

=== 2. 遍历全局进程链表 (all_tasks) ===
  [all_tasks] pid=1 comm=init prio=120
  [all_tasks] pid=42 comm=bash prio=120
  [all_tasks] pid=99 comm=sshd prio=115

=== 3. 遍历运行队列 (run_queue) ===
  [run_queue] pid=42 comm=bash prio=120
  [run_queue] pid=99 comm=sshd prio=115

=== 4. 安全删除并释放全部节点 (list_for_each_entry_safe) ===
  释放 pid=1 (init)
  释放 pid=42 (bash)
  释放 pid=99 (sshd)
[PASS] 侵入式链表与 container_of 验证通过！
```

对照第 1 节输出做一道小学减法：`0x1b940078 - 0x1b940050 = 0x28 = 40`（十进制），恰好等于 `offsetof(mini_task, run_list)`！而 `tasks` 位于 24 字节处（`int pid` 4 字节 + `char comm[16]` 16 字节 + `int prio` 4 字节），`run_list` 紧随其后位于 40 字节处。

> [!NOTE]
> 在现代 64 位 Linux 主机上，每个指针占 8 字节，因此 `struct list_head` 大小为 16 字节（`tasks` 在偏移 24，`run_list` 在偏移 40）；而在 32 位 x86 架构下 `struct list_head` 仅占 8 字节，`run_list` 偏移会变为 32 字节。此外，由于操作系统的地址空间随机化（ASLR），你每次运行看到的堆地址（如 `0x1b940050`）都会不同，但两个地址之差恒为 `0x28`。

---

## 五、双书伴读导航（Dual-Book Reading Guide）

读完本课后，建议按以下坐标翻阅两本经典原著，将“数据结构工具箱”彻底打牢：

- **主干必读（《深入 Linux 内核架构》）**：
  - **第 1 章 1.3.13「链表处理」**：建立 `list_head` 表头与链表元素的直觉（重点看图 1-11 与图 1-12，理解全书后续架构图为何常省略头尾回环连线）。
  - **第 1 章 1.3.15「数据类型」**：顺带扫一眼内核定长整数（`__u32`/`__s64`）、字节序转换宏与 `per-cpu` 变量，为后续读结构体扫清词汇障碍。
  - **附录 C C.2.7「双链表」、C.2.8「散列表」、C.2.9「红黑树」、C.2.10「基数树」**：本课源码的直接出处，重点精读 C.2.7 中 `super_block->s_files` 串联 `struct file` 的实战例子，以及 C.2.9 中 `rb_parent_color` 的位运算技巧。
- **初读可略过**：
  - 附录 C.2.10 中 `radix_tree_extend()` 与 `radix_tree_insert()` 的逐行树高扩展与位偏移计算，以及 `hlist_del_rcu()` 等 `_rcu` 后缀并发变体——等学到第 5 章并发同步与第 16 章页高速缓存时再回头细看，事半功倍。
- **底层补漏（《深入理解 Linux 内核（第 3 版）》）**：
  - **第 3 章「进程」中的「双向链表」与「进程链表」小节**：对照图 3-3（空链表与 3 元素循环链表）与表 3-1（常用链表原语速查表），看看 `init_task`（0 号进程）如何作为全局进程链表的起点配合 `for_each_process` 遍历全系统进程。

---

## 六、自测思考题（Checkpoints）

### 思考题 1：`container_of` 里的“多余”临时变量

为什么 Linux 2.6 的 `container_of` 宏不直接写成一行：
`#define container_of(ptr, type, member) ((type *)((char *)(ptr) - offsetof(type, member)))`
而要多此一举地写一句 `const typeof(((type *)0)->member) *__mptr = (ptr);`？

<details>
<summary>💡 点击展开参考解析</summary>

这行看似“多余”的赋值承担了两个关键的工程护栏作用：

1. **编译期类型安全检查**：如果直接把 `(ptr)` 强转成 `(char *)`，哪怕你手滑传错了一个完全不相关的指针类型（例如把 `struct dentry *` 误传给了期望 `struct list_head *` 的宏），强转都会把编译器告警全部吞掉，最终在运行时算出一个彻底错乱的野指针导致内核崩溃。而先赋值给 `const typeof(((type *)0)->member) *__mptr = (ptr);`，一旦 `ptr` 与目标 `member` 类型不匹配，GCC 会在编译阶段立刻抛出 `warning: initialization from incompatible pointer type`，把致命 Bug 消灭在编译期。
2. **避免宏参数副作用与保持 `const` 正确性**：如果调用者传入带副作用的表达式（如 `list_entry(p++, ...)`），将其先求值一次存入 `__mptr` 可确保表达式只求值一次；加上 `const` 则保证即使传入的是 `const struct list_head *` 指针也不会触发丢弃 `const` 限定符的警告。而且在 `-O2` 优化下，这个临时变量会被编译器完全优化消除，**运行时零开销**。

</details>

### 思考题 2：遍历时删除节点，为什么必须用 `_safe` 版本？

在 `examples/ch00/intrusive_list.c` 的第 4 阶段清理代码中，我们使用了 `list_for_each_entry_safe(pos, tmp, &all_tasks, tasks)`。如果把它换成普通的 `list_for_each_entry(pos, &all_tasks, tasks)` 并在循环体内调用 `list_del(&pos->tasks); free(pos);`，会发生什么？请结合内核真实实现中的 `LIST_POISON1` 分析。

<details>
<summary>💡 点击展开参考解析</summary>

展开普通版 `list_for_each_entry` 的 `for` 循环步进语句：
`pos = list_entry(pos->member.next, typeof(*pos), member)`。

在循环体执行 `list_del(&pos->tasks)` 时，内核会把 `pos->tasks.next` 改写为投毒地址 `LIST_POISON1`（`0x00100100`）；紧接着 `free(pos)`（内核中为 `kfree(pos)`）还会把整个 `pos` 对象的内存归还给分配器。此时本轮循环结束，执行步进语句去读 `pos->tasks.next`：
- 一方面触发了 **Use-After-Free（释放后使用）**；
- 另一方面即使尚未 `free`，读到的也是非法地址 `LIST_POISON1`，下一次循环解引用会立刻触发内核 Oops / 段错误！

而 `list_for_each_entry_safe(pos, n, head, member)` 的巧妙之处在于：**在进入循环体之前，先用临时游标 `n` 提前把下一个节点缓存下来**（`n = list_entry(pos->member.next, ...)`）。这样无论循环体里如何 `list_del` 甚至 `kfree(pos)`，步进时直接 `pos = n` 即可丝滑过渡到下一项。

</details>

### 思考题 3：为什么红黑树选侵入式，而基数树选非侵入式？

`struct rb_node` 采用侵入式设计直接嵌在业务结构体（如 VMA `vm_area_struct`）里，而页缓存使用的 `struct radix_tree_node` 却采用非侵入式设计（内部维护 `void *slots[64]` 指针数组）。请从**内存对象规模**与**查找键特征**两个维度分析这一设计差异。

<details>
<summary>💡 点击展开参考解析</summary>

1. **红黑树是“一对象一节点”且依赖自定义比较键**：像 VMA、Ext3 目录项这类对象，每个对象本身对应树里的一个节点，键值可能是地址区间或字符串哈希，必须由调用者自行比较。把 `rb_node` 嵌入业务对象，插入时零额外分配，且一个对象可以按不同维度嵌多棵红黑树。
2. **基数树是“多叉稀疏数组（Trie）”且键值是纯整数索引**：页高速缓存要按文件内的页偏移号（`unsigned long index`）快速映射到一个 `struct page *`。如果强行把 `slots[64]` 嵌进每个 `struct page` 里，每个物理页描述符都会暴涨几百字节，这是绝对不可接受的（系统里有数百万个 `struct page`，必须极度精简）。因此基数树把 64 叉内部索引节点（`radix_tree_node`）独立出来，只有当某段页号真正存在缓存页时才按需分配上层节点，叶子槽位 `slots[i]` 直接存放 `struct page *`，既保证了 `struct page` 的轻量化，又天然支持 RCU 无锁路径遍历与 `tags` 脏页位图加速。

</details>

---

> 📚 **课程导航**：[上一课：00-1 源码树全景](./00-1-source-tree-and-reading-guide.md) | [返回总目录](../../README.md) | [下一课：00-3 GNU C 扩展与面向对象](./00-3-gnu-c-and-oop-in-c.md)

> 📚 **课程导航**：[上一课：03-4 vmalloc 与高端内存映射](./03-4-vmalloc-and-highmem-mapping.md) | [返回总目录](../../README.md) | [下一课：04-1 进程虚拟地址空间](../ch04-virtual-memory/04-1-mm-struct-and-vma.md)

# 03-5 Slab 分配器：内核小对象的“预制件工厂”与缓存着色

> ⏱️ **预计阅读时间**：20 分钟 ｜ 🐧 **内核版本基准**：`Linux 2.6.24`（底层着色与本地缓存参考 `Linux 2.6.11`） ｜ 🏷️ **核心关键词**：`kmem_cache`、`kmem_list3`、`array_cache`、`struct slab`、`kmem_bufctl_t`、Slab 着色（Cache Coloring）、`kmalloc` / `kfree`

---

## 一、核心矛盾与设计取舍（Why Before How）

经过前面几课的学习，我们已经知道伙伴系统（Buddy System）是内核物理内存的“大宗批发商”，但它的最小出货单位是 **1 个完整页框（4 KiB）**。而内核在日常运行中，真正高频创建和销毁的却是一大堆几十到几百字节的小对象：每次 `fork()` 要分配 `task_struct`、`mm_struct`、`fs_struct`，每次打开文件或查路径要分配 `file`、`dentry`、`inode`。

如果我们用教科书式的朴素思路来解决小内存分配，马上会撞上三堵工程高墙：

1. **朴素方案 A：直接向伙伴系统拿整页**
   为一个 128 字节的 `dentry` 分配一整张 4096 字节的页框，**内部碎片率高达 96.9%**，几万个目录项就能瞬间吃光整机内存。
2. **朴素方案 B：在页上按 2 的幂次切块（早期 Linux 做法），用完即销毁归还**
   这确实把内部碎片压到了 50% 以下，但在高并发内核中依然暴露出三个致命性能瓶颈：
   - **反复拆装的开销**：进程和文件对象的生命周期极短，刚释放的对象马上又会被再次申请；每次都重新向伙伴系统要页、清零并初始化内部的自旋锁与链表头，纯粹是白做功。
   - **硬件缓存足迹（Cache Footprint）过大与锁竞争**：伙伴系统算法本身会读写大量管理元数据，把 CPU L1 Cache 里宝贵的热数据挤出去（“缓存污染”）；在 SMP 多核机器上，所有 CPU 一起抢同一把全局分配锁更是灾难。
   - **CPU L1 Cache 组相联冲突（Cache Thrashing）**：伙伴系统返回的物理页框总是 4 KiB（$2^{12}$）对齐的。如果每个页里的第 0 号对象都死板地从页首偏移 `0` 开始放，那么不同页中同编号对象的物理地址低 12 位完全相同。在硬件组相联缓存映射下，它们会**扎堆撞进同一个 L1 Cache 槽位（Set）**，导致热点对象互相把对方踢出高速缓存，而其他缓存行却空着睡大觉。

### Linux 2.6 的核心设计取舍：Slab 分配器

借鉴 Solaris 2.4（Jeff Bonwick 提出），Linux 2.6 在伙伴系统之上架起了一座**“预制件工厂 + 多级热缓存”——Slab 分配器**：

- **按类型建厂（`kmem_cache`）**：为高频内核对象各自建立专用缓存（如 `dentry`、`inode_cache`、`task_struct`）。对象释放后不急着拆毁，而是留在热池里“保温”，下次直接原样复用（还支持可选的 `ctor` 构造函数预初始化）。
- **三级分配层次（越往上越快，越往下越重）**：
  1. **每 CPU 本地对象数组（`array_cache`）**：后进先出（LIFO）存放刚在本核释放的对象指针。热点路径只需关本地中断、做一次数组下标递减，**无自旋锁 $O(1)$ 极速出货**，且刚释放的对象大概率还热乎地躺在当前 CPU 的 L1 Cache 中。
  2. **节点级三条 Slab 链表（`kmem_list3`）**：把该工厂名下的所有 Slab 按占用状态分成 `slabs_partial`（部分空闲）、`slabs_full`（全满）、`slabs_free`（全空）三条双向链表。只有本地数组空了或满了，才拿一次节点锁批量搬运 `batchcount` 个对象，把锁竞争摊薄几十倍。
  3. **伙伴系统批发新页（`cache_grow`）**：只有三条链表都挤不出空闲对象时，才通过 `kmem_getpages()` 向伙伴系统批量申请 $2^{\text{gfporder}}$ 个连续页框组成一个新 Slab。
- **Slab 着色（Cache Coloring）**：充分利用每个 Slab 末尾塞不下一个完整对象的“边角余料（`left_over`）”，把一部分余料挪到 Slab 开头当作偏移量，并且让同一工厂的不同 Slab 依次递增 1 个 L1 缓存行（`colour_off`）的偏移，把同偏移对象均匀打散到不同的 L1 Cache 组中。
- **通用 `kmalloc()` 复用同一引擎**：对于没有专建工厂的零散小内存需求，内核预先创建一组 2 的幂次大小（外加 96、192 字节）的通用 Slab 缓存数组 `malloc_sizes[]`，让 `kmalloc()` 和 `kfree()` 直接复用同一套高速通道。

> [!NOTE]
> 在 Linux 2.6 后期，为了照顾极小内存的嵌入式设备和超大内存的多核服务器，内核还引入了两个备选后端：**SLOB**（极简链表，约 600 行代码）和 **SLUB**（精简元数据，复用 `struct page` 字段）。但内核其余代码只需 `#include <linux/slab.h>`，前端接口（`kmalloc`、`kmem_cache_alloc` 等）完全统一。本课聚焦 2.6.24 默认且最经典的 **SLAB 分配器**。

---

## 二、全景可视化图解（Mermaid Visual Map）

### 图 1：Slab 分配器核心数据结构与指针拓扑

下面这张图把“快速路径（每 CPU 缓存）”、“慢速后端（三条 Slab 链表）”、“Slab 内部布局”以及“`kfree` 反向查找指针”全部串联在一起：

```mermaid
flowchart TD
    Chain["全局链表 cache_chain"] --> KC["struct kmem_cache (对象工厂描述符)"]

    subgraph FastPath["快速路径：每 CPU 本地缓存 (无自旋锁 LIFO)"]
        KC -->|"array[cpu_id]"| AC["struct array_cache (avail / limit / batchcount)"]
        AC -->|"柔性数组 entry[]"| ObjSlot1["空闲对象指针 (直指 Slab 内对象)"]
    end

    subgraph SlowPath["后端管理：按 NUMA 节点组织的三条 Slab 链表"]
        KC -->|"nodelists[node_id]"| L3["struct kmem_list3 (list_lock / colour_next)"]
        L3 -->|"1. 优先分配"| SP["slabs_partial (部分空闲链表)"]
        L3 -->|"2. 其次分配"| SF["slabs_free (全空链表)"]
        L3 -->|"已用尽"| SFU["slabs_full (全满链表)"]
    end

    SP --> SlabDesc["struct slab (colouroff / s_mem / inuse / free)"]

    subgraph SlabPage["单个 Slab 物理页布局 (2^gfporder 连续页框)"]
        Color["着色偏移区 (col * colour_off)"] --- Meta["slab 头 + kmem_bufctl_t[] (内置时)"]
        Meta --- Obj0["对象 0 (对齐填充)"]
        Obj0 --- Obj1["对象 1 (对齐填充)"]
        Obj1 --- ObjN["... 对象 num-1"]
        ObjN --- Tail["尾部剩余未用字节"]
    end

    SlabDesc -->|"s_mem 指向首个对象"| Obj0
    ObjSlot1 -.->|"直接命中"| Obj1

    subgraph ReverseMap["kfree() 反向查找通道 (复用 struct page)"]
        Page["struct page (标记 PG_slab)"] -->|"page->lru.next"| KC
        Page -->|"page->lru.prev"| SlabDesc
    end
```

### 图 2：`kmem_cache_alloc()` / `kmalloc()` 三级分配执行流

```mermaid
flowchart TD
    Start["kmalloc(size, flags) / kmem_cache_alloc(cachep, flags)"] --> IrqSave["关闭本地中断 local_irq_save()"]
    IrqSave --> GetAC["获取当前 CPU 的 ac = cachep->array[cpu_id]"]
    GetAC --> CheckAvail{"ac->avail > 0 ?"}

    CheckAvail -->|"是 (热点快路径)"| PopLIFO["ac->touched = 1; objp = ac->entry[--ac->avail]"]
    PopLIFO --> IrqRestore["恢复本地中断并返回 objp"]

    CheckAvail -->|"否 (本地缓存为空)"| Refill["进入 cache_alloc_refill() 并获取 l3->list_lock"]
    Refill --> ScanList{"slabs_partial 或 slabs_free 有空闲对象?"}

    ScanList -->|"有"| BatchMove["循环调用 slab_get_obj() 批量搬运 batchcount 个对象到 ac->entry[]"]
    BatchMove --> FixList["将用尽的 slab 移至 slabs_full，其余留 slabs_partial"]
    FixList --> UnlockPop["释放 list_lock，弹出 1 个对象并返回"]

    ScanList -->|"全空 (无可用对象)"| Grow["释放锁后调用 cache_grow()"]
    Grow --> ColorNext["递增 l3->colour_next 计算新着色偏移"]
    ColorNext --> GetPages["kmem_getpages() 向伙伴系统申请 2^gfporder 页并设 PG_slab"]
    GetPages --> MapPages["slab_map_pages() 设置 page->lru 反向指针并初始化 kmem_bufctl_t"]
    MapPages --> AddFree["挂入 l3->slabs_free 链表后重试填充"]
    AddFree --> Refill
```

### 图 3：Slab 着色（Cache Coloring）如何错开 L1 Cache 冲突

假设每页 4096 字节，装完头部和对象后尾部还剩 160 字节余料（`left_over`），L1 缓存行大小 `colour_off = 32` 字节，因此可得 `colour = 160 / 32 = 5` 种颜色（0~4）。新创建的 Slab 轮流把不同倍数的 32 字节挪到页首，使各 Slab 的 `对象 0` 落入不同的硬件缓存行：

```mermaid
flowchart LR
    subgraph S0["Slab 0 (colour = 0, 偏移 0B)"]
        S0_O0["对象 0 (页内 +0B -> L1 Set 0)"] --- S0_O1["对象 1 ..."] --- S0_R["尾部余料 160B"]
    end

    subgraph S1["Slab 1 (colour = 1, 偏移 32B)"]
        S1_C["着色空隙 32B"] --- S1_O0["对象 0 (页内 +32B -> L1 Set 1)"] --- S1_O1["对象 1 ..."] --- S1_R["尾部余料 128B"]
    end

    subgraph S2["Slab 2 (colour = 2, 偏移 64B)"]
        S2_C["着色空隙 64B"] --- S2_O0["对象 0 (页内 +64B -> L1 Set 2)"] --- S2_O1["对象 1 ..."] --- S2_R["尾部余料 96B"]
    end
```

---

## 三、核心数据结构与源码切片精讲（Curated Code Tour）

### 切片 1：工厂、每 CPU 缓存、三条链表与 Slab 描述符

源码位置：[`mm/slab.c`](https://elixir.bootlin.com/linux/v2.6.24/source/mm/slab.c)（注意：`struct kmem_cache` 在 2.6.24 中直接定义在 `.c` 文件里以对外部隐藏实现细节，已去噪调试宏）

```c
/* 每 CPU 本地空闲对象指针数组（无自旋锁热点通道） */
struct array_cache {
    unsigned int avail;      /* 当前可用对象个数，也是栈顶下标 */
    unsigned int limit;      /* 数组容量上限（超限时批量刷回 Slab） */
    unsigned int batchcount; /* 每次填充或刷回的批量大小（默认 limit/2） */
    unsigned int touched;    /* 近期是否被访问过（供内存回收参考） */
    spinlock_t lock;
    void *entry[];           /* 柔性数组：紧跟结构体之后的对象指针数组 */
};

/* 每个 NUMA 节点维护的三条 Slab 链表及着色进度 */
struct kmem_list3 {
    struct list_head slabs_partial; /* 排在第一位，使偏移为 0 生成更快汇编 */
    struct list_head slabs_full;
    struct list_head slabs_free;
    unsigned long free_objects;     /* 本节点所有 Slab 中空闲对象总数 */
    unsigned int free_limit;        /* 允许保留的空闲对象上限 */
    unsigned int colour_next;       /* 下一个新建 Slab 使用的颜色编号 */
    spinlock_t list_lock;           /* 保护三条链表的自旋锁 */
    struct array_cache *shared;     /* 同节点内多 CPU 共享的中转缓存 */
    struct array_cache **alien;     /* 跨 NUMA 节点归还缓存 */
};

/* 单个 Slab 的管理头部（可内置于页首，大对象 >= 512B 时外置） */
struct slab {
    struct list_head list;   /* 挂入 slabs_partial/full/free 之一 */
    unsigned long colouroff; /* 首个对象相对页首的字节偏移（含着色+头） */
    void *s_mem;             /* Slab 中第 0 号对象的虚拟起始地址 */
    unsigned int inuse;      /* 当前已分配出去的对象数量 */
    kmem_bufctl_t free;      /* 下一个空闲对象的下标（满时为 BUFCTL_END） */
};

/* 对象工厂总描述符 */
struct kmem_cache {
    struct array_cache *array[NR_CPUS]; /* 1) 每次分配/释放必访的每 CPU 缓存 */
    unsigned int batchcount;            /* 2) 可调参数 */
    unsigned int limit;
    unsigned int shared;
    unsigned int buffer_size;           /* 对齐填充后的单个对象字节数 */
    u32 reciprocal_buffer_size;         /* buffer_size 倒数，用乘法替代慢速除法 */

    unsigned int flags;                 /* 标志位，如 CFLGS_OFF_SLAB */
    unsigned int num;                   /* 每个 Slab 能容纳的对象总数 */
    unsigned int gfporder;              /* 每个 Slab 占 2^gfporder 个连续页 */
    gfp_t gfpflags;                     /* 传递给伙伴系统的强制标志（如 GFP_DMA） */

    size_t colour;                      /* 可用颜色总数 = left_over / colour_off */
    unsigned int colour_off;            /* 单级着色偏移步长（通常为 L1 缓存行大小） */
    struct kmem_cache *slabp_cache;     /* 外置 Slab 头时，用于分配头部的通用缓存 */
    unsigned int slab_size;             /* 对齐后的 Slab 头部 + bufctl 数组大小 */
    void (*ctor)(struct kmem_cache *, void *); /* 可选构造函数（2.6.22 起已移除 dtor） */

    const char *name;                   /* 显示在 /proc/slabinfo 中的名称 */
    struct list_head next;              /* 链入全局 cache_chain 链表 */
    struct kmem_list3 *nodelists[MAX_NUMNODES]; /* 必须放末尾，便于按实际节点数裁减 */
};
```

#### 核心设计精讲表

| 关键设计点 | 源码机制 | 背后的工程智慧 |
| --- | --- | --- |
| **空闲对象静态索引链** | `struct slab` 后紧跟 `kmem_bufctl_t[num]` 数组（本质是 `unsigned int`） | 不需要给每个空闲对象额外分配链表节点：`slabp->free` 存首个空闲槽下标，`bufctl[i]` 存下一个空闲槽下标，末尾以 `BUFCTL_END` 结束，紧凑且缓存友好。 |
| **内置 vs 外置 Slab 头** | 对象长度 $\ge \text{PAGE\_SIZE} / 8$（即 512B）时置位 `CFLGS_OFF_SLAB` | 小对象把 `struct slab` 直接塞进页首省一次分配；大对象如果塞页首会挤掉一个完整对象（浪费几百上千字节），干脆把头部外置到通用 `kmalloc` 缓存中。 |
| **反向指针复用 `page->lru`** | `page->lru.next = (void *)cache`；`page->lru.prev = (void *)slab` | 属于 Slab 的物理页已标上 `PG_slab`，不在伙伴系统空闲链表中，`lru` 字段正好空着。借鸡生蛋，让 `kfree(ptr)` 只需 `virt_to_page(ptr)` 就能 $O(1)$ 反查所属工厂和 Slab！ |
| **`nodelists` 置于末尾** | `struct kmem_list3 *nodelists[MAX_NUMNODES]` | 实际机器的 NUMA 节点数通常远小于编译上限 `MAX_NUMNODES`，放在结构体末尾允许运行时按实际节点数分配更小的内存。 |

---

### 切片 2：无锁快路径、批量补货与着色轮转

源码位置：[`mm/slab.c`](https://elixir.bootlin.com/linux/v2.6.24/source/mm/slab.c)（`____cache_alloc`、`slab_get_obj`、`cache_alloc_refill`、`cache_grow` 核心片段）

```c
/* 1. 热点快路径：外层 __cache_alloc 已关闭本地中断，全程无自旋锁 */
static inline void *____cache_alloc(struct kmem_cache *cachep, gfp_t flags)
{
    void *objp;
    struct array_cache *ac;

    ac = cpu_cache_get(cachep); /* 取得 cachep->array[smp_processor_id()] */
    if (likely(ac->avail)) {
        ac->touched = 1;
        objp = ac->entry[--ac->avail]; /* LIFO 弹出最近刚释放的“温热”对象 */
    } else {
        objp = cache_alloc_refill(cachep, flags); /* 慢路径：批量补货 */
    }
    return objp;
}

/* 2. 从单个 Slab 中按静态索引链取出 1 个空闲对象 */
static void *slab_get_obj(struct kmem_cache *cachep, struct slab *slabp,
                          int nodeid)
{
    void *objp = index_to_obj(cachep, slabp, slabp->free); /* s_mem + free * buffer_size */
    kmem_bufctl_t next;

    slabp->inuse++;
    next = slab_bufctl(slabp)[slabp->free]; /* 读出下一个空闲槽下标 */
    slabp->free = next;
    return objp;
}

/* 3. 新建 Slab 时计算轮转着色偏移（cache_grow 核心逻辑） */
static int cache_grow(struct kmem_cache *cachep, gfp_t flags,
                      int nodeid, void *objp)
{
    struct kmem_list3 *l3 = cachep->nodelists[nodeid];
    size_t offset;
    /* ... 持有 l3->list_lock 读取并轮转颜色编号 ... */
    offset = l3->colour_next;
    l3->colour_next++;
    if (l3->colour_next >= cachep->colour)
        l3->colour_next = 0;          /* 用完所有颜色后归零循环 */
    offset *= cachep->colour_off;     /* 换算为字节偏移（L1 缓存行的整数倍） */
    /* 随后解锁调用 kmem_getpages() 批页 -> alloc_slabmgmt() -> slab_map_pages()
     * -> cache_init_objs() 初始化 bufctl 数组与 ctor -> 挂入 l3->slabs_free */
}
```

**逐行拆解要点**：
- **快路径为什么这么快？** `____cache_alloc()` 命中 `likely(ac->avail)` 时，整个分配过程就是**读数组元素 + 递减计数**两条指令，连一把自旋锁都不碰。因为 `array_cache` 是每 CPU 独占的，外层只需 `local_irq_save()` 关掉当前 CPU 的本地中断，防止中断处理程序重入抢同一个数组即可。
- **释放对象时的“冷热分层”**：在 `__cache_free()` 中，如果 `ac->avail < ac->limit`，释放的对象指针直接压入 `ac->entry[ac->avail++]` 栈顶（下次分配立刻 LIFO 复用到最热的对象）。只有当数组满了，才调用 `cache_flusharray()` -> `free_block()`，**从数组底部（下标 `0` 到 `batchcount-1`）**把停留最久、最“冷”的一批对象按 FIFO 刷回各自的 Slab（若某个 Slab 变全空且 `l3->free_objects > l3->free_limit`，则通过 `slab_destroy()` 把整页还给伙伴系统）。

---

### 切片 3：通用缓存 `kmalloc()` 与反向定位 `kfree()`

源码位置：[`include/linux/slab_def.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/slab_def.h) 与 [`mm/slab.c`](https://elixir.bootlin.com/linux/v2.6.24/source/mm/slab.c)（通用接口声明见 [`include/linux/slab.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/slab.h)）

```c
/* include/linux/slab_def.h: 每种通用尺寸维护常规和 DMA 两套 Slab 缓存 */
struct cache_sizes {
    size_t             cs_size;
    struct kmem_cache *cs_cachep;
#ifdef CONFIG_ZONE_DMA
    struct kmem_cache *cs_dmacachep;
#endif
};

/* mm/slab.c: 静态定义的通用尺寸阶梯（32B 起步，含 96/192B，最高至 KMALLOC_MAX_SIZE） */
struct cache_sizes malloc_sizes[] = {
#define CACHE(x) { .cs_size = (x) },
#if (PAGE_SIZE == 4096)
    CACHE(32)
#endif
    CACHE(64)
#if L1_CACHE_BYTES < 64
    CACHE(96)
#endif
    CACHE(128)
#if L1_CACHE_BYTES < 128
    CACHE(192)
#endif
    CACHE(256)
    CACHE(512)
    /* ... 1024, 2048, 4096 ... 一直到 131072 乃至 33554432 ... */
    CACHE(ULONG_MAX)
};

/* mm/slab.c: 非常量 size 时的运行时查找入口 */
static __always_inline void *__do_kmalloc(size_t size, gfp_t flags, void *caller)
{
    struct kmem_cache *cachep;

    cachep = __find_general_cachep(size, flags); /* 向上匹配最近的 2 的幂次缓存 */
    if (unlikely(ZERO_OR_NULL_PTR(cachep)))
        return cachep;
    return __cache_alloc(cachep, flags, caller); /* 直接汇入标准 Slab 分配引擎 */
}

/* mm/slab.c: 仅凭对象指针就能精准归还给原工厂 */
void kfree(const void *objp)
{
    struct kmem_cache *c;
    unsigned long flags;

    if (unlikely(ZERO_OR_NULL_PTR(objp)))
        return;
    local_irq_save(flags);
    c = virt_to_cache(objp); /* 内部：virt_to_page(objp) -> page_get_cache(page) */
    __cache_free(c, (void *)objp);
    local_irq_restore(flags);
}
```

**代码亮点解析**：
- **编译期常量折叠优化**：我们在写内核代码时，绝大多数 `kmalloc(sizeof(struct foo), GFP_KERNEL)` 的 `size` 都是编译期常量。`<linux/slab_def.h>` 中的内联 `kmalloc()` 会利用 GCC 内建函数 `__builtin_constant_p(size)`，在**编译阶段就直接把目标 `malloc_sizes[i].cs_cachep` 算出来**，连运行时查表循环都省掉了！
- **为什么 `kfree()` 不需要传 `size`？** 在用户态 `malloc` 实现里，通常要在返回指针前面偷偷塞一个 8 字节的 header 记录块大小；而在 Linux 内核里，所有同一 Slab 页框里的对象大小都一模一样，只需通过 `virt_to_page(objp)` 找到页描述符，再顺着 `page->lru.next` 就能瞬间拿到 `struct kmem_cache *`，既省空间又防越界踩坏头部。

---

## 四、本机终端小观察（Zero-Setup Hands-on Peek）

无需编写或加载任何内核模块，在你的 Linux 终端中执行以下只读命令，即可直接窥探当前系统正在运转的 Slab 预制件工厂：

### 1. 普通用户可读：查看 Slab 总体内存占用（可回收 vs 不可回收）

```bash
grep -E "Slab|SReclaimable|SUnreclaim" /proc/meminfo
```

代表性输出：

```text
Slab:             538064 kB
SReclaimable:     243248 kB
SUnreclaim:       294816 kB
```

- `Slab`：当前整个 Slab 分配器占用的物理内存总量（约 525 MB）。
- `SReclaimable`：带有 `SLAB_RECLAIM_ACCOUNT` 标志、内存紧张时可被内核回收的 Slab（最典型的是目录项缓存 `dentry` 和索引节点缓存 `inode_cache`）。
- `SUnreclaim`：不可直接回收的核心数据结构 Slab（如正在运行的进程 `task_struct`、网络套接字等）。

### 2. 需要 root 权限：检阅各个专用与通用 Slab 工厂明细

```bash
sudo grep -E "^(#|dentry|inode_cache|task_struct|kmalloc-64|kmalloc-128)" /proc/slabinfo
```

代表性输出：

```text
# name            <active_objs> <num_objs> <objsize> <objperslab> <pagesperslab> : tunables <limit> <batchcount> <sharedfactor> : slabdata <active_slabs> <num_slabs> <sharedavail>
dentry            184210 191016    192   21    1 : tunables    0    0    0 : slabdata   9096   9096      0
inode_cache        92412  95200    608   13    2 : tunables    0    0    0 : slabdata   7323   7323      0
task_struct          842    864   4096    8    8 : tunables    0    0    0 : slabdata    108    108      0
kmalloc-128         6412   6656    128   32    1 : tunables    0    0    0 : slabdata    208    208      0
kmalloc-64         24180  24576     64   64    1 : tunables    0    0    0 : slabdata    384    384      0
```

读懂这几个关键数字，你就看懂了整个 Slab 工厂的实时账本：
- `dentry`：单个对象对齐后 `192` 字节，每 1 页（4096B）塞 `21` 个对象（$21 \times 192 = 4032$ 字节，余下 64 字节正好可用作着色或对齐）。
- `inode_cache`：单个对象 `608` 字节，如果只用 1 页只能放 6 个（浪费 448B），于是分配器自动选了 `pagesperslab = 2`（8192B），一口气放 `13` 个对象，把内部碎片压到极低。
- `kmalloc-64` / `kmalloc-128`：这就是通用 `kmalloc()` 背后对应的 2 的幂次通用缓存，分别在 1 页内切出 64 个和 32 个槽位。

> [!NOTE]
> `/proc/slabinfo` 默认文件权限为 `-r--------`（仅 root 可读），这是为了防止普通用户通过观测内核对象的分配频率进行侧信道攻击；如果当前环境没有 `sudo` 权限，仅运行第 1 条 `/proc/meminfo` 命令即可安全观察。另外，现代 64 位 Linux 发行版默认启用了 SLUB 分配器，它为了向后兼容保留了完全相同的 `/proc/slabinfo` 格式，但不再使用 2.6 SLAB 的 `array_cache` 调优参数，因此 `tunables` 后的三列通常会显示为 `0 0 0`。

---

## 五、双书伴读导航（Dual-Book Reading Guide）

- **主干必读**：《深入 Linux 内核架构》第 3 章 `3.6 slab 分配器`
  - 精读 `3.6.3 slab 分配的原理`（重点看 **图 3-45 slab 缓存的精细结构**、**图 3-46 slab 的精细结构**、**图 3-47 slab 中空闲对象的管理**）
  - 精读 `3.6.4 实现` 中的 `1. 数据结构`、`3. 创建缓存`（重点看着色公式）、`4. 分配对象`（**图 3-50**）、`5. 缓存的增长`、`6. 释放对象`（**图 3-52**）
  - 精读 `3.6.5 通用缓存`（`malloc_sizes[]`、`__do_kmalloc`、`kfree`）
- **初读可略过**：
  - `3.6.4` 开头的 `CONFIG_DEBUG_SLAB` 调试机制（Red Zoning 与 Object Poisoning）；
  - `3.6.4` 第 2 小节 `初始化` 中为解决“先有鸡还是先有蛋”而设计的 `g_cpucache_up` 四阶段状态机（`NONE -> PARTIAL_AC -> PARTIAL_L3 -> FULL`）代码细节；
  - `reciprocal_divide` 用乘法替代除法的数学推导，以及 NUMA 跨节点 `alien` 缓存细节；
  - `3.7 处理器高速缓存和 TLB 控制` 中各 CPU 体系结构的刷新宏清单（先建立语义概念即可）。
- **底层补漏**：《深入理解 Linux 内核（第 3 版）》第 8 章《内存管理》
  - 重点补读 `内存区管理`、`slab 分配器`、`slab 着色`（**图 8-6** 把 `col * aln + dsize` 讲得非常透彻）、`空闲 Slab 对象的本地高速缓存`、`通用对象`，以及 `内存池（mempool_t）` 一节。

---

## 六、自测思考题（Checkpoints）

### 思考题 1
在多核（SMP）系统上，`kmem_cache_alloc()` 命中每 CPU 的 `array_cache` 时，为什么**不需要**获取自旋锁，却**必须**调用 `local_irq_save()` 关闭本地中断？如果不关本地中断会出什么问题？

<details>
<summary>💡 点击展开参考解析</summary>

1. **为什么不需要自旋锁**：每个 CPU 都有自己专属的 `cachep->array[smp_processor_id()]` 指针数组，其他 CPU 不会来读写当前 CPU 的 `array_cache`，因此不存在跨核并发竞争，省去了昂贵的跨核总线锁和缓存行乒乓效应。
2. **为什么必须关本地中断**：虽然没有其他 CPU 抢，但**当前 CPU 自己**可能在执行 `objp = ac->entry[--ac->avail]` 的半路上被硬件中断（比如网卡收包中断）打断！而中断处理程序完全可能也调用 `kmalloc(..., GFP_ATOMIC)` 或 `kmem_cache_alloc()` 去操作**同一个** `array_cache`。如果不关本地中断，中断上下文和被中断的进程上下文就会同时修改 `ac->avail`，导致同一个对象指针被分配两次，或者数组下标错乱引发内核崩溃。

</details>

### 思考题 2
假设某 32 位机器的页大小为 4096 字节，L1 缓存行大小 `colour_off = 32` 字节。现在创建一个专用 Slab 缓存，对齐后的对象大小恰好是 `1024` 字节，`gfporder = 0`（每个 Slab 占 1 页），且因为对象 $\ge 512$ 字节，Slab 管理头放在外部（`CFLGS_OFF_SLAB`）。请问这个缓存能划分出几种颜色（`colour`）？Slab 着色在这里能起作用吗？

<details>
<summary>💡 点击展开参考解析</summary>

1. **计算过程**：
   - Slab 总字节数 = $4096$ 字节；
   - 由于是外置头部，页内头部开销 `dsize = 0`；
   - 可容纳对象数 `num` = $4096 / 1024 = 4$ 个；
   - 尾部余料 `left_over` = $4096 - 4 \times 1024 = 0$ 字节；
   - 颜色数 `colour` = `left_over / colour_off` = $0 / 32 = 0$（意味着只有唯一的颜色 0，偏移恒为 0）。
2. **结论**：Slab 着色在这里**无法起作用**。因为对象大小刚好整除页大小，页内没有任何“边角余料”可以腾挪到开头做偏移。这也是为什么 Slab 着色本质上是“变废为宝”——只利用原本就会浪费掉的 `left_over` 碎片空间，绝不会为了着色而白白多占一页内存或少放一个对象。

</details>

### 思考题 3
调用 `kfree(ptr)` 时，调用者只传入了一个 `void *ptr` 指针，既没有告诉内核这块内存有多大，也没有告诉内核它来自哪个 `kmem_cache`。内核是如何在 $O(1)$ 时间内准确找到它所属的 `kmem_cache`、所属的 `struct slab` 以及它在该 Slab 中的对象下标的？

<details>
<summary>💡 点击展开参考解析</summary>

内核借助了物理页描述符 `struct page` 的“闲置字段复用”完成了三级 $O(1)$ 定位：
1. **定位页框**：`ptr` 是直接映射区的内核虚拟地址，通过 `virt_to_page(ptr)` 做一次简单的偏移减法和右移（`PAGE_SHIFT`），直接索引到全局 `mem_map` 中对应的 `struct page *page`。
2. **定位工厂与 Slab**：在 `cache_grow()` 初始化该页框时，内核已将 `page->lru.next` 指向所属的 `struct kmem_cache *`，将 `page->lru.prev` 指向所属的 `struct slab *`。因此 `kfree()` 通过 `page_get_cache(page)` 瞬间拿到工厂指针 `c`，在需要刷回 Slab 时通过 `page_get_slab(page)` 瞬间拿到 `slabp`。
3. **定位对象下标**：拿到 `slabp` 后，对象在 Slab 中的槽位下标就是 `(ptr - slabp->s_mem) / cachep->buffer_size`（在 2.6.24 中更是用预先算好的 `reciprocal_buffer_size` 配合乘法和移位替代了慢速硬件除法），从而精准更新 `kmem_bufctl_t` 空闲索引链。

</details>

---

> 📚 **课程导航**：[上一课：03-4 vmalloc 与高端内存映射](./03-4-vmalloc-and-highmem-mapping.md) | [返回总目录](../../README.md) | [下一课：04-1 进程虚拟地址空间](../ch04-virtual-memory/04-1-mm-struct-and-vma.md)

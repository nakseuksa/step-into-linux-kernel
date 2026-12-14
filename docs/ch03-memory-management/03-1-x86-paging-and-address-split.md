> 📚 **课程导航**：[上一课：02-5 完全公平调度器 CFS](../ch02-process-and-sched/02-5-cfs-and-vruntime.md) | [返回总目录](../../README.md) | [下一课：03-2 物理内存组织层级](./03-2-node-zone-and-page.md)

# 03-1 [硬件特写] x86 分段、多级分页与 3G/1G 地址空间划分

> ⏱️ **预计阅读时间**：18 分钟 ｜ 🐧 **内核版本基准**：`Linux 2.6.24`（搭配 `Linux 2.6.11` x86 硬件特写）
> 🏷️ **核心关键词**：扁平分段、GDT、四级页表折叠、PAE、TLB 与 PGE、3G/1G 划分、`PAGE_OFFSET`、`ZONE_HIGHMEM`

---

## 一、核心矛盾与设计取舍（Why Before How）

在上一章，我们看到了进程如何在 CPU 上被调度切换；但每个进程都以为自己独占了一整块干净连续的内存，且绝不能偷窥到其他进程或内核的数据。为了把这份“安全且独占的幻觉”落地，Linux 必须与 CPU 的内存管理单元（MMU）正面交锋。在经典的 32 位 x86（IA-32）平台上，内核工程师一上来就面临四个环环相扣的架构矛盾：

### 1. 硬件强塞“分段 + 分页”，为何 Linux 把分段架空成“透明玻璃”？

x86 架构为了向古老的 8086/80286 兼容，在硬件电路上硬性规定：CPU 发出的任何**逻辑地址**（`段选择符 : 段内偏移量`）必须先过**分段单元**变成**线性地址**，再过**分页单元**才能变成**物理地址**。

- **朴素想法（分段隔离）**：既然硬件已经提供了分段，不如像早期 MS-DOS 或 OS/2 那样，给每个进程分配不同基址（`Base`）和限长（`Limit`）的代码段、数据段和栈段，用分段来做进程隔离。
- **为什么行不通**：
  1. **跨平台移植噩梦**：Linux 的核心目标是“一套源码跑遍天下 CPU”，而 ARM、MIPS、PowerPC 等 RISC 架构几乎不支持分段。如果内核深度依赖分段，移植成本将高到不可接受。
  2. **功能冗余且繁琐**：分段和分页都能隔离地址空间，但分段难以处理外部碎片、也难以按固定粒度做磁盘换出（Swap），而且进程切换时还要折腾局部描述符表（LDT）。
- **Linux 的工程取舍（扁平内存模型）**：硬件规定“必须过分段”，Linux 就用最巧妙的方式**顺着规则架空它**——在全局描述符表（GDT）里只配置 4 个核心段描述符（用户代码/数据段、内核代码/数据段），把它们的基址统统设为 `0x00000000`，粒度 `G=1`、限长设为 `0xFFFFF`（覆盖全部 4GB）。于是，分段单元做加法时永远只是 `0 + Offset = Offset`，**逻辑地址的偏移量直接等于线性地址**！Linux 只保留了段描述符里唯一无法替代的功能——**特权级检查**（`DPL = 0` 内核态 vs `DPL = 3` 用户态），把所有地址映射和隔离工作全权交给分页单元。

| Linux 核心段 | 对应段选择符宏 | Base（基址） | Limit（限长，G=1） | DPL（特权级） | 角色 |
| --- | --- | --- | --- | --- | --- |
| 用户代码段 | `__USER_CS` | `0x00000000` | `0xFFFFF` (4GB) | `3` (Ring 3) | 所有用户进程共享的指令段 |
| 用户数据段 | `__USER_DS` | `0x00000000` | `0xFFFFF` (4GB) | `3` (Ring 3) | 所有用户进程共享的数据/栈段 |
| 内核代码段 | `__KERNEL_CS` | `0x00000000` | `0xFFFFF` (4GB) | `0` (Ring 0) | 内核态指令执行段 |
| 内核数据段 | `__KERNEL_DS` | `0x00000000` | `0xFFFFF` (4GB) | `0` (Ring 0) | 内核态数据/内核栈段 |

### 2. 为什么不用一维扁平页表，反而要搞“四级抽象 + 按需折叠”？

分页单元把 4GB 线性地址切成 4KB（$2^{12}$ 字节）一页，总共是 $2^{20} = 1,048,576$ 页。

- **朴素想法（一维大数组）**：给每个进程配一个长度 1048576 的一维数组，下标就是虚拟页号，数组元素存物理页框号（4 字节）。查表只需一次访存，极其简单！
- **为什么行不通**：这个数组每个进程要固定吃掉 $2^{20} \times 4\text{ B} = 4\text{ MB}$ 的**连续物理内存**，哪怕它只是一个 `hello world` 进程！系统里跑 256 个进程，光页表就烧掉 1GB 物理内存。到了 64 位（哪怕只用 48 位虚拟地址），一维页表更是需要 $2^{36} \times 8\text{ B} = 512\text{ GB}$ / 进程，彻底荒谬。
- **Linux 的工程取舍（多级树形按需分配 + 统一四级抽象）**：
  - **按需分配**：32 位常规分页把 20 位页号拆成 `10 位页目录（PGD） + 10 位页表（PTE）`。进程启动时只需分配 1 页（4KB）的 PGD，只有当进程真正用到某个 4MB 区间时，才动态分配对应的 4KB 二级页表，未使用的地址空洞直接填 `0`，不占物理内存。
  - **四级统一抽象**：从 Linux 2.6.11 开始，为了原生支持 64 位 x86_64（48 位地址拆成 `9+9+9+9+12`），内核核心层统一采用四级页表模型：**`PGD -> PUD -> PMD -> PTE`**。那 32 位非 PAE 硬件只有两级怎么办？Linux 通过头文件把 `PUD` 和 `PMD` 的表项数设为 `1`（占 0 比特），编译器在内联优化时会直接把这两级**零开销折叠**掉！而启用 36 位物理地址扩展（**PAE**，可寻址 64GB RAM）时，页表项扩为 64 位（每页只能放 512 项），线性地址拆为 `2+9+9+12` 三级，内核便只折叠 `PUD`，让 `PGD` 对应硬件的 4 项页目录指针表（PDPT），`PMD` 对应硬件页目录。

### 3. 多级页表要多次访存，TLB 如何挽救性能？

两级页表意味着 CPU 每读写一个变量，硬件都要先查 PGD、再查 PTE、最后才访问真正的数据——访存次数瞬间翻成 **3 倍**（64 位四级页表更是 **5 倍**）！

- **硬件救星（TLB 快表）**：CPU 内部集成了一块极快的片上联想缓存 **TLB（Translation Lookaside Buffer）**，直接缓存最近用过的 `虚拟页号 -> 物理页框号` 映射。只要命中 TLB，地址翻译在 1 个时钟周期内完成，完全绕过内存中的多级页表。
- **Linux 的配套优化**：
  - **全局页保护（`PGE` + `_PAGE_GLOBAL`）**：进程切换时，内核把新进程的 PGD 物理地址写入 `cr3` 寄存器，硬件会顺带把本地 TLB 全部刷空。但内核空间对所有进程都是一样的，刷掉太可惜！因此 Linux 启用 `cr4` 的 `PGE` 标志，给内核页表项打上 `_PAGE_GLOBAL` 标记，进程切换时内核页的 TLB 条目纹丝不动。
  - **4MB 大页（PSE）**：对内核直接映射区，在支持 `PSE`（Page Size Extension）的 CPU 上直接用 4MB 大页，省掉二级页表并大幅减少 TLB 占用。
  - **精准刷新与懒惰 TLB（Lazy TLB）**：修改单个用户页表项时用 `invlpg` 指令只刷单条；多核下内核线程借用上一个进程的页表（`active_mm`）且不访问用户空间，进入 `TLBSTATE_LAZY` 模式后直接忽略其他核发来的用户态 TLB 刷新核间中断（IPI），省下大量跨核同步开销。

### 4. 为什么是 3G/1G 划分，且内核 1GB 里只有 896MB 做线性映射？

32 位进程拥有 4GB 虚拟地址空间，内核代码和数据结构放哪里？

- **朴素想法 A（4G/4G 独立空间）**：用户进程独享 4GB，内核也独享 4GB。代价是每次系统调用或中断陷入内核，都必须修改 `cr3` 切换页表、清空整个用户态 TLB，返回用户态再切一次，系统调用性能会暴跌。
- **朴素想法 B（3G/1G，且内核 1GB 全做线性映射）**：把低 3GB 给用户进程，高 1GB（`0xC0000000` ~ `0xFFFFFFFF`）固定留给内核并共享给所有进程（进程切换只换低 3GB，内核 1GB 映射不变）。但如果把 1GB 虚拟空间全部一比一映射给前 1GB 物理内存，内核将**彻底没有剩余的虚拟地址**来做非连续大块内存分配（`vmalloc`），也无法给超过 1GB 的物理内存腾出临时映射窗口！
- **Linux 的工程取舍（896MB 线性映射 + 128MB 功能窗口）**：
  - **前 896MB（`0xC0000000` ~ `0xF7FFFFFF`）**：直接线性映射物理内存 `0 ~ 896MB`。虚拟地址与物理地址之间只有一个固定偏移 `PAGE_OFFSET`（`0xC0000000`），内核用一次加减法（`__pa` / `__va`）就能完成转换，无需查页表。
  - **后 128MB（`0xF8000000` ~ `0xFFFFFFFF`）**：硬性保留为内核的“多功能动态窗口”，依次划分为三块——**`vmalloc` 非连续映射区**（如动态加载内核模块）、**持久内核映射区（`PKMAP`）**（`kmap()` 把高端物理页长期挂入内核）、**固定映射区（`FIXMAP`）**（编译期确定虚拟地址的常量槽位，供本地 APIC 及 `kmap_atomic()` 原子临时映射使用）。
  - **历史连锁反应**：正因为直接映射区封顶在 896MB，物理内存超过 896MB 的页帧无法永久驻留在内核线性空间中，Linux 才不得不在物理内存管理中划出 **`ZONE_HIGHMEM`（高端内存域）**——这正是我们下一课（`03-2`）要深入剖析的物理内存组织层级！

---

## 二、全景可视化图解（Mermaid Visual Map）

### 图 1：x86 地址翻译流水线与 32 位四级页表折叠拓扑

下面的流程图完整呈现了逻辑地址如何穿过“扁平分段”，再经过 TLB 快路径或硬件两级页表（对应 Linux 源码的四级抽象）最终抵达物理内存：

```mermaid
flowchart LR
  subgraph SEG["1. 扁平分段单元 (Base=0, 仅做特权级检查)"]
    LA["逻辑地址 (段选择符:偏移量)"] --> GDT["GDT 描述符 (Base=0x0, Limit=4GB, DPL=0/3)"]
    GDT --> LIN["32位线性地址 (值等于逻辑偏移量)"]
  end

  subgraph SPLIT["2. 线性地址拆解 (32位非PAE)"]
    LIN --> PGD_IDX["高10位: PGD索引 (bit 31..22)"]
    LIN --> PTE_IDX["中10位: PTE索引 (bit 21..12)"]
    LIN --> OFF["低12位: 页内偏移 (bit 11..0)"]
  end

  subgraph MMU["3. TLB 快路径与多级查表慢路径"]
    PGD_IDX --> TLB{"命中 TLB 快表?"}
    PTE_IDX --> TLB
    TLB -->|"命中 (1周期直达)"| PA["物理页帧基址 + 12位偏移量 = 物理地址"]

    TLB -->|"未命中 (硬件遍历页表)"| CR3["cr3 寄存器 (当前进程 PGD 物理基址)"]
    CR3 --> PGD["PGD 页全局目录 (1024项 x 4B = 4KB)"]
    PGD -->|"软件抽象: pud_offset (折叠为0位)"| PUD["PUD 页上级目录 (PTRS_PER_PUD=1)"]
    PUD -->|"软件抽象: pmd_offset (折叠为0位)"| PMD["PMD 页中间目录 (PTRS_PER_PMD=1)"]
    PMD -->|"硬件实际直接跳转"| PTE["PTE 页表 (1024项 x 4B = 4KB)"]
    PTE -->|"取出20位物理页框号并回填 TLB"| PA
  end

  OFF --> PA
```

### 图 2：32 位 IA-32 4GB 虚拟地址空间 3G/1G 划分与物理内存映射关系

下面的拓扑图展示了 4GB 虚拟地址如何切分为 3GB 用户空间与 1GB 内核空间，以及内核 1GB 内部的 896MB 线性映射区和 128MB 功能窗口如何对接物理内存：

```mermaid
flowchart TD
  subgraph VA["32位 4GB 虚拟地址空间 (0x00000000 ~ 0xFFFFFFFF)"]
    U["用户态空间 3GB (0x00000000 ~ 0xBFFFFFFF, 进程切换时更换)"]
    LIN["内核线性直接映射区 896MB (PAGE_OFFSET 0xC0000000 ~ high_memory)"]
    GAP1["8MB 安全护栏 (VMALLOC_OFFSET, 捕获内核越界访问)"]
    VM["vmalloc 非连续映射区 (VMALLOC_START ~ VMALLOC_END)"]
    GAP2["2页 保护空洞 (2 x 4KB)"]
    PK["持久内核映射区 PKMAP (PKMAP_BASE, 1024页 = 4MB)"]
    FIX["固定映射区 FIXMAP (FIXADDR_START ~ 0xFFFFF000, 含 APIC 与 kmap_atomic)"]
  end

  subgraph PA["物理内存 (RAM)"]
    DMA["ZONE_DMA (0 ~ 16MB)"]
    NORM["ZONE_NORMAL (16MB ~ 896MB)"]
    HIGH["ZONE_HIGHMEM (大于 896MB 的物理内存)"]
  end

  LIN -->|"线性平移: __pa(va) = va - 0xC0000000"| DMA
  LIN -->|"线性平移: __pa(va) = va - 0xC0000000"| NORM
  VM -.->|"按需修改页表映射到零散物理页"| HIGH
  PK -.->|"kmap() 持久动态映射"| HIGH
  FIX -.->|"kmap_atomic() 原子临时映射"| HIGH
  U -.->|"通过进程独立页表映射 (用户态不区分高端/普通内存)"| HIGH
```

---

## 三、核心数据结构与源码切片精讲（Curated Code Tour）

### 切片 1：32 位两级页表位移、类型封装与 PTE 标志位

> 📍 **源码路径**：[`include/asm-i386/pgtable-2level.h`](https://elixir.bootlin.com/linux/v2.6.11/source/include/asm-i386/pgtable-2level.h)（`Linux 2.6.11` 硬件特写）与 [`include/asm-x86/pgtable_32.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/asm-x86/pgtable_32.h)（`Linux 2.6.24` 统一 x86 目录）

```c
/* 32位非 PAE 下的两级页表位移与表项数定义 */
#define PAGE_SHIFT      12
#define PAGE_SIZE       (1UL << PAGE_SHIFT)       /* 4096 字节 (4KB) */
#define PAGE_MASK       (~(PAGE_SIZE - 1))        /* 0xFFFFF000 */

#define PGDIR_SHIFT     22                        /* 12位偏移 + 10位PTE */
#define PTRS_PER_PGD    1024                      /* 2^10 项，共占 4KB */
#define PTRS_PER_PTE    1024                      /* 2^10 项，共占 4KB */

/* 用 struct 封装整数，防止内核代码误把页表项当普通整数直接算术运算 */
typedef struct { unsigned long pte_low; } pte_t;
typedef struct { unsigned long pgd; } pgd_t;
typedef struct { unsigned long pgprot; } pgprot_t;

/* 常见 PTE/PGD 硬件标志位 (位于 32位表项的低 12位) */
#define _PAGE_PRESENT   0x001   /* Bit 0: 页在物理内存中 (为0则触发缺页异常) */
#define _PAGE_RW        0x002   /* Bit 1: 0=只读, 1=可读写 */
#define _PAGE_USER      0x004   /* Bit 2: 0=仅内核态可访问, 1=用户态可访问 */
#define _PAGE_PWT       0x008   /* Bit 3: 硬件缓存通写(Write-Through)控制 */
#define _PAGE_PCD       0x010   /* Bit 4: 禁用该页的硬件缓存(Cache Disable) */
#define _PAGE_ACCESSED  0x020   /* Bit 5: 硬件访问后自动置1 (供页面回收判断活跃度) */
#define _PAGE_DIRTY     0x040   /* Bit 6: 硬件写入后自动置1 (页内容已被修改) */
#define _PAGE_PSE       0x080   /* Bit 7: 仅PGD有效, 1表示4MB大页(无二级页表) */
#define _PAGE_GLOBAL    0x100   /* Bit 8: 全局页, 切换cr3时不从TLB中刷出 */
```

**为什么页表项要包一层 `struct`？**
初学者常疑惑：明明里面只有一个 `unsigned long`，直接 `typedef unsigned long pte_t;` 不行吗？不行！第一，C 语言里基础类型会隐式转换，包一层 `struct` 就能强制内核代码只能通过 `pte_val()` / `__pte()` 等辅助宏操作，杜绝把 `pgd_t` 错传给 `pte_t` 的低级 Bug；第二，一旦开启 PAE，32 位平台上的 `pte_t` 立刻变成包含两个 `unsigned long`（`pte_low` 和 `pte_high`）的 64 位结构体，上层代码却一行不用改！

### 切片 2：四级页表如何在 32 位非 PAE 下“零开销折叠”？

> 📍 **源码路径**：[`include/asm-generic/pgtable-nopud.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/asm-generic/pgtable-nopud.h) 与 [`include/asm-generic/pgtable-nopmd.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/asm-generic/pgtable-nopmd.h)（`Linux 2.6.24`）

```c
/* include/asm-generic/pgtable-nopud.h: 把 PUD 折叠进 PGD */
#define PUD_SHIFT       PGDIR_SHIFT               /* 同样是 22 */
#define PTRS_PER_PUD    1                         /* 只有1项，不消耗任何地址位 */
#define PUD_SIZE        (1UL << PUD_SHIFT)        /* 4MB */
#define PUD_MASK        (~(PUD_SIZE - 1))

typedef struct { pgd_t pgd; } pud_t;

static inline int pud_none(pud_t pud)     { return 0; }
static inline int pud_present(pud_t pud)  { return 1; }
static inline pud_t *pud_offset(pgd_t *pgd, unsigned long address)
{
    return (pud_t *)pgd;                          /* 原封不动返回 pgd 指针! */
}

/* include/asm-generic/pgtable-nopmd.h: 再把 PMD 折叠进 PUD */
#define PMD_SHIFT       PUD_SHIFT                 /* 同样是 22 */
#define PTRS_PER_PMD    1                         /* 同样只有1项 */

typedef struct { pud_t pud; } pmd_t;

static inline pmd_t *pmd_offset(pud_t *pud, unsigned long address)
{
    return (pmd_t *)pud;                          /* 原封不动返回 pud (即 pgd) 指针! */
}
```

**源码走读（编译器魔术）**：
当架构无关的内存管理代码（例如缺页异常处理）按部就班地执行标准四级遍历时：
```c
pgd = pgd_offset(mm, addr);      /* 1. 取出 PGD 表项指针 */
pud = pud_offset(pgd, addr);     /* 2. 内联展开为 (pud_t *)pgd，0 条机器指令 */
pmd = pmd_offset(pud, addr);     /* 3. 内联展开为 (pmd_t *)pud，0 条机器指令 */
pte = pte_offset_map(pmd, addr); /* 4. 直接拿 PGD 项指向的物理页，按中10位索引 PTE */
```
编译优化后，中间两步彻底蒸发，既保证了代码在 32 位和 64 位间的高度统一，又没有浪费哪怕 1 个 CPU 周期！

### 切片 3：3G/1G 线性地址转换与内核 128MB 功能区边界宏

> 📍 **源码路径**：[`include/asm-x86/page_32.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/asm-x86/page_32.h) 与 [`include/asm-x86/pgtable_32.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/asm-x86/pgtable_32.h)（`Linux 2.6.24`）

```c
/* include/asm-x86/page_32.h: 3G/1G 划分基准与 O(1) 线性地址转换 */
#define __PAGE_OFFSET   ((unsigned long)CONFIG_PAGE_OFFSET) /* 默认 0xC0000000 (3GB) */
#define PAGE_OFFSET     ((unsigned long)__PAGE_OFFSET)

/* 仅适用于 896MB 直接线性映射区! 严禁对 vmalloc 或高端内存地址调用! */
#define __pa(x)         ((unsigned long)(x) - PAGE_OFFSET)
#define __va(x)         ((void *)((unsigned long)(x) + PAGE_OFFSET))

/* include/asm-x86/pgtable_32.h: vmalloc 非连续映射区边界 */
#define VMALLOC_OFFSET  (8 * 1024 * 1024)         /* 8MB 安全隔离带 */
#define VMALLOC_START   (((unsigned long)high_memory + \
                          2 * VMALLOC_OFFSET - 1) & ~(VMALLOC_OFFSET - 1))

#ifdef CONFIG_HIGHMEM
# define VMALLOC_END    (PKMAP_BASE - 2 * PAGE_SIZE)
#else
# define VMALLOC_END    (FIXADDR_START - 2 * PAGE_SIZE)
#endif
```

**关键符号与宏速查表**：

| 宏 / 变量名 | 默认值（32 位 3:1 划分） | 作用与工程考量 |
| --- | --- | --- |
| `PAGE_OFFSET` | `0xC0000000` (3GB) | 内核虚拟地址空间起点；所有线性映射内核地址减去它即得物理地址 |
| `high_memory` | 最高 `0xF8000000` (3GB + 896MB) | 直接线性映射区的上界；若物理 RAM 小于 896MB，则按实际 RAM 大小设置 |
| `VMALLOC_OFFSET` | `8 MiB` | 直接映射区与 `vmalloc` 区之间的空洞护栏，专门用于触发越界异常、辅助内核排错 |
| `PKMAP_BASE` | `FIXADDR_BOOT_START` 下方对齐 4MB | 持久内核映射区起点，含 `LAST_PKMAP`（1024）个槽位，供 `kmap()` 映射高端页 |
| `FIXADDR_TOP` | `0xFFFFF000` | 固定映射区顶端，通过 `__fix_to_virt(idx)` 从高地址向低地址反向递减分配槽位 |

---

## 四、本机终端小观察（Zero-Setup Hands-on Peek）

### 1. 窥探本机 CPU 的分页硬件特性与页大小

在你的 Linux 终端执行以下只读命令，查看当前系统的基础页大小与 CPU 支持的分页硬件扩展标志：

```bash
getconf PAGE_SIZE
grep -E "address sizes|pse|pae" /proc/cpuinfo | head -n 4
```

典型输出示例（以现代 64 位 x86_64 机器为例）：

```text
4096
flags           : fpu vme de pse tsc msr pae mce cx8 apic sep mtrr pge mca cmov pat pse36 ... syscall nx ... pdpe1gb ... lm ...
address sizes   : 48 bits physical, 48 bits virtual
```

我们来逐个“翻译”输出里和本课息息相关的硬件标志：
- `4096`：基础页大小 `PAGE_SIZE = 4KB`（`PAGE_SHIFT = 12`），从 80386 沿用至今的黄金标准。
- `pse`：支持 **Page Size Extension**（扩展分页，32 位非 PAE 下 4MB 大页，PAE/64 位下 2MB 大页）。
- `pae`：支持 **Physical Address Extension**（32 位下扩展 36 位物理地址，且是启用 `nx` 不可执行位的前提）。
- `pge`：支持 **Page Global Enable**（配合 `_PAGE_GLOBAL` 保护内核页表项不被 `cr3` 切换冲刷出 TLB）。
- `nx`：支持 **No-Execute**（配合 64 位页表项的最高位，防止栈溢出注入代码被当成指令执行）。
- `lm` 与 `address sizes: 48 bits virtual`：表示 CPU 运行在 64 位长模式（Long Mode），虚拟地址宽度为 48 位（256TB）。

> [!NOTE]
> 在现代 64 位 Linux（x86_64）上，内核拥有高达 **128TB** 的虚拟地址空间，足以把机器上所有的物理 RAM 一次性线性直接映射，因此 **64 位系统已经不再需要 `ZONE_HIGHMEM` 和 `kmap()`**。但 32 位时代的 3G/1G 划分、`PAGE_OFFSET` 线性映射、`vmalloc` 与 `FIXMAP` 思想完整继承到了 64 位内核中。

### 2. 纸上演算：手工拆解一个 32 位虚拟地址

假设某 32 位进程要读取线性地址 **`0x20021406`**（来自《深入理解 Linux 内核》第 2 章经典例子），在非 PAE 两级分页下，MMU 硬件是如何一步步算出来的？

先把 `0x20021406` 展开成 32 位二进制，再按 **`10 位 PGD | 10 位 PTE | 12 位 Offset`** 切三刀：

```text
十六进制 :    2    0    0    2    1    4    0    6
二进制   : 0010 0000 0000 0010 0001 0100 0000 0110
切三段   : [0010000000] [0000100001] [010000000110]
            ├─ 高10位 ─┤ ├─ 中10位 ─┤ ├── 低12位 ──┤
十六进制 :     0x080        0x021         0x406
十进制   :      128          33           1030
```

MMU 的寻址三步曲：
1. **查页全局目录（PGD）**：从 `cr3` 取出当前进程 PGD 的物理基址，定位第 **`128`** 项（`PGD[0x080]`），检查 `_PAGE_PRESENT` 为 1 后，取出其高 20 位作为二级页表的物理页框基址。
2. **查页表（PTE）**：在该二级页表中定位第 **`33`** 项（`PTE[0x021]`），检查 `_PAGE_PRESENT` 与读写/用户态权限（`_PAGE_RW` / `_PAGE_USER`）均合法后，取出其高 20 位作为目标数据页的物理页框基址（例如 `0x04567000`）。
3. **拼出最终物理地址**：把目标物理页框基址加上低 12 位页内偏移 `0x406`，得到物理地址 **`0x04567406`**，顺手把 `0x20021 -> 0x04567` 塞进 TLB 快表，下次访问同页只需 1 周期！

---

## 五、双书伴读导航（Dual-Book Reading Guide）

本课涉及 x86 底层硬件寻址机制，强烈建议采用“PLKA 抓骨架 + ULK3 补硬件细节”的双书联动读法：

- **主干必读**（《深入 Linux 内核架构》第 3 章 内存管理）：
  - **3.1 概述**：建立 3:1 地址空间划分、直接映射与高端内存、UMA/NUMA 的全局直觉。
  - **3.3 页表（3.3.1 数据结构、3.3.2 页表项的创建和操作）**：重点看图 3-7（虚拟地址分解）、表 3-2 与表 3-3（页表项操作函数），理解四级抽象如何折叠。
  - **3.4.2 特定于体系结构的设置**：精读“1. 内核在内存中的布局”与图 3-15（IA-32 内核地址空间 896MB + 128MB 划分）、表 3-6（备选划分比例）及图 3-16（`paging_init` 启动建表流程）。
- **初读可略过**：
  - 3.4.2 节中复杂的启动早期自举内存分配器交互、冷热缓存水印计算公式（留到 `03-2` 与 `03-3` 再看），以及非 3:1 的边缘配置选项。
- **底层补漏（本课重头戏）**（《深入理解 Linux 内核（第3版）》第 2 章 内存寻址）：
  - 精读 **“硬件中的分段”** 与 **“Linux 中的分段”**（重点看表 2-3 四个主要段的描述符取值，理解为什么逻辑地址等于线性地址）。
  - 精读 **“硬件中的分页”**（常规分页图 2-7、扩展分页 PSE 图 2-8、常规分页举例、物理地址扩展 PAE）。
  - 精读 **“转换后援缓冲器（TLB）”** 与 **“处理 TLB”**（理解 `cr3` 刷新、`invlpg` 与多核 Lazy TLB 模式）。

---

## 六、自测思考题（Checkpoints）

### 思考题 1
既然 Linux 已经把用户态和内核态 4 个核心段的基址都设为 `0x00000000`、限长都设为 `4GB`，那么为什么运行在用户态的程序不能直接去读写 `0xC0000000` 以上的内核内存？是谁拦住了它？

<details>
<summary>💡 点击展开参考解析</summary>

拦住用户态程序的是**分页单元的硬件保护位（`_PAGE_USER`）**与**分段单元的当前特权级（`CPL`）的联动检查**：

1. 当进程运行在用户态时，`cs` 寄存器装载的是 `__USER_CS`，其低 2 位决定的 CPU 当前特权级 **`CPL = 3`**。
2. 内核在建立 `0xC0000000` ~ `0xFFFFFFFF` 这 1GB 空间的页表项时，会把页表项里的 **`_PAGE_USER`（User/Supervisor）标志位清 0**（仅 Supervisor 即内核态可访问）。
3. 当用户程序试图读写 `0xC0000000` 以上的地址时，虽然分段单元因为限长 4GB 放行了，但分页单元检查发现 `CPL == 3` 且 `_PAGE_USER == 0`，硬件立刻拒绝访问并抛出 **14 号缺页异常（Page Fault）**，内核的异常处理程序随后会向该进程发送 `SIGSEGV`（段错误）将其击杀。

</details>

### 思考题 2
为什么不能对 `vmalloc()` 返回的内核虚拟地址调用 `__pa(addr)` 来获取对应的物理地址？

<details>
<summary>💡 点击展开参考解析</summary>

因为 `__pa(x)` 的实现仅仅是一条死板的减法宏：`((unsigned long)(x) - PAGE_OFFSET)`。

1. 这条线性平移公式**只对 896MB 直接线性映射区（`0xC0000000 ~ high_memory`）成立**，因为该区域在启动时被内核一比一按物理地址顺序连续映射到了 `0 ~ 896MB`。
2. 而 `vmalloc()` 分配的地址位于 896MB 之上的动态功能区（`VMALLOC_START ~ VMALLOC_END`），它背后对应的物理页框往往是零散分布的（甚至可能来自超过 896MB 的高端内存 `ZONE_HIGHMEM`）。
3. 对 `vmalloc` 地址做简单的减法算出的只是一个毫无意义的假物理地址；要获取 `vmalloc` 地址对应的真实物理页，必须通过 `vmalloc_to_page()` 沿着内核页表逐级查表取出 PTE 中的物理页框号。

</details>

### 思考题 3
在 32 位 Linux 上，为什么说“用户态进程感受不到 `ZONE_HIGHMEM`（高端内存）的麻烦，麻烦的只有内核自己”？

<details>
<summary>💡 点击展开参考解析</summary>

1. **用户态进程永远通过页表间接访存**：不管一个物理页帧位于 100MB 处（`ZONE_NORMAL`）还是位于 2GB 处（`ZONE_HIGHMEM`），只要内核把这个物理页框号填进该进程的 PTE 里，用户进程就能通过自己的 3GB 虚拟地址空间无缝读写它，完全不需要、也根本感知不到内核的 896MB 线性映射限制。
2. **内核的困境在于虚拟地址不够用**：内核需要经常管理所有物理页（比如把页缓存写回磁盘、拷贝数据等），在 32 位 1GB 内核空间里，前 896MB 已经被物理内存低端占满了。当内核自己必须读写位于 `ZONE_HIGHMEM` 中的某个物理页时，该页没有现成的内核虚拟地址，内核只能先借用后 128MB 里的 `PKMAP`（`kmap()`）或 `FIXMAP`（`kmap_atomic()`）临时建立一个页表映射，用完后再赶紧解除映射归还槽位——这就是高端内存给内核带来的额外开销。

</details>

---

> 📚 **课程导航**：[上一课：02-5 完全公平调度器 CFS](../ch02-process-and-sched/02-5-cfs-and-vruntime.md) | [返回总目录](../../README.md) | [下一课：03-2 物理内存组织层级](./03-2-node-zone-and-page.md)

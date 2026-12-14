> 📚 **课程导航**：[上一课：04-1 进程虚拟地址空间](./04-1-mm-struct-and-vma.md) | [返回总目录](../../README.md) | [下一课：04-3 缺页异常处理](./04-3-page-fault-handler.md)

# 04-2 内存映射 mmap、堆管理 brk 与反向映射（rmap）

> **预计阅读时间**：25 分钟 | **内核版本基准**：`Linux 2.6.24`（辅以 `Linux 2.6.11` 堆与反向映射细节）
> **核心关键词**：`do_mmap_pgoff`、`vm_operations_struct`、`sys_brk`、`address_space`、`prio_tree`、`anon_vma`、面向对象反向映射（rmap）

---

## 一、核心矛盾与设计取舍（Why Before How）

上一课我们看到，内核用红黑树与链表把进程的虚拟地址空间切分成一个个 `vm_area_struct`（VMA）。但进程启动后，这些 VMA 是怎么被动态“画”出来的？更棘手的是，当物理内存吃紧、页面回收器想把某个物理页 `struct page` 换出到磁盘时，内核又该如何反过来找出**全系统所有正在映射这一页的进程页表项（PTE）**？

这一课围绕三个环环相扣的工程矛盾展开：

### 矛盾 1：文件 I/O 的“二次拷贝” vs `mmap()` 的延迟多态映射

传统的 `read()` / `write()` 读写大文件时，数据必须先从磁盘读进内核页缓存（Page Cache），再由 CPU 拷贝到用户态缓冲区，既费内存带宽又占用双份物理页。`mmap()` 给出的解法极为干脆：**把磁盘文件直接映射成进程虚拟地址空间里的一维字节数组**。

但这里藏着两个设计取舍：
1. **绝不在 `mmap()` 时立刻读磁盘**：如果进程映射了一个 2 GiB 的视频文件却只读开头 4 KiB，立刻读盘会让系统瞬间卡死。Linux 2.6 在 `do_mmap_pgoff()` 中只做“记账”——分配一个 VMA，通过文件系统的 `file->f_op->mmap` 钩子把 `vma->vm_ops` 指向 `generic_file_vm_ops`（核心回调 `.fault = filemap_fault`），真正的数据读取被推迟到**进程首次访问触发缺页异常**时按需执行。
2. **共享还是隔离？`MAP_SHARED` vs `MAP_PRIVATE`**：
   - `MAP_SHARED`：多进程共享同一份物理页缓存，任何写入对其他进程立即可见，且内核可将其回写到后备磁盘文件（典型场景：共享内存、数据库文件）。
   - `MAP_PRIVATE`：读取时共享同一份物理页缓存，但一旦写入就触发**写时复制（COW）**，内核悄悄分配一个全新的匿名物理页并断开与原文件的写回联系，修改绝不污染磁盘原文件（典型场景：加载 `.so` 动态库的代码段与可写数据段）。

### 矛盾 2：为什么 `malloc()` 不能只用 `brk()`，也不能只用 `mmap()`？

应用程序动态申请内存通常只调用 C 库的 `malloc()`，但如果你跟踪它的底层系统调用，会发现它同时依赖 `brk()` 和匿名 `mmap()`：

- **朴素方案 A（纯 `brk()`）**：堆（Heap）是进程中一块自下而上连续扩展的匿名 VMA（由 `mm->start_brk` 到 `mm->brk` 界定）。小块内存（几十字节到几十 KiB）频繁分配释放时，glibc 通过 `sys_brk()` 一次性把堆顶向上推一大截，再在用户态内存池里切分复用，几乎零系统调用开销。但纯 `brk()` 有一个致命缺陷——**堆顶钉子户问题**：只要堆顶还有哪怕 16 字节没 `free()`，即使下方早已释放了几百 MiB 内存，堆顶也无法下移，内存永远还不了给操作系统。
- **朴素方案 B（纯 `mmap()`）**：每次 `malloc()` 都向内核申请一块独立的匿名 VMA，`free()` 时直接 `munmap()` 归还物理页与虚拟地址，绝无堆顶空洞。但若每次申请 32 字节都走 `mmap()`，内核最小分配粒度是一整页（4 KiB），不仅造成严重内部碎片，还会让进程 VMA 数量爆炸、页表频繁修改并触发昂贵的 TLB 刷新。
- **Linux + glibc 的组合取舍**：**小块走 `brk()` 池化复用，大块（默认阈值通常为 128 KiB）走匿名 `mmap()` 独立生死**。而在内核内部，Linux 2.6 进一步做减法：`do_brk()` 并非一套独立机制，它本质上就是 `do_mmap_pgoff()` 专攻匿名映射的极速精简版，缩堆时更是直接复用 `do_munmap()`。

### 矛盾 3：反向映射（rmap）——页面回收器如何从 `struct page` 反查所有 PTE？

虚拟地址到物理地址的“正向翻译”靠多级页表（MMU 硬件查表），非常快。但当系统内存紧缺、页框回收算法（PFRA）决定回收某个物理页 `struct page` 时，必须先把**所有指向该页的进程 PTE 全部清零**（或写入换出页标识符），否则那些进程就会读到被别人复用的脏数据！

- **朴素方案 A（Linux 2.4 的暴力扫描）**：遍历全系统所有进程的 `mm_struct` 和页表，逐个比对是否指向该物理页。复杂度高达 `O(进程数 * 页表项数)`，当几百个进程共享 `libc.so` 时，回收一页就能把 CPU 拖垮。
- **朴素方案 B（Linux 2.5 早期的 `pte_chain` 直接链表）**：在每个 `struct page` 上挂一条链表，直接串联每一个映射它的 PTE 指针。查找虽降到 `O(映射数)`，但每 `fork()` 一次就要为成千上万个共享页逐一分配链表节点，元数据本身就吃掉海量物理内存，拖慢 `fork()`。
- **Linux 2.6 的核心突破——基于对象的反向映射（Object-Based Reverse Mapping）**：
  内核不再维护 `page -> PTE` 的细粒度链表，而是利用 **VMA 数量远少于物理页数量** 这一事实，在中间插入“区域对象”：`struct page -> VMA 容器 -> VMA -> mm_struct -> pgd -> PTE`。
  更绝的是，Linux 2.6 利用指针 4 字节对齐、最低位（bit 0）恒为 0 的硬件特性，复用了 `page->mapping` 字段：
  - **最低位 = 0（文件映射页）**：`page->mapping` 指向 `struct address_space`，其内部的 **优先查找树（`prio_tree`）** 按文件页偏移区间索引所有映射该文件的 VMA，可在 `O(log N + k)` 时间内精准捞出覆盖 `page->index` 的全部 VMA。
  - **最低位 = 1（匿名页，`PAGE_MAPPING_ANON` 置位）**：`page->mapping - 1` 指向 `struct anon_vma`，其双向链表串联了经 `fork()` / COW 共享该匿名区域的父子进程 VMA。

---

## 二、全景可视化图解（Mermaid Visual Map）

### 图 1：基于对象的反向映射（rmap）双轨拓扑图

从单个物理页描述符 `struct page` 出发，内核通过检测 `mapping` 指针的最低位，自动分流至“文件页优先查找树”或“匿名页 `anon_vma` 链表”，最终借由 `vma->vm_mm->pgd` 精准锁定每个进程的 PTE：

```mermaid
flowchart LR
  P["struct page (目标物理页: _mapcount, index, mapping)"]
  CHK{"检查 mapping 最低位 (PAGE_MAPPING_ANON)"}

  P --> CHK

  subgraph FILE_PATH["轨道 A: 文件映射页 (bit 0 == 0)"]
    AS["struct address_space (inode->i_mapping)"]
    PT["i_mmap: struct prio_tree_root (优先查找树)"]
    VS["shared.vm_set (同区间 VMA 链表)"]
    FVMA1["VMA 1 (进程 A 映射 libc.so)"]
    FVMA2["VMA 2 (进程 B 映射 libc.so)"]
    AS --> PT
    PT --> FVMA1
    PT --> VS
    VS --> FVMA2
  end

  subgraph ANON_PATH["轨道 B: 匿名页 (bit 0 == 1)"]
    AV["struct anon_vma (lock, head)"]
    AVMA1["VMA 1 (父进程堆/匿名页, anon_vma_node)"]
    AVMA2["VMA 2 (子进程 fork 继承, anon_vma_node)"]
    AV --> AVMA1
    AVMA1 --> AVMA2
  end

  CHK -->|"bit 0 == 0"| AS
  CHK -->|"bit 0 == 1 (减去 1)"| AV

  subgraph PTE_PATH["统一落地: 定位并清理 PTE"]
    MM["vma->vm_mm (struct mm_struct)"]
    PGD["mm->pgd (页全局目录)"]
    CALC["按 vm_start + page->index 算线性地址"]
    PTE["目标 PTE (清零 / 检查 Accessed 位)"]
    MM --> PGD
    PGD --> CALC
    CALC --> PTE
  end

  FVMA1 --> MM
  FVMA2 --> MM
  AVMA1 --> MM
  AVMA2 --> MM
```

### 图 2：`mmap()` 与 `sys_brk()` 统一映射与堆伸缩执行流

可以看到，`sys_brk()` 并不是另起炉灶，缩堆直接交给 `do_munmap()`，扩堆则在完成碰撞检查后由 `do_brk()`（精简版 `do_mmap_pgoff()`）接管：

```mermaid
flowchart TD
  U1["用户态调用 mmap()"] --> S1["sys_mmap2() -> do_mmap_pgoff()"]
  S1 --> GUA["get_unmapped_area() 寻找空闲虚拟区间"]
  GUA --> FLG["calc_vm_prot_bits() / calc_vm_flag_bits() 合成 vm_flags"]
  FLG --> MR["mmap_region() 检查重叠与内存限额"]
  MR --> VMA1["分配并插入 vm_area_struct (红黑树 + 链表)"]
  VMA1 --> FOP{"是否为文件映射?"}
  FOP -->|"是"| FMAP["file->f_op->mmap() 绑定 generic_file_vm_ops"]
  FOP -->|"否 (MAP_ANONYMOUS)"| ANON["vma->vm_file = NULL (匿名 VMA)"]
  FMAP --> LOCK{"设置了 VM_LOCKED?"}
  ANON --> LOCK
  LOCK -->|"是"| MPP["make_pages_present() 立即触发缺页调入"]
  LOCK -->|"否 (默认延迟)"| RET1["返回映射起始虚拟地址"]
  MPP --> RET1

  U2["用户态 malloc() 触发 brk()"] --> S2["sys_brk(brk)"]
  S2 --> ALN["PAGE_ALIGN(brk) 与 PAGE_ALIGN(mm->brk) 页对齐"]
  ALN --> DIR{"brk 不大于 mm->brk (缩堆)?"}
  DIR -->|"是"| DMU["do_munmap(mm, newbrk, oldbrk - newbrk)"]
  DIR -->|"否 (扩堆)"| LIM["检查 RLIMIT_DATA 与 find_vma_intersection() 碰撞"]
  LIM --> DBRK["do_brk(oldbrk, newbrk - oldbrk) 扩展/新建匿名 VMA"]
  DMU --> SET["更新 mm->brk 并返回"]
  DBRK --> SET
```

---

## 三、核心数据结构与源码切片精讲（Curated Code Tour）

### 切片 1：文件映射的地址空间抽象与 `vm_ops` 多态绑定

> 源码路径：[include/linux/fs.h (Bootlin v2.6.24)](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/fs.h) 与 [mm/filemap.c (Bootlin v2.6.24)](https://elixir.bootlin.com/linux/v2.6.24/source/mm/filemap.c)

```c
/* include/linux/fs.h */
struct address_space {
	struct inode		*host;		/* 宿主 inode 或块设备 */
	struct radix_tree_root	page_tree;	/* 该文件已缓存物理页的基数树 */
	spinlock_t		i_mmap_lock;	/* 保护下方优先查找树的自旋锁 */
	struct prio_tree_root	i_mmap;		/* 私有与共享线性映射的优先查找树 */
	struct list_head	i_mmap_nonlinear; /* VM_NONLINEAR 非线性映射链表 */
	const struct address_space_operations *a_ops; /* readpage/writepage 等底层 I/O 方法 */
	...
};

/* mm/filemap.c */
struct vm_operations_struct generic_file_vm_ops = {
	.fault		= filemap_fault,
};

int generic_file_mmap(struct file * file, struct vm_area_struct * vma)
{
	struct address_space *mapping = file->f_mapping;

	if (!mapping->a_ops->readpage)
		return -ENOEXEC;
	file_accessed(file);
	vma->vm_ops = &generic_file_vm_ops;
	return 0;
}
```

**源码走读**：
1. 每个打开的 `struct file` 通过 `file->f_mapping` 指向宿主 `inode->i_mapping`（即 `struct address_space`）。这样多个进程各自打开同一个文件时，虽有不同的 `struct file`，却共享同一个 `address_space` 与同一棵 `i_mmap` 优先查找树。
2. 当 `mmap_region()` 调用特定文件系统的 `file->f_op->mmap(file, vma)` 时，绝大多数文件系统直接复用 `generic_file_mmap()`：它不读任何磁盘扇区，只做了一件最关键的事——把 `vma->vm_ops` 指向 `generic_file_vm_ops`。
3. 未来进程真正访问这块虚拟内存触发缺页异常时，内核调用 `vma->vm_ops->fault`（即 `filemap_fault()`），再经由 `address_space->a_ops->readpage` 从底层块设备把那一页读入内存。这就是**内存管理层与文件系统层的解耦多态**。

### 切片 2：`sys_brk()` 如何复用 `do_munmap()` 与 `do_brk()`

> 源码路径：[mm/mmap.c (Bootlin v2.6.24)](https://elixir.bootlin.com/linux/v2.6.24/source/mm/mmap.c)

```c
/* mm/mmap.c */
asmlinkage unsigned long sys_brk(unsigned long brk)
{
	unsigned long rlim, retval;
	unsigned long newbrk, oldbrk;
	struct mm_struct *mm = current->mm;

	down_write(&mm->mmap_sem);

	if (brk < mm->end_code)
		goto out;
	/* ... 省略 RLIMIT_DATA 资源上限检查 ... */

	newbrk = PAGE_ALIGN(brk);
	oldbrk = PAGE_ALIGN(mm->brk);
	if (oldbrk == newbrk)
		goto set_brk;

	/* 缩堆：总是允许，直接交给 do_munmap 释放多余页并清理页表与 TLB */
	if (brk <= mm->brk) {
		if (!do_munmap(mm, newbrk, oldbrk - newbrk))
			goto set_brk;
		goto out;
	}

	/* 扩堆前防碰撞：检查 [oldbrk, newbrk + PAGE_SIZE) 是否撞上已有 VMA */
	if (find_vma_intersection(mm, oldbrk, newbrk + PAGE_SIZE))
		goto out;

	/* 真正扩展匿名 VMA：do_brk 是 do_mmap_pgoff 的匿名映射精简版 */
	if (do_brk(oldbrk, newbrk - oldbrk) != oldbrk)
		goto out;

set_brk:
	mm->brk = brk;
out:
	retval = mm->brk;
	up_write(&mm->mmap_sem);
	return retval;
}
```

**源码走读**：
1. **页对齐粒度**：`newbrk = PAGE_ALIGN(brk)` 说明内核对堆的伸缩永远以 `PAGE_SIZE`（4 KiB）为单位。如果用户态仅将 `brk` 微调了几个字节、仍在同一页内（`oldbrk == newbrk`），内核甚至不碰 VMA，直接跳到 `set_brk` 更新 `mm->brk` 返回。
2. **保护间隙（Guard Page）**：`find_vma_intersection(mm, oldbrk, newbrk + PAGE_SIZE)` 刻意多检查了一页，确保扩大的堆与上方已有的 `mmap` 区域之间至少留出一个页的隔离带，避免两个完全不同性质的 VMA 粘连误合并。
3. **返回值约定**：无论成功、失败还是无变化，`sys_brk()` 总是返回当前的 `mm->brk`。C 库正是通过比对返回值与期望值是否一致来判断扩堆是否成功。

### 切片 3：反向映射（rmap）核心结构与双轨扫描

> 源码路径：[include/linux/mm_types.h (Bootlin v2.6.24)](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/mm_types.h) 与 [mm/rmap.c (Bootlin v2.6.24)](https://elixir.bootlin.com/linux/v2.6.24/source/mm/rmap.c)

```c
/* include/linux/mm_types.h (struct vm_area_struct 片段) */
	union {
		struct {
			struct list_head list;
			void *parent;	/* 与 prio_tree_node.parent 内存位置重合 */
			struct vm_area_struct *head;
		} vm_set;

		struct raw_prio_tree_node prio_tree_node;
	} shared;

	struct list_head anon_vma_node;	/* 挂入 anon_vma->head 链表 */
	struct anon_vma *anon_vma;	/* 指向所属 anon_vma 对象 */

/* mm/rmap.c */
static void __page_set_anon_rmap(struct page *page,
	struct vm_area_struct *vma, unsigned long address)
{
	struct anon_vma *anon_vma = vma->anon_vma;

	anon_vma = (void *) anon_vma + PAGE_MAPPING_ANON; /* 最低位置 1 */
	page->mapping = (struct address_space *) anon_vma;
	page->index = linear_page_index(vma, address);
}

static int page_referenced_anon(struct page *page)
{
	unsigned int mapcount;
	struct anon_vma *anon_vma;
	struct vm_area_struct *vma;
	int referenced = 0;

	anon_vma = page_lock_anon_vma(page);
	if (!anon_vma)
		return referenced;

	mapcount = page_mapcount(page);
	list_for_each_entry(vma, &anon_vma->head, anon_vma_node) {
		referenced += page_referenced_one(page, vma, &mapcount);
		if (!mapcount)	/* 已找齐所有映射该页的 PTE，立刻早停！ */
			break;
	}
	page_unlock_anon_vma(anon_vma);
	return referenced;
}
```

#### 核心字段速查表

| 结构与字段 | 所在文件 | 语义与工程巧思 |
| :--- | :--- | :--- |
| `page->_mapcount` | `include/linux/mm_types.h` | 映射该页的 PTE 计数。**初始值为 `-1`**（未映射），第 1 次映射变为 `0`，之后每多 1 个进程共享就 `+1`。`page_mapcount(page)` 返回 `_mapcount + 1`，用于 rmap 扫描的**早停条件**。 |
| `page->mapping` | `include/linux/mm_types.h` | 指针最低位（`PAGE_MAPPING_ANON = 1`）复用为类型标志：`0` 指向文件 `struct address_space`；`1` 减去 1 后指向 `struct anon_vma`；`NULL` 表示页在交换缓存或未关联。 |
| `page->index` | `include/linux/mm_types.h` | 页偏移量。文件页中表示该页在文件内的页号；匿名页中表示按 `linear_page_index()` 算出的虚拟页索引。结合 `vma->vm_start` 与 `vma->vm_pgoff`，即可反算出该页在目标进程中的精确线性地址。 |
| `vma->shared` | `include/linux/mm_types.h` | `prio_tree_node` 与 `vm_set` 的精巧 `union`：文件区间不同但重叠的 VMA 作为优先查找树节点；**区间完全相同**的 VMA（如 200 个进程映射同一份 `libc.so` 代码段）不再塞进树，而是挂在该树节点下的 `vm_set` 双向链表中，防止树退化溢出。 |
| `vma->anon_vma` / `anon_vma_node` | `include/linux/mm_types.h` | 匿名页共享链表。同一 `anon_vma` 下的 VMA 共享自旋锁 `anon_vma->lock`。对于文件页，调用 `page_referenced_file()` 或 `try_to_unmap_file()` 时则使用 `vma_prio_tree_foreach()` 在 `mapping->i_mmap` 树中检索覆盖 `pgoff` 的所有 VMA。 |

> [!TIP]
> 在实际页面回收时，`try_to_unmap()`（定义在 `mm/rmap.c`）采用与 `page_referenced()` 完全相同的双轨架构：根据 `PageAnon(page)` 分发至 `try_to_unmap_anon()` 或 `try_to_unmap_file()`，再对每个候选 VMA 调用 `try_to_unmap_one()` 定位 PTE、回写脏位（Dirty）、清零 PTE 并刷新 TLB。

---

## 四、本机终端小观察（Zero-Setup Hands-on Peek）

无需编译内核，在当前终端运行以下两条只读命令，即可亲眼看到动态链接器与 glibc 如何协同调用 `mmap()` 和 `brk()`，以及它们在进程虚拟地址空间中留下的 VMA 布局。

### 观察 1：追踪 `ls /tmp` 的 `brk`、`mmap` 与 `munmap` 系统调用

```bash
strace -e trace=brk,mmap,munmap ls /tmp > /dev/null
```

**代表性输出节选**：

```text
brk(NULL)                               = 0x564189107000
mmap(NULL, 8192, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0) = 0x7f8c6bd6c000
mmap(NULL, 2176400, PROT_READ, MAP_PRIVATE|MAP_DENYWRITE, 9, 0) = 0x7f8c6ba00000
mmap(0x7f8c6ba28000, 1585152, PROT_READ|PROT_EXEC, MAP_PRIVATE|MAP_FIXED|MAP_DENYWRITE, 9, 0x28000) = 0x7f8c6ba28000
mmap(0x7f8c6bbff000, 53248, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_FIXED|MAP_DENYWRITE, 9, 0x1ff000) = 0x7f8c6bbff000
brk(NULL)                               = 0x564189107000
brk(0x564189128000)                     = 0x564189128000
```

**逐行解读**：
- 第 1 行 `brk(NULL)`：glibc 探知当前堆顶 `mm->brk` 的初始位置 `0x564189107000`。
- 第 2 行 `MAP_PRIVATE|MAP_ANONYMOUS, -1, 0`：创建 2 页（8192 字节）匿名私有映射，不关联任何磁盘文件。
- 第 3~5 行：动态链接器将共享库（如 `libc.so`）的不同 ELF 段按权限分别映射——只读头、可执行代码段（`PROT_READ|PROT_EXEC`）与可写数据段（`PROT_READ|PROT_WRITE`），全部使用 `MAP_PRIVATE`，写数据段时自动触发 COW，代码段则被全系统进程通过 `prio_tree` 共享。
- 最后两行：`brk(0x564189128000)` 一次性把堆顶向上推进了 `0x21000`（132 KiB），作为后续小块 `malloc()` 的用户态内存池。

### 观察 2：查看当前 Shell 进程的 VMA 映射快照

```bash
pmap -x $$ | head -n 15
```

**代表性输出节选**：

```text
61141:   bash -c pmap -x $$ | head -n 15
000055979b760000    148K r--p- /usr/bin/bash
000055979b785000    832K r-xp- /usr/bin/bash
000055979b87c000     16K rw-p- /usr/bin/bash
000055979b880000     60K rw-p-   [ anon ]
00005597a04ff000    132K rw-p-   [ anon ]
00007f2e34200000    160K r--p- /usr/lib64/libc.so.6
00007f2e34228000   1548K r-xp- /usr/lib64/libc.so.6
```

权限列中的 `p` 代表 `MAP_PRIVATE`（若是共享映射则显示 `s`）。可以看到 `/usr/bin/bash` 与 `/usr/lib64/libc.so.6` 属于**文件映射 VMA**（挂在各自文件的 `address_space->i_mmap` 优先查找树上），而 `[ anon ]`（含堆区）则属于**匿名 VMA**（挂在 `anon_vma` 链表上）。

> [!NOTE]
> 在现代 64 位 Linux 上，`strace` 显示的是 `mmap` 而非 32 位 x86 上的 `mmap2`；中文 locale 环境下 `pmap` 的 `[ anon ]` 可能显示为 `[ 匿名 ]`。此外，较新的 5.x/6.x 内核已将文件反向映射的数据结构从 `prio_tree` 演进为增强区间红黑树，但其“基于对象（VMA）做双轨反向映射”的核心架构思想与 Linux 2.6 一脉相承。

---

## 五、双书伴读导航（Dual-Book Reading Guide）

- **主干必读（《深入 Linux 内核架构》第 4 章《进程虚拟内存》）**：
  - `4.4.3 优先查找树`（重点看图 4-7 与图 4-9，理解 `address_space`、`prio_tree_node` 与 `vm_set` 联合体如何兼容重叠区间与相同区间）
  - `4.6 地址空间`（理解 `vm_operations_struct` 与 `address_space_operations` 如何通过 `generic_file_vm_ops` 串联）
  - `4.7.1 创建映射` & `4.7.2 删除映射`（对照图 4-12 和图 4-13 梳理 `do_mmap_pgoff()` 与 `do_munmap()` 主流程）
  - `4.8 反向映射`（精读 `4.8.1` ~ `4.8.3`，重点掌握 `_mapcount`、`PAGE_MAPPING_ANON` 与 `page_referenced_*`）
  - `4.9 堆的管理`（对照图 4-16 理解 `sys_brk()` 对 `do_munmap()` 与 `do_brk()` 的复用）
- **初读可略过**：
  - `4.7.3 非线性映射`（`sys_remap_file_pages()` 及其 IA-64 页表项位编码细节，现代极少直接使用）
  - `4.4.3` 中优先查找树底层基数树与溢出子树的数学证明细节，以及 `do_mmap_pgoff()` 冗长的权限/overcommit 校验分支
- **底层补漏（《深入理解 Linux 内核（第3版）》）**：
  - 第 9 章《进程地址空间》→ `堆的管理`（补充了 `sys_brk()` 逐行逻辑与 `do_brk()` 等价于 `do_mmap()` 参数的清晰对照）
  - 第 17 章《回收页框》→ `反向映射`、`匿名页的反向映射`、`try_to_unmap_anon()`、`try_to_unmap_one()`、`映射页的反向映射`、`优先搜索树`（图 17-2 极直观地演示了基索引/大小索引/堆索引的剪枝查询过程）

---

## 六、自测思考题（Checkpoints）

**1. 一个进程以 `MAP_PRIVATE` 方式映射了一个磁盘文件，随后向其中某一页写入了数据并触发了写时复制（COW）。请问此时这个 VMA 位于 `address_space->i_mmap` 优先查找树中，还是 `anon_vma` 链表中，还是两者同时存在？为什么？**

<details>
<summary>💡 点击展开参考解析</summary>

**两者同时存在！**

原因在于一个 `MAP_PRIVATE` 文件映射 VMA 内部可能同时包含两种物理页：
- **未被写入过的页**：依然直接映射着原文件的页缓存物理页（文件页），当页面回收器要回收这些页缓存时，必须通过该文件的 `address_space->i_mmap` 优先查找树找到这个 VMA。
- **已被写入并触发 COW 的页**：已经脱离原文件，变成了私有的匿名物理页（`PageAnon(page)` 为真），如果该进程随后 `fork()` 了子进程，父子进程还会共享这些 COW 匿名页。因此内核必须把同一个 VMA 同时也挂入 `anon_vma` 链表，以便回收这些匿名页时能反向定位到父子进程的 PTE。

这也正是 `struct vm_area_struct` 中同时独立保留 `shared` 联合体与 `anon_vma_node` 字段，而不是把它们放进同一个 `union` 里的根本原因！

</details>

**2. 在 `page_referenced_anon()` 和 `try_to_unmap_anon()` 中，内核为何可以在遍历 `anon_vma` 链表时，一旦 `mapcount` 减到 `0` 就立刻 `break` 退出循环？这在什么场景下能省下大量开销？**

<details>
<summary>💡 点击展开参考解析</summary>

`page_mapcount(page)`（即 `page->_mapcount + 1`）精确记录了**当前全系统到底有多少个 PTE 正在映射这个物理页**。

当父进程连续 `fork()` 出大量子进程，或者某个进程用 `mprotect()` 把一块匿名区切分成多个 VMA 时，同一个 `anon_vma` 链表上可能挂着几十上百个 VMA。但其中某个具体的匿名物理页，可能早在大部分子进程中都被 COW 替换掉或被 `munmap()` 释放了，实际上只剩下 1~2 个进程还在引用它（`mapcount` 很小）。

内核每在一个 VMA 的页表中找到并处理完该页的一个 PTE，就把局部变量 `mapcount` 减 1；一旦 `mapcount == 0`，就意味着**全系统所有映射该物理页的 PTE 都已处理完毕**，链表后面剩下的几十个 VMA 里绝不可能再有它的映射，直接 `break` 就能避免大量无意义的页表锁竞争与多级页表遍历。

</details>

**3. 观察切片 2 中 `sys_brk()` 扩堆前的碰撞检查：`find_vma_intersection(mm, oldbrk, newbrk + PAGE_SIZE)`。为什么检查范围的终点不是 `newbrk`，而是刻意多加了一个 `PAGE_SIZE`？如果发生碰撞，内核会怎么做？**

<details>
<summary>💡 点击展开参考解析</summary>

1. **为什么要多加一个 `PAGE_SIZE`**：如果堆顶 `newbrk` 恰好紧贴着上方某个已存在的 `mmap` 映射的 `vm_start`，内核的 VMA 合并逻辑（`vma_merge()`）可能会误以为它们是相邻的同属性匿名区域而把两者合并，或者在进程越界访问堆尾时无法触发段错误（SIGSEGV）而静默踩坏上方的 `mmap` 数据。多检查一页相当于在堆与上方 VMA 之间强制保留至少 1 页的“隔离带”（Guard Gap）。
2. **发生碰撞时的行为**：`find_vma_intersection()` 返回非空，`sys_brk()` 直接 `goto out`，**既不覆盖已有映射，也不报错退出进程**，而是原样返回旧的 `mm->brk`。用户态的 glibc 发现 `brk()` 返回的地址小于期望值后，就知道堆已无空间继续向上延伸，通常会转而调用匿名 `mmap()` 在虚拟地址空间的其他空闲区域为应用程序分配内存。

</details>

---

> 📚 **课程导航**：[上一课：04-1 进程虚拟地址空间](./04-1-mm-struct-and-vma.md) | [返回总目录](../../README.md) | [下一课：04-3 缺页异常处理](./04-3-page-fault-handler.md)

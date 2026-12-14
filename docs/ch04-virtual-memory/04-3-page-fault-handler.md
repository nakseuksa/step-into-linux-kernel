> 📚 **课程导航**：[上一课：04-2 mmap、堆管理与反向映射](./04-2-mmap-brk-and-rmap.md) | [返回总目录](../../README.md) | [下一课：05-1 并发与自旋锁](../ch05-locking-and-ipc/05-1-concurrency-and-spinlocks.md)

# 04-3 缺页异常处理（Page Fault）全景决策树

> ⏱️ **预计阅读时间**：25 分钟 | 🐧 **内核版本基准**：`Linux 2.6.24`（辅以 `Linux 2.6.11` x86 硬件细节与零页机制对比）  
> 🔑 **核心关键词**：`#PF`、`CR2`、`do_page_fault()`、`handle_mm_fault()`、`expand_stack()`、`do_anonymous_page()`、`do_wp_page()`、`do_swap_page()`、`vmalloc_fault()`、`fixup_exception()`

---

## 一、核心矛盾与设计取舍（Why Before How）

在上一课中，我们看到 `mmap()` 和 `brk()` 都表现得极其“敷衍”——它们在进程地址空间里划出一块 `struct vm_area_struct`（VMA），却连一个物理页框都没分配；同样，`fork()` 创建子进程时，也只是把父子进程的页表项统统改成只读，绝不立刻拷贝物理内存。

如果采用教科书里最朴素的**预先分配（Eager Allocation）**方案——进程一启动、一调用 `mmap()` 或一 `fork()` 就把所有物理页框分配好、磁盘文件全部读进内存、父子内存完整拷贝——系统会立刻陷入三大灾难：

1. **物理内存被“僵尸页”瞬间耗尽**：一个程序链接了十几 MB 的 `libc.so`，实际执行路径可能只用到其中 5% 的函数；或者程序 `malloc()` 了 1 GB 数组却只写了前几百 KB。预先分配会让大量永远不会被访问的页白白霸占宝贵的 RAM。
2. **`fork()` 性能崩溃**：Unix 哲学最经典的模式是 `fork()` 紧跟 `execve()`。如果 `fork()` 时把父进程几百 MB 的物理页全拷贝一遍，下一毫秒 `execve()` 又把整个地址空间清空，所有拷贝和 CPU 缓存污染全做了无用功。
3. **动态增长难以预测**：用户态调用栈到底会用 8 KB 还是 8 MB？事先无法精准预知，给少了会溢出，给多了又浪费。

Linux 2.6 给出的架构级取舍是：**全面惰性化（Lazy Allocation）+ 硬件缺页异常统一兜底**。

内核在 `mmap()`、`brk()`、`fork()`、甚至内核态 `vmalloc()` 阶段都只开“空头支票”；真正等到 CPU 执行某条指令访问该虚拟地址、MMU 查页表发现“页不存在（`P=0`）”或“权限不足（例如向只读页写入）”时，硬件自动触发 **14 号异常 `#PF`（Page Fault）**，把出错地址存入 `CR2` 寄存器、把出错原因压入栈作为 `error_code`，然后把控制权交给内核总枢纽 `do_page_fault()`。

这引出了第二重精妙的设计矛盾：**当内核态自己在系统调用（如 `copy_from_user()`）中解引用用户态传来的指针时，如何防止恶意或野指针把整个内核搞崩溃（Kernel Oops / Panic）？**

- **朴素方案**：在每次读写用户指针前，手动加锁查询该进程的 VMA 和页表，确认合法且物理页在内存中后再访问。这不仅让热路径（Hot Path）性能暴跌，而且检查完毕到实际访问之间还存在并发竞争窗口。
- **Linux 2.6 的取舍**：**先乐观执行，事后查表修正**。内核在编译链接时，把所有合法访问用户空间的汇编指令地址及其对应的“善后恢复代码地址”收集在一张只读的**异常修正表（Exception Table）**中。正常访问零额外开销；万一用户传了野指针触发内核态 `#PF`，`do_page_fault()` 查 `fixup_exception()` 命中后，直接篡改返回指令指针 `regs->eip`，优雅地返回 `-EFAULT`，而不会引发内核 Panic。

---

## 二、全景可视化图解（Mermaid Visual Map）

### 图 1：`do_page_fault()` 全景决策树（硬件入口与权限/区域分流）

下面的流程图展示了 x86 处理器触发 14 号异常 `#PF` 后，`do_page_fault()` 如何在同一个入口内精准区分**内核 `vmalloc` 同步、原子上下文异常、用户态六大场景以及内核异常修正**。

```mermaid
flowchart TD
    HW["CPU 触发 14 号异常 #PF (CR2 存出错地址, 硬件压入 error_code)"] --> ENTRY["do_page_fault(regs, error_code)"]
    ENTRY --> KADDR{"address 落在内核空间? (不小于 TASK_SIZE)"}

    KADDR -->|"是: 内核虚拟地址"| VMCHK{"内核态且非保护错? (error_code & 0xd) == 0"}
    VMCHK -->|"是"| VMF["vmalloc_fault(address) 同步 init_mm.pgd 主页表"]
    VMF -->|"成功 (返回非负)"| RET1["返回继续执行"]
    VMF -->|"失败 (返回负值)"| BAD_NOSEM["bad_area_nosemaphore"]
    VMCHK -->|"否 (如用户态越界访问内核)"| BAD_NOSEM

    KADDR -->|"否: 用户虚拟地址"| ATOMIC{"in_atomic() || !mm ? (中断/原子区/内核线程)"}
    ATOMIC -->|"是"| BAD_NOSEM
    ATOMIC -->|"否"| LOCK["获取 mm->mmap_sem 读信号量"]
    LOCK --> FIND["vma = find_vma(mm, address)"]

    FIND --> HASVMA{"vma 存在?"}
    HASVMA -->|"否: 场景① 地址超出所有 VMA"| BAD["bad_area (释放 mmap_sem)"]
    HASVMA -->|"是"| INRANGE{"address 位于 VMA 区间内? (vm_start 至 vm_end)"}

    INRANGE -->|"否: 落在 VMA 之前的空洞"| GROW{"vma->vm_flags & VM_GROWSDOWN ?"}
    GROW -->|"否: 场景① 非法空洞访问"| BAD
    GROW -->|"是: 场景② 用户栈向下扩展"| EXPAND["expand_stack(vma, address)"]
    EXPAND -->|"失败 (超栈限制/OOM)"| BAD
    EXPAND -->|"成功"| GOOD["good_area: 校验访问权限"]

    INRANGE -->|"是: 命中 VMA"| GOOD
    GOOD --> PERM{"读/写访问是否匹配 vm_flags ?"}
    PERM -->|"否: 场景① 权限越界"| BAD
    PERM -->|"是"| HMF["handle_mm_fault(mm, vma, address, write)"]
    HMF --> STAT["更新 tsk->min_flt / maj_flt 并释放 mmap_sem"]

    BAD --> BAD_NOSEM
    BAD_NOSEM --> FROMUSER{"error_code & 4 ? (异常源自用户态?)"}
    FROMUSER -->|"是"| SEGV["发送 SIGSEGV (SEGV_MAPERR 或 SEGV_ACCERR)"]
    FROMUSER -->|"否: 异常源自内核态"| FIXUP["no_context: fixup_exception(regs)"]
    FIXUP -->|"命中异常修正表"| REDIRECT["改写 regs->eip 跳转修正代码返回 -EFAULT"]
    FIXUP -->|"未命中 (真正内核 Bug)"| OOPS["打印寄存器与页表并调用 die('Oops')"]
```

### 图 2：`handle_pte_fault()` 页表项状态分流（场景③ ~ ⑥）

一旦 `do_page_fault()` 确认地址合法且权限匹配，架构无关的 `handle_mm_fault()` 会确保各级页目录（PGD/PUD/PMD）与页表存在，然后交由 `handle_pte_fault()` 检查具体页表项 `*pte` 的状态位，分流到四大核心修复路径：

```mermaid
flowchart TD
    HMF["handle_mm_fault() 分配缺失的 PUD/PMD/PTE 页表"] --> HPF["handle_pte_fault(mm, vma, address, pte, pmd, write_access)"]
    HPF --> PRESENT{"pte_present(entry) ? (物理页是否在内存中)"}

    subgraph S1["页不在内存中 (!pte_present): 按需分配 / 调页 / 换入"]
        PRESENT -->|"否"| NONE{"pte_none(entry) ? (页表项全 0, 从未映射过)"}
        NONE -->|"是"| OPS{"vma->vm_ops 存在?"}
        OPS -->|"否: 场景③ 匿名页"| ANON["do_anonymous_page() 分配清零物理页 (2.6.11 读先映射零页)"]
        OPS -->|"是: 场景④ 文件映射"| LIN["do_linear_fault() 调用 __do_fault() 与 vma->vm_ops->fault (filemap_fault)"]

        NONE -->|"否: PTE 存有编码信息"| FILE{"pte_file(entry) ? (非线性文件映射)"}
        FILE -->|"是"| NONLIN["do_nonlinear_fault() 解码 pgoff 后调用 __do_fault()"]
        FILE -->|"否: 场景⑥ 页已换出到 Swap"| SWAP["do_swap_page() 从交换区换入物理页"]
    end

    subgraph S2["页已在内存中 (pte_present): 权限升级与写时复制"]
        PRESENT -->|"是"| WRITE{"write_access && !pte_write(entry) ?"}
        WRITE -->|"是: 场景⑤ 写时复制 COW"| COW["do_wp_page() 若共享则拷贝新页并设为可写"]
        WRITE -->|"否 (如多核并发已修复)"| DIRTY["标记 dirty/young 并刷新 TLB"]
    end
```

---

## 三、核心数据结构与源码切片精讲（Curated Code Tour）

在阅读源码之前，必须先读懂 x86 硬件压入栈中的 `error_code`（错误码）低 5 位的真实语义（注意：部分中文译本在表格排版时曾将 0/1 语义写反，以下严格依据 x86 硬件手册、`ULK3` 及 `fault_32.c` 源码实证）：

| 比特位 | 位掩码 | 置位 (`1`) 含义 | 清零 (`0`) 含义 |
| :---: | :---: | :--- | :--- |
| **Bit 0 (`P`)** | `0x01` | **保护异常**（页表项存在，但权限不足） | **页不存在**（页表项 Present 位为 0） |
| **Bit 1 (`W/R`)** | `0x02` | **写访问**触发异常 | **读访问**触发异常 |
| **Bit 2 (`U/S`)** | `0x04` | 异常发生在**用户态**（Ring 3） | 异常发生在**内核态**（Ring 0） |
| **Bit 3 (`RSVD`)** | `0x08` | 页表项中误用了**保留位** | 无保留位错误 |
| **Bit 4 (`I/D`)** | `0x10` | **取指令**（Instruction Fetch）时触发 | 数据读写时触发 |

### 切片 1：架构入口 `do_page_fault()` —— 合法性、栈扩展与权限审查

源码位置：[`arch/x86/mm/fault_32.c`](https://elixir.bootlin.com/linux/v2.6.24/source/arch/x86/mm/fault_32.c)（Linux `v2.6.24`）

```c
fastcall void __kprobes do_page_fault(struct pt_regs *regs,
                                      unsigned long error_code)
{
    struct task_struct *tsk = current;
    struct mm_struct *mm = tsk->mm;
    struct vm_area_struct *vma;
    unsigned long address;
    int write, si_code, fault;

    /* 1. 从 CR2 控制寄存器读取引发缺页的线性地址 */
    address = read_cr2();
    si_code = SEGV_MAPERR;

    /* 2. 内核地址空间缺页：尝试从 init_mm.pgd 同步 vmalloc 页表 */
    if (unlikely(address >= TASK_SIZE)) {
        /* 0xd = 0b1101：要求内核态(bit2=0)、页不存在(bit0=0)、无保留位错(bit3=0) */
        if (!(error_code & 0x0000000d) && vmalloc_fault(address) >= 0)
            return;
        goto bad_area_nosemaphore;
    }

    /* 3. 中断上下文、禁止抢占区或内核线程(mm == NULL)不允许睡眠处理缺页 */
    if (in_atomic() || !mm)
        goto bad_area_nosemaphore;

    down_read(&mm->mmap_sem);

    /* 4. 在红黑树中查找首个 vm_end > address 的 VMA */
    vma = find_vma(mm, address);
    if (!vma)
        goto bad_area;
    if (vma->vm_start <= address)
        goto good_area;

    /* 5. 地址落在 VMA 之前：仅允许带有 VM_GROWSDOWN 的用户栈向下扩展 */
    if (!(vma->vm_flags & VM_GROWSDOWN))
        goto bad_area;
    if (error_code & 4) {
        /* x86 的 push/pusha 等指令最多在 esp 下方 32 字节内压栈 */
        if (address + 32 < regs->esp)
            goto bad_area;
    }
    if (expand_stack(vma, address))
        goto bad_area;

good_area:
    /* 6. 地址合法，进一步检查读/写权限与 VMA 标志是否匹配 */
    si_code = SEGV_ACCERR;
    write = 0;
    switch (error_code & 3) {
        default:    /* 3: 写访问 + 页已存在 (例如写时复制 COW) */
        case 2:     /* 2: 写访问 + 页不存在 (按需分配写) */
            if (!(vma->vm_flags & VM_WRITE))
                goto bad_area;
            write++;
            break;
        case 1:     /* 1: 读访问 + 页已存在 (用户态越权读内核特权页) */
            goto bad_area;
        case 0:     /* 0: 读访问 + 页不存在 */
            if (!(vma->vm_flags & (VM_READ | VM_EXEC)))
                goto bad_area;
    }

survive:
    /* 7. 移交给体系结构无关的核心处理函数 */
    fault = handle_mm_fault(mm, vma, address, write);
    if (unlikely(fault & VM_FAULT_ERROR)) {
        if (fault & VM_FAULT_OOM)
            goto out_of_memory;
        else if (fault & VM_FAULT_SIGBUS)
            goto do_sigbus;
        BUG();
    }
    if (fault & VM_FAULT_MAJOR)
        tsk->maj_flt++;
    else
        tsk->min_flt++;
    up_read(&mm->mmap_sem);
    return;
}
```

**逐行精讲**：
1. **`!(error_code & 0x0000000d)` 的位运算妙用**：`0xd` 即二进制 `1101`，同时检验 Bit 0、Bit 2、Bit 3 必须全为 0。这意味着只有“**内核态**访问了**尚未同步到本地页表**的 `vmalloc` 地址”才会调用 `vmalloc_fault()` 从内核主页表 `init_mm.pgd` 复制对应页目录项。注意此时**绝不获取 `mmap_sem`**，因为缺页可能发生在持有锁或中断上下文中。
2. **`SEGV_MAPERR` vs `SEGV_ACCERR`**：细心的读者会发现 `si_code` 最初设为 `SEGV_MAPERR`（地址未映射到任何 VMA），进入 `good_area` 后才改为 `SEGV_ACCERR`（地址在 VMA 内，但权限不符，例如往只读代码段写入）。这样发给用户态的 `SIGSEGV` 信号就能精准区分“野指针”和“越权写”。
3. **栈扩展的 32 字节容错窗口**：x86 的 `pusha` 等指令会在压栈前或同时访问 `esp` 下方最多 32 字节处，因此只要 `address + 32 >= regs->esp`，内核就调用 `expand_stack()` 将栈 VMA 的 `vm_start` 向下推移（并检查 `RLIMIT_STACK` 上限）。
4. **次缺页（Minor Fault）与主缺页（Major Fault）**：`handle_mm_fault()` 返回值若含 `VM_FAULT_MAJOR`，说明本次缺页触发了阻塞磁盘 I/O（如文件调页或 Swap 换入），累加 `tsk->maj_flt`；否则说明无需磁盘 I/O（如匿名页分配、COW、或文件页已在页缓存中），累加 `tsk->min_flt`。

---

### 切片 2：架构无关总分流 `handle_pte_fault()` —— 四大物理页修复引擎

源码位置：[`mm/memory.c`](https://elixir.bootlin.com/linux/v2.6.24/source/mm/memory.c)（Linux `v2.6.24`）

```c
static inline int handle_pte_fault(struct mm_struct *mm,
        struct vm_area_struct *vma, unsigned long address,
        pte_t *pte, pmd_t *pmd, int write_access)
{
    pte_t entry;
    spinlock_t *ptl;

    entry = *pte;
    if (!pte_present(entry)) {
        /* 分支 A：页表项全 0，说明该虚拟页从未建立过映射 */
        if (pte_none(entry)) {
            if (vma->vm_ops) {
                /* 场景④：基于文件的线性映射 -> __do_fault() -> vma->vm_ops->fault */
                return do_linear_fault(mm, vma, address,
                        pte, pmd, write_access, entry);
            }
            /* 场景③：无后备文件的匿名映射（堆栈、匿名 mmap） */
            return do_anonymous_page(mm, vma, address,
                    pte, pmd, write_access);
        }
        /* 分支 B：非线性文件映射（Present=0 且 Dirty/_PAGE_FILE=1） */
        if (pte_file(entry))
            return do_nonlinear_fault(mm, vma, address,
                    pte, pmd, write_access, entry);

        /* 分支 C：场景⑥ 页表项非空但 Present=0，存的是 Swap 槽位编码 */
        return do_swap_page(mm, vma, address,
                pte, pmd, write_access, entry);
    }

    /* 分支 D：物理页已在内存中 (pte_present 为真)，获取页表自旋锁 */
    ptl = pte_lockptr(mm, pmd);
    spin_lock(ptl);
    if (unlikely(!pte_same(*pte, entry)))
        goto unlock;
    if (write_access) {
        /* 场景⑤：VMA 允许写，但硬件 PTE 为只读 -> 触发写时复制 COW */
        if (!pte_write(entry))
            return do_wp_page(mm, vma, address,
                    pte, pmd, ptl, entry);
        entry = pte_mkdirty(entry);
    }
    entry = pte_mkyoung(entry);
    /* 更新 PTE 并刷新 TLB ... */
unlock:
    pte_unmap_unlock(pte, ptl);
    return 0;
}
```

#### 六大用户态缺页场景全景对照表

| 场景编号 | 场景名称 | 触发条件与 PTE 状态 | 核心处理函数 | 关键动作与反向映射 |
| :---: | :--- | :--- | :--- | :--- |
| **①** | **非法地址 / 权限越界** | 无对应 VMA，或访问类型违反 `vma->vm_flags` | `bad_area` -> `force_sig_info_fault()` | 向用户进程发送 `SIGSEGV`（`SEGV_MAPERR` / `SEGV_ACCERR`） |
| **②** | **用户栈自动向下扩展** | 地址在栈 VMA 之前、`VM_GROWSDOWN` 置位且在 `esp - 32` 之上 | `expand_stack()` -> `handle_mm_fault()` | 下移 `vma->vm_start`，随后落入场景③按需分配匿名页 |
| **③** | **匿名页按需分配** | `!pte_present` 且 `pte_none` 且 `!vma->vm_ops` | `do_anonymous_page()` | 分配清零高端物理页（`GFP_HIGHUSER_MOVABLE`），加入 LRU 与 `page_add_new_anon_rmap()` |
| **④** | **文件映射按需调页** | `!pte_present` 且 `pte_none` 且 `vma->vm_ops != NULL` | `do_linear_fault()` -> `__do_fault()` | 调用 `vma->vm_ops->fault`（典型为 `filemap_fault`）经 `a_ops->readpage` 读入页缓存；若为私有映射写访问则额外做 COW 拷贝 |
| **⑤** | **写时复制（COW）** | `pte_present` 且 `write_access` 且 `!pte_write` | `do_wp_page()` | 若引用计数表明独占则直接改可写；若共享则 `alloc_page_vma()` + `cow_user_page()` 拷贝新页，`page_remove_rmap()` 解除旧页并绑定新页 |
| **⑥** | **交换页换入** | `!pte_present` 且 `!pte_none` 且 `!pte_file` | `do_swap_page()` | 从 PTE 解析 Swap 槽位号，查找交换缓存或从磁盘换入物理页（触发 Major Fault） |

> [!TIP]
> **双版本演进细节（`2.6.11` 零页读优化 vs `2.6.24` 直接分配）**：
> 在《深入理解 Linux 内核（第3版）》（`2.6.11`）中，`do_anonymous_page()` 对匿名页的**首次读访问**做了极致优化——并不分配物理页，而是将 PTE 指向全局只读的静态零页 `empty_zero_page`；直到进程首次**写入**时才触发场景⑤ `do_wp_page()` 真正分配新页。而在《深入 Linux 内核架构》（`2.6.24`）第 4.11.2 节中，内核开发期曾短暂移除了该全局零页映射（读访问也直接分配清零页），以消除大型 SMP 系统上共享零页引发的缓存行竞争（后续版本又以无引用计数的优化方式重新引入）。

---

### 切片 3：内核态缺页的“安全降落伞” —— `fixup_exception()`

源码位置：[`include/asm-x86/uaccess_32.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/asm-x86/uaccess_32.h) 与 [`arch/x86/mm/extable_32.c`](https://elixir.bootlin.com/linux/v2.6.24/source/arch/x86/mm/extable_32.c)（Linux `v2.6.24`）

```c
/* include/asm-x86/uaccess_32.h */
struct exception_table_entry {
    unsigned long insn;     /* 可能触发缺页的内核指令地址（如 copy_from_user 内部访存指令） */
    unsigned long fixup;    /* 发生异常后应跳转的修正代码地址（负责返回 -EFAULT） */
};

/* arch/x86/mm/extable_32.c */
int fixup_exception(struct pt_regs *regs)
{
    const struct exception_table_entry *fixup;

    /* 在内核主异常表与各已加载模块异常表中二分查找 regs->eip */
    fixup = search_exception_tables(regs->eip);
    if (fixup) {
        /* 偷天换日：篡改异常返回后的指令指针 EIP！ */
        regs->eip = fixup->fixup;
        return 1;
    }
    return 0;
}
```

当 `do_page_fault()` 走到 `no_context:`（异常源自内核态且无法通过正常缺页修复）时，执行最后一道防线：

```c
/* arch/x86/mm/fault_32.c */
no_context:
    /* 1. 检查是否是 copy_from_user / get_user 等已登记的受控访存 */
    if (fixup_exception(regs))
        return;

    /* 2. 未在异常表中登记：货真价实的内核 Bug（如空指针解引用） */
    if (address < PAGE_SIZE)
        printk(KERN_ALERT "BUG: unable to handle kernel NULL pointer dereference");
    else
        printk(KERN_ALERT "BUG: unable to handle kernel paging request");
    printk(" at virtual address %08lx\n", address);
    /* 打印 regs->eip、CR3 与页目录项，最终拉响内核警报 */
    die("Oops", regs, error_code);
    do_exit(SIGKILL);
```

**工作流拆解**：
1. 内核要求所有源自用户空间的指针参数都必须显式标注 `__user`（如 `sys_chroot(const char __user *filename)`），并强制通过 `copy_from_user()`、`copy_to_user()`、`get_user()`、`put_user()` 等函数访问。
2. 这些函数内部使用内联汇编的 `.section __ex_table` 链接指令，把访存指令地址 `insn` 和一段位于 `.fixup` 节的恢复代码地址 `fixup` 配对写入内核只读异常表（位于 `__start_exception_table` 与 `__end_exception_table` 之间）。
3. 当用户恶意传入非法地址（如 `0xdeadbeef`）给 `read()`/`write()` 系统调用时，内核态执行 `copy_from_user()` 触发 `#PF` -> `do_page_fault()` -> `find_vma()` 失败 -> `bad_area` -> 因 `!(error_code & 4)` 进入 `no_context` -> `fixup_exception()` 查表命中，把 `regs->eip` 改为 `fixup->fixup`。
4. 异常处理返回（`iret`）后，CPU 直接跳转到修正代码，把未拷贝字节数或 `-EFAULT` 返回给系统调用上层，系统安然无恙！只有当 `search_exception_tables()` 返回 `NULL` 时，内核才确认这是内核代码自身的 Bug，触发 `die("Oops")` 并杀死当前进程。

---

## 四、本机终端小观察（Zero-Setup Hands-on Peek）

本仓库配套实验 [`examples/ch04/vma_and_pagefault.c`](../../examples/ch04/vma_and_pagefault.c) 的**第 3 部分**专门用来肉眼验证**按需调页（Demand Paging）**与 **Minor Page Fault** 计数：它先调用 `mmap()` 申请 16 MiB（4096 个 4 KiB 页）匿名内存，记录 `getrusage(RUSAGE_SELF)` 中的 `ru_minflt`（直接来自内核 `tsk->min_flt`），再逐页写入 1 字节，对比两次缺页计数。

在仓库根目录执行以下命令编译并运行：

```bash
make -C examples bin/vma_and_pagefault && ./examples/bin/vma_and_pagefault
# 或者一键运行全部配套实验：
# make -C examples test
```

典型输出（聚焦第 3 部分）：

```text
=== 3. 验证按需调页 (Demand Paging / Minor Page Fault) ===
  mmap 匿名映射首地址 : 0x7f889f200000 (大小 16 MiB, 4096 页)
  仅调用 mmap() 产生缺页次数  : 0 (内核只建 VMA，几乎不分配物理页)
  逐页写入 4096 页后新增缺页 : 8 次
[PASS] VMA 布局与按需调页缺页观测验证通过！
```

> [!NOTE]
> **为什么逐页写入 4096 个 4 KiB 页，在现代 Linux 上只产生了 8 次缺页，而不是 4096 次？**
> 这正是观察跨代内核演进的绝佳窗口：在 **Linux 2.6.24** 中，普通匿名 `mmap` 只能按 4 KiB 基础页逐页分配，因此写入 16 MiB 会实打实触发约 **4096 次** `do_anonymous_page()` 次缺页；而在现代 64 位 Linux 中，默认开启了**透明大页（Transparent Huge Pages，THP）**，内核在 PMD 层级直接一次性分配 **2 MiB 大页**来满足大块匿名映射。算一笔账：`16 MiB / 2 MiB = 8` 次缺页！这恰恰印证了 `mmap()` 本身 0 缺页（完全惰性），且真正写入时才按页粒度触发 `#PF`。

你还可以用一条只读命令直接查看当前 Shell 进程累计触发的次缺页（`MINFL`）与主缺页（`MAJFL`）次数（分别对应内核中的 `tsk->min_flt` 与 `tsk->maj_flt`）：

```bash
ps -o pid,min_flt,maj_flt,comm -p $$
```

典型输出：

```text
    PID  MINFL  MAJFL COMMAND
  12480   1842      0 bash
```

---

## 五、双书伴读导航（Dual-Book Reading Guide）

- **主干必读（《深入 Linux 内核架构》）**：
  - **第 4 章 4.10 节《缺页异常的处理》**：重点精读图 4-17（缺页处理总览）、图 4-18（IA-32 `do_page_fault` 流程图）以及 `good_area` 的权限检查逻辑。
  - **第 4 章 4.11 节《用户空间缺页异常的校正》**（含 **4.11.1《按需分配/调页》**、**4.11.2《匿名页》**、**4.11.3《写时复制》**）：重点对照图 4-19（`__do_fault` 流程图）与图 4-20（`do_wp_page` 流程图），理清物理页分配后如何同时接入页表、LRU 链表与反向映射。
  - **第 4 章 4.12 节《内核缺页异常》** 与 **4.13 节《在内核和用户空间之间复制数据》**：掌握 `struct exception_table_entry`、`fixup_exception()` 与 `__user` 标注机制。
- **初读可略过**：
  - **4.11.4 节《获取非线性映射》**：`remap_file_pages()` 属于小众历史特性，初读只需知道 `pte_file()` 分支存在即可。
  - **`do_swap_page()` 内部细节**：涉及交换缓存（Swap Cache）与块设备 I/O，留到后续页回收与交换章节再深挖。
- **底层补漏（《深入理解 Linux 内核（第3版）》）**：
  - **第 9 章《缺页异常处理程序》** 至 **《处理非连续内存区访问》**：强烈建议重点对照**图 9-5（完整缺页处理程序流程图）**，并补读《处理地址空间以外的错误地址》（理解 `down_read_trylock` 防死锁技巧与栈 32 字节 `regs->esp` 容错）、《请求调页》（`2.6.11` 的 `empty_zero_page` 零页读优化）以及《处理非连续内存区访问》（`vmalloc_fault` 逐级拷贝 `init_mm.pgd` 页表项的具体汇编/C 细节）。

---

## 六、自测思考题（Checkpoints）

### 思考题 1
在 `do_page_fault()` 处理 `address >= TASK_SIZE` 的 `vmalloc_fault()` 分支时，源码注释严厉警告“**绝不能获取 `mm->mmap_sem` 信号量**”。这是为什么？如果强行加锁会导致什么后果？

<details>
<summary>💡 点击展开参考解析</summary>

原因有二：
1. **`vmalloc` 缺页可能发生在任何不可睡眠的上下文中**：例如硬件中断处理程序、软中断、或者内核正持有自旋锁的临界区里，访问了一块刚刚通过 `vmalloc()` 分配的内核内存。而 `down_read(&mm->mmap_sem)` 是可能引起进程睡眠的信号量操作，在原子上下文中睡眠会直接导致内核崩溃或死锁。
2. **可能发生自死锁**：即便在进程上下文中，当前进程本身可能正持有 `mm->mmap_sem` 的**写锁**（例如正在执行 `mmap()` 或 `munmap()` 修改 VMA），此时如果内核代码访问了 `vmalloc` 区域触发缺页，再尝试去获取同一个 `mmap_sem` 的读锁就会立刻死锁。况且 `vmalloc` 区域根本不由进程的 VMA 管理，只需要无锁地从内核主页表 `init_mm.pgd` 复制对应页目录项到当前页表即可。

</details>

### 思考题 2
父进程 `fork()` 出子进程后，二者通过写时复制（COW）共享同一张只读匿名物理页。如果父进程很快退出了，随后子进程向该页写入数据触发了 `#PF` 并进入 `do_wp_page()`。请问内核此时还会为子进程分配一个新物理页并执行拷贝吗？为什么？

<details>
<summary>💡 点击展开参考解析</summary>

**不会分配新页，也不会拷贝！**
进入 `do_wp_page()` 后，内核会先通过 `vm_normal_page()` 找到该物理页对应的 `struct page`，并检查它的引用计数（`page_count(old_page)` / `_count`）以及映射计数。由于父进程已经退出并释放了对该页的映射，此时子进程是该物理页的**唯一拥有者**。内核识别出该页不再被共享后，会走快速路径（Reuse）：直接把该页的 PTE 标记为可写、脏（Dirty）且已访问（Young），刷新 TLB 后直接返回，完全省去了页帧分配和 4 KiB 内存拷贝的开销。

</details>

### 思考题 3
假设用户进程调用 `read(fd, buf, 4096)`，其中 `buf` 是刚刚通过 `mmap()` 申请、**尚未写入过（还没有物理页）但完全合法**的用户态缓冲区。当内核态执行 `copy_to_user(buf, ...)` 时也会触发 `#PF`，请问这次缺页会走到 `fixup_exception()` 返回 `-EFAULT` 吗？如果不会，它会走哪条路径？

<details>
<summary>💡 点击展开参考解析</summary>

**不会走到 `fixup_exception()`，而是会走正常的按需分配路径并圆满成功！**
剖析 `do_page_fault()` 的执行流程：
1. `buf` 属于用户地址空间（`address < TASK_SIZE`），且 `read()` 处于可睡眠的系统调用进程上下文（`!in_atomic() && mm != NULL`）。
2. 虽然异常源自内核态（`error_code & 4 == 0`），但 `do_page_fault()` **并不会因为来自内核态就直接报错**，而是照常调用 `find_vma(mm, address)`。
3. 查到 `buf` 落在合法的可写 VMA 内后，流程顺利进入 `good_area` -> `handle_mm_fault()` -> `do_anonymous_page()`，为 `buf` 分配清零物理页并建立页表映射，然后返回。
4. CPU 重新执行刚才出错的 `copy_to_user()` 写入指令，此次页表已就绪，数据成功写入 `buf`。
只有在 `find_vma()` 找不到对应 VMA、或权限检查失败跳到 `bad_area` 时，内核态缺页才会进入 `no_context:` 并调用 `fixup_exception()` 返回 `-EFAULT`。

</details>

---

> 📚 **课程导航**：[上一课：04-2 mmap、堆管理与反向映射](./04-2-mmap-brk-and-rmap.md) | [返回总目录](../../README.md) | [下一课：05-1 并发与自旋锁](../ch05-locking-and-ipc/05-1-concurrency-and-spinlocks.md)

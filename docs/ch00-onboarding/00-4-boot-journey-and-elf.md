> 📚 **课程导航**：[上一课：00-3 GNU C 扩展与面向对象](./00-3-gnu-c-and-oop-in-c.md) | [返回总目录](../../README.md) | [下一课：01-1 Linux 内核全局地图](../ch01-overview/01-1-kernel-panorama.md)

# 00-4 从按下电源到 init 进程：系统启动与 ELF 二进制格式速览

> ⏱️ **预计阅读时间**：20~25 分钟
> 🐧 **内核版本基准**：`Linux 2.6.24`（x86 硬件引导细节补充 `Linux 2.6.11`）
> 🏷️ **核心关键词**：实模式与保护模式、`setup`、`startup_32`、`start_kernel()`、`rest_init()`、`initcall`、ELF 双视图（Section vs Segment）

---

## 一、核心矛盾与设计取舍（Why Before How）

在正式踏入进程调度、内存管理、文件系统等子系统之前，新手脑中往往悬着两个“元问题”：**内核自己是怎么跑起来的？** 以及 **磁盘上的二进制文件（无论是用户程序、内核模块 `.ko` 还是内核映像 `vmlinux`）是如何被装载进内存的？**

### 矛盾一：上电那一刻的“鸡生蛋”困境

假设你用最朴素的想法来设计操作系统启动：“按下电源后，CPU 直接从硬盘读取内核的 C 语言入口函数 `start_kernel()` 并开始执行。”这个想法在硬件现实面前会瞬间撞墙：

1. **内存是随机乱码，CPU 退化成了 1978 年的 8086**：刚加电时 RAM 里没有任何有效代码，x86 CPU 会进入 **16 位实模式（Real Mode）**——没有内存保护、没有虚拟内存分页、寻址空间上限只有区区 1 MiB（物理地址计算公式为 `段寄存器 * 16 + 偏移量`）。
2. **硬盘驱动还不存在**：内核自己躺在硬盘里，想把内核读进内存就需要读磁盘的能力，但内核的磁盘驱动还在内核文件里。
3. **C 语言运行环境是空的**：C 函数调用依赖栈（Stack），全局变量依赖清零的 `.bss` 段，动态内存依赖页表与分配器——上电时这些通通不存在。

**Linux 2.6 的设计取舍：三段式接力引导（Bootstrap）**。内核绝不试图一步登天，而是把启动拆解为职责边界极其清晰的三个阶段，每一阶段只为下一阶段铺好最小可用的垫脚石：

- **第一阶段（固件与引导器，16 位实模式）**：CPU 复位后固定执行主板 ROM 中的 **BIOS**（上电自检 POST、探测硬件、读取引导扇区到 `0x00007c00`）；再由 **Bootloader**（如 GRUB 或 LILO）借助 BIOS 磁盘中断，把压缩内核映像搬进物理内存，并把接力棒交给内核自带的 `setup`。
- **第二阶段（体系结构汇编层，16 位实模式 → 32 位保护模式 → 分页模式）**：内核先在 `setup` 中最后一次向 BIOS 讨要硬件账单（例如 `e820` 物理内存布局表），随后打开 A20 地址线、建立临时 GDT/IDT、置位 `cr0` 的 `PE` 位切入 32 位保护模式；接着通过第一个 `startup_32` 完成**内核自解压**（写入物理地址 `0x00100000`），再跳入第二个 `startup_32` 建立临时内核页表 `swapper_pg_dir`、置位 `cr0` 的 `PG` 位开启分页、初始化 0 号进程内核栈与 `.bss` 清零。至此，C 语言的舞台终于搭完，BIOS 被彻底抛弃。
- **第三阶段（平台无关 C 语言层，`start_kernel()` → `rest_init()`）**：按严格的依赖拓扑，依次点亮中断、内存分配器、调度器、定时器、VFS；最后由一直运行在 0 号上下文中的主线孵化出 **1 号进程（`init`）** 与 **2 号进程（`kthreadd`）**，自己退化为 **0 号进程（`idle`）**。

### 矛盾二：二进制文件的“链接视角”与“装载视角”分裂

再看第二个问题：磁盘上的程序文件为什么不能只存一坨纯机器码？因为有两个角色需要读取同一个文件，而它们的诉求截然相反：

- **编译器与链接器（Linking View）** 关心**逻辑分类**：代码（`.text`）、只读常量（`.rodata`）、已初始化数据（`.data`）、未初始化数据（`.bss`）、符号表（`.symtab`）、重定位表（`.rel.*`），以及内核特有的 `.init.text` 与 `.initcall*.init`。越细碎，链接器越好拼接和修补地址。
- **操作系统加载器（Execution View）** 关心**页级权限映射**：内核在把程序映射到进程虚拟地址空间时，以 4 KiB 内存页为粒度设置权限（`R E` 只读可执行，或 `RW` 可读写）。如果把 20 多个细碎的节逐个按页对齐映射，会白白浪费大量内存页和页表项。

**Linux 的设计取舍：ELF（Executable and Linkable Format）双视图架构**。同一个 ELF 文件同时提供两张索引表——给链接器看的**节头表（Section Header Table）**和给内核加载器看的**程序头表（Program Header Table）**。加载时，内核把权限相同的多个 Section 打包合并成一个粗粒度的 **Segment（`PT_LOAD` 段）**，一次性映射到虚拟内存；而编译链接阶段（以及内核动态加载 `.ko` 模块时）则直接按 Section 精细处理。

---

## 二、全景可视化图解（Mermaid Visual Map）

### 图 1：x86 系统启动全链路（从上电复位到 0/1/2 号进程就位）

```mermaid
flowchart TD
    subgraph S1["阶段一：16 位实模式（固件与引导器）"]
        A["CPU 上电 RESET (CS:EIP 指向 0xFFFFFFF0)"] --> B["BIOS 执行 POST 自检并加载引导扇区至 0x00007c00"]
        B --> C["Bootloader (GRUB / LILO) 将内核映像载入 RAM"]
    end

    subgraph S2["阶段二：体系结构汇编（保护模式 + 自解压 + 分页）"]
        C --> D["arch/x86/boot/header.S: setup (探测内存/A20/临时GDT/置位 cr0.PE)"]
        D --> E["boot/compressed/head_32.S: startup_32 (调用 decompress_kernel 解压至 0x100000)"]
        E --> F["arch/x86/kernel/head_32.S: startup_32 (建 swapper_pg_dir/置位 cr0.PG/清零 .bss)"]
    end

    subgraph S3["阶段三：平台无关 C 世界 (init/main.c)"]
        F --> G["start_kernel(): setup_arch + bootmem + trap_init + sched_init"]
        G --> H["local_irq_enable() -> console_init() -> mem_init() + kmem_cache_init()"]
        H --> I["calibrate_delay() -> vfs_caches_init() -> check_bugs() -> rest_init()"]
    end

    subgraph S4["阶段四：多任务分叉 (0 / 1 / 2 号进程)"]
        I --> J["PID 0: swapper / idle (调用 cpu_idle 省电空转)"]
        I --> K["PID 1: kernel_init (SMP -> do_initcalls -> free_initmem -> /sbin/init)"]
        I --> L["PID 2: kthreadd (负责按需孵化后续内核线程)"]
    end
```

### 图 2：ELF 双视图拓扑（Section 链接视图 vs Segment 执行视图）

```mermaid
flowchart LR
    subgraph L1["链接视图 (Linking View: 编译器/链接器/内核模块 .ko)"]
        EH1["ELF Header (e_shoff / e_shnum)"] --> SHT["Section Header Table (节头表)"]
        SHT --> SEC1[".text (机器指令)"]
        SHT --> SEC2[".rodata (只读常量)"]
        SHT --> SEC3[".data (已初始化全局变量)"]
        SHT --> SEC4[".bss (未初始化数据: 磁盘占 0 字节)"]
        SHT --> SEC5[".symtab / .strtab (符号与字符串表)"]
    end

    subgraph L2["执行视图 (Execution View: 内核 execve 装载可执行文件)"]
        EH2["ELF Header (e_phoff / e_phnum / e_entry)"] --> PHT["Program Header Table (程序头表)"]
        PHT --> SEG1["Segment 1: PT_LOAD (权限 R E, 页对齐)"]
        PHT --> SEG2["Segment 2: PT_LOAD (权限 RW, p_memsz > p_filesz)"]
        PHT --> SEG3["Segment 3: PT_INTERP (/lib/ld-linux.so.2)"]
    end

    SEC1 -->|"按权限打包合并"| SEG1
    SEC2 -->|"按权限打包合并"| SEG1
    SEC3 -->|"按权限打包合并"| SEG2
    SEC4 -->|"零页扩展至 p_memsz"| SEG2
```

---

## 三、核心数据结构与源码切片精讲（Curated Code Tour）

### 切片 1：`start_kernel()` 与 `rest_init()` 的依赖初始化序列

> 🔗 **Linux 2.6.24 源码路径**：[`init/main.c`](https://elixir.bootlin.com/linux/v2.6.24/source/init/main.c)

```c
asmlinkage void __init start_kernel(void)
{
    char * command_line;
    extern struct kernel_param __start___param[], __stop___param[];

    smp_setup_processor_id();
    lock_kernel();                 /* 获取大内核锁 BKL，保护早期初始化 */
    boot_cpu_init();
    page_address_init();           /* 建立持久内核映射 PKMap 散列表 */
    printk(KERN_NOTICE "%s", linux_banner); /* 此时输出先暂存在环形缓冲区 */
    setup_arch(&command_line);     /* 体系结构高层设置：解析 e820、建立 bootmem 与页表 */
    build_all_zonelists();         /* 构建内存管理区（DMA/NORMAL/HIGHMEM）备用列表 */
    page_alloc_init();
    parse_early_param();
    parse_args("Booting kernel", static_command_line, __start___param,
               __stop___param - __start___param, &unknown_bootoption);

    trap_init();                   /* 注册 CPU 异常（缺页/除零）与 0x80 系统调用门 */
    rcu_init();
    init_IRQ();                    /* 初始化外部硬件中断描述符与中断控制器 */
    pidhash_init();                /* 初始化 PID 散列表 */
    sched_init();                  /* 初始化核心调度器数据结构与每 CPU 运行队列 */
    init_timers();
    hrtimers_init();
    softirq_init();                /* 注册软中断与 tasklet 处理队列 */
    timekeeping_init();
    time_init();                   /* 读取硬件时钟，建立系统时间基准 */

    early_boot_irqs_on();
    local_irq_enable();            /* 正式打开本地 CPU 中断！ */
    console_init();                /* 初始化控制台，刷出此前缓冲的 linux_banner */

    mem_init();                    /* 停用 bootmem，将空闲页移交给伙伴系统 */
    kmem_cache_init();             /* 初始化 slab 分配器，此后 kmalloc() 才可用 */
    calibrate_delay();             /* 依赖时钟中断计算 loops_per_jiffy (BogoMIPS) */
    pidmap_init();
    pgtable_cache_init();
    fork_init(num_physpages);      /* 创建 task_struct 的 slab 缓存 */
    proc_caches_init();            /* 创建 mm_struct / files_struct 等 slab 缓存 */
    vfs_caches_init(num_physpages);/* 初始化 VFS 的 dentry/inode 缓存 */
    radix_tree_init();
    signals_init();
    page_writeback_init();
    check_bugs();                  /* 检测 CPU 硬件缺陷并执行指令热替换 */

    rest_init();                   /* 启动 1 号、2 号线程，自身退化为 0 号 idle */
}

static void noinline __init_refok rest_init(void)
{
    int pid;

    kernel_thread(kernel_init, NULL, CLONE_FS | CLONE_SIGHAND); /* 孵化 PID 1 */
    pid = kernel_thread(kthreadd, NULL, CLONE_FS | CLONE_FILES);/* 孵化 PID 2 */
    kthreadd_task = find_task_by_pid(pid);
    unlock_kernel();               /* 释放大内核锁，多任务世界正式运转 */

    preempt_enable_no_resched();
    schedule();                    /* 主动让出 CPU，把舞台交给 kernel_init 等线程 */
    cpu_idle();                    /* 永不返回：0 号进程进入空闲省电循环 */
}
```

| 初始化阶段 | 核心函数 | 为什么必须排在这个位置（依赖关系） |
| :--- | :--- | :--- |
| **早期内存** | `setup_arch()` → `build_all_zonelists()` | 伙伴系统和 slab 尚未建立，先由极简的 `bootmem` 位图分配器顶上，满足后续散列表和队列的内存申请 |
| **中断与调度** | `trap_init()` → `init_IRQ()` → `sched_init()` | 必须先填好中断向量表（IDT）和运行队列，才能调用 `local_irq_enable()` 开中断，否则一开中断就会触发未注册异常导致崩溃 |
| **正式内存接管** | `mem_init()` → `kmem_cache_init()` | 停用临时 `bootmem`，把全部物理页移交给伙伴系统，再建立 slab 缓存；在此之后 `fork_init()` 和 `vfs_caches_init()` 才能申请对象缓存 |
| **时钟标定** | `calibrate_delay()` | 它内部用 `while (ticks == jiffies)` 等待时钟中断递增 `jiffies`，因此**绝对不能**放在 `local_irq_enable()` 和 `time_init()` 之前 |
| **进程分叉** | `rest_init()` | `kernel_init`（PID 1）负责唤醒 SMP 其余核心、执行驱动初始化，最终通过 `kernel_execve("/sbin/init", ...)` 变身用户态 1 号进程；`kthreadd`（PID 2）成为所有内核线程的父进程 |

### 切片 2：`initcall` 分级初始化与 `__init` 内存回收——ELF Section 的精妙实战

> 🔗 **Linux 2.6.24 源码路径**：[`include/linux/init.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/init.h) 与 [`init/main.c`](https://elixir.bootlin.com/linux/v2.6.24/source/init/main.c)

上千个驱动和子系统都需要在启动时初始化，而且存在先后依赖（例如必须先初始化 PCI 总线，再初始化挂在 PCI 上的网卡驱动）。如果把所有初始化函数全硬编码进 `start_kernel()`，代码耦合会彻底失控。Linux 2.6 结合了上一课讲的 **GNU C `section` 属性**与本课的 **ELF 节机制**，给出了一个优雅的解耦方案：

```c
/* include/linux/init.h */
typedef int (*initcall_t)(void);

#define __init          __attribute__ ((__section__ (".init.text"))) __cold
#define __initdata      __attribute__ ((__section__ (".init.data")))

#define __define_initcall(level, fn, id) \
    static initcall_t __initcall_##fn##id __attribute_used__ \
    __attribute__((__section__(".initcall" level ".init"))) = fn

#define pure_initcall(fn)       __define_initcall("0", fn, 0)
#define core_initcall(fn)       __define_initcall("1", fn, 1)
#define postcore_initcall(fn)   __define_initcall("2", fn, 2)
#define arch_initcall(fn)       __define_initcall("3", fn, 3)
#define subsys_initcall(fn)     __define_initcall("4", fn, 4)
#define fs_initcall(fn)         __define_initcall("5", fn, 5)
#define rootfs_initcall(fn)     __define_initcall("rootfs", fn, rootfs)
#define device_initcall(fn)     __define_initcall("6", fn, 6)
#define late_initcall(fn)       __define_initcall("7", fn, 7)

/* init/main.c：由 PID 1 (kernel_init -> do_basic_setup) 调用 */
static void __init do_initcalls(void)
{
    initcall_t *call;

    for (call = __initcall_start; call < __initcall_end; call++) {
        (*call)();    /* 链接脚本已将 0~7 级节按序拼接，顺序遍历即可 */
    }
    flush_scheduled_work();
}
```

**一步步看懂这个“零耦合”魔法**：
1. 各个驱动文件只需在自己末尾写一句 `device_initcall(my_drv_init)`，编译器就会把函数指针 `my_drv_init` 放进名为 `.initcall6.init` 的专属 ELF 节中。
2. 链接内核时，链接脚本 `vmlinux.lds.S` 会按照 `0 → 1 → 2 → 3 → 4 → 5 → rootfs → 6 → 7` 的严格顺序把这些节拼在一起，并用 `__initcall_start` 和 `__initcall_end` 两个符号圈出边界。
3. PID 1 执行 `do_initcalls()` 时，只需一个 `for` 循环就能按优先级自动唤醒所有已编译进内核的子系统与驱动，完全无需硬编码函数名。
4. 更妙的是，所有标了 `__init` 的函数和 `__initdata` 的数据都被集中打包在 `.init.text` 和 `.init.data` 节（边界为 `__init_begin` 到 `__init_end`）。当 PID 1 即将执行 `/sbin/init` 前，会调用 `free_initmem()` 将这片只用一次的内存页全部清零并归还给伙伴系统——启动日志中经典的 `Freeing unused kernel memory: xxxk freed` 正源于此！

### 切片 3：ELF 核心头部数据结构（`Ehdr`、`Phdr`、`Shdr`）

> 🔗 **Linux 2.6.24 源码路径**：[`include/linux/elf.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/elf.h)

```c
/* 1. ELF 文件头：位于文件偏移 0，指向程序头表与节头表 */
typedef struct elf32_hdr {
    unsigned char e_ident[EI_NIDENT]; /* 16 字节魔数：0x7f 'E' 'L' 'F' + 32/64位 + 字节序 */
    Elf32_Half    e_type;             /* ET_REL(目标/模块), ET_EXEC(可执行), ET_DYN(动态库) */
    Elf32_Half    e_machine;          /* 目标架构，如 EM_386 / EM_X86_64 */
    Elf32_Word    e_version;
    Elf32_Addr    e_entry;            /* 程序入口点虚拟地址（execve 最终跳转处） */
    Elf32_Off     e_phoff;            /* Program Header Table 在文件中的字节偏移 */
    Elf32_Off     e_shoff;            /* Section Header Table 在文件中的字节偏移 */
    Elf32_Word    e_flags;
    Elf32_Half    e_ehsize;
    Elf32_Half    e_phentsize;        /* 单个程序头表项大小 */
    Elf32_Half    e_phnum;            /* 程序头表项数量（.o/.ko 文件通常为 0） */
    Elf32_Half    e_shentsize;        /* 单个节头表项大小 */
    Elf32_Half    e_shnum;            /* 节头表项数量 */
    Elf32_Half    e_shstrndx;         /* 节名字符串表 (.shstrtab) 的索引 */
} Elf32_Ehdr;

/* 2. 程序头表项（Segment，执行视图）：指导内核如何 mmap 进虚拟内存 */
typedef struct elf32_phdr {
    Elf32_Word    p_type;             /* PT_LOAD(需装载), PT_INTERP(动态链接器), PT_DYNAMIC */
    Elf32_Off     p_offset;           /* 该段在文件中的起始偏移 */
    Elf32_Addr    p_vaddr;            /* 映射到进程虚拟地址空间的起始地址 */
    Elf32_Addr    p_paddr;            /* 物理地址（带 MMU 的 Linux 系统通常忽略） */
    Elf32_Word    p_filesz;           /* 该段在磁盘文件中占用的字节数 */
    Elf32_Word    p_memsz;            /* 该段在虚拟内存中占用的字节数（>= p_filesz） */
    Elf32_Word    p_flags;            /* 访问权限：PF_R(读) | PF_W(写) | PF_X(执行) */
    Elf32_Word    p_align;            /* 对齐粒度（通常为 0x1000 即 4 KiB 页对齐） */
} Elf32_Phdr;

/* 3. 节头表项（Section，链接视图）：指导链接器与内核模块加载器 */
typedef struct elf32_shdr {
    Elf32_Word    sh_name;            /* 节名在 .shstrtab 字符串表中的字节索引 */
    Elf32_Word    sh_type;            /* SHT_PROGBITS, SHT_SYMTAB, SHT_NOBITS(.bss) 等 */
    Elf32_Word    sh_flags;           /* SHF_ALLOC(需占内存), SHF_WRITE, SHF_EXECINSTR */
    Elf32_Addr    sh_addr;            /* 映射后的虚拟地址（未链接的 .o 中为 0） */
    Elf32_Off     sh_offset;          /* 该节在文件中的字节偏移 */
    Elf32_Word    sh_size;            /* 该节的字节长度 */
    Elf32_Word    sh_link;            /* 关联的其他节索引（如符号表指向其字符串表） */
    Elf32_Word    sh_info;
    Elf32_Word    sh_addralign;
    Elf32_Word    sh_entsize;         /* 若节内是定长表（如符号表），表示单表项大小 */
} Elf32_Shdr;
```

| 关键字段对比 | 所属结构 | 工程含义与面试/读码高频考点 |
| :--- | :--- | :--- |
| `e_type` | `Elf32_Ehdr` | 可执行程序为 `ET_EXEC`（或现代 PIE 的 `ET_DYN`），而编译中间产物 `.o` 与 **Linux 内核模块 `.ko`** 都是 `ET_REL`（可重定位文件） |
| `p_filesz` vs `p_memsz` | `Elf32_Phdr` | 当数据段包含 `.bss`（未初始化全局变量）时，`.bss` 类型为 `SHT_NOBITS`，**不占磁盘空间**，因此 `p_memsz > p_filesz`，内核加载时自动将多出的部分清零 |
| `e_phnum` vs `e_shnum` | `Elf32_Ehdr` | 内核执行用户程序（`execve`）主要看 `Program Header`（`e_phnum > 0`）；而 `insmod` 加载 `.ko` 内核模块时没有程序头表（`e_phnum == 0`），完全依赖 `Section Header` 完成符号解析与重定位 |

---

## 四、本机终端小观察（Zero-Setup Hands-on Peek）

### 观察 1：在真实机器上回溯内核启动时间线

在你的 Linux 终端执行以下命令，查看内核从 `start_kernel()` 开始打出的前 30 行启动日志（若当前用户无权直接读 `dmesg`，可改用 `journalctl -k` 或加 `sudo`）：

```bash
dmesg | head -n 30
# 若提示 Operation not permitted，可尝试：
# journalctl -k --no-pager | head -n 30
```

**代表性输出片段（节选关键里程碑）**：

```text
[    0.000000] Linux version 6.x.x ...                  # 对应 start_kernel() 最早输出的 linux_banner
[    0.000000] BIOS-provided physical RAM map:          # 对应 setup 阶段向固件获取的 e820 物理内存布局
[    0.000000] BIOS-e820: [mem 0x0000000000000000-0x000000000009fbff] usable
...
[    0.004000] Calibrating delay loop (skipped)...      # 对应 calibrate_delay() 标定延迟循环
[    0.012000] pid_max: default: 32768 minimum: 301     # 对应 pidmap_init() / fork_init()
...
[    0.850000] Freeing unused kernel memory: 2456K      # 对应 PID 1 调用 free_initmem() 回收 __init 节！
[    0.852000] Run /sbin/init as init process           # 对应 init_post() -> kernel_execve("/sbin/init")
```

### 观察 2：解剖 `/bin/ls` 的 ELF 双视图

用 `readelf` 查看系统中真实的 `/bin/ls` 的文件头、程序头表，以及底部的“节到段映射（Section to Segment mapping）”：

```bash
readelf -h -l /bin/ls
```

**代表性输出（节选核心部分）**：

```text
ELF Header:
  Magic:   7f 45 4c 46 02 01 01 00 00 00 00 00 00 00 00 00
  Class:                             ELF64
  Type:                              DYN (Position-Independent Executable file)
  Entry point address:               0x8420
  Start of program headers:          64 (bytes into file)
  Start of section headers:          156560 (bytes into file)
  Number of program headers:         14
  Number of section headers:         31

Program Headers:
  Type           Offset             VirtAddr           PhysAddr
                 FileSiz            MemSiz              Flags  Align
  INTERP         0x0000000000000374 0x0000000000000374 0x0000000000000374
                 0x000000000000001c 0x000000000000001c  R      0x1
      [Requesting program interpreter: /lib64/ld-linux-x86-64.so.2]
  LOAD           0x0000000000005000 0x0000000000005000 0x0000000000005000
                 0x0000000000017fb1 0x0000000000017fb1  R E    0x1000
  LOAD           0x0000000000024cd0 0x0000000000025cd0 0x0000000000025cd0
                 0x0000000000001590 0x00000000000028c0  RW     0x1000

 Section to Segment mapping:
  Segment Sections...
   03     .init .plt .plt.got .plt.sec .text .fini
   05     .init_array .fini_array .data.rel.ro .dynamic .got .data .bss
```

请重点盯住最后一个 `RW` 权限的 `LOAD` 段（编号 05）：它的 `FileSiz` 是 `0x1590`，而 `MemSiz` 是 `0x28c0`，凭空多出了 `0x1330` 字节——这正是紧跟在 `.data` 后面、在磁盘上占 0 字节的 `.bss` 节！

> [!NOTE]
> **现代 64 位 Linux 与 2.6 IA-32 教材的微小差异**：你在本机上会发现 `/bin/ls` 的 `Type` 是 `DYN (Position-Independent Executable)` 而非教材中的 `EXEC`，且 `LOAD` 段从 2 个细分为 4 个（将只读 `.rodata` 与可执行 `.text` 进一步隔离以增强安全，支持 ASLR 地址随机化）；同时现代 PC 多采用 UEFI 固件替代传统 16 位 BIOS。但**“固件 → Bootloader → 内核自解压与分页 → `start_kernel()` → 0/1/2 号进程”的主干逻辑**以及 **ELF 双视图本质**在近二十年来从未改变。

---

## 五、双书伴读导航（Dual-Book Reading Guide）

- **主干必读（《深入 Linux 内核架构》）**：
  - **附录 D 系统启动**：精读 **D.1 IA-32 系统上与体系结构相关的设置** 与 **D.2 高层初始化 → D.2.1 子系统初始化**。重点对照 **图 D-1（`start_kernel` 流程图）**、**图 D-3（`init` 流程图）**，以及 `initcall` 机制与 `free_initmem` 的实现。
  - **附录 E ELF 二进制格式**：精读 **E.1 布局和结构**（E.1.1 ELF 头、E.1.2 程序头表、E.1.3 节、E.1.4 符号表）与 **E.2 内核中的数据结构**（E.2.1~E.2.2），重点理解 **图 E-1（ELF 双视图基本布局）**。
- **初读可略过**：
  - 附录 D 中 `calibrate_delay()` 的二进制逼近算法细节、`check_bugs()` 针对早期 386/486 处理器勘误表的检测代码；
  - 附录 E 中 E.1.2 的 IA-64 展开段（`IA_64_UNWIND`）、E.2.5 重定位公式与 E.2.6 动态链接 GOT/PLT 细节（留待学完进程虚拟内存与内核模块加载时再回看）。
- **底层补漏（《深入理解 Linux 内核（第 3 版）》）**：
  - **附录一 系统启动**：篇幅精炼（不到 10 页），按“史前时代（BIOS）→ 远古时代（引导装入程序）→ 中世纪（`setup()`）→ 文艺复兴时期（`startup_32()`）→ 现代（`start_kernel()`）”的时间轴娓娓道来，极好地补齐了 `0xFFFFFFF0`、`0x00007c00`、`zImage`/`bzImage`、A20 地址线、`cr0.PE` 与 `cr0.PG` 等 x86 底层硬件细节。

---

## 六、自测思考题（Checkpoints）

### 思考题 1
在 x86 启动过程中，为什么会出现**两个同名的 `startup_32`**（一个在 `arch/x86/boot/compressed/head_32.S`，另一个在 `arch/x86/kernel/head_32.S`），它们为什么不会引发链接符号冲突？

<details>
<summary>💡 点击展开参考解析</summary>

1. **为什么需要两个**：磁盘上的内核映像（如 `bzImage`）是经过压缩的。第一个 `startup_32` 是**解压外壳**的入口，它紧跟在实模式 `setup` 之后运行在保护模式下（此时分页尚未开启），唯一使命是准备好临时栈并调用 `decompress_kernel()` 把真正的内核解压到物理地址 `0x00100000`；第二个 `startup_32` 才是**解压后真正内核**的入口，负责建立临时页表 `swapper_pg_dir`、开启分页（`cr0.PG`）、初始化 0 号进程内核栈，并最终跳入 C 语言函数 `start_kernel()`。
2. **为什么不会符号冲突**：这两部分代码是**分开编译和链接**的。解压后的真正内核被当作一段纯粹的压缩二进制载荷（payload）拼接在解压外壳之后，两个 `startup_32` 根本不在同一个链接单元里；第一个 `startup_32` 解压完毕后，直接通过绝对物理地址跳转（`0x00100000`）进入第二个 `startup_32`，完全不依赖链接器符号解析。

</details>

### 思考题 2
在 `start_kernel()` 早期，为什么不直接初始化伙伴系统和 slab 分配器，而要先折腾一个过渡性的 `bootmem` 分配器，后面又在 `mem_init()` 里把它拆掉？

<details>
<summary>💡 点击展开参考解析</summary>

这又是一个典型的**“自举（Bootstrap）依赖环”**问题：
- 伙伴系统和 slab 分配器本身功能强大，但它们自己的核心管理数据结构（如管理所有物理页帧的 `mem_map` 数组、每个内存管理区的 `zone` 描述、各 `kmem_cache` 描述符）都需要占用相当大的内存；
- 在系统刚开启分页、连“哪些物理内存可用、哪些被 BIOS/内核自身占用”都刚从 `e820` 解析出来时，正式分配器根本没法给自己分配内存；
- 因此 Linux 2.6 引入了极其简单的 `bootmem` 位图分配器（每页仅用 1 bit 表示空闲或已占），用极小的固定开销扛过早期阶段，帮伙伴系统、页表和早期散列表分配好地基；一旦地基打牢，`mem_init()` 就把 `bootmem` 账本里剩余的所有空闲页整体移交给伙伴系统，并彻底销毁 `bootmem`，做到既解耦又不留冗余开销。

</details>

### 思考题 3
如果用工具（如 `strip` 或专门脚本）把一个可执行 ELF 文件的**节头表（Section Header Table）**彻底抹掉，这个程序还能被 Linux 内核正常执行吗？如果把一个内核模块（`.ko`）的节头表抹掉，它还能被 `insmod` 加载吗？

<details>
<summary>💡 点击展开参考解析</summary>

1. **可执行文件（`ET_EXEC` / PIE `ET_DYN`）依然能正常运行**：内核的 `execve` 加载器（`load_elf_binary`）只关心 **执行视图**——即 `Elf_Ehdr` 中的 `e_entry` 和 **Program Header Table（程序头表）** 中的 `PT_LOAD` / `PT_INTERP` 等段信息。节头表对运行时是完全可选的（主要用于调试器 `gdb`、反汇编器 `objdump` 和符号查看）。
2. **内核模块（`.ko`，`ET_REL`）将彻底无法加载**：`.ko` 文件本质上是未完成最终链接的可重定位目标文件，它压根没有 Program Header Table（`e_phnum == 0`）。内核在 `sys_init_module()` 中加载 `.ko` 时，扮演的其实是**链接器**的角色，必须依赖 **Section Header Table** 找到 `.text`、`.data`、`.symtab`、`.rel.*` 以及 `.modinfo` 节，才能把模块里的未定义函数引用（如 `printk`）重定位到内核符号表中的真实地址。

</details>

---

> 📚 **课程导航**：[上一课：00-3 GNU C 扩展与面向对象](./00-3-gnu-c-and-oop-in-c.md) | [返回总目录](../../README.md) | [下一课：01-1 Linux 内核全局地图](../ch01-overview/01-1-kernel-panorama.md)

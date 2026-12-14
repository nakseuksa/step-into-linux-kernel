> 📚 **课程导航**：[上一课：06-3 统一设备驱动模型](../ch06-device-drivers/06-3-driver-model-bus-device.md) | [返回总目录](../../README.md) | [下一课：08-1 VFS 四大天王](../ch08-vfs/08-1-vfs-four-core-objects.md)

# 07-1 动态扩展运行中的内核：.ko 重定位、EXPORT_SYMBOL 与热插拔

> ⏱️ **预计阅读时间**：25 分钟 | 🎯 **内核版本基准**：Linux 2.6.24（辅以 2.6.11 底层参考） | 🏷️ **核心关键词**：`ET_REL`、`.ko` 重定位、`struct module`、`EXPORT_SYMBOL`、`module_ref[NR_CPUS]`、`kmod`、`udevd`、`CONFIG_MODVERSIONS`

---

## 一、核心矛盾与设计取舍（Why Before How）

宏内核（Monolithic Kernel）在性能上占尽优势——进程调度、内存管理、文件系统与设备驱动全部跑在同一个内核地址空间里，彼此之间只是普通的函数调用，没有微内核那种频繁的跨进程消息拷贝。但它也背负着一个经典的历史痛点：**缺乏动态可扩展性**。

假设我们采用最朴素的“教科书静态方案”来构建通用 Linux 发行版：
- **做法 A（全部编进内核镜像）**：把市面上成百上千种网卡驱动、USB 驱动和文件系统全部静态链接进 `vmlinuz`。结果是内核镜像体积暴涨，启动时把大量永远用不到的代码常驻在不可换出的物理内存中，极其浪费。
- **做法 B（按需手工裁剪）**：只编译当前机器硬件对应的驱动。结果是只要用户插上一块新网卡或需要挂载一种新文件系统，就必须重新编译内核并重启服务器——这在生产环境中完全不可接受。
- **做法 C（早期 Linux 2.4 的用户态重定位）**：让用户态程序 `insmod` 先通过系统调用向内核申请一块内存，再把 `.ko` 文件在用户态自行解析、查 `/proc/ksyms` 计算地址重定位，最后把拼好的二进制代码拷进内核。这种“多步分体式加载”导致用户态工具与内核内部内存布局深度耦合，且在多核并发场景下极易引发状态不一致。

面对上述矛盾，Linux 2.6 彻底重写了模块子系统，做出了四项精妙的工程取舍：

1. **在内核态内置“微型动态链接器”，用单次 `init_module` 系统调用闭环**：磁盘上的 `.ko` 文件本质上是一个尚未完成最终链接的 **ELF 可重定位目标文件（`ET_REL`）**，里面的外部函数调用全都是待填空的占位符号。用户态 `insmod` 不再懂 ELF 细节，只负责把文件读入缓冲区并传给 `sys_init_module()`；内核接手后，自己通过 `vmalloc` 分配内存、把只跑一次的 `.init.text` 与常驻代码分开放置（初始化完立刻 `vfree` 回收）、查内核符号表完成重定位。
2. **用 `EXPORT_SYMBOL` 划清可见性与许可证边界**：模块与内核共享同一个地址空间，但并非内核里所有函数都允许模块调用。内核通过专门的 ELF 符号段（`__ksymtab` 与 `__ksymtab_gpl`）显式导出“白名单”接口：既防止模块随意依赖内部私有实现，也通过 `EXPORT_SYMBOL_GPL` 捍卫 GPL v2 开源协议。
3. **每 CPU 引用计数 + 反向依赖链表，防“脚下抽地毯”**：卸载模块最危险的竞态是“CPU 0 正在执行该模块的驱动代码，CPU 1 却把它 `rmmod` 释放了”。Linux 2.6 为每个模块分配了缓存行对齐的每 CPU 引用计数器 `ref[NR_CPUS]`（消除多核争抢同一把锁的开销），并用 `modules_which_use_me` 链表记录模块间依赖，只有依赖链表为空且所有 CPU 引用计数之和归零时才允许安全卸载。
4. **机制在内核、策略在用户态，配合细粒度 CRC 校验**：内核本身不去遍历 `/lib/modules` 目录树找驱动，而是通过 `request_module()`（`kmod`）或 `kobject_uevent()` 通知用户态 `modprobe` / `udevd` 去查 `modules.dep` 和 `modules.alias`；同时，针对“二进制模块与运行中内核接口（ABI）不匹配导致崩溃”的隐患，引入 `CONFIG_MODVERSIONS` 为每个导出符号生成 32 位 CRC 校验和，加载时逐一比对，从源头拦截不兼容模块。

---

## 二、全景可视化图解（Mermaid Visual Map）

### 图 1：`struct module` 内存布局、符号表与模块依赖拓扑

下面这张图以 `vfat` 模块依赖 `fat` 模块为例，展示内核如何用全局链表 `modules` 串联所有已加载模块，每个模块又如何把代码拆成 `module_core` 与 `module_init` 两块 `vmalloc` 区域，并通过 `struct module_use` 构建“谁依赖了我”的反向链表。

```mermaid
flowchart LR
    G["全局链表头: modules (kernel/module.c)"] --> M1["struct module (fat)"]
    M1 --> M2["struct module (vfat)"]

    subgraph S1["fat 模块的内存与元数据"]
        M1 --> C1["module_core (vmalloc 常驻区: .text/.data/struct module)"]
        M1 --> I1["module_init (vmalloc 临时区: .init.text, 初始化后 vfree)"]
        M1 --> K1["syms / gpl_syms (struct kernel_symbol 数组 + crcs)"]
        M1 --> R1["ref[NR_CPUS] (每 CPU 缓存行对齐引用计数)"]
        M1 --> U1["modules_which_use_me (依赖链表头)"]
    end

    subgraph S2["模块间依赖桥接"]
        U1 --> USE["struct module_use"]
        USE -->|"module_which_uses 指针"| M2
    end

    subgraph S3["vfat 模块的状态"]
        M2 --> C2["module_core (vmalloc 常驻区)"]
        M2 --> R2["ref[NR_CPUS]"]
        M2 --> U2["modules_which_use_me (空链表: 可优先卸载)"]
    end
```

### 图 2：`sys_init_module()` 内核态重定位与 `kmod`/`udevd` 自动加载全链路

这张图把“用户态触发或内核自动触发”到“`.ko` 变成可执行内核代码”的完整生命周期串在一起，重点标出了 `load_module()` 内部的符号解析、CRC 校验与 `init` 区域释放节点。

```mermaid
flowchart TD
    subgraph T1["触发路径（手动 / 按需 / 热插拔）"]
        A1["用户手工执行 insmod / modprobe"] --> S0["sys_init_module(umod, len, uargs)"]
        A2["内核缺功能调用 request_module()"] --> K1["call_usermodehelper() 唤醒 /sbin/modprobe"]
        A3["USB/PCI 热插拔触发 kobject_uevent()"] --> K2["udevd 匹配 MODALIAS 与 modules.alias"]
        K1 --> S0
        K2 -->|"直接调用 /sbin/modprobe"| S0
    end

    subgraph T2["load_module() 内核态微型链接器"]
        S0 --> L1["1. vmalloc 临时缓冲 + copy_from_user 拷入 ELF"]
        L1 --> L2["2. 校验 ELF 头、vermagic 与 .gnu.linkonce.this_module"]
        L2 --> L3["3. layout_sections(): 区分核心段与 .init 段"]
        L3 --> L4["4. module_alloc() 分别分配 module_core 与 module_init"]
        L4 --> L5["5. simplify_symbols() -> resolve_symbol()"]
        L5 --> L6["5a. __find_symbol(): 查核心内核与已加载模块符号表"]
        L6 --> L7["5b. check_version(): 比对 __versions 段 CRC 校验和"]
        L7 --> L8["5c. use_module(): 若符号来自其他模块则建立依赖并加引用计数"]
        L8 --> L9["6. apply_relocate / apply_relocate_add 修正机器码偏移"]
        L9 --> L10["7. parse_args 解析参数 + 释放临时缓冲 + 加入 modules 链表"]
    end

    subgraph T3["激活与内存瘦身"]
        L10 --> E1["状态设为 MODULE_STATE_COMING"]
        E1 --> E2["执行 mod->init() 完成驱动/文件系统注册"]
        E2 --> E3["状态切换为 MODULE_STATE_LIVE"]
        E3 --> E4["vfree(mod->module_init) 立即回收一次性初始化内存"]
    end
```

---

## 三、核心数据结构与源码切片精讲（Curated Code Tour）

### 切片 1：模块核心描述符与 `EXPORT_SYMBOL` 的段魔法

> 📍 源码路径：[`include/linux/module.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/module.h)（Linux `v2.6.24`）

```c
enum module_state
{
	MODULE_STATE_LIVE,     /* 正常运行中 */
	MODULE_STATE_COMING,   /* 正在加载并执行 init() */
	MODULE_STATE_GOING,    /* 正在卸载中，拒绝新的引用 */
};

struct kernel_symbol
{
	unsigned long value;   /* 符号在内核虚拟地址空间中的实际地址 */
	const char *name;      /* 符号名称字符串指针 */
};

struct module_ref
{
	local_t count;         /* 本地 CPU 无锁快速计数 */
} ____cacheline_aligned;   /* 按 L1 缓存行对齐，防止多核伪共享 */

struct module
{
	enum module_state state;
	struct list_head list;               /* 挂入全局 modules 双向链表 */
	char name[MODULE_NAME_LEN];          /* 唯一模块名（去掉 .ko 后缀） */

	/* 导出的普通符号与 GPL 专用符号及其 CRC 校验和数组 */
	const struct kernel_symbol *syms;
	const unsigned long *crcs;
	unsigned int num_syms;
	const struct kernel_symbol *gpl_syms;
	const unsigned long *gpl_crcs;
	unsigned int num_gpl_syms;

	int (*init)(void);                   /* 初始化函数指针 */
	void *module_init;                   /* .init 段所在 vmalloc 区，init() 后 vfree */
	void *module_core;                   /* 常驻代码/数据所在 vmalloc 区，卸载时 vfree */
	unsigned long init_size, core_size;
	unsigned long init_text_size, core_text_size;

	unsigned int taints;                 /* 内核污染标志（如专有模块/强制加载） */
#ifdef CONFIG_MODULE_UNLOAD
	struct module_ref ref[NR_CPUS];      /* 每 CPU 引用计数 */
	struct list_head modules_which_use_me; /* 依赖本模块的其他模块链表 */
	struct task_struct *waiter;          /* 正在等待本模块卸载的进程 */
	void (*exit)(void);                  /* 清理函数指针 */
#endif
};

/* EXPORT_SYMBOL 宏的本质：把符号名和 (地址, 名称) 结构体塞进专用 ELF 段 */
#define __EXPORT_SYMBOL(sym, sec)				\
	extern typeof(sym) sym;					\
	__CRC_SYMBOL(sym, sec)					\
	static const char __kstrtab_##sym[]			\
	__attribute__((section("__ksymtab_strings")))		\
	= MODULE_SYMBOL_PREFIX #sym;                    	\
	static const struct kernel_symbol __ksymtab_##sym	\
	__attribute_used__					\
	__attribute__((section("__ksymtab" sec), unused))	\
	= { (unsigned long)&sym, __kstrtab_##sym }

#define EXPORT_SYMBOL(sym)     __EXPORT_SYMBOL(sym, "")
#define EXPORT_SYMBOL_GPL(sym) __EXPORT_SYMBOL(sym, "_gpl")
```

#### 核心字段与设计要点解析

| 字段 / 宏 | 作用与工程考量 |
| :--- | :--- |
| `module_init` / `module_core` | 模块加载器把带 `.init` 前缀的段（如 `.init.text`、`.init.data`）统一打包进 `module_init`，其余常驻段打包进 `module_core`。一旦 `mod->init()` 返回成功，内核立刻 `vfree(mod->module_init)`，彻底收回一次性初始化代码占用的内存。 |
| `syms` / `gpl_syms` / `crcs` | 当某段代码写下 `EXPORT_SYMBOL(foo)` 或 `EXPORT_SYMBOL_GPL(bar)` 时，编译器并不生成任何运行时注册代码，而是利用 GCC `__attribute__((section(...)))` 在编译期直接把 `struct kernel_symbol` 紧凑排列进 `__ksymtab` 或 `__ksymtab_gpl` 段。内核链接脚本为这些段导出起止地址 `__start___ksymtab` 与 `__stop___ksymtab`，加载模块时直接当成线性数组遍历。 |
| `ref[NR_CPUS]` | 每个元素用 `____cacheline_aligned` 独占一个 L1 缓存行，内部用每 CPU 本地计数器 `local_t`。高并发调用 `try_module_get()` / `module_put()` 时，每个 CPU 只改自己的缓存行，彻底避免多核缓存一致性风暴（Cache Line Bouncing）。 |
| `modules_which_use_me` | 反向依赖链表。注意它记录的是“**谁用了我**”，而不是“我用了谁”。原因很务实：加载时的正序依赖由用户态 `modprobe` 查 `modules.dep` 解决；内核在 `rmmod` 时最关心的是“有没有别人还指着我活”，只需 O(1) 判断 `list_empty(&mod->modules_which_use_me)` 即可。 |
| `taints` | 只要模块声明的 `MODULE_LICENSE()` 不在 GPL 兼容白名单内（或强制跳过版本校验加载），内核就会打上 `TAINT_PROPRIETARY_MODULE` 或 `TAINT_FORCED_MODULE` 标记。一旦发生 Kernel Oops，日志会显式打印污染标记，方便社区开发者判断是否由闭源黑盒驱动引发。 |

---

### 切片 2：内核态重定位、符号解析与安全卸载检查

> 📍 源码路径：[`kernel/module.c`](https://elixir.bootlin.com/linux/v2.6.24/source/kernel/module.c)（Linux `v2.6.24`）

```c
/* 1. 在 load_module() 中，按 layout_sections() 计算好的大小分别分配常驻区与初始化区 */
ptr = module_alloc(mod->core_size);
if (!ptr) {
	err = -ENOMEM;
	goto free_percpu;
}
memset(ptr, 0, mod->core_size);
mod->module_core = ptr;

ptr = module_alloc(mod->init_size);
if (!ptr && mod->init_size) {
	err = -ENOMEM;
	goto free_core;
}
memset(ptr, 0, mod->init_size);
mod->module_init = ptr;

/* 2. 遍历 ELF 符号表，把所有未定义符号 (SHN_UNDEF) 解析成真实内核虚拟地址 */
static int simplify_symbols(Elf_Shdr *sechdrs, unsigned int symindex,
			    const char *strtab, unsigned int versindex,
			    unsigned int pcpuindex, struct module *mod)
{
	Elf_Sym *sym = (void *)sechdrs[symindex].sh_addr;
	unsigned int i, n = sechdrs[symindex].sh_size / sizeof(Elf_Sym);
	int ret = 0;

	for (i = 1; i < n; i++) {
		switch (sym[i].st_shndx) {
		case SHN_ABS:
			break; /* 绝对符号无需修改 */
		case SHN_UNDEF:
			/* 外部引用：查符号表 -> 校验 CRC -> 建立模块依赖 */
			sym[i].st_value = resolve_symbol(sechdrs, versindex,
							 strtab + sym[i].st_name, mod);
			if (sym[i].st_value != 0)
				break;
			if (ELF_ST_BIND(sym[i].st_info) == STB_WEAK)
				break; /* 弱符号允许未定义 */
			printk(KERN_WARNING "%s: Unknown symbol %s\n",
			       mod->name, strtab + sym[i].st_name);
			ret = -ENOENT;
			break;
		default:
			/* 模块内部符号：段内偏移 + 该段最终落地的基地址 */
			sym[i].st_value += sechdrs[sym[i].st_shndx].sh_addr;
			break;
		}
	}
	return ret;
}

/* 3. 建立模块间依赖关系：模块 a 使用了模块 b 导出的符号 */
static int use_module(struct module *a, struct module *b)
{
	struct module_use *use;
	if (b == NULL || already_uses(a, b))
		return 1;
	if (!strong_try_module_get(b)) /* 若 b 处于 COMING/GOING 状态则拒绝 */
		return 0;

	use = kmalloc(sizeof(*use), GFP_ATOMIC);
	if (!use) {
		module_put(b);
		return 0;
	}
	use->module_which_uses = a;
	list_add(&use->list, &b->modules_which_use_me);
	return 1;
}
```

#### 逐行代码走读

1. **为什么 `.ko` 的 `struct module` 不用 `kmalloc` 单独分配？**
   在编译 `.ko` 的第二阶段，内核构建工具 `modpost` 会为每个模块自动生成一份 `xxx.mod.c`，里面定义一个静态全局变量 `struct module __this_module`，并放进 `.gnu.linkonce.this_module` 段。`load_module()` 先靠 `find_sec()` 找到这个段（没有这个段的 ELF 会被直接拒绝），随后在把 `SHF_ALLOC` 段搬运到 `module_core` 时，`__this_module` 也会一并落户到常驻区，`mod` 指针直接指向它即可。
2. **`resolve_symbol()` 的三连击**：
   - **第一步 `__find_symbol()`**：先查核心内核的 `__start___ksymtab`..`__stop___ksymtab`；如果当前模块是 GPL 兼容许可证（`gplok == 1`），继续查 `__start___ksymtab_gpl`；核心内核找不到，再遍历全局 `modules` 链表，逐个查找已加载模块的 `mod->syms` 与 `mod->gpl_syms`，同时通过 `*owner = mod` 记下该符号的“房东”。
   - **第二步 `check_version()`**：如果启用了 `CONFIG_MODVERSIONS`，取出当前模块 `__versions` 段里记录的期望 CRC，与 `__find_symbol()` 返回的内核/目标模块真实 CRC 逐字比对；不一致则直接报错 `disagrees about version of symbol` 并中止加载。
   - **第三步 `use_module()`**：若 `*owner` 非空（说明符号来自另一个模块而非核心内核），立刻调用 `strong_try_module_get(owner)` 递增对方引用计数，并往对方的 `modules_which_use_me` 链表里挂入一个 `struct module_use` 节点。
3. **重定位的最后一公里**：
   `simplify_symbols()` 把每个符号的最终虚拟地址写回 `sym[i].st_value` 后，`load_module()` 遍历所有类型为 `SHT_REL` 或 `SHT_RELA` 的重定位段，调用体系结构相关的 `apply_relocate()` 或 `apply_relocate_add()`，把机器码里原本空着的跳转偏移或数据地址填成真实地址。至此，一个原本只能在磁盘上躺着的 `ET_REL` 目标文件，正式化身为可直接在内核地址空间奔跑的机器码。
4. **`sys_delete_module()` 如何安全卸载？**
   卸载时内核先检查 `CAP_SYS_MODULE` 权限、确认 `mod->modules_which_use_me` 为空、确认模块定义了 `mod->exit`（有 `init` 却没 `exit` 的模块被视为永久驻留，拒绝卸载）。最关键的一步是把状态置为 `MODULE_STATE_GOING` 并借助 `stop_machine_run()` 暂停其他 CPU（或等待引用归零），统计所有 CPU 上 `mod->ref[i].count` 的总和：只有总和严格等于 0，才说明没有任何执行流停留在模块代码中，随后执行 `mod->exit()`，从 `modules` 链表摘除并调用 `free_module()` 释放 `module_core`。

---

### 切片 3：`kmod` 自动按需加载与 `CONFIG_MODVERSIONS` 版本防线

> 📍 源码路径：[`kernel/kmod.c`](https://elixir.bootlin.com/linux/v2.6.24/source/kernel/kmod.c)（Linux `v2.6.24`）

```c
char modprobe_path[KMOD_PATH_LEN] = "/sbin/modprobe";

int request_module(const char *fmt, ...)
{
	va_list args;
	char module_name[MODULE_NAME_LEN];
	unsigned int max_modprobes;
	int ret;
	char *argv[] = { modprobe_path, "-q", "--", module_name, NULL };
	static char *envp[] = { "HOME=/",
				"TERM=linux",
				"PATH=/sbin:/usr/sbin:/bin:/usr/bin",
				NULL };
	static atomic_t kmod_concurrent = ATOMIC_INIT(0);
#define MAX_KMOD_CONCURRENT 50	/* 防止 modprobe 递归触发无限风暴 */

	va_start(args, fmt);
	ret = vsnprintf(module_name, MODULE_NAME_LEN, fmt, args);
	va_end(args);
	if (ret >= MODULE_NAME_LEN)
		return -ENAMETOOLONG;

	/* 并发上限保护：取 50 与 max_threads/2 的较小值 */
	max_modprobes = min(max_threads/2, MAX_KMOD_CONCURRENT);
	atomic_inc(&kmod_concurrent);
	if (atomic_read(&kmod_concurrent) > max_modprobes) {
		atomic_dec(&kmod_concurrent);
		return -ENOMEM;
	}

	/* 交给 khelper 内核线程，在用户态执行 /sbin/modprobe 并同步等待其完成 */
	ret = call_usermodehelper(modprobe_path, argv, envp, UMH_WAIT_PROC);
	atomic_dec(&kmod_concurrent);
	return ret;
}
EXPORT_SYMBOL(request_module);
```

#### 从自动加载、热插拔到 ABI 版本校验的协作全景

- **按需自动加载（`kmod`）**：当你执行 `mount -t vfat /dev/fd0 /mnt`，但内核还没加载 `vfat.ko` 时，VFS 找不到该文件系统类型，便调用 `request_module("vfat")`。`request_module()` 自己不直接解析磁盘路径，而是通过 `call_usermodehelper()` 向 `khelper` 工作队列提交任务，由内核线程 `execve` 启动 `/sbin/modprobe`。`modprobe` 查 `/lib/modules/<ver>/modules.dep`，先 `insmod fat.ko` 再 `insmod vfat.ko`；等 `call_usermodehelper()` 同步返回，VFS 再次查表就能顺利挂载，全程对用户完全透明。
- **热插拔（`udevd` + `MODALIAS`）**：对于 USB 闪存盘、PCI 网卡这类热插拔硬件，内核只拿到硬件的厂商 ID / 设备 ID / 接口类，并不知道具体驱动叫什么。设备插入时，总线驱动调用 `device_add()` -> `kobject_uevent()`，把编码好的 `MODALIAS=usb:v0951p1600...ic08isc06ip50` 环境变量发给用户态守护进程 `udevd`。`udevd` 对照 `/lib/modules/<ver>/modules.alias`（由 `depmod` 扫描各模块 `MODULE_DEVICE_TABLE` / `MODULE_ALIAS` 生成），精准匹配到 `usb-storage` 并调用 `modprobe` 加载。
- **两道防线守住内核 ABI（`vermagic` + `CONFIG_MODVERSIONS`）**：
  1. **粗粒度防线（`VERMAGIC_STRING`）**：每个 `.ko` 的 `.modinfo` 段都会嵌入由内核版本、是否启用 `SMP`、是否启用 `PREEMPT`、是否启用 `mod_unload` 及架构特征拼成的魔术字符串。配置大方向不一致直接拒绝加载。
  2. **细粒度防线（`CONFIG_MODVERSIONS`）**：如果内核小版本升级修改了某个导出函数的参数类型或结构体布局，但模块没用到它，粗粒度版本号会“一刀切”误杀；而如果模块恰好用到了，强行加载则会引发栈破坏或内核崩溃。启用 `CONFIG_MODVERSIONS` 后，编译期工具 `genksyms` 会对预处理后的函数原型及参数结构体递归计算 32 位 CRC 校验和，写入导出者的 `__kcrctab` 段；`modpost` 再把模块所引用外部符号的期望 CRC 写入模块自己的 `__versions` 段。加载时 `check_version()` 逐符号精确核对，既避免无辜误杀，又杜绝 ABI 漂移导致的静默崩溃。

---

## 四、本机终端小观察（Zero-Setup Hands-on Peek）

不需要编译任何内核代码，直接在你当前 Linux 终端运行以下三条**完全只读**命令，即可亲眼印证本课讲到的三大数据结构：

```bash
# 1. 查看已加载模块列表、常驻内存大小 (core_size)、引用计数与依赖者链表 (modules_which_use_me)
lsmod | head -n 12

# 2. 读取第一个已加载模块的 .modinfo 段（许可证、别名、依赖与 vermagic）
/sbin/modinfo $(lsmod | awk 'NR==2{print $1}') | head -n 15

# 3. 窥探内核导出符号表 /proc/kallsyms（对应 CONFIG_KALLSYMS）
head -n 10 /proc/kallsyms
```

代表性输出示例：

```text
# 命令 1 输出：Module(name) | Size(core_size) | Used by(ref总和 + modules_which_use_me)
Module                  Size  Used by
tun                    77824  2
uhid                   24576  1
snd_seq_dummy          16384  0
snd_seq               135168  7 snd_seq_dummy
nft_fib_inet           12288  1
nft_fib_ipv4           12288  1 nft_fib_inet

# 命令 2 输出：来自 ELF 文件的 .modinfo 段
filename:       /usr/lib/modules/7.3.8-1-default/kernel/drivers/net/tun.ko.zst
alias:          devname:net/tun
alias:          char-major-10-200
license:        GPL
description:    Universal TUN/TAP device driver
depends:
vermagic:       7.3.8-1-default SMP preempt mod_unload modversions

# 命令 3 输出：内核符号地址与类型（T 表示代码段全局符号）
0000000000000000 T _stext
0000000000000000 T _text
0000000000000000 T entry_SYSCALL_64
```

观察要点：
- 在 `lsmod` 输出中，可以看到 `snd_seq` 的 `Used by` 列为 `7 snd_seq_dummy`，意味着 `snd_seq` 的 `modules_which_use_me` 链表里挂着 `snd_seq_dummy`——在卸载 `snd_seq_dummy` 之前，`rmmod snd_seq` 会被内核直接拒绝。
- 在 `modinfo` 输出中，`vermagic` 清晰列出了 `SMP preempt mod_unload modversions`，`alias` 展示了热插拔与按需加载的匹配键。

> [!NOTE]
> 在现代 64 位 Linux 发行版上运行上述命令时，你会注意到三处与 Linux 2.6 相比的演进细节：① 磁盘上的模块文件常经过压缩（如 `.ko.zst` 或 `.ko.xz`），由用户态 `kmod`/`modprobe` 解压或配合 `finit_module` 加载；② 非 root 用户读取 `/proc/kallsyms` 时，符号地址会因安全特性 `kptr_restrict` 被掩码为全 `0`（配合 KASLR 防内核地址泄露）；③ `modinfo` 中常多出 `sig_id: PKCS#7` 等内核模块数字签名字段。但底层的 ELF 重定位、`EXPORT_SYMBOL`、依赖链表与 `vermagic` 架构与 Linux 2.6 一脉相承。

---

## 五、双书伴读导航（Dual-Book Reading Guide）

- **主干必读**：《深入 Linux 内核架构》第 7 章《模块》
  - **7.1 概述 & 7.2 使用模块**：重点建立 `.ko` 是可重定位 ELF、`nm` 查看 `U` 未定义符号、`depmod` 生成 `modules.dep` 与 `MODULE_DEVICE_TABLE` 生成 `MODULE_ALIAS` 的全局直觉。
  - **7.3.1 ~ 7.3.5 插入和删除模块**：精读 `struct module`、`struct module_ref` 与 `struct module_use`，重点对照**图 7-3**（Netfilter 模块依赖关系网）、**图 7-4**（`sys_init_module` 流程）、**图 7-5**（`resolve_symbol` 流程）与**图 7-6**（`sys_delete_module` 流程）。
  - **7.4 自动化与热插拔 & 7.5 版本控制**：精读**图 7-7**（`request_module` 流程）、7.4.2 中 USB 存储棒插入触发 `udevd` 的 `MODALIAS` 实战日志，以及 7.5.1 ~ 7.5.2 的 `genksyms` / `modpost` / `check_version()` 机制。
- **初读可略过**：
  - 7.3.4 中特定处理器架构的 ELF 重定位细节（`apply_relocate` / `apply_relocate_add`、`mod_frob_arch_sections`、`module_finalize` 汇编指令替换），以及 `genksyms` 内部如何做 C 语法树解析。
- **底层补漏**：《深入理解 Linux 内核（第 3 版）》附录二《模块》
  - 推荐速览“是否使用模块？”（理解为什么修改 `task_struct` 或替换伙伴系统的代码不能做成模块）、**表 B-1**（`module` 对象字段速查），以及“模块的链接和取消”一节中极具条理的 `sys_init_module()` 22 步与 `sys_delete_module()` 14 步操作清单。

---

## 六、自测思考题（Checkpoints）

### 思考题 1：为什么模块内存用 `module_alloc()`（底层通常是 `vmalloc`）而不是 `kmalloc()`？把 `module_init` 和 `module_core` 分开分配有什么工程收益？

<details>
<summary>💡 点击展开参考解析</summary>

1. **为什么用 `vmalloc` 而不是 `kmalloc`**：
   一个复杂驱动或文件系统模块编译后很容易达到数百 KB 甚至数 MB。系统运行一段时间后，物理内存往往已经产生碎片，向 `kmalloc()` 申请大块**物理连续**内存极易失败。而 CPU 执行代码并不要求物理地址连续，只要**内核虚拟地址连续**即可——`vmalloc()` 通过修改内核页表把离散的物理页帧拼成一段连续的虚拟地址，既避免了大块连续物理内存分配失败，也天然方便按页粒度为代码段与数据段设置不同属性。
2. **为什么要拆分 `module_init` 与 `module_core`**：
   驱动或文件系统的初始化代码（带 `__init` 标记）以及初始化配置表（`__initdata`）在整个模块生命周期里**只会执行一次**。把它们单独归拢到 `module_init` 这块独立的 `vmalloc` 区域后，只要 `mod->init()` 返回成功，内核就能立刻调用 `vfree(mod->module_init)` 将这些物理页归还给伙伴系统，避免大量“一次性代码”永久霸占不可换出的内核内存。

</details>

### 思考题 2：在多核 SMP 环境下，为什么卸载模块需要缓存行对齐的 `ref[NR_CPUS]`，且不能只做一次简单的“读取引用计数 == 0 就立刻 `vfree`”？

<details>
<summary>💡 点击展开参考解析</summary>

1. **为什么用每 CPU 缓存行对齐计数 `ref[NR_CPUS]`**：
   每当进程打开一个字符设备、挂载一次文件系统或调用模块提供的回调时，内核都会执行 `try_module_get()` / `module_put()`。如果全系统所有 CPU 共用一个全局 `atomic_t`，高频调用会导致该变量所在的缓存行在各个 CPU 的 L1 缓存之间剧烈弹跳（Cache Line Bouncing），严重拖慢多核扩展性。改为每 CPU 独立计数并按 `____cacheline_aligned` 对齐后，日常运行期的加减计数只需操作本地 CPU 缓存行，几乎零竞争；只在极少发生的 `rmmod` 时刻才需要汇总所有 CPU 的计数值。
2. **为什么不能读到 0 就直接 `vfree`**：
   存在经典的 **TOCTOU（检查与使用时间差）竞态**：假设 CPU 0 汇总所有 `ref[i].count` 得到 0，正准备执行 `mod->exit()` 并释放内存，恰在此时 CPU 1 上一个并发请求进入 `try_module_get(mod)` 并开始跳转执行模块里的函数。如果此时直接 `vfree`，CPU 1 就会在已经释放的内存上取指执行，瞬间触发 Kernel Panic。因此，`sys_delete_module()` 必须先把模块状态置为 `MODULE_STATE_GOING`（使后续 `try_module_get()` 立刻返回失败），并通过 `stop_machine_run()` 同步所有 CPU 确保不存在正在跨过临界区的并发调用者，确认总引用为 0 后才安全卸载。

</details>

### 思考题 3：既然 `.modinfo` 里已经有 `VERMAGIC_STRING` 校验内核版本、SMP 和抢占配置，为什么还要引入复杂的 `CONFIG_MODVERSIONS`（逐符号 CRC 校验）？

<details>
<summary>💡 点击展开参考解析</summary>

`VERMAGIC_STRING` 解决的是**宏观编译环境一致性**（例如不能把为单核编译的模块塞进 SMP 内核，因为自旋锁和每 CPU 变量的底层布局完全不同），但它无法精确感知单个内核函数的 ABI 变化：
- 如果采用“只要内核小版本变了就一概拒绝加载”的粗粒度策略，会导致大量根本没用到变动接口的合法模块全部失效，维护成本极高。
- 反过来，如果忽略小版本差异直接放行，一旦内核悄悄给某个导出函数增删了参数、或调整了参数结构体（如 `struct task_struct`）的字段偏移，旧模块按旧偏移读写内存就会引发极其隐蔽的数据破坏或崩溃。

`CONFIG_MODVERSIONS` 把校验粒度精确到**每一个被引用的导出符号**：`genksyms` 在编译期对函数签名及其依赖的所有结构体定义做递归展开并算出 32 位 CRC，加载时 `check_version()` 只核对模块真正用到的那些符号的 CRC。这样一来，只要模块用到的接口没变就能平滑兼容，只要用到的接口变了哪怕一个字段，就会在加载瞬间被精准拦截。

</details>

---

> 📚 **课程导航**：[上一课：06-3 统一设备驱动模型](../ch06-device-drivers/06-3-driver-model-bus-device.md) | [返回总目录](../../README.md) | [下一课：08-1 VFS 四大天王](../ch08-vfs/08-1-vfs-four-core-objects.md)

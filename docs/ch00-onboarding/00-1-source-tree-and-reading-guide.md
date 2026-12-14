> 📚 **课程导航**：[返回总目录](../../README.md) | [下一课：00-2 侵入式数据结构](./00-2-intrusive-data-structures.md)

# 00-1 源码树全景与免编译阅读法

> **预计阅读时间**：20 分钟 ｜ **内核版本基准**：`Linux 2.6.24`（主线架构）/ `Linux 2.6.11`（硬件目录对照）
> **核心关键词**：正交目录切分、`Kconfig` 配置树、`Kbuild` 构建系统、`obj-$(CONFIG_...)`、`Bootlin Elixir`

---

## 一、核心矛盾与设计取舍（Why Before How）

当你第一次打开 Linux 内核源码根目录，看到超过二十个顶级目录、数万个 C/汇编文件时，最容易产生两个直觉误区：

1. **误区一：“内核这么大，得从头到尾下载下来、编译通过再逐行读。”**
   实际上，Linux 2.6.24 源码树展开后约 300 MiB，但如果拆开看体量分布，**设备驱动程序（`drivers/` + `sound/`）就占了超过 140 MiB，体系结构适配（`arch/`）占了约 57 MiB，而真正决定操作系统灵魂的核心代码——`kernel/`（进程调度、信号、定时器等）仅约 4 MiB（~120 个文件、约 8 万行），`mm/`（内存管理）仅约 2 MiB（约 4.5 万行）！** 对任何一台具体的机器而言，95% 以上的驱动和其他 CPU 架构代码根本不会被编译进内核。
2. **误区二：“为什么不按硬件平台各建一套目录，或者用一个总配置文件加一个总 Makefile 统一管理？”**
   我们来推演一下这种“朴素方案”的灾难后果：
   - **如果按 CPU 架构各拷贝一套子系统**：Linux 2.6 支持 20 多种硬件平台（x86、ARM、MIPS、SPARC、PowerPC、IA-64、s390 等）。一旦进程调度器或虚拟文件系统（VFS）修复一个 Bug，开发者就得在 20 多个目录里同步修改，代码会瞬间腐化。
   - **如果用单一巨型配置文件和单一巨型 Makefile**：全球成百上千名子系统维护者每天都在提交补丁，所有人都去改同一个顶层配置文件，Git 合并冲突会直接瘫痪整个开发流程；同时，成千上万个功能开关之间的依赖关系（例如“启用某 USB 转并口驱动必须先启用 USB 且启用并口”）也将彻底失控。

### Linux 2.6 的三层工程取舍

为了同时解决**跨平台复用**、**大规模协作解耦**和**按需裁剪**三大矛盾，Linux 2.6 给出了极其优雅的架构设计：

1. **正交目录切分（Orthogonal Partitioning）**：
   - **横向按功能职责切分**：`kernel/`、`mm/`、`fs/`、`net/`、`ipc/`、`init/`、`drivers/`、`lib/` 等顶层目录只写**体系结构无关**的通用逻辑。
   - **纵向按硬件依赖隔离**：所有与特定 CPU 指令集、页表格式、中断控制器相关的代码统统关进 `arch/<arch>/` 和 `include/asm-<arch>/` 笼子里。配置内核时，构建系统自动创建一条 `include/asm -> include/asm-<arch>` 的符号链接，通用代码只需 `#include <asm/xxx.h>`，即可在编译期无缝绑定到目标 CPU。
2. **分布式 Kconfig + 声明式 Kbuild**：
   - 每个子目录各自维护一份短小的 `Kconfig`（描述选项与依赖）和一份极简的 `Makefile`（声明目标文件与配置符号的映射）。顶层只负责递归汇总，彻底消灭中心化冲突。
   - 同一套 `obj-$(CONFIG_XXX)` 语法，把**静态编入内核（`y`）**、**编译为动态可加载模块（`m`）**和**直接剔除（`n`）**三种命运统一成了一行声明。
3. **版本演进与免编译阅读**：
   - 从 2.6 系列开始，Linux 放弃了“偶数稳定 / 奇数开发（如 2.4 稳定、2.5 开发）”的旧模式，改为每 2~3 个月一次的固定节奏：**约两周的合并窗口（Merge Window）**接纳新特性，随后进入候选版本（`-rc`）稳定期。
   - 对于初学者，完全没必要在第一天就去配古老的 GCC 交叉编译链。借助在线源码交叉索引工具 **Bootlin Elixir**（现代化的 LXR），在浏览器里就能秒级跳转任意符号的定义与引用，先把**架构与指针拓扑**建立起来。

---

## 二、全景可视化图解（Mermaid Visual Map）

### 图 1：Linux 2.6.24 源码树正交切分与架构解耦拓扑

```mermaid
flowchart TD
    ROOT["Linux 2.6.24 源码根目录"]

    subgraph S1["横向：体系结构无关子系统层"]
        K["kernel/ (~4 MiB 调度/进程/信号/定时器)"]
        MM["mm/ (~2 MiB 物理页/Slab/虚拟内存)"]
        FS["fs/ (~24 MiB VFS 与 Ext3/Proc 等文件系统)"]
        NET["net/ (~15 MiB 套接字与 TCP/IP 协议栈)"]
        DRV["drivers/ (~127 MiB 总线与外设驱动)"]
        INIT["init/ + ipc/ + lib/ (启动/IPC/通用数据结构)"]
    end

    subgraph S2["接口桥梁：include/ 头文件层"]
        INCL["include/linux/ (全架构通用公开头文件)"]
        INCA["include/asm (配置期生成的符号链接)"]
    end

    subgraph S3["纵向：硬件相关隔离层"]
        AX86["arch/x86/ (2.6.24合并 i386 与 x86_64)"]
        AARM["arch/arm/ (ARM 嵌入式处理器适配)"]
        ASMX["include/asm-x86/ (x86 专用寄存器/页表宏)"]
        ASMA["include/asm-arm/ (ARM 专用寄存器/页表宏)"]
    end

    ROOT --> S1
    ROOT --> S2
    ROOT --> S3

    K --> INCL
    MM --> INCL
    K --> INCA
    MM --> INCA
    INCA -. "ARCH=x86 时指向" .-> ASMX
    INCA -. "ARCH=arm 时指向" .-> ASMA
    AX86 --> ASMX
    AARM --> ASMA
```

> [!TIP]
> **2.6.24 vs 2.6.11 的关键目录差异**：在《深入理解 Linux 内核（第3版）》所基于的 `Linux 2.6.11` 中，32 位与 64 位 x86 分别位于 `arch/i386/` 和 `arch/x86_64/`（对应 `include/asm-i386/` 与 `include/asm-x86_64/`）；到了《深入 Linux 内核架构》所基于的 `Linux 2.6.24`，社区刚刚将二者合并为统一的 `arch/x86/` 与 `include/asm-x86/`。在两本书之间交叉翻阅时，看到这两个路径请立刻在脑中画上等号。

### 图 2：Kconfig 配置到 Kbuild 编译的条件裁剪流水线

```mermaid
flowchart LR
    AK["arch/ARCH/Kconfig (配置树唯一入口)"]
    SK["各级子目录 Kconfig (通过 source 递归挂载)"]
    UI["配置前端 (make menuconfig / defconfig)"]
    CFG[".config (保存 CONFIG_XXX=y / m / n)"]

    subgraph S1["路径 A：作用于 C 源码预处理器"]
        AUTO["include/linux/autoconf.h (#define CONFIG_XXX 1)"]
        CPP["C 预处理器 (#ifdef CONFIG_XXX 裁剪代码块)"]
    end

    subgraph S2["路径 B：作用于 Kbuild 构建系统"]
        MK["顶层 Makefile + 子目录 Makefile (obj-$(CONFIG_XXX))"]
        BI["各目录 built-in.o -> 链接生成 vmlinux / bzImage"]
        KO["独立目标文件 -> 链接生成 *.ko 动态内核模块"]
    end

    AK --> UI
    SK -- "source 引入" --> AK
    UI --> CFG
    CFG --> AUTO
    AUTO --> CPP
    CFG --> MK
    MK -- "展开为 obj-y" --> BI
    MK -- "展开为 obj-m" --> KO
```

---

## 三、核心数据结构与源码切片精讲（Curated Code Tour）

本节不看复杂的 C 结构体，而是直接解剖支撑整个千万行代码库的**三份“元文件”**：`Kconfig`、顶层 `Makefile` 和子目录 `Makefile`。看懂它们，你就能一眼分辨任何一行内核代码在何时生效、归谁编译。

### 切片 1：分布式配置树 —— `drivers/usb/Kconfig`

源码位置：[`drivers/usb/Kconfig`](https://elixir.bootlin.com/linux/v2.6.24/source/drivers/usb/Kconfig)（Linux `v2.6.24`，节选精简）

```kconfig
menuconfig USB_SUPPORT
	bool "USB support"
	depends on HAS_IOMEM
	default y
	---help---
	  This option adds core support for Universal Serial Bus (USB).

if USB_SUPPORT

config USB_ARCH_HAS_HCD
	boolean
	default y if USB_ARCH_HAS_OHCI
	default PCI

config USB
	tristate "Support for Host-side USB"
	depends on USB_ARCH_HAS_HCD

source "drivers/usb/core/Kconfig"
source "drivers/usb/host/Kconfig"
source "drivers/usb/net/Kconfig"

config USB_USS720
	tristate "USS720 parport driver"
	depends on USB && PARPORT

endif # USB_SUPPORT
```

| 语法要素 | 语义与取值 | 工程设计目的 |
| :--- | :--- | :--- |
| `menuconfig` | 同时定义一个配置符号和一个子菜单 | 若关闭 `USB_SUPPORT`，整个 `if ... endif` 子树瞬间隐藏，避免界面污染 |
| `bool` / `tristate` | 布尔（`y`/`n`）与三态（`y`/`m`/`n`） | 区分“只能编进内核的核心特性”与“可编成 `.ko` 模块按需加载的驱动” |
| `depends on` | C 风格逻辑表达式（`&&`、`||`、`!`） | 自动拦截非法配置组合（如无并口 `PARPORT` 支持时隐藏 USS720 驱动） |
| `default ... if ...` | 条件默认值（无提示字符串即隐藏符号） | 把硬件能力探测（如架构是否带 OHCI/PCI）自动化，无需用户手动回答 |
| `source "..."` | 文本级递归包含子目录 `Kconfig` | 从 `arch/<arch>/Kconfig` 出发动态拼装整棵配置树，实现分布式维护 |

> **关键映射细节**：当你在配置界面选好选项后，结果写入 `.config`（例如 `CONFIG_USB=y`、`CONFIG_USB_USS720=m`）。随后 Kbuild 会自动生成 `include/linux/autoconf.h`：
> - 选 `y` 的符号生成 `#define CONFIG_USB 1`；
> - 选 `m` 的符号生成 `#define CONFIG_USB_USS720_MODULE 1`；
> - 选 `n` 的符号则保持未定义（`# CONFIG_XXX is not set`）。

---

### 切片 2：双工具链与跨架构解耦 —— 顶层 `Makefile`

源码位置：[`Makefile`](https://elixir.bootlin.com/linux/v2.6.24/source/Makefile)（Linux `v2.6.24`，节选精简）

```makefile
SUBARCH := $(shell uname -m | sed -e s/i.86/i386/ -e s/sun4u/sparc64/ \
				  -e s/arm.*/arm/ -e s/sa110/arm/ ...)

ARCH		?= $(SUBARCH)
CROSS_COMPILE	?=

# 1. 宿主机工具链：编译在“编译机”上运行的辅助程序（如 menuconfig 解析器）
HOSTCC       = gcc
HOSTCXX      = g++
HOSTCFLAGS   = -Wall -Wstrict-prototypes -O2 -fomit-frame-pointer

# 2. 目标机工具链：编译最终运行在“目标硬件”上的内核镜像与模块
AS		= $(CROSS_COMPILE)as
LD		= $(CROSS_COMPILE)ld
CC		= $(CROSS_COMPILE)gcc
CPP		= $(CC) -E
AR		= $(CROSS_COMPILE)ar
OBJCOPY		= $(CROSS_COMPILE)objcopy
```

**逐行拆解**：
1. **为什么必须区分 `HOSTCC` 和 `CC`？** 当你在 x86_64 笔记本上为 ARM 开发板交叉编译内核时，配置界面程序（`scripts/kconfig/mconf`）必须由 `HOSTCC` 编译成 x86_64 可执行文件并在本机运行；而内核本体必须由 `$(CROSS_COMPILE)gcc`（如 `arm-linux-gcc`）编译成 ARM 机器码。
2. **一行命令切换目标架构**：所有子目录 `Makefile` 严禁硬编码 `gcc` 或 `ld`，必须使用这些变量。因此只需执行 `make ARCH=arm CROSS_COMPILE=arm-linux-`，顶层 `Makefile` 就会自动将 `include/asm` 指向 `include/asm-arm`，并引入 `arch/arm/Makefile` 中特有的编译优化参数与镜像打包目标（例如 x86 对应 `bzImage`，sparc64 对应 `vmlinux`）。

---

### 切片 3：声明式条件编译与多文件模块技巧 —— `kernel/Makefile` 与 `fs/ext3/Makefile`

源码位置：[`kernel/Makefile`](https://elixir.bootlin.com/linux/v2.6.24/source/kernel/Makefile) 与 [`fs/ext3/Makefile`](https://elixir.bootlin.com/linux/v2.6.24/source/fs/ext3/Makefile)（Linux `v2.6.24`，节选精简）

```makefile
# --- kernel/Makefile ---
# 1. 无论怎么配置都无条件编入内核的核心骨架
obj-y     = sched.o fork.o exec_domain.o panic.o printk.o profile.o \
	    exit.o itimer.o time.o softirq.o resource.o \
	    signal.o sys.o workqueue.o pid.o rcupdate.o \
	    kthread.o wait.o mutex.o hrtimer.o rwsem.o

# 2. 按需编译单个文件：若 CONFIG_MODULES=y，展开为 obj-y += module.o；若未选则忽略
obj-$(CONFIG_SMP) += cpu.o spinlock.o
obj-$(CONFIG_MODULES) += module.o
obj-$(CONFIG_KALLSYMS) += kallsyms.o

# 3. 递归进入子目录：末尾的斜杠告诉 Kbuild 进入 kernel/power/ 继续处理
obj-$(CONFIG_PM) += power/
```

```makefile
# --- fs/ext3/Makefile ---
# 复合模块声明：无论 CONFIG_EXT3_FS 是 y 还是 m，目标名都是 ext3.o
obj-$(CONFIG_EXT3_FS) += ext3.o

# 间接列出组成 ext3.o 的所有源目标文件
ext3-y	:= balloc.o bitmap.o dir.o file.o fsync.o ialloc.o inode.o \
	   ioctl.o namei.o super.o symlink.o hash.o resize.o ext3_jbd.o

# 可选子特性（bool 选项）：若开启扩展属性，自动打包进 ext3.o（或 ext3.ko）
ext3-$(CONFIG_EXT3_FS_XATTR)	 += xattr.o xattr_user.o xattr_trusted.o
ext3-$(CONFIG_EXT3_FS_POSIX_ACL) += acl.o
ext3-$(CONFIG_EXT3_FS_SECURITY)	 += xattr_security.o
```

**精妙之处拆解**：
- **自动打包 `built-in.o`**：Kbuild 会把每个目录里所有 `obj-y` 列出的 `.o` 文件按**声明顺序**链接成一个 `built-in.o`，再逐级向上汇总链接成最终的 `vmlinux`。注意这个顺序非常关键——内核启动阶段同级别初始化回调（`initcall`）的执行次序，就由 `obj-y` 的链接顺序决定。
- **为什么 `fs/ext3/Makefile` 要多绕一层 `ext3-y`？** 设想用户把 Ext3 编译成模块（`CONFIG_EXT3_FS=m`），同时开启了扩展属性（`CONFIG_EXT3_FS_XATTR=y`，这是一个 `bool` 选项）。如果写成 `obj-$(CONFIG_EXT3_FS_XATTR) += xattr.o`，`xattr.o` 就会跑到 `obj-y`（静态内核）里，而 `ext3.ko` 却找不到这些符号！通过 `ext3-y` 间接聚合，无论 `ext3` 最终是静态编入还是生成 `ext3.ko`，所有可选特性文件都能精准归队。

---

## 四、本机终端小观察（Zero-Setup Hands-on Peek）

不需要下载源码，也不需要管理员权限，直接打开你当前 Linux 机器的终端，就能看到刚才讲的所有概念正在你的系统里活生生地运转。

### 实验 1：偷窥本机内核的“出生证明”与配置清单

```bash
# 1. 查看内核版本、体系结构、是否启用 SMP 多核与抢占（PREEMPT）
uname -a
cat /proc/version

# 2. 查看本机运行内核编译时使用的 .config 快照（只读）
#    多数发行版位于 /boot/config-$(uname -r)；若不存在可尝试 zcat /proc/config.gz
grep -E "^CONFIG_(SMP|MODULES|EXT4_FS|USB_SUPPORT|PREEMPT)" "/boot/config-$(uname -r)" | head -n 12
```

**典型输出示例**：

```text
Linux localhost.localdomain 6.x.y-default #1 SMP PREEMPT_DYNAMIC ... x86_64 GNU/Linux
Linux version 6.x.y-default (geeko@buildhost) (gcc ...) #1 SMP PREEMPT_DYNAMIC ...

CONFIG_SMP=y
CONFIG_MODULES=y
CONFIG_PREEMPT_DYNAMIC=y
CONFIG_USB_SUPPORT=y
CONFIG_EXT4_FS=m
```

> [!NOTE]
> 在现代 64 位 Linux 发行版（5.x / 6.x / 7.x）上，`/boot/config-$(uname -r)` 往往是指向 `/usr/lib/modules/$(uname -r)/config` 的符号链接，部分精简系统则通过 `/proc/config.gz` 暴露（需用 `zcat /proc/config.gz` 读取）。尽管内核版本已演进多年，但 `CONFIG_XXX=y/m` 的配置格式与 Kconfig/Kbuild 哲学自 2.6 时代以来一脉相承。

### 实验 2：Bootlin Elixir 免编译四步阅读法

在没有本地源码树的情况下，请把 **[Bootlin Elixir](https://elixir.bootlin.com/linux/v2.6.24/source)** 加入浏览器书签，它是《深入 Linux 内核架构》附录 B.4.1 中介绍的 LXR（Linux Cross Referencer）的现代升级版：

1. **锁定版本**：左上角版本下拉框固定在 `v2.6.24`（看《深入理解 Linux 内核》硬件细节时切到 [`v2.6.11`](https://elixir.bootlin.com/linux/v2.6.11/source)）。
2. **先看目录，不看细节**：直接点开 [`Makefile`](https://elixir.bootlin.com/linux/v2.6.24/source/Makefile)、[`arch/x86/Kconfig`](https://elixir.bootlin.com/linux/v2.6.24/source/arch/x86/Kconfig) 和 [`kernel/Makefile`](https://elixir.bootlin.com/linux/v2.6.24/source/kernel/Makefile)，印证本课的 3 个切片。
3. **用标识符搜索（Ident Search）追主线**：在右上角搜索框输入 `schedule` 或 `task_struct`，Elixir 会按 **Defined in（定义处）** 和 **Referenced in（引用处）** 清晰分类，直接点击 `kernel/sched.c` 即可直达核心定义，不会被几千条驱动里的同名局部变量淹没。
4. **带着问题跨文件跳读**：在代码页中点击任意结构体字段或函数名，即可像 IDE 一样跳转。记住黄金法则——**遇到 `drivers/` 和冷门 `arch/` 的搜索结果直接无视，只追 `kernel/`、`mm/`、`fs/`、`include/linux/` 和 `arch/x86/`**。

---

## 五、双书伴读导航（Dual-Book Reading Guide）

- **主干必读**：
  - 《深入 Linux 内核架构》**附录 B（使用源代码）**：精读 **B.1 内核源代码的组织**（重点看图 B-1 的各目录体积分布）、**B.2 用 Kconfig 进行配置**、**B.3 用 Kbuild 编译内核**、**B.4.1 LXR**。
  - 《深入 Linux 内核架构》**附录 F（内核开发过程）**：速读 **F.2 内核代码树和开发的结构**（了解 `MAINTAINERS` 维护者命令链与 2.6 系列的“合并窗口 + 稳定期”节奏）。
- **初读可略过**：
  - 附录 B 中 **B.2.3** 涉及的 Bison/Flex 词法语法解析器实现（`scripts/kconfig/zconf.y`），以及 **B.4.2 之后**关于 `git` 补丁操作、UML（用户模式 Linux）、`kgdb` 远程调试器搭建的篇幅——这些在动手改内核时再回来查阅即可。
- **底层补漏**：
  - 《深入理解 Linux 内核（第3版）》**第 1 章《绪论》**：阅读 **“硬件的依赖性”** 与 **“Linux 版本”** 两小节，对照了解 2.6.11 时期 23 个硬件架构子目录（尤其是尚未合并的 `i386` 与 `x86_64`）以及 2.6 版本号演进背景。

---

## 六、自测思考题（Checkpoints）

### 思考题 1
在 `fs/ext3/Makefile` 中，如果把扩展属性那一行改成 `obj-$(CONFIG_EXT3_FS_XATTR) += xattr.o xattr_user.o xattr_trusted.o`，在什么配置组合下会导致构建或加载失败？为什么 `ext3-y` 间接写法能完美避开这个问题？

<details>
<summary>💡 点击展开参考解析</summary>

当用户将 Ext3 配置为**模块**（`CONFIG_EXT3_FS=m`），同时开启了扩展属性（`CONFIG_EXT3_FS_XATTR=y`，注意它是 `bool` 类型，只有 `y` 和 `n`）时：
- 若直接写成 `obj-$(CONFIG_EXT3_FS_XATTR) += xattr.o ...`，展开后变成 `obj-y += xattr.o ...`，这些文件会被静态链接进内核本体 `built-in.o`，而**不会**被打包进 `ext3.ko` 模块！这会导致 `ext3.ko` 缺少符号定义，或者静态内核里多出一堆依赖 `ext3` 内部符号的孤立代码，链接直接报错。
- 使用间接目标 `ext3-y` 和 `ext3-$(CONFIG_EXT3_FS_XATTR)` 后，Kbuild 会先把所有 `ext3-y` 中的 `.o` 统一归属到复合目标 `ext3.o` 下，再根据 `obj-$(CONFIG_EXT3_FS)` 的值是 `y` 还是 `m`，整体决定将它们链接进 `built-in.o` 还是打包成 `ext3.ko`，彻底消除了“主模块是 `m`、子特性是 `y`”的类型错配。

</details>

### 思考题 2
内核配置阶段生成的 `include/asm` 符号链接与 `include/linux/autoconf.h` 分别解决了哪一类解耦问题？如果缺少其中之一，编译 `kernel/sched.c` 时会发生什么？

<details>
<summary>💡 点击展开参考解析</summary>

两者分别承担了**硬件架构维度**与**功能特性维度**的编译期解耦：
1. `include/asm` 符号链接（指向 `include/asm-<arch>`）解决了**跨 CPU 架构解耦**：`kernel/sched.c` 只需写 `#include <asm/current.h>` 或 `#include <asm/mmu_context.h>`，无需写满屏的 `#ifdef __x86_64__ ... #elif defined(__arm__) ...`。一旦缺失该符号链接，所有 `#include <asm/...>` 都会直接报头文件找不到。
2. `include/linux/autoconf.h` 解决了**功能裁剪解耦**：它把 `.config` 中的用户选择翻译成 C 预处理器宏（如 `#define CONFIG_SMP 1`）。一旦缺失，`kernel/sched.c` 中的 `#ifdef CONFIG_SMP`、`#ifdef CONFIG_FAIR_GROUP_SCHED` 等条件编译分支将全部失效（被当成未定义），导致源码裁剪结果与 `Makefile` 编译出的目标文件列表不一致，最终在链接阶段出现大量未定义符号错误。

</details>

### 思考题 3
从 Linux 2.6.24 的源码体积分布来看，`drivers/` 占了约 127 MiB，而 `kernel/` + `mm/` 合计不到 6 MiB。这种悬殊比例体现了宏内核（Monolithic Kernel）怎样的工程现实？对我们的阅读策略有什么启示？

<details>
<summary>💡 点击展开参考解析</summary>

1. **宏内核的工程现实**：Linux 采用宏内核架构，为了追求极致性能与统一管理，把海量外设驱动程序直接纳入内核源码树中随主线维护。现实世界中的硬件种类极其碎片化（网卡、显卡、声卡、USB 控制器、各种总线芯片），因此驱动代码量必然呈线性膨胀；但操作系统最核心的抽象——进程调度、内存管理、同步原语、虚拟文件系统——是高度收敛且跨平台复用的，开发者对 `kernel/` 的每一行改动都极其克制。
2. **阅读策略启示**：读内核源码绝对不能“按目录字母顺序通读”，而应该**抓大放小、以核心机制为轴心**——把 90% 的精力聚焦在 `kernel/`、`mm/`、`fs/` 核心框架、`include/linux/` 关键数据结构以及少量 `arch/x86/` 硬件入口上，只在需要理解某类具体设备或文件系统实现时，才顺着驱动框架的回调指针（函数指针表）点进 `drivers/` 或具体文件系统目录看一个代表性实现（如 Ext3）。

</details>

---

> 📚 **课程导航**：[返回总目录](../../README.md) | [下一课：00-2 侵入式数据结构](./00-2-intrusive-data-structures.md)

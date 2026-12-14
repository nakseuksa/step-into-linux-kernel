> 📚 **课程导航**：[上一课：06-2 块设备与 I/O 调度](./06-2-block-layer-bio-and-iosched.md) | [返回总目录](../../README.md) | [下一课：07-1 内核模块与热插拔](../ch07-modules/07-1-kernel-modules-and-hotplug.md)

# 06-3 统一设备驱动模型：总线（Bus）、设备（Device）与驱动（Driver）

> **预计阅读时间**：25 分钟 ｜ **内核版本基准**：`Linux 2.6.24`（辅以 `2.6.11` 底层对照）｜ **核心关键词**：`bus_type`、`device`、`device_driver`、`kobject`/`kset`、`match`/`probe`、`kobject_uevent`、`PCI`、`USB`/`URB`

---

## 一、核心矛盾与设计取舍（Why Before How）

前面两课我们分别拆解了字符设备（`cdev`）和块设备（`gendisk` + `bio`），它们解决的是**“用户态进程如何通过 `/dev` 文件读写设备”**的问题。但往更底层看，一台电脑的主板上同时挂着 PCI 显卡、USB 键盘、SATA 硬盘、片上平台外设，内核面临一个更根本的难题：**这些五花八门的硬件如何被发现、如何找到对应的驱动程序、如何在热插拔或待机休眠时协同工作？**

### 1. 朴素方案的三大死穴（Linux 2.4 时代的困境）

在 Linux 2.6 之前，内核没有统一的设备模型，各种总线与驱动各自为战，很快撞上了三堵南墙：

1. **危险的盲目探测与硬编码**：早期 ISA 总线没有自描述能力，驱动只能靠“盲探”（往各种 I/O 端口发探测数据看谁回应）甚至手工拨硬件跳线来分配 IRQ，极易引发系统死锁。
2. **电源管理顺序灾难**：现代笔记本合盖休眠时，内核必须把所有硬件按严格顺序置入低功耗状态——必须**先**让硬盘停转，**再**关闭挂着这块硬盘的磁盘控制器。如果内核手里没有一棵记录全局父子拓扑的“设备树”，就可能先把父控制器断电，导致子设备永远收不到休眠指令。
3. **热插拔与静态 `/dev` 崩溃**：USB 普及后，设备随时插拔，且传统 8 位主设备号 + 8 位次设备号的静态 `/dev` 目录早已捉襟见肘。如果 PCI、USB、SCSI 各自发明一套引用计数、卸载保护和用户态通知机制，内核代码将陷入灾难性的重复与耦合。

### 2. Linux 2.6 的架构取舍：统一设备驱动模型（LDM）

Linux 2.6 引入了**统一设备驱动模型（Linux Device Model, LDM）**，其核心思想可以概括为**“面向对象继承 + 总线红娘撮合”**：

- **通用底座（基于 `01-2` 的 `kobject`/`kset`）**：把所有硬件共有的属性（引用计数、父子层次、sysfs 目录导出、热插拔事件、电源管理回调）抽象成三大基类——**`struct bus_type`（总线）**、**`struct device`（设备）**、**`struct device_driver`（驱动）**，外加面向用户态逻辑分类的 `struct class`。具体总线（如 PCI、USB）只需将基类**直接内嵌**到自己的结构体中，就能零成本复用全套基础设施。
- **彻底解耦的“红娘机制”**：设备不直接找驱动，驱动也不直接扫硬件，二者都只向自己所属的**总线（`bus_type`）**报到。每当有新设备插入或新驱动加载，总线自动触发 `bus->match(dev, drv)` 进行配对；配对成功立刻回调 `drv->probe(dev)` 完成硬件初始化，并通过 `kobject_uevent` 通知用户态 `udev` 动态创建 `/dev` 节点。

---

## 二、全景可视化图解（Mermaid Visual Map）

### 图 1：三大基类的指针拓扑与 PCI/USB 继承关系

```mermaid
flowchart LR
    subgraph SYSFS["sysfs 视图 (/sys)"]
        SB["/sys/bus/pci & /sys/bus/usb"]
        SD["/sys/devices/... (全局物理拓扑树)"]
    end

    subgraph BUS["总线红娘: struct bus_type"]
        BT["bus_type (name, match, probe, uevent)"]
        KD["klist_devices / devices kset"]
        KR["klist_drivers / drivers kset"]
        BT --> KD
        BT --> KR
    end

    subgraph DEV["具体设备 (内嵌 struct device)"]
        PDEV["struct pci_dev (vendor, device, irq, resource)"]
        UDEV["struct usb_device (devnum, parent, children)"]
        BDEV["struct device (kobj, bus_id, parent, bus, driver)"]
        PDEV -- "内嵌 dev" --> BDEV
        UDEV -- "内嵌 dev" --> BDEV
    end

    subgraph DRV["具体驱动 (内嵌 struct device_driver)"]
        PDRV["struct pci_driver (id_table, probe, remove)"]
        UDRV["struct usb_driver (id_table, usbdrv_wrap)"]
        BDRV["struct device_driver (kobj, name, bus, probe)"]
        PDRV -- "内嵌 driver" --> BDRV
        UDRV -- "经 drvwrap 内嵌 driver" --> BDRV
    end

    KD -- "knode_bus 串联" --> BDEV
    KR -- "knode_bus 串联" --> BDRV
    BDEV -- "绑定后 driver 指针" --> BDRV
    BDRV -- "klist_devices 串联" --> BDEV
    BT -. "subsys kset 映射" .-> SB
    BDEV -. "kobj 映射" .-> SD
```

### 图 2：设备热插拔与驱动加载的双向撮合流程

无论是“先有设备后装驱动”还是“先装驱动后插设备”，两条路径最终都会汇合到同一个配对核心 `bus->match()` 与 `drv->probe()`：

```mermaid
flowchart TD
    subgraph PATH_A["路径 A: 新设备热插拔或启动枚举"]
        A1["device_register(dev)"] --> A2["device_initialize(dev)"]
        A2 --> A3["device_add(dev): 注册 kobj 并加入父节点 klist_children"]
        A3 --> A4["bus_add_device(dev): 创建 /sys/bus/.../devices 符号链接"]
        A4 --> UE["kobject_uevent(KOBJ_ADD) 广播热插拔事件"]
        UE --> A5["bus_attach_device(dev): 遍历 bus->klist_drivers"]
        UE -. "通知用户态 (含 MODALIAS)" .-> UDEV_U["udev 按规则创建 /dev 节点或触发 modprobe 加载驱动"]
    end

    subgraph PATH_B["路径 B: 新驱动模块加载 (insmod)"]
        B1["driver_register(drv)"] --> B2["bus_add_driver(drv): 注册 kobj 到 bus->drivers"]
        B2 --> B3["driver_attach(drv): 遍历 bus->klist_devices"]
    end

    A5 --> M{"bus->match(dev, drv) 是否匹配?"}
    B3 --> M

    M -- "返回 0 (不匹配)" --> NEXT["继续扫描链表下一项"]
    M -- "返回 1 (匹配成功)" --> P["really_probe(dev, drv): 绑定 dev->driver = drv"]
    P --> CALL["执行 bus->probe(dev) 或 drv->probe(dev)"]
    CALL -- "返回 0 (初始化成功)" --> BIND["driver_bound(): 挂入 drv->klist_devices 并建立 sysfs 链接"]
```

---

## 三、核心数据结构与源码切片精讲（Curated Code Tour）

### 1. 三大核心基类：`device`、`device_driver` 与 `bus_type`

> 源码定位：[`include/linux/device.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/device.h)（Linux `v2.6.24` 精简版）

```c
/* include/linux/device.h */
struct device {
	struct klist		klist_children; /* 子设备链表表头 */
	struct klist_node	knode_parent;   /* 挂入父设备 klist_children 的结点 */
	struct klist_node	knode_driver;   /* 挂入驱动 klist_devices 的结点 */
	struct klist_node	knode_bus;      /* 挂入总线 klist_devices 的结点 */
	struct device		*parent;        /* 指向父设备（决定电源管理与物理拓扑） */

	struct kobject		kobj;           /* 内嵌 kobject：引用计数 + sysfs 目录 */
	char	bus_id[BUS_ID_SIZE];            /* 在父总线上的唯一位置（如 PCI 的 BDF） */

	struct bus_type		*bus;           /* 所属总线类型 */
	struct device_driver	*driver;        /* 绑定到本设备的驱动程序 */
	void			*driver_data;   /* 驱动私有数据 */
	void			*platform_data; /* 平台特定数据 */
	void	(*release)(struct device *dev); /* 引用计数归零时的析构回调 */
};

struct device_driver {
	const char		*name;          /* 驱动唯一名称 */
	struct bus_type		*bus;           /* 所属总线类型 */

	struct kobject		kobj;           /* 内嵌 kobject */
	struct klist		klist_devices;  /* 本驱动当前管理的所有设备链表 */
	struct klist_node	knode_bus;      /* 挂入总线 klist_drivers 的结点 */

	int	(*probe)(struct device *dev);   /* 设备探测与初始化 */
	int	(*remove)(struct device *dev);  /* 设备热拔出或驱动卸载 */
	void	(*shutdown)(struct device *dev);
	int	(*suspend)(struct device *dev, pm_message_t state);
	int	(*resume)(struct device *dev);
};

struct bus_type {
	const char		*name;          /* 总线名，对应 /sys/bus/<name> */
	struct kset		subsys;         /* 挂入全局 bus_subsys */
	struct kset		drivers;        /* 对应 /sys/bus/<name>/drivers */
	struct kset		devices;        /* 对应 /sys/bus/<name>/devices */
	struct klist		klist_devices;  /* 快速遍历总线上所有设备 */
	struct klist		klist_drivers;  /* 快速遍历总线上所有驱动 */

	int (*match)(struct device *dev, struct device_driver *drv);
	int (*uevent)(struct device *dev, struct kobj_uevent_env *env);
	int (*probe)(struct device *dev);
	int (*remove)(struct device *dev);
	void (*shutdown)(struct device *dev);
	int (*suspend)(struct device *dev, pm_message_t state);
	int (*resume)(struct device *dev);
};
```

**关键字段设计解析**：

| 结构体 | 核心字段 | 设计意图与工程价值 |
| --- | --- | --- |
| `struct device` | `parent` + `klist_children` + `knode_parent` | 串起全局硬件父子拓扑树，保证休眠时先子后父、唤醒时先父后子 |
| `struct device` | `bus_id[BUS_ID_SIZE]` | 唯一标识设备在总线上的物理地址（如 PCI 的 `0000:00:1f.2`），直接作为 sysfs 目录名 |
| `struct device_driver` | `klist_devices` | 一对多管理：同一份网卡驱动可同时接管主机上插入的多张同型号网卡 |
| `struct bus_type` | `kset` + `klist` 双重管理 | `kset` 负责自动生成 sysfs 层次目录；`klist`（带自旋锁与引用计数保护的增强链表）负责并发安全地遍历匹配 |
| `struct bus_type` | `match` / `uevent` | `match` 封装具体总线的配对算法；`uevent` 往热插拔环境变量里注入总线特有信息（如 `MODALIAS`）供 `udev` 使用 |

### 2. 红娘撮合引擎：`bus_add_driver` 与 `really_probe`

> 源码定位：[`drivers/base/bus.c`](https://elixir.bootlin.com/linux/v2.6.24/source/drivers/base/bus.c) 与 [`drivers/base/dd.c`](https://elixir.bootlin.com/linux/v2.6.24/source/drivers/base/dd.c)（Linux `v2.6.24` 精简版）

```c
/* drivers/base/bus.c：驱动向总线报到 */
int bus_add_driver(struct device_driver *drv)
{
	struct bus_type *bus = bus_get(drv->bus);
	int error = 0;

	error = kobject_set_name(&drv->kobj, "%s", drv->name);
	drv->kobj.kset = &bus->drivers;          /* 归属 /sys/bus/<name>/drivers */
	error = kobject_register(&drv->kobj);    /* 注册进 sysfs */
	if (error)
		goto out_put_bus;

	if (drv->bus->drivers_autoprobe) {
		error = driver_attach(drv);      /* 遍历 bus->klist_devices 尝试撮合 */
		if (error)
			goto out_unregister;
	}
	klist_add_tail(&drv->knode_bus, &bus->klist_drivers);
	return 0;
}

/* drivers/base/dd.c：配对检查与触发探测 */
int driver_probe_device(struct device_driver *drv, struct device *dev)
{
	/* 第一关：交由总线红娘做静态 ID 比对 */
	if (drv->bus->match && !drv->bus->match(dev, drv))
		return 0;

	/* 第二关：配对成功，真正绑定并调用 probe() */
	return really_probe(dev, drv);
}

static int really_probe(struct device *dev, struct device_driver *drv)
{
	dev->driver = drv;                       /* 正式建立绑定 */
	if (dev->bus->probe) {
		ret = dev->bus->probe(dev);      /* 优先走总线封装的 probe */
	} else if (drv->probe) {
		ret = drv->probe(dev);           /* 否则直接调驱动的 probe */
	}
	if (ret) {
		dev->driver = NULL;              /* 探测失败则回滚解绑 */
		return ret;
	}
	driver_bound(dev);                       /* 加入 drv->klist_devices 链表 */
	return 1;
}
```

**一步步看懂撮合链路**：
1. **两级匹配思想**：`bus->match()` 通常是轻量级的纯内存比对（例如比对 PCI 的 Vendor/Device ID），速度极快；只有 `match()` 亮绿灯后，才会进入 `really_probe()` 去真正操作硬件寄存器、申请 IRQ 和 I/O 内存。
2. **为什么优先调用 `dev->bus->probe`？**：具体总线（如 PCI、USB）的驱动回调函数签名往往不是通用的 `int (*probe)(struct device *)`，而是自带总线特定参数（如 `pci_driver->probe(struct pci_dev *, const struct pci_device_id *)`）。总线层在 `bus->probe(dev)` 里用 `container_of` 把通用的 `dev` 还原成 `pci_dev`，查出命中的 `pci_device_id`，再转交给具体驱动！
3. **热插拔闭环**：在设备侧，`device_add()` 除了调用 `bus_attach_device(dev)` 触发上述配对，还会调用 `kobject_uevent(&dev->kobj, KOBJ_ADD)` 通过 Netlink 套接字向用户态广播事件。如果驱动在 `probe()` 中还创建了对应的类设备（`/sys/class/.../dev` 暴露出主次设备号），`udev` 就能立刻在 `/dev` 下按需创建设备文件。

### 3. 真实总线如何继承通用底座：PCI 与 USB 案例

#### 案例 A：PCI 总线 —— 配置空间 + Vendor/Device ID 匹配

> 源码定位：[`include/linux/pci.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/pci.h) 与 [`include/linux/mod_devicetable.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/mod_devicetable.h)

PCI 彻底终结了 ISA 的“跳线地狱”：每个 PCI 设备都自带 **256 字节配置空间**（前 64 字节标准化），里面写明了 16 位 `Vendor ID`（如 Intel 为 `0x8086`、AMD 为 `0x1022`）、16 位 `Device ID`、`Class Code`、6 个基地址寄存器（BAR）以及 `IRQ`。内核启动扫描 PCI 总线（由 8 位 `bus` 编号与 8 位 `devfn`（5 位 `slot` + 3 位 `func`）组成的 16 位 `bus:slot.func` 三元组唯一定位）时，把配置空间信息缓存进 `struct pci_dev`：

```c
/* include/linux/pci.h */
struct pci_dev {
	struct list_head	global_list;  /* 挂入全局 pci_devices 链表 */
	struct list_head	bus_list;     /* 挂入所属 pci_bus->devices */
	struct pci_bus		*bus;         /* 所在 PCI 总线 */
	unsigned int		devfn;        /* 编码的插槽号(5位) + 功能号(3位) */
	unsigned short		vendor;       /* 厂商 ID，如 0x8086 */
	unsigned short		device;       /* 设备 ID */
	unsigned int		class;        /* 3字节设备类别 (base/sub/prog-if) */
	struct pci_driver	*driver;      /* 绑定的 PCI 驱动 */
	struct device		dev;          /* 内嵌通用设备基类！ */
	unsigned int		irq;          /* 分配的中断号 */
	struct resource		resource[DEVICE_COUNT_RESOURCE]; /* I/O 内存/端口资源 */
};

struct pci_driver {
	char *name;
	const struct pci_device_id *id_table; /* 声明本驱动支持的所有设备 ID 列表 */
	int  (*probe)(struct pci_dev *dev, const struct pci_device_id *id);
	void (*remove)(struct pci_dev *dev);
	struct device_driver driver;          /* 内嵌通用驱动基类！ */
};
```

当 PCI 总线的红娘函数 `pci_bus_match()` 被调用时，它会用 `to_pci_dev(dev)` 和 `to_pci_driver(drv)`（底层正是 `container_of`）取出子类指针，调用 `pci_match_id(pci_drv->id_table, pci_dev)` 逐项比对 `vendor`、`device`、`subvendor`、`subdevice` 和 `class`（支持通配符 `PCI_ANY_ID`）。例如 Intel `e100` 网卡驱动只需在 `e100_id_table[]` 中列出 `PCI_VENDOR_ID_INTEL` 和所有兼容芯片 ID，即可被通用模型自动认领。

#### 案例 B：USB 总线 —— 树状拓扑、四层抽象与异步 URB

> 源码定位：[`include/linux/usb.h`](https://elixir.bootlin.com/linux/v2.6.24/source/include/linux/usb.h)

与面向主板内部高速互联的 PCI 不同，USB 是专为**外部热插拔**设计的树状总线：所有外设都通过集线器（Hub）挂载在宿主机控制器（OHCI/UHCI/EHCI）下，一条总线最多挂 127 个设备。为了让驱动视图统一，Linux 内核把根控制器虚拟成了一个 **Root Hub（`root_hub`）**。

```c
/* include/linux/usb.h */
struct usb_device {
	int		devnum;                   /* 总线上的唯一地址 (1..127) */
	char		devpath[16];              /* 拓扑路径，如 "1.2" */
	enum usb_device_state	state;            /* 已连接、已配置等状态 */
	enum usb_device_speed	speed;            /* LOW / FULL / HIGH */
	struct usb_device	*parent;          /* 所在的父集线器（根为 NULL） */
	struct usb_bus		*bus;             /* 所属 USB 总线 */
	struct device		dev;              /* 内嵌通用设备基类！ */
	struct usb_device_descriptor descriptor;  /* 包含 idVendor / idProduct 等 */
	struct usb_host_config	*actconfig;       /* 当前活动配置 */
	int		maxchild;                 /* 若为集线器，表示端口数 */
	struct usb_device	*children[USB_MAXCHILDREN]; /* 下挂子设备指针数组 */
};

struct usbdrv_wrap {
	struct device_driver	driver;           /* 内嵌通用驱动基类！ */
	int			for_devices;      /* 0 表示接口驱动，1 表示整机设备驱动 */
};
```

理解 USB 子系统还要抓住两个精妙设计：
1. **四层逻辑划分（设备 → 配置 → 接口 → 端点）**：一个物理 USB 设备可能集成多种功能（如带麦克风的摄像头）。因此大多数 USB 驱动（`struct usb_driver`）的 `probe()` 参数并不是 `usb_device`，而是 **`struct usb_interface`**——视频接口由摄像头驱动接管，音频接口由声卡驱动接管，互不干扰。
2. **统一异步请求载体 URB（USB Request Block）**：USB 协议包含 4 种差异极大的传输模式——**控制传输**（可靠配置命令）、**块传输**（U 盘大数据流）、**中断传输**（键鼠周期轮询）、**同步传输**（摄像头恒定带宽、允许丢包）。早期 Linux 为每种传输写独立接口导致代码泥潭，后来内核借鉴了块层 `bio` 式的统一抽象，引入 **`struct urb`**，所有 USB 驱动只需填充 URB 并调用 `usb_hcd_submit_urb(urb, mem_flags)` 异步提交给宿主机控制器驱动（HCD），彻底屏蔽了底层 OHCI/UHCI/EHCI 硬件差异。

---

## 四、本机终端小观察（Zero-Setup Hands-on Peek）

不需要写一行内核代码，直接只读查看 `/sys/bus/pci`，就能亲眼看到本文讲的三大基类在真实系统中的投影！请在终端执行以下安全只读命令：

```bash
# 1. 查看 PCI 总线上挂载的设备（对应 bus->devices kset）
ls /sys/bus/pci/devices | head -n 6

# 2. 查看 PCI 总线上注册的驱动（对应 bus->drivers kset）
ls -la /sys/bus/pci/drivers | head -n 10

# 3. 直接读取 PCI 配置空间缓存的 Vendor/Device ID，以及红娘撮合后绑定的驱动
for d in $(ls /sys/bus/pci/devices | head -n 4); do
    echo "$d: vendor=$(cat /sys/bus/pci/devices/$d/vendor) device=$(cat /sys/bus/pci/devices/$d/device) driver=$(basename $(readlink /sys/bus/pci/devices/$d/driver 2>/dev/null || echo none))"
done

# 4. 用 lspci 对照查看人类可读的 BDF 与设备名称
lspci | head -n 6
```

**典型参考输出**（以一台 AMD 平台 Linux 主机为例）：

```text
0000:00:00.0
0000:00:00.2
0000:00:01.0
0000:00:01.2
0000:00:01.3
0000:00:02.0
---
0000:00:00.0: vendor=0x1022 device=0x1630 driver=ryzen_smu
0000:00:00.2: vendor=0x1022 device=0x1631 driver=none
0000:00:01.0: vendor=0x1022 device=0x1632 driver=none
0000:00:01.2: vendor=0x1022 device=0x1634 driver=pcieport
---
00:00.0 Host bridge: Advanced Micro Devices, Inc. [AMD] Renoir/Cezanne Root Complex
00:00.2 IOMMU: Advanced Micro Devices, Inc. [AMD] Renoir/Cezanne IOMMU
00:01.0 Host bridge: Advanced Micro Devices, Inc. [AMD] Renoir PCIe Dummy Host Bridge
00:01.2 PCI bridge: Advanced Micro Devices, Inc. [AMD] Renoir/Cezanne PCIe GPP Bridge
```

观察结果非常直观：`0000:00:01.2` 正是 `domain:bus:slot.func` 编码，它的 `vendor=0x1022`（AMD）、`device=0x1634`，PCI 总线红娘已成功将它与 `pcieport` 驱动绑定，而 `driver` 目录本身就是一个指向 `/sys/bus/pci/drivers/pcieport` 的符号链接。

> [!NOTE]
> 在现代 64 位 Linux（5.x/6.x）上，`/dev` 节点的创建已由 `devtmpfs` 配合 `systemd-udevd`（通过 Netlink 监听 `kobject_uevent`）接管，取代了 Linux 2.6 早期每次热插拔都 fork 执行 `/sbin/hotplug` 脚本的做法；但 `/sys/bus/<name>/{devices,drivers}` 与 `/sys/devices` 的核心拓扑结构与 Linux 2.6.24 完全一致。

---

## 五、双书伴读导航（Dual-Book Reading Guide）

- **主干必读**：《深入 Linux 内核架构》第 6 章 **6.7 总线系统**
  - `6.7.1 通用驱动程序模型`：精读 `struct device`、`struct device_driver`、`struct bus_type` 与图 6-22（`device_register` 流程）。
  - `6.7.2 PCI 总线`：重点看图 6-23（PCI 配置空间 64 字节标准布局）、`struct pci_dev`/`pci_driver` 与 `e100_id_table` 匹配实例。
  - `6.7.3 USB`：重点看图 6-24（USB 树状拓扑）、四层设备模型（设备/配置/接口/端点）以及 URB 统一请求思想。
  - `6.8 小结`：收束整章设备驱动框架。
- **初读可略过**：
  - `<klist.h>` 内部自旋锁与引用计数的实现细节（只需把 `klist` 理解为带并发保护的 `list_head`）。
  - PCI 在 Alpha/SPARC64 等无 BIOS 架构上的资源枚举差异。
  - `struct urb` 内部针对等时/批量传输的大量协议位域字段。
- **底层补漏**：《深入理解 Linux 内核（第3版）》第 13 章
  - `设备驱动程序模型` 与 `sysfs 文件系统`：重点体会“待机电源管理顺序”的经典案例。
  - `kobject、kset 和 subsystem`（图 13-3）：理清 `subsystem`、`kset`、`kobject` 与 `/sys` 目录树的严格对应。
  - `设备驱动程序模型的组件`（设备、驱动程序、总线、类，表 13-4 至 表 13-6）以及 `动态分配设备号`、`动态创建设备文件`（看懂 `class` 如何向 `udev` 暴露主次设备号）。

---

## 六、自测思考题（Checkpoints）

### 思考题 1：为什么 `struct bus_type` 同时保留了 `kset` 和 `klist`？`struct pci_dev` 为什么选择“内嵌”而非“指针引用” `struct device`？

<details>
<summary>💡 点击展开参考解析</summary>

1. **`kset` 与 `klist` 分工不同**：`bus->devices` 和 `bus->drivers`（类型为 `struct kset`）的核心职责是接入 `kobject` 层次体系，从而自动在 `/sys/bus/<name>/devices` 与 `/sys/bus/<name>/drivers` 下映射出目录与符号链接；而 `klist_devices` 和 `klist_drivers` 则是专供设备模型在热插拔、并发匹配时使用的**带锁与引用计数保护的链表**，避免遍历过程中节点被并发卸载导致空指针崩溃。
2. **“内嵌”而非“指针”的价值**：这是 Linux 内核用 C 语言实现面向对象“继承”的经典范式。把 `struct device dev` 直接内嵌在 `struct pci_dev` 内部，首先省去了一次额外的动态内存分配与缓存间接寻址；更重要的是，总线回调（如 `pci_bus_match(struct device *dev, ...)`）拿到通用基类指针 `dev` 后，可以直接通过 **`container_of(dev, struct pci_dev, dev)`** 在 O(1) 时间内无损还原出外层的 `struct pci_dev`，实现真正的多态分发。

</details>

### 思考题 2：如果硬件在开机时就插好了，但驱动模块在开机 10 分钟后才手动 `insmod`；或者驱动早已编进内核，系统运行中突然插入一个 USB 设备。这两种相反的顺序为什么都能顺利完成绑定？

<details>
<summary>💡 点击展开参考解析</summary>

这正是总线红娘机制**双向对称扫描**的精妙之处：

- **先有设备、后装驱动**：开机扫描硬件时，`device_add()` 虽然跑了一遍 `bus_attach_device()`，但当时驱动还没来，匹配失败，于是设备就先留在 `bus->klist_devices` 链表里“排队等待”。10 分钟后 `insmod` 调用 `driver_register()` → `bus_add_driver()` → `driver_attach()`，会反过来遍历 `bus->klist_devices` 上所有尚未绑定驱动的设备，逐一调用 `bus->match(dev, drv)`，立刻就能把早就在那儿等着的设备认领走并执行 `probe()`。
- **先有驱动、后插设备**：驱动注册时先挂在 `bus->klist_drivers` 里“守株待兔”。热插拔发生时，`device_add()` 调用 `bus_attach_device()` 遍历 `bus->klist_drivers`，同样触发 `bus->match()` 与 `probe()`。

这种对称设计彻底消除了“设备与驱动谁先谁后”的时序耦合，是现代热插拔和按需加载模块（`modprobe`）的基石。

</details>

### 思考题 3：USB 子系统引入 URB（USB Request Block）统一 4 种传输模式，这与上一课（`06-2`）块层引入 `struct bio` 有何异曲同工之妙？

<details>
<summary>💡 点击展开参考解析</summary>

两者本质上是同一种架构模式——**用“标准化异步请求包”在上下层之间建立窄腰抽象（Narrow Waist）**：

- 在块设备层（`06-2`），上层有文件系统、直接 I/O、页缓存等不同发起者，下层有 IDE、SATA、SCSI、NVMe 等不同磁盘硬件。内核用 `struct bio` 封装一次异步块传输请求（包含数据页、偏移、长度与完成回调 `bi_end_io`），上下层只需面向 `bio` 编程。
- 在 USB 子系统（`06-3`），上层有键盘、U 盘、摄像头、USB 网卡等不同外设驱动（对应中断、块、同步、控制 4 种传输模式），下层有 UHCI、OHCI、EHCI 等不同宿主机控制器（HCD）。内核用 `struct urb` 封装一次异步 USB 传输请求（包含目标端点、数据缓冲区与完成回调），驱动只需 `usb_hcd_submit_urb()` 即可异步提交，彻底解耦了“外设驱动”与“主机控制器硬件”，避免了 `M × N` 组合爆炸。

</details>

---

> 📚 **课程导航**：[上一课：06-2 块设备与 I/O 调度](./06-2-block-layer-bio-and-iosched.md) | [返回总目录](../../README.md) | [下一课：07-1 内核模块与热插拔](../ch07-modules/07-1-kernel-modules-and-hotplug.md)

# 零门槛本机用户态观察实验 (`examples/`)

本目录包含 **5 个纯用户态 C 验证小程序**，无需下载 Linux 内核源码、无需编译内核或启动 QEMU 虚拟机、无需 `root` 权限。它们全部使用标准 POSIX/Linux 系统调用与 `/proc` 接口，直观印证课程中讲解的 Linux 2.6 核心数据结构与设计机制。

## 一键编译与运行

在仓库根目录执行：

```bash
make -C examples test
```

或进入 `examples/` 目录后执行：

```bash
make all    # 编译所有程序到 examples/bin/
make test   # 依次运行全部 5 个观察实验并校验断言
make clean  # 清理编译产物
```

## 实验清单与课程对照

| 实验源码 | 对应课程 | 核心验证目标 |
| :--- | :--- | :--- |
| [ch00/intrusive_list.c](./ch00/intrusive_list.c) | [00-2 侵入式数据结构](../docs/ch00-onboarding/00-2-intrusive-data-structures.md) | 复刻 `offsetof`、`container_of`、`struct list_head` 与同一对象挂载双链表 |
| [ch02/fork_zombie_obs.c](./ch02/fork_zombie_obs.c) | [02-2 进程的诞生与消亡](../docs/ch02-process-and-sched/02-2-fork-exec-and-exit.md) | 观测 `fork()` 写时复制地址隔离与 `waitpid()` 前的短暂僵尸态 (`State: Z`) |
| [ch04/vma_and_pagefault.c](./ch04/vma_and_pagefault.c) | [04-1 进程虚拟地址空间](../docs/ch04-virtual-memory/04-1-mm-struct-and-vma.md) / [04-3 缺页异常](../docs/ch04-virtual-memory/04-3-page-fault-handler.md) | 对照 `/proc/self/maps` VMA 布局，并用 `getrusage()` 实测按需调页触发的 Minor Page Faults |
| [ch08/fd_file_inode_share.c](./ch08/fd_file_inode_share.c) | [08-1 VFS 四大天王](../docs/ch08-vfs/08-1-vfs-four-core-objects.md) | 对比 `dup()` 共享 `struct file`（偏移量联动）与独立 `open()` 共享 `struct inode` |
| [ch13/raw_syscall_obs.c](./ch13/raw_syscall_obs.c) | [13-1 跨越特权级高墙](../docs/ch13-system-calls/13-1-syscall-entry-and-dispatch.md) | 按系统调用号直接调用内核服务，观察 `-EBADF` 到 `errno` 的转换约定（可配合 `strace` 观察） |

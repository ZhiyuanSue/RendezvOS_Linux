# Linux 兼容层设计文档

在 **方案 A（混合内核）** 下，以 [`linux_layer/`](../../linux_layer/) / [`servers/`](../../servers/) 实现 Linux 语义；**不侵入 [`core/`](../../core/)**。

**Core 用法：** 只查 [`core/docs/v0.1/full/`](../../core/docs/v0.1/full/README.md)。  
**Core 钉扎：** 父仓 HEAD gitlink 仍是 `e7cdc09`；工作区 `core` 为 tag **`v0.1.2`**（`e4dbda9`）。其上小修见 `doc/ai/DECISIONS.md` / core evolution。改 core 须提案。钉扎合入由维护者提交。  
**仓库总入口：** [`doc/README.md`](../README.md)

---

## Live 文档逻辑（硬规则）

每份 **live 正文**必须落在下面 **恰好一类**。放不进去 → **归档或删除**（见 [`archive/README.md`](archive/README.md) §3）。

| 类 | 问题它回答 | 真源文件 |
|----|------------|----------|
| **N 导航** | 现在读哪、阶段到哪、下一刀是什么 | 本节下表 |
| **P 政策/架构** | 目标、边界、目录、数据模型、风格 | 本节下表 |
| **W 协议** | port 名、opcode、会合顺序 | [`protocols/`](protocols/README.md) |
| **L 活跃方案** | **尚未做完**的主线设计 | 盘/FAT 等 |
| **S 子系统状态** | 已落地多少、**还剩哪些缺口** | `*_STATUS` / VFS 演进 |
| **B 启动与测例** | rootfs、boot 叙事、用户测例怎么跑 | 本节下表 |
| **E 证据** | 双架构跑过什么（只追加） | verification log |

**不放进 live 的：** 完成报告、过时提案、bugfix 考古、已被协议/STATUS 取代的长设计评审 → [`archive/`](archive/README.md)（时间线 + 主题双索引）。

**`archive/` 内的相对链接不做维护**（历史快照，迁移动过目录后多数已失效）；要引用结论请引 live 正文，不要在 archive 正文里续链。修 live 文档时也不必顺带回填 archive。

根目录 3 行 `Moved` stub **不是** live 正文，只防断链。

---

## N — 导航

| 文档 | 职责 |
|------|------|
| [`NEXT_PLAN.md`](NEXT_PLAN.md) | **当前排队**（最短入口；下一刀 M3 其它） |
| [`PROGRESS.md`](PROGRESS.md) | 阶段总览、缺口索引、工作区盘点 |
| [`SYSCALLS.md`](SYSCALLS.md) | 分 Phase 的 syscall **目录/路线图**（当前刀看 NEXT_PLAN，不看本文顶栏旧日期） |

---

## P — 政策与架构

| 文档 | 职责 |
|------|------|
| [`GOALS_AND_CORE_CONTRACT.md`](GOALS_AND_CORE_CONTRACT.md) | 总目标、compat 政策、对 core 契约 |
| [`ARCHITECTURE.md`](ARCHITECTURE.md) | 分层、IPC vs 直调 core |
| [`MODEL_CORE_PRIMITIVES.md`](MODEL_CORE_PRIMITIVES.md) | **core 八族原语谱表 + 细粒度锁清单 + 能力缺口/已具备项**（`CLAUDE.md` §2.1 的明细附录；按需读） |
| [`MODEL_WAIT_POINTS.md`](MODEL_WAIT_POINTS.md) | ⚠️ **等待点标准搭法**：七件套零件表 + 现网六实现（挂在哪/谁投消息/兜底）+ 自查四问（`CLAUDE.md` §2.6 的明细附录；**写任何会阻塞的 syscall 前必读**） |
| [`CODE_STRUCTURE.md`](CODE_STRUCTURE.md) | 源码目录与模块职责 |
| [`DATA_MODEL.md`](DATA_MODEL.md) | 进程/线程/登记簿概念 |
| [`APPEND_HOOKS.md`](APPEND_HOOKS.md) | append 生命周期 hook |
| [`MM_AND_COW.md`](MM_AND_COW.md) | 兼容层虚存策略（radix/COW；机制细节在 core docs） |
| [`LINUX_COMPAT_CODING_STYLE.md`](LINUX_COMPAT_CODING_STYLE.md) | 编码规范 |
| [`FILE_LOADING.md`](FILE_LOADING.md) | page_slice 统一加载路径（跨 exec/VFS） |
| [`FD_TABLE.md`](FD_TABLE.md) | per-pid fd 表定稿 |
| [`STDIO_SHIM.md`](STDIO_SHIM.md) | console + fd0/1/2 语义 |

---

## W — 协议（`protocols/`）

权威 wire / 会合规则。入口：[`protocols/README.md`](protocols/README.md)。

含：`PORT_NAMING`、`IPC_RPC_FRAMEWORK`、`EXIT_CLEAN`、`WAIT_AND_SIGCHLD`、`VFS_SERVER_IPC`、`THREAD_AND_VSPACE`。  
（`protocols/IPC_CAPABILITIES.md` 仅为指回 core 的短 stub。）

信封/TLV：[`doc/ai/IPC_MESSAGE.md`](../ai/IPC_MESSAGE.md)。

---

## L — 活跃方案（未完成主线）

| [`IO_PERF_PLAN.md`](IO_PERF_PLAN.md) | I/O 性能主线（S1 批量化 / S2 中断合流 / S3 / S4）：**S2 代码已就位待验证门，S1 已设计未实施，S3 未开始，S4 冻结** |

新开大主线时：新开一篇 L 类方案，并在 `NEXT_PLAN` / `PROGRESS` 挂链；**不要**把已完成方案留在 L。mount M0–M3 已归档 [`archive/MOUNT_PLAN.md`](archive/MOUNT_PLAN.md)。

---

## S — 子系统状态（仍有缺口或持续演进）

| 文档 | 职责 |
|------|------|
| [`SIGNAL_IMPLEMENTATION_STATUS.md`](SIGNAL_IMPLEMENTATION_STATUS.md) | 信号：已实现 / 缺口 |
| [`SIGNAL_DELIVERY_TRAP_PATHS.md`](SIGNAL_DELIVERY_TRAP_PATHS.md) | 信号投递与 trap 返回（实施指南） |
| [`EXECVE_IMPLEMENTATION_STATUS.md`](EXECVE_IMPLEMENTATION_STATUS.md) | execve 缺口（envp/de_thread 等） |
| [`SYSCALL_USER_RETURN_AND_EXECVE.md`](SYSCALL_USER_RETURN_AND_EXECVE.md) | Path A 返回与 exec 接线 |
| [`VFS_ARCHITECTURE.md`](VFS_ARCHITECTURE.md) | VFS 分层原则 |
| [`VFS_IMPLEMENTATION_STATUS.md`](VFS_IMPLEMENTATION_STATUS.md) | VFS live 文件/RPC 索引 |
| [`VFS_EVOLUTION.md`](VFS_EVOLUTION.md) | VFS **待办**真源 |
| [`RAMFS_AND_VFS_STORAGE.md`](RAMFS_AND_VFS_STORAGE.md) | ramfs/存储后端笔记 |

缺口已清空且无演进条目的 status → 迁 archive，只留协议或 PROGRESS 一行。

---

## B — 启动与测例

| 文档 | 职责 |
|------|------|
| [`BOOT_PATH_EVOLUTION.md`](BOOT_PATH_EVOLUTION.md) | 启动路径**为何长这样**（叙事） |
| [`INITRAMFS_PLAN.md`](INITRAMFS_PLAN.md) | cpio initramfs 方案定稿 |
| [`ROOTFS.md`](ROOTFS.md) | `rootfs/` 目录与 Git 策略 |
| [`USER_TESTS.md`](USER_TESTS.md) | 用户态测例编排 |

---

## E — 证据

| 文档 | 职责 |
|------|------|
| [`CROSS_ARCH_VERIFICATION_LOG.md`](CROSS_ARCH_VERIFICATION_LOG.md) | 双架构配对验证（**只追加**） |

---

## Redirect stubs（非 live）

根上 `Moved` → `protocols/` 或 `archive/`：  
`PORT_NAMING`、`IPC_RPC_FRAMEWORK`、`EXIT_CLEAN_PROTOCOL`、`VFS_SERVER_IPC`、`IPC_CAPABILITIES`、`DIRECTORY_PHASE`、`CORE_MODIFICATION_*`、`BUGFIX_*`、`COPY_VSPACE_DESIGN`、`IPC_BASED_SIGNAL_DESIGN`、`TIME_SUBSYSTEM_PLAN`、`WAIT4_IMPLEMENTATION_STATUS`、`VFS_DYNAMIC_STORAGE`、`DISK_FAT32_PLAN`、`MOUNT_PLAN` 等。

---

## 协作

- [`doc/ai/INVARIANTS.md`](../ai/INVARIANTS.md) · [`AI_CHECKLIST.md`](../ai/AI_CHECKLIST.md) · [`DECISIONS.md`](../ai/DECISIONS.md)

## 一致性

1. 虚存：Radix 真源（`MM_AND_COW.md`）。  
2. 热路径能直调 core 则直调；全局序列化才用 server。  
3. 盘 I/O 已归档：`archive/DISK_FAT32_PLAN`；live 分层 `protocols/FAT32_FSM` / `BLKDEV_FSM`。mount 模型已归档：`archive/MOUNT_PLAN`；listen 名见 `protocols/PORT_NAMING`。

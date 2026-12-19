# Linux compat — 归档区

> **Purpose**: 已关闭的阶段报告、过时提案、完成报告、旧 bug 笔记。  
> **规则**: **不指导新实现**。Live 真源见 [`../README.md`](../README.md)。  
> **索引用法**: 先按 **时间线** 找「什么时候关掉的」；再按 **主题** 找「同类材料」。

根目录同名文件若为 3 行 `Moved` stub，点进来即可。

---

## 1. 时间线（主索引）

### 2026-04 — Phase 1 收尾

| 文件 | 当时关掉什么 |
|------|----------------|
| `PHASE1_SUMMARY.md` | Phase 1 完成报告 |
| `WAIT4_IMPLEMENTATION_STATUS.md` | wait4 完成报告（协议已迁 `protocols/EXIT_CLEAN` / `WAIT_AND_SIGCHLD`） |
| `COPY_VSPACE_DESIGN.md` | fork 复制地址空间早期提案（`clone_vspace` 已落地） |

### 2026-05 — Phase 2 信号

| 文件 | 当时关掉什么 |
|------|----------------|
| `PHASE2_SUMMARY.md` / `PHASE2A_COMPLETION_REPORT.md` / `PHASE2B_SIGNAL_ANALYSIS.md` | Phase 2 阶段报告与分析 |
| `SIGNAL_FEASIBILITY_ANALYSIS.md` / `SIGNAL_STACK_DESIGN.md` / `USER_PAYLOAD_SIGNAL_ANALYSIS.md` | 信号可行性 / 栈 / payload 早期稿 |
| `IPC_BASED_SIGNAL_DESIGN.md` | IPC 辅助信号设计评审（实施以 trap 路径 + status 为准） |

### 2026-06 — Time 基线

| 文件 | 当时关掉什么 |
|------|----------------|
| `TIME_SUBSYSTEM_PLAN.md` | 时间子系统计划全文（基线已落地；polish 见 PROGRESS §P4） |

### 2026-07 — VFS / 目录 / brk hook

| 文件 | 当时关掉什么 |
|------|----------------|
| `DIRECTORY_PHASE.md` | chdir/openat/getdents 方案（已落地） |
| `CORE_MODIFICATION_BRK_FIX.md` | 旧 brk/elf_init 传参提案（→ APPEND_HOOKS） |
| `VFS_DYNAMIC_STORAGE.md` | page_slice 可增长表 S0–S3 落地说明 |
| `BUGFIX_MAP_INTERMEDIATE_PTE_FLAGS.md` / `BUGFIX_FORK_SYSCALL_STALE_USER_CONTEXT.md` | 历史 bugfix 笔记 |

### 2026-08 — Busybox 妥协账关闭

| 文件 | 当时关掉什么 |
|------|----------------|
| `BUSYBOX_BOOT_DEFERRALS.md` | busybox bring-up 妥协清单（已关闭） |

### 更早 / 杂项

| 文件 | 说明 |
|------|------|
| `EXECVE_ARCHITECTURE_ANALYSIS.md` | 早期 exec 分析 → `SYSCALL_USER_RETURN_AND_EXECVE.md` |
| `CODE_STYLE_ISSUES.md` | → `LINUX_COMPAT_CODING_STYLE.md` |
| `IPC_CAPABILITIES.md` | 旧副本；能力说明指回 core / `protocols/` stub |
| `CORE_MODIFICATION_STRATEGY.md` | 旧「可改 core」策略 → `GOALS_AND_CORE_CONTRACT.md` |

### 2026-12-15 — 文档整理批次

本批把「基线已完成却仍占 live」的完成报告/过时提案迁入本目录，并建立本双索引。

### 2026-12-19 — 盘 I/O 主线关闭

| 文件 | 当时关掉什么 |
|------|----------------|
| `DISK_FAT32_PLAN.md` | D0–D3 + FAT 步进 FSM + 可写；live 分层 → `protocols/FAT32_FSM` / `BLKDEV_FSM` |

### 2026-12-19 — mount 模型关闭

| 文件 | 当时关掉什么 |
|------|----------------|
| `MOUNT_PLAN.md` | M0–M3：mount 表路由、source、按设备 blk/FAT、双盘；pivot `/` 仍后置 |

---

## 2. 主题（辅索引）

| 主题 | 归档文件 |
|------|----------|
| **进程 / wait / exit** | `PHASE1_SUMMARY`, `WAIT4_IMPLEMENTATION_STATUS`, `COPY_VSPACE_DESIGN` |
| **信号** | `PHASE2*`, `SIGNAL_*`, `IPC_BASED_SIGNAL_DESIGN`, `USER_PAYLOAD_SIGNAL_ANALYSIS` |
| **时间** | `TIME_SUBSYSTEM_PLAN` |
| **VFS / 启动** | `DIRECTORY_PHASE`, `VFS_DYNAMIC_STORAGE`, `BUSYBOX_BOOT_DEFERRALS` |
| **盘 / FAT / mount** | `DISK_FAT32_PLAN`, `MOUNT_PLAN` |
| **MM / fork ctx** | `BUGFIX_*`, `COPY_VSPACE_DESIGN`, `CORE_MODIFICATION_BRK_FIX` |
| **改 core 提案** | `CORE_MODIFICATION_STRATEGY`, `CORE_MODIFICATION_BRK_FIX` |
| **风格** | `CODE_STYLE_ISSUES` |

---

## 3. 何时再归档

Live 文档若满足任一条件，应迁入此处并留 stub：

1. 文首已写「已完成 / 已废弃 / 过时」，且另有 live 真源；或  
2. 纯完成报告，缺口已并入 `PROGRESS` / `*_IMPLEMENTATION_STATUS` / `protocols/`；或  
3. 早期设计提案，代码已按另一文档落地。

# Linux 兼容层 — 进展与追溯索引

> **Purpose**: 单一入口，把 **路线图 → 实现状态 → 验证证据 → 决策** 串起来。  
> **Last updated**: 2026-12-19（mount M0–M3 按设备实例 + 双盘；x86_64 + aarch64 `run_all` 53/53，`SERVER_UT` 103/103）

---

## 1. 文档怎么读（追溯链）

```text
SYSCALLS.md              阶段路线图（只看未来 + 顶表）
    ↓
PROGRESS.md (本文)       当前阶段、缺口汇总、下一步、§8 工作区盘点
    ↓
*_IMPLEMENTATION_STATUS  各子系统 live 状态（signal / wait / execve / time）
    ↓
CROSS_ARCH_VERIFICATION_LOG.md   配对运行证据（append-only）
    ↓
doc/ai/DECISIONS.md      非显然设计选择（ADR-lite）
```

**规则**

- 测例数字、stdout 细节 → **verification log**，不写进 roadmap。
- 实现细节 / 已知 gap → **status 文档**，roadmap 只写阶段目标。
- 历史阶段报告 → [`archive/README.md`](archive/README.md)（只读，指标可能过时）。
- 启动路径**怎么演进到今天** → [`BOOT_PATH_EVOLUTION.md`](BOOT_PATH_EVOLUTION.md)。
- busybox 之后的下一步 → [`NEXT_PLAN.md`](NEXT_PLAN.md)。
- ~~busybox 妥协 live 清单~~ → [`archive/BUSYBOX_BOOT_DEFERRALS.md`](archive/BUSYBOX_BOOT_DEFERRALS.md)（**已归档**）。
- **未提交工作区** → 本文 **§8**（提交前以 `git status` 为准）。

---

## 2. 阶段总览（与代码核对）

| 阶段 | 状态 | 目标 | 状态文档 |
|------|------|------|----------|
| **0** | ✅ | syscall 框架 | — |
| **1** | ✅ | fork/exit/wait/brk/mmap | [`archive/PHASE1_SUMMARY.md`](archive/PHASE1_SUMMARY.md) |
| **2A–2D** | ✅ | clone + 信号 + 缺页 SIGSEGV | [`SIGNAL_IMPLEMENTATION_STATUS.md`](SIGNAL_IMPLEMENTATION_STATUS.md)；wait 协议 [`protocols/WAIT_AND_SIGCHLD.md`](protocols/WAIT_AND_SIGCHLD.md) |
| **2E** | ✅ | sigaltstack / SA_ONSTACK (#21) | 2026-06 gate #21 PASS |
| **3** | ⚠️ **够用 / 有债** | execve（VFS 路径 + PID1 `replace_image`；envp/de_thread 仍缺） | [`EXECVE_IMPLEMENTATION_STATUS.md`](EXECVE_IMPLEMENTATION_STATUS.md) |
| **3.5** | ✅ | time 子系统 | 设计归档 [`archive/TIME_SUBSYSTEM_PLAN.md`](archive/TIME_SUBSYSTEM_PLAN.md)；polish → §P4 |
| **4** | ✅ **busybox 基线** | VFS + initramfs + 动态表 + cd/leaf RPC | [`VFS_IMPLEMENTATION_STATUS.md`](VFS_IMPLEMENTATION_STATUS.md) · 演进 [`VFS_EVOLUTION.md`](VFS_EVOLUTION.md) |
| **5** | 🔧 **进行中** | M3：futex ✅；盘：**D0–D3 ✅** + FAT **步进 FSM ✅** + **可写 ✅**；mount **M0–M3 ✅**（按设备实例 + 双盘） | [`archive/MOUNT_PLAN.md`](archive/MOUNT_PLAN.md) · [`archive/DISK_FAT32_PLAN.md`](archive/DISK_FAT32_PLAN.md) · [`NEXT_PLAN.md`](NEXT_PLAN.md) |

**里程碑（GOALS）**：[`GOALS_AND_CORE_CONTRACT.md`](GOALS_AND_CORE_CONTRACT.md) **M2** 已达成；**M3** 进行中（futex 可用；pthread/动态链接仍远）。

**core 钉扎**: 父仓 HEAD gitlink 仍是 **`e7cdc09`**。工作区 `core` 为 tag **`v0.1.2`**（`e4dbda9`）。机制以 `core/docs/v0.1/full/` 为准；远期项见 `core/docs/v0.1/evolution/TODO.md`（**改 core 须提案**）。v0.1.0 起已有 **E13 FPU/向量上下文**、**E14 `rand64`**——勿再按旧笔记假设「无 FPU / 无随机」。钉扎合入由维护者提交。

**Gate**

| 证据 | 结果 |
|------|------|
| Cross-arch harness（正式） | 2026-07-09 x86_64 + aarch64 **52/52** → [`CROSS_ARCH_VERIFICATION_LOG.md`](CROSS_ARCH_VERIFICATION_LOG.md) |
| busybox `run_all`（**盘上** `/disk/tests`） | 2026-12-18 x86_64 + aarch64 **`pass=53 fail=0`**（默认 `CMDLINE=sh /disk/tests/run_all.sh`，SMP=4；FAT 可写之后） |
| Server UT（`SERVER_UT=1`） | 2026-12-18 x86_64 + aarch64 **`pass=93 fail=0 skip=6`**，FAT CREATE/WRITE/TRUNC/UNLINK/MKDIR PASS |

**RPC 运行时（现行）**: blk / fat / vfs = **`ipc_fsm_*` 控制+数据**（协议见 `*_FSM.md`）；无等待 leaf（cpio/ramfs）= `ipc_rpc_coop_server_loop`；clean = `ipc_server_coop_loop`。权威：[`protocols/FSM_SERVER.md`](protocols/FSM_SERVER.md) · [`protocols/IPC_RPC_FRAMEWORK.md`](protocols/IPC_RPC_FRAMEWORK.md)。

---

## 3. 当前缺口（按优先级，对代码）

### 已关闭（勿再当 P0）

| 项 | 状态 |
|----|------|
| #49 wait stdout / SIGCHLD | ✅ |
| busybox bring-up + 妥协账 | ✅ → [`archive/BUSYBOX_BOOT_DEFERRALS.md`](archive/BUSYBOX_BOOT_DEFERRALS.md) |
| VFS cd + leaf coop + nest `@n` reply transfer | ✅ |
| Phase 4 bootstrap / 目录 syscall / 动态表 | ✅（演进项不挡 gate） |

### P1 — Phase 3 残留（不挡 `run_all`）

| 项 | 代码事实 | 优先级说明 |
|----|----------|------------|
| `user_envp` | `sys_execve` 里 `(void)user_envp`；栈上 envp 仅 NULL 终止 | 小改；有依赖 env 的程序再做 |
| auxv | ✅ `AT_PHDR`…`AT_HWCAP`/`AT_RANDOM`/`AT_EXECFN`（`linux_exec_stack.c`） | 勿再标「auxv ❌」 |
| post-exec reset | `linux_exec_reset_proc_state` → signal caught→DFL + fs reset + brk；SIG_IGN 保留 | ⚠️ 够 busybox；非「完全未做」 |
| `de_thread` | **无**；多线程进程 exec 不安全 | 政策债（[`GOALS` §3.1](GOALS_AND_CORE_CONTRACT.md)）；**无测例阻塞则勿插队** |
| shebang / `PT_INTERP` | ❌ | 属 M3/动态链接；非 Phase 4 阻塞 |

详见 [`EXECVE_IMPLEMENTATION_STATUS.md`](EXECVE_IMPLEMENTATION_STATUS.md)。

### P2 — VFS 演进（可选，见 EVOLUTION）

busybox 已用路径齐。lookup 只走 mount 表；`source` 选实例；按设备 blk/FAT；双盘。其它：`/dev/*`、statx、symlink、readdir/tombstone、O_DIRECT、pivot `/`。权威：[`VFS_ARCHITECTURE.md`](VFS_ARCHITECTURE.md) · [`VFS_EVOLUTION.md`](VFS_EVOLUTION.md)。

### P3 — Phase 5 / M3（盘主线已闭环；其它仍开）

**盘 D0–D3 ✅**（2026-12-15）+ **FAT 步进 FSM ✅** + **FAT 可写 ✅**（2026-12-18）：VFS → nest → FAT → nest → Blk → virtio；测例在 `disk.img`；默认 `CMDLINE=sh /disk/tests/run_all.sh`。方案已归档：[`archive/DISK_FAT32_PLAN.md`](archive/DISK_FAT32_PLAN.md)。live 分层：[`protocols/FAT32_FSM.md`](protocols/FAT32_FSM.md) / [`protocols/BLKDEV_FSM.md`](protocols/BLKDEV_FSM.md)。mount 方案已归档 [`archive/MOUNT_PLAN.md`](archive/MOUNT_PLAN.md)。剩余盘债：pivot `/` 到盘、FAT `RENAME`/`LINK`、后置设备。

对照 `syscall_entry.c`（已接线 ≠ 完整语义；**不挡盘主线**）：

| 已有（勿写进「待做 Phase 5」） | 仍缺 / stub |
|------------------------------|-------------|
| `pipe`/`pipe2`、多数 FS、`poll`/`fcntl` | **`socket` / `socketpair`**：仅有 NR，无 `sys_*` |
| `prlimit64` stub；futex PRIVATE WAIT/WAKE/**timeout** ✅ | futex shared/requeue |
| uid/gid get/set；`clear_tid`→wake | shm/msgq、动态链接/`PT_INTERP` |
| `getrandom`；`rseq`→ENOSYS | 交互 console / UART server（额外项） |

### P4 — time polish

| 项 | 状态 |
|----|------|
| gettimeofday / nanosleep / clock_gettime / uname | ✅ |
| `times` 真实 CPU 时间 | stub |
| `settimeofday` / vDSO | 可选 / 暂缓 |

---

## 4. 推荐实施顺序（maintainer）

```text
✅ busybox + RPC + futex；✅ D0–D3 盘（FAT nest FSM + 步进解析 + /disk run_all）
下一刀 → NEXT_PLAN.md：M3 其它（socket / 动态链接 / futex shared）
其后：M3 其它
后置：pivot `/` 到盘、swap、其它 virtio 设备、AHCI/NVMe、MSI
```

---

## 5. 各子系统文档索引

| 子系统 | 设计 | 状态 | 验证 |
|--------|------|------|------|
| Signal | [`SIGNAL_DELIVERY_TRAP_PATHS.md`](SIGNAL_DELIVERY_TRAP_PATHS.md) | [`SIGNAL_IMPLEMENTATION_STATUS.md`](SIGNAL_IMPLEMENTATION_STATUS.md) | log §2026-06-13 |
| Wait | [`protocols/EXIT_CLEAN.md`](protocols/EXIT_CLEAN.md) · [`protocols/WAIT_AND_SIGCHLD.md`](protocols/WAIT_AND_SIGCHLD.md) | 完成报告 → archive | log §#49 |
| Exec | [`SYSCALL_USER_RETURN_AND_EXECVE.md`](SYSCALL_USER_RETURN_AND_EXECVE.md) | [`EXECVE_IMPLEMENTATION_STATUS.md`](EXECVE_IMPLEMENTATION_STATUS.md) | log §2026-07-09 #8；busybox PID1 |
| Time | [`archive/TIME_SUBSYSTEM_PLAN.md`](archive/TIME_SUBSYSTEM_PLAN.md) | §P4 polish | #16–#20 |
| VFS | [`VFS_ARCHITECTURE.md`](VFS_ARCHITECTURE.md) | [`VFS_IMPLEMENTATION_STATUS.md`](VFS_IMPLEMENTATION_STATUS.md) · [`VFS_EVOLUTION.md`](VFS_EVOLUTION.md) | busybox gate |
| Busybox / boot | [`BOOT_PATH_EVOLUTION.md`](BOOT_PATH_EVOLUTION.md) | [`NEXT_PLAN.md`](NEXT_PLAN.md) | 盘上 `run_all` **53/53**（x86_64 + aarch64，2026-12-18） |
| Disk / virtio | [`archive/DISK_FAT32_PLAN.md`](archive/DISK_FAT32_PLAN.md) | [`protocols/FAT32_FSM.md`](protocols/FAT32_FSM.md) · [`protocols/BLKDEV_FSM.md`](protocols/BLKDEV_FSM.md) | x86_64 + aarch64 `/disk` `pass=53 fail=0` |
| Mount / 后端 | [`archive/MOUNT_PLAN.md`](archive/MOUNT_PLAN.md) | M0–M3 ✅ | x86_64 + aarch64 `run_all` 53/53；`SERVER_UT` 103/103 |
| futex | DECISIONS 2026-12-03 | `linux_layer/sync/sys_futex.c` | `test_futex_basic` PASS |
| IPC RPC | [`protocols/IPC_RPC_FRAMEWORK.md`](protocols/IPC_RPC_FRAMEWORK.md) | 三形态 ✅ | — |
| MM | [`MM_AND_COW.md`](MM_AND_COW.md) | Phase 1 + radix | #35 brk 等 |

---

## 6. 已归档 / 勿作 live 真源

- [`archive/BUSYBOX_BOOT_DEFERRALS.md`](archive/BUSYBOX_BOOT_DEFERRALS.md) — busybox 妥协账（**已关闭**）
- [`doc/ai/SYSCALL_IMPLEMENTATION_STATUS.md`](../ai/SYSCALL_IMPLEMENTATION_STATUS.md) — 2026-04，**过时**
- [`doc/ai/SYSCALL_QUICK_REFERENCE.md`](../ai/SYSCALL_QUICK_REFERENCE.md) — 部分过时
- [`archive/PHASE2_SUMMARY.md`](archive/PHASE2_SUMMARY.md) — 16/16 ≠ 当前 52/52
- 完成报告 / 过时提案 / 旧设计：见 [`archive/README.md`](archive/README.md)（时间线 + 主题）

---

## 7. 更新 checklist（每次 gate 后）

- [ ] 更新对应 `*_IMPLEMENTATION_STATUS.md`
- [ ] 在 `CROSS_ARCH_VERIFICATION_LOG.md` **追加**一节
- [ ] 非显然改动 → `doc/ai/DECISIONS.md`
- [ ] 合并后 → `doc/ai/ASSIST_HISTORY.md`
- [ ] 本文 §2–§3、**§8** 与 [`NEXT_PLAN.md`](NEXT_PLAN.md)
- [ ] `core/` gitlink 与维护者选定的 tag 一致（工作区现为 `v0.1.2`）；勿把上层 CMDLINE 策略写进 core

---

## 8. 工作区盘点（以 `git status` 为准）

| 主题 | 要点 |
|------|------|
| **core** | HEAD gitlink **`e7cdc09`**；工作区 **`v0.1.2`**（`e4dbda9`），未由本批提交钉扎 |
| **盘/FAT** | **D0–D3 ✅** + blk/fat/vfs `ipc_fsm_*` + **FAT 步进 FSM** + **FAT 可写**；方案已归档 `archive/DISK_FAT32_PLAN.md`；测例在 `disk.img`→`/disk/tests` |
| **mount** | M0–M3 落地：mount 表路由、source、按设备 blk/FAT、umount 停无引用 FAT、双盘 |
| 验证 | 2026-12-19 x86_64 + aarch64 盘上 **`pass=53 fail=0`**；`SERVER_UT=1` **`pass=103 fail=0 skip=0`** |

**下一刀**：见 [`NEXT_PLAN.md`](NEXT_PLAN.md)（M3 其它）。

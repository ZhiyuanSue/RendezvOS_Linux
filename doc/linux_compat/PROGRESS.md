# Linux 兼容层 — 进展与追溯索引

> **Purpose**: 单一入口，把 **路线图 → 实现状态 → 验证证据 → 决策** 串起来。  
> **Last updated**: 2026-12-03（按 **core `v0.1.0`** + 现行代码核对；见 [`NEXT_PLAN.md`](NEXT_PLAN.md)）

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
| **2A–2D** | ✅ | clone + 信号 + 缺页 SIGSEGV | [`SIGNAL_IMPLEMENTATION_STATUS.md`](SIGNAL_IMPLEMENTATION_STATUS.md), [`WAIT4_IMPLEMENTATION_STATUS.md`](WAIT4_IMPLEMENTATION_STATUS.md) |
| **2E** | ✅ | sigaltstack / SA_ONSTACK (#21) | 2026-06 gate #21 PASS |
| **3** | ⚠️ **够用 / 有债** | execve（VFS 路径 + PID1 `replace_image`；envp/de_thread 仍缺） | [`EXECVE_IMPLEMENTATION_STATUS.md`](EXECVE_IMPLEMENTATION_STATUS.md) |
| **3.5** | ✅ | time 子系统 | [`TIME_SUBSYSTEM_PLAN.md`](TIME_SUBSYSTEM_PLAN.md) |
| **4** | ✅ **busybox 基线** | VFS + initramfs + 动态表 + cd/leaf RPC | [`VFS_IMPLEMENTATION_STATUS.md`](VFS_IMPLEMENTATION_STATUS.md) · 演进 [`VFS_EVOLUTION.md`](VFS_EVOLUTION.md) |
| **5** | 📋 **主线下一阶段** | 测例驱动：socket / futex 等（**不是**「rlimit/pipe 还没做」） | [`SYSCALLS.md`](SYSCALLS.md) · [`NEXT_PLAN.md`](NEXT_PLAN.md) |

**里程碑（GOALS）**：[`GOALS_AND_CORE_CONTRACT.md`](GOALS_AND_CORE_CONTRACT.md) **M2**（exec + initramfs/VFS + 基本 shell）在 busybox/`run_all` 意义上已达成；下一档是 **M3**（动态链接 / pthread / futex 类）。

**core 钉扎**: submodule **`v0.1.0`**（`c692cdb`）。机制以 `core/docs/v0.1/full/` 为准；远期项见 `core/docs/v0.1/evolution/TODO.md`（**改 core 须提案**）。v0.1.0 内 **E13 FPU/向量上下文已做**、**E14 `rand64` 已做**——勿再按旧笔记假设「无 FPU / 无随机」。

**Gate**

| 证据 | 结果 |
|------|------|
| Cross-arch harness（正式） | 2026-07-09 x86_64 + aarch64 **52/52** → [`CROSS_ARCH_VERIFICATION_LOG.md`](CROSS_ARCH_VERIFICATION_LOG.md) |
| busybox `run_all`（工作区） | x86_64 **`pass=52 fail=0`**（含 RPC cd 整理后复跑）；aarch64 多核墙钟偏 idle×QEMU → 日常 `SMP=1` |

**RPC 运行时（现行）**: VFS = **control+data**（`ipc_rpc_cd_*` + `ipc_system_deliver_to`）；leaf backends = `ipc_rpc_coop_server_loop`；clean = `ipc_server_coop_loop`。权威：[`protocols/IPC_RPC_FRAMEWORK.md`](protocols/IPC_RPC_FRAMEWORK.md)。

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

busybox 已用路径齐；剩余多为：`/dev/*`、mount 真切换后端、statx、symlink、readdir/tombstone、O_DIRECT 等。权威：[`VFS_EVOLUTION.md`](VFS_EVOLUTION.md)。

### P3 — Phase 5 / M3（**主线空白**）

对照 `syscall_entry.c`（已接线 ≠ 完整语义）：

| 已有（勿写进「待做 Phase 5」） | 仍缺 / stub |
|------------------------------|-------------|
| `pipe`/`pipe2`、多数 FS、`poll`/`fcntl` | **`socket` / `socketpair`**：仅有 NR，无 `sys_*` |
| `prlimit64`（查询默认 + set 基本 no-op） | **futex**（仅 tid/robust 挂钩，无完整 wait/wake） |
| uid/gid get/set 接线 | shm/msgq、动态链接/`PT_INTERP` |
| `getrandom`、`rseq`→ENOSYS | 交互 console / UART server（额外项） |

### P4 — time polish

| 项 | 状态 |
|----|------|
| gettimeofday / nanosleep / clock_gettime / uname | ✅ |
| `times` 真实 CPU 时间 | stub |
| `settimeofday` / vDSO | 可选 / 暂缓 |

---

## 4. 推荐实施顺序（maintainer）

```text
✅ busybox + RPC 三形态 + core v0.1.0 钉扎
下一刀 → NEXT_PLAN.md：
  1. 测例/工作负载驱动进入 M3/Phase 5（典型：futex 或 socket；勿按清单扫）
  2. Phase 3 债（envp / de_thread）仅在测例或目标程序卡住时做
  3. VFS 演进按 EVOLUTION，不挡主线
  4. uart_server：额外项；动 core 先提案（evolution E9 等）
```

---

## 5. 各子系统文档索引

| 子系统 | 设计 | 状态 | 验证 |
|--------|------|------|------|
| Signal | [`SIGNAL_DELIVERY_TRAP_PATHS.md`](SIGNAL_DELIVERY_TRAP_PATHS.md) | [`SIGNAL_IMPLEMENTATION_STATUS.md`](SIGNAL_IMPLEMENTATION_STATUS.md) | log §2026-06-13 |
| Wait | [`DATA_MODEL.md`](DATA_MODEL.md) | [`WAIT4_IMPLEMENTATION_STATUS.md`](WAIT4_IMPLEMENTATION_STATUS.md) | log §#49 |
| Exec | [`SYSCALL_USER_RETURN_AND_EXECVE.md`](SYSCALL_USER_RETURN_AND_EXECVE.md) | [`EXECVE_IMPLEMENTATION_STATUS.md`](EXECVE_IMPLEMENTATION_STATUS.md) | log §2026-07-09 #8；busybox PID1 |
| Time | [`TIME_SUBSYSTEM_PLAN.md`](TIME_SUBSYSTEM_PLAN.md) | §0 checklist | #16–#20 |
| VFS | [`VFS_ARCHITECTURE.md`](VFS_ARCHITECTURE.md) · [`VFS_DYNAMIC_STORAGE.md`](VFS_DYNAMIC_STORAGE.md) | [`VFS_IMPLEMENTATION_STATUS.md`](VFS_IMPLEMENTATION_STATUS.md) · [`VFS_EVOLUTION.md`](VFS_EVOLUTION.md) | busybox gate 52/52 |
| Busybox / boot | [`BOOT_PATH_EVOLUTION.md`](BOOT_PATH_EVOLUTION.md) | [`NEXT_PLAN.md`](NEXT_PLAN.md) | x86 `run_all` 52/52 |
| IPC RPC | [`protocols/IPC_RPC_FRAMEWORK.md`](protocols/IPC_RPC_FRAMEWORK.md) | 三形态 ✅ | — |
| MM | [`MM_AND_COW.md`](MM_AND_COW.md) | Phase 1 + radix | #35 brk 等 |

---

## 6. 已归档 / 勿作 live 真源

- [`archive/BUSYBOX_BOOT_DEFERRALS.md`](archive/BUSYBOX_BOOT_DEFERRALS.md) — busybox 妥协账（**已关闭**）
- [`doc/ai/SYSCALL_IMPLEMENTATION_STATUS.md`](../ai/SYSCALL_IMPLEMENTATION_STATUS.md) — 2026-04，**过时**
- [`doc/ai/SYSCALL_QUICK_REFERENCE.md`](../ai/SYSCALL_QUICK_REFERENCE.md) — 部分过时
- [`archive/PHASE2_SUMMARY.md`](archive/PHASE2_SUMMARY.md) — 16/16 ≠ 当前 52/52
- [`DIRECTORY_PHASE.md`](DIRECTORY_PHASE.md) — chdir/openat/getdents **目标已落地**；细节以 VFS status / EVOLUTION 为准

---

## 7. 更新 checklist（每次 gate 后）

- [ ] 更新对应 `*_IMPLEMENTATION_STATUS.md`
- [ ] 在 `CROSS_ARCH_VERIFICATION_LOG.md` **追加**一节
- [ ] 非显然改动 → `doc/ai/DECISIONS.md`
- [ ] 合并后 → `doc/ai/ASSIST_HISTORY.md`
- [ ] 本文 §2–§3、**§8** 与 [`NEXT_PLAN.md`](NEXT_PLAN.md)
- [ ] `core/` gitlink 与 tag `v0.1.0` 一致；勿把上层 CMDLINE 策略写进 core

---

## 8. 工作区盘点（未提交；以 `git status` 为准）

| 主题 | 要点 |
|------|------|
| **core gitlink** | 指向 **`v0.1.0` / `c692cdb`**（父仓 `M core` 若未提交则他人仍可能旧指针） |
| RPC / servers | cd VFS + leaf coop + clean one-way；文档已对齐 |
| 文档 | 本文 / NEXT_PLAN / SYSCALLS / EXECVE status 按代码重核 |
| 验证 | x86_64 `run_all` **`pass=52 fail=0`**（RPC 整理后） |

**下一刀**：[`NEXT_PLAN.md`](NEXT_PLAN.md) §2。

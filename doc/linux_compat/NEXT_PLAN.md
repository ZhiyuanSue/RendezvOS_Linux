# 下一步计划（对照 core v0.1.0 + 现行代码）

> **Status**: live  
> **Date**: 2026-12-03  
> **前提**: busybox `/init` + `run_all` 为日常 gate；RPC 三形态已落地；**core 钉扎 `v0.1.0`（`c692cdb`）**。  
> **相关**: [`PROGRESS.md`](PROGRESS.md) · [`GOALS_AND_CORE_CONTRACT.md`](GOALS_AND_CORE_CONTRACT.md) · [`SYSCALLS.md`](SYSCALLS.md) · `core/docs/v0.1/evolution/TODO.md`

---

## 0. 阶段结论（事实，非愿望）

| 项 | 结论 |
|----|------|
| busybox bring-up | **关闭**（路径：`linux_boot` → `/init` → `sh /tests/run_all.sh`） |
| Phase 4 VFS 基线 | **够用**：initramfs、open/read/…、pipe、目录类、动态表、cd+leaf RPC |
| Phase 3 execve | **够用有债**：VFS ELF + argv + auxv + PID1；**envp 忽略**；**无 de_thread**；无 shebang/`PT_INTERP` |
| Phase 5 / M3 | **主线下一阶段**：`syscall_entry` 里 **无** `socket`；**无**完整 futex；`prlimit64`/`pipe` **已有**（勿再当「待做代表项」） |
| core | **`v0.1.0` 机制冻结**；compat 只用已有原语（含 `ipc_system_deliver_to`）。E13 FPU、E14 rand **已在 tag 内**；E9 console-server 等仍属 evolution |
| UART / 交互 console | **额外项**，不挡 52/52 |

---

## 1. 工作区 vs 已钉扎（整理用）

| 区域 | 事实 |
|------|------|
| `core/` submodule | 应落在 **`v0.1.0`**；父仓 gitlink 未提交时以 `git submodule status` / `git -C core describe` 为准 |
| RPC + VFS/clean servers | 三形态已对齐；见 [`protocols/IPC_RPC_FRAMEWORK.md`](protocols/IPC_RPC_FRAMEWORK.md) |
| CMDLINE | **上层** Makefile 注入；core 只提供空默认机制——**已定**，勿再议「写进 core Makefile」 |

---

## 2. 推荐下一波（按实际缺口排序）

按需取用；**以测例/目标程序卡住点选刀**，不要按 Phase 编号扫清单。

| 序 | 项 | 何时做 | 说明 |
|----|-----|--------|------|
| **A** | **M3 / Phase 5 能力** | **默认主线** | 优先：阻塞下一工作负载的 ENOSYS（常见候选 **futex** 或 **socket**）。pipe/prlimit **不算**本阶段代表缺口 |
| **B** | **Phase 3 债** | 测例或程序需要时 | `envp`（小）；`de_thread`（多线程 exec，政策见 GOALS §3.1）——**当前无 `run_all` 失败驱动则勿插队** |
| **C** | **VFS 演进** | 功能缺才动 | `/dev/*`、mount 后端切换、statx、symlink… → [`VFS_EVOLUTION.md`](VFS_EVOLUTION.md) |
| **D** | **aarch64 日常** | 习惯 | 多核慢偏 idle×QEMU；日常 `SMP=1`；core WFI 另案（提案） |
| **E** | **构建妥协** | 需要动态链接时 | static busybox / 关 `tc` 等 |

**刻意不把「先把 execve 收尾」当成唯一下一刀**：busybox gate 已绿；de_thread 是正确性债，不是当前门禁阻塞。

---

## 3. 额外项：UART server（不挡 gate）

现状：`read(0)` / CONSOLE_IN 偏 EOF/`POLLHUP`；无真 RX 所有者。

方向（**拍板后再动**；与 core evolution **E9** 重叠）：

1. `uart_server` 独占 MMIO；RX IRQ → 消息；TX 收写请求。  
2. boot 早期可直写；handoff 后常规路径走 server；panic 可保留直写。  
3. 是否全量 `pr_*` 走 IPC 未决（延迟/死锁面）。  
4. **改 core 必须提案**（v0.1.0 冻结纪律）。

---

## 4. Core（v0.1.0 下的相处方式）

- **日常**：只调用 `v0.1.0` 已有 API；文档 `core/docs/v0.1/full/`。  
- **缺口**：记在 compat 侧或对 evolution 提提案；**禁止**把上层策略塞进 core Makefile。  
- 与上层交叉多、但仍属 evolution / 远期的例子：运行期 CPU 迁移（E3）、IOAPIC 设备路由（E5）、console-server（E9）。  
- 已关闭、勿再当缺口：**E13 FPU**、**E14 rand**、**E15** 空醒、**E16** `cpu_hw_map`。

权威表：`core/docs/v0.1/evolution/TODO.md`（另有根 `core/docs/TODO.md` 历史条目，以 evolution + full 为准）。

---

## 5. 刻意不做 / 已关闭

| 项 | 说明 |
|----|------|
| busybox 妥协 live 清单 | 已归档 |
| 在 core 写死 `run_all` cmdline | ❌ |
| nested **request** 无 wake 直投 leaf | ❌（除非 core 新原语提案） |
| 把 UART 当 P0 | ❌ |
| 文档里把 pipe/prlimit 写成「Phase 5 还没做」 | ❌（已接线；语义完整度另记） |

---

## 6. 验证习惯

- 改 boot/IPC/VFS：x86_64 `run_all`（或 `boot_smoke`）；记录跑了什么。  
- 崩溃/卡死：`LOG=true DUMP=true` + `make dump`。  
- 无证据不声称正确性。

# Linux 兼容层设计文档

在 **方案 A（混合内核）** 下，以 [`linux_layer/`](../../linux_layer/) 实现 Linux syscall 语义；**不侵入 [`core/`](../../core/)**。

**如何使用 core（API/调用顺序）：** 仅 [`core/docs/v0.1/full/`](../../core/docs/v0.1/full/README.md)（及历史入口 `USING_CORE.md` 若仍存在）；本目录不维护 core 使用说明。

**core 版本钉扎：** 本仓库以 git submodule `core/` 依赖 RendezvOS；**兼容层开发以 tag `v0.1.0` 为准**（机制冻结点）。日常：

```bash
git submodule update --init core
cd core && git checkout v0.1.0   # 注解 tag → commit c692cdb…
cd .. && # 构建：make ARCH=… config && make user && make build
```

父仓库应记录对应的 submodule gitlink（`git add core` 后提交），使他人 `submodule update` 即落到同一 commit。IPC 等调用只使用 `core/include/rendezvos/ipc/*.h` 与 `v0.1/full/04-IPC/` 文档中的原语语义，禁止自造收发步骤。

**仓库文档总入口：** [`doc/README.md`](../README.md)

---

## 必读（canonical）

| 文档 | 内容 |
|------|------|
| [`PROGRESS.md`](PROGRESS.md) | **进展索引**：阶段状态、缺口、文档追溯链；**§8 未提交工作区盘点** |
| [`GOALS_AND_CORE_CONTRACT.md`](GOALS_AND_CORE_CONTRACT.md) | **总目标、compat 政策、对 core 契约、维护者审阅包** |
| [`ARCHITECTURE.md`](ARCHITECTURE.md) | 边界、数据流、IPC vs 直接调 core |
| [`CODE_STRUCTURE.md`](CODE_STRUCTURE.md) | **目录与模块职责（现行）** |
| [`FILE_LOADING.md`](FILE_LOADING.md) | **page_slice 统一文件加载（CPIO / IPC / embedded）** |
| [`DATA_MODEL.md`](DATA_MODEL.md) | 进程/线程、`pid`/`tid`、登记簿 |
| [`APPEND_HOOKS.md`](APPEND_HOOKS.md) | **append 生命周期 hook（init/copy/fini）** |
| [`SYSCALLS.md`](SYSCALLS.md) | **实现顺序**与文件清单 |
| [`MM_AND_COW.md`](MM_AND_COW.md) | Radix 虚存真源、COW、页故障 |
| [`protocols/README.md`](protocols/README.md) | **通信协议合集入口**（port / RPC / exit-clean / VFS） |
| [`PORT_NAMING.md`](protocols/PORT_NAMING.md) | **全局 port 注册表命名约定**（`service` + `cpu` + worker / `cli`） |
| [`IPC_RPC_FRAMEWORK.md`](protocols/IPC_RPC_FRAMEWORK.md) | RPC / one-way server 模板 |
| [`EXIT_CLEAN.md`](protocols/EXIT_CLEAN.md) | **exit / wait4 / clean_server 权威协议** |
| [`WAIT_AND_SIGCHLD.md`](protocols/WAIT_AND_SIGCHLD.md) | **wait4 ↔ SIGCHLD ↔ Layer B**（与 EXIT_CLEAN 配套） |
| [`../ai/IPC_MESSAGE.md`](../ai/IPC_MESSAGE.md) | kmsg envelope、TLV、reply port `t` |
| [`../../include/linux_compat/ipc/clean_protocol.h`](../../include/linux_compat/ipc/clean_protocol.h) | clean_server opcodes（协议见 EXIT_CLEAN） |
| [`SYSCALL_USER_RETURN_AND_EXECVE.md`](SYSCALL_USER_RETURN_AND_EXECVE.md) | Path A 返回、exec 接线 |
| [`SIGNAL_IMPLEMENTATION_STATUS.md`](SIGNAL_IMPLEMENTATION_STATUS.md) | 信号实现状态（持续更新） |
| [`EXECVE_IMPLEMENTATION_STATUS.md`](EXECVE_IMPLEMENTATION_STATUS.md) | execve 实现状态（Phase 3） |
| [`TIME_SUBSYSTEM_PLAN.md`](TIME_SUBSYSTEM_PLAN.md) | 时间子系统计划（Phase 3.5） |
| [`CROSS_ARCH_VERIFICATION_LOG.md`](CROSS_ARCH_VERIFICATION_LOG.md) | 双架构配对验证日志 |
| [`SIGNAL_DELIVERY_TRAP_PATHS.md`](SIGNAL_DELIVERY_TRAP_PATHS.md) | trap 路径投递 |
| [`IPC_BASED_SIGNAL_DESIGN.md`](IPC_BASED_SIGNAL_DESIGN.md) | IPC 辅助 vs pending（勿用信号服务器替代 trap） |
| [`VFS_SERVER_IPC.md`](protocols/VFS_SERVER_IPC.md) | vfs_server 协议 |
| [`VFS_ARCHITECTURE.md`](VFS_ARCHITECTURE.md) | **VFS 三层、Linux 对齐、演进与验证门** |
| [`VFS_IMPLEMENTATION_STATUS.md`](VFS_IMPLEMENTATION_STATUS.md) | **Phase 4 live：已写什么 / RPC 表 / 缺口** |
| [`VFS_EVOLUTION.md`](VFS_EVOLUTION.md) | **VFS 演进待办（树 / page cache / mount / 权限）** |
| [`DIRECTORY_PHASE.md`](DIRECTORY_PHASE.md) | chdir/openat/getdents 历史方案（**已落地**；live → VFS status / EVOLUTION） |
| [`FILE_LOADING.md`](FILE_LOADING.md) | page_slice 统一文件加载（CPIO / IPC / embedded） |
| [`INITRAMFS_PLAN.md`](INITRAMFS_PLAN.md) | cpio initramfs 方案 |
| [`BOOT_PATH_EVOLUTION.md`](BOOT_PATH_EVOLUTION.md) | **启动路径演进叙事**（incbin 测例 → cpio → busybox → `run_all` → 正规 PID1） |
| [`NEXT_PLAN.md`](NEXT_PLAN.md) | **下一步（对 core v0.1.0 + 代码）**：M3/Phase 5 主线；Phase 3 债按需；UART 额外项 |
| [`archive/BUSYBOX_BOOT_DEFERRALS.md`](archive/BUSYBOX_BOOT_DEFERRALS.md) | ~~busybox 妥协 live 清单~~ → **已归档**（2026-08-09） |
| [`VFS_DYNAMIC_STORAGE.md`](VFS_DYNAMIC_STORAGE.md) | **VFS page_slice 可增长表（S0–S3 已落地）** |
| [`ROOTFS.md`](ROOTFS.md) | **rootfs/ 目录、Git 策略、fixtures vs generated** |
| [`RAMFS_AND_VFS_STORAGE.md`](RAMFS_AND_VFS_STORAGE.md) | ramfs/存储后端笔记 |
| [`USER_TESTS.md`](USER_TESTS.md) | 用户态测例 |
| [`STDIO_SHIM.md`](STDIO_SHIM.md) | console + fd 表（方案 B） |
| [`FD_TABLE.md`](FD_TABLE.md) | **per-pid fd 表 + server handle（定稿）** |
| [`LINUX_COMPAT_CODING_STYLE.md`](LINUX_COMPAT_CODING_STYLE.md) | 代码风格 |

---

## 参考（bugfix / 专项设计）

| 文档 | 内容 |
|------|------|
| [`BUGFIX_MAP_INTERMEDIATE_PTE_FLAGS.md`](BUGFIX_MAP_INTERMEDIATE_PTE_FLAGS.md) | 中间页表项 flags |
| [`BUGFIX_FORK_SYSCALL_STALE_USER_CONTEXT.md`](BUGFIX_FORK_SYSCALL_STALE_USER_CONTEXT.md) | fork 陈旧 user SP/TLS |
| [`COPY_VSPACE_DESIGN.md`](COPY_VSPACE_DESIGN.md) | 地址空间复制 |
| [`WAIT4_IMPLEMENTATION_STATUS.md`](WAIT4_IMPLEMENTATION_STATUS.md) | wait4 状态 |
| [`CORE_MODIFICATION_STRATEGY.md`](CORE_MODIFICATION_STRATEGY.md) | 提议 core 变更策略 |
| [`CORE_MODIFICATION_BRK_FIX.md`](CORE_MODIFICATION_BRK_FIX.md) | ~~brk / elf_init 传参~~（**已废弃**，见 APPEND_HOOKS） |

与 **必读** 冲突时，以必读为准。

---

## 已归档

阶段报告、可行性分析、已被上述 canonical 文档取代的草稿 → [`archive/README.md`](archive/README.md)

---

## 协作规范

- 运行时不变式：[`doc/ai/INVARIANTS.md`](../ai/INVARIANTS.md)
- 审查清单：[`doc/ai/AI_CHECKLIST.md`](../ai/AI_CHECKLIST.md)

## 一致性说明

1. **虚存**：用户 VA 以 Radix 为真源（`MM_AND_COW.md`），不另建 Linux 式 VMA 链表。
2. **wait/exit**：可先登记簿 + 锁，再迁入 `proc_coordinator` IPC（`ARCHITECTURE.md`）。
3. **调 core**：热路径能直接调 radix/mm/调度则直接调；仅全局序列化用 server。

更新文档时同步维护本 README 的 canonical / 参考 分区。

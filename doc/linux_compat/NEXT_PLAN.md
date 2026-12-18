# 下一步计划

> **Purpose**: 兼容层**当前该干什么**的短入口（排队真源）。  
> **Status**: live · 2026-12-18（盘 **D0–D3 ✅**；FAT **步进 FSM ✅**；x86_64 + aarch64 `/disk` `run_all` **53/53**）  
> **细节**：[`DISK_FAT32_PLAN.md`](DISK_FAT32_PLAN.md)；ADR FSM Server + nest。  
> **Gate**：盘上 `run_all`；virtio sector 冒烟；`SERVER_UT=1` 全量入站消息。

---

## 主线排队（按序）

| 序 | 项 | 说明 |
|----|-----|------|
| **1** | **M3 其它** | 动态链接 / socket / futex shared 等（见 [`PROGRESS.md`](PROGRESS.md) §P3） |
| **2** | **盘后置** | FAT 仍只读；mount 真切换；virtio-net / swap / AHCI… |

权威：[`DISK_FAT32_PLAN.md`](DISK_FAT32_PLAN.md) · [`PROGRESS.md`](PROGRESS.md)。

---

## 已完成（勿再当「下一刀」）

- D0–D1′ virtio + blk leaf→真盘。  
- 拆歪底座：`vfs_blkdev.h` / busy/cas；blk 仅 IPC leaf。  
- **D2**：FAT RO + `/disk` + nest→blk + `ipc_fsm_*`。  
- **D3**：测例外置；默认 `CMDLINE=sh /disk/tests/run_all.sh`；x86_64 + aarch64 **pass=53 fail=0**（2026-12-18，FAT 步进 FSM 之后）。  
- **FAT 步进 FSM**：`fat32_step_t` 可恢复游标 + 单簇窗口；替代 restart + 多槽窗口。  
- **负例已记档**：阻塞 leaf→leaf、同址+锁/busy、单簇窗口振荡 — 勿回归（振荡条件是 **restart + 单簇**）。

---

## 后置

virtio-net / swap / AHCI… — 见盘方案 §2。FAT 可写与 pivot `/` 到盘也后置：`/init`/busybox 仍在 cpio，ramfs 仍是可写 overlay。

---

## 验证备忘

- 改块/VFS：`make ARCH=… run`（默认已挂 `DISK_IMG`）。  
- Server 入站消息：`make ARCH=… SERVER_UT=1 run`；默认镜像不链 `servers/*/tests`。  
- 卡死：先查消息序 / nest cookie / 步进游标是否被 restart，再 dump；**禁止**再加设备 mutex「绕过」。  
- 改分层先更新 ADR + `DISK_FAT32_PLAN`，再动大改。

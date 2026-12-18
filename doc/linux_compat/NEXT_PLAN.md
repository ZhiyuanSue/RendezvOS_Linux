# 下一步计划

> **Purpose**: 兼容层**当前该干什么**的短入口（排队真源）。  
> **Status**: live · 2026-12-15（**D0–D3 盘 gate ✅**；aarch64 `/disk` `run_all` 53/53）  
> **细节**：[`DISK_FAT32_PLAN.md`](DISK_FAT32_PLAN.md)；ADR FSM Server + nest。  
> **Gate（已过 aarch64）**：盘上 `run_all`；virtio sector 冒烟。x86 盘 gate 待补。

---

## 主线排队（按序）

| 序 | 项 | 说明 |
|----|-----|------|
| **1** | **x86_64 盘上 `run_all`** | 与 aarch64 对称 gate |
| **2** | **FAT 步进 FSM（可选）** | 替代 restart + 多槽窗口；不挡日常门 |
| **3** | **M3 其它** | 动态链接 / socket / futex shared 等（见 [`PROGRESS.md`](PROGRESS.md) §P3） |

权威：[`DISK_FAT32_PLAN.md`](DISK_FAT32_PLAN.md) · [`PROGRESS.md`](PROGRESS.md)。

---

## 已完成（勿再当「下一刀」）

- D0–D1′ virtio + blk leaf→真盘。  
- 拆歪底座：`vfs_blkdev.h` / busy/cas；blk 仅 IPC leaf。  
- **D2**：FAT RO + `/disk` + nest→blk + per-job 多槽窗口（现 `ipc_fsm_*`）。  
- **D3**：测例外置；默认 `CMDLINE=sh /disk/tests/run_all.sh`；aarch64 **pass=53 fail=0**。  
- **负例已记档**：阻塞 leaf→leaf、同址+锁/busy、单簇窗口振荡 — 勿回归。

---

## 后置

virtio-net / swap / AHCI… — 见盘方案 §2。

---

## 验证备忘

- 改块/VFS：`make ARCH=… run`（默认已挂 `DISK_IMG`）。  
- 卡死：先查消息序 / nest cookie / 窗口 livelock，再 dump；**禁止**再加设备 mutex「绕过」。  
- 改分层先更新 ADR + `DISK_FAT32_PLAN`，再动大改。

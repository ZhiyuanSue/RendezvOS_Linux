# 下一步计划

> **Purpose**: 兼容层**当前该干什么**的短入口（排队真源）。  
> **Status**: live · 2026-12-19（盘 **D0–D3 ✅**；FAT **步进 FSM ✅** + **可写 ✅**；mount **M0–M3 ✅**；下一刀 = M3 其它：socket / 动态链接等）  
> **细节**：盘 I/O 分层 [`protocols/FAT32_FSM.md`](protocols/FAT32_FSM.md) / [`protocols/BLKDEV_FSM.md`](protocols/BLKDEV_FSM.md)；mount 方案已归档 [`archive/MOUNT_PLAN.md`](archive/MOUNT_PLAN.md)；盘方案 [`archive/DISK_FAT32_PLAN.md`](archive/DISK_FAT32_PLAN.md)。  
> **Gate**：盘上 `run_all`；virtio sector 冒烟；`SERVER_UT=1` 全量入站消息。

---

## 主线排队（按序）

| 序 | 项 | 说明 |
|----|-----|------|
| **1** | **M3 其它** | 动态链接 / socket / futex shared 等（见 [`PROGRESS.md`](PROGRESS.md) §P3）。mount 模型已闭环。`/` 仍 cpio，不 pivot。 |
| **2** | **盘后置** | pivot `/` 到盘；FAT `RENAME`/`LINK`；`/dev/*`；virtio-net / swap / AHCI… |

权威：[`PROGRESS.md`](PROGRESS.md)。盘 I/O 与 mount 方案已归档。

---

## 已完成（勿再当「下一刀」）

- D0–D1′ virtio + blk leaf→真盘。  
- 拆歪底座：`vfs_blkdev.h` / busy/cas；blk 仅 IPC leaf。  
- **D2**：FAT + `/disk` + nest→blk + `ipc_fsm_*`。  
- **D3**：测例外置；默认 `CMDLINE=sh /disk/tests/run_all.sh`；x86_64 + aarch64 **pass=53 fail=0**（2026-12-18，FAT 可写之后复跑）。  
- **FAT 步进 FSM**：`fat32_step_t` 可恢复游标 + 单簇窗口；替代 restart + 多槽窗口。  
- **FAT 可写**：WRITE/TRUNC/FLUSH/CREATE/MKDIR/UNLINK 同为 FSM job；`/disk` 写走 vfat，ramfs 仍 overlay。  
- **盘方案归档**：[`archive/DISK_FAT32_PLAN.md`](archive/DISK_FAT32_PLAN.md)（2026-12-19）。  
- **FSM 数据面**：数据线程无 port；BIND/register 交换 `Thread_Base *`；nest `deliver_to`。  
- **负例已记档**：阻塞 leaf→leaf、同址+锁/busy、单簇窗口振荡 — 勿回归（振荡条件是 **restart + 单簇**）。  
- **Mount M0–M3**：路径只走 mount 表；`source` 选实例；按设备 `blk_vdN_listen` / `fat_vdN_listen`；最后一次 vfat umount 停无引用 FAT；双盘 `/disk` + `/disk2`。方案已归档 [`archive/MOUNT_PLAN.md`](archive/MOUNT_PLAN.md)。

---

## 后置

virtio-net / AHCI… 仍后置。**盘 I/O 性能与 swap 已开案**：设计见 [`IO_PERF_PLAN.md`](IO_PERF_PLAN.md)（顺序 S2 → S1 → S3：**S2 page cache 盘文件回填代码已完成待验证门**；S1 块层流水线/NAPI 化设计定案（§1.4 事件真源论）未动代码；S3 预取未开工；S4 swap 冻结——实施前需确认两个 core 语义问题 + §4.4/§4.5 回收协调边界）。pivot `/` 到盘仍后置：`/init`/busybox 仍在 cpio，ramfs 仍是可写 overlay。FAT `RENAME`/`LINK` 仍 `ENOSYS`。mount 模型见 [`archive/MOUNT_PLAN.md`](archive/MOUNT_PLAN.md) 与 live 协议。

---

## 验证备忘

- 改块/VFS：`make ARCH=… run`（默认已挂 `DISK_IMG`）。  
- Server 入站消息：`make ARCH=… SERVER_UT=1 run`；默认镜像不链 `servers/*/tests`。  
- 卡死：先查消息序 / nest cookie / 步进游标是否被 restart，再 dump；**禁止**再加设备 mutex「绕过」。  
- 改分层先更新 ADR + `FAT32_FSM` / `BLKDEV_FSM` / `PORT_NAMING`，再动大改。

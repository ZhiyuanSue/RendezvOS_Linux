# Mount 与后端实例

> **Status**: **已完成并归档**（2026-12-19）— M0–M3：mount 表路由、source 选实例、按设备 blk/FAT、双盘。  
> **勿**按本文当下一刀实施。live：lookup / 后端 → [`../VFS_ARCHITECTURE.md`](../VFS_ARCHITECTURE.md)；listen 名 → [`../protocols/PORT_NAMING.md`](../protocols/PORT_NAMING.md)；FAT/blk 分层 → [`../protocols/FAT32_FSM.md`](../protocols/FAT32_FSM.md) / [`../protocols/BLKDEV_FSM.md`](../protocols/BLKDEV_FSM.md)；缺口 → [`../NEXT_PLAN.md`](../NEXT_PLAN.md) / [`../PROGRESS.md`](../PROGRESS.md)。pivot `/` 仍后置。  
> 下文保留作历史记录。

---

## 0. 结论

| 问题 | 答案 |
|------|------|
| **用户看见什么？** | 只有一条 VFS 路径。后端由 **mount 表最长前缀** 决定。 |
| **设备、FS、挂载点怎么拆？** | 一块盘一个 blk 实例；`mount(source, target, fstype)` 用 source 选定设备，为这次挂载建立 FS 实例，记到 target。 |
| **cpio / ramfs？** | 启动仍必须加载。加载完成后也登记成 mount：`/` ← cpio；可写 overlay ← ramfs。 |
| **还要不要 cpio 当根？** | Linux 兼容不要求永远用 cpio。现在留它，是因为 `/init` 和 busybox 还在 cpio。pivot 后置。 |
| **两块 FAT 盘？** | 各有自己的 blk/FAT 实例：`blk_vdN_listen` / `fat_vdN_listen`。boot 挂 `/disk`←`vd0`、`/disk2`←`vd1`。 |

**不做为门槛**：立刻把 `/` 切到盘；先补 `/dev/*` 真节点；virtio-net / swap / AHCI；M3 socket / 动态链接。

---

## 1. 目标模型

```text
块设备 vdN
  → 一块盘一个 blk 实例
mount(source, target, fstype)
  → source 选定设备
  → 为这次挂载建立一个 FS 实例
  → 记到 target
lookup(path)
  → 最长前缀 mount
  → 把 mount 相对路径交给该实例
```

| 规则 | 说明 |
|------|------|
| **路径选择只问 mount 表** | 禁止「没命中 mount 就走 cpio catalog」旁路。 |
| **fstype 选驱动，source 选实例** | `vfat` 表示 FAT 驱动；`vd0` / 日后 `/dev/vda` 表示哪块盘。 |
| **backend 吃 mount 相对路径** | ramfs 与盘同一套语义。删掉 ramfs 绝对路径特例。 |
| **boot 允许阻塞** | 内核 boot 线程可以 `KMSG_OP_VFS_MOUNT`。FAT/blk data 线程仍禁止阻塞会合。 |
| **实例生命周期跟 mount** | 设备先在。mount 才建立 FS 后端。umount 拆覆盖；实例无引用再停。 |

同一设备重复 mount 到不同路径：第一版 **共享该 FS 实例**。若要改成 Linux 再挂一次超级块，先改本文再动代码。

---

## 2. 现状（对照代码，2026-12-19）

| 事实 | 代码 |
|------|------|
| 两块 QEMU virtio | `Makefile` 挂 `vd0`/`disk.img` 与 `vd1`/`disk2.img` |
| 一块盘一个 blk | `DEFINE_INIT` 为每块在场 virtio 起 `blk_vdN_listen`；data 等该盘 FAT `boot_io_done_dev` |
| FAT 随 mount 启动 | `vfs_fat32_ensure_started_dev`；`DEFINE_INIT` 不再 BIND blk |
| 同一设备再挂共享 FAT | `./mnt` 与 `/disk` 共用 `fat_vd0_listen` |
| mount 按 source+fstype | `vfs_backend_port_for_mount`；vfat 认 `vd0`/`vd1` 及过渡别名 `/dev/vda2` 等 |
| wire 带 source | `VFS_KMSG_FMT_MOUNT` = `"sssu"`（source, target, fstype, flags） |
| `/` 与 overlay 在 mount 表 | boot mount `/` ← cpio；overlay ← ramfs；lookup 只问 mount 表 |
| backend 吃相对路径 | covering mount 用 mount 相对路径；overlay 根在 `/` |
| 最后一次 vfat umount | 该 FAT listen 无剩余 mount 且路径不 busy 时 `vfs_fat32_stop_listen` |

`VFS_EVOLUTION` P3-5 曾写「mount 不切后端」。路径选择、source、按设备实例均已走 mount 表。

---

## 3. 有序步骤

每步保持现有 gate：x86_64 + aarch64 盘上 `run_all`；改 server 入站时再跑 `SERVER_UT=1`。`/bin/ls`、`/disk/tests`、根上可写文件，对外行为与现在一致。

### M0 — 文档排队

- 本文件为 L 类真源。
- `NEXT_PLAN` 下一刀指向本主线。
- 过期「mount 只登记、不切后端」改口，指向本文 §2。

### M1 — 路径选择只走 mount 表

**状态（2026-12-19）**：已落地。

### M2 — `mount` 带上 `source`，按实例找后端

**状态（2026-12-19）**：已落地。无 source 的 vfat 返回 `ENODEV`。`/dev/vda2` 暂作单盘别名。

### M3 — 由 mount 建立 FS 实例

1. blk：一块 virtio 盘对应一个 blk 实例；listen 名按设备区分，遵守 [`../protocols/PORT_NAMING.md`](../protocols/PORT_NAMING.md)。
2. mount `vfat`：对该设备 open/BIND，建立一个 FAT 实例，再挂到 target。
3. FAT 不必在 `DEFINE_INIT` 时 BIND 全局 blk listen。
4. `SERVER_UT` 若仍直打 FAT listen：boot 后先挂一次，或 UT 改走 VFS mount。
5. umount：拆 target 覆盖；实例无引用再停该 FAT。

**状态（2026-12-19）**：已落地。listen 为 `blk_vdN_listen` / `fat_vdN_listen`。最后一次该实例的 vfat umount 停 FAT。双盘：`/disk` 与 `/disk2` 内容互不串。

### 后置（本主线完成后再做）

| 项 | 原因 |
|----|------|
| `pivot_root`，`/` 换到盘 | `/init` / busybox 仍在 cpio |
| FAT `RENAME` / `LINK` | 现 `ENOSYS`；不挡 mount 模型 |
| `/dev/*` 真节点 | M2 可先用内部设备名 |
| virtio-net / swap / AHCI | 原盘方案后置设备，见归档 `DISK_FAT32_PLAN` |
| M3：socket、动态链接、futex shared | 见 `PROGRESS` §P3；mount 模型落地后再排 |
| nest 性能、O_DIRECT | 不挡路径选择 |

---

## 4. 刻意不做

- 不把根切到盘。
- 不改 `core/`。
- 不在「fstype 单例」上给第二块盘打补丁。
- 不把设备 mutex 加回 blk/FAT。

---

## 5. 验证门

```bash
make ARCH=x86_64 run          # 默认 /disk/tests/run_all.sh
make ARCH=aarch64 run
make ARCH=x86_64 SERVER_UT=1 run
```

- `open("/bin/ls")` 仍走根上 cpio。
- `open("/disk/tests/run_all.sh")` 仍走 FAT。
- 根上 `O_CREAT` 仍落到 ramfs overlay。
- `mount` 无 source 的 vfat 应失败；带 `vd0` 挂 `/disk` 成功。
- 两挂载点内容互不串；umount `/disk2` 停 `fat_vd1`，再挂可重启。

卡死仍走 qemu_trace；先查消息序 / nest / mount 实例，再 dump。

---

## 6. 变更记录

- 2026-12-19：方案落盘。目标模型、现状缺口、M0–M3 顺序。
- 2026-12-19：M1 路径只走 mount 表；M2 `source` 选实例；M3 单盘 FAT 随 mount 启动。x86_64 + aarch64 `run_all` 53/53；`SERVER_UT` 100/100。
- 2026-12-19：M3 按设备拆 blk/FAT listen、umount 停无引用 FAT、双盘。x86_64 + aarch64 `run_all` 53/53；`SERVER_UT` 103/103。

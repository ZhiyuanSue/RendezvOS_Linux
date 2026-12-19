# 磁盘镜像 + FAT32 + 测例外置

> **Status**: **已完成并归档**（2026-12-19）— D0–D3 + 步进 FSM + FAT 可写；测例在 `/disk`。  
> **勿**按本文当下一刀实施。live：分层/负例 → [`../protocols/FAT32_FSM.md`](../protocols/FAT32_FSM.md) / [`../protocols/BLKDEV_FSM.md`](../protocols/BLKDEV_FSM.md)；mount 已归档 [`MOUNT_PLAN.md`](MOUNT_PLAN.md)；缺口 → [`../NEXT_PLAN.md`](../NEXT_PLAN.md) / [`../PROGRESS.md`](../PROGRESS.md)。  
> 下文保留作历史记录。

---

## 0. 结论（默认方案）

| 问题 | 答案 |
|------|------|
| **主线做不做？** | **做。** 测例从内核 cpio 卸到 `disk.img`。 |
| **怎么挂盘？** | QEMU 挂镜像；客端 **virtio-blk**（完成路径优先 IRQ；无 hwirq 时 poll）。 |
| **两架构** | virtio-pci（x86）/ virtio-mmio（aarch64）；其上 **Blk leaf → FAT leaf → VFS**。 |
| **FS / 挂载** | 整盘 FAT32 可写 leaf；挂 **`/disk`**；cpio 仍作 `/`（busybox）；ramfs 仍是可写 overlay。 |
| **测例** | 在 `disk.img`；默认 `CMDLINE=sh /disk/tests/run_all.sh`（D3 ✅）。 |

**不做为门槛**：MSI、ACPI `_PRT`、ECAM、aarch64 PCI、AHCI/NVMe、完整 swap。

### 0.1 分层（归档时权威 · 对齐无状态 coop IPC）

依据：`core/docs/.../04-00` §1.1（锁⇔IPC 同构）、`06-03`（无 mutex）、`IPC_RPC_FRAMEWORK.md` + `ipc_rpc_coop_*`（job 状态机 / `@n` nest reply）。

```text
  VFS data (coop FSM)
       │  nested try_send / @n reply（已有 vfs_coop*）
       ▼
  FAT leaf (coop FSM)          ← 单执行流；job cookie 带窗口/步进状态
       │  nested try_send → blk listen；回复 = 下一条 inbox 消息 → resume
       ▼
  Blk leaf (单消费者临界区)    ← 独占 virtio/假盘；可在本 leaf 内等完成
       │
       ▼
  virtio_blk_*
```

| 规则 | 说明 |
|------|------|
| **Blk leaf = 设备临界区** | 他人只发 IPC；**不要**再加 cas_lock / busy / 同址 mutex。 |
| **FAT→blk 只 nest，不阻塞会合** | 禁止 `vfs_backend_ipc_call` 堵在 FAT handler 里；用 `ipc_rpc_coop_nested_call` + `PARKED` + resume。 |
| **禁止 FAT→virtio 直调** | 换块后端只改 blk leaf。 |
| **FAT 解析** | **`fat32_step_t` 可恢复步进** + per-job **单簇窗口**。缺簇 nest 填槽后从游标续跑，禁止整次 restart。 |

**已作废（歪底座，勿再往上长）**

1. `VFS nest → FAT → 阻塞 IPC → blk`  
2. `FAT → vfs_blkdev_read` 同址 + `cas_lock` / `busy+schedule`  
3. 把「等盘」藏进同步 `read_fn` callback  
4. 单簇窗口 + 整次 restart（多簇目录 A/B 振荡 livelock）。步进 FSM 下单簇窗口合法。

**调试启发式**：卡死优先查「等不到的 IPC / 错误的阻塞会合」；其次查「自旋锁跨 schedule」；再查「窗口/restart 是否 livelock」。

---

## 0.2 清理 / 重写范围（已落地）

| 处置 | 项 |
|------|----|
| **删** | `servers/fs/vfs_blkdev.h`；同址 API；busy/cas |
| **收回** | `vfs_backend_blkdev.c` 仅 IPC leaf（handler 内可等 virtio） |
| **重写** | `vfs_backend_fat32.c`：boot 可阻塞 IPC open；serve = coop nest→blk + **步进 FSM + 单簇窗口** |
| **配套** | `ipc_rpc_nest_peer_lookup`：leaf→leaf nest 回复到真正 nest 发起线程（勿写死 VFS）；`@n` 外层勿 `set_result` |
| **保留** | virtio、`disk.img`、FAT 解析；`fat32_step_*` + window `read_fn`（旧 sync API 仍可供对照） |

**原则**：歪了就拆干净再长，不在 `vfs_blkdev_*` 上打补丁。

---

## 1. 对照代码：阶段进度（2026-12-15）

| 阶段 | 目标 | 状态 |
|------|------|------|
| **D0** | `DISK_IMG` + QEMU 挂盘 | ✅ |
| **D1a–c / D1′** | virtio + Blk leaf→真盘 | ✅ |
| **D2** | FAT + mount `/disk` + nest→blk | ✅（coop nest + 步进 FSM + 单簇窗口；WRITE/TRUNC/CREATE/MKDIR/UNLINK） |
| **D3** | 测例外置、`run_all` 从盘 | ✅（cpio 无 `/tests`；盘上 **53/53** x86_64 + aarch64，2026-12-18） |

### 1.1 virtio（不变）

见既有 `linux_layer/virtio/`；IRQ/poll 完成路径不变。

### 1.2 楔死记录（负例）

| 现象 | 错误做法 | 正解方向 |
|------|----------|----------|
| 盘上 `run_all` 易卡 | FAT 阻塞 IPC→blk | FAT coop nest→blk |
| `brk` 后卡 `ch2b_exit` | cas_lock 跨 virtio `recv_msg` | 不要锁；设备只在 blk leaf |
| busy 后能过 mmap | 自制 mutex「碰巧」让出 | **仍废弃**；按 nest FSM |
| Boot 后无测例输出 | 单簇窗口 + LOOKUP restart | 步进 FSM + 单簇窗口（曾用多槽窗口过渡） |

### 1.3 验证证据

| 架构 | 命令 | 结果 |
|------|------|------|
| aarch64 | `make ARCH=aarch64 run`（默认 `/disk` `run_all`） | **`pass=53 fail=0`**，halt（2026-12-18） |
| x86_64 | `make ARCH=x86_64 run`（默认 `/disk` `run_all`） | **`pass=53 fail=0`**，halt（2026-12-18） |
| 两架构 | `make ARCH=… SERVER_UT=1 run` | **`ALL PASS`** `pass=93 fail=0 skip=6`（含 FAT CREATE/WRITE/TRUNC/UNLINK/MKDIR） |

---

## 2. 下一步（归档时）

1. ~~文档纠偏 / 拆歪底座 / FAT nest~~ — **完成**。  
2. ~~**x86_64** 盘上 `run_all` gate~~ — **完成**（2026-12-15 起已有记录；2026-12-18 步进 FSM 后复跑）。  
3. ~~**FAT 显式步进 FSM**~~ — **完成**。  
4. ~~**FAT 可写**~~ — **完成**（步进 FSM + nest WRITE）。  
5. 盘 I/O 主线已闭环。其后 mount 模型见 [`MOUNT_PLAN.md`](MOUNT_PLAN.md)。  
6. 后置：pivot `/` 到盘、nest 性能、其它块后端、swap、virtio-net。`RENAME`/`LINK` 仍 `ENOSYS`。

---

## 3. 软件分层（归档时现行）

```text
  disk.img ──QEMU──► virtio-blk
                         │
              [compat] virtio 核心/传输/blk
                         │
              [servers] Blk IPC leaf（独占设备）
                         ▲
              FAT IPC leaf（coop nest）──┘
                         ▲
              VFS data nest ─────────────┘
              mount /disk；测例在盘上（D3）
```

---

## 4. 开放点（已默认）

1. 双架构同一路径。  
2. 挂载点 `/disk`，暂不 pivot。  
3. 整盘 FAT，无分区表。  
4. busybox 留 cpio。  
5. 默认不改 core。  
6. **串行化靠单 leaf + 无状态 IPC，不靠 mutex。**

---

## 5. 变更记录

- 2026-12-19：D0–D3 主线关闭并归档。分层/负例迁入 `protocols/FAT32_FSM.md` / `BLKDEV_FSM.md`。mount 随后落地并归档为 `MOUNT_PLAN.md`。  
- 2026-12-18：**FAT 可写 FSM** — WRITE/TRUNC/FLUSH/CREATE/MKDIR/UNLINK 走同一 `fat32_step_t`；脏窗口 nest `BLK_MSG_WRITE`；两架构 `run_all` 53/53；`SERVER_UT` `pass=93`。  
- 2026-12-18：**FAT 步进 FSM** — 可恢复游标 + 单簇窗口；两架构 `run_all` 53/53；`SERVER_UT` 全 opcode。  
- 2026-12-15：**D2/D3 ✅** — nest FSM + 多槽窗口；aarch64 盘上 53/53。  
- 2026-12-15：**纠偏** — 废弃同址/cas/busy；权威分层 = coop nest FSM；§0.2 清理范围。  
- 2026-12-15：曾误写 cas_lock/busy 互斥与同址 API（已作废）。  
- 2026-12-15：D1′ / 框架整理。  
- 2026-12-08：virtio 分层锁定；D0–D3 初稿。  
- 2026-12-03：初稿提案。

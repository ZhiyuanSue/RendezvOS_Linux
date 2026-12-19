# Blkdev FSM — 对外协议

叶子块设备 Server（`vfs_blkdev`）。遵守 [`FSM_SERVER.md`](FSM_SERVER.md)。  
**仅本线程**触摸 virtio / 假盘；完成靠 **IRQ → 数据线程 inbox**，禁止在 handler 内阻塞等设备。

盘 I/O 主线已归档：[`../archive/DISK_FAT32_PLAN.md`](../archive/DISK_FAT32_PLAN.md)。  
**Blk data 线程 = 设备临界区**：他人只发 IPC。禁止再加 cas_lock / busy / 同址 mutex。FAT 不得直调 virtio。

---

## 1. 线程与端口

| 角色 | 行为 |
|------|------|
| **控制线程** | 具名 listen `blk_vdN_listen`（一块盘一个实例）：BIND 交出该盘 blk data 线程；UT 消息仍转发 data inbox |
| **数据线程** | 无 port；`ipc_fsm_data_loop` 只 drain inbox；空则 `schedule` |
| **ISR** | ack + `ipc_fsm_post_to_data(BLK_MSG_IRQ_DONE)`（system proxy） |

Caller（FAT nest / 同步 kern 路径）身份与回复约定：过渡期仍支持 TLV `'t'`（具名 reply port 或 `@n` cookie）；FSM 续跑字段见 §4。

---

## 2. 状态（每 job；设备上至多一个 in-flight DMA）

| 状态 | 含义 |
|------|------|
| `BLK_ST_IDLE` | 无活跃 job；可接收新 `READ`/`WRITE` |
| `BLK_ST_RW_PROG` | 已接受请求，正在准备/提交下一段 sector I/O |
| `BLK_ST_RW_WAIT_IRQ` | 已 `virtqueue_add` + kick，等待 `BLK_MSG_IRQ_DONE` |
| `BLK_ST_REPLY` | I/O 结束，即将回复 caller（瞬态，回复后 → IDLE） |

`DEFINE_INIT` 为每块在场 virtio 起对应实例。该盘 FAT 尚未完成 boot 直读时，`vfs_fat32_boot_io_done_dev(N)` 为假，本盘 data **不得**占 virtio。假盘（无 virtio）：只起 `vd0`；`READ`/`WRITE` 在 `BLK_ST_RW_PROG` 内同步拷贝后直接 `REPLY`，不进 `WAIT_IRQ`。

**排队**：`WAIT_IRQ` / `RW_PROG` 期间若又 dequeue 到 `READ`/`WRITE`，链入 `pending` 队列；回到 `IDLE` 再取。

---

## 3. 消息码（入站 → 数据线程）

基址：`IPC_FSM_BLK_OPC_BASE`（见 `include/linux_compat/fs/blkdev_fsm.h`）。

与 `VFS_BACKEND_IPC_OPC_*` **同数值**（`BASE = KMSG_OP_SYSTEM_END+1`），便于 FAT 迁入期复用 opcode：

| 偏移 | 名称 | 方向 | 载荷 fmt | 语义 |
|------|------|------|----------|------|
| +0 | `BLK_MSG_LOOKUP` | — | — | 未用；回复 `-ENOSYS` |
| +1 | `BLK_MSG_READ` | caller → blk | `pqqpt` | 读 |
| +2 | `BLK_MSG_WRITE` | caller → blk | `pqqpt` | 写 |
| +3 | `BLK_MSG_TRUNC` | — | — | 未用 |
| +4 | `BLK_MSG_FLUSH` | caller → blk | `pt` | 刷盘（现 no-op 0） |
| +20 | `BLK_MSG_IRQ_DONE` | ISR → blk | `q` | 设备完成（新增，避开 backend opc 段） |

出站回复（→ caller）：

| 方式 | 何时 |
|------|------|
| nest transfer（`@n`） | caller 为上层 FSM nest（`ipc_rpc_reply_to_caller`） |
| `ipc_rpc_reply` / 具名 reply port | 同步 client |
| 结果 | `i64` 字节数或负 errno |

与历史 `VFS_BACKEND_IPC_OPC_READ/WRITE` 数值对齐（`BASE == KMSG_OP_SYSTEM_END+1` 且 READ=+1 等），便于迁入期 FAT 仍发同一 opcode；`IRQ_DONE` 为新增。

---

## 4. 迁移图

```text
                    READ/WRITE (IDLE)
                           │
                           ▼
                     BLK_ST_RW_PROG
                      │         │
          ┌───────────┘         └───────────┐
          │ 假盘/已拷完                      │ 需 DMA
          ▼                                  ▼
    BLK_ST_REPLY                      kick → BLK_ST_RW_WAIT_IRQ
          │                                  │
          │                         IRQ_DONE │
          │                                  ▼
          │                           收获 get_buf；还有扇区？
          │                           │是            │否
          │                           ▼              ▼
          │                      BLK_ST_RW_PROG   BLK_ST_REPLY
          │                                              │
          └──────────────────────► IDLE ◄────────────────┘
```

杂项：

- `IRQ_DONE` 且状态不是 `WAIT_IRQ`：丢弃/计数（假中断），保持当前态。
- **ISR 门控**：`blk_irq_notify` 仅在 `WAIT_IRQ` 且尚无 in-flight `IRQ_DONE` 时 `post`（合并）；非 `WAIT_IRQ` 的完成靠 data `idle` 里 `try_harvest`。避免 IDLE 下 virtio 杂散中断狂刷 inbox。  
- `FLUSH`：立即回复 0（直至有真实 cache）。  
- `LOOKUP` 等非块 opcode：回复 `-ENOSYS`（与现 leaf 一致）。

---

## 5. Job 上下文（续跑）

活跃 job 保存在 Server 私有结构（非栈）：

- caller 回复身份（reply port 名或 nest cookie + peer）  
- `offset / len / buf / is_write / done`  
- 当前 sector  bounce、`vq` cookie  
- `state`

向下（对 virtio）无「callee Server」；等待对象是 **IRQ 消息**。对上续跑字段由 caller（FAT）自行编码；blk 回复时原样走 nest/reply 通道。

---

## 6. 实现检查单

- [x] 控制 + 数据拆分；listen 不进数据线程阻塞路径  
- [x] ISR 只 ack + post `BLK_MSG_IRQ_DONE`  
- [x] 无 `virtio_vq_wait_buf` 阻塞/无界 spin 挂在数据线程业务路径  
- [x] pending 队列在回到 IDLE 时排空  
- [x] 迁入后删除旧「handler 内 wait_buf 整段 xfer」路径  
- [x] 空 inbox 时 idle 钩子可 `try_complete`（防丢中断）  

# FAT32 FSM — 对外协议

中间层叶子（`vfs_fat32`）：VFS → FAT → blk。遵守 [`FSM_SERVER.md`](FSM_SERVER.md)。  
**数据线程**不阻塞等 blk；blk 完成以 **inbox 消息**（nest 回复）推进。

---

## 1. 线程与端口

| 角色 | 行为 |
|------|------|
| **控制线程** | 阻塞 `recv` listen（`vfs_fat32_port`）→ `ipc_system_deliver_to(data)` |
| **数据线程** | `ipc_fsm_data_loop`；dispatch 下表；可向 blk `try_send` |
| **Callee** | blkdev（`vfs_blkdev_port`）；完成用 nest transfer → 本 data inbox |

Boot（进入 data loop 前，一次性）：

1. 直接 `virtio_blk_*` 加载 BPB/FAT → 置 `boot_io_done`（blk 在此之前不得占 virtio）  
2. `BACKEND_REGISTER`（对 VFS 的一次性阻塞 RPC；尚未进 inbox 循环）  
3. **schedule 轮询** `vfs_blkdev_serving`（**禁止** data 线程 `vfs_backend_ipc_call` ping blk）  
4. 置 `boot_ready` → `ipc_fsm_data_loop`  

`/disk` cover 由 **boot 线程** 发 `KMSG_OP_VFS_MOUNT`（允许阻塞等 VFS）；FAT 不得直接改 mount 表。进入 loop 后仅 nest→blk。

---

## 2. 状态（每 job）

| 状态 | 含义 |
|------|------|
| `FAT_ST_IDLE` | 无此 job（仅队列空时全局 idle） |
| `FAT_ST_OP_PROG` | 正在跑 `fat32_rofs_*`（窗口命中路径） |
| `FAT_ST_WAIT_BLK_SEND` | 已组好 nest 请求，`try_send` 未完成（AGAIN） |
| `FAT_ST_WAIT_BLK` | 请求已送出，等 `FAT_MSG_BLK_DONE` / nest resp |
| `FAT_ST_REPLY` | 即将回复 caller（瞬态） |

**多 job**：允许同时存在多个 job；**至多一个** `send_owner`（`WAIT_BLK_SEND`）。  
新请求仍可进入 `OP_PROG`；若需 nest 且 send 槽忙，该 job 停在可重试路径（idle/dispatch 调 `nest_tx_retry`），不另建 pending 队列。

---

## 3. 消息码（入站 → 数据线程）

基址与 backend 对齐：`IPC_FSM_FAT_OPC_BASE == KMSG_OP_SYSTEM_END+1`（见 `fat32_fsm.h`）。

| Opcode | 名称 | 方向 | 载荷 | 语义 |
|--------|------|------|------|------|
| +0 | `FAT_MSG_LOOKUP` | VFS → FAT | `spt` | 路径查找 |
| +1 | `FAT_MSG_READ` | VFS → FAT | `pqqpt` | 读文件 |
| +5 | `FAT_MSG_READDIR` | VFS → FAT | `sqpt` | 读目录 |
| +4 | `FAT_MSG_FLUSH` | VFS → FAT | `pt` | no-op 0 |
| 其它 backend opc | — | VFS → FAT | 各 fmt | `EROFS` / `EINVAL` 等 |
| `0xFFFD` | nest resp（= `FAT_MSG_BLK_DONE`） | blk → FAT | `qq` cookie,result | blk I/O 完成 |

出站 → blk：`BLK_MSG_READ` / `pqqp` + nest token `@n<cookie>`（与 [`BLKDEV_FSM.md`](BLKDEV_FSM.md) 一致）。

出站 → caller：nest transfer 或具名 reply，`i64` 结果。

---

## 4. 迁移图

```text
         LOOKUP/READ/READDIR
                  │
                  ▼
            FAT_ST_OP_PROG
             │         │
     窗口命中完成        缺页 miss
             │         │
             ▼         ▼
        FAT_ST_REPLY   nest READ → WAIT_BLK_SEND ──try_ok──► WAIT_BLK
             │                      │ AGAIN                    │
             │                      └─(inbox/idle 重试)────────┤
             │                                                 │
             │                         BLK_DONE / nest resp    │
             │◄────────────────────── OP_PROG ◄────────────────┘
             │
             ▼
            IDLE（释放 job）
```

---

## 5. Job 上下文

- caller reply（port 名或 `@n`）
- op、path/ino、offset/len/buf、dirent
- cluster 窗口 `wins[]` / scratch / `blk_off`/`blk_len`/`fill_slot`
- nest：`cookie` + send 排队标志
- `state`

---

## 6. 实现检查单

- [x] 控制 + 数据；无 leaf 阻塞 `recv` 等 blk  
- [x] 等 blk = `WAIT_BLK*` + nest resp inbox  
- [x] 删除 `ipc_rpc_coop_server_loop` 路径  
- [x] 单 nest send 串行（`send_owner`）  

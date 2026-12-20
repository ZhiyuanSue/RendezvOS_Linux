# FAT32 FSM — 对外协议

中间层叶子（`vfs_fat32`）：VFS → FAT → blk。遵守 [`FSM_SERVER.md`](FSM_SERVER.md)。  
**数据线程**不阻塞等 blk；blk 完成以 **inbox 消息**（nest 回复）推进。

解析路径是 **可恢复步进**（`fat32_step_t`）：缺簇或脏窗口写回后 **不** 重跑整次 LOOKUP/READ/WRITE/CREATE/…。

盘 I/O 主线 D0–D3 已归档：[`../archive/DISK_FAT32_PLAN.md`](../archive/DISK_FAT32_PLAN.md)。本文收原先方案里仍须遵守的分层与负例。

---

## 0. 分层与负例（live）

```text
  VFS data FSM
       │  nest deliver_to FAT data 线程
       ▼
  FAT data FSM                 ← 单执行流；job 带窗口/步进状态
       │  nest deliver_to 已 BIND 的 blk data 线程
       ▼
  Blk data FSM                 ← 独占 virtio/假盘
       │
       ▼
  virtio_blk_*
```

| 规则 | 说明 |
|------|------|
| **Blk = 设备临界区** | 他人只发 IPC。禁止 cas_lock / busy / 同址 mutex。 |
| **FAT→blk 只 nest** | 禁止 data 线程 `vfs_backend_ipc_call` 堵等 blk。 |
| **禁止 FAT→virtio 直调** | 换块后端只改 blk。boot 装 BPB/FAT 的一次性直读除外。 |
| **FAT 解析** | `fat32_step_t` + per-job 单簇窗口。缺簇填槽后从游标续跑。 |

**已作废，勿再往上长**

1. VFS nest → FAT → 阻塞 IPC → blk  
2. FAT → `vfs_blkdev_read` 同址 + `cas_lock` / `busy+schedule`  
3. 把等盘藏进同步 `read_fn` callback  
4. 单簇窗口 + 整次 restart（多簇目录振荡）。步进 FSM 下单簇窗口合法。

卡死先查等不到的 IPC / 错误阻塞会合，再查自旋锁跨 schedule，再查窗口/restart 是否 livelock。

`RENAME` / `LINK` 仍 `ENOSYS`，见 §3。路径选择只走 mount 表；`source` 选设备实例。方案归档 [`../archive/MOUNT_PLAN.md`](../archive/MOUNT_PLAN.md)。

---

## 1. 线程与端口

| 角色 | 行为 |
|------|------|
| **控制线程** | 具名 listen `fat_vdN_listen`（一块盘一个实例）：BIND 交出 FAT data 线程；公开/UT 消息仍转发 data inbox |
| **数据线程** | 无 port；`ipc_fsm_data_loop`；向已 BIND 的 **同盘** blk data 线程 `deliver_to` |
| **Callee** | 同盘 `blk_vdN_listen` 用于 BIND；稳态 nest 直达该盘 blk data inbox；完成 nest transfer → 本 data inbox |

Start（第一次该盘 `vfat` mount 调用 `vfs_fat32_ensure_started_dev(N)`；`DEFINE_INIT` 不拉 FAT、不 BIND blk）。进入 data loop 前，一次性：

1. 直接 `virtio_blk_*_dev(N)` 加载 BPB/FAT → 置 `boot_io_done_dev`（该盘 blk 在此之前不得占 virtio）  
2. `BACKEND_REGISTER` 把 FAT data 线程交给 VFS（一次性阻塞 RPC；尚未进 inbox 循环）  
3. **schedule 轮询** `vfs_blkdev_serving_dev(N)`（**禁止** data 线程 `vfs_backend_ipc_call` ping blk）  
4. `ipc_fsm_bind_named(blk_vdN_listen)` 取得该盘 blk data 线程并 `ref_get`  
5. 置 `boot_ready` → `ipc_fsm_data_loop`  

boot / `sys_mount` 在发 `KMSG_OP_VFS_MOUNT` 前先 ensure + 等该盘 `boot_ready`。cover 由 **boot 线程** 发 mount（允许阻塞等 VFS）；FAT 不得直接改 mount 表。进入 loop 后仅 nest→blk。同一设备的后续 mount 复用该实例。

Stop：最后一次该 listen 的 vfat umount，且无剩余 mount、路径不 busy → VFS data 线程只做 `vfs_fat32_stop_listen_async`（标 `stop_pending`，入队即返回）。reaper kthread 跑 `vfs_fat32_stop_listen`：FLUSH 排空、置 `ipc_fsm_server_t.stop`、unregister listen、等 data/control 退出、释放线程引用。backend 表项由 reaper 经 VFS RPC 摘掉；若 teardown 落在 VFS data 线程上，则本地 `vfs_backend_unregister`（禁止对自家 listen 做同步 RPC）。reaper 起不来时 `stop_pending` 留给下一次 boot/mount/UT 的阻塞 `wait_ready` 收尾。再挂同一设备可重新 ensure。

`WRITE_SOURCE` 把 `/disk` 上的 create/write 路由到 FAT。page cache 只把 **同时** 带 `WRITE_CACHE` 的 ramfs inode 当 `ramfs_entry_t`；FAT `storage` 是 `first_cluster | (parent_clus << 32)`。

---

## 2. 状态（每 job）

| 状态 | 含义 |
|------|------|
| `FAT_ST_IDLE` | 无此 job（仅队列空时全局 idle） |
| `FAT_ST_OP_PROG` | 正在跑 `fat32_step_run`（单簇窗口命中则继续步进） |
| `FAT_ST_WAIT_BLK_SEND` | 已组好 nest 请求，`deliver_to` 未完成（AGAIN） |
| `FAT_ST_WAIT_BLK` | 请求已送出，等 `FAT_MSG_BLK_DONE` / nest resp |
| `FAT_ST_REPLY` | 即将回复 caller（瞬态） |

**多 job**：允许同时存在多个 job；**至多一个** `send_owner`（`WAIT_BLK_SEND`）。  
新请求仍可进入 `OP_PROG`；若需 nest 且 send 槽忙，该 job 停在可重试路径（idle/dispatch 调 `nest_tx_retry`），不另建 pending 队列。

**窗口纪律**：单 job 一簇窗口。整簇对齐写可直接占窗口；另一簇的脏窗口必须先 `BLK_MSG_WRITE` 刷盘。不得在窗口仍 dirty 时 park。步进 **成功** 后先记 `step_done`，再刷脏窗口 / FAT 双副本，避免 BLK_DONE 后重入已完成的 parser。

---

## 3. 消息码（入站 → 数据线程）

基址与 backend 对齐：`IPC_FSM_FAT_OPC_BASE == KMSG_OP_SYSTEM_END+1`（见 `fat32_fsm.h`）。

| Opcode | 名称 | 方向 | 载荷 | 语义 |
|--------|------|------|------|------|
| +0 | `FAT_MSG_LOOKUP` | VFS → FAT | `spt` | 路径查找；填 inode（含 parent cluster） |
| +1 | `FAT_MSG_READ` | VFS → FAT | `pqqpt` | 读文件 |
| +2 | `FAT_MSG_WRITE` | VFS → FAT | `pqqpt` | 写文件；更新 size/cluster |
| +3 | `FAT_MSG_TRUNC` | VFS → FAT | `pqt` | 截断/扩展 size |
| +4 | `FAT_MSG_FLUSH` | VFS → FAT | `pt` | 刷脏窗口与 FAT cache |
| +5 | `FAT_MSG_READDIR` | VFS → FAT | `sqpt` | 读目录 |
| +6 | `FAT_MSG_READLINK` | VFS → FAT | — | `ENOSYS` |
| +7 | `FAT_MSG_MKDIR` | VFS → FAT | `sut` | 建目录（`.` / `..`） |
| +8 | `FAT_MSG_CREATE` | VFS → FAT | `sut` | 建空文件 |
| +9 | `FAT_MSG_UNLINK` | VFS → FAT | `st` | 删文件；目录 → `EISDIR` |
| `0xFFFD` | nest resp（= `FAT_MSG_BLK_DONE`） | blk → FAT | `qq` cookie,result | blk I/O 完成 |

出站 → blk：`BLK_MSG_READ` / `BLK_MSG_WRITE`，`pqqp` + nest token `@n<cookie>`（与 [`BLKDEV_FSM.md`](BLKDEV_FSM.md) 一致）。

出站 → caller：nest transfer 或具名 reply，`i64` 结果。

入站全量消息测例：`servers/fat32/tests/test_msgs.c`，仅 `SERVER_UT=1` 编入镜像。`RENAME`/`LINK` 仍 `ENOSYS`。

---

## 4. 迁移图

```text
     LOOKUP/READ/READDIR/WRITE/TRUNC/FLUSH/CREATE/MKDIR/UNLINK
                              │
                              ▼
                        FAT_ST_OP_PROG   ← fat32_step_run（从 job 游标续跑）
                         │         │
                 窗口命中完成        缺簇 miss / 脏窗口
                         │         │
                         ▼         ▼
                    FAT_ST_REPLY   nest READ 或 WRITE → WAIT_BLK_SEND ──try_ok──► WAIT_BLK
                         │                      │ AGAIN                              │
                         │                      └─(inbox/idle 重试)──────────────────┤
                         │                                                           │
                         │                         BLK_DONE / nest resp              │
                         │◄────────────────────── OP_PROG ◄──────────────────────────┘
                         │
                         ▼
                    IDLE（释放 job）
```

BLK_DONE 之后 **resume 同一 `fat32_step_t`**，禁止把 parser 倒回路径起点。写路径在 stepper 成功后刷窗口，再按簇写回 FAT cache 的两份副本。

---

## 5. Job 上下文

- caller reply（port 名或 `@n`）
- op、path/ino、offset/len/buf、dirent
- 单簇窗口：`scratch` / `clus_off` / `clus_len` / `blk_off` / `blk_len` / `dirty`
- 解析游标：`fat32_step_t walk`（path 分量、目录 off、LFN、文件簇/skip/done、写阶段）
- nest：`cookie` + send 排队标志
- `state`、`step_done`、FAT 刷盘进度（`fat_copy` / `fat_pos`）

FAT 链跳转走 boot 时装入的 `fat_cache`；分配/释放簇改 cache 并标 dirty。运行期 nest 填/写数据与目录簇。嵌套 LOOKUP 在同一 `walk` 上跑，不把 `fat32_step_t` 放到 8KiB kstack 上。

---

## 6. 实现检查单

- [x] 控制 + 数据；无 leaf 阻塞 `recv` 等 blk  
- [x] 等 blk = `WAIT_BLK*` + nest resp inbox  
- [x] 删除 `ipc_rpc_coop_server_loop` 路径  
- [x] 单 nest send 串行（`send_owner`）  
- [x] 显式步进 FSM；单簇窗口；缺簇后续跑游标  
- [x] WRITE/TRUNC/FLUSH/CREATE/MKDIR/UNLINK 同为可恢复 job；脏窗口 nest `BLK_MSG_WRITE`  

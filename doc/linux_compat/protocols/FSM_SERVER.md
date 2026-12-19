# FSM Server 运行时框架

权威纪律见 [`IPC_RPC_FRAMEWORK.md`](IPC_RPC_FRAMEWORK.md) 文首。  
本文件描述 **compat 侧框架 API**（`include/linux_compat/ipc/fsm_server.h`）与 **按 Server 迁入的顺序**。各 Server 的状态枚举与消息码是其 **对外协议**，分文件维护。

---

## 1. 框架职责（做什么 / 不做什么）

| 做 | 不做 |
|----|------|
| 数据线程：inbox 主循环（`dequeue_recv_msg`，空则 `schedule`） | 解释业务 opcode；任何 port recv/send |
| 控制线程：具名 listen 阻塞收包；BIND 交出 data `Thread_Base *`；公开 client 消息 → `deliver_to(data)` | 解析每条业务请求的 caller 身份 |
| ISR/他核：`ipc_fsm_post_*` → 数据线程 inbox | 在 ISR 里跑 FSM 状态迁移 |
| caller 侧保存 BIND/register 换来的 data `Thread_Base *` + 引用 | 给数据线程建 port；不进 core |
| `ipc_fsm_server_t.stop`：data/control 循环合作退出 | 在 data 线程里阻塞等设备或 callee |

现有 `ipc_rpc_coop_*` / `@n` 为 **过渡**；新逻辑与返工优先走本框架。

---

## 2. 中断 → 消息（设备叶子）

```text
  kick device / virtqueue
        │
        ▼
  data 线程进入 WAIT_* 状态，回到 inbox 循环
        │
        │  … 其它消息照常处理 …
        │
  ISR ──ack──► ipc_system_deliver_to(data_thr, IRQ_DONE kmsg)
        │
        ▼
  data 线程 dispatch(IRQ_DONE) → 收获完成、回复 caller 或继续下一段 I/O
```

IRQ 完成、nest 回复、公开 client 请求、已 BIND 的内核 caller 请求都进入 **同一 data inbox、同一 dispatch**；仅 opcode 不同。

---

## 3. 迁入顺序

| 阶段 | Server | 协议文档 | 说明 |
|------|--------|----------|------|
| 0 | 框架 | 本文 + `fsm_server.h` | 本阶段 |
| 1 | **blkdev** | [`BLKDEV_FSM.md`](BLKDEV_FSM.md) | 叶子；等 virtio IRQ |
| 2 | **fat32** | [`FAT32_FSM.md`](FAT32_FSM.md) | 中间；等 blk 回复 |
| 3 | **vfs** | [`VFS_FSM.md`](VFS_FSM.md) | 中间；等 backend |
| 4 | cpio/ramfs | — | 无等待，可保持同步 handler |
| 5 | 清理 | — | 删除被 FSM 取代的阻塞 wait / 冗余 nest 路径 |

每阶段流程：**先冻结状态 + 消息码表（对外协议）→ 再改实现 → 再清旧代码**。

---

## 4. 每个 Server 协议文档最低要求

1. **状态枚举**（含空闲 / 等待下级 / 等待 IRQ / 待回复 caller）  
2. **入站 opcode 表**（caller 请求、下级回复、IRQ 完成、注册若有）  
3. **出站消息**（回复 caller、请求 callee）与载荷布局（`ipc_serial` fmt）  
4. **迁移图**（收到哪条消息、从哪态到哪态）  
5. **caller 身份与续跑字段**（不透明 cookie / 指针所有权）

---

## 5. API 入口

见 `include/linux_compat/ipc/fsm_server.h`、`linux_layer/ipc/fsm_server.c`。

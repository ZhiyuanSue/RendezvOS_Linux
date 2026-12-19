# VFS FSM — 对外协议

中间层 Server（`vfs_listen`）。遵守 [`FSM_SERVER.md`](FSM_SERVER.md)。  
本文由 **现有正确执行路径**（原 `vfs_coop*`）抽出：等待面状态 + 业务 kind/step。  
**数据线程**不得 `recv_msg` 等 backend；等下级 = inbox 上的 nest 回复。

---

## 1. 线程与端口

| 角色 | 行为 |
|------|------|
| **控制线程** | 具名 `vfs_listen`：BIND 交出 VFS data 线程；syscall / UT 仍走 listen → data inbox |
| **数据线程** | 无 port；`ipc_fsm_data_loop`；同一 dispatch 处理 client 请求与 `VFS_MSG_BE_DONE` |
| **Callee** | 已注册 backend。FSM backend（fat32）register 时交出 data 线程，VFS nest `deliver_to` 该线程；cpio/ramfs 仍走具名 listen |

客户端（用户态 syscall）可阻塞等 `vfs_cli_*` 回复；Server 本身不阻塞。

---

## 2. 两层状态

### 2.1 等待面（每 job，与 inbox 推进相关）

| 状态 | 含义 |
|------|------|
| `VFS_ST_IDLE` | job 不存在 / 已释放 |
| `VFS_ST_RUN` | 本地推进（namespace prepare、symlink follow、page-cache hit、install fd…） |
| `VFS_ST_WAIT_BE_SEND` | 已组 nest 请求，`deliver_to`/`try_send` 得 `AGAIN`；idle/下一消息时重试 |
| `VFS_ST_WAIT_BE` | 请求已送达 callee，等 `VFS_MSG_BE_DONE`（nest resp） |
| `VFS_ST_REPLY` | 即将 `send_reply` 给 client（瞬态 → 释放 → IDLE） |

**串行**：全 Server **至多一个** in-flight nest send（`send_owner`）；多 job 可同时 `WAIT_BE`（已送出）或 `RUN`。

### 2.2 业务 kind（由入站 `KMSG_OP_VFS_*` 决定）

| kind | 触发 opcode（稳定，见 `vfs_protocol.h`） | 是否会 `WAIT_BE` |
|------|------------------------------------------|------------------|
| `OPEN` | `KMSG_OP_VFS_OPEN` | 是（LOOKUP / CREATE / MKDIR / TRUNC…） |
| `STAT` | `KMSG_OP_VFS_STAT` / `NEWFSTATAT` | 是（LOOKUP，可能 READLINK 跟随） |
| `CHDIR` | `KMSG_OP_VFS_CHDIR` | 是（LOOKUP） |
| `FACCESSAT` | `KMSG_OP_VFS_FACCESSAT` | 是（LOOKUP） |
| `READLINK` | `KMSG_OP_VFS_READLINKAT` | 是（LOOKUP 和/或 READLINK） |
| `MKDIR` | `KMSG_OP_VFS_MKDIRAT` | 是（MKDIR） |
| `UNLINK` | `KMSG_OP_VFS_UNLINKAT` | 可选（本地 commit 或 UNLINK_BE） |
| `RENAME` | `KMSG_OP_VFS_RENAMEAT` | 是（RENAME） |
| `LINK` | `KMSG_OP_VFS_LINKAT` | 是（LINK） |
| `MOUNT` | `KMSG_OP_VFS_MOUNT` | 可选（cover 或 MKDIR_BE） |
| `GETDENTS` | `KMSG_OP_VFS_GETDENTS64` | 是（READDIR 循环） |
| `READ` / `WRITE` | `KMSG_OP_VFS_READ` / `WRITE` | 是（缺页时 backend READ/WRITE 分块） |
| （本地一次性） | `CLOSE` / `FSTAT` / `LSEEK` / `HANDLE_RETAIN` / `UMOUNT` / `BACKEND_REGISTER` | **否** — `RUN`→`REPLY` |

### 2.3 续跑 step（仅在 `WAIT_BE*` ↔ `RUN` 时有意义）

收到 `VFS_MSG_BE_DONE` 后按 `step` 分支（语义 = 原 `vfs_coop_resume_*`）：

| step | 出站 backend op | 完成后典型动作 |
|------|-----------------|----------------|
| `LOOKUP` | `LOOKUP` | 填 inode 绝对路径；symlink → 再 LOOKUP 或 `after_inode`；OPEN+ENOENT → create/mkdir 路径 |
| `CREATE` | `CREATE` | 可选 namespace commit → `POST_CREATE_LOOKUP` |
| `CREATE_EXISTING` | `LOOKUP` | 已存在可写文件 → `after_inode`；否则 EEXIST |
| `POST_CREATE_LOOKUP` | `LOOKUP` | → `after_inode`（install / trunc） |
| `MKDIR_BE` | `MKDIR` | commit；OPEN 则重回 LOOKUP；MOUNT 则 cover；否则 REPLY 0 |
| `TRUNC` | `TRUNCATE` | `open_install` → REPLY |
| `UNLINK_BE` | `UNLINK` | 可选 unlink commit → REPLY |
| `RENAME_BE` | `RENAME` | 可选 rename commit → REPLY |
| `LINK_BE` | `LINK` | 可选 link commit → REPLY |
| `READLINK` | `READLINK` | 拷到用户缓冲 → REPLY |
| `READDIR` | `READDIR` | 填 getdents64 槽；未满则再 READDIR；满/结束 → REPLY |
| `IO_RW` | `READ`/`WRITE` | 用户拷贝；还有剩余则下一块；否则 REPLY |

`after_inode`（本地，非 step）：OPEN 上处理 `O_EXCL` / `O_TRUNC`→`TRUNC` / 否则 `open_install`；STAT/CHDIR/FACCESSAT 直接结果；READLINK 可能再 park `READLINK`。

---

## 3. 消息码

### 3.1 入站（→ 数据线程）

| Opcode | 方向 | 载荷 | 语义 |
|--------|------|------|------|
| `KMSG_OP_VFS_*`（既有） | client / backend-reg | 见 `vfs_protocol.h` + 尾 `'t'` | 新 job 或本地一次性 |
| `VFS_MSG_BE_DONE` (= `0xFFFD`) | backend → VFS | `qq`：cookie, result | 续跑对应 nest job |

### 3.2 出站

| 方向 | 内容 |
|------|------|
| → backend | `VFS_BACKEND_IPC_OPC_*` + 业务 fmt（无 `'t'`）+ nest token `@n<cookie>` |
| → client | `KMSG_OP_VFS_RESP` / `"q"`（具名 `vfs_cli_*`） |

---

## 4. 关键路径迁移图

### 4.1 OPEN（含 CREAT / TRUNC）

```text
  OPEN
    │
    ▼
  RUN: namespace_lookup_prepare
    ├─ prep==0（已解析）→ follow symlink? → after_inode
    ├─ prep<0 ENOENT+O_CREAT → open_on_enoent
    │       ├─ O_DIRECTORY → WAIT MKDIR_BE → … → 再 LOOKUP
    │       ├─ create prep==2 → WAIT CREATE_EXISTING (LOOKUP)
    │       └─ else → WAIT CREATE → POST_CREATE_LOOKUP → after_inode
    └─ prep>0 → WAIT LOOKUP ──BE_DONE──► RUN(LOOKUP step) → …
                                                    │
                         after_inode ◄──────────────┘
                            ├─ O_CREAT|O_EXCL → EEXIST
                            ├─ O_TRUNC → WAIT TRUNC → install → REPLY
                            └─ install → REPLY
```

### 4.2 READ / WRITE

```text
  READ/WRITE
    │
    ▼
  RUN: 校验 fd；READ 先 page-cache try
    ├─ 全部命中 → 用户拷贝 → REPLY
    └─ 需 backend → WAIT IO_RW ──BE_DONE──► 拷贝 / 推进 offset
                                              ├─ 还有剩余 → 再 WAIT IO_RW
                                              └─ 完成 → REPLY
```

### 4.3 GETDENTS

```text
  GETDENTS
    │
    ▼
  RUN: 解析目录 fd / 路径 → WAIT READDIR ──BE_DONE──► 写 linux_dirent64
                                              ├─ 缓冲未满且还有项 → 再 READDIR
                                              └─ REPLY 字节数
```

### 4.4 无等待

`CLOSE` / `FSTAT` / `LSEEK` / `HANDLE_RETAIN` / `UMOUNT` / `BACKEND_REGISTER`：`RUN` → `REPLY`（不出现 `WAIT_BE*`）。

---

## 5. Job 上下文（续跑字段）

保存在 Server 堆上（非栈），至少包括：

- `state`（等待面）、`kind`、`step`
- client reply port 名（`vfs_cli_*`）
- cred（pid/uid/gid）、path/path2、flags/mode、handle、user_buf/count…
- inode / dirent / I/O chunk 缓冲
- `ipc_rpc_nest_tx_t`（cookie / queued / server）

---

## 6. 实现约束与清理

**必须：**

- 控制 / 数据拆分；dispatch 内无阻塞等 backend  
- nest 完成只走 `VFS_MSG_BE_DONE`  
- 单 `send_owner`；`WAIT_BE_SEND` 由 idle/dispatch 重试  

**删除（迁入完成后）：**

- 数据面依赖 `ipc_rpc_cd_data_loop` / `ipc_rpc_coop_server_loop`  
- 业务路径上的 `ipc_rpc_coop_job_t` / `ipc_rpc_coop_nested_call`（改 `ipc_rpc_nest_tx_*`）  
- 仅服务于旧 coop 的适配层与重复命名（`vfs_coop_*` 对外符号收敛为 `vfs_fsm_*`）  

**保留：**

- `KMSG_OP_VFS_*` 线格式与数值（对外稳定）  
- namespace / mount / handle / page-cache 策略代码（语义不变，只改驱动形态）  

---

## 7. 检查单

- [x] 协议本文：kind / step / 等待面 / §4 路径（由现 `vfs_coop*` 抽出）  
- [x] `include/linux_compat/fs/vfs_fsm.h`：枚举与本文一致  
- [x] 外层控制/数据 = `ipc_fsm_*`（`vfs_server.c`）  
- [x] 业务实现去掉 coop queue；nest = `ipc_rpc_nest_tx_*` / `vfs_backend_ipc_nest_tx`  
- [x] `vfs_coop*` → `vfs_fsm_{core,path,io}.c` + `vfs_fsm_internal.h`  
- [x] 删除旧 `vfs_coop*` 源文件  

**改写顺序（强制）**：先按本文核对每条路径 → 再改代码 → 再删旧符号。禁止半套 coop+FSM 混写长期停留。

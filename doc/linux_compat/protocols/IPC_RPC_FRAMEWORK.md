# linux_compat IPC RPC 框架

通用代码：`include/linux_compat/ipc/rpc.h`、`linux_layer/ipc/rpc.c`。

core 只提供 IPC 原语（`send_msg` / `recv_msg` / `ipc_try_*` / `ipc_transfer_message` / `ipc_system_deliver_*` / kmsg）；**RPC / server 运行时是兼容层策略**，不进 core。

**端口命名：** [`PORT_NAMING.md`](PORT_NAMING.md)。

---

## Server 形态

同一套 **coop job/queue 引擎**（`ipc_rpc_coop_*`），两种部署：

| 形态 | API | 适用 |
|------|-----|------|
| **One-way** | `ipc_server_coop_loop` | `clean_server` |
| **Request–reply · 单线程** | `ipc_rpc_coop_server_loop` | leaf backend（无嵌套 listen 压力） |
| **Request–reply · 控制+数据** | `ipc_rpc_cd_control_loop` + `ipc_rpc_cd_data_loop` | 需边收新请求边 park 嵌套/回复（如 VFS） |

**禁止** per-message OS worker pool。

**控制+数据约定**

1. control：`gen_thread` 拉起 data 后，阻塞 `recv` listen。  
2. 配对成功后：对 data 只用 core **`ipc_system_deliver_to`**（已知线程、无 port 会合；见 `ipc.h`、`20` §7.3）。  
3. **禁止**对 `dequeue_recv_msg` 得到的 `Message_t` 再 `enqueue_msg_for_send`（MSQ 假出队，`18` §1.5）。  
4. data：同一 engine 抽本线程 inbox（含 nest reply）；空 inbox 则 `schedule()`（暂无 core inbox-block）。  
5. 客户端回包仍 reply-port（`NEED_REPLY` + `try_send` 或阻塞 `ipc_rpc_reply`）。

Leaf nested **request** 仍走 backend listen port（transfer 不唤醒 `recv_msg`）。Nested **reply**：`@n` + `ipc_rpc_nest_reply_transfer` → nest-caller inbox。

**`send_owner`：** 本线程 `send_msg_queue` 为 FIFO，至多一条 in-flight `try_send`。

---

## Request–reply 约定

1. 客户端注册 reply port；请求 TLV 末尾 `'t'`（框架追加）。  
2. `kmsg.hdr.module` = server `service_id`。  
3. 默认响应 `"q"`；VFS 用 `KMSG_OP_VFS_RESP`。  
4. Live client：阻塞 `ipc_rpc_reply`，或 coop `set_result` + `try_send` park；nest → `ipc_rpc_nest_reply_transfer` + `IPC_RPC_COOP_REPLIED`。  
5. 遗弃 client：unregister → `PORT_CLOSED` 视为已处理。  
6. Interruptible RPC：仅 `send_msg(server)` **前**可 `-EINTR`；VFS 等用 uninterruptible。

合法 reply 会合：任一方可先到 reply port；禁止无 port-wait 身份的纯 `schedule` 空等。

---

## 客户端模板

```c
Named_Message_Port_t *reply = ipc_rpc_port_lookup_or_create("vfs_cli_12");
i64 ret = ipc_rpc_call_named(VFS_SERVER_PORT_NAME, reply, MY_OP, "pu", ptr, size);
ref_put(...);
```

---

## 服务端模板（控制 + 数据）

```c
static ipc_rpc_coop_queue_t g_q;
static Thread_Base *g_data;

static void data_entry(void)
{
        ipc_rpc_cd_data_loop(sid, RESP_OP, "q", on_req, &g_q, NULL, NULL, &g_data);
}

static void control_entry(void)
{
        gen_thread_from_func(&g_data, data_entry, "svc_data", percpu(core_tm), NULL);
        ipc_rpc_cd_control_loop(LISTEN_NAME, &g_data);
}
```

---

## 服务端模板（leaf 单线程）

```c
ipc_rpc_coop_server_loop(BACKEND_LISTEN, sid, 0, "q", on_req, &g_q, NULL, NULL);
```

---

## 服务端模板（one-way）

```c
ipc_server_coop_loop(CLEAN_SERVER_PORT_NAME, on_msg, poll_pending, NULL);
```

---

## 为何不在 core

Reply 命名、`LINUX_*`、与 proc/VFS 策略耦合。缺机制（如 inbox wait）再向 core 提窄接口。

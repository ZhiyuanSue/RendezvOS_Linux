# linux_compat IPC RPC 框架

通用代码：`include/linux_compat/ipc/rpc.h`、`linux_layer/ipc/rpc.c`。

core 只提供 IPC 原语（`send_msg` / `recv_msg` / `ipc_try_*` / `ipc_transfer_message` / `ipc_system_deliver_*` / kmsg / 线程 inbox）；**RPC / server 运行时是兼容层策略**，不进 core。

**端口命名：** [`PORT_NAMING.md`](PORT_NAMING.md)。

---

## ⚠️ 强制规范：状态机模式内核 Server（FSM Server）

> **地位**：凡「会等待外部事件」的内核 Server，**必须**按本节编写。  
> 历史 nest / coop / 阻塞 device wait 反复楔死（hang ⇒ unreachable IPC）后，后续修改与新 Server **强制**遵守本规范；实现细节以消息语义与状态迁移为准，禁止在数据线程里阻塞等 callee / 设备。

### 1. 适用范围

典型调用链示例：

```text
用户线程（内核态执行流） → VFS → 物理文件系统 → 磁盘驱动
```

| 角色 | 可否阻塞等回复 | 说明 |
|------|----------------|------|
| **用户线程**（同步 syscall） | ✅ 可以 | 唯一允许「发请求后阻塞等回复」的一端 |
| **中间 / 叶子 Server**（需等待事件） | ❌ 不可以 | 必须用状态机：发消息给 callee 后**立刻**回到主循环处理下一条 inbox 消息 |
| **不需等待的 Server**（如纯内存 cpio） | 不强制 FSM | 处理过程中无「等磁盘 / 等下级回复」；可在同一次处理里直接读内存并回复 |

**判定标准**：处理路径上是否存在「必须等某个事件发生才能继续」——下级 RPC 回复、设备 I/O 完成、IRQ 唤醒等。有 → FSM Server；无 → 可同步做完再回复。

### 2. 角色与两对 IPC

对一条需要向下嵌套的 Server，它同时处在两对关系里：

| 视角 | 关系 | 方向 |
|------|------|------|
| 对上 | 自己是 **caller 的 callee** | 收 caller 请求，最终要回复 caller |
| 对下 | 自己是 **callee 的 caller** | 给下级发请求，并会收到下级的回复 |

因此数据线程会收到两类入站消息（编码不同，**调度上一视同仁**）：

1. **Caller → Server** 的请求（新工作）  
2. **Callee → Server** 的回复（续跑已有工作）

出站同理：回复 caller、或向下请求 callee。

**禁止**在数据线程控制流里写「这是上级来的 / 这是下级回的」两套阻塞逻辑；只按 **opcode / 消息布局** 决定进入哪条状态迁移。

### 3. 控制线程 + 数据线程（port 会合 / 线程直达）

core 的 port 是 **会合点**，不是队列。数据线程按 FSM 不得阻塞 `recv`，因此 **数据线程不持有、不接收任何 port**。数据线程只吃自己的 **inbox 队列**。

| 线程 | 端点 | 职责 | 阻塞 |
|------|------|------|------|
| **控制线程** | **具名** listen，注册进 `global_port_table` | 发现与绑定。阻塞 `recv`。处理 `IPC_FSM_OP_BIND`：回复 `"pu"`（data `Thread_Base *` + listen `service_id`）。公开 client 消息转到 data inbox。 | 可以阻塞在具名 listen 上 |
| **数据线程** | **无 port**；只有线程 inbox | 唯一业务循环：`dequeue_recv_msg` → 按编码推进状态机 → 对已登记 callee **`ipc_system_deliver_to(callee_data_thr)`** → **不阻塞** | 仅 inbox 空时可 `schedule`；**禁止**任何 `recv_msg` / 等设备 |

**Port 与线程（分工）**

1. **具名 port = 会合 + 目录项。** 只用于发现、BIND/register、以及只知道名字的公开 client（syscall / `SERVER_UT`）。控制线程堵在该口上，一次会合取一条。  
2. **数据线程不是 port 端点。** 不创建匿名 data port，不 `try_recv`，不需要 data-port waiter。  
3. **登记 / BIND 时交换数据线程。** callee 把本端 data `Thread_Base *` 交给 caller，双方对该线程 `ref_get`；放下时 `ref_put(..., free_thread_ref)`。之后 Server 间业务 **不得**再向对方具名 listen `try_send`。  
4. **稳态投递**：持有 callee data 线程后，用 `ipc_system_deliver_to` 把请求放进对方 inbox。inbox 是队列，不要求对方正在 `recv`。  
5. 未持有对方 data 线程引用的内核线程，不能直达该数据 inbox。具名 listen 仍是公开入口：控制线程收下后 `deliver_to(data)`。

**入站三条路（调度上一视同仁，靠 opcode 区分）**

| 来源 | 到达方式 |
|------|----------|
| 已 BIND / 已登记的内核 caller | `ipc_system_deliver_to(callee data_thr)` → data inbox |
| 公开 client（syscall / UT） | 具名 listen → 控制线程 → `deliver_to(data inbox)` |
| 下级回复 / IRQ / hang timer | nest transfer 或 `ipc_fsm_post_to_data` → data inbox |

**Caller 身份**：写在**业务消息**里交给数据线程，**不经控制线程**做每条请求的身份解析。控制线程负责 BIND / 交出 data 线程。

**已知对端投递**（control→data、nest 请求/回复、IRQ）：用 `ipc_system_deliver_to` / `ipc_transfer_message`。**禁止**对 `dequeue_recv_msg` 得到的 `Message_t` 再 `enqueue_msg_for_send`。`deliver_to` 走 `send_pending_msg`，不要先 `enqueue_msg_for_send`。

**同步无等待 leaf**（cpio / ramfs）仍可只挂具名 listen + `ipc_rpc_coop_server_loop`；它们没有独立 data 线程可交换，VFS nest 继续走具名 `try_send`。

### 4. 状态机怎么写（核心）

数据线程伪代码：

```text
loop:
    msg = 取一条 inbox 消息   // 空则让出 CPU
    根据 msg 的 opcode / 布局:
        若是「新请求」:
            建/取 job，跑到下一个「必须等待」的断点
            若已能回复 caller → 回复并结束 job
            若必须等 callee:
                把「执行点 + 上下文」编码进发给 callee 的消息
                （上下文可 inline，或指针 + 所有权约定）
                非阻塞发出；job 留在「等待该续跑消息」状态
                // 然后回到 loop，处理别的消息
        若是「续跑 / 下级回复」:
            用消息里的续跑编码恢复上下文
            从断点继续，直到再次等待或完成回复
```

要点：

1. **Callee 不必理解续跑编码**：下级只按自己的业务协议处理请求；回复时把 caller 附带的不透明续跑字段原样（或按约定）带回即可。  
2. **Server 把下级回复当成普通新消息**：靠编码认出「这是 job J 在状态 S 的续跑」，而不是靠「阻塞的那次 recv 返回了」。  
3. **复杂 Server 会有很多发送断点**：必须显式维护状态机（状态枚举、每条消息的含义、载荷布局、job 生命周期）。消息驱动 ⇒ **消息语义与数据布局是一等设计产物**，不是实现细节。  
4. **设备叶子（驱动）同样是 FSM Server**：它等待的「事件」是 **中断**。ISR **不**在中断上下文里跑业务收尾；只做 ack，并往 **数据线程 inbox** 投递一条完成消息（`ipc_system_deliver_to(data_thr, …)` / system proxy）。数据线程像处理 caller 请求一样处理这条 IRQ 消息，推进「已 kick、等完成」的状态。  
   - 禁止：数据线程里阻塞 `recv_msg` 等 IRQ，或无界 busy-wait device。  
   - 允许：提交 DMA/virtqueue 后回到主循环；完成消息到达后再 `get_buf` / 拷贝 / 回复 caller。

### 5. 与 core 原语的对应（实现时只依赖这些）

| 需求 | core 侧 |
|------|---------|
| 编码请求/回复 | kmsg + 序列化载荷（opcode 区分「新请求」vs「续跑/下级回复」） |
| 本线程取消息 | `dequeue_recv_msg`（数据平面主循环） |
| 具名会合发送 | `enqueue_msg_for_send` 再 named `send` / `try_send`（仅 listen / reply / 同步 leaf） |
| 已知线程投递 | `ipc_system_deliver_to` / `ipc_transfer_message`（FSM nest 请求与回复、IRQ、control→data） |
| 具名发现 / BIND / 公开 client | named `send_msg` / `recv_msg` |
| 引用与生命周期 | 交换来的 data `Thread_Base *` 必须配对 `ref_get` / `ref_put(..., free_thread_ref)` |

本规范**不**规定必须沿用现有 `@n` / `ipc_rpc_coop_*` 符号；那些是过渡实现。新代码与返工应以本节状态机为准，用 core 原语搭控制/数据线程与消息续跑。

### 6. 禁止项（审查清单）

- [ ] 数据线程在等下级回复时调用阻塞 `recv_msg` / 阻塞 RPC  
- [ ] 数据线程在等设备完成时无界阻塞（无完成消息、无界 spin）  
- [ ] 用「谁发给我」分支两套阻塞路径，而不是统一 inbox + 消息编码  
- [ ] 续跑上下文只活在栈上、向下调用后栈已展开却仍假设能恢复  
- [ ] 控制线程参与每条业务请求的 caller 识别  
- [ ] FSM Server 间 nest 仍向对方具名 listen `try_send`，而不持有对方 data 线程  
- [ ] 数据线程创建或接收任何 port  
- [ ] 交换 `Thread_Base *` 后不加引用，或放下时不 `ref_put`  
- [ ] `deliver_to` 之前对同一条消息 `enqueue_msg_for_send`  
- [ ] per-message OS worker pool  

---

## 现有 API 形态

| 形态 | API | 适用 |
|------|-----|------|
| **FSM · 控制+数据**（权威） | `ipc_fsm_control_forward_loop` + `ipc_fsm_data_loop` | 会等待的 Server：blk / fat / vfs（见 `FSM_SERVER.md`、各 `*_FSM.md`） |
| **One-way** | `ipc_server_coop_loop` | `clean_server` |
| **Request–reply · 无等待 leaf** | `ipc_rpc_coop_server_loop` | 纯内存 leaf（cpio / ramfs） |

**禁止** per-message OS worker pool。

**FSM 控制+数据约定**

1. data：循环只 `dequeue` inbox；空则 optional idle → `schedule()`。等事件只靠 inbox 消息。数据线程不碰 port。  
2. control：`gen_thread` 拉起 data 后，阻塞 `recv` 具名 listen。`IPC_FSM_OP_BIND` 回复 data `Thread_Base *`；其余公开 client 消息 `ipc_system_deliver_to(data)`。  
3. Server 间：caller 在进 data loop **之前** BIND 或经 register 拿到 callee data 线程（并 `ref_get`）；nest 用 `ipc_rpc_nest_tx_start_thr` + `deliver_to`。  
4. **禁止**对 `dequeue_recv_msg` 得到的 `Message_t` 再 `enqueue_msg_for_send`。  
5. **禁止** data loop 内 `ipc_fsm_bind_named`（阻塞 RPC）。  
6. 对**用户** client 的最终回包仍可用 reply-port；叶→中间用 nest transfer（`ipc_rpc_reply_to_caller`）。

**`send_owner`：** 至多一条 in-flight nest 投递（per Server）。`deliver_to` 占用本线程 `send_pending_msg`。

---

## Request–reply 约定（用户 / 外部 client）

1. 客户端注册 reply port；请求 TLV 末尾 `'t'`（框架追加）。  
2. `kmsg.hdr.module` = server `service_id`。  
3. 默认响应 `"q"`；VFS 用 `KMSG_OP_VFS_RESP`。  
4. Live client：阻塞 `ipc_rpc_reply`，或 coop `set_result` + `try_send` park；链上 Server 之间应用 FSM 续跑，而非再开一层阻塞 RPC。  
5. 遗弃 client：unregister → `PORT_CLOSED` 视为已处理。  
6. Interruptible RPC：仅 `send_msg(server)` **前**可 `-EINTR`；VFS 等用 uninterruptible。

合法 reply 会合：任一方可先到 reply port；禁止无 port-wait 身份的纯 `schedule` 空等。

---

## 客户端模板（同步用户路径）

```c
Named_Message_Port_t *reply = ipc_rpc_port_lookup_or_create("vfs_cli_12");
i64 ret = ipc_rpc_call_named_uninterruptible(VFS_SERVER_PORT_NAME, reply,
                                             MY_OP, "pu", ptr, size);
ref_put(...);
```

---

## 服务端模板（FSM 控制 + 数据）

```c
static ipc_fsm_server_t g_fsm;

static void data_entry(void)
{
        g_fsm.data_thr = get_cpu_current_thread();
        /* optional: register / BIND callee, still before the loop */
        ipc_fsm_data_loop(&g_fsm, dispatch, NULL, idle_or_NULL);
}

static void control_entry(void)
{
        gen_thread_from_func(&g_fsm.data_thr, data_entry, "svc_data",
                             percpu(core_tm), NULL);
        ipc_fsm_control_forward_loop(LISTEN_NAME, &g_fsm);
}
```

`dispatch` 按 opcode 推进状态机（见各 `*_FSM.md`）。设备叶子在 ISR 里只 `ipc_fsm_post_to_data(IRQ_DONE)`。

---

## 服务端模板（无等待 leaf）

```c
ipc_rpc_coop_server_loop(BACKEND_LISTEN, sid, 0, "q", on_req, &g_q, NULL, NULL);
```

若 leaf 会等设备或再向下 RPC，改用上一节 FSM，不得在 handler 内无界阻塞。

---

## 服务端模板（one-way）

```c
ipc_server_coop_loop(CLEAN_SERVER_PORT_NAME, on_msg, poll_pending, NULL);
```

---

## 为何不在 core

Reply 命名、`LINUX_*`、与 proc/VFS 策略耦合。缺机制（如 inbox wait）再向 core 提窄接口。  
**状态机 Server 模式本身**是兼容层（及一切基于 core 的内核服务）的编写纪律，不是 core 新原语。

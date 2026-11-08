# RendezvOS_Linux - AI Collaboration Guide

## 核心约束（最高优先级）

### ⚠️ core/ 目录限制
**AI不得主动修改core/代码**。如需修改：
1. **停止实施**，提出详细变更方案
2. **等待用户确认**后实施
3. 用户review，迭代改进
4. **由用户手动提交**，AI不负责提交

**原因**：core/代码质量要求高，已过多轮迭代优化。

### ✅ AI自由区域
`linux_layer/`、`servers/`、`tests/`等目录：AI可遵循架构原则自主实现。

---

## 快速导航

### 🚀 项目目标
验证在core/基础框架上，AI能否快速构建Linux兼容层：
- **目标**：200-300+ Linux syscall，多架构支持（x86_64、aarch64、riscv64）
- **策略**：迭代式测试，以测例为导向
- **架构**：保持混合内核模式

### 📋 必读文档（按优先级）

**文档总入口**：
- `doc/README.md` - **全仓库文档地图**（core / compat / ai 三区）

**AI协作核心**：
- `doc/ai/AI_CHECKLIST.md` - **代码审查必读**，防止并发/生命周期/regression
- `doc/ai/INVARIANTS.md` - **运行时不约束式**，SMP/teardown/内存管理关键规则
- `doc/ai/README.md` - 完整AI协作工作流和验证门

**Core（实施 compat 前；勿在 core/docs 写 compat 内容）**：
- `core/docs/README.md` - core 文档总入口（full / compat / evolution 三块；代码 v0.1 已冻结，文档重写中）
- `core/docs/v0.1/full/` - 与代码对应的全量说明（按主题分目录：00-总览 ~ 11-测试，需要细节时读）
- `core/docs/v0.1/evolution/TODO.md` - core 能力边界与待办（E1–E13：上下文不保存 FPU、无运行时 CPU 迁移等）

**Linux兼容层设计**：
- `doc/linux_compat/SYSCALLS.md` - **实现顺序和详细清单**（易变，持续更新）
- `doc/linux_compat/ARCHITECTURE.md` - 分层原则、IPC vs 直接调core的决策
- `doc/linux_compat/MM_AND_COW.md` - 内存管理设计（nexus作为真源）
- `doc/linux_compat/DATA_MODEL.md` - 进程/线程数据模型
- `doc/linux_compat/protocols/` - **servers / linux_layer / core IPC 通信协议合集**（port 命名、RPC、exit/clean、VFS）

**参考文档**：
- `doc/ai/TEST_MATRIX.md` - 不同变更类型的测试要求
- `doc/ai/DECISIONS.md` - 重要架构决策记录（避免重复讨论）

---

## 工作流程

### 标准流程
```
实现/提议 → AI_CHECKLIST.md审查 → 验证 → 用户确认 → 更新ASSIST_HISTORY.md
```

### core/变更流程
```
发现需求 → 停止 → 提方案 → 用户确认 → 实施 → 用户review → 迭代 → 用户提交
```

### 验证门
- **记录**：运行了什么（make/test/boot）或**明确未运行**原因
- **不声称正确性**：除非有验证结果或用户审查

### 调试流程（⭐必读！遇到bug先用此法！）
**使用qemu_trace调试法分析崩溃/卡死问题**

**⚠️ 重要：遇到任何崩溃、卡死、异常行为，必须使用此方法！不要盲目加打印！**

**步骤**：
1. **初步定位**：`make ARCH=x86_64 run`，观察问题类型和大概位置
2. **判断场景**：
   - 如果**死循环卡死**（会重复打印）：用timeout截断，如`timeout 20s make ARCH=x86_64 run LOG=true DUMP=true`
   - 如果**正常退出/崩溃**：直接运行`make ARCH=x86_64 run LOG=true DUMP=true`
3. **生成日志**：`make dump`（生成qemu.log和objdump.log）
4. **定位问题**：在qemu.log中搜索关键信息（地址、寄存器、异常类型）
5. **符号定位**：在objdump.log中查找地址对应的函数
6. **源码分析**：结合汇编和源代码找到根因

---

## 关键架构原则

### 分层纪律
- **core/**：内核原语，不含Linux特定逻辑
- **linux_layer/**：Linux语义，能直接调core就不调IPC
- **servers/**：IPC串行化，仅在需要全局序列化时使用

### Core 能力复用（实施 linux_layer/servers 前）
- 查 `core/docs/v0.1/full/` 对应主题目录与 `core/include/` 头文件；**已有 core 能力必须复用**。
- **core 已知缺口（勿假设有）**：无 mutex/semaphore/waitqueue（仅 MCS/cas_lock），跨 CPU 等待需上层自建——优先统一机制，勿各模块手写 spin 循环；上下文切换不保存 FPU/向量寄存器（evolution/TODO.md E13）。
- 缺口记在 `doc/linux_compat/` 或 `doc/ai/`；**勿在 compat 目录重复 core 使用说明**。
- Linux 语义见 `doc/linux_compat/README.md`。

### 内存管理
- **nexus 已从 core 移除**：core 只提供机制（radix 页表 `vmm_radix_tree`、`map_handler`、`clone_vspace` COW_PREP、LAZY 按需零页、shootdown）；fork/COW、清映射等**策略归 linux_layer**
- **当前虚存真源**：radix 页表为真源，兼容层不建独立 VMA 子系统（见 `doc/linux_compat/MM_AND_COW.md`）
- **COW**：fork后共享只读物理页，写故障时分裂
- **地址空间角色**：区分KERNEL_HEAP_REF vs 用户VS_Common

### 并发安全
- **per-CPU数据**：Task_Manager、调度队列、kmem路由
- **MCS锁**：`me`参数必须是**当前CPU**的percpu slot
- **teardown**：修改其他CPU调度列表前必须同步

---

## 多架构支持

**策略**：从设计阶段就同步考虑多架构，架构相关代码隔离。

**支持目标**：x86_64、aarch64、riscv64，可能loongarch64

---

## 代码风格和文档

### 风格原则
- **实用主义**：正确性 > 风格一致性
- **Linux兼容**：必要时使用Linux内核头文件，接受一定风格侵入
- **与core/协调**：在Linux兼容性和core/一致性之间平衡

### 文档要求
- **代码注释**：关键逻辑必须充分注释
- **模块文档**：主要模块说明职责、接口、使用方式
- **决策记录**：重要设计记录在`doc/ai/DECISIONS.md`

---

## 常见命令

```bash
# 构建和运行
make ARCH=x86_64 config
make ARCH=x86_64 user    # 生成用户payload
make ARCH=x86_64 build   # 构建完整集成镜像
make ARCH=x86_64 run     # 运行

# 多架构（示例）
make ARCH=aarch64 config && make ARCH=aarch64 user && make ARCH=aarch64 build
```

---

## IPC RPC框架使用指南

### 📡 何时使用RPC框架

**使用场景**：当系统调用需要与服务器进程进行request-reply IPC通信时。

**典型用例**：
- 文件系统操作（VFS server）
- 进程管理操作（proc server）
- 其他需要全局序列化的资源操作

### 🏗️ RPC框架架构

**核心组件**：
- `include/linux_compat/ipc/rpc.h` - RPC接口定义
- `linux_layer/ipc/rpc.c` - RPC实现
- `doc/linux_compat/protocols/IPC_RPC_FRAMEWORK.md` - 详细文档

**两种server模式**：
1. **Request-Reply**：客户端发送请求，等待服务器响应（如VFS）
2. **One-Way**：客户端发送消息，不等待响应（如clean_server）

### 🔧 客户端使用模板

**基本用法**：
```c
// 1. 创建或查找reply端口
Message_Port_t* reply_port = ipc_rpc_port_lookup_or_create("vfs_cli_<pid>");

// 2. 查找服务器端口
Message_Port_t* server_port = thread_lookup_port("vfs_listen");

// 3. 发送RPC请求并等待响应
i64 result = ipc_rpc_call(server_port, reply_port,
                         MY_OPCODE, "pu", user_ptr, size);

// 4. 清理引用
ref_put(&server_port->refcount, free_message_port_ref);
ref_put(&reply_port->refcount, free_message_port_ref);
```

**VFS专用封装**：
```c
// VFS系统调用使用vfs_ipc_request_response封装
i64 result = vfs_ipc_request_response(KMSG_OP_VFS_GETCWD,
                                     VFS_KMSG_FMT_GETCWD,
                                     user_buf, size);
```

### 🖥️ 服务端使用模板

**Request-Reply（coop）**（如 VFS）：
```c
static ipc_rpc_coop_queue_t g_q;

static ipc_rpc_coop_disp_t on_req(ipc_rpc_coop_job_t *job, u16 opcode,
                                  const kmsg_t *km, i64 *result_out)
{
        error_t e = ipc_rpc_coop_nested_call(job, BACKEND_PORT, BE_OP, "s",
                                             path);
        if (e == REND_SUCCESS || e == -E_REND_AGAIN)
                return IPC_RPC_COOP_PARKED;
        *result_out = -LINUX_ENOSYS;
        return IPC_RPC_COOP_HANDLED;
}

static void my_server_thread(void)
{
        ipc_rpc_coop_queue_init(&g_q);
        ipc_rpc_coop_server_loop(MY_SERVER_PORT_NAME,
                                 my_service_id,
                                 MY_RESP_OPCODE,
                                 "q",
                                 on_req,
                                 &g_q,
                                 NULL,
                                 NULL);
}

static void my_server_init(void)
{
        Message_Port_t* port = create_message_port(MY_SERVER_PORT_NAME);
        my_service_id = port->service_id;
        register_port(global_port_table, port);
        gen_thread_from_func(&server_thread_ptr,
                             (kthread_func)my_server_thread,
                             "my_server_thread",
                             percpu(core_tm), NULL);
}
DEFINE_INIT(my_server_init);
```

**One-Way服务器**（如clean_server）：
```c
void clean_server_thread(void)
{
        // 合作式 listen（勿再引入 per-msg worker 池）
        /* Shared clean_listen; one thread per CPU all recv this port. */
        ipc_server_coop_loop(CLEAN_SERVER_PORT_NAME, on_message, poll, NULL);
}
```

### ⚠️ 关键注意事项

1. **端口命名约定**（权威：[`doc/linux_compat/protocols/PORT_NAMING.md`](doc/linux_compat/protocols/PORT_NAMING.md)）：
   - 先定身份 `(service, cpu, local_id)`，再拼字符串；全局表禁止无结构撞名
   - Listen：`{service}_c{cpu}`（或文档标明的全局 `{service}_listen`）
   - Worker：`{service}_c{cpu}_w{wid}`
   - Client reply：`{service}_cli_{pid}`
   - Nested VFS→backend reply：TLV `t` = `@n<cookie>`（**不**注册 port；leaf `ipc_transfer_message`）
   - 历史名如 `*_server_port` / `ipc_wk_*` 仅过渡期；新代码勿再发明第三套

2. **消息格式**：
   - 请求：业务参数格式 + `'t'`（reply port 名，或 nest token `@n*`）
   - 响应：默认`"q"`（单个 i64）；nest reply 用框架 `IPC_RPC_NEST_RESP_*`

3. **错误处理**：
   - 对 blocking-recv client：`ipc_rpc_reply` 或 coop `NEED_REPLY`+`try_send`
   - 对 nested VFS：`ipc_rpc_nest_reply_transfer`（勿对 nest 用 reply-port rendezvous）
   - 避免客户端卡在`recv_msg`等待

4. **引用计数**：
   - 使用`ref_put`释放端口和消息引用
   - 遵循core的引用计数规则

5. **服务ID**：
   - 使用端口的`service_id`而非硬编码常量
   - 确保消息路由正确

### 📚 相关文档

- `doc/linux_compat/protocols/` - **通信协议目录入口**（[`README.md`](doc/linux_compat/protocols/README.md)）
- `doc/linux_compat/protocols/PORT_NAMING.md` - **全局 port 命名约定**
- `doc/linux_compat/protocols/IPC_RPC_FRAMEWORK.md` - RPC框架详细文档
- `doc/linux_compat/protocols/EXIT_CLEAN.md` - exit / clean_server / wait4
- `doc/ai/IPC_MESSAGE.md` - IPC消息机制（envelope）
- `include/linux_compat/ipc/rpc.h` - API接口

---

## 总结

**AI角色**：在linux_layer/验证快速构建Linux兼容层的可行性

**最高约束**：⚠️ **core/修改必须得到用户确认**

**工作方式**：遵循架构原则，迭代式测试，保持与Linux测例兼容

**质量标准**：遵循AI_CHECKLIST.md和INVARIANTS.md，保持与core/相同质量

开始工作前，请先阅读本文档，然后深入相关的`doc/ai/`和`doc/linux_compat/`文档。
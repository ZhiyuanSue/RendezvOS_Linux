# core 原语族谱与能力缺口（按需读）

**这是什么**：[`CLAUDE.md` §2.1](../../CLAUDE.md) 的明细附录。入口文档只留结论（对象模型、port 是会合点、唯一硬缺口）；**八族谱表、细粒度锁清单、扩展点、v0.1 已具备项**这些"查一次就够"的明细都在这里，写代码前按需读入。

**什么时候需要**：要用一个还没用过的 core 能力时；怀疑"core 到底给没给这个"时；review 里要判断"这段是不是在重造 core 已有的轮子"时。

**一句话结论**：原语**成族**给你（八族，下表），唯一硬缺口是**没有"睡到某个将来事件"的原语**——其余"看起来缺"的东西，多半是 core 已经用另一种形状给过了（见 §3、§5）。

---

## 1. 八族谱表

右列是该族的**用法真源目录**（46 篇主题文件之一）。

| 原语族 | 里面有什么 | 主题目录 |
|--------|-----------|---------|
| 任务与调度 | 线程创建与切换、per-CPU Task_Manager、`copy_thread`、ELF 加载、VSpace 所有权规则、创建时绑核、EBR 宽限期 | [`03-任务与调度/`](../../core/docs/v0.1/full/03-任务与调度/) |
| 内存 | buddy PMM、region 分配、kmalloc、`page_slice`、radix 页表、`map_handler`、`clone_vspace`（COW_PREP）、TLB、ASID | [`02-内存管理/`](../../core/docs/v0.1/full/02-内存管理/) |
| IPC | port / 消息 / 收发 / 具名 port / kmsg / RPC 序列化 | [`04-IPC/`](../../core/docs/v0.1/full/04-IPC/) |
| 陷阱与中断 | trap 分发、syscall 回调注册、IRQ 向量空间分配、APIC/PIC、GIC | [`05-陷阱与中断/`](../../core/docs/v0.1/full/05-陷阱与中断/) |
| 设备框架 | 固件树（ACPI/MADT、DTB、PCI）汇成设备树；`device_prepare` 映 MMIO + `dev_res`（带失败回滚）、`device_get_mmio`、`device_request_irq`（认领 + 挂 ISR + unmask） | [`09-平台模块/`](../../core/docs/v0.1/full/09-平台模块/) |
| SMP 与同步 | per-CPU、IPI、CPU 拓扑、MCS 锁 / `cas_lock` / barrier、TLB shootdown | [`06-SMP与同步/`](../../core/docs/v0.1/full/06-SMP与同步/) |
| 时间与定时器 | tick、`rendezvos_timer_event`（到期**把消息投给一个 port 或一条线程的 inbox**） | [`07-时间与定时器/`](../../core/docs/v0.1/full/07-时间与定时器/) |
| 基础设施 | 错误码与 panic、名称索引注册表、公共基础库、日志与控制台 | [`10-基础设施/`](../../core/docs/v0.1/full/10-基础设施/) · [`08-日志与控制台/`](../../core/docs/v0.1/full/08-日志与控制台/) |

**其中三族各藏了一条会咬人的硬事实**（§2 逐条展开）：**定时器只会发消息**（不会叫醒任何人）、**设备认领时就把 IRQ affinity 定成当前 CPU**、**同步族里没有任何会睡的锁**。[CLAUDE.md §2.6](../../CLAUDE.md) 那套等待映射就建立在这三条上。

---

## 2. 三条会咬人的硬事实

1. **定时器只会发消息。** `rendezvos_timer_event` 到期动作是"投一条消息给一个 port 或一条线程的 inbox"，不是"叫醒某个人"。所以超时只能靠**让定时器投进你等待的那个 port** 来实现——共用一个 port 就顺带保证了"到点一定有消息来"。
2. **`device_request_irq` 的 affinity 就是「当前 CPU」**，且 ISR 里没有可用的当前线程。→ 认领设备时所在的 CPU 决定 IRQ 落在哪个 CPU；ISR 只能做 ack + 往 port / inbox 投消息，**任何"在 ISR 里等"的写法都不成立**。
3. **同步族里没有任何会睡的锁。** 只有 MCS 锁、`cas_lock`、barrier，抢不到只会原地 turn。→ 兼容层里每一次手写自旋都是**裸奔的等待**，下面没有人在替它兜底（[CLAUDE.md §3.3](../../CLAUDE.md) 有界铁律的机制根据）。

---

## 3. "别自己加锁"：core 共享结构自带的细粒度锁

免锁的正当依据是**这条流是该状态的唯一推进者**（单执行流，[CLAUDE.md §2.5](../../CLAUDE.md) ②），不是"我觉得没人并发"。在此之外还要记住反面：**别反过来误判成"共享结构得我自己加锁"**。core 每个共享结构都自带细粒度锁：

- zone 级 PMM 锁
- 线程的 `sched_lock`
- 名称索引锁
- `vspace_lock`
- kmalloc 锁
- radix 的 L0 + L2 分段锁

兼容层的纪律是**别在外面再套一把大锁**（只会把并行度换成死锁风险），不是"自己补锁"。

---

## 4. 扩展点

| 扩展点 | 形态 | 用途 |
|--------|------|------|
| trap / syscall / page_fault 回调注册 | core 提供注册入口 | `linux_layer` 挂在 syscall 回调下面（[CLAUDE.md §2.2](../../CLAUDE.md)） |
| 线程 append 生命周期 hook | 线程上的 `linux_thread_append_t` 挂钩 | 见 [`APPEND_HOOKS.md`](APPEND_HOOKS.md) |
| `should_block_hook` | **入队之后、真正睡下去之前**最后一次反悔机会 | 复查条件；漏掉它 = 丢唤醒。见 [`MODEL_WAIT_POINTS.md`](MODEL_WAIT_POINTS.md) 的 hook 零件 |
| per-CPU idle persona | 系统侧投递借用 | 没有当前线程也能投消息（ISR、 teardown 路径） |

---

## 5. core 没有的东西（最容易假设错）

- **没有通用 mutex / semaphore / waitqueue / workqueue。**
- 真正的缺口只有一个，说准：**core 没有"睡到某个将来发生的事件"这个原语。** 互斥有、定时器有、会合点有，唯独没有"把自己挂到某个条件上、由别人叫醒"。→ 所有 Linux 式阻塞（futex / wait / sleep / 等 I/O）都必须**用 port + 定时器自己搭**，标准搭法见 [`MODEL_WAIT_POINTS.md`](MODEL_WAIT_POINTS.md)。
- **没有 Linux 设备模型**：没有 probe / deferred probe，没有 softirq / workqueue / irq threading，没有 sysfs，设备树启动后基本静态。→ 多方共用一个设备，只能收拢成 server。
- **per-CPU 的**：Task_Manager、调度队列、kmem 路由。默认 `SMP=4`、`MEM_SIZE=256M`。

**v0.1 已经有了**（别按更旧笔记假设缺失）：

| 项 | 状态 |
|----|------|
| 用户态 FPU/向量上下文 | 已有（evolution E13） |
| `rand64` / `getrandom` | 已有（E14） |
| 运行期 CPU 迁移 | **仍开着**（E3，远期项） |

远期项清单：[`core/docs/v0.1/evolution/TODO.md`](../../core/docs/v0.1/evolution/TODO.md)。

---

## 6. 真源与引用规则

- **"怎么用 core" 的唯一真源**：[`core/docs/v0.1/full/`](../../core/docs/v0.1/full/)（46 篇，目录 `00-总览` … `11-测试`）+ `core/include/` 拿准确签名。本页只是**目录 + 坑位提示**，签名与语义一律回 core docs / 头文件。
- ⚠️ `core/docs/v0.1/compat/` 是**计划中还没写**的手册——目录在、内容没有，**不得作为来源引用**。
- 发现未文档化的 core helper → 提案给对应 `v0.1/full/` 主题文件，**不要**在本仓复制一份，也不要改 `core/`（须走提案、由维护者提交）。

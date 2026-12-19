# RendezvOS_Linux - AI Collaboration Guide

本文件是每个会话开工前必读的入口。它按**渐进顺序**组织：

- **§1–§2 基本事实**：这个项目在验证什么、内核长什么样。先读这两节，否则下面的规则读起来像一堆无来由的禁令。
- **§3 硬约束**：全部由 §2 的事实推出，每条标出「为什么」和权威真源在哪。
- **§4–§9 索引与流程**：按需加载，不要求一次读完。

**本文不写 API 用法、代码模板、参数格式。** 它们会随一次 commit 过期（本文曾因此攒下 4 处失真内容）。要查怎么写：`doc/linux_compat/protocols/` 与 `include/linux_compat/` 头注释；要改规则：改那些文件，不要在本文复制第二份。

---

## 1. 这个项目在验证什么

**命题**：AI 能否在一个**稳定内核框架**之上，快速构建出一个可用的 **Linux 兼容层**——200-300+ syscall、双架构、以测例为导向迭代，同时代码质量对齐 `core/`。

这不仅仅是"写一个 OS"，而是一次**可行性验证**。所以两件事优先级最高：

1. **`core/` 不动**——它是被验证的"地基"，也是质量基准线。它的 API 面一旦被兼容层需求带着走，实验就失去意义。
2. **一切结论以启动后的实测为准**——双架构配对跑过才算证据（见 §5 验证门）。

全文目标与对 core 的契约：[`GOALS_AND_CORE_CONTRACT.md`](doc/linux_compat/GOALS_AND_CORE_CONTRACT.md)。

### 现状（一句话）

混合内核已能跑真实 Linux 用户态：virtio-blk 上 FAT32 文件的读写、fork/execve/信号/wait4、page cache、mount 到 cpio/ramfs 的全链路都在。当前排队的工作看 [`NEXT_PLAN.md`](doc/linux_compat/NEXT_PLAN.md)，缺口索引看 [`PROGRESS.md`](doc/linux_compat/PROGRESS.md)。

### 两道验证门（唯一判据）

| 门 | 命令 | 最近一次配对通过 |
|----|------|------------------|
| 用户态测例 | `make ARCH=<arch> run`（默认 `sh /disk/tests/run_all.sh`） | 2026-12-18，x86_64 + aarch64：`pass=53 fail=0` |
| server 入站消息套件 | `make ARCH=<arch> SERVER_UT=1 run` | 2026-12-18，x86_64 + aarch64：`pass=93 fail=0 skip=6` |

两道门**一次 boot 只能跑一道**（原因见 §9 坑 1）。历史配对记录只追加进 [`CROSS_ARCH_VERIFICATION_LOG.md`](doc/linux_compat/CROSS_ARCH_VERIFICATION_LOG.md)。

---

## 2. 内核模型（基本事实，必读）

**本节每小块只讲三件事：它是什么、它干什么用、以及 §3 要引用的那条事实。** 展开的明细（原语谱表、等待点对照、完整调用链、现网写法）在各小块末尾指向的真源里；留在本文的只有"不看就会写错代码"的那一层——本文每次 compaction 后会被重新读入，而 `doc/` 不会。

### 先定个性：这不是微内核，是混合内核

`core/` **不是微内核**，只是**按微内核思路组织的内核框架**（对象模型极小、能力边界清楚、跨模块靠消息——微内核的形状），但它**不追求微内核的隔离收益**：热路径刻意留在与 core 同一个地址空间里直接调 C 函数。**最终形态是混合内核**（[`GOALS_AND_CORE_CONTRACT.md`](doc/linux_compat/GOALS_AND_CORE_CONTRACT.md) 的「方案 A」）：高频语义直接压在 core 原语上，只有需要全局序列化的部分收拢成 server。

这条取向是贯穿全文的因——**凡是隔离要多付的代价，这里都省下来换性能**，而省掉的每一项都换成一条必须由人守住的边：

| 省掉的隔离 | 换来什么 | 于是必须自己守住什么 |
|-----------|---------|-------------------|
| 单地址空间（server 是内核线程，不是用户进程） | 省掉特权级往返与跨空间参数搬运 | 分层只能靠 review 维持 → §3.4；**用户指针不能直接解引用** → §3.5 |
| 状态机内部免锁（§2.5 单执行流） | 省掉原子操作与锁序，也省掉竞态面 | 一条流上不许站住 → §3.2、§3.3 |
| 全局状态收拢成一条序列，而不是做无锁并发 | 逻辑简单、可推理 | 不许把 server 拆成 worker pool → §3.2 |
| 对象生命周期靠手工 `refcount` + 裸指针，没有句柄表/能力位 | 省掉句柄翻译与每次寻址的查表 | 每个引用都得有人认领、有人放 → §3.6 |

**这四行的共同点**：边界靠协议 + review 维持，不靠页表和特权级，所以违反它**既不编译报错也不 trap**，只会半年后变成没人敢动的环，或一次跑不出来的随机崩。将来哪些部分可以整体搬到用户态、边界为什么已经预留好：[`ARCHITECTURE.md` §4](doc/linux_compat/ARCHITECTURE.md)。

### 2.0 四个区域的划分

```
      用户态 Linux ELF（外部 user payload + rootfs cpio + 盘上 FAT32）
─────────────────────────────────────────────────────────────────────
  user_payload/   外部仓库产出的用户态二进制，不在本仓
─────────────────────────────────────────────────────────────────────
  linux_layer/    Linux 语义层。与内核同地址空间，是内核代码
  servers/        把全局状态收拢到一条执行序列上的内核线程 + 具名 port
─────────────────────────────────────────────────────────────────────
  core/           内核框架（按微内核思路组织的原语集），钉扎在 tag v0.1.2（工作区 e4dbda9）
```

| 区域 | AI 可改 | 一句话职责 |
|------|---------|-----------|
| `core/` | ❌（见 §3.1） | **与 OS 语义无关**的原语（族谱见 §2.1） |
| `linux_layer/` | ✅ | errno、pid 表、信号、fd 表、mount 表、brk/mmap 游标——**Linux 语义的唯一来源** |
| `servers/` | ✅ | 文件系统、块设备、exit/clean 等**需要全局序列化**的操作 |
| `user_payload/` | 外部 | 用户态程序与测例，独立仓库，`make user` 拉取（见 §9） |

上面两个 ✅ 里的代码**都是内核代码**：跑内核态、直接调 core 的 C API，与 core 的差别是**语义边界**而非特权级——所以分层没有硬件兜底（§3.4）。目录与模块职责：[`CODE_STRUCTURE.md`](doc/linux_compat/CODE_STRUCTURE.md)。

### 2.1 core 给了什么原语，以及**没**给什么

**是什么**：原语**成族**封装好给你（任务与调度 / 内存 / IPC / 陷阱与中断 / 设备框架 / SMP 与同步 / 时间与定时器 / 基础设施）。**对象模型只有线程 + VSpace，没有进程对象**——`create_thread` / `copy_thread` 收进去的 `VSpace*` 是被**接管的 live 引用**（漏 put = 泄漏，提前 put = UAF）；Linux 的 pid/tgid 全是兼容层自己的构造（堆上 `linux_proc_resource_t` + 线程上 `linux_thread_append_t`，[`DATA_MODEL.md`](doc/linux_compat/DATA_MODEL.md)）。

**下面三条是 §3 直接引用的**：

1. **⚠️ port 是「会合点」，不是「队列」**：没有对端来会合，`recv` 的调用者就停在原地。"想收消息又不想被卡住"在 port 上做不到，只能吃线程自己的 **inbox**（投进来就躺在队列里，何时处理由收的人决定）。§2.4 的形状与 §3.2、§3.3 的全部规则都从这里长出。
2. **唯一硬缺口 = 没有"睡到某个将来事件"的原语**：互斥有、定时器有、会合点有，唯独没有"把自己挂到某个条件上、由别人叫醒"；同步族只有 MCS 锁 / `cas_lock` / barrier，**它们都不会睡**。→ 一切 Linux 式阻塞必须**用 port + 定时器自己搭**（§2.6），搭的时候就自动落进 §3.3。**"缺 mutex" 绝不等于"我在兼容层手写自旋锁"**（§3.1）。
3. **反向的坑**：core 每个共享结构已自带细粒度锁，纪律是**别在外面再套一把大锁**，不是"自己补锁"。

三条会咬人的（规避方式都在明细文档 §2）：**定时器只会投消息、不会叫醒任何人** → 超时只能投进你正在等的那个 port；**`device_request_irq` 的 affinity 就是当前 CPU，且 ISR 里没有可用的当前线程** → "在 ISR 里等"不成立；**没有 Linux 设备模型**（无 probe / softirq / workqueue / sysfs）→ 多方共用一个设备只能收拢成 server。默认 `SMP=4`、`MEM_SIZE=256M`；Task_Manager、调度队列、kmem 路由都是 per-CPU。

**指针**：八族各含什么 / 细粒度锁清单 / 扩展点 / evolution 已具备项 → [`MODEL_CORE_PRIMITIVES.md`](doc/linux_compat/MODEL_CORE_PRIMITIVES.md)（**别凭旧笔记假设缺失**）。**core 用法的唯一真源** = [`core/docs/v0.1/full/`](core/docs/v0.1/full/)（46 篇）+ `core/include/` 的准确签名。⚠️ `core/docs/v0.1/compat/` 是**计划中还没写**的目录——目录在、内容没有，**不得作为来源引用**。

### 2.2 `linux_layer` 是什么，不是什么

**它不是一个进程，也不是设备驱动模型**，而是挂在 core 的 syscall 回调下面的一大段内核代码：用户 syscall 经 core trap 落到 `syscall_entry.c` 的大 switch，分支里**直接调 core 原语**（拿锁、改页表、建线程）。

**分工判据只有一条**：这件事需不需要一个**全局唯一的序列**？不需要 → `linux_layer/` 直调 core；需要 → 发消息给对应 server。**能直调就不走 IPC**（走一次就多一次会合延迟）。

再记一层：**Linux 语义的正确性只有兼容层负责**——errno 取值、pid 复用规则、`brk` 游标、信号屏蔽字语义、fd 表继承规则、`/proc` 该长什么样，core 一个都不管，也不会替你把错兜住。

switch 的形状与"哪些 syscall 各走哪条路"：[`ARCHITECTURE.md` §2](doc/linux_compat/ARCHITECTURE.md) · 目录与模块职责：[`CODE_STRUCTURE.md`](doc/linux_compat/CODE_STRUCTURE.md) · 分 Phase 的 syscall 清单：[`SYSCALLS.md`](doc/linux_compat/SYSCALLS.md)。

### 2.3 `servers` 是什么，什么时候才该建一个

> **一个 server = 一个（或一对）内核线程 + 它对外注册的具名 port**，把某类**全局状态**的操作收拢到一条执行序列上。

**建 server 的两个理由，一个都不占就别建**：① 需要一个全局单序列（mount 表、块设备请求队列、exit/clean）；② 自带状态机且必须串行访问设备（virtio-blk 队列、FAT32 元数据游标）。反例：把 `getpid` 或 `brk` 做成 server 调用——它们改的是 per-pid 状态，天然不需要全局序列，你只是给自己加了一次会合延迟。

**§3.2 的全部要求从这一句推出**：一个 server 对上游是 callee（收请求 → 处理 → 回复到 caller 给的 reply port）、对下游是 caller（发请求 → **等回复**）；于是"处理一条请求"如果中间要去等下级回复、等设备 I/O 或 IRQ，它就**不再是函数调用，而是一台状态机**。现网 7 个 server 各自是什么形态，见 §3.2 末。两个角色的对照表：[`ARCHITECTURE.md` §1.2](doc/linux_compat/ARCHITECTURE.md)。

### 2.4 一条真实调用链：`read()` 一个 FAT32 文件里的字节

```
用户线程 ─同步 syscall→ vfs 控制线程（持 vfs_listen，阻塞 recv 合法）
            → vfs 数据线程 → fat32 数据线程 → blkdev 数据线程（填 vq、kick，然后返回）
              以上三个数据线程都⚠️ 不持有任何 port，只吃自己的 inbox
              ★ 此刻链上没有任何人站在原地等 ★
设备完成 → IRQ → ISR ack → deliver_to(那条 blkdev 数据线程, IRQ_DONE)
            → blkdev 续跑 →回复 fat32 → fat32 续跑 →回复 vfs → vfs 续跑 → 用户线程返回
```

**三个必须记住的事实**（§3 的约束全从这里长出）：

1. **数据线程一个 port 都不持有**，因为 port 是会合点（§2.1 事实 1）：想"收到但不被卡住"只能吃 inbox，而 listen 已经交回控制线程了。
2. **对一条数据线程来说，IRQ 完成、callee 的回复、caller 的请求是同一种东西**——都是躺在它 inbox 里、带不同 opcode 的消息。所以处理代码不能按"我是被谁叫来的"分叉，只能按消息类型驱动状态机。
3. **一条链上任何一层"站在原地等"，整条链就楔死。** blkdev 数据线程若自旋等 IRQ，它就永远收不到那条正等它来取的 IRQ_DONE；于是 fat32、vfs 等不到回复，用户线程等不到 vfs。症状表现为**上层 IPC 永远等不到回复**，看起来像"IPC 挂了"，实际是中间某层在自旋——历史上这类 hang 反复被误判成 IPC bug。

**这不是风格洁癖，是被咬出来的。** 带逐跳注释的完整链（每一跳的角色、为什么只允许前两跳阻塞）：[`ARCHITECTURE.md` §1.1](doc/linux_compat/ARCHITECTURE.md)。

### 2.5 ⚠️ 单执行流：兼容层的执行模型

**它是 core 侧提出、兼容层负责兑现的设计**：[`04-00-支持IPC的无锁MSQ队列实现.md`](core/docs/v0.1/full/04-IPC/04-00-支持IPC的无锁MSQ队列实现.md) 原话——"……最终的目的是，为了让兼容层实现的代码，可以以单执行流的方式实现，以规避复杂的内核并发实现问题"。协议侧用法见 [`FAT32_FSM.md`](doc/linux_compat/protocols/FAT32_FSM.md) §0。**它同时指三件事，别只读第一件**：

**① 一个 Linux 任务 = 一条内核执行流。** 处理 syscall 不派生 worker、不换手接着跑：用户线程陷进内核后走的那条流，就是这条 syscall 的完整生命周期。所以"这个任务在内核里等"只有一个物理含义——**这条流挂在某个 port 上**。用户线程挂住无损；**server 数据线程挂住 = 这条线上所有请求一起停摆**。

**② 一条状态机 = 一条消息序列。** 进度记在自己的状态里、由消息事件往前推一格（FAT 数据线程的 `fat32_step_t` 步进游标），不靠多流并发推进。**省掉的不只是锁和原子操作，而是竞态面本身**：同一台状态机不可能同时处于两个状态，"这里要不要加锁"在设计阶段就不存在了（= §2.0 表里"状态机内部免锁"那一行）。

**③ 等待与唤醒各只有一个动作。** 睡 = 把自己挂到一个 port 上（或腾开位置、让别人把消息投进自己的 inbox）；醒 = 有人**投一条消息**。没有条件变量、没有 waitqueue、没有"叫醒一组人"。于是任何 Linux 阻塞语义都被压成同一个问题：**这条流挂在哪个 port 上，谁来投这条消息**——下一节就是它的搭法。

两条推论：流不许分裂 → §3.2 禁 per-msg worker pool（它同时作废 ① 和 ②）；等待必须是"可被消息叫醒的挂起" → 自旋等既不是 ① 也不是 ③，它就是 §2.4 事实 3 的楔死（**§3.3 的机制根据，不是纪律口号**）。

### 2.6 把阻塞 IPC 当通用等待原语：Linux 阻塞模式的映射

core 不给 waitqueue（§2.1），但给了比"自己写自旋"好得多的出路：**阻塞式 port 接收本身就是一个通用等待原语**——可定向叫醒、可超时、可被信号打断。父进程等子进程退出、futex 等一个值变、nanosleep 等到期、syscall 等一次磁盘完成，在这套模型里是同一件事：**挂到一个 port 上，条件满足时有人投一条消息**。

每个等待点都是同一套**七件套**（缺任一件就会变成挂死或误唤醒）：**内嵌的匿名 port**（不进全局表，随宿主销毁）· **睡前先捞一遍 pending** · **唤醒方做一次尽力而为的 deliver**（ISR 等没有当前线程的路径借 per-CPU idle persona 投）· **`should_block_hook` 复查条件** · **core 定时器投同一个 port 做超时** · **再投一条 INTERRUPT 消息做可中断** · **pending 队列 / 重读权威状态兜底**。

其中两条是硬事实，不是搭法的风格选择：**① 投给一个没有等待者的 port 不会排队**，直接返回 `-E_REND_AGAIN`（`-E_REND_PORT_CLOSED` 要当作"已送达"）→ 兜底不是防御式冗余，而是被这条强制推出的；没有它，落在"检查条件"与"睡下"之间的那条消息就永久丢失。**② Linux 的阻塞语义几乎都是"条件已变就别睡"**，而 core 里**唯一**能把检查插在"入队之后、真正调度走之前"的钩子就是 `should_block_hook`（它必须快、绝不睡眠；跨 CPU 读别人写的标志要先 `arch_mb()`）——漏掉它 = 丢唤醒。

**写任何新等待点之前先读 [`MODEL_WAIT_POINTS.md`](doc/linux_compat/MODEL_WAIT_POINTS.md)**（七件套零件表 · 现网六个实现的「挂在哪 · 谁投这条消息 · 兜底」对照 · 自查四问 · 那次丢唤醒楔死的完整经过），**照同类抄，不要自创形态**。尚未落地的 `pause` / `sigsuspend` / `poll` / `epoll_wait` / 阻塞 pipe-socket **形状已经定了**（同文档 §4，进度看 [`PROGRESS.md`](doc/linux_compat/PROGRESS.md)）。**不要**手搓 waitqueue 或无界自旋"先顶着"——那是把 §2.1 的缺口原样复制一遍，再把 §3.3 的坑重踩一次；真认为 core 该补这个原语 → 按 §3.1 提案。

### 2.7 ⚠️ 用户指针：同地址空间换来的那条最锋利的边

§2 那张表里"省掉跨空间参数搬运"的代价就是本节。用户 VA 在内核态**能直接寻址**，所以直接解引用既不编译报错、也不在"恰好映射着"时出问题——它只在**那一页恰好没映射**时变成一次**内核态 #PF**，而本层没能力把它转成 `-EFAULT` → 整机 panic。**同一个 bug 在测例里跑一万次都对，换个 buffer 大小就楔死机器**：这类问题从不会以"本地复现"的方式出现。

四条判据（函数名、签名、错误码、4 KiB 叶子限制、现网写法都在真源的分工表与正反例里）：

1. **只能走兼容层的四个 `linux_mm_*_user` 包装**（机制 = 逐页 pin → 经 per-CPU 映射窗口拷 → 解 pin）。这条路径早就存在且够用（全仓 60+ 调用点）→ **碰用户内存不需要向 core 提任何能力**，不存在"没原语才绕"的豁免理由。
2. **`vs` 必须是发起者的 vs，因为传错比没映射更危险。** 包装按传进去的 `VSpace` 查页表，传错**不返回错误**，它会安静地读/写**另一个进程**的内存——本层唯一一种"**成功即数据损坏**"的失败模式。syscall 上下文拿发起者的 vs；**server 是内核线程，它自己的 `vs` 不是发起者的 vs**，消息里递过来的只是 `u64 user_va`，必须先解析成 owning task 的 `->vs` 再拷。
3. **`linux_mm_user_range_ok()` 只是门禁，不是证明**：它只证明这个值落在用户半区、没绕回内核区，**不证明任何一页有映射**。凭它就直接解引用 = 回到上面那句。
4. **部分拷贝不回滚**：中途失败时前面几页已经真的写进用户内存了，包装不撤销 → 多页循环只能按**短读/短写**上报，不能返回一个声称"什么都没发生"的错误码。

真源：[`LINUX_COMPAT_CODING_STYLE.md` §安全规范](doc/linux_compat/LINUX_COMPAT_CODING_STYLE.md)——**上面四条它都有**（含四个包装的分工表与正反例）。→ 约束见 §3.5。

### 2.8 ⚠️ 消息是一条引用，不是一块缓冲

`Message_t` 的生命周期由 `refcount` 管，所以"我手里这条消息"的物理含义是**我持有它的一个引用**，而引用只有两种正当去处：交给一个明确的下家，或者 `ref_put`。**它为什么值得单列**：错法既不报错也不 trap，后果只有两种且都极难查——**漏 put = 泄漏**（缓慢耗尽）、**多 put = 把一条还躺在别人队列里的消息释放掉**（下次有人取它就是 UAF），而且**都不会在改动的那次 boot 里暴露**。所以"怀疑泄漏就在某处补一个 put"是错的做法：先证明那个点是 owner。

五条判据（**每条对应的函数名与 `file:line` 只在真源的接力表里维护**，本文不复制第二份——本文曾因此攒过错的版本）：**① 所有权只在四个点移动**：创建（创建者那份引用仍归你，要立刻放）→ 放进**本线程的发送槽**（失败仍归你，成功也还没发出去）→ **发送调用成功即刻不再归你** → 接收出队非 NULL 即归你，且**这个循环出去的每一条路都要先放**。**② 释放 port 的函数按对象类型选**，不是按你记得住哪个选：具名 port 里的匿名 port 是**内嵌**的、不是独立堆对象，按独立对象释放会直接打乱分配器。**③ lookup 类调用交回来的是一个 live 引用**，每次都要配对 put，**包括提前返回的路径**。**④ reply port 在消息里以"名字字符串"走、所有权不随它转移**，而嵌套 token（`@n<cookie>`）**不是** port 名——误当 port 名发会 lookup miss，而 miss 在本层被当成"client 已经走了"（返回成功）→ **回复被静默丢弃，真正的嵌套等待方楔死**。**⑤ 载荷里的裸指针不携带所有权**：接收方要留就自己 `ref_get_not_zero` 取一份，发送方照常放掉自己那份。

→ 全部迁移点与 `file:line`：[`IPC_MESSAGE.md` §Message ownership](doc/ai/IPC_MESSAGE.md)。约束见 §3.6。

---

## 3. 硬约束（每条都由 §2 推出；违反 = 返工）

### 3.1 ⚠️ 不得主动修改 `core/`

**规则**：发现需要改 `core/` 时**立即停止实施**，提出详细方案（改什么 / 为什么 / 有无替代 / 影响面），**等用户确认**后才动手。用户 review 并迭代，**由用户手动提交**，AI 不负责提交。

**为什么**：见 §1——core 是被验证的地基与质量基准线，改动权保留给人。core 代码已过多轮迭代优化，代码 `v0.1.2` 已冻结。

**缺能力时的正确出路是提案，不是打补丁，也不是绕成歪语义。** 例如"缺 mutex"绝不等于"那我在兼容层手写自旋锁"（见 §3.3）。

### 3.2 ⚠️ 处理路径上有等待的 server，只能是 FSM 形态

**判据只有一条**（§2.3 末段：这条处理路径要不要等下级回复 / 设备 I/O / IRQ）：

| 情形 | 形态 |
|------|------|
| **有等待** | **FSM 控制线程 + 数据线程**，强制，无例外 |
| 无等待（纯内存，同步读完即回复） | leaf 单线程 coop loop，可豁免等待纪律 |
| 单向、不回复 | one-way coop loop |

**FSM 的形状**：控制线程持具名 listen，负责发现与 BIND（`IPC_FSM_OP_BIND` 交出数据 `Thread_Base*`）；数据线程只有一个 inbox 循环、**不持有任何 port**、inbox 空就 `schedule`。**禁止**在数据线程控制流里等设备或阻塞等 callee；**禁止** per-msg worker pool。

**为什么**：§2.4 事实 1（不持 port 才可能不阻塞）+ 事实 3（站在原地等 = 全链楔死）+ §2.5 ①②。worker pool 则把"全局单序列"和 §2.5 ② 的免锁前提一起扔掉。

**现网形态（勿凭旧笔记假设）**：`vfs` / `fat32` / `blkdev` = FSM 控制+数据；`cpio` / `ramfs` = leaf；`clean` = one-way。leaf / one-way 两种 coop loop 的 helper 名在 [`rpc.h`](include/linux_compat/ipc/rpc.h) 顶栏。

**权威**：[`IPC_RPC_FRAMEWORK.md`](doc/linux_compat/protocols/IPC_RPC_FRAMEWORK.md) 顶栏「强制规范」+ [`FSM_SERVER.md`](doc/linux_compat/protocols/FSM_SERVER.md)。API 以 [`include/linux_compat/ipc/fsm_server.h`](include/linux_compat/ipc/fsm_server.h)、[`rpc.h`](include/linux_compat/ipc/rpc.h) 的**头注释**为准。

**port 命名权威**：[`PORT_NAMING.md`](doc/linux_compat/protocols/PORT_NAMING.md)，尤其 §4b——按设备实例命名的 `blk_vdN_listen` / `fat_vdN_listen`（代码用的正是这个，**不是** `{service}_c{cpu}`）。当前在用的名字一律查它（§4b + §6 现状表），不要在别处留快照。

### 3.3 ⚠️ 有界等待铁律

兼容层（`linux_layer/` / `servers/` 及其辅助线程）里**每一次等待都必须有上界**——spin、join、排空、就绪轮询皆然。到界必须 `pr_error` 并返回错误码，让调用方能失败/重试，而不是把可恢复故障升级成全机 hang。

- **唯一**允许的「无界端点等待」：**用户线程**在同步 syscall 里等回复（§2.4 链首）。数据线程只靠 inbox 推进。
- 有界失败优先于"多等一会儿"：宁可返回一次 `-EIO` 让上层重试，也不接受无界阻塞。
- **新写等待点先照 §2.6 的七件套搭**（自查四问在 [`MODEL_WAIT_POINTS.md`](doc/linux_compat/MODEL_WAIT_POINTS.md)）；确实落不进那张表（例如"等 N 个事件中任一个"）→ 先把设计写进 `doc/linux_compat/` 再实施。
- 铁律**不约束 `core/`**。core 侧真的等不死 → 定性为「兼容层使用缺陷 / core bug / 需向 core 提能力补充」三者之一（走 §3.1），都不允许在兼容层私自改成无界等待。

**为什么**：§2.1 事实 2——每一次手写自旋都是**裸奔的等待**，下面没有人在替它兜底；而**超时能力一直是有的**（定时器投消息，§2.6），所以"没法给它做上界"从来不成立。一个无界等待会把"某次 I/O 失败"这种可恢复故障升级成"整机不可用"，而且现场表现为上层 IPC 永远等不到回复，把你引向错误的排查方向（§2.4 事实 3）。

**踩过的现场**：启动期等 virtio buffer 完成的老路径正是"阻塞 recv + 自旋"**两层无界叠在一起**，丢一次唤醒就把 blk leaf 楔死，表现为 FAT 的 LOOKUP / READ 中途永久挂住——**完整经过与注释位置**见 [`MODEL_WAIT_POINTS.md` §6](doc/linux_compat/MODEL_WAIT_POINTS.md)。铁律正文真源：[`FSM_SERVER.md`](doc/linux_compat/protocols/FSM_SERVER.md) §0。

### 3.4 分层方向不可逆

`core/` 模块**不得**回调 service/server 模块（即使链接期符号可见）。跨层启动顺序走 initcall（initcall 的 BSP / per-CPU 语义见 [`IPC_MESSAGE.md` §Init and layering](doc/ai/IPC_MESSAGE.md)；线程 append 侧的同类钩子见 [`APPEND_HOOKS.md`](doc/linux_compat/APPEND_HOOKS.md)）。
发现分层不够用时，缺口记进 `doc/linux_compat/` 或 `doc/ai/` 并按 §3.1 提案；**不要**用"core 里加个 weak 符号""extern 一个函数指针"这类办法偷偷把方向倒过来——三区同处一个地址空间（§2.0），这种倒转编译和启动都发现不了，只会在半年后变成一坨没人敢动的环。

### 3.5 ⚠️ 内核代码不得直接解引用用户指针

**规则**：`linux_layer/` 与 `servers/` 里访问用户 VA，**只能**走 `linux_mm_load_from_user` / `linux_mm_store_to_user` / `linux_mm_load_cstring_from_user` / `linux_mm_copy_user_range`。禁止把用户指针强转成内核指针再解引用，禁止自己重写一套页映射窗口循环，禁止凭 `linux_mm_user_range_ok()` 通过就直接读。需要拷贝给用户的东西，先进内核缓冲再走包装。

**`vs` 必须是发起者的 vs**：syscall 上下文用 `linux_current_vs()`；server 从消息里拿到 `u64 user_va` 时，必须解析成 owning task 的 `->vs`（现网正确姿势在真源里），**绝不能用 server 线程自己的 `vs`**。多页拷贝失败时按短读/短写上报（§2.7 判据 4）。

**为什么**：见 §2.7——越界既不报错也不 trap，只在"那一页恰好没映射"时把一次本可返回 `-EFAULT` 的失败升级成内核态 #PF → 整机 panic；而 `vs` 传错是**成功即损坏**，连累到谁都没法从现场反推。包装路径（§2.7 判据 1）早就存在且够用 → 这条不存在"没原语才绕"的豁免理由。

**真源**：[`LINUX_COMPAT_CODING_STYLE.md` §安全规范](doc/linux_compat/LINUX_COMPAT_CODING_STYLE.md)（包装分工表 + 正反例 + server 侧解析 `->vs` 的现网写法 + 不回滚/短写）· 包装签名以 [`include/linux_compat/linux_mm_radix.h`](include/linux_compat/linux_mm_radix.h) 头注释为准。

### 3.6 ⚠️ 消息引用：先证明自己是 owner，再决定交给谁或放掉

**规则**：每条 `Message_t` 从创建或接收出队到手，出口必须唯一——交给一个明确下家，或 `ref_put`。**照 §2.8 的五条判据逐条自查**（对应函数名与 `file:line` 只在真源接力表里），其中两条最容易写错：**发送调用成功后绝不再放**；**接收循环的每条出路（含 interrupt / port-closed / opcode 不符 / decode 失败）都要先放**。

- 嵌套 token `@n<cookie>` 的回复只走 `ipc_rpc_reply_to_caller`，不走 `ipc_rpc_send_reply`（§2.8 ④）。
- **怀疑泄漏时不许随手补 put**——先在真源那张接力表上定位 owner；补一个多余 put 比漏一个更难查。

**为什么**：§2.8——多 put = 释放一条还躺在别人队列里的消息（UAF），漏 put = 泄漏；两者都表现为随机崩或缓慢耗尽，且都**不会在改动的那次 boot 里暴露**。

**真源**：[`IPC_MESSAGE.md` §Message ownership — 引用接力](doc/ai/IPC_MESSAGE.md)（含全部迁移点与 `file:line`）· 契约见 [`include/linux_compat/ipc/rpc.h`](include/linux_compat/ipc/rpc.h) 里 `ipc_rpc_deliver_owned` 的头注释。

### 3.7 ✅ AI 自由区域

`linux_layer/`、`servers/`、`include/linux_compat/`、`tests/`：在 §3.1–§3.6 与 §6 原则内自主实现，不必逐处请示。

---

## 4. 该读什么（渐进加载，按需取）

**别一次读完。** 按你此刻要做的事取一行：

| 你要… | 先读 | 然后 |
|-------|------|------|
| 想知道现在该干什么 | [`NEXT_PLAN.md`](doc/linux_compat/NEXT_PLAN.md) | [`PROGRESS.md`](doc/linux_compat/PROGRESS.md) 找缺口；I/O 主线看 [`IO_PERF_PLAN.md`](doc/linux_compat/IO_PERF_PLAN.md) |
| 写/改任何代码 | [`AI_CHECKLIST.md`](doc/ai/AI_CHECKLIST.md) + [`INVARIANTS.md`](doc/ai/INVARIANTS.md) | 按区域去上面两个入口 README 里对应那一类 |
| 写/改 syscall 语义 | [`SYSCALLS.md`](doc/linux_compat/SYSCALLS.md)（**别看顶栏旧日期**） | 对应子系统的 `*_IMPLEMENTATION_STATUS.md` |
| 碰消息 / port / server 的形态 | [`protocols/README.md`](doc/linux_compat/protocols/README.md) 挑对应一篇 | 头注释 + [`IPC_MESSAGE.md`](doc/ai/IPC_MESSAGE.md) |
| 提交前 | [`TEST_MATRIX.md`](doc/ai/TEST_MATRIX.md) | 结果追加进 [`CROSS_ARCH_VERIFICATION_LOG.md`](doc/linux_compat/CROSS_ARCH_VERIFICATION_LOG.md)（**只追加**） |

（碰用户 buffer、收发引用、写等待点、查 core 能力这四类的真源指针已经写在 §2.6–§2.8、§2.1 末尾，此处不重复列。）

上面这张表就是本文全部的索引；**逐篇明细表不在这里复制**——抄一份必然随一次 commit 失真（本文曾因此攒下 4 处错）。三个入口 README 各管一片：

- [`doc/ai/README.md`](doc/ai/README.md) — 协作机制与横切模式。每次变更必读的两篇：[`AI_CHECKLIST.md`](doc/ai/AI_CHECKLIST.md)（强制机制见 §5）、[`INVARIANTS.md`](doc/ai/INVARIANTS.md)。
- [`doc/linux_compat/README.md`](doc/linux_compat/README.md) — 兼容层设计，同时是 **live 文档分类真源**（N 导航 / P 政策 / W 协议 / L 活跃方案 / S 状态 / B 测例 / E 证据）：**新文档先归类再落地**，放不进任何一类就归档或删除；"某篇属于哪一类、现在什么状态"一律查它，不要在本文留快照。协议篇入口 [`protocols/README.md`](doc/linux_compat/protocols/README.md)。
- [`core/docs/v0.1/full/`](core/docs/v0.1/full/) — **"怎么用 core" 只有这里**（签名以 `core/include/` 为准）；远期项看 [`evolution/TODO.md`](core/docs/v0.1/evolution/TODO.md)。`core/docs/` 不写兼容层内容，compat 文档不重复 core 用法指南；发现未文档化的 core helper → 提案给对应主题文件，不要自己复制一份。

---

## 5. 工作流程

### 标准流程

实现/提议 → AI_CHECKLIST 审查 → 验证 → 用户确认 →（批准后）ASSIST_HISTORY 追加

### AI_CHECKLIST 的三个强制机制（不是可选项）

1. **Required Output Per Change**：每批变更都要产出五段结论——不变量 / 失败路径 / 锁与引用计数顺序 / teardown 行为 / 验证（或明确的阻塞项）。**缺任一段 = 审查未完成。**
2. **Failure Path Strategy Template**：每条有意义的失败路径必须选定 `Rollback / Fail-fast / Drain / Panic` 之一，并写出 post-condition（什么仍有效）。
3. **Mandatory Update Mechanism**：review/debug 中发现新模式，必须**同一批变更里**改 checklist + 追加 Pattern Log；审查才算闭环。

### `core/` 变更流程

见 §3.1：发现需求 → **停止** → 提方案 → 用户确认 → 实施 → 用户 review/迭代 → **用户提交**。

### 验证门

**迭代式测试、以测例为导向**——这是本项目的主要推进方式，不是收尾动作。§1 那两道门只跑测例，所以**没有测例的改动等于没进过门**：新增或修正一条 Linux 语义，就在同一批变更里配上对应测例（用户态语义 → payload 里的 `tests/`；server 入站消息协议 → `SERVER_UT=1` 套件）。该改哪一类测例：[`TEST_MATRIX.md`](doc/ai/TEST_MATRIX.md)；测例在外部 payload、不在本仓这个坑见 §9 坑 2。

- **记录**：运行了什么（make / test / boot），或**明确说明未运行及原因**。
- **不声称正确性**：除非有验证结果或维护者审查。
- 默认**不提交**，留 diff 给维护者；只在用户明确要求时 commit。
- 本机无法编译/启动时（当前开发机就是）：做静态核对（符号是否存在、调用点、宏、路径、头文件），把 `make` 交给维护者——**不要**把"没跑"写成"应该没问题"。

### 调试流程（遇到崩溃/卡死必读）

**先定性再 dump**：卡死先查**消息序 / nest cookie / 步进游标是否被 restart**——多数楔死是 §2.4/§3.2 的协议序错了，不是竞态。**禁止**加设备 mutex 或自旋「绕过」：那正是 FSM 形态要消灭的东西，而且会亲手把 §2.4 事实 3 的楔死做出来。

1. `make ARCH=x86_64 run LOG=true`，看问题类型与大概位置（**`qemu.log` 只有带 `LOG=true` 才生成**）
2. 死循环会重复打印 → `timeout 20s make ARCH=x86_64 run LOG=true` 截断
3. `make ARCH=x86_64 dump` 生成 **objdump.log**（`dump` 依赖 `build`，可能触发重编译，导致 objdump.log 与手上那份 qemu.log 不是同一次构建——需要配对时先 dump 再 run）
4. 在 qemu.log 找地址 / 寄存器 / 异常类型 → 在 objdump.log 反查符号 → 结合源码定位根因

---

## 6. 关键架构原则

原则层面；§3 是它们的强制执行版本，分层与形态的判据在 §2.0–§2.3。

- **复用先于新建**（写 `linux_layer` / `servers` 之前）：先查 [`core/docs/v0.1/full/`](core/docs/v0.1/full/) 对应主题目录（八族映射见 [`MODEL_CORE_PRIMITIVES.md` §1](doc/linux_compat/MODEL_CORE_PRIMITIVES.md)）+ `core/include/`——**已有能力必须复用**，勿重写 radix、kmsg、port、append、设备认领、定时器的轮子。唯一硬缺口「睡到某个将来事件」（§2.1 事实 2）统一按 §2.6 补，**勿各模块手写 spin 循环**；要 core 补能力走 §3.1。
- **内存**：机制在 core、**策略在 `linux_layer`**（fork/COW、清映射；真源 [`MM_AND_COW.md`](doc/linux_compat/MM_AND_COW.md)）· **虚存真源是 radix 页表**，不建独立 VMA 子系统、不另建分配器（页走 `page_slice`/region，对象走 kmalloc）· 区分 `KERNEL_HEAP_REF` 与用户 `VS_Common`：走错引用域 = 释放路径走到另一个分配器。
- **并发**：MCS 锁的 `me` 参数必须是**当前 CPU** 的 percpu slot · **免锁要说出依据** = §2.5 ②（这条流是这个状态的唯一推进者），不是"我觉得这里没人并发" · 怕跨 CPU 错过唤醒：读别人写的状态前 `arch_mb()`，唤醒方的更新与扫描之间也要有配对屏障（§2.6 ②）· **teardown**：修改其他 CPU 的调度列表前必须同步。

---

## 7. 多架构支持

**当前实现范围：仅 x86_64 与 aarch64**，§1 两道门都必须**成对**跑过并记进验证日志（单架构通过不算过门）。兼容层源文件只在这两个 ARCH 下参与编译，其他 ARCH 得到**空的源文件列表**——镜像"能启动"但完全没有 `linux_layer`/`servers`；**riscv64 尚未实现**，别按目标清单假设它可用（兼容架构列表看 `Makefile`）。

架构相关代码从设计阶段就隔离到 `arch/`（正面例子 `linux_layer/signal/arch/` 的信号 save/restore，而不是内联 `#ifdef` 塞在 deliver 里）。

---

## 8. 代码风格和文档

- **正确性 > 风格一致性**；必要时用 Linux 内核头文件，在与 `core/` 的一致性之间取平衡。注释说明**为什么**（不变量、约束、被否决的负例），不复述代码在做什么。细节：[`LINUX_COMPAT_CODING_STYLE.md`](doc/linux_compat/LINUX_COMPAT_CODING_STYLE.md)
- **决策**：重要设计记进 [`DECISIONS.md`](doc/ai/DECISIONS.md)
- **变更记录必须对应本篇实际改动**：不替没改过的文档补记，不写"已核实无误"式空条目邀功。`core/docs/v0.1/full/` 里已 review 的文档不碰（除非用户点名）；`doc/linux_compat/`、`doc/ai/` 与本文全部由 AI 维护，发现失真/断链/自相矛盾就主动修

---

## 9. 常见命令

**唯一真源是 `Makefile` 与 `core/script/make/`。** 本节只列入口和「从命令里看不出来的坑」；参数语义以 Makefile 为准，本节不复制它。

```bash
make ARCH=x86_64 config            # 必须带 ARCH；会 clean 并写 core/Makefile.env
make ARCH=x86_64 user              # 生成外部 user payload（离线加 USER_SKIP_GIT=1）
make ARCH=x86_64 run               # build + run（build 自动校验 user / 打 rootfs / 造 disk.img）
make ARCH=x86_64 SERVER_UT=1 run   # server 入站消息套件；另有 dump / fmt
```

会咬人的三点：

1. **`SERVER_UT=1` 与 `/init` 互斥**：该模式跑完套件直接 poweroff，不起 shell。所以 §1 那两道门**必须分两次 boot**。
2. **默认 boot 命令是 `sh /disk/tests/run_all.sh`**（`make config` 注入），而它在**外部 user payload** 里、不在本仓；本仓 `rootfs/` 只是 initramfs（`/init` 与 busybox 仍在 cpio 里，`/` 还没 pivot 到盘上）。改测例不改 payload 等于没改。
3. **`DUMP=true` 只是给编译加 `-g`，不生成任何日志**（生成日志的是 `run LOG=true`）。`DBG=true` → QEMU `-s -S`，停在入口，看起来像卡死。

---

## 总结

**开工顺序**：§2 内核模型 → §3 的硬约束（它们都只是 §2 的推论，不看模型就记不住约束）→ [`NEXT_PLAN.md`](doc/linux_compat/NEXT_PLAN.md)（现在干什么）→ `AI_CHECKLIST.md` + `INVARIANTS.md`（怎么写才不翻车）→ 对应 `protocols/` 协议篇 → `core/docs/v0.1/full/`（core 用法）。

**模型四句话**：core = **按微内核思路组织的内核框架**、整体是**混合内核**（§2 开头）· 原语成族给你，唯一缺口是"睡到将来事件"（§2.1）· 执行模型 = **单执行流**，一个任务一条流、一台状态机一条序列（§2.5）· 一切 Linux 阻塞语义 = **挂到一个 port 上 + 有人投一条消息**（§2.6）。

**六条最高约束**：`core/` 改动须用户确认 · 会等待的 server 只能是 FSM · 所有等待必须有界 · 分层不可逆 · 用户指针只能走包装 · 消息引用先证明 owner。**后三条违反时既不编译报错也不 trap**，只在随机崩或数据串台时才现身。

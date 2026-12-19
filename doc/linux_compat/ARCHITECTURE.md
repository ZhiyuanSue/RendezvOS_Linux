# 架构：混合内核 + 可演进微内核

> **规划与 core 边界（维护者）：** [`GOALS_AND_CORE_CONTRACT.md`](GOALS_AND_CORE_CONTRACT.md)  
> **core API 用法：** [`core/docs/v0.1/full/README.md`](../../core/docs/v0.1/full/README.md)（按主题分区；旧 `USING_CORE.md` / `GUIDE.md` 已废止）

## 1. 分层

```mermaid
flowchart LR
  subgraph payload [User payload]
    App[libc or static app]
  end
  subgraph linux_layer [linux_layer]
    Entry[syscall_entry.c]
    Proc[proc_compat registry wait]
    MM[linux_mm radix_tree]
  end
  subgraph core [core]
    Sched[schedule Task_Manager]
    VS[VSpace radix_tree map_handler]
    IPC[ports messages]
    Trap[trap syscall page_fault]
  end
  subgraph servers [Kernel servers optional]
    Clean[clean_server]
    Coord[proc_coordinator]
    PF[cow_fault_handler]
  end
  App --> Entry
  Entry --> Proc
  Entry --> MM
  Proc --> Sched
  Proc --> VS
  MM --> VS
  Proc --> IPC
  MM --> IPC
  Trap --> PF
  Coord --> IPC
  Clean --> IPC
```

- **linux_layer**：Linux 语义（`fork`/`wait`/`mmap` 标志解析、错误码、`brk` 游标等）。进程/线程扩展区通过 **append hook 表** 挂接 core（见 [`APPEND_HOOKS.md`](APPEND_HOOKS.md)）。
- **core**：调度、IPC 原语、地址空间对象、radix tree、页表操作、trap 分发。
- **servers**：与现有 [`servers/clean/clean_server.c`](../../servers/clean/clean_server.c) 同构的内核线程 + 端口；按需新增。

`linux_layer/` 与 `servers/` 里的代码**都是内核代码**：跑在内核态、直接调 core 的 C API。它们与 core 的差别是**语义边界**，不是特权级——这正是"分层"只能靠 review 维持、没有硬件兜底的原因（ [`CLAUDE.md` §3.4](../../CLAUDE.md) 因此是硬约束）。四个区域的划分与「AI 可改」边界见 [`CLAUDE.md` §2.0](../../CLAUDE.md)，目录与模块职责见 [`CODE_STRUCTURE.md`](CODE_STRUCTURE.md)。

### 1.1 一条真实调用链：`read()` 一个 FAT32 文件里的字节

这是本层最热的一条路径，也是 [CLAUDE.md §2.4](../../CLAUDE.md) 那三条事实的现场版本。**每一跳都标出"这里允不允许站在原地等"**：

```
用户线程              唯一被允许「发请求后原地阻塞等回复」的角色
   │  同步 syscall
   ↓
vfs 控制线程          持有 vfs_listen。在这里阻塞 recv 是合法的——
   │                  它的全部工作就是等下一条请求，等不到就该闲着
   │  建/复用数据线程，把请求转交
   ↓
vfs 数据线程          ⚠️ 不持有任何 port，只吃自己的 inbox
   │  查 vnode / page cache；未命中 → 向 fat32 发请求
   ↓
fat32 数据线程        同样只吃 inbox；算出 LBA → 向 blkdev 发请求
   ↓
blkdev 数据线程       同样只吃 inbox；填 virtqueue、kick，然后返回
   ↓
（关键：此刻链上没有任何人站在原地等）
   …
设备完成 → IRQ → ISR ack → deliver_to(那条 blkdev 数据线程, IRQ_DONE 消息)
   │
   ↓  blkdev 状态机续跑 → 回复 fat32 → fat32 续跑 → 回复 vfs → vfs 续跑 → 用户线程返回
```

**为什么只有第一跳与第二跳允许阻塞**：阻塞 `recv` 的代价是"这条流停在这里"，而控制线程的全部工作就是等下一条请求，它闲着正是设计意图；数据线程一旦被停住，它身上挂着的那条请求（以及排在它后面的全部请求）就一起停住——见 [`CLAUDE.md` §2.4 事实 3](../../CLAUDE.md)。

### 1.2 同一个 server 的两个角色

| 相对谁 | 它是 | 它要做的事 |
|--------|------|-----------|
| 对上游（`linux_layer` 或更上层 server） | **callee** | 收请求 → 处理 → 回复到 caller 给的 reply port |
| 对下游（下级 server / 设备） | **caller** | 发请求 → **等回复** |

于是"处理一条请求"如果中间要去等下级或等设备，它就不再是函数调用，而是一台**状态机**：收到请求是一个状态，下级回复到了是另一个状态，设备 IRQ 到了又一个状态。[`CLAUDE.md` §3.2](../../CLAUDE.md)（FSM 形态强制）的全部要求都从这一句推出。

## 2. 原则：能直接调 core 则不调 IPC

`linux_layer` **不是一个进程，也不是设备驱动模型**，而是挂在 core 的 syscall 回调下面的一大段内核代码：

```
用户态 syscall
      ↓  core trap → 已注册的 syscall 回调
linux_layer/syscall/syscall_entry.c   ← 一个大 switch（case 清单看 SYSCALLS.md，不在此维护数量）
      ↓
   ┌──────────────────┴──────────────────┐
   ↓ 能直调 core 就别走 IPC              ↓ 必须找 server
   brk / mmap / fork / clone / exit       一切碰文件系统的
   getpid / getppid                       mount / umount
   signal / rt_sigaction / sigreturn      （全局状态在 server 那条线上）
   futex / nanosleep / clock_gettime
   uname / arch_prctl / …
```

**分工判据只有一条**：这件事需不需要一个**全局唯一的序列**？不需要 → 在 `linux_layer/` 直接调 core 原语（拿锁、改页表、建线程）；需要 → 发消息给对应 server。

- **机制与调用顺序**（锁序、IPC 步骤、exec/fork 原语）：见 [`core/docs/v0.1/full/04-IPC/`](../../core/docs/v0.1/full/04-IPC/) 与 [`core/docs/v0.1/full/02-内存管理/`](../../core/docs/v0.1/full/02-内存管理/) — **不在此重复**。
- **本层策略**：哪些 syscall 走直接 core、哪些走 server，见下文 §3 与 [`SYSCALLS.md`](SYSCALLS.md)。
- **何时用 IPC**：全局单序列策略（pid、父子表、wait 的可选集中化）、或避免锁序爆炸；处理线程不得是发起者自身。
- **Port 如何命名**：全局表字符串必须按 [`PORT_NAMING.md`](protocols/PORT_NAMING.md) 编码 `(service, cpu, local_id)` / client id；禁止无结构撞名。

## 3. IPC 串行化 vs 显式锁

| 手段 | 适用 |
|------|------|
| **单消费者 server + 请求/响应** | 全局进程登记、`fork` 记账（可选）、与 clean_server 类似的跨 CPU 回收协调的 **策略面** |
| **细粒度锁（core 已有）** | Radix tree 两层锁（L0 big lock + L2 per-band lock）、`vspace_lock`、`sched_lock`、PMM zone 锁 |
| **per-CPU 数据** | 当前线程/调度队列（见 `doc/ai/INVARIANTS.md`） |

**演进**：
- ✅ **Phase 1 完成**：用 `linux_layer` 内 **proc_registry**（基于core锁机制）维护进程注册表
- 📋 **阶段 2（可选）**：将 **同一数据结构的操作** 迁到 `proc_coordinator` 单线程，**消息格式**可预先按阶段 2 设计，减少二次重写

## 4. 与微内核的关系

- 今日：**策略在 linux_layer，原语在 core，部分工作在 servers**。
- 明日：`proc_coordinator` / `cow_fault_handler` 可迁 **用户态**，只要 **端口能力与消息布局** 稳定；core 只保留能力检查与映射操作。

## 5. SMP 与 vspace

- Radix tree 的 **两层锁机制** 支持多核扩展：L2 per-band lock（2 MiB 粒度）允许同一 vspace 内多线程并发操作不同区间。
- `map_handler` 的 **每 CPU `map_vaddr` 窗口** 约束仍然存在：在 **任意 CPU** 上遍历页表时须使用 **当前 CPU 的 `Map_Handler`**（见 `doc/ai/INVARIANTS.md`）。
- **fork/COW** 的 **执行** 通过 `linux_copy_vspace()` 和 `mm_user_utils_remap_page()` 实现，SMP 安全；`MM_AND_COW.md` 单独列「必须在 owner 上完成的步骤」。

## 6. 错误与可中断

- 阻塞类 syscall（`wait4`、将来 `pause` 等）需约定：与 `thread_status_block_*`、信号（若实现）之间的 **EINTR** 行为；在 `SYSCALLS.md` 按项勾选。

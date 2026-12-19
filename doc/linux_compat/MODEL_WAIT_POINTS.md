# Linux 阻塞语义 → port 等待映射（按需读）

**这是什么**：[`CLAUDE.md` §2.6](../../CLAUDE.md) 的明细附录，也是**本层所有等待点的唯一标准搭法**。入口文档只留一句结论和一个禁令；**七件套零件表**与**现网六实现对照表**这两张会反复查的表在这里。

**什么时候需要**：新写任何会阻塞的 syscall 或任何等待点之前（这不是可选项，[CLAUDE.md §3.3](../../CLAUDE.md) 要求先照这张表搭）；排查"丢唤醒 / 楔死 / 误唤醒"时；review 里判断某个等待点缺了哪件零件时。

**一句话结论**：core 不给 waitqueue，但**阻塞式 port 接收本身就是通用等待原语**——可定向叫醒、可超时、可被信号打断。父进程等子进程退出、futex 等一个值变、nanosleep 等到期、syscall 等一次磁盘完成，在这套模型里是同一件事：**这条流挂到一个 port 上，条件满足时有人往这个 port 投一条消息**。

---

## 1. 七件套零件表

每个等待点都是同一套零件，**缺任一件就会变成挂死或误唤醒**：

| 零件 | 用它做什么 | 为什么非它不可 |
|------|-----------|--------------|
| **等待点 = 一个内嵌的匿名 port** | 嵌在等待者自己的对象里（waiter 结构 / 线程 append），不进全局 port 表 | port 是**唯一**能被定向叫醒的地方；匿名 → 归属清晰、随宿主一起销毁 |
| **睡 = 阻塞接收，且睡前先捞一遍 pending** | 先非阻塞试收"早到的消息"，再进阻塞接收 | 消息可能正好落在"检查条件"与"睡下"之间；而**投给一个没有等待者的 port 不会排队**，直接返回 `-E_REND_AGAIN` → 所以每条唤醒路径都必须有兜底（最后一列） |
| **醒 = 有人投递** | 唤醒方做一次尽力而为的 deliver；**ISR 等没有当前线程的系统路径要借用 per-CPU idle persona 投递** | 非阻塞、不排队：没人等就立刻 AGAIN，唤醒方绝不会被反卡。`-E_REND_PORT_CLOSED` 要当作"已送达"处理（对端已经走了，重试没有意义） |
| **复查条件 = `should_block_hook`** | 已入队、尚未真正调度走之前回调一次；判定"不该睡"就回滚入队并返回 AGAIN，上层重跑循环 | Linux 语义几乎都是"条件已变就别睡"（futex 值变了、信号 pending）。这是**唯一**能把检查插在"入队之后、睡下之前"的钩子；漏掉它 = 丢唤醒。它必须快、绝不睡眠；跨 CPU 读别人写的标志要先 `arch_mb()`（弱序架构上这是真 bug，x86 会替你掩盖） |
| **超时 = core 定时器投同一个 port** | 定时器到期把 EXPIRE / CANCEL 消息投进这个 port | 定时器只会发消息、不会叫醒人；共用一个 port 就顺带保证了"到点一定有消息来" |
| **可中断 = 再投一条 INTERRUPT 消息** | 信号到达时给这个 port 投一条中断消息，收循环认出它 → `-EINTR` | Linux 的"阻塞 syscall 被信号打断"在这里就是多一种 opcode（`-ERESTARTSYS` 的对应物） |
| **兜底 = pending 队列 / 重读权威状态** | 投递 AGAIN 就落一份到等待者自己的 pending 里，或者睡前干脆重读真正的状态源 | 由第 2 行的 AGAIN 语义**强制推出**，不是防御式冗余 |

---

## 2. 现网六个实现（照抄同类，不要自创形态）

| Linux 阻塞模式 | 挂在哪 / 谁投这条消息 | 代码 | 唤醒落空时的兜底 |
|---------------|---------------------|------|----------------|
| **`wait4` 等子进程** | 父进程持一个 per-proc wait port；**投递方不是子进程本身**，而是 `clean` server 在 exit 处理序列里投 `EXIT_NOTIFY` | [`proc/proc_wait_ipc.c`](../../linux_layer/proc/proc_wait_ipc.c) + [`servers/clean/clean_server.c`](../../servers/clean/clean_server.c) | **两级**：AGAIN → clean 侧排一条 retry job 下一轮再投；仍不成 → 落 `pending_exits`，`wait4` 进阻塞前先捞 |
| **`futex` WAIT / WAKE** | 每个 waiter 内嵌匿名 port + `should_block_hook` 复查用户态字；WAKE 侧 deliver；超时用定时器挂同一 port | [`sync/sys_futex.c`](../../linux_layer/sync/sys_futex.c) | **用户态那个字本身就是权威状态**，睡前重读即可 |
| **`nanosleep` / 定时等待** | per-thread 匿名 sleep port，定时器投 EXPIRE / CANCEL | [`time/linux_time_sleep.c`](../../linux_layer/time/linux_time_sleep.c) | 信号侧投 CANCEL，睡眠者自己拆掉定时器 |
| **信号打断任意阻塞 syscall** | 只对"正 `block_on_receive` 且 port 匹配"的线程投一条 recv-interrupt | [`ipc/ipc_block_wake.c`](../../linux_layer/ipc/ipc_block_wake.c) | 状态不匹配就什么都不做——下次进睡前由 hook 兜住 |
| **等一次设备完成**（启动期，server 尚未成形） | 等待者内嵌 port，ISR 先 ack 再投 VQ_WAKE | [`virtio/virtio_device.c`](../../linux_layer/virtio/virtio_device.c) | 有界自旋 + 重读 `get_buf`；**这条路上真出过一次丢唤醒楔死 → §6** |
| **状态机看门狗** | 定时器到期把消息投给**数据线程自己的 inbox**（没有任何人"睡到超时"） | [`ipc/fsm_hang_timeout.c`](../../linux_layer/ipc/fsm_hang_timeout.c) | — |

---

## 3. 新写一个等待点：落地前自查四问

1. **这条流挂在哪个 port 上？** 它是内嵌在等待者自己的对象里、还是全局表里的？（前者是对的；后者会把归属搞散，也没人负责销毁）
2. **谁投这条消息，投给一个没有等待者的 port 会怎样？** 会返回 `-E_REND_AGAIN` 且不排队 → 那么"投递方"与"等待者进阻塞"之间的窗口必须有兜底（pending 或重读权威状态），且**睡前必须先捞一遍**。
3. **条件已变的时候，谁阻止我睡下去？** 必须是 `should_block_hook`，不是"检查完再入队"（那中间有窗口）。hook 里跨 CPU 读别人写的标志要先 `arch_mb()`。
4. **上界在哪？** 定时器投 EXPIRE / CANCEL 到同一个 port，或看门狗投 inbox。唯一允许的无界端点等待是**用户线程**在同步 syscall 里等回复。

落不进 §1 那张表（例如"等 N 个事件中任一个"）→ **先把设计写进 `doc/linux_compat/` 再实施**，不要顺手手搓一个 waitqueue 或无界自旋"先顶着"：那是把 core 的缺口原样复制一遍，还得把丢唤醒的坑重新踩一次。真认为 core 该补这个原语 → 按提案流程走（[CLAUDE.md §3.1](../../CLAUDE.md)）。

---

## 4. 还没全部落地的等待点（形状已定）

`pause` / `sigsuspend` / `poll` / `epoll_wait` / 阻塞 pipe-socket 尚未全部落地（**现状进度看** [`PROGRESS.md`](PROGRESS.md) / [`NEXT_PLAN.md`](NEXT_PLAN.md)），但**形状已经定了**：每个等待者一个 port + pending 兜底 + 睡前 hook，照 §1 与 §2 的同类实现抄。`poll` 这类"等多个源"需要在动手前先回答"多个 port 怎么一次等"——那是设计问题，按 §3 末走。

---

## 5. 相关的两条易错语义

- **子进程退出有两条互不相干的通道**：唤醒 `wait` 的 `EXIT_NOTIFY`，和送达 SIGCHLD 的那条。**SIGCHLD 不许让 `wait4` 返回 `-EINTR`**，否则测例语义直接错。真源：[`WAIT_AND_SIGCHLD.md`](protocols/WAIT_AND_SIGCHLD.md)。
- **投给已关闭的 port 返回 `-E_REND_PORT_CLOSED` 要当作"已送达"**：对端已经走了，重试没有意义。

---

## 6. 一次真实事故：两层无界等待 + 丢一次唤醒 = 全链楔死

启动期等 virtio buffer 完成的老路径是**两层无界叠在一起**：先阻塞 `recv`，取不到再自旋。丢一次唤醒就把 blk leaf 那条数据线程永久楔住，现场表现为 **FAT 的 LOOKUP / READ 中途永久挂住**——排查时看起来像"IPC 挂了"，实际是中间某层站着不动（[CLAUDE.md §2.4 事实 3](../../CLAUDE.md)）。

现在的形状就是 §2 表里"等一次设备完成"那一行：内嵌 port + ISR 先 ack 再投 VQ_WAKE + 有界自旋兜底 + 重读 `get_buf`。**注释就钉在 [`virtio_device.c`](../../linux_layer/virtio/virtio_device.c) 的等待函数上方**，改那段代码前先读它。

为什么这条值得单列：它是"有界等待铁律"（[CLAUDE.md §3.3](../../CLAUDE.md)）唯一的实证来源——铁律不是风格要求，而是**超时能力一直都有**（定时器投消息），所以"没法给它做上界"从来不成立；一个无界等待只会把"某次 I/O 失败"这种可恢复故障升级成"整机不可用"，还把排查方向引到 IPC 上去。

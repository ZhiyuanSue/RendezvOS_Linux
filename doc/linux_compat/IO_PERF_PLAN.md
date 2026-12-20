# IO_PERF_PLAN — 盘 I/O 流水线、Page Cache、预取与 Swap

状态：**S2 已实施并过门**（2026-12-19 维护者双架构四 boot 全过）；**S1 经二次盘点重切为 S1a/S1b/S1c（§1.2），未动代码**；S3 落点由 VFS readahead 改为 fat32 簇缓存（§3）。开案 2026-12-19。
动机：用户观察到外置测例明显慢于内嵌版本；瓶颈在盘路径。本 plan 给出四阶段设计与实施顺序。
前置阅读：[`archive/DISK_FAT32_PLAN.md`](archive/DISK_FAT32_PLAN.md)、[`protocols/FSM_SERVER.md`](protocols/FSM_SERVER.md)（§0 铁律）、[`MM_AND_COW.md`](MM_AND_COW.md)。

---

## 0. 现状盘点（代码为证）

### 0.1 读一次 4KiB 盘数据的完整链路

```
用户线程 read() → RPC → VFS data thr → nest READ → fat32 data thr
  → 按簇窗口拆段 → nest READ(seg) → blk data thr → virtio_blk_submit(512B)
  → kick → IRQ → ISR(ack+post) → blk harvest → nest 回复 → fat32 续跑 → VFS → 用户
```

一次 4KiB 簇 = **8 个 512B 请求**（blk `bounce` 仅 512B，`vfs_backend_blkdev.c:438`），
每请求一次 kick/IRQ/收割往返；深度 1（`virtio_blk.c:36` `inflight` latch）。
即延迟 ≈ 8×(提交+设备+中断投递) + 4 级消息往返。这是测例慢的主因。

### 0.2 已有的"缓存"家底

| 层 | 已有 | 缺 |
|----|------|----|
| VFS | `servers/vfs/vfs_page_cache.c`（1034 行）：path 键、page_slice、active/inactive LRU、逐出、单文件上限 256KiB；exec 走 `clone_inode`（首次 exec 后二进制页常驻）；read 路径 **hit-only** 探测（`vfs_fsm_io.c:123` `try_read_inode`）；WRITE/UNLINK/RENAME 处 `drop` | **盘文件 read miss 不回填**：`vfs_pcache_fill_slice_from_backend` 是同步 RPC 循环（`vfs_page_cache.c:454`），只在 exec/kern_load 阻塞上下文可用，FSM read 路径不敢用 |
| fat32 | FAT 表整表镜像 `fat_cache`（`fat32_rofs.c:45`，链查找零 I/O）；单扇区窗口游标 `sec_nr` | 目录簇/数据簇无缓存，LOOKUP/readdir 每次真读盘 |
| blk | 512B bounce 复用 | 无扇区缓存；单缓冲限制深度 |
| virtio | vq 层多描述符天然可用（`virtqueue_add` per-desc cookie、`num_free` 记账） | `inflight` 深度 1 是我们自己加的保守闩；**无 EVENT_IDX / 任何通知抑制**（全树 grep 无） |

结论：用户记忆无误——VFS page cache 确实"有搞"，且骨架比想象完整；缺的是**盘文件路径的 FSM 安全回填**，以及块层的吞吐形态。FSM 模型不仅不阻碍，反而正好是 miss-fill 的正确载体（回填天然发生在"下级回复消息"的 dispatch 里）。

### 0.3 二次盘点新增事实（2026-12-19，逐条对着代码核过）

这一节推翻了 §1.2 原稿的切法，先摆事实再改设计。

1. **整条链自上而下并发度都是 1，而且最上面的槽位最紧。**
   VFS 用**单个全局**"正在等下级"槽位 `vfs_fsm_running`（`vfs_fsm_core.c:19`；置/清在
   `vfs_fsm_io.c:201`/`:206`），每 job 只有**一个** PAGE_SIZE 中转缓冲
   （`vfs_fsm_io.c:123`），且一片一次 nested（`:41-53`）⇒ VFS 一次只有一片在飞。
   fat32 每实例单 `active` job；blk 单 `b->active` + 驱动 `b->inflight` 闩
   （`virtio_blk.c:36`）。**结论：块层加深到 K 之后，今天没有任何两个 blk 请求会同时存在。**
2. **4 KiB 被拆成 8 次串行往返，发生在 blk 内部、且是可去掉的**：上层给的作业本来就是
   一个簇（`vfs_backend_fat32.c:434-436` `blk_len = bpc`），是 blk 自己把 `j->chunk`
   钳在一个扇区内（`vfs_backend_blkdev.c:368-376`）并把 `nsectors` 硬编码成 1（`:393`），
   每段各 kick 一次（`:410`）。
3. **驱动与 vq 层本来就支持多扇区和批提交，零改动**：`virtio_blk_submit_dev(..., u32 nsectors, ...)`
   已把 `lens[1] = nsectors * 512`（`virtio_blk.c:148`）；`virtqueue_add` 每次自增
   `avail->idx`（`virtio_vq.c:172-176`），所以"提交 N 个、kick 一次"现在就能写。
4. **收割是单次 `virtqueue_get_buf`，无 drain**（`virtio_blk.c:196` ← `vfs_backend_blkdev.c:319`）。
   但 ISR 侧的"合并成一次触发"骨架**已经在了**：`blk_irq_notify` 用 CAS `irq_posted`
   把多次中断并成至多一条 `BLK_MSG_IRQ_DONE`（`vfs_backend_blkdev.c:610`）。
5. **通知抑制的真实约束（原稿的 EVENT_IDX 方案要改）**：`struct virtq_avail`/`virtq_used`
   是 **legacy 布局，没有 `used_event`/`avail_event` 尾部字段**（`virtqueue.h:24-39`，
   环大小也按 `3 + num` 算，`virtio_vq.c:17`）；feature 只 `want = VIRTIO_F_VERSION_1`
   （`virtio_blk.c:335`）；全树无 EVENT_IDX。现存的 `avail->flags = NO_INTERRUPT` 是
   **写一次**的：create 时置位（`virtio_vq.c:95`）、arm 时清零（`virtio_device.c:122`），
   此后常开 ⇒ 每个 used 一次中断。两条路互斥：**QEMU 在 EVENT_IDX 协商后不再看
   `NO_INTERRUPT`**（`virtio_should_notify` 优先用 used_event），所以不能两个都留着当保险。
6. **深度上限有硬数**：vq 深度取设备值封顶 256（`virtio_pci.c:314`、`virtio_mmio.c:175`），
   每请求占 3 描述符（hdr/buf/status）⇒ K ≤ 85，实际 K=8 足够。
7. **预取的前置状态一个都不存在**：全树无 readahead/预取代码或 TODO；可复用状态只有
   `file->offset`（推进点 `vfs_fsm_io.c:184`/`:270`），无"上次是否顺序"的历史。
8. **VFS 页缓存的淘汰是整条销毁**：页 LRU 链只维护不选受害者，`vfs_pcache_evict_one`
   直接销毁整个文件条目（`vfs_page_cache.c:303-329`）。⇒ 在 VFS 层预取会连坐逐出整条
   热文件；容量约束也只有"单文件 >256KiB 不缓存 + 64 条 soft max"，**没有全局字节预算**。

---

## 1. S1 — 块层流水线（"NAPI 化"）

### 1.1 为什么"留在中断处理程序里连收"不可行

Linux NAPI 本体：硬中断只做最小 ack → 关该设备中断 → 预算制 poll 连收 → 空了再开。
用户提议"中断后顺序处理后续同类中断且不退出 handler"方向正确，但**落点必须换**：
本项目的 FSM 铁律规定 ISR 只准 ack + 向 data inbox 投递（IPC_RPC_FRAMEWORK §4 第 4 条 / FSM_SERVER.md §2），
在 ISR 里 get_buf/回包 = 在中断上下文跑 server 业务，禁止。

正确等价形态 = 把"NAPI 的 poll 主体"放在 **blk 数据线程**：
一次 IRQ_DONE 消息触发一个**有预算的连收循环**，把 used ring 一次榨干，
期间用 virtio 通知抑制让设备少发/不发中断。语义等价，上下文合法。

### 1.2 三层重切 S1a / S1b / S1c（2026-12-19 二次盘点后）

**重切的唯一依据是杠杆**：§0.3 事实 1——链上并发度处处为 1，所以"深度 K / drain /
通知抑制"这三件事**今天没有消费者**（不会有两个 blk 请求同时存在，drain 每轮只会
收到一个完成）；而"4 KiB 被拆成 8 次 512 B 串行往返"是**每一条读写路径今天都在付的钱**。
故一刀拆三刀，各自独立过门、独立可回退。全部落在 `linux_layer/virtio/` + `servers/blkdev/`，
**不需要向 core 提任何案**。

#### S1a — 多扇区：去掉 blk 内部那 8 次串行往返（**下一刀**）

改动面只有一个函数：`servers/blkdev/vfs_backend_blkdev.c` 的 `blk_submit_segment()`。

1. `j->chunk` 不再钳在一个扇区内（现码 `:368-376`）。起点吸到扇区边界后
   `j->chunk = min(rounddown(j->len - j->done, 512), b->max_sectors * 512)`；
   不足一扇区的残段（首/尾）继续走**现有** bounce 单扇区路径。
2. 提交时 `nsectors = j->chunk / 512`（现码 `:393` 硬编码 `1`）。驱动与 vq 层零改动
   （`lens[1] = nsectors * 512`，`virtio_blk.c:148`）。
3. 整扇区段直接用上层给的内核缓冲做 DMA，只有 RMW / 首尾残段用 bounce。
   ⚠️ 这条把"DMA 目的必须是内核常驻 VA"从**隐含**变成**显式不变量**：blk 收到的
   一直是 server 侧内核缓冲（不是用户 VA，CLAUDE.md §3.5），改完要把这句写进注释，
   否则将来有人把用户 VA 递下来就是内核态 #PF。
4. `b->max_sectors` 保守取 8（= 4 KiB，当前唯一的实际作业粒度：一个簇，
   `vfs_backend_fat32.c:434-436` `blk_len = bpc`）。**不做 scatter-gather 多描述符**——
   簇缓冲本身连续，`addrs[1]` 单段够用。
5. `blk_advance_after_dma()` 的 RMW 第二笔（`:279-284`）与第一笔**共用** `b->bounce`，
   那里硬编码的 `1` **不动**（残段本来就单扇区；把它也改成 `chunk/512` 会打穿
   共用 bounce 的尺寸假设）。

**不改**：深度、kick 次数、收割、通知抑制、超时界。S1a 之后每次作业仍是
"一次 submit → 发布 WAIT_IRQ → 一次 kick → 一次收割"，只是那一笔搬 4 KiB 而不是 512 B。

风险面很小但要点名：`lens[1] = nsectors * 512` 是 u32 乘，把 `nsectors` 锁进
`b->max_sectors` 即无溢出；超时路径仍按现有"不释放 req、不清闩"（`virtio_blk.c:252-263`）。

#### S1b — 深度 K：把 `b->active` 单槽换成 K 个 per-job 槽

**先摆明收益条件**：这一刀只在"确实有并发请求要发"时有效 ⇒ 它的消费者是 **S3/S4**，
不是今天的读路径。内容（原稿 2/3/4/6 条落在这里）：

- `b->active` → `b->jobs[K]`，**K=8**。硬上限来自 §0.3 事实 6：vq 深度封顶 256、
  每请求 3 描述符 ⇒ K ≤ 85，取 8 已经够 S3 的窗口用。每槽自带：job 身份
  （fat32 nest token）、`vq_cookie`、**hang handle**、残段 bounce。
- `b->inflight` 闩（`virtio_blk.c:36`）→ 在飞计数。次序不变式不变，只是逐条重复 N 遍：
  submit×N → 发布 WAIT_IRQ → **kick×1**（`virtqueue_add` 每次自增 `avail->idx`，
  `virtio_vq.c:172-176`，所以"批提交 + 单次 notify"今天就写得出来）。
- **per-job hang handle（这刀的硬前提）**：现码 `b->hang` 是**每实例单句柄**
  （`vfs_backend_blkdev.c:92-99`、`:292`、`:403`）。深度 >1 后若不拆成 per-job，
  一笔在飞的 arm 会被另一笔覆盖 ⇒ 一次超时把别人的有界等待也变成无界，
  正是 §3.3 铁律要防的形状。
- bounce：只需要 **K 个 512 B**（残段 RMW 用），静态预分配、运行期不 kalloc。
  原稿"K 个 4 KiB 池"作废——S1a 之后对齐段直接用上层缓冲。
- 乱序完成合法：blk→fat32 的 nest 回复各带 job token，无按序假设（已核）。

**⚠️ drain 的判空条件（这一刀最容易写错的地方）**：循环条件必须是
`while (vq->last_used_idx != vq->used->idx)`，**不能**写
`while (virtqueue_get_buf(...) != NULL)`。原因：`virtqueue_get_buf` 返回 NULL 有**两种**
含义——环空（`virtio_vq.c:205-206`），以及"used id 越界，`last_used_idx++` 跳过一个条目
后返回 NULL"（`:222-226`）。今天的单次收割靠 `-E_REND_AGAIN` 下轮重试能扛过去；
drain 把"跳过一条"读成"空了"就会**静默丢弃剩余全部完成**，表现是 blk 少回 N 笔 →
fat32 等不到回复 → 全链楔死（CLAUDE.md §2.4 事实 3 的形状，且现场只会长在"IPC 挂了"上）。
预算 K 用尽时只许停在当前 `last_used_idx`，**不许**把游标对齐到 `used->idx`。

#### S1c — 通知抑制：动态 `NO_INTERRUPT`，**不用 EVENT_IDX**

**为什么不用 EVENT_IDX**（原稿第 5 条被推翻，三个硬理由）：

1. `struct virtq_avail` / `virtq_used` 是 **legacy 布局，没有 `used_event`/`avail_event`**
   尾部字段（`virtqueue.h:24-39`；环大小也按 `3 + num` 算，`virtio_vq.c:17`）⇒ 得先改环布局。
2. 现在 `want = (1ull << VIRTIO_F_VERSION_1)`（`virtio_blk.c:335`）而已，而 aarch64 那侧是
   `-device virtio-blk-device`（mmio，legacy/modern 都收，`Makefile:95-104`），
   协商不成就要留 legacy 退路 ⇒ **抑制机制必须在 legacy 上也成立**，
   而 `NO_INTERRUPT` 是唯一两边都有的。
3. 两个机制**互斥**：QEMU 的 `virtio_should_notify` 在 EVENT_IDX 协商后**不再看**
   `NO_INTERRUPT`（优先用 `used_event`）⇒ 不能"两个都开着当保险"。

**落地形状**（与 Linux 的 mask → drain → unmask → 复查 完全同构）：

1. IRQ_DONE dispatch 入口：`vq->avail->flags |= NO_INTERRUPT; virtio_wmb();`
   ——**先屏蔽再排空**，否则排空期间的完成又各打一条中断。
2. drain（S1b 那条 `last_used_idx != used->idx` 循环，带预算 K），逐个按 cookie 认领 job → 回 fat32。
3. `vq->avail->flags &= ~NO_INTERRUPT; virtio_wmb();` 然后**复查 `used->idx`**；
   若仍有新完成 → 自己再 drain 一轮。**这一句就是丢事件防护**（§1.4 表里 virtio 那行按它改写）。
4. 现存的 `NO_INTERRUPT` 是**写一次**的：create 置位（`virtio_vq.c:95`）、arm 清零
   （`virtio_device.c:122`）后常开 ⇒ 改成运行期反复读写后，`avail->flags` 是设备可见内存，
   **只允许 blk 数据线程写**（它是该状态唯一推进者，§2.5 ②），ISR 绝不碰。

收益条件同 S1b：深度 1 时每笔一次中断，抑制不掉任何东西 ⇒ **S1c 必须排在 S1b 后**。
轮询兜底保留（`blk_idle → blk_try_harvest` + `blk STALL`，`:594-606`）——它不是防御式冗余，
是被"投给没有等待者的 port 不排队"这条强制的（CLAUDE.md §2.6 ①）。

#### 原稿六点 → 新切法（留痕，便于回看为什么改）

| 原 §1.2 | 去处 |
|---|---|
| 1 多扇区（bounce 512B→4KiB） | **S1a**；但"4 KiB bounce"半句作废（对齐段直接 DMA 上层缓冲） |
| 2 深度 K / `inflight` 改计数 | **S1b**（+ 新增：per-job hang handle 为硬前提） |
| 3 bounce 池 K×4KiB 预分配 | **取消**，缩成 K×512B 残段 bounce |
| 4 批量收割 drain | **S1b**，判空条件按上面的陷阱改写 |
| 5 EVENT_IDX 抑制 | **S1c**，改动态 `NO_INTERRUPT`（理由 ①②③） |
| 6 乱序完成合法 | **S1b**（前提不变） |

### 1.3 验证

- **S1a**：唯一可观测收益是 `/disk/tests` 墙钟下降，所以**前后墙钟对比就是它的验收**；
  `run_all` pass 不回退 + 双架构。**必须配非对齐读测例**（`offset % 512 != 0` 的 read：
  head 残段 + 对齐中段 + tail 残段）——非对齐那半才是 S1a 的真实回归面。
  现有 payload 是否已覆盖非对齐读要在实施时确认（测例在外部 payload，本仓看不到）。
- **S1b**：`SERVER_UT=1` blk 组加"两笔同时在飞 + 批量收割"断言。
  ⚠️ 修正原稿一处**高估**：`servers/vfs/tests/test_msgs.c:152` 的
  `test_order_pending_reads` 走 harness 同步 RPC（`servers/ut/harness.c:130-153`
  → `ipc_rpc_call_named_va` 会等回复），两笔实际是**串行**的，根本没有并发在飞，
  所以它并没有为深度 K"铺路"。要断言并发，得绕开 RPC 直接往 blk 数据线程 inbox
  投两条请求（SERVER_UT 里已有直投形态的先例）。
- **S1c**：测例断言不了"少了几次中断"——只能数打印密度或读 QEMU 侧统计。
  把它定性成**行为等价 + 无回退**门（`LOG=true` 下 blk 相关打印密度作旁证），
  收益单独测。
- 三刀**各自独立过门、独立回退**，不与另两刀捆绑。

风险：深度 K 后 `submit while in flight` 这条保护网（`virtio_blk.c:128-131`）退化成
"计数 < K"，它**不再能挡住**"两条链同时提交"的次序 bug ⇒ 每条新 submit 路径必须自己
保证"submit → 发布 WAIT_IRQ → kick"次序（现网 kick 三站点已核）。

### 1.4 事件真源论：drain 出 ISR 为何普适（2026-12-19 讨论定案）

最初顾虑：EOI 必须在 ISR；server 是 RR 调度，等数据线程排到"不知丢掉多少
中断"。该顾虑对**"边沿即事件"模型**成立，对**有队列设备**不成立。判据与
virtio/物理硬件无关，不变量是：

> **凡能排队事件的设备，必有软件可读的状态（队列/状态寄存器）＝ 事件真源；
> 中断消息只是"醒来去看"的提示，丢提示 ≠ 丢事件。**

逐类硬件核对：

| 设备/总线 | 事件真源 | 丢事件防护 |
|------|-----------|---------|
| virtio | used ring（`used->idx`） | 置 `NO_INTERRUPT` → drain → 清位 → `virtio_wmb` → 复查 `used->idx`（§1.2 S1c；不用 EVENT_IDX 的三条理由同处） |
| 物理 NVMe（QEMU 模拟同规格） | CQ 项 + Phase bit | per-queue MSI-X mask → drain → unmask → 复查 CQ 非空 |
| 物理 AHCI | PxIS/CI 状态位 | 同上（mask + W1C + 复查） |
| 物理网卡（e1000/ixgbe/mlx5…） | ICR/CQ | Linux 即证：hardirq 只做 ack+调度，drain 全在 softirq/kthread——NAPI 本体从不跑在 hardirq；PREEMPT_RT 更把全部物理驱动强制线程化 |
| level-triggered INTx | 线电平＝设备现态 | EOI 后设备未清则线再触发；新事件必再中断，丢不了 |
| 纯脉冲、无状态可读的设备 | 无队列——1 IRQ = 1 事件 | 无东西可轮询，"一事一消息"与现行设计天然一致 |

关键区分：**EOI ≠ drain**。向中断控制器 ack 是唯一必须留在 ISR 的动作；
读设备队列/状态是另一个动作，可推迟到数据线程，只要"mask → drain →
重挂 → 复查状态"次序闭合竞态窗口——这正是物理设备驱动的普适做法。
RR 调度延迟是**延迟**问题不是**丢事件**问题；若实测延迟要紧，缓解手段是
blk 数据线程优先级 / ISR 移交预分配消息（禁 kalloc），而非 drain 进 ISR。

**第 2 层兜底（用户"ISR 内有界轮询"形态的正式收录）**：若上真实硬件碰到
①不可操作 mask 位、②状态不可读、③无法证明被屏蔽中断会重发——三条同时
成立的源，事件与消息 1:1 依赖才真正成立，推迟即丢。此时采用：ISR 内循环
`ack → 查设备状态/队列 → 有事件则向 data inbox post 一条消息 → 复查，
至多 N 次封顶`。**每次迭代仍只做 ack+post**（FSM_SERVER.md §1/§2 合法边界
不变，get_buf/回包业务仍禁入 ISR），N 为编译期上限。当前 virtio 路径用不
上此层，仅作为真实硬件准入时的设计预留。

---

## 2. S2 — Page Cache 收尾（盘文件回填）— ✅ 已实施（2026-12-19，待验证门）

### 2.1 实现：fill-on-reply，零新增等待

回填不引入任何新 I/O 与新等待——数据本来就在 read 续跑消息里到了 VFS。
实际落地形态比原稿多一个**请求吸附页尾**的前置，否则回填无事可做：

- **页吸附请求**：读路径 chunk_len 三处统一走 `vfs_fsm_rw_chunk_len()`
  （`vfs_fsm_io.c`）：READ 每轮 ≤ 一页且吸到所在页页尾（冷 miss 轮因此
  整页完成 → 可回填）；WRITE 不变（write-around）。吸附后 n 可能大于用户
  剩余需求 ⇒ resume 侧 `store = min(n, remaining)` 才写用户缓冲
  （**用户缓冲安全红线**：扩展字节永不进用户空间），offset/total 按 store
  推进，完整 n 在 offset 推进前交 `vfs_page_cache_fill_inode()`。
- `vfs_page_cache_fill_inode()`（`vfs_page_cache.c`）：纯 CPU + kalloc，
  数据 dispatch 上下文合法，无新等待。只收**完整覆盖**的页——部分抓到的页
  跳过（否则未读字节以零入缓存＝数据损坏）；跨 EOF 页按文件大小零填充，
  读取侧 `copy_from_entry` 以 size 钳制 ⇒ 填充字节永不被服务。跳过条件：
  mapped backend（cpio/ramfs 经自身 read_inode 自填）、size 超限 256KiB、
  目录；entry size 与 ino.size 不符 → 销毁重建（陈旧尺寸防御）；
  分配失败静默跳过（best-effort）。
- **页空洞正确性依据**：`page_slice_copy_from_mapped` 范围内任一页缺失即
  整体报错、无"部分成功"（`core/kernel/mm/page_slice_copy.c:40-43`）⇒
  稀疏回填只会退化成 miss → backend，读侧永不错读。
- 现有约束不动：read 入口仍 `try_read_inode`（hit-only）探测，命中轮同样
  页吸附（命中轮止于页界，缺口下一轮走 backend）；`fill_slice_from_backend`
  维持"只许阻塞上下文调用"。

### 2.2 失效矩阵（写路径正确性的全部来源 = 一切写都过 VFS）

| 事件 | 动作 | 现状（实施时已核对） |
|------|------|------|
| WRITE（含 fat 盘文件） | drop 整文件 | ✅ `vfs_fsm_io.c` resume WRITE 分支 `vfs_page_cache_drop` |
| TRUNC | drop | ✅ `vfs_fsm_path.c:581-582`（同处 `ino.size=0`） |
| UNLINK / RENAME / 目录变更 | drop | ✅ `namespace.c:814` / `1067-1068` |
| umount / remount | 全量 reset | ✅ `namespace.c:406` `vfs_page_cache_reset` |
| fat32 内部元数据写（FAT 表/目录项） | 不影响 VFS 数据页键空间（path 键） | — |

已知小坑（与改动前持平，非回归）：WRITE 不刷新在开 handle 的 `ino.size`
（全树仅 TRUNC 写它），`try_read_inode` 若拿陈旧 size 会少读——回填入口
自身用同一 size 做钳制，行为与既有读路径一致，一致性真源仍是 path 键
drop。写回缓存留 S2b，暂不排期。

---

## 3. S3 — 预取：落点从 VFS readahead 改到 **fat32 簇缓存 + 链上预取**

### 3.1 为什么不放在 VFS（原稿落点被推翻的理由）

原稿写在 VFS：read miss 且 `offset` 顺序推进时补发 W 个后续 chunk。四条理由说明
**fat32 才是这个缓存该待的地方**：

1. **簇已经是 fat32↔blk 的作业单位**（`vfs_backend_fat32.c:434-436` `blk_len = bpc`）。
   在 fat32 预取 = 直接把下一个簇塞进同一条提交路径，零尺寸换算；在 VFS 预取要再造
   "offset → 簇 → 扇区"的映射，而那套映射 fat32 已经有两份了。
2. **下一个簇是零 I/O 查询**：FAT 镜像 `fat_cache` 已在内存（§0.2），
   "链上下一个簇是谁"是一次内存读。⇒ **FAT 链本身就是顺序性预言机**，不需要维护任何
   "上次是不是顺序"的历史。而 VFS 侧只有 `file->offset`（推进点 `vfs_fsm_io.c:184`/`:270`），
   做顺序判定得新加 per-file 游标（§0.3 事实 7：这类状态一个都不存在）。
3. **顺带修掉 LOOKUP / readdir 的真实 I/O**：目录簇和数据簇一样**没有**被缓存（§0.2），
   所以打开一个文件要真的读盘目录簇——`run_all` 这种 open 密集的负载，瓶颈很可能就在这
   而不是数据读。同一个小缓存同时覆盖目录簇，等于白送 LOOKUP/readdir 的收益；
   放在 VFS 数据页缓存里永远吃不到这块（VFS 缓存键是路径，看不见目录簇）。
4. **不把 VFS 的单槽位改成并发**：`vfs_fsm_running` 是**单个全局**槽（§0.3 事实 1）。
   在 VFS 发预取，等于先把它改成 per-job 数组——那是比 S1b 更大的一刀，而且动的是
   整条链的入口。放在 fat32，VFS 一行不改。

### 3.2 设计

- **键/值**：`(fat 实例, 簇号) → 4 KiB 簇数据`。数据簇与目录簇同一张表、同一个键空间
  （目录簇本来也是簇）。
- **容量与淘汰**：每 fat 实例 **64 簇 = 256 KiB**、LRU、**逐出粒度 = 单簇**。
  ⚠️ 这条是硬要求：VFS 页缓存的逐出是**整条文件条目销毁**（§0.3 事实 8），
  照它抄会让热文件被一次预取连坐清空。fat32 侧新写，不复用 `vfs_page_cache` 的链表。
- **触发**：一次数据簇读完成后，顺着 FAT 链看后 W 个簇：命中缓存的跳过，未命中的
  作为**独立 blk 作业**发出（窗口 W ≤ S1b 的 K，取 4）。目录簇读同规则
  （目录通常连续几簇，收益直接）。
- **完成侧**：预取作业的回复**只回填缓存、不回复任何人**——与 S2 的 fill-on-reply
  完全同一形状（纯 CPU + 已在手的缓冲，不引入新等待）。fat32 的步进游标
  （`fat32_step_t`）**不与预取作业交织**：预取作业自成一组 slot，
  回复按簇号认领，绝不复用请求作业的状态位。
- **失效**：全部发生在 fat32 自己这条单执行流上，故免锁（§2.5 ②）。三类事件逐出对应簇：
  ① 本状态机发出的 WRITE 作业落盘（含 RMW 残段写回）；② FAT 表元数据写；
  ③ 目录项写。盘上没有第三方写者（一切写都过 VFS→fat32，同 §2.2 失效矩阵的前提），
  所以这三条就是完整的失效集。
- **停发条件**：缓存满且无可逐出（全部被 WRITE 钉住）、或在飞预取已达 W ⇒ 直接不发。
  **不许为了塞预取去逐出刚被读热的簇**——预取是 best-effort，宁可不发。
- **正确性红线**：这是**只读**缓存，任何时刻整体丢弃都是安全的；写路径必须先逐出再写，
  永不允许"写盘后仍从缓存读到旧簇"。这条一旦破，表现是 FAT 元数据/文件内容随机回退，
  极难从现场反推。

### 3.3 依赖与代价

- **必须排在 S1b 之后**：深度 1 下预取的请求只会排在 blk 单槽后面（§0.3 事实 1），
  收益只剩"隐藏 fat32 的 CPU 时间"，且还会把 blk pending 队列压长。
- **代价要说清**：预取到的簇若没被读到，就是纯浪费的一次 I/O（盘带宽 + vq 描述符 +
  256 KiB 内存）。v0 不做 stride/工作集检测，只用链上顺序，误判场景是"随机读大文件"——
  那种负载下 W 个预取大概率全废。实测若明显吃亏，再加"连续两次链上未命中即停发"。
- **与 S4 的耦合**：这块缓存是**新出现的一块常驻字节**，`§4.5` 的回收协调者要把它
  列为第一档 shrink（比 VFS 页缓存更该先丢：它是纯冗余副本，丢了只是 refault 一次）。
  → 实施 S3 时同步在 §4.5 那张图里加一行 `fat32 簇缓存 shrink(nr)`，别等 S4 开工才发现没人认领。
- 与 S2 是**不同文件、不同 case**，各自独立可验证；两者叠加的顺序读收益是乘法
  （S3 让簇到 fat32，S2 让它进 VFS 页缓存）。

---

## 4. S4 — Swap

### 4.1 机制盘点（core 预留已在位）

| 需求 | 现成 |
|------|------|
| 缺页入口 | `arch_register_fixed_trap(TRAP_CLASS_PAGE_FAULT)`，compat 已注册（`linux_page_fault_irq.c`），COW + LAZY 零页先例 = "fault→alloc→map→fill→resume" 与 swap-in 同构 |
| 内存压力信号 | `pmm_set_reclaim_hook`（`core/include/rendezvos/mm/pmm.h:347`），**已预留、无人注册** |
| 撤映射 | shootdown 原语（见 MM_AND_COW / core vmm 文档） |
| 元数据真源 | radix 页表 leaf bookkeeping（`vmm_radix_tree.h:191`）；swap slot 号记 leaf/旁表，不另立 VMA |
| 磁盘 | 盘路径 S1 后足够快；swap 区走独立 raw 区，**不过文件系统**。现状：`make disk` 造 `disk.img`=**128MiB**(vd0) + `disk2.img`=**16MiB**(vd1)（`Makefile:132,135` 传给 `build_disk.py` 的容量参数）。swap 需把 vd1 扩到 ≥64MiB，或在 vd0 payload 之后留尾段 raw 区——两种都要改 `Makefile`/`build_disk.py`，属实施项 |

### 4.2 v0 设计（原型）

- **swap-in**（fault 侧）：leaf 标 SWAPPED → fault → 有界同步读 slot（fault 上下文 =
  用户线程执行流，是铁律允许的唯一端点等待；disk 超时界照旧）→ 插页 → 续跑。
- **swap-out**（回收侧）：水位触发 **kswapd 形态 reaper kthread**（不是 reclaim hook
  里直接干活）：选私有匿名页 → 写 slot → shootdown → 撤映射。
- **候选与老化**：v0 只换 private 匿名页（不碰 COW 共享页、不碰 kernel 页）；
  LRU 用 compat 侧旁表老化（core 若无 A-bit 透传则软件 age 计数）。
- **红线（死锁防护，违反即死机）**：
  1. swap 写回路径**不得** kalloc、不得进 VFS/page cache/fat32；
  2. bounce 池、job 槽、blk data 线程引用**全部预置/预 BIND/pin**；
  3. swap 页自身永不参与换出；
  4. 写回完成前页不许释放（先写盘、后 shootdown、最后 free）。

### 4.3 待用户确认的 core 问题（提案，不擅动 core/）

1. **reclaim hook 调用上下文语义**：`pmm.h:292/327/347` 的 hook 在分配失败路径
   同步调用——是否允许在 hook 内阻塞/发 IPC？v0 设计**默认不依赖**：hook 只做
   "踢 reaper + 本次分配返回 -E_REND_NO_MEM"，真回收在 kthread。若希望"hook 内
   同步腾页成功则分配续跑"，那是 core 语义/强度问题，由你定夺。
2. `pmm` 是否有 free-page 低水位查询接口（kthread 触发条件用）；没有则 compat 读
   zone 记账自算，不动 core。

### 4.4 边界情况（用户 2026-12-19 裁定：实施时再定，不现在拍板）

- **OOM 风暴次序**：N 个线程同时缺页/OOM，都要在 swap 线程跑起来之前把
  消息发出去；回收请求与分配请求的到达序没有全序保证（异步专线程形态）。
- **紧急通道分配枯竭**：极端下连"发紧急消息"本身的 kalloc 都失败。红线
  设计方向 = **pinned 应急池**：紧急消息槽 + bounce + job 槽静态预分配、
  永不进普通 free，把 §4.2 红线 2 从页层扩到消息层。
- **同步 vs 异步**：fault 侧同步等 swap-in（fault 上下文允许端点等待）与
  post 后挂起、swap 线程异步换入，两型设计上都立得住；实施时按实测延迟选。

### 4.5 与 page cache / 热度 / OOM 的耦合 = 回收协调（用户 2026-12-19 提出）

用户判断正确：完整系统的内存回收是一个汇聚点（"宏内核的一切都汇聚于
vm"）。v0 不回避汇聚，只把它收敛在**协调层**，各模块接口保持窄：

```
低水位 / 分配失败 → reaper kthread（唯一回收协调者）
  ├─ 0. fat32 簇缓存 shrink：逐最久未用的簇。它是**纯冗余副本**（盘上就是权威），
  │     丢了只是 refault 一次 ⇒ 最该先丢。S3 落地后才存在（§3.3）
  ├─ 1. vfs_page_cache shrink：逐 clean 文件页。write-around 下缓存页落盘
  │     即同步，drop 即可（ramfs 脏页先 flush_backing）；用既有
  │     active/inactive 双链表 LRU
  └─ 2. swap-out：之后才动 private 匿名页 → raw slot → shootdown → 撤映射
```

- **丢弃文件页面是 page cache 的职责，不是 swap server 的**：文件页有盘
  副本，"换出"＝直接 drop、下次访问 refault；swap 只管无副本的匿名页（簇缓存见上）。
  三者共享协调者与水位，选页/卸载逻辑互不越路。
- **热度统计**：core 无 A-bit 透传（§4.2 已注），v0 用纯软件双链表 LRU
  ——page cache 侧现成（`vfs_pcache_touch_file/touch_page` 已接线），匿名
  页侧在 radix leaf 旁表记 age 计数。MGLRU/workingset 检测不做，原型基线
  够用即止。
- **杀进程（OOM killer）**：最后手段是**策略**不是机制缺口——两级 shrink
  均挤不出页 → 分配失败上抛 → 经既有信号 + exit/clean 路径回收
  （`EXIT_CLEAN.md`，页归还链路现成）。badness 评分 v0 后。
- v0 范围不变（private 匿名 + raw slot）；预留的扩展接口是
  `shrink(nr)` 回调（模块注册给协调者，函数调用，非 IPC）。

---

## 5. 实施顺序与理由

| 序 | 项 | 依赖 | 状态 |
|----|----|------|------|
| S2 | page cache 盘文件 fill-on-reply | 独立于 S1 | ✅ 已实施 + 过门（2026-12-19 双架构四 boot） |
| **S1a** | 多扇区（去掉 blk 内部 8 次 512 B 串行往返） | 无（纯兼容层，一个函数） | 设计定案；**下一刀** |
| S1b | 深度 K + drain + per-job hang handle | 无依赖，但**消费者在 S3/S4** | 设计定案 |
| S3 | fat32 簇缓存 + 链上预取（含目录簇 ⇒ LOOKUP/readdir 也受益） | **S1b** | 设计定案（落点已从 VFS 改到 fat32，§3.1） |
| S1c | 通知抑制（动态 `NO_INTERRUPT`，非 EVENT_IDX） | **S1b**（建议紧随 S3，中断压力才可见） | 设计定案 |
| S4 | swap 原型 | S1（写回路径性能）+ §4.3 确认 + §4.4/§4.5 边界 | 设计冻结 |

排序逻辑（为什么 S1 被拆成三刀、为什么 S3 插在中间）：**先付得起的钱，再铺消费者**。
S1a 是今天每条读写路径都在付的成本、且不需要任何前置 ⇒ 第一刀。深度 K 单独上没有任何
消费者（§0.3 事实 1：链上并发度处处为 1），它的意义是给 S3 的预取窗口让路 ⇒ 所以
"S1b → S3" 成对推进，而不是"S1 全做完再想预取"。S1c 抑制的是中断条数，深度 1 下无东西
可抑制 ⇒ 排最后，且它的收益只能在 S3 制造出并发之后才被观测到。

用户定优先级不变：**先 FS 这块多尝试**；2026-12-19 已改序为 S2 先行并已落地。
S4 仍冻结在 §4.3 两个 core 问题答复之后。每刀独立过验证门
（`run_all` pass 数 + `SERVER_UT` + 双架构配对）再进下一刀；本 plan 任何阶段不动 `core/`。

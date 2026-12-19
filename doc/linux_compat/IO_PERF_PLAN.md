# IO_PERF_PLAN — 盘 I/O 流水线、Page Cache、预取与 Swap

状态：**S2 已实施待门；S1 设计定案（§1.4）未动代码**。开案 2026-12-19。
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

### 1.2 实施要点（全部兼容层，`linux_layer/virtio/` + `servers/blkdev/`）

1. **多扇区请求**：bounce 512B → 簇尺寸（4KiB）。fat32 窗口本就按簇对齐，
   virtio 单请求本就支持 `nsectors>1`。4KiB 读：8 个往返 → 1 个。
2. **深度 K**：`inflight` 闩改 per-dev 计数（上限 K ≤ min(vq 队列深度, bounce 池大小)）。
   vq 层无需改（per-desc cookie 已能按完成回收）。超时闩语义改 per-request 追踪：
   超时请求保持 pin，不回收其 bounce/计数。
3. **bounce 池**：blk 单 bounce → K 个 4KiB 池，per-job 领用/归还；池静态预分配，
   运行期不 kalloc（与 S4 swap 红线一致）。
4. **批量收割（NAPI drain）**：IRQ_DONE dispatch 里循环 `virtqueue_get_buf`
   直到空或预算 K 用尽，每个完成按 cookie 认领 job → 回 fat32。
5. **通知抑制**：协商 `VIRTIO_RING_F_EVENT_IDX`（virtio 1.0 常规特性）：
   drain 前把 `used_event` 推到远端 → drain → `virtio_wmb` + 复查 `used->idx`
   再重挂（标准丢事件防护序）。失败退路已存在：`blk_idle → blk_try_harvest`
   轮询兜底 + `blk STALL` 痕迹，不会因丢中断楔死。
6. **乱序完成合法**：blk→fat32 nest 回复各带 job token，无按序假设（已核）。

### 1.3 验证

- `SERVER_UT=1` blk 组：新增两笔在飞 + 批量收割断言（现有 ORDER_pending 已铺路）。
- `run_all` pass 不回退；x86/aarch64 双跑。
- 计时对比：`/disk/tests` 前后墙钟（这是"测例慢"的直接修复项）。

风险：深度 K 后 `virtio_blk_submit while in flight` 的保护网变密——每条新
submit 路径必须仍满足"submit → 发布 WAIT_IRQ → kick"次序（kick 三站点已核）。

### 1.4 事件真源论：drain 出 ISR 为何普适（2026-12-19 讨论定案）

最初顾虑：EOI 必须在 ISR；server 是 RR 调度，等数据线程排到"不知丢掉多少
中断"。该顾虑对**"边沿即事件"模型**成立，对**有队列设备**不成立。判据与
virtio/物理硬件无关，不变量是：

> **凡能排队事件的设备，必有软件可读的状态（队列/状态寄存器）＝ 事件真源；
> 中断消息只是"醒来去看"的提示，丢提示 ≠ 丢事件。**

逐类硬件核对：

| 设备/总线 | 事件真源 | 丢事件防护 |
|------|-----------|---------|
| virtio | used ring（`used->idx`） | EVENT_IDX 抑制 + 重挂前 `virtio_wmb` + 复查 `used->idx`（§1.2.5） |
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

## 3. S3 — 预取（readahead）

- 触发：同一文件 read miss 时，若 `offset` 呈顺序推进（per-file 游标 1 条），
  顺手再发 W 个后续 chunk 的 backend READ（独立 nest job，预算 W 个在飞）。
- 完成只回填 cache，不再回用户。后续顺序 read 变 hit。
- 排队天然安全：请求沿 blk pending 队列消化；**但 W 的收益取决于 S1 深度 K**——
  深度 1 下预取只隐藏 fat32 CPU 时间，收益有限 ⇒ **S3 必须排在 S1 后**。
- 淘汰：per-file 顺序游标 + 全局在飞预取总量上限；cache 满即停发（不逐出热页）。
- 与 S2 同文件不同 case，实现上先 S2 后 S3，各自独立可验证。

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
  ├─ 1. vfs_page_cache shrink：逐 clean 文件页。write-around 下缓存页落盘
  │     即同步，drop 即可（ramfs 脏页先 flush_backing）；用既有
  │     active/inactive 双链表 LRU
  └─ 2. swap-out：之后才动 private 匿名页 → raw slot → shootdown → 撤映射
```

- **丢弃文件页面是 page cache 的职责，不是 swap server 的**：文件页有盘
  副本，"换出"＝直接 drop、下次访问 refault；swap 只管无副本的匿名页。
  两者共享协调者与水位，选页/卸载逻辑互不越路。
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
| S2 | page cache 盘文件 fill-on-reply | 独立于 S1 | ✅ 代码完成（2026-12-19），待三门 |
| S1 | 块层流水线（多扇区+深度K+drain+EVENT_IDX） | 无（纯兼容层） | 设计定案（§1.4）；下一刀 |
| S3 | 预取 | S1 | 未开工 |
| S4 | swap 原型 | S1（写回路径性能）+ §4.3 确认 + §4.4/§4.5 边界 | 设计冻结 |

用户定优先级：**先 FS 这块多尝试**，且 2026-12-19 改序为 **S2 先行**（独立
无依赖、改动面小）→ S1 → S3。S4 冻结在 §4.3 两个 core 问题答复之后。每阶
段独立过验证门（`run_all` pass 数 + `SERVER_UT` + 双架构）再进下一阶段；
本 plan 任何阶段不动 `core/`。

# Assist History

> Pre-radix MM (legacy intermediate layer) assist entries were removed 2026-11-24 to avoid misleading current reviews.

# AI Assist History

Purpose: durable, compact context of AI-assisted changes across long sessions.
Append one entry for each user-approved commit.

## Archives

- No archive yet.
- When rotation starts, list files here, e.g.
  - `doc/ai/archive/ASSIST_HISTORY_2026-03.md`

## Entry Rules (Mandatory)

- Append-only; do not rewrite old entries except factual corrections.
- One entry per commit (or tightly coupled commit batch).
- Keep each entry concise (target: 10-30 lines).
- If a new bug pattern was discovered, include `Pattern:` and confirm checklist update.
- If entries become too large:
  - keep this file as rolling index for recent 30-50 entries
  - move older entries to `doc/ai/archive/ASSIST_HISTORY_YYYY-MM.md` and leave links

## Entry Template

```md
## YYYY-MM-DD | <short title> | commit <sha>

- Scope: <modules/files touched>
- Why: <problem and motivation>
- Design decision(s):
  - <key trade-off 1>
  - <key trade-off 2>
- Data structure/API impact:
  - <public API change or "none">
  - <invariant changes>
- Failure-path strategy:
  - <path>: <strategy> -> <post-condition>
- Verification:
  - <lint/build/tests run>
  - <known gaps>
- Pattern: <new bug pattern, optional>
- Checklist update: <yes/no + section>
```

---

## 2026-04-01 | ipc/lifetime: refcount symmetry + exit intent flag + teardown hardening | commit c030dc8

- Scope: IPC request lifetime (`core/kernel/ipc/ipc.c`, `core/include/rendezvos/ipc/ipc.h`);
  exit/clean server (`linux_layer/syscall/thread_syscall.c`, `servers/clean_server.c`,
  scheduler `core/kernel/task/task_manager.c`, `core/include/rendezvos/task/tcb.h`);
  thread final free (`core/kernel/task/thread.c`, `core/kernel/task/tcb.c`,
  `core/include/common/dsa/list.h`); MSQ teardown (`core/include/common/dsa/ms_queue.h`,
  `core/kernel/ipc/message.c`); port teardown (`core/kernel/ipc/port.c`).
- Why: Fix a major refcount asymmetry (IPC request held `Thread_Base*` but only ref_put on free),
  prevent cross-CPU reaper deleting a still-executing thread (exit intent overwritten by IPC),
  and ensure last-ref free paths drain owned resources + defensively unlink from lists.
- Design decision(s):
  - Use monotonic flag (`THREAD_FLAG_EXIT_REQUESTED`) for exit intent instead of a dedicated
    status enum that can be overwritten by IPC states.
  - Centralize MSQ teardown via `msq_clean_queue` to avoid duplicated drain logic.
- Data structure/API impact:
  - Public: add `msq_clean_queue` helper; add `ipc_clean_port_thread_queue` for port teardown.
  - Invariants: final free must detach list nodes; wrapper objects must ref_get/ref_put symmetrically.
- Failure-path strategy:
  - `create_ipc_request` ref_get fails: Fail-fast -> free request and return NULL.
  - Thread/port/message teardown: Drain/Cleanup -> drain queues (incl. dummy), then free.
- Verification:
  - Blocked locally: cross toolchain missing (`aarch64-linux-gnu-gcc`), cannot build here.
  - Runtime smoke performed by maintainer during debug (reported “now runs through”).
- Pattern: refcount symmetry; exit intent flag; final free defensive unlink; MSQ double-drain hang.
- Checklist update: yes (`doc/ai/AI_CHECKLIST.md` Pattern Log).

## 2026-03-21 | kmalloc: drain `buffer_msq` + `kfree_page_msq` on all kalloc/kfree | commit <pending>

- Scope: `core/kernel/mm/kmalloc.c`, `doc/ai/INVARIANTS.md`, `doc/ai/AI_CHECKLIST.md`
  (Pattern Log), `doc/ai/ASSIST_HISTORY.md`.
- Why: Page alloc path only drained page MSQ; merge into
  `mem_allocator_remote_frees` so object + page cross-CPU frees both run on
  every kalloc/kfree; remove redundant inner `clean_buffer_msq` calls.
- Checklist update: yes (INVARIANTS + Pattern Log).

## 2026-03-21 | ai: §7 — C idiom (`void* p`, string APIs) vs multi-role naming | commit <pending>

- Scope: `doc/ai/AI_CHECKLIST.md` (§7 + Pattern Log), `doc/ai/ASSIST_HISTORY.md`.
- Why: Single-letter params are acceptable when mirroring libc/allocator mental
  models; distinguish from opaque letters that hide role in one-type-many-roles
  APIs.
- Checklist update: yes (§7 + Pattern Log).

## 2026-03-21 | Naming: `cpu_kallocator` + kmalloc locals | commit <pending>

- Scope: `core/kernel/task/thread.c`, `tcb.c`, `port.c`, `task_manager.c`,
  `core/kernel/mm/vmm.c`, `core/kernel/mm/kmalloc.c`, `doc/ai/AI_CHECKLIST.md`.
- Why: Unify `percpu(kallocator)` locals to `cpu_kallocator` (not `ka`/`a`/`ma`);
  `kmalloc.c` uses `k_allocator_p`, `owner_mem_allocator`, `src_cpu_kallocator`.
- Checklist update: yes (§7).

## 2026-03-20 | Root AGENTS.md for Cursor Agent discovery | commit <pending>

- Scope: `AGENTS.md` (new), `doc/ai/README.md` (one-line cross-link).
- Why: give Agent automatic entry to `doc/ai/` workflow without manual `@` each session.
- Verification: n/a (docs).
- Pattern: n/a.
- Checklist update: no.

## 2026-03-20 | AI docs: naming lesson merged into checklist | commit <pending>

- Scope: `doc/ai/README.md`, `doc/ai/AI_CHECKLIST.md`, `doc/ai/INVARIANTS.md`,
  `doc/ai/RED_TEAM_REVIEW.md`, `doc/ai/TEST_MATRIX.md`; removed `doc/ai/NAMING_PATTERNS.md`.
- Why: align with mandatory mechanism (patterns live in checklist + Pattern Log);
  keep lessons abstract and avoid duplicate, example-heavy topic files.
- Design decision(s):
  - single authoritative checkable source: `AI_CHECKLIST.md` §7 + Pattern Log.
  - other `doc/ai/*.md` only cross-reference or add matrix/red-team hooks.
- Data structure/API impact: none (documentation only).
- Failure-path strategy: n/a.
- Verification: manual consistency read of `doc/ai/` tree.
- Pattern: typedef/tag shadowing + macro formal-name collision (documented in Pattern Log).
- Checklist update: yes (§7 bullets + Pattern Log; TEST_MATRIX §F; RED_TEAM prompt).

## 2026-03-20 | Port table slots hardening | commit <pending>

- Scope: `core/kernel/ipc/port_table_slots.c`, `core/kernel/ipc/port.c`,
  `core/include/rendezvos/ipc/port.h`, `core/include/rendezvos/task/tcb.h`,
  `core/kernel/task/thread.c`.
- Why: stabilize slot+hash backend, tighten lifecycle/teardown safety, improve cache memory/use pattern.
- Design decision(s):
  - keep global lock + OA hash for read-mostly port lookup workload.
  - use token `(slot_index, slot_gen)` for cache resolve and ABA resistance.
  - remove per-entry `name_copy` in thread cache; resolve by hash candidates + token validation.
- Data structure/API impact:
  - port table indices/capacities/token index use 64-bit widths.
  - thread cache entry removed `name_copy`; now stores `name_hash + slot_tok`.
- Failure-path strategy:
  - rehash build failure: rollback (old hash remains valid; new hash freed).
  - register partial failure (slot allocated, ht insert failed): rollback slot to freelist.
  - fini on non-empty table: drain (unregister + ref_put until empty).
- Verification:
  - lints on touched files clean.
  - runtime tests not executed in this turn (needs local run).
- Pattern:
  - rehash swap-before-build bug class.
  - allocator-lifetime in fini/destroy bug class.
- Checklist update: yes (`AI_CHECKLIST.md`: Failure/Rollback + Teardown sections).

## 2026-03-22 | Workflow: verification + commit gates for assistants | commit <pending>

- Scope: `doc/ai/README.md`, `AGENTS.md`, `doc/ai/ASSIST_HISTORY.md` (this entry).
- Why: assistants must not treat unverified code as correct or commit without
  maintainer confirmation; align docs with that expectation.
- Design decision(s):
  - default: diff / uncommitted changes; commit only when the maintainer asks
    or explicitly approves the batch.
  - verification must be recorded (or “not run”) before calling a change done.
- Data structure/API impact: documentation / process only.
- Failure-path strategy: n/a.
- Verification: doc consistency read; no code execution required for this entry.
- Pattern: n/a (process).
- Checklist update: no (workflow meta; checklist already has §8 validation).

## 2026-05-19 | Phase 2 cross-arch gate: signal + wait + fork parity | uncommitted

- Scope: `linux_layer/signal/` (arch split, flush pending, deliver helpers);
  `linux_layer/proc/sys_fork.c`, `sys_clone.c`, `sys_rt_sigaction.c`;
  `user_payload/user/src/test/test_sig_dfl.c`, `test_fork_wait.c`;
  docs: `CROSS_ARCH_VERIFICATION_LOG.md`, `SIGNAL_IMPLEMENTATION_STATUS.md`,
  `WAIT4_IMPLEMENTATION_STATUS.md`, `SYSCALLS.md`, `DECISIONS.md`.
- Why: aarch64 lagged x86 on clone SP, rt_sigreturn, SIG_IGN warn, runner early PASS
  on fork children, and #49 multiple-children exit codes; needed paired verification record.
- Design decision(s):
  - Signal save/restore in `linux_layer/signal/arch/`, not inline `#ifdef` in deliver.
  - `linux_signal_flush_pending()` on SIG_IGN/SIG_DFL (rt_sigaction + queue path).
  - Fork/clone: `test_cookie = 0` on child thread append.
  - Tests: no `snprintf` in minimal-linked payloads; fork loop uses literal child indices.
- Data structure/API impact:
  - `linux_signal_restore_t` + `linux_signal_restore_arch_t` per arch.
  - New export: `linux_signal_flush_pending()`.
  - Invariants: only runner main thread may carry non-zero `test_cookie`.
- Failure-path strategy:
  - Invalid user handler `< PAGE_SIZE`: deliver clears pending, no warn (no jump to low VA).
  - Fork child exit: must not notify runner cookie.
- Verification:
  - **Run (maintainer)**: `make ARCH=x86_64 run`, `make ARCH=aarch64 run` → 52/52 both;
    #44 SIG_IGN PASS; #49 Summary then PASS; reaped 10/20/30 both arches.
  - Logs: repo-root `x86_64_run.log`, `aarch64_run.log` (2026-05-19).
- Pattern: fork loop shared-stack `i`; test_cookie runner false completion; aarch64 partial rt_sigreturn frame.
- Checklist update: recommended (test_cookie + fork loop) — pending maintainer commit batch.

## 2026-12-19 | docs: CLAUDE.md rewritten model-first; compat cross-ref repair | committed 4c41a85

- Scope (docs only, no code): `CLAUDE.md`, `AGENTS.md`, `doc/ai/{README,AI_CHECKLIST,DECISIONS,RADIX_TREE_API_GUIDE,archive/README}.md`,
  `doc/linux_compat/{README,ARCHITECTURE,GOALS_AND_CORE_CONTRACT,FILE_LOADING,MM_AND_COW,APPEND_HOOKS,IO_PERF_PLAN}.md`,
  `doc/linux_compat/protocols/{THREAD_AND_VSPACE,IPC_CAPABILITIES,PORT_NAMING}.md`.
- Why: `CLAUDE.md` had grown a 117-line RPC usage guide (42% of the file) carrying 4 stale facts; and a repo-wide sweep found
  11 files still linking the retired pre-v0.1 `core/docs/{USING_CORE,GUIDE,memory,task-thread,ipc,lockfree-ipc}.md` layout.
- Design decision(s):
  - `CLAUDE.md` 改为**渐进三段**：§1–§2 基本事实（项目命题 + 内核模型）→ §3 硬约束（逐条标「为什么」并回指 §2 的事实编号）→ §4–§9 索引/流程/命令。
    第一版只写「约束 + 索引」被否：无模型则约束读起来像无来由的禁令（"啥是 server？有界等待铁律哪里来的？"），且丢掉了原版可用的
    关键架构原则 / 多架构 / 风格 / 命令 四节 —— 本版把那四节原样请回。
  - 新增 §2 内核模型（全部对着代码核过，非抄旧笔记）：四区表 + core 对象模型只有 thread/VSpace +
    **「port 是会合点不是队列」** + core **没有** mutex/semaphore/waitqueue（仅 MCS/cas_lock）+ syscall_entry 一个大 switch（75 case）
    的直调 vs 走 server 判据 + server 定义与「两个建 server 的理由」+ 一条 `read()` FAT32 全链 ASCII（含"任何一层站住 = 全链楔死"）。
    §3.1/§3.2/§3.3 三条约束改为该模型的推论。
  - API/模板一律指向 `doc/linux_compat/protocols/` 与 `include/linux_compat/` 头注释（删 117 行模板，不做加法）。
  - **第二轮补定性 + 补两个缺失模型**（维护者指出四处缺漏后追加）：
    ① §2 开头新增「先定个性」——`core/` **不是微内核**，是按微内核思路组织的**内核框架**，安全性/隔离取舍一律朝高性能让，
    **最终形态是混合内核**（方案 A）；配「省掉的隔离 → 换来什么 → 于是必须自己守住什么」三列表，把 §3.2/§3.3/§3.4 挂成它的代价。
    ② §2.1 改成**原语族谱表**（任务调度 / 内存 / IPC / 陷阱与中断 / 设备框架 / SMP 与同步 / 时间 / 基础设施 → 各自 `v0.1/full/` 主题目录），
    补齐原先漏讲的内存、中断、设备框架；缺口段改为**精确版**：不是"啥锁都没有"（每个共享结构自带细粒度锁），
    真正的缺口只有一条「没有*睡到将来事件*的原语」，另加两条会咬人的硬事实（无 Linux 设备模型、`device_request_irq` affinity = 当前 CPU）。
    ③ 新增 §2.5 **单执行流**（一个任务一条流 / 一台状态机一条序列 / 等待只有一个动作 + 两条推论），
    并把它**归位到 core 侧出处**：`core/docs/v0.1/full/04-IPC/04-00` 明写"最终目的是让兼容层代码以单执行流方式实现"，兼容层负责兑现。
    ④ 新增 §2.6 **阻塞 IPC 当通用等待原语**：等待点七件套（内嵌匿名 port / 睡前捞 pending / deliver 唤醒（ISR 借 idle persona）/
    `should_block_hook` 复查 / 定时器投同 port 做超时 / INTERRUPT 消息做 `-EINTR` / AGAIN 必须有兜底）
    + 六个现网映射（`wait4`+clean、futex、nanosleep、信号打断、启动期 virtio 等设备完成、FSM 看门狗）与 `pause/poll/epoll` 的**方向-not-现状**声明。
  - §3.3 的「为什么」改为指向 §2.6，并引 `virtio_device.c` 注释里的**真实丢唤醒楔死**作证据；顺带删掉原先"core 没有超时原语"的**失真表述**
    （core 有 `rendezvos_timer_event`，超时能力是有的 → "没法做上界"不成立）。
  - 跨目录引用优先指 **目录/索引**（`core/docs/v0.1/full/04-IPC/`）而非单个文件名，降低一次 commit 就断链的概率。
  - `core/docs/v0.1/compat/` 是**计划中未写**的手册 → 全仓库不得作为来源引用（已写进 `doc/ai/README.md`）。
  - `doc/linux_compat/README.md` L 类原先写"当前没有未完成的 L 类主线"，与 `IO_PERF_PLAN.md` 矛盾 → 挂链并标各阶段状态。
  - `archive/` 内部相对链接明确**不维护**（历史快照），修 live 文档时不回填空链。
- Data structure/API impact: none（纯文档）。
- Failure-path strategy: n/a。
- Verification:
  - **Run**: 无（纯文档，不涉及编译/启动）。
  - **Static**: 自写脚本遍历 live `.md`（排除 `archive/`）→ broken links `0`；retired `core/docs/*.md` 提及仅剩 3 处，
    均为正文明确标注"已废止"的说明语。`CLAUDE.md` 59 条链接全部落地、retired 路径提及 0。
  - **静态核对的事实**（写进 §2 前逐一 grep 过）：`syscall_entry.c` 458 行 / `switch` 在 `:19` / 75 个 `case __NR_`；
    listen port 实测为 `vfs_listen` `blk_vd{0,1}_listen` `fat_vd{0,1}_listen` `clean_listen`，leaf 为
    `vfs_{cpio,ramfs}_backend_port`（`servers/vfs/vfs_backend.h:18-19`）；leaf 形态经
    `vfs_backend_ipc_leaf_run` → `ipc_rpc_coop_server_loop`；FSM 用 `ipc_fsm_data_loop` + `ipc_fsm_control_forward_loop`；`clean` 用 `ipc_server_coop_loop`。
- Pattern: 文档腐烂的三类根因——① 在入口文档里复制第二份 API 细节（必随 commit 失真）；② core 文档改版后 compat 侧仍引旧路径；
  ③ **入口文档只给约束不给模型**——约束没有推导链就只能死记，读者既判断不了边界情形，也会把"没跑过"的规则当成洁癖而绕过。
  对策：单一权威 + 索引（入口文档不复制正文）；每条硬约束必须回指上文某条**事实**，并给权威真源。
- Checklist update: no（未新增代码约束；`AI_CHECKLIST.md:45` 仅把"读 USING_CORE/GUIDE §6"改为"读 `v0.1/full/` 对应主题文件 + 头文件"）。

## 2026-12-19 | mm/userptr + docs: 用户指针必须走包装；消息所有权写进真源 | committed 4c41a85

- Scope: code — `linux_layer/io/sys_write.c`、`linux_layer/mm/sys_mremap.c`、`linux_layer/mm/linux_mm_radix.c`、
  `include/linux_compat/linux_mm_radix.h`（全部落在 §3.7 自由区，**未碰 `core/`**）；docs — `CLAUDE.md`、
  `doc/ai/{IPC_MESSAGE,README}.md`、`doc/linux_compat/LINUX_COMPAT_CODING_STYLE.md`。
- Why: 维护者点名两条"同地址空间换来的边"缺文档与守卫——① 内核代码直接解引用用户指针（"不然会出事的"）；
  ② 消息所有权规则**全仓没有真源**。代码侧实证：`sys_write.c` 原来是 `memcpy(buf, (const void *)(user_buf + total), chunk)`，
  即直接解引用用户 VA，只有一道"落在用户半区"的门禁，没有证明映射。
- Design decision(s):
  - **不向 core 提能力**：校验/pin/经映射窗口拷贝的路径早已存在（`map_handler_user_kernel_copy()`，
    `core/include/rendezvos/mm/map_handler.h:179`），本层四个 `linux_mm_*_user` 包装就是它的入口（实测 62 个调用点）。
    要改的是**让漏网的调用点走回去**，不是新造原语 → 无需 §3.1 提案。
  - 两处手写的 `user_va` 门禁副本（`sys_write.c:user_buf_range_ok`、`sys_mremap.c:linux_user_va_range_ok`）合并为
    唯一的 `linux_mm_user_range_ok()`，并在其头注释里写死"**必要非充分**：不证明任何一页有映射，凭它直接解引用 = 内核态 #PF → panic"。
  - `sys_write` 改为每块走 `linux_mm_load_from_user()`；中途失败**按短写上报**（`total != 0 ? total : -LINUX_EFAULT`），
    因为已写出的字节收不回来——包装明确**不回滚**。
  - 消息所有权真源定为 `doc/ai/IPC_MESSAGE.md` §Message ownership（7 行迁移表 + `file:line`）；CLAUDE.md 只留推论。
  - 删除 CLAUDE.md §4 的两张逐篇明细索引表，外置到 `doc/ai/README.md` 与 `doc/linux_compat/README.md`（先核对两者是超集才删，
    补回唯一丢失的 `IPC_MESSAGE.md` 条目）。
- Data structure/API impact:
  - 新增导出 `bool linux_mm_user_range_ok(u64, size_t)`（原先是两份 static 副本）。
  - `write(1/2)` 语义变化：多块写入中途取用户内存失败 → 返回**已写字节数**（短写），而非 `-EFAULT`。
- Failure-path strategy:
  - 用户页未映射：`-EFAULT`（`sys_mremap` 仍旧码）/ 短写（`sys_write`）-> 内核其余状态不变；**不再**升级成内核态 #PF。
  - `vs` 传错：无错误码可返回 → 只能在规则层禁止（server 必须用 owning task 的 `->vs`，见 `servers/vfs/vfs_kstat.c:85`）。
- Verification:
  - **Run**: 无——本机（macOS）无交叉工具链，不能编译/启动；`make ARCH=<arch> run` 交维护者。
  - **Static**: clangd 对四个改动文件无诊断；`grep` 全仓用户邻接 `memcpy`/强转解引用 = 0；包装调用点 62；
    live `.md`（142 篇，排除 `archive/`）broken links 仅剩 `core/` 内 3 条（按规则只上报不改）。
- Pattern: **本层唯一"成功即数据损坏"的失败模式 = `vs` 传错**（按错的地址空间查页表不报错，安静读写另一个进程）；
  其余用户访问错误都能变成错误码，只有它不行 → 只能靠 review 与规则守。另一条：文档索引表抄第二份必然失真（本文曾攒 4 处错）。
- Checklist update: no（约束落在 `CLAUDE.md` §3.5/§3.6 与 `LINUX_COMPAT_CODING_STYLE.md` §用户空间访问，未新增 checklist 条目）。

## 2026-12-19 | docs: CLAUDE.md 明细外置为两篇"按需读"附录 | committed 4c41a85

- Scope: **纯文档**——新增 `doc/linux_compat/MODEL_CORE_PRIMITIVES.md`、`MODEL_WAIT_POINTS.md`；改 `CLAUDE.md`
  （§2.1 / §2.6 / §3.2 / §3.3 / §4 / §6）与 `doc/linux_compat/README.md`（P 表两行）。**未碰 `core/`，未碰任何 `.c`/`.h`。**
- Why: 维护者纠正"实际只有 128K 上下文，界面显示 1M"。按 128K 重算，入口文档实测 51,949 B ≈ 15.7k token ≈ **12.3%**，
  而 instruction 文件每次 compaction 后会被重新读入 → 长度是注意力/正确性问题，不是成本问题。批准的改法：
  "解释一些核心概念然后把它指向不同的文件，然后有需要的时候再读入"。
- Design decision(s):
  - 外置判据 = **这条内容这一轮是否参与决策**，不是"窗口够不够"。留在 CLAUDE.md 的只有结论 + 推导链 + 禁令 + 指针；
    搬走的是"查一次就够"的两张表：八族原语谱表（→ `MODEL_CORE_PRIMITIVES.md`）、七件套零件表 + 现网六实现对照（→ `MODEL_WAIT_POINTS.md`）。
  - 两张表**原样照抄**，只改相对路径为 `../../core/…` / `../../linux_layer/…`；两篇都写成可冷读（各自带"这是什么 / 什么时候需要 / 一句话结论"）。
  - 顺手清掉两处**必然腐烂的快照**：v0.1 evolution 状态（E13/E14/E3）与"当前在用的 port 名"清单 → 改为指真源
    （`MODEL_CORE_PRIMITIVES.md` §5 / `protocols/PORT_NAMING.md` §4b + §6 现状表）。
  - §2.1、§2.6 保留可推导的最小集：八族名内联、七件套内联枚举、两条硬事实（AGAIN 不排队 ⇒ 兜底是被强制推出的；
    `should_block_hook` 是唯一能把检查插进"入队之后、睡下之前"的钩子）——否则 §3.2/§3.3 会失去依据而变成口号。
- Data structure/API impact: 无（无代码改动，两道验证门不受影响）。
- Failure-path strategy: 纯文档，不适用。新增的唯一风险 = **外置内容 compaction 后不再自动回来** →
  把两篇写成流程里的**必读前置**（§3.3"新写等待点先照七件套搭"、§4 索引两行、两篇自身进 P 表），指针留在入口。
- Verification:
  - **Run**: 无——本机（macOS）无交叉工具链；本批无代码改动，故两道门无需重跑。
  - **Static**: 改动/新增四篇的相对链接 0 broken；全仓 live `.md`（146 篇，排除 `archive/`）broken links 仍仅 `core/` 内 3 条
    （`core/README.md` ×2、`core/docs/v0.1/evolution/README.md` ×1）→ 按规则只上报、不改 `core/`。
  - **Size**: CLAUDE.md 51,949 → 48,562 B（≈15.7k → **14.0k token**，12.3% → **10.9% of 128K**）。
    ⚠️ **没达到我原先口头承诺的 12.4k**：为保推导链而补的内联正文吃掉了表格省下的一半多。再往下砍就要动模型或约束本身。
- Pattern: 外置明细时最容易丢的是**推导链的锚点**——"见 §2.1"指过去的表格没了，约束就悬空。对策：搬完必须逐条回查
  指向被搬内容的引用（本批改了 §3.2 / §3.3 / §4 两行 / §6 两处），并把新文件登记进分类索引，否则它不在任何一类里、下个人找不到。
- Checklist update: no（未新增代码约束；等待点纪律原本就挂在 `AI_CHECKLIST.md` / `FSM_SERVER.md` §0，本次只补了入口指针）。

---

## 2026-12-19 | docs: CLAUDE.md §2 全部改为"是什么/干什么用/§3 引用哪条事实"；AGENTS.md 去掉自动展开的 @-import | committed 4c41a85

- Scope: **纯文档**，接续上一条之后的两轮。改 `CLAUDE.md`（§2 定个性 + §2.0–§2.8 全部、§3.2/§3.3/§3.5/§3.6、§4、§5、§6、§7、§8、§9、总结）、
  `AGENTS.md`（六个 `@`-import → markdown 链接）、`doc/linux_compat/ARCHITECTURE.md`（承接 §1.1 带注释调用链、§1.2 callee/caller 角色表、§2 syscall 分发图）；
  两篇附录 `MODEL_CORE_PRIMITIVES.md` / `MODEL_WAIT_POINTS.md` 补齐缺口（`should_block_hook` + per-CPU idle persona 扩展点、§4 未落地等待点形状、§6 启动期丢唤醒楔死经过）。
  **未碰 `core/`，未碰任何 `.c`/`.h`**（代码改动属于上一条已记录的那批）。
- Why: 维护者两条指令——"尽量能缩减就缩减"与"还有啥是这个项目每次都会加进来的上下文"。第二条查出的答案比 CLAUDE.md 本身大一个数量级：
  `AGENTS.md` 用 `@path` 语法引了六个文件，而 `@` 是**自动展开进上下文**的 → 常驻成本 ≈ **32.0k token**（其中 `AI_CHECKLIST.md` 14.0k、
  `core/docs/v0.1/full/README.md` 7.6k），是 CLAUDE.md 的 2.6 倍。改成普通链接后同一份地图变成"按需打开"。
- Design decision(s):
  - §2 每个小节统一压成三件事（是什么 · 干什么用 · §3 要引用哪条事实），明细一律落到真源；保留判据正文（§2.7 四条 / §2.8 五条 / §2.6 七件套 + 两条硬事实），
    因为它们是 §3.5 / §3.6 / §3.3 的推导起点——删掉就退化成"禁令清单"，正是上一版被否掉的形态。
  - §4 索引表 9 行 → 5 行：碰用户 buffer / 收发引用 / 等待点 / core 能力四行的指针已在 §2.1 末与 §2.6–§2.8 就地给出，同一份索引写两遍必失同步。
  - 删掉**从命令里就能看出来**的内容：§9 的 `make fmt`/`dump` 单列行、`SMP=4`/`MEM_SIZE` 复述（已在 §2.1）、`qemu.log` 需 `LOG=true`（已在 §5 调试流程）；
    只留"从命令里看不出来的坑"（`SERVER_UT` 与 `/init` 互斥、`run_all.sh` 在外部 payload、`DUMP=true` 不加日志）。
  - §5 两个 ASCII 流程框压成两行内联；§8 三条通用风格 bullet（正确性优先 / Linux 头文件 / 注释写为什么）合并成一条并指向
    `LINUX_COMPAT_CODING_STYLE.md`——**保留**"变更记录必须对应本篇实际改动"这条，它是本目录的自查条款，别处没有。
- Data structure/API impact: 无（无代码改动，两道验证门不受影响）。
- Failure-path strategy: 纯文档，不适用。风险 = 外置后 compaction 不再自动回来的内容 → 每处外置都留"本文内的最小可执行结论 + 真源指针"，
  并在 §4 索引 / `doc/linux_compat/README.md` P 表登记（附录两篇上一轮已登记）。
- Verification:
  - **Run**: 无——本机（macOS）无交叉工具链；本批无代码改动，两道门无需重跑。
  - **Static**: 全仓 live `.md` 146 篇（排除 `archive/`）broken links = **3 条，全部在 `core/` 内**（`core/README.md` → `docs/USING_CORE.md` /
    `docs/GUIDE.md`；`core/docs/v0.1/evolution/README.md` → `../生成进度.md`）→ 按规则只上报、不改 `core/`。
    本批改写的五篇（`CLAUDE.md` / `AGENTS.md` / `ARCHITECTURE.md` / 两篇附录）相对链接 0 broken。
  - **修掉的三处自失真**：§3.2 曾写"leaf / one-way 的 helper 见 `FSM_SERVER.md`"——grep 证明该文件里没有这两个 helper 名，实际在
    `include/linux_compat/ipc/rpc.h` 顶栏（`:40`/`:41`）；§3.5 内部引用仍写"§2.7 事实 2/4"而 §2.7 已改编号为"判据 1–4"（两处已改，含 §3.5 的"判据 1"）；
    §2.5 我自己在编辑中插入了一句与原文重复的"协议侧用法见 `FAT32_FSM.md` §0"，已删。
  - **Size**（同一估算式：CJK 记 1、ASCII 记 ¼、其余记 ½）：`CLAUDE.md` 48,562 → **40,075 B**（≈14.0k → **12.1k token**，10.9% → **9.4% of 128K**）；
    `AGENTS.md` 1,873 B ≈ 467 token（**去掉 @-import 前若展开 ≈ 32.0k**）。分布：§2 5.8k（48%）、§3 2.4k（20%）、其余五节合计 3.8k。
    ⚠️ **仍高于 ~10k 目标**：程序性章节（§5/§7/§8/§9/总结）已压到约 1.0k，剩下的都在 §2 判据与 §3 规则正文里；再砍就要动模型或约束本身。
- Pattern: **`AGENTS.md` / `CLAUDE.md` 里的 `@path` 是自动展开，不是引用**——写地图时要用 markdown 链接，并在文件里明写"路径是链接、不要贴正文"，
  否则下一个人会以为这是官方推荐的引用写法而照着加，一行就是一个子系统。另一条：外置明细后必须把**内部编号**（"事实 2" / "判据 1"）一起回查，
  小节重编号后旧编号会变成"看起来没错但指错地方"的指针，比断链更难发现。
- Checklist update: no（未新增代码约束）。


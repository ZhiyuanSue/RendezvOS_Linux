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


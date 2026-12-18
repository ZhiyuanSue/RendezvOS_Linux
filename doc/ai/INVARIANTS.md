# Invariants (AI + Reviewer Reference)

Keep this file short and operational.
If a change breaks or modifies an invariant, update this file in the same commit.

## Port table / name index

- `Port_Table.by_name.lock` protects all index mutations (`rows`, `ht`, `live`, freelist).
- `port_table_lookup` / `port_table_resolve_token` success returns with one valid ref (`ref_get_not_zero`).
- Row reuse must increment `row.gen` before the row is recycled.
- Freelist empty sentinel must be type-consistent with `free_head` (`u64`).
- Token invalidation must be type-consistent with `name_index_token_t` / `name_index_token_t` (`row_index` is `u32`).
- `unregister` path must: remove hash mapping, unlink value, clear row, decrement live count, recycle row.
- `name_index_fini` must not leave registered values silently alive.
- Rehash must be two-phase: build new table fully, then swap.

## Thread Port Cache

- Cache entry occupancy is determined by valid token state, not by stale string fields.
- Hash collision must not cause false-negative early return.
- Failed resolve of a candidate entry invalidates that entry only.
- Cache does not own a persistent port ref; each lookup/resolve acquires its own ref.

## Allocator Ownership

- Table-internal buffers (`slots`, `ht`) are allocated/freed by the same table allocator.
- Destroy path must keep allocator valid until table object free completes.

## Radix Tree / VSpace address-space metadata

- **Multi-role aggregate:** when one `struct` type represents more than one logical
  role (different roots, containers, or records in the same subsystem), pointers
  of that type are **not** interchangeable by shape alone—naming and call-site
  context must reflect **role** (which tree, which lock, which lookup root).
- **Radix_tree metadata:** Each `VSpace` has its own `root_radix` (4-level 512-way radix tree)
  for virtual address space metadata. `VSpace` (`vmm.h`) is one struct: `type`
  (`enum vs_common_kind` as `u64`) + **anonymous** union (C11: members lifted to `VSpace`).
  **Kernel heap ref:** `vs` points at the shared root `VSpace` (table branch), `cpu_id`
  is the allocating CPU for kmem routing.
- **`map` / `unmap` / `have_mapped`** take a **table** `VSpace*` (kernel
  `root_vspace` or user object from `new_vspace_structure`), not the KERNEL_HEAP_REF
  wrapper.
- **Kernel SMP:** mutations / walks of `root_vspace` page tables must hold
  `root_vspace.vspace_lock` (MCS, taken inside `map`/`unmap`/`have_mapped` via
  the per-CPU `map_handler` waiter node). **Radix Tree two-tier locking:** L0 big lock
  (512 GiB granularity) + L2 per-band lock (2 MiB granularity) provides better
  multi-core scalability than single vspace-wide locks.
- **`find_first_occupied_{leaf,interval}`:** caller must already hold L0
  (`vmm_radix_tree_lock_range_big`) on the search span; prefer `flags_out`
  over reading `leaf->flags` after return. `mm_user_utils_*` assume that L0
  lease and only take L2 (`lock_range_small_with_big_locked`) — do not nest a
  second L0 acquire (entry lock is not re-entrant).
- **Radix tree owner tracking:** Shared high-half (L0[256..511]) uses `tagged_ptr owner`
  field to track ownership (low-half = vs, high-half = &root_vspace). DELETE operations
  only clear leaves whose owner matches the caller.

## kmem / cross-CPU page `kfree`

- **Per-CPU drain:** each `kalloc` / `kfree` entry drains **both** cross-CPU
  queues on that allocator (`kfree_page_msq` for remote whole-page frees,
  `buffer_msq` for remote small-object frees), so neither backlog grows when only
  one allocation size is active.
- Whole-page `kfree` routes via radix owner lookup (`kmem_radix_kernel_heap_owner_cpu`
  in `kernel/mm/kmalloc.c`) to the owner CPU’s `kallocator` MSQ. Owner is **only**
  `cpu_id` on rmap nodes with `KERNEL_HEAP_REF` on **`root_vspace`** kernel-heap
  mappings; do not infer owner from arbitrary user `VSpace`. User rmap
  entries on the same PPN are ignored for this purpose.
- `Page.rmap_list` is PMM metadata: link/unlink and read-only walks that
  interpret the list run under the zone `pmm` MCS lock (`spin_ptr` +
  `percpu(pmm_spin_lock[zone_id])`). `unfill_phy_page` detaches **one** rmap
  entry under that lock (`list_del_init`), drops the lock, then unmaps — repeat
  until the list is empty — so lock order never inverts with
  radix tree range locks (no fixed cap on how many mappings share a physical page).
- **MCS waiter node (`me`):** the second argument to `lock_mcs` / `unlock_mcs` must
  be **this CPU’s** `percpu(pmm_spin_lock[zone_id])`, never
  `per_cpu(pmm_spin_lock[zone_id], handler->cpu_id)`. The global queue head is
  `pmm_ptr->spin_ptr`; `me` is per **acquirer** CPU. Reusing another CPU’s
  per‑CPU slot as `me` on a different CPU corrupts the MCS queue, breaks mutual
  exclusion on `rmap_list` / buddy metadata, and can surface as page faults in
  `list_add_head` / `list_del_init`.

## Task_Manager / teardown (SMP)

- `Task_Manager` is **per CPU** (`percpu(core_tm)`). `thread->tm` points at the
  manager that owns `sched_thread_list` for that thread.
- `schedule()` holds the per-CPU `Task_Manager::sched_lock` while selecting
  the next ready thread from `sched_thread_list`, then drops the lock before
  `switch_to`. Any path that **removes** a thread from those lists or mutates
  `current_thread` must still not race the **owner CPU’s** scheduler on the
  same lists without that lock (or owner-CPU-only execution).
- Default `sys_exit` sends cleanup to the **shared** `clean_listen` port. Each
  CPU runs a clean server thread that `recv_msg` on that same port, so a reap
  from core0 may run on core1. Cross-CPU teardown must still honor
  exit_requested→zombie handshake with the owner `Task_Manager`; do not rely on
  kmem routing alone.

- **Teardown split:** logical unlink (scheduler ring) happens before
  dropping the last ref; final free drains owned resources (including
  `thread->vs`) and then runs append `fini`.

- **Intent survives IPC:** exit/teardown intent uses a monotonic flag (not a
  transient status) so IPC/blocking cannot erase it; owner CPU proves quiescence
  via `thread_status_zombie` before reaping.

- **No freed nodes in traversable structures:** before freeing an object, it must
  be detached from any list/ring/queue that other code may traverse.

## Port ownership / thread teardown (owner list)

- **Close anchor = last thread ref free, not exit:** `thread_close_owned_ports`
  drains `owned_ports` / `owned_named_ports` only from the **last ref** path
  (`free_thread_ref` → `del_thread_structure` → `thread_release_owned_resources`),
  never at `exit`/`delete_thread` time. Between logical exit and the last ref
  dropping, an owner thread's ports stay **open** (zombie window). Compat
  exit protocol must close its own ports synchronously in its exit path —
  do not rely on core death-drain for Linux close-on-exit semantics.
- **Owner-list invariant:** a port is still linked ⇔ its create-side owner ref
  has not been dropped. `close_port` does **not** unlink. Voluntary release =
  `message_port_put_owner_ref` / `named_message_port_put_owner_ref`
  (unlink + put); register-and-detach (table pin keeps the port alive, e.g.
  kernel boot port, `port_hook_gate_self_test`) calls the helper immediately
  after successful register. Do not drain the owner list twice: never call
  `thread_close_owned_ports`-equivalent logic before `delete_thread`'s own
  `ref_put` — a second drain makes `msq_dequeue` spin forever on the zeroed
  queue head.
- **Last thread `ref_put` needs a schedulable context:** the death drain
  `close_port`s each owned port, and `close_port` spins with `schedule()`
  while `port_ops_count != 0`. Putting the last thread ref from atomic /
  IRQ-shut context can hang; put it from a schedulable context.

## Trap / user memory access (compat on core)

- **PAGE_FAULT before user run:** A personality that runs real user threads
  must `arch_register_fixed_trap(TRAP_CLASS_PAGE_FAULT, …)` with a non-NULL
  handler **before** those threads are runnable. Core does not supply Linux
  `do_page_fault`. Missing irq slot → panic; wrapper installed but class
  handler NULL → silent no-op (see `core/docs/.../23-Trap抽象与分类.md` §3.1).
- **No bare user VA in kernel:** Do not dereference user virtual addresses
  from kernel/compat kernel paths. Use `map_handler_user_kernel_copy` (pin +
  phys window) or equivalent `have_mapped`+window. Without SMAP this is
  discipline, not hardware enforcement (`07` §7.3).
- **`trap_info` lifetime:** the `struct trap_info *` a fixed-trap handler
  receives is **stack-local to the arch wrapper** — valid only during the
  synchronous handler call. Do not stash the pointer (or `info->tf`) beyond
  the call. Blocking inside the handler is fine (the exception frame
  persists); the pointer is not. Read needed fields into locals before any
  long-lived park.

## Linux compatibility (syscall ABI)

- **User-visible errno discipline:** syscalls implemented under `linux_layer/`
  must not return RendezvOS internal error codes (e.g. `-E_RENDEZVOS == -1024`)
  to userspace. Return **Linux errno** (negative) or a Linux-defined value
  (e.g. `brk` returns new program break). Keep Linux errno constants in
  `include/linux_compat/errno.h`.

- **`write` before VFS:** Until a per-process fd table and VFS exist, `write`
  may handle **only stdout/stderr** (fd `1` and `2`) via the console/UART shim
  in `linux_layer/io/sys_write.c`. Other fds return `-EBADF`; do not hard-code
  console output only inside `syscall_entry.c`—keep `sys_write` as the
  extension point (see `doc/linux_compat/STDIO_SHIM.md`).

- **`current_thread` / vspace:** The runnable identity is `current_thread`.
  Every thread has `thread->vs`: create/copy take ownership of a non-NULL
  caller-held ref (user create/clone/`ref_get`, or kernel get of
  `&root_vspace` via `gen_thread_from_func` / explicit get). Put on teardown
  (boot keeps `ref_init(1)` on root). After each
  successful switch to a **user** thread, `schedule` updates CR3 /
  `current_vspace` when the next thread’s `vs` differs. When the **next**
  thread is **kernel-only**, leave `current_vspace` unchanged (often the last
  user AS) — do not pay CR3/TTBR to enter root. Teardown likewise only drops
  ownership; it does not unload a leftover user AS (CPU extra pins it until a
  later user switch). `linux_current_proc()` /
  `linux_current_vs()` are personality helpers. Kernel servers that copy to a
  client AS must use the looked-up process’s `vs` cache (or the client
  thread’s `vs`), not `linux_current_vs()`.

- **`vspace_clear_user_mappings`:** Caller must quiesce other threads on this
  `vs` (compat policy). Core TLB check via `allow_self_use`: exec passes
  `true` (remote clear; local bit OK when `current_vspace == vs`); `del_vspace`
  passes `false` (mask must be zero on all CPUs). Then `vmm_radix_tree_clean_user` +
  `vspace_free_user_pt`; keeps L0 radix page and kernel high-half wiring (exec).
  **`del_vspace`** (after `unregister_vspace`): same clear with `allow_self_use=false`, then
  `vmm_radix_tree_delete`, `vspace_free_root_page`, free `VSpace`/ASID.

- **User `VSpace` teardown vs SMP (CR3 / `current_vspace`):** last-ref
  `del_vspace` tears down page tables. No CPU may still execute with that AS
  loaded. Invariant: `current_vspace == user vs` ⇒ that CPU holds an extra
  ref (and mask bit). Thread ownership put does **not** unload leftover AS;
  the extra pins the object until `schedule` switches to another **user** AS
  (switch first, then put old). Another CPU still running that vs likewise
  keeps last-ref from firing until it leaves. Personality wait (`EXIT_NOTIFY`
  / `linux_proc_reap`) keys off `thread_number==0` after `fini` detach, not
  off `del_vspace` completing.

## EBR per-CPU retire table

- The retire table is **per-CPU and lockless**. Same-CPU IRQ handlers may call `ebr_retire_ref` / `ebr_try_reclaim` (interrupt-side IPC). A reclaim that can be interrupted on the same CPU can `free_func` the same `Message_t` twice; `_k_free` then rejects `allocator_id == -1`. Mechanism and the observed reject: `core/docs/v0.1/full/03-任务与调度/03-04-EBR与线程资源回收.md` §6.2–§6.4.
- Slot occupy and each reclaim candidate from claim through `free_func` must run with local IRQs saved/restored. Empty-slot scan may stay IRQ-on; recheck `used` after save. `used` is IRQ-visible and must be read as volatile.
- Reclaim must compute `safe_epoch` immediately before freeing a slot. A snapshot from the start of a long scan can be stale-high after another CPU enters.
- Nested save/restore must preserve the caller's IRQ state. Do not `sti`/`enable` unconditionally.
- Outermost `ebr_enter` must publish `local_epoch` then `active` before a same-CPU IRQ can nest another enter. Outermost `ebr_exit` must clear `active` before IRQs can nest a new enter. `ebr_try_reclaim` stays outside the exit IRQ section.
- Cross-CPU EBR state (`global_epoch`, `active_flag`, `local_epoch`, init) stays atomic. Per-CPU stats and the reclaim `retired_count` hint may be plain; stale debug reads are acceptable.

## Maintenance Rule

- Any bug that reveals a missing invariant here must add a new bullet in the same fix commit.
- **Identifier / naming discipline** (compile-time auditability, not a runtime
  invariant): see `AI_CHECKLIST.md` §7 (API/Type Discipline)—especially shadowing
  and macro-token collisions.


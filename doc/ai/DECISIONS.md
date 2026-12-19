# Decisions (ADR-lite)

Short log of important decisions to avoid re-litigating old design choices.
Format: Context / Decision / Consequences.

---

## 2026-12-19 | Mount model: path → longest-prefix mount; source selects FS instance

- Context: Disk I/O for `/disk` already works, but backends are boot singletons. `mount` looks up the first port matching `fstype` and drops `source`. `/` and ramfs overlay bypass the mount table via `REG_ROOT` / `REG_OVERLAY`. Two FAT32 images would collide.
- Decision: User-visible paths resolve **only** by longest-prefix mount. `fstype` selects the driver; `source` selects the device/instance. Boot still loads cpio/ramfs, then records them as mounts (`/` and overlay). A vfat mount binds a blk instance and a FAT instance for that device. `/` stays cpio until an explicit later pivot. Archived plan: [`MOUNT_PLAN.md`](../linux_compat/archive/MOUNT_PLAN.md).
- Consequences: Do not pivot as part of M1–M3. M0–M3 landed 2026-12-19: per-device `blk_vdN_listen` / `fat_vdN_listen`, last vfat umount stops an unused FAT instance, dual disk `/disk`+`/disk2`. Live names in `PORT_NAMING.md` §4b; start/stop in `FAT32_FSM.md` / `BLKDEV_FSM.md`. Plan archived at `archive/MOUNT_PLAN.md`. `/` stays cpio until an explicit later pivot.

---

## 2026-12-19 | FSM: named listen for rendezvous; data thread inbox via exchanged Thread_Base

- Context: Ports are rendezvous, not queues. A non-blocking data thread cannot be the recv waiter, so anonymous data ports forced either `try_send`/`try_recv` deadlock or an extra waiter thread. The data plane already uses a thread inbox for IRQ and nest replies.
- Decision: **Data thread uses no port.** Control keeps the **named listen** for discovery, BIND/register, and public clients. Registration/BIND **exchanges the callee data `Thread_Base *` with refcount**. Steady-state FSM nest is `ipc_system_deliver_to(callee_data_thr)`. Nest replies / IRQ stay on the caller/data inbox. Sync leaves (cpio/ramfs) stay named-only.
- Consequences: Canonical text in `IPC_RPC_FRAMEWORK.md` §3 and `FSM_SERVER.md`. Drop anon data ports and data-port waiters. Holders must `ref_get` / `ref_put` the exchanged thread.

---

## 2026-12-17 | Servers are one directory per module; UT under `tests/`

- Context: `servers/fs/` mashed VFS + all leaves; UT lived in a parallel `ut/<module>/` tree.
- Decision: Production + tests co-located: `servers/{vfs,blkdev,fat32,cpio,ramfs,clean}/` with `tests/test_msgs.c`. Shared harness stays in `servers/ut/`. Makefile `-I` each module dir so `#include "vfs_backend.h"` keeps working. `make SERVER_UT=1 run` → boot mounts, `servers_ut_run_all()`, poweroff. Forge via `*_ut_inject` (same inbox as ISR/nest).
- Consequences: Production wildcard `servers/*/*.c`. `servers/*/tests/*.c` linked only when `SERVER_UT=1`; otherwise `servers/ut/stubs.c`. Opcode inventory: `servers/ut/coverage.h`.

---

## 2026-12-16 | FSM (state-machine) kernel Server is mandatory for waiters

- Context: `/disk` and earlier VFS hangs repeatedly reduced to **unreachable IPC**: a Server data path blocked waiting for callee reply or device completion, so the whole chain stalled. Ad-hoc nest/coop patches were not enough as a writing discipline.
- Decision: Any kernel Server that must wait for an event uses **control + data** threads and a **message-driven state machine** on a single data inbox: caller requests and callee replies are equal messages (discriminate by opcode/layout); to wait, encode resume point + context into the outbound message and continue the loop without blocking. User sync syscall may block on reply. Pure in-memory servers with no wait are exempt. **Device leaves wait on IRQ as inbox messages** (ISR ack + `ipc_system_deliver_to(data)`), not blocking `recv` in the data thread. Canonical: [`IPC_RPC_FRAMEWORK.md`](../linux_compat/protocols/IPC_RPC_FRAMEWORK.md), [`FSM_SERVER.md`](../linux_compat/protocols/FSM_SERVER.md), [`BLKDEV_FSM.md`](../linux_compat/protocols/BLKDEV_FSM.md) / [`FAT32_FSM.md`](../linux_compat/protocols/FAT32_FSM.md) / [`VFS_FSM.md`](../linux_compat/protocols/VFS_FSM.md). Runtime: `fsm_server.h`. **Per-server：先冻结状态+消息码（对外协议）再改写；只保留正确完整路径，删旁路。** `ipc_rpc_coop_*` 过渡；迁入顺序 blk → fat → vfs。
- Consequences: Per-server state/opcode tables are external protocols. Reviewers reject data-thread device block and half-migrated coop+FSM mixes.

## 2026-12-16 | blk/fat/vfs landed on `ipc_fsm_*`; boot must stay off data-plane RPC

- Context: After FSM rewrite, x86 hung before Boot exec: FAT data thread `vfs_backend_ipc_call` pinged blk (forbidden), and FAT mutated mount table.
- Decision: **Steady-state** = nest_tx / IRQ_DONE / `VFS_MSG_BE_DONE` only. **Boot**: direct virtio until `boot_io_done` → blk enters FSM → FAT polls `vfs_blkdev_serving` (schedule, no blocking RPC) → `boot_ready` → data loop. **`/disk`** mounted by **boot thread** via `KMSG_OP_VFS_MOUNT` (`vfs_cli_k_*`). Shared helper `ipc_rpc_reply_to_caller`.
- Consequences: Pattern Log 2026-12-16 FSM boot; `FAT32_FSM.md` boot steps. aarch64 still has rare between-test hang / munmap KP — track separately.

---

## 2026-12-15 | FAT→blk = coop nest FSM (supersedes in-process / cas_lock / busy)

- Context: Disk hang class ≈ unreachable IPC. First wrong fix: drop leaf→leaf and call `vfs_blkdev_*` in-process under `cas_lock`, then `busy+schedule` — a homemade mutex. That contradicts core **`04-00` §1.1** and **`06-03`**. Compat RPC is **stateless coop**: `nested_call` / try_send, state on job/`@n`, reply = next inbox message (`IPC_RPC_FRAMEWORK.md`, `vfs_coop*`).
- **Wrong paths:** (1) FAT blocking `vfs_backend_ipc_call` blk under VFS nest; (2) in-process `vfs_blkdev_*` + cas/busy; (3) sync `read_fn` blocking in leaf handler.
- **Decision:** **VFS → nest → FAT → nest → Blk leaf → virtio**. Blk owns device. FAT serve: `ipc_rpc_coop_nested_call` + PARKED + resume. Nest reply peer via `ipc_rpc_nest_peer_lookup` (not hardcode VFS). Boot open may blocking-IPC once. Delete `vfs_blkdev.h`.
- **Review notes (same day):** Job disk window must be per-cookie (not global); nest/`set_result` reply rules must match leaf adapt / `vfs_coop_finish`; nest-peer table short `cas_lock` only. Restarting sync `fat32_rofs_*` after each cluster fill was a temporary shape. **2026-12-18:** replaced by resumable `fat32_step_t` + one-cluster window. Must not reintroduce device mutexes.
- **Review notes (misuse fixes):** (1) Never fall back nest reply to `vfs_server_thread_get` — leaf→leaf misdelivery wedges the real waiter. (2) `nested_call` soft `AGAIN` without `NESTED_*` must **not** set `waiting_blk` / PARKED as if nested (mirror `vfs_coop_issue_nested`). (3) Outer job with `@n` reply_port must finish via nest transfer, never `set_result` (poll would drop as “client gone”). (4) Restart+single-cluster window livelocks on multi-cluster dirs. Multi-slot window was the interim fix; 2026-12-18 step FSM makes one-cluster resume legal.
- Consequences: Live layering now in [`FAT32_FSM.md`](../linux_compat/protocols/FAT32_FSM.md) / [`BLKDEV_FSM.md`](../linux_compat/protocols/BLKDEV_FSM.md). Historical plan: [`archive/DISK_FAT32_PLAN.md`](../linux_compat/archive/DISK_FAT32_PLAN.md) §0.1.

## 2026-12-18 | FAT writes are the same resumable FSM jobs

- Context: virtio/blk write already existed; FAT WRITE/TRUNC still replied `EROFS`. A blocking or restart-on-write path would reintroduce the banned leaf wait / single-window livelock.
- Decision: CREATE/MKDIR/UNLINK/WRITE/TRUNC/FLUSH are `ipc_fsm_*` jobs on the FAT data thread. Parser cursor stays in `fat32_step_t`. Miss → nest `BLK_MSG_READ`; dirty window → nest `BLK_MSG_WRITE`; then resume. Record `step_done` before flushing a completed step. Nested parent LOOKUP reuses the job cursor (no second `fat32_step_t` on the 8KiB kstack). `/disk` writes route via `WRITE_SOURCE`; ramfs page cache still requires `WRITE_CACHE`.
- Consequences: [`FAT32_FSM.md`](../linux_compat/protocols/FAT32_FSM.md). Pivot `/` onto disk and FAT `RENAME`/`LINK` remain open.

---

## 2026-12-18 | FAT parser is a resumable step FSM

- Context: FAT leaf already waited on blk via `ipc_fsm_*`, but LOOKUP/READ/READDIR still restarted sync `fat32_rofs_*` after each nest fill and needed a multi-slot cluster window to avoid A/B livelock.
- Decision: Keep one cluster buffer per job. Persist parser cursor in `fat32_step_t`. On `-EAGAIN`, save the cursor, nest-read the missing cluster, then `fat32_step_run` again. Do not restart the walk. FAT hops use the boot `fat_cache`.
- Consequences: [`FAT32_FSM.md`](../linux_compat/protocols/FAT32_FSM.md). Single-cluster window is valid only with resume; restart+one-cluster remains a banned shape.

---

## 2026-12-15 | (superseded) FAT block I/O: in-process `vfs_blkdev_*`

- Superseded same day by **coop nest FSM** entry above. Kept only as a negative example: do not reintroduce sync in-process device mutexes.

---

## 2026-12-12 | `device_types.h` + `irq_attr`; `dev_root` on public API header

- Context: Layout types must not live in `common/` (device contract, not a DSA/tool), and a header-only “device_common module” is not a real module. Modules still must not need prepare/request just to embed `device_node`.
- Decision: `common/irq_attr.h` for trigger/polarity. `rendezvos/device/device_types.h` for `device_node` / ops / `dev_res`. `device.h` = public API + `extern dev_root`. Modules include `device_types.h`; only publishers/finders that touch `dev_root` include `device.h`.
- Consequences: Honest `rendezvos/device/` path; no hollow `common/device_common.h`.

---

## 2026-12-13 | `struct region` helpers + `region_allocator` (library first)

- Context: Boot `memory_regions`, PCI BARs, kmalloc page chunks, and a planned MMIO VA arena all need the same half-open `[addr,len)` geometry; ad-hoc `start`/`len` fields duplicated.
- Decision: Keep **`struct region`** in `common/mm.h` with small predicates (`set` / `end` / `overlap` / `contains` / `left_adjacent` / …). Add **`region_allocator`** (ordered free list + pluggable `select`: first/next/best/worst-fit); **not** `MM_COMMON` (free needs length; lock is caller's). Adopt embeds in **`pci_resource`** and **`page_chunk_node`**; boot `m_regions` uses the helpers. Do **not** put punch-hole/`diff` in `common/mm.h`.
- Consequences: Geometry helpers stay in `common/mm.h` (`10-02-公共基础库与数据结构.md`); algorithm docs in `02-01-区间与region分配器.md` (not under phy/buddy `02-00-物理内存与Buddy分配器.md`). Adopters noted in `02-04-kmalloc与内核堆.md` / `09-04-PCI枚举与配置空间.md`. MMIO arena wiring is a follow-on consumer.

## 2026-12-13 | MMIO map replaces empty-identity (uses `region_alloc`)

- Context: `map_kernel_identity_empty_range` was the MMIO path (identity + offset). Shared 4KiB phys pages cannot safely share one identity VA.
- Decision: **Replace** empty-identity with **`map_kernel_mmio_range` / `unmap_kernel_mmio_range` in `mm_kernel_utils`**. VA placement uses **`region_alloc_first_fit`** over **`KERNEL_MMIO_VA_*` = `[0xfffffe0000000000, +4GiB)`** in **byte** units (callers only allocate page-aligned lengths). `ensure_kernel_identity_range` remains for firmware lifetime maps. Init once after `virt_mm_init`. On `unmap` partial PTE failure, **do not** return the VA to the allocator.
- Consequences: Depends on the region library ADR above. Post-`virt_mm_init` only. Early UART unchanged. Disjoint from identity (`KERNEL_VIRT_OFFSET + phy`) and `map_pages`. Docs: `mm_kernel_utils.h`, `02-01` / `02-02`, `09-01`.

---

## 2026-12-14 | PCI 64-bit BAR size; x86 IRQ route soft-fail for prepare

- Context: virtio-blk `device_prepare` returned `-E_REND_NO_MEM` mapping a BAR whose `len` was `0x100004000` (4GiB+). Root cause: 64-bit BAR size used `(~hi)+1` spliced onto `(~lo)+1`; when hi probe is `0xffffffff`, hi size becomes 1. Separately, x86 `arch_device_irq_route` hard-failed prepare when `madt_irq_route` failed, blocking poll-only drivers.
- Decision: Size 64-bit BARs with a single `~probe64+1`. On x86 route failure, clear `hwirq` to INVALID and still succeed prepare (same optional-IRQ policy as aarch64).
- Consequences: virtio-pci prepare + poll I/O work on q35; `device_request_irq` still fails cleanly if route was skipped.

---

## 2026-12-14 | Device tree: drop PCI `ref_count`; reserve node lifetime hooks

- Context: PCI `ref_count` only gated `enable` after `get`/`put` were deleted (dead check). Dynamic node lifetime still deferred.
- Decision: **Delete** `pci_node.ref_count` and the enable `>1` check. On `device_node` reserve **`i32 refcount`**; next to `dev_root` reserve **`device_tree_lock` (`cas_lock_t`)**. Both unused while the tree stays boot-static; comments mark them for later dynamic insert/remove + get/put (simple counter under the tree lock — not necessarily `refcount.h`).
- Consequences: One place for future lifetime; no misleading PCI-private counter. Find still borrows unlocked.

---

## 2026-12-14 | `strlen_s` (bounded strlen)

- Context: DT `compatible` string lists live in a finite `[data,len)` blob; unbounded `strlen` is unsafe if an entry lacks NUL before `len`. Call sites were hand-rolling `while (i < max && p[i])`.
- Decision: Add **`strlen_s(s, max)`** next to `strcmp_s` in `common/string.h` / `kernel/mm/string.c` (return index of first NUL in `s[0..max)`, or `max` if none; word-scan like `strlen` but never read past `max`). First consumer: `dtb_device_ops` COMPAT match.
- Consequences: Prefer `strlen_s` for bounded buffers; keep plain `strlen` for trusted C strings. Docs: `10-02` §4.1; `09-02` §4.3.

---

## 2026-12-13 | `device_find_matching` (unified probe discovery)

- Context: Resource open was unified (`device_prepare`), but discovery still named firmware-private DFS finders. Callers should program to `device_node` only.
- Decision: **One walk:** `device_find_matching` over `dev_root`. **Per-node only** in firmware: `ops->match`. Match keys: `DEVICE_MATCH_PCI`, `DEVICE_MATCH_DT_COMPAT` / `DT_NAME` / `DT_TYPE` (`str`). `from == NULL` from root; non-NULL continues **after** `from`. Borrow only. **Delete** DTB `find_by_name`/`type`/`compatible` / `_dtb_node_find` and **`pci_get_device`/`put`** (no parallel walk+match APIs).
- Consequences: Platform boot (chosen/cpu), GIC/PSCI, virtio all use this entry. PCI `ref_count` field remains for enable_hw checks but is not bumped by discovery. Docs: `09-01` / `09-02`.

---

## 2026-12-13 | `device_unprepare` is the only teardown

- Context: `device_res_drop` (prepare rollback) and `device_unprepare` did the same `disable_hw` → unmap → free work with divergent error handling.
- Decision: **One function: `device_unprepare`.** Always completes unmap + free (`res == NULL`) so prepare can retry; returns `disable_hw`'s error if that hook failed. Prepare failure paths call `(void)device_unprepare(dev)`.
- Consequences: Supersedes 2026-12-12 `device_res_drop` ADR. Doc: `09-01-设备公共头与dev_res.md` §3 / §3.1.

---

## 2026-12-12 | `prepare` / `unprepare` lifecycle; `device_get_mmio`

- Context: Open path needed a close; `device_mmio` name read like a verb not a getter.
- Decision: Pair **`device_prepare` ↔ `device_unprepare`** (`disable_hw` + **unmap MMIO** + free `dev->res`). Rename accessor to **`device_get_mmio`**. IRQ still `request`/`release_irq` around the resource window.
- Consequences: Doc `09-01-设备公共头与dev_res.md`; callers must `release_irq` before `unprepare` if they claimed a vector. MMIO map policy refined by 2026-12-13 ADR above. Teardown unification: see 2026-12-13 `device_unprepare` ADR.

---

## 2026-12-12 | One `device_*` caller surface; fixed `dev_res.mmios[]`

- Context: Split fill APIs + dynamic `mmios` alloc were leftover complexity; DT already capped at 16, PCI at 6 BARs.
- Decision: **Drivers call only `device_prepare` / `unprepare` / `request_irq`·`release_irq` / `device_get_mmio`.** `dev_res` uses flexible `mmios[]` sized to `n_mmio` after a stack scratch fill. Ops fill only writes the scratch. **`DEV_MMIO_MAX` = 16** (scratch / overflow ceiling; intentional, not PCI BAR count).
- Consequences: irq-only ≈ header only; PCI sparse BAR slots. Doc: `09-01-设备公共头与dev_res.md`. Refined by prepare/unprepare ADR above.

---

## 2026-12-12 | `device_prepare` failure → `device_res_drop` *(superseded)*

- Context: After heap `res` was attached, `enable_hw` / `arch_device_irq_route` / map failures used to return with `dev->res != NULL`, blocking retry and leaking the block.
- Decision *(historical)*: On those failures, **`device_res_drop`**: best-effort `disable_hw`, then free, `res = NULL`.
- Superseded by: **2026-12-13 | `device_unprepare` is the only teardown** (same path for rollback and close).

---

## 2026-12-11 | aarch64 SPI `global_irq_id` == INTID

- Context: SPI space used base 0 and gid = SPI index, forcing `hwirq_to_global` (INTID−32). x86 already used gid = GSI. Extra space base was `GIC_NR_SPI_DEFAULT` (988) to sit after SPI *indices*.
- Decision: SPI `global_irq_id_base = GIC_SPI_START`; **gid == INTID**; `priv[INTID - base]`. Extra `GIC_EXTRA_GID_BASE = GIC_SPI_END+1` (1020) so ranges do not overlap. Drop `hwirq_to_global`; `device_request_irq` uses resolved `hwirq` as gid.
- Consequences: DT/resolve/IAR/`enable_spi`/`irq_global_alloc` share INTID. `choose_local` / `entry_from_local` lose ±32.

---

## 2026-12-11 | IRQ wiring: compose at device, trap stays primitives

- Context: Drivers would otherwise copy `irq_global_alloc` + `register_irq_handler` + `irq_enable`. Putting that inside `device_prepare` mixes resource open with delivery policy (cpu/handler). A trap-level `irq_request` would be composition in the wrong layer.
- Decision: **Trap** keeps only primitives. **Device** owns `device_request_irq` / `device_release_irq` (read `dev_res` → compose alloc/register/enable or disable/free). `device_prepare` still does not claim vectors.
- Consequences: virtio may bind IRQ via `device_request_irq` while I/O stays poll; timer/IPI/migrate still use raw trap APIs.

---

## 2026-12-11 | `arch_device_irq_route` (not PCI/DTB `#ifdef`, not ops table, not hook)

- Context: `pci_dev_res_fill_irq` briefly called `madt_irq_route` under `#ifdef _X86_64_`; DTB fill did GIC 3-cell under `#ifdef _AARCH64_`. That violated “PCI stops at Pin/Line” and duplicated platform decode in firmware modules. Parking the hook in `irq_space` / `trap/` / MADT-only files was rejected — it is device-facing.
- Decision: `device_ops.fill` stages firmware identity in **`dev_irq.hwirq`** (with MMIO). Remap is **`arch_device_irq_route`** (inside `device_prepare`; per-arch `arch/*/device/irq_route.c`), which **overwrites** `hwirq` with the platform wire id / gid. Backends are value-in/value-out like **`madt_irq_route` / `gic_dt_route_irq`** (no `device_node`); aarch64 device layer reads DT cells then calls GIC. x86 later may add `_PRT`. **No** `pci_set_*_router` hook.
- Consequences: `irq_space` / trap stay numbering and delivery. After route, firmware Line/index is not retained. Docs: `09-01-设备公共头与dev_res.md` + `09-04-PCI枚举与配置空间.md` / `09-02-DTB与设备树-aarch64.md` cross-links (2026-12-12).

---

## 2026-12-11 | `device_ops` identity; drop kind flags (E17)

- Context: Brief `DEV_FLAG_KIND_*` on `device_node` duplicated what ops tables already encode; callers wanted fill/enable/map orchestration in core without a parallel enum.
- Decision: `device_node.ops` points at global `pci_device_ops` / `dtb_device_ops`. Downcast = `ops == &*_device_ops` then `container_of`. `device_prepare(dev, irq_index)` = fill → route → mmio_enable. No kind/flags field. Prepare at match/probe (not tree-build).
- Consequences: Adding a firmware type = new ops table + embedder. Docs: **`09-01-设备公共头与dev_res.md`** rewritten; older kind wording in `09-02-DTB与设备树-aarch64.md` / `09-04-PCI枚举与配置空间.md` superseded by this ADR + `09-01-设备公共头与dev_res.md`.

---

## 2026-12-09 | Common `device_node` + single `dev_root` (E17)

- Context: PCI and DTB each had a private tree rooted at `pci_root` / `device_root`. Need a shared OS type for later `dev_res` fill without merging firmware topologies.
- Decision: Introduce `struct device_node` as the **first field** of `pci_node` and renamed `dtb_device_node`. One global `dev_root`. Identity and prepare later refined by **2026-12-11** (`ops`, not kind flags). MMIO/IRQ fill + common map; trap alloc/enable stay outside. Docs: full **`09-01-设备公共头与dev_res.md`**, evolution **E17**.
- Consequences: No single merged multi-type tree yet. Drivers that only need resources go through `device_node`/`dev_res`; virtio protocol transports remain in compat. No core bus registry / get-put / hotplug yet.

---

## 2026-12-08 | PCI INTx stops at Pin/Line; platform `madt_irq_route`

- Context: INTx briefly used a `pci_set_legacy_irq_router` hook and stored GSI/sense on `pci_node`. That pulled platform routing into the PCI module and duplicated types (`u8` vs enums).
- Decision: **PCI** only reads config Pin/Line (`pci_read_irq_from_header`); **pin=0 forces line=0xff**. **No** router hook / `pci_assign_irq` / node GSI fields. **x86** `madt_irq_route(line, pci_bus, …)` does ISO (&lt;16) or identity (≥16 / no SO) + sense. `pci_enable_device` ≡ `pci_enable_resources` (decls only in `pci_ops.h`).
- Consequences: Drivers/arch call `madt_irq_route` with the line, then trap alloc/enable. Future ACPI `_PRT` replaces **PCI** use of Line→route; MADT ISO remains for **ISA** IRQs. Docs: `38` §4.3, `35` §7.3.1, `26` §2. E5 still owns MSI / `_PRT` / device wiring.

---

## 2026-12-08 | disk.img + FAT32; virtio layered (vq / transport / blk)

- Context: Next mainline moves tests onto FAT32 `disk.img`. Core now has `pci_enable_resources` (IRQ-decoupled) and `madt_irq_route`; MSI/`_PRT` still out. Only virtio-blk is in scope first, but queues must serve later devices.
- Decision: Mainline per archived [`DISK_FAT32_PLAN.md`](../linux_compat/archive/DISK_FAT32_PLAN.md) **§0**: virtio-blk **poll** (x86 **virtio-pci** / aarch64 **virtio-mmio**); FAT32 RO at `/disk`. **Virtio split from day one** (§0.2): **core** (virtqueue + feature/status + cfg accessors) / **transport** (pci, mmio) / **device** (blk only). No full virtio bus registry yet. No device IRQ for bring-up; **no core change required** (`pci_enable_resources` + identity map BAR).
- Consequences: Do not block on E5 MSI/`_PRT`. Do not embed vq inside blk-only files. Later virtio-net/etc. add a device layer only. INTx optional later in the driver via `madt_irq_route`.

---

## 2026-12-03 | (superseded) disk.img + FAT32; virtio-blk poll both arches

- Superseded by **2026-12-08** entry above. Old text assumed `pci_assign_irq` rolled back COMMAND (no longer true) and did not lock the virtio core/transport/device split.

---

## 2026-12-03 | futex: embedded anon port + should_block_hook (no core waitqueue)

- Context: M3 needs `FUTEX_WAIT`/`WAKE`. GOALS listed (1) core thin waitqueue vs (2) bare `thread_set_status`+hash. Core v0.1.0 already documents **anon port** sleep and **`should_block_hook`** for the futex word race (`20` §6.8; `ipc.c` comments). nanosleep/poll already block on per-thread anon ports.
- Decision: **Compat-only.** Each waiter **embeds** a `Message_Port_t` (`message_port_init`); WAIT = check word → hash-link → install hook → `recv_msg(&waiter->port)`; WAKE = `arch_mb` then `ipc_system_try_deliver` to matching waiters' ports. No new core primitive; no inventing non-port sleep.
- Consequences: clear_tid exit can `FUTEX_WAKE` after store-0; signals already generic-wake unknown recv ports via `linux_ipc_recv_wake_for_signal`. **Timeout**: same embedded port + `rendezvos_timer_event` (EXPIRE → `-ETIMEDOUT`). Shared / requeue deferred.

---

## 2026-12-03 | VFS = control + data (cd); RPC framework hosts the model

- Context: Single-thread `ipc_rpc_coop_server_loop` on `vfs_listen` mixes accept with nested FS work. Desired model: FTP-style control (blocking listen / match) + one data thread (inbox, continuation/jobs, outbound try_send/transfer); empty data inbox yields via `schedule()` (no new core block). Policy stays in `linux_layer/ipc`, not core.
- Decision: Add **`ipc_rpc_cd_control_loop` / `ipc_rpc_cd_data_loop`**. VFS **control spawns data**, then blocking-listens; forward uses core **`ipc_system_deliver_to`** only (known peer, no port rendezvous — `ipc.h` / `20` §7.3; MSQ 假出队见 `18` §1.5). Data runs coop jobs; nest replies → `vfs_server_thread_get()` (data). **Leaf backends stay `ipc_rpc_coop_server_loop`** (no cd). **clean stays `ipc_server_coop_loop`**. Client reply still reply-port. **No** per-msg worker; **no** core inbox-wait yet.
- Consequences: Three server shapes documented in `IPC_RPC_FRAMEWORK.md`; VFS gains one control thread; backends/clean unchanged in shape.

---

## 2026-08-22 | exit_state: NOTIFIED replaces exit_notify_sent; Link B via proc_has_wait_reaper

- Context: v2 bring-up used `LINUX_EXIT_REAPED` at sys_exit for Link B orphans plus a separate `exit_notify_sent` flag for Link A dedup — two parallel encodings of the same protocol fork.
- Decision: sys_exit **always** sets `ZOMBIE`. Clean chooses Link A vs B with **`proc_has_wait_reaper(proc)`** at `thread_number==0`. Link A commits notify by transitioning **`ZOMBIE → NOTIFIED`** (replaces `exit_notify_sent`). Parent `wait4` / `linux_proc_reap` accept `ZOMBIE` or `NOTIFIED`. Drop `LINUX_EXIT_REAPED`.
- Consequences: One fewer field on `linux_proc_resource_t`; `EXIT_CLEAN.md` §3 updated; no behavior change for tested Link A/B paths.

---

## 2026-08-22 | EXIT_CLEAN v2: parent local reap; drop TASK_REAP_SYNC

- Context: Path-B `run_all` hung after `END test_brk`. v1 used `EXIT_NOTIFY` → parent sets `REAPED` → **`TASK_REAP_SYNC` RPC back to `clean_listen`**. That contended with listen's blocking `recv` on the same port; parent also waited for `thread_number==0` before SYNC, while clean needed SYNC before proceeding — classic deadlock. Separately, `thread_number==0` no longer aligns with `delete_thread` return (append `fini`/detach lags EBR/IPC ref retirement).
- Decision: **Protocol v2** in [`EXIT_CLEAN.md`](../linux_compat/protocols/EXIT_CLEAN.md): clean runs `delete_thread` + **sync `linux_proc_detach_thread`** (+ `wait_all_threads_detached` only when other threads remain); Link A **`EXIT_NOTIFY`** carries **`proc*`**; parent **`linux_proc_reap`** locally — **no** `TASK_REAP*` RPC.
- Consequences: `clean_ipc.c` = `linux_clean_send_thread_reap` only; `wait4` uses EXIT_NOTIFY `proc*` + `proc_parent_has_unreaped_child` for block/ECHILD; orphan Link B = clean inline reap (no kernel_port notify).

---

## 2026-08-22 | EXIT_CLEAN v2 implementation cleanup (post bring-up)

- Context: Bring-up left v1 paths (`find_zombie_child*`, blocking `linux_proc_post_exit_notify`, kernel_port init reaper), redundant `parent_pa`/`pa` aliases, duplicated exit marking in `sys_exit`/`linux_fatal_user_fault`, and thin wrappers.
- Decision: Delete dead v1 APIs; consolidate wait pid matching; extract `linux_proc_mark_exiting`; simplify `clean_handle_thread_reap`; **clean gates notify on `thread_number==0`** (fixes concurrent last-two-thread exit); rename `LINUX_EXIT_CLAIMED`; **`NOTIFIED` replaces `exit_notify_sent`**; refresh DATA_MODEL naming (`res` / `linux_proc_resource_t`).
- Consequences: Smaller `proc_wait_ipc.c` / `sys_wait.c` / `sys_proc_registry.c`; docs updated (EXIT_CLEAN C.2, WAIT4, DATA_MODEL).

---

## 2026-08-18 | Core has no TCB; VSpace lives on the thread

- Context: `Tcb_Base` duplicated lifetime with `Thread_Base` (belong_tcb, task thread list, `delete_task` vs last `delete_thread`, fake `root_task` for kernel threads). That tax showed up in fork/exit/VFS vs lookup and blocked freezing the core model.
- Decision: Core object model is **thread + address space**. `create_thread` / `copy_thread` require a non-NULL `VSpace*` and take ownership of the caller’s live ref (create/clone/`ref_get`, including an explicit get of `root_vspace` for kernel threads — typically via `gen_thread_from_func`). To share a user AS, the caller `ref_get`s first. `schedule` activates user `thread->vs` only for `THREAD_FLAG_USER`; kernel/idle may leave the last user AS loaded (performance). Linux pid/wait/fd/signal is a heap `linux_proc_resource_t`. Last thread `fini` detaches the proc; `linux_proc_reap` is wait/clean. Runnable attach is `add_thread_to_manager` (no `thread_start` / `thread_join`). Bare-core / incbin harness keeps `gen_thread_from_elf` + `run_elf_program` (Path B); Linux user images still use `load_elf_to_vs` + personality exec.
- Consequences:
  - Removed `Tcb_Base`, `get_cpu_current_task`, `new_task_structure` / `delete_task`, `root_task`, task append hooks.
  - VFS/clean must use `proc->vs` (non-owning cache) or the client thread’s `vs`, never `linux_current_vs()` on a kernel server thread.
  - Docs: [`core/docs/v0.1/full/03-任务与调度/`](../../core/docs/v0.1/full/03-任务与调度/), [`APPEND_HOOKS.md`](../linux_compat/APPEND_HOOKS.md), [`DATA_MODEL.md`](../linux_compat/DATA_MODEL.md).

---

## 2026-08-18 | exit/wait under thread+VSpace (no TCB)

- Context: After vs moved onto the thread, Path-B `run_all` hung after `END test_brk`. Old TCB deferred `del_vspace` until `delete_task`/`wait`. New last-thread `delete_thread` drops `thread->vs` while kernel/idle still had the user AS loaded (`current_vspace` / `tlb_cpu_mask`), so `delete_thread` could fail or hang in `del_vspace` and never send Link A `EXIT_NOTIFY`.
- Decision: Teardown split (unchanged): core `delete_thread` drops `thread->vs` ownership only; personality `linux_proc_reap` does **not** free vs. `schedule` may leave the last user AS loaded on kernel/idle (performance); teardown does **not** switch back to `root_vspace`. **`del_thread_structure` runs `fini` (detach) before the `thread->vs` put**, but detach may lag from the listen thread's perspective — clean uses **sync `linux_proc_detach_thread`** after `delete_thread`, then **`linux_proc_wait_all_threads_detached` only when `exit_last_thread` is set and other threads remain** (multi-thread fallback). **Exit/wait message protocol superseded by EXIT_CLEAN v2 (2026-08-22)** — no `TASK_REAP_SYNC`.
- Consequences: Kernel threads hold a get on `root_vspace` for their lifetime; physically may keep running with a leftover user CR3/TTBR. Invariant: `current_vspace == user vs` ⇒ this CPU holds that vs’s extra. See [`EXIT_CLEAN.md`](../linux_compat/protocols/EXIT_CLEAN.md) object split, [`INVARIANTS.md`](INVARIANTS.md).

---

## 2026-08-16 | Multi-zone PMM: weak hook fills `mem_zones` directly

- Context: Need fixed-capacity multi-zone before buddy is up (no early allocator). A parallel `pmm_zone_config` / “slot” table duplicated `MemZone` fields. Initcall / compat is too late for `phy_mm_init`.
- Decision: `ZONE_NR_MAX` capacity + `nr_mem_zones` compact prefix. Weak **`configure_pmm_zones_hook`** (strong override in arch/early `.o`) writes `mem_zones[i].{lower_addr,upper_addr,pmm}` and `nr_mem_zones`; `pmm_configure_zones` validates / falls back to single NORMAL+buddy; `split_pmm_zones` only intersects with `m_regions`. No second boot-config struct.
- Consequences: Second pool (e.g. DMA) is an early strong hook + static `struct pmm`, not a late compat feature. Callers pick the zone’s `pmm` explicitly. See [`core/docs/v0.1/full/02-内存管理/`](../../core/docs/v0.1/full/02-内存管理/)（PMM 分区）.

---

## 2026-08-09 | CMDLINE policy lives in upper Makefile (not core)

- Context: Hybrid split kernel — core must not hardcode compat busybox boot argv (`sh /tests/run_all.sh`) into its Makefile/`configure.py`. Invading core with that default couples mechanism to upper-layer demo policy.
- Decision: **core** only accepts `CMDLINE=` (empty if omitted) and may pass it to QEMU `-append` / bootargs. **Root `Makefile`** injects `LINUX_BOOT_CMDLINE_DEFAULT` via `CONFIG_CMDLINE` / `RUN_CMDLINE`. Empty bootargs still fall back in `linux_boot.c` for compat PID1.
- Consequences: Rebuilding core alone without upper inject yields empty cmdline (compat default argv still applies at PID1). Do not reintroduce busybox strings into `core/Makefile`. See [`NEXT_PLAN.md`](../linux_compat/NEXT_PLAN.md) §1.

---

## 2026-08-09 | Busybox bring-up compromise ledger closed

- Context: `BUSYBOX_BOOT_DEFERRALS.md` tracked demo compromises; `/init` + `run_all` gate is good enough to stop treating that list as live P0.
- Decision: Archive to [`archive/BUSYBOX_BOOT_DEFERRALS.md`](../linux_compat/archive/BUSYBOX_BOOT_DEFERRALS.md). Live backlog → [`NEXT_PLAN.md`](../linux_compat/NEXT_PLAN.md). UART/console server is **extra**, not a busybox-close blocker.
- Consequences: Further work is Phase 5 / polish / uart_server design; do not reopen “busybox deferral” as the primary tracking doc.

---

## 2026-07-27 | VFS tables use growable page_slice (no fixed BSS)

- Context: cpio/ns raised to 2048 fixed BSS, readdir used 128KiB static/`names[][]` on stack, handles/ramfs/blkdev similarly hard-capped — demo-era bombs.
- Decision: `vfs_slice_table` packs records so none straddle pages; grow via `page_slice_set_size` + new pages (old KVAs stay valid). Soft max `VFS_SLICE_TABLE_SOFT_MAX`. Stack I/O uses one heap PAGE scratch. See [`archive/VFS_DYNAMIC_STORAGE.md`](../linux_compat/archive/VFS_DYNAMIC_STORAGE.md).
- Consequences: Rootfs growth no longer requires recompiling caps; OOM returns errors; namespace pointer links remain valid across grow.
- Follow-up (same day): **S2** — drop `vfs_ns_node.path[]`, rebuild with `vfs_ns_path_of` (cpio/ramfs/inode/fd path kept as keys/snapshots). **S3** — mount / backend registry / pcache slots also on `vfs_slice_table`.

---

## 2026-07-26 | Global port names encode (service, cpu, local_id)

- Context: Repeated `register_port` collisions and “port not found” on exit/clean paths; ad-hoc names (`ipc_wk_*`, bare `*_server_port`) do not scale on SMP with per-CPU pools.
- Decision: Canonical grammar in [`doc/linux_compat/protocols/PORT_NAMING.md`](../linux_compat/protocols/PORT_NAMING.md): identity is `(service, cpu, local_id)` (or client `(service, caller_id)`); strings are `{svc}_c{cpu}`, `{svc}_c{cpu}_w{wid}`, `{svc}_cli_{id}`; global listen only as documented exception `{svc}_listen`.
- Consequences: New ports must follow the grammar; migrate legacy names in lockstep with clients; centralize format helpers; worker names always include **service** and **cpu**.

---

## 2026-07-26 | Link A vs B: only live parent is a wait reaper

- Context: Treating `ppid==0` as link A forced `EXIT_NOTIFY(kernel_port)` on every test exit, pinned per-CPU clean workers, then listen accepted `THREAD_REAP` but could not dispatch (`send done`, no `enter`). Contradicted link B in the same protocol doc.
- Decision: `proc_has_wait_reaper` is true **only** if `ppid>0` and the parent proc exists. Init-adopted / orphan exits use **Link B** (clean inline `linux_proc_reap` after detach; no EXIT_NOTIFY). `EXIT_NOTIFY` only to live parent `wait_port`. See [`protocols/EXIT_CLEAN.md`](../linux_compat/protocols/EXIT_CLEAN.md).
- Consequences: Test/harness exits no longer force EXIT_NOTIFY to kernel_port; clone/wait4 (live parent) still uses link A + async EXIT_NOTIFY.

---

## 2026-07-26 | RPC reply is blocking rendezvous (not try_send)

- Context: Splitting “blocking for TASK_REAP_SYNC / best-effort try_send for VFS” looked like it protected VFS from abandoned clients, but bare `try_send` races live clients still entering `recv` (boot: shared `vfs_backend_caller` → `reply best-effort failed`). Shared singleton reply ports also violate PORT_NAMING under concurrent backend register.
- Decision: All live request–reply servers use **`ipc_rpc_reply` / blocking `send_msg`**. Abandoned clients release reply ports on teardown; core wakes `block_on_send`. Kernel VFS clients use unique `vfs_cli_k_*` names. Removed unused generic `per_msg_worker` pool from `rpc.c`.
- Consequences: Protocol matches rendezvous IPC; no silent drop of live replies; docs no longer prescribe VFS best-effort.

---

## 2026-07-26 | clean_server: THREAD_REAP on listen; EXIT_NOTIFY async only

- Context: Routing every `THREAD_REAP` through a generic `per_msg_worker` pool, plus one listen thread per CPU on the same `clean_listen`, produced repeated `send THREAD_REAP done` with no `THREAD_REAP enter` (pending / handoff lies).
- Decision (partial, later corrected): Inline THREAD_REAP / TASK_REAP* on listen; one-shot **only** for EXIT_NOTIFY. No framework-wide worker pool. Temporarily collapsed to one BSP `clean_listen` — that collapse was a misread of the design (see 2026-08-02 entry below).
- Consequences: Pool/handoff bug fixed; BSP-only listen was an unintended bottleneck.

---

## 2026-08-02 | clean_server: shared `clean_listen` + per-CPU threads

- Context: BSP-only one thread starved AP reapers. A mistaken follow-up used per-CPU ports `clean_c{cpu}` + owner_cpu routing, which **prevents** cross-CPU cleanup (core0 reap handled on core1) — that contradicts the design.
- Decision: **One global port** `clean_listen` (PORT_NAMING §4). **One coop thread per CPU**, all `recv` that port. Clients always send to `clean_listen`. Keep THREAD_REAP inline; **no** per-msg worker pool. Do not collapse to BSP-only; do not split into per-CPU listen names.
- Consequences: Cross-CPU reap restored; AP threads participate; docs match.

---

## 2026-08-02 | EXIT_NOTIFY: listen try_deliver + park (drop gen_thread)

- Context: One-shot EXIT_NOTIFY threads were a transitional escape from blocking listen on `wait_port`. Coop already had try/park; clean still spawned workers.
- Decision: `linux_proc_try_post_exit_notify` via `ipc_system_try_deliver` (avoids listen `send_msg_queue`). AGAIN → per-CPU park list; `ipc_server_coop_loop` poll returns true → `schedule` instead of blocking `recv_msg`. Alloc/hard fail → pending_exits+poke. No EXIT_NOTIFY `gen_thread`.
- Consequences: Same-thread coop FSM; v1 `KMSG_OP_CLEAN_TASK_REAP*` removed from tree; fewer threads under ash `run_all`.

---

## 2026-08-02 | Single-thread server = cooperative event loop (not blocking handler)

- Context: VFS/clean need one listen thread. Blocking handlers wedge everyone. The old per-msg worker pool was already gone, but dead APIs remained (`ipc_server_recv_loop`, unused `ipc_port_name_worker*`) and `ipc_rpc_server_loop` comments looked like a dispatch/pool model.
- Decision: **`ipc_server_coop_loop`** in `rpc.c` (preferred). **`ipc_rpc_server_loop`** kept only as transitional same-thread blocking request–reply for VFS/backends — it does **not** spawn workers. Deleted unused `ipc_server_recv_loop` and worker port-name helpers. Core rendezvous fix separate and required. **THREAD_REAP zombie wait stays inline** (EXIT_CLEAN handshake); parking it without guaranteed `EXIT_NOTIFY` hung ash `wait4` after the first Path B `run_all` test (Link A). Coop `poll_pending` only advances EXIT_NOTIFY worker teardown (no `schedule` inside poll).
- Consequences: Less API surface; docs match code; VFS migration to coop is explicit follow-up.

---

## 2026-08-02 | VFS coop is the direction; reply-aware framework landed

- Context: clean_server proves one-way coop. VFS still blocks listen on nested backend RPC and client reply.
- Decision: Land **`ipc_rpc_coop_*`**. Listen send queue serializes with **`send_owner`**. No per-msg worker pools.
- Consequences: Framework ready for VFS/backends.

---

## 2026-08-02 | VFS + backends on `ipc_rpc_coop_server_loop` (phase 1)

- Context: All four FS IPC servers used blocking `ipc_rpc_server_loop`.
- Decision: backends → leaf coop; vfs_listen → `ipc_rpc_coop_server_loop`.
- Consequences: Client reply parks on all four.

---

## 2026-08-02 | VFS READ/WRITE nested coop park (phase 2)

- Context: Phase 1 still blocked vfs_listen for the whole backend RTT on every I/O.
- Decision: **`vfs_coop.c` / `vfs_coop_path.c`** — listen is fully coop: nested park for
  READ/WRITE and path ops (incl. READLINK/MOUNT/GETDENTS); local one-shots
  (close/lseek/fstat/umount/backend_register) finish inline. Leaf backends use
  `IPC_RPC_COOP_REPLIED` + blocking reply. Nested reply ports `vfs_cli_k_j<seq>`.
  Kern `vfs_lookup_path` / `vfs_backend_{lookup,mkdir,unlink}` remain sync for
  exec/load and namespace rollback only.
- Consequences: Concurrent client replies / other listens can progress while a READ/WRITE waits on backend; OPEN/namespace still sync-nested.

---

## 2026-08-02 | Leaf backend reply = blocking (`IPC_RPC_COOP_REPLIED`)

- Context: After backends moved to coop `NEED_REPLY`+`try_send`, boot hung at `exec /init`. Nested VFS uses `try_recv` only (no RECV waiter on the nested reply port); leaf `try_send` never enqueues a SEND waiter either → poll livelock.
- Decision: Leaf backends complete with **blocking `ipc_rpc_reply`** and return **`IPC_RPC_COOP_REPLIED`** (framework releases job; no second try_send). Keep `NEED_REPLY`+`try_send` only when the peer **blocking-`recv_msg`** (user/kern RPC clients).
- Consequences: Nested READ/WRITE and blocking `vfs_backend_ipc_call` (kern load / sync OPEN) rendezvous again; leaf may block in reply (acceptable — no nested work on that thread).
- Superseded (reply path): 2026-08-06 nest reply transfer.

---

## 2026-08-06 | Nested VFS reply = `ipc_transfer_message` (request still port)

- Context: Nested reply via `vfs_cli_k_j*` + leaf blocking `send_msg` worked but was asymmetric port rendezvous. §8.3 already allows known-peer transfer. Pure transfer does **not** wake `recv_msg` port waiters — so request→leaf must stay on listen port; reply→VFS is safe because VFS is in coop `NESTED_RECV` (parked poll drains `recv_msg_queue`).
- Decision: Nested TLV `t` = `@n<cookie>` (not a registered port). Leaf `enqueue` + `ipc_transfer_message` to `vfs_server_thread_get()`. VFS coop loop drains nest-resp kmsgs (`IPC_RPC_NEST_RESP_OPCODE` / `"qq"`). Sync `vfs_backend_ipc_call` unchanged (real reply port + blocking reply). Do **not** invent port-wait wake in linux_layer. Also delete unused transitional **`ipc_rpc_server_loop`** / `ipc_rpc_server_handler_t` (all FS already on coop).
- Consequences: Drop per-job `vfs_cli_k_j*` for coop nested; request-side direct deliver deferred until leaf idle model or core wake API.

---

## 2026-08-03 | VFS path ops nested FSM (phase 3); coop is the direction

- Context: Tests passed after leaf blocking reply. Question: is coop appropriate? OPEN/MKDIR/LOOKUP still sync-nested and can wedge listen for a backend RTT.
- Decision: **Keep coop.** Single listen must park nested work (`try_send`/`try_recv` + schedule) so other clients progress. Split namespace into **prepare (local) / nested RPC / commit**; `vfs_coop_path.c` FSM for OPEN, STAT/CHDIR/FACCESSAT, MKDIR, UNLINK, then **RENAME/LINK/GETDENTS**. Kern `vfs_lookup_path` may still block. Leaf backends stay `IPC_RPC_COOP_REPLIED`.
- Consequences: Listen no longer blocks on common path-op / dirent backend RTT; **readlink / mount / umount** remain follow-ups (or accept rare sync).

---

## 2026-04 | Stdout/stderr `write` shim without VFS

- Context: User tests and minimal libc need `write` on fd 1/2 before an fd table and filesystem exist.
- Decision: Implement `sys_write` in `linux_layer/io/sys_write.c` as a **console/UART backend** for fd 1 and 2 only; reserve future dispatch through a per-process fd table to real files (documented in `doc/linux_compat/STDIO_SHIM.md`).
- Consequences: No `read`/stdin in this step; user pointer copy is not yet full `copy_from_user` (documented).

---

## 2026-07-09 | Per-process fd table in compat (scheme B)

- Context: Bootstrap put fd numbers on vfs_server; broke Linux dup2/stdout redirect and mixed process semantics into FS server.
- Decision: **`linux_proc_resource_t.fs`** holds fd 0–31; vfs_server holds **`vfs_handle_t`** open-file state only. IPC carries abs paths (open) or handle ids (I/O). Console write stays local unless fd redirected to VFS.
- Consequences: Removed `vfs_fd.c`; OPEN fmt `siu`; getcwd local. See `doc/linux_compat/FD_TABLE.md`.

---

- Context: read-mostly IPC port lookup; RB-based path was removed.
- Decision: use dynamic slot array + OA hash + per-slot generation token.
- Consequences:
  - simpler hot lookup path and token-based cache resolve.
  - requires careful rehash rollback discipline and teardown handling.

## 2026-04 | Generic string-keyed index named `name_index` (not “named_slot_table”)

- Context: the reusable backend is “index string name → stored value (+ row generation for cache tokens)”; the old name sounded like an implementation detail (“slot”) rather than the role.
- Decision: expose it as `name_index` (`name_index_t`, `name_index_token_t` with `row_index` / `row_gen`); port table embeds `name_index_t by_name`.
- Consequences:
  - clearer mental model at call sites; internal storage remains a row array + open-addressing hash.
  - `name_index_token_t` stays as a typedef alias for `name_index_token_t` (IPC-facing name unchanged).

## 2026-03 | Thread cache stores hash + token, no name copy

- Context: avoid duplicate string compare/storage in thread cache entries.
- Decision: remove `name_copy`; lookup resolves all same-hash candidates via token.
- Consequences:
  - saves per-thread cache memory.
  - collision handling relies on trying all same-hash candidates.

## 2026-03 | Kernel IPC messages use a common envelope (`kmsg`)

- Context: multiple in-kernel server threads communicate via lock-free IPC; ad-hoc per-service payload structs make validation/versioning hard.
- Decision: reserve a kernel message `msg_type` and wrap payloads in a versioned `kmsg` header with `kind + payload_len`.
- Consequences:
  - message receivers can validate `magic/version/len` before casting.
  - new services add new `kind` values without changing the base IPC layer.

## 2026-03 | 64-bit index/capacity/token fields in port table path

- Context: target architectures are 64-bit; alignment/consistency favored.
- Decision: use 64-bit widths for slot index/capacity/token index on port table path.
- Consequences:
  - more uniform type model and fewer width-conversion footguns.
  - hash bucket storage uses more memory than 32-bit variant.

---
## 2026-03 | When to forward work to server threads

- Context: core provides primitives (thread/memory/IPC/page-table basics), but certain “business semantics + resource ownership / lifecycle constraints” must not be executed directly on the caller stack without additional safety.
- Decision: forward work to a top-level server thread only if at least one condition holds:
  - caller context resources may be unavailable (example: `exit` teardown must run after switching to a safe vspace/stack).
  - strict serialization is required for a shared/unique resource (example: network/NIC queue ownership).
  - complex multi-step rollback/lifecycle correctness is better centralized into a single executor.
- Consequences:
  - core stays focused on primitives with stronger low-level invariants.
  - server threads become the place for strong ordering and lifecycle correctness.

---
## 2026-03 | Current user mappings are 4K-only (so COW targets 4K first)

- Context: radix tree 用户态分配路径固定调用 4K 页映射并且 `user_fill_range()` 只 `map(..., level=3)`；当前未维护用户态 2M/huge 节点数据结构。
- Decision: implement fork+COW minimal closure for 4K first; extend to 2M/huge only after the user-side 2M mapping data-path is introduced.
- Consequences:
  - avoids unnecessary huge-page COW complexity early.
  - keeps page-table teardown/reclamation scoped to the common 4K path.

---
## 2026-03 | Hybrid kernel: core primitives + server threads via IPC

- Context:
  - `core/` implements the minimal kernel core: scheduling/thread management, memory primitives (PMM/radix/`map_handler`/unmap), and fast IPC/port-based object lookup.
  - Higher-level “Linux compatibility” and syscall semantics are implemented as in-kernel `servers/` (and other kernel-mode services).
  - Syscalls in `linux_layer/` typically do not execute heavy cleanup directly; they send requests via IPC ports to the corresponding server thread.
  - Some teardown actions (e.g. `exit` cleanup) must be performed outside the caller’s unsafe execution context (stack/vspace hazards), similar to the motivation behind `clean_server`.
- Decision:
  - Keep `core/` as a set of reusable, tightly-scoped primitives with strong lifetime/teardown invariants.
  - Centralize business semantics and resource-ownership ordering into server threads that operate through IPC message passing.
  - Use server forwarding when (1) the caller context may be invalid or unsafe for the action, or (2) serialization over a shared/unique resource is required.
- Consequences:
  - Pros:
    - Clear layering: fewer places where low-level memory/page-table invariants are broken by high-level syscall semantics.
    - Stronger lifetime correctness: teardown and refcount ownership can be centralized and audited in one service.
    - Better performance predictability: hot IPC/data paths stay in `core`, while expensive/complex operations move to servers.
    - Matches your “one syscall service thread owns the hard part” design, reducing multi-core contention on unique resources.
  - Cons / risks:
    - Requires very explicit core<->server contracts (what core guarantees vs what server must guarantee).
    - Teardown correctness becomes a cross-module invariant; missing a single reclamation step (e.g. vspace page-table frames) causes leaks.
    - Debugging complexity increases: a failure can manifest far from the code that triggered it (via message passing).
    - Future features like `fork+COW` increase the surface area of correctness: page refcounting and rmap coherence must remain consistent under server-driven lifetimes.
  - Targeted improvements for future work:
    - Define a small set of “ownership + teardown” invariants that every server must respect when driving `core` primitives.
    - For fork/COW, formalize how radix tree nodes and rmap entries are duplicated so exit cleanup never mis-frees shared physical pages.
    - Expand tests to cover server-driven teardown paths and memory reclamation regressions under concurrent workloads.

---

## 2026-05 | Signal context: arch files under `linux_layer/signal/arch/`

- Context: `rt_sigreturn` on aarch64 requires restoring the **full** EL0 syscall trap frame (`REGS[]`, `SPSR`, `SP_EL0`), not only PC/SP/x0. Inline `#ifdef` in deliver/restore was hard to maintain; x86 benefits from symmetric full-frame save for robustness.
- Decision: Add `linux_signal_arch_save_context` / `linux_signal_arch_restore_context` in `linux_layer/signal/arch/signal_context_{x86_64,aarch64}.c`; keep `signal_deliver.c` / `signal_restore.c` arch-neutral. Extend `linux_signal_restore_t` with `linux_signal_restore_arch_t` selected by header.
- Consequences:
  - Makefile wildcard `linux_layer/*/*/*.c` builds both arch files; each `.c` guarded by `#if defined(_AARCH64_)` / `_X86_64_`.
  - No core/ change required for this split.
  - Future arches add one pair of files + one restore arch header.

---

## 2026-08 | Do not advertise `HWCAP_CPUID` without EL0 MRS emulation

- Context: aarch64 busybox after PID1 exec merge trapped at `mrs x0, midr_el1` (ESR unknown/IL). QEMU log: branch from glibc after seeing AT_HWCAP bit 11.
- Decision: `AT_HWCAP` advertises only features usable without kernel traps we do not handle (`FP|ASIMD|EVTSTRM`). Omit `HWCAP_CPUID` until core implements ID-register MRS emulation (Linux `do_el0_undef` path).
- Consequences: No new arch forks in boot/exec paths; one auxv constant. x86 was unaffected (`AT_HWCAP=0`).

## 2026-08 | Kernel boot is not a test harness (`test_*` → boot)

- Context: Default boot is Path B `/init` → busybox `run_all.sh`. `linux_layer/tests/` and `test_runner.h` / `test_cookie` were leftover harness names blocking a clean `execve("/init")` path.
- Decision: Move launcher to `linux_layer/init/linux_boot.c`; API `linux_boot_notify_exit` / `boot_wait.h`; field `boot_wait_cookie`. Delete kernel manifest loader, `elf_read_test`, and `test_*.h`. Keep `rootfs/tests/` as **userspace** suite dir.
- Consequences: Prep for exec-based PID1; docs updated (`USER_TESTS.md`, `CODE_STRUCTURE.md`).

## 2026-05 | Fork/clone children must not inherit boot wait cookie

- Context: Boot wait used `linux_thread_append_t` cookie (then `test_cookie`) via `clean_server` → notify. Fork children inherited the cookie and **prematurely completed** the wait while the parent was still in `wait4`.
- Decision: **`linux_thread_append_copy`** clears `boot_wait_cookie` (formerly `test_cookie`) and `clear_tid` on every `copy_thread` child. Only Path-B `/init` keeps the cookie (set in `linux_boot.c` after spawn).
- Consequences:
  - Documented in [`APPEND_HOOKS.md`](../linux_compat/APPEND_HOOKS.md) §5, [`BUGFIX_FORK_SYSCALL_STALE_USER_CONTEXT.md`](../linux_compat/BUGFIX_FORK_SYSCALL_STALE_USER_CONTEXT.md) §B, and [`CROSS_ARCH_VERIFICATION_LOG.md`](../linux_compat/CROSS_ARCH_VERIFICATION_LOG.md) checklist.
  - Any new `copy_thread` consumer must keep `thread.copy` clearing boot-wait-only fields.

---

## 2026-07 | Append lifecycle via hook tables (init / copy / fini)

- Context: Linux proc/thread state lived in core append bytes; separate `elf_init_handler` params and `copy_thread` append memcpy caused drift and fork bugs.
- Decision: Core exposes `thread_append_hooks_t` (`append_info_len` + init/copy/fini). Compat defines static `linux_thread_append_hooks`; ELF first load uses `thread.init`; fork/clone use `linux_proc_*` + `thread.copy`; teardown uses `thread.fini` (detach proc). Superseded for process state by 2026-08-18 (heap `linux_proc`, no task append).
- Consequences:
  - Canonical compat doc: [`APPEND_HOOKS.md`](../linux_compat/APPEND_HOOKS.md).
  - `gen_thread_from_elf` / `create_thread` take the thread hook table only.
  - `linux_proc_clone_from()` encapsulates CLONE_VM vs fork signal/fs policy for `sys_clone`.

---

## Add New Decision Template

```md
## YYYY-MM | <title>

- Context: <what pressure/problem existed>
- Decision: <what was chosen>
- Consequences:
  - <good>
  - <trade-off/risk>
```

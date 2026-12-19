# AI Collaboration Docs

This folder stores persistent AI collaboration artifacts for the whole repository (under `doc/ai/`).

**Discovery:** the repo root `AGENTS.md` points Cursor Agent here; keep that file short and link-focused so this folder stays canonical.

## Files

- **Repository documentation map:** [`../README.md`](../README.md).
- **How to use core (canonical, not in this folder):** [`core/docs/v0.1/full/README.md`](../../core/docs/v0.1/full/README.md) — index of the 46 topic files (dirs `00-总览` … `11-测试`), plus `core/include/` headers for exact signatures. **`core/docs/USING_CORE.md` and `core/docs/GUIDE.md` no longer exist** (pre-v0.1 layout; content moved into `v0.1/full/`). Note `core/docs/v0.1/compat/` is a *planned* handbook — nothing there yet, don't cite it as a source.
- Before `linux_layer/` / `servers/`: read the matching `v0.1/full/` topic file(s); record gaps here or in `doc/linux_compat/`, not duplicate core usage docs upstream.
- **Archived docs:** [`archive/README.md`](archive/README.md) — snapshots; their internal relative links are **not maintained** (many broke when docs were moved/renamed). Only fix links in live docs.
- `AI_CHECKLIST.md`: mandatory review checklist for AI-assisted changes.
- `CODE_QUALITY_PATTERNS.md`: abstract patterns distilled from real optimizations (patterns > specific rules).
- `ASSIST_HISTORY.md`: append-only change history for AI-assisted commits.
- `ARCHIVE_POLICY.md`: rotation/archiving rules for history files.
- `INVARIANTS.md`: runtime/design invariants that must stay true.
- `DECISIONS.md`: short architecture/design decision log (ADR-lite).
- **`IPC_MESSAGE.md`: kmsg/TLV envelope + ⚠️ §Message ownership — the truth source for message ref relay** (who owns a `Message_t` at each transition, which ref-release function matches which object type, `thread_lookup_port` returning an owning ref, nest-token reply routing). Read it before touching any send/recv site; `CLAUDE.md` §2.8/§3.6 are only its derived summary.
- **Port naming (compat):** [`../linux_compat/protocols/PORT_NAMING.md`](../linux_compat/protocols/PORT_NAMING.md).
- `TEST_MATRIX.md`: minimum tests by change type.
- **Linux compat verification log**: [`../linux_compat/CROSS_ARCH_VERIFICATION_LOG.md`](../linux_compat/CROSS_ARCH_VERIFICATION_LOG.md) (paired x86_64/aarch64 runs).
- **Linux compat progress index**: [`../linux_compat/PROGRESS.md`](../linux_compat/PROGRESS.md) (roadmap → status → gaps).
- `RED_TEAM_REVIEW.md`: adversarial review checklist for regression hunting.
- `DOC_REVIEW_TRACKER.md`: living tracker for `core/docs/v0.1/full/` review status, residuals, and fixes (updated each round). **Scope is `core/` docs only** — compat-layer docs are all AI-maintained and carry no reviewed status, so they are fair game to fix.
- **Compat MM/L4 design notes** (live, compat-side policy only; core-side semantics belong to `core/docs/v0.1/full/02-内存管理/`): `L4_REGISTRY_AND_RADIX_BINDING.md`, `MM_BACKEND_FRONTEND_API.md`, `RADIX_RANGE_LOCK_FIVE_PHASES.md`. `RADIX_TREE_API_GUIDE.md` is a `Moved` stub.
- `SYSCALL_IMPLEMENTATION_STATUS.md`: syscall 实现进展原始记录（论文素材：约束、妥协、伪实现）。
- ⚠️ `SYSCALL_QUICK_REFERENCE.md` **stale**（顶栏 2026-05-17，"已实现 16 个 syscall"）— 现状真源是 [`../linux_compat/NEXT_PLAN.md`](../linux_compat/NEXT_PLAN.md) / `PROGRESS.md`。归档候选，勿当现状读。
- ⚠️ `AI_DOCS_UPDATE_SUMMARY.md`: one-time record of a past doc-restructure. Archive candidate; not policy.
- `archive/`: superseded / archived AI docs (see `archive/README.md`).

## Workflow

**Standard workflow (linux_layer/, servers/, tests/)**:
1. Implement or propose code changes (prefer **local edits + diff for review**).
2. Run review using `AI_CHECKLIST.md` (and `TEST_MATRIX.md` when applicable).
3. **Verification gate:** record what was run (`make …`, tests, boot) or explicitly **not run**.
4. **Commit gate:** leave changes **uncommitted** unless user explicitly approves.
5. When user **does** approve a commit: append one entry to `ASSIST_HISTORY.md`.
6. If a new bug pattern appears, update `AI_CHECKLIST.md` in the **same commit**.

**Special workflow (core/ changes)**:
1. **Stop immediately** if AI discovers need to modify core/.
2. **Propose change:** explain what/why/how with design alternatives.
3. **Wait for user approval** before implementing.
4. **User review:** user reviews, possibly iterates with AI.
5. **User commits:** only user commits core/ changes, not AI.

**Rationale:** core/ contains high-quality, iteratively-optimized code. AI assists in linux_layer/ to verify rapid Linux compatibility layer construction on top of core/ framework.

## Rules for assistants (read first)

**Core constraints**:
- **core/ modification ban:** AI must not modify core/ code without explicit user approval. Propose changes first, wait for approval, then implement.
- **Abstraction over specificity:** Prefer one general rule covering many cases over many narrow rules.
- **Checklist hygiene:** When a lesson applies broadly (e.g. naming), fold it into **one abstract pattern** (role, symmetry, ownership). Use in-repo code as **examples only**.

**Documentation discipline**:
- `core/docs/v0.1/full/` (via its `README.md` index): **canonical "how to use core"** for any external code. Do not duplicate in `doc/linux_compat/` or here.
- `core/include/` headers: authoritative signature/header map.
- `AI_CHECKLIST.md`: single authoritative place for **checkable abstract patterns**.
- `INVARIANTS.md`: **runtime/design** truths only. Cross-reference checklist, don't duplicate.
- After substantive AI-assisted work, update checklist/history **before** considering the change "closed".
- When discovering undocumented core helpers: propose updates to the matching `core/docs/v0.1/full/` topic file; maintainer review—**do not modify `core/` without approval**.

**Verification and commits**:
- Do not claim correctness without verification or maintainer review.
- Leave changes uncommitted by default; only commit when user explicitly approves.

## Goal

**Primary objective:** Verify that AI can rapidly construct a Linux compatibility layer (200-300+ syscalls, multi-arch) on top of the core/ framework while maintaining code quality and architectural coherence.

**Documentation purpose:** Keep context durable across model context resets/restarts and reduce repeated failures by maintaining abstract patterns and verified lessons learned.


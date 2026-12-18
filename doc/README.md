# RendezvOS_Linux — documentation map

**Single entry point** for repository-wide documentation.

---

## Three domains

| Domain | Start here | Scope |
|--------|------------|--------|
| **Using core** | [`core/docs/README.md`](../core/docs/README.md) → [`v0.1/full/`](../core/docs/v0.1/full/README.md) | Public APIs, call patterns, MM/IPC/trap usage — **all “how to use core” docs live under `core/docs/v0.1/`** |
| **Linux compat** | [`linux_compat/README.md`](linux_compat/README.md) · next: [`linux_compat/NEXT_PLAN.md`](linux_compat/NEXT_PLAN.md) | Syscall / VFS / disk+virtio plans |
| **AI / process** | [`ai/README.md`](ai/README.md) | Invariants, checklist, IPC wire format, tests |

**Rule:** `core/docs/` does not describe the compat layer. Compat docs do **not** duplicate core usage guides.

---

## I work on…

| Task | Read |
|------|------|
| Anything that **calls core APIs** | [`core/docs/v0.1/full/README.md`](../core/docs/v0.1/full/README.md) topic files + `core/include/` headers |
| Linux **syscall / signal / VFS** policy | [`linux_compat/README.md`](linux_compat/README.md) canonical table |
| **AI-assisted change** | [`ai/AI_CHECKLIST.md`](ai/AI_CHECKLIST.md) + [`ai/INVARIANTS.md`](ai/INVARIANTS.md) |
| **Before commit** | [`ai/TEST_MATRIX.md`](ai/TEST_MATRIX.md) |

---

## Linux compat — canonical

See [`linux_compat/README.md`](linux_compat/README.md). Archived drafts: [`linux_compat/archive/README.md`](linux_compat/archive/README.md).

---

## AI / cross-cutting

| Document | Role |
|----------|------|
| [`INVARIANTS.md`](ai/INVARIANTS.md) | Runtime rules |
| [`AI_CHECKLIST.md`](ai/AI_CHECKLIST.md) | Review patterns |
| [`IPC_MESSAGE.md`](ai/IPC_MESSAGE.md) | kmsg / TLV / reply port `t` |
| [`linux_compat/protocols/`](linux_compat/protocols/README.md) | **servers / compat / core IPC 通信协议合集** |
| [`linux_compat/protocols/PORT_NAMING.md`](linux_compat/protocols/PORT_NAMING.md) | **全局 port 命名约定**（service / cpu / worker） |
| [`DECISIONS.md`](ai/DECISIONS.md) | ADR-lite |

AI doc archive: [`ai/archive/README.md`](ai/archive/README.md).

---

## Maintenance

1. **Core usage** → only [`core/docs/v0.1/`](../core/docs/README.md) (full / compat / evolution); update there.
2. **Compat policy** → `linux_compat/` canonical table.
3. **Core code change** → `core/docs/v0.1/full/` topic files if patterns change.
4. New failure pattern → `AI_CHECKLIST.md` with the fix.

Workflow: [`ai/README.md`](ai/README.md) · [`AGENTS.md`](../AGENTS.md) · [`CLAUDE.md`](../CLAUDE.md).

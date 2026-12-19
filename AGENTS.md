# Agent instructions (RendezvOS_Linux)

Use **Chat / Agent** with this repo. Start with **[`CLAUDE.md`](CLAUDE.md)** — it is the progressive
entry point (kernel model → constraints derived from it → document index). Everything else is on demand.

Documentation map (paths below are **links to open when needed**, not files to auto-include —
do not paste their contents into this file or into a prompt):

- Index of everything: [`doc/README.md`](doc/README.md) — read first
- Compat-layer design + live doc classification: [`doc/linux_compat/README.md`](doc/linux_compat/README.md)
- Workflow and AI rules: [`doc/ai/README.md`](doc/ai/README.md)
- "How to use core": [`core/docs/v0.1/full/README.md`](core/docs/v0.1/full/README.md) (index of the v0.1 topic
  files; `core/docs/USING_CORE.md` and `core/docs/GUIDE.md` are the retired pre-v0.1 layout)

Before treating a change as done:

1. Review against [`doc/ai/AI_CHECKLIST.md`](doc/ai/AI_CHECKLIST.md) (especially §0 meta-rules and §7 API/type discipline).
2. **Verification:** run build/tests when possible, or state what was **not** run — do not claim correctness
   without evidence or maintainer review (see the workflow section of [`doc/ai/README.md`](doc/ai/README.md)).
3. **Commit:** do not commit unless the maintainer asked for a commit or confirmed the batch; assistants
   default to **uncommitted** changes + diff for review. Never modify `core/` without a written proposal
   approved by the maintainer ([`CLAUDE.md`](CLAUDE.md) §3.1).
4. New bug patterns: update that checklist **and** its **Pattern Log** in the **same** batch as the fix.
5. On an approved commit: append one entry to [`doc/ai/ASSIST_HISTORY.md`](doc/ai/ASSIST_HISTORY.md) (template inside),
   and only for documents this batch actually changed.

Do not duplicate long policy here; keep `doc/ai/` as the canonical source.

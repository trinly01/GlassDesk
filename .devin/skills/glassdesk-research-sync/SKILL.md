---
name: glassdesk-research-sync
description: Update GlassDesk research notes using primary sources and clearly mark verified versus unverified claims
allowed-tools:
  - read
  - grep
  - glob
  - edit
  - exec
---

Synchronize research into the GlassDesk workspace.

Rules:
- Read `.devin/handoffs/SHARED_CONTEXT.md` and relevant files in `.devin/handoffs/` before editing.
- Prefer primary sources: Microsoft documentation, GitHub issues/PRs/source, official driver documentation, measured technical writeups.
- Mark each claim as verified, vendor-claim, measured-report, inference, or unverified-memory.
- Include URLs and access dates where possible.
- Do not treat subagent output as verified when the subagent lacked web access.
- Keep `docs/research-decisions.md` concise: decision, evidence, rejected alternative, confidence, next validation.

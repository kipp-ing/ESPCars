---
name: espcars-tx-safety
description: Review TX safety when a diff changes bus transmission paths, defaults, examples or documentation.
---

# TX safety review

Sources: [CLAUDE.md](../../../CLAUDE.md),
[CONVENTIONS.md §Hard rules](../../../docs/CONVENTIONS.md#hard-rules),
[PLAN D3](../../../docs/PLAN-robustness.md#decisions-jan-2026-12-06), and the
[inject context contract](../../../docs/can_gateway-user-guide.md).

## Checklist

- A diff that widens any default that causes transmission is a blocker.
- `listen_only: false` stays the default (D3); do not ask to flip it.
- Name every new or changed TX path in the PR: `send`, `cyclic_sends`, routes
  and forwarding, isotp/uds/ccp requests, and `inject`.
- Examples and docs stay observe-first.
- Call `inject()` only from the owning main-loop task, never from an ISR.
- Any TX-path change is a behavior change and requires `verify.py` exit 0 or
  `[bench-pending]` under AGENTS.md.

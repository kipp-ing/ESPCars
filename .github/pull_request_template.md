<!-- Fill every section. A reviewer reads this PR, not your session (AGENTS.md).
     Write "n/a: <reason>" rather than deleting a section. -->

## Package

<!-- Work package ID from docs/PLAN-robustness.md, or `none: <reason>`.
     Kind: mechanical / bench-pending / behavior change (docs/CONVENTIONS.md, Behavior neutrality).
     `Closes #N` only when no bench debt remains (mechanical, or verify.py exit 0 under Bench).
     Bench-pending: `Refs #N`, not `Closes #N`, so the merge leaves #N open, labelled
     `bench-pending`, with a **Bench check.** section; H1 (#132) closes it with the evidence. -->

- Package:
- Kind:
- Closes # / Refs #

## Spec IDs covered

<!-- One row per requirement ID of the package spec: the test that proves it, and its result. No spec: `n/a: <reason>`. -->

| Req ID | Test (file::name) | Result |
|---|---|---|
| | | |

## What changed / left out

<!-- What changed, and what was deliberately left out, with the reason.
     If the plan was wrong, say so here and fix it in this PR. -->

## Gates run

<!-- One line per gate with its exact command and result. Name each gate you did not run, and why. -->

- [ ] `script/check.sh`:
- [ ] `make -C tests/host`:
- [ ] compile fixtures (`script/test_build_components.py compile …`):
- [ ] clang-tidy targets: n/n

## Finding counts

<!-- Before → after, per lint or tidy tool this PR touches; or `n/a: no lint/tidy tool touched`. -->

| Tool | Before | After |
|---|---|---|

## Measurement delta

<!-- Baseline → after, board MAC, untraced image, esp_timing commit; or `n/a: no hot path`. -->

## Review rounds

<!-- Rounds per AGENTS.md §Review rounds. Zero confirmed blockers to merge. -->

| Round | Reviewer (Codex/Claude) | Vendored skill + pin | Confirmed blockers | Fixed in |
|---|---|---|---|---|

Verifier verdict:

## Bench

<!-- `verify.py` exit code, laps/s and date; or `bench-pending: #issue`. -->

## Behavior / TX

<!-- What could differ at runtime, even if near-identical. The TX line is mandatory. -->

- What could differ:
- TX default widened: no

## Questions

<!-- Decisions you need from someone. Ask, then stop. Don't guess. -->

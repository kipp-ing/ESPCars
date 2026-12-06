---
name: espcars-review-context
description: Load first when reviewing ESPCars with the vendored upstream ESPHome skills.
---

# ESPCars review context

## Precedence and scope

[CLAUDE.md](../../../CLAUDE.md) hard rules > `espcars-*` > upstream skills.
The PR repository is `kipp-ing/ESPCars`. The base is `origin/main`:
`git merge-base origin/main HEAD`. This overrides both the `upstream dev` and
`origin dev` steps in `silent-failure-review` §Scope. Review the diff against
that base and the package spec; follow [AGENTS.md](../../../AGENTS.md) §Review rounds.

## Reference mapping

- Upstream's `AGENTS.md` section 4 means
  [upstream AGENTS.md at the pin](https://github.com/esphome/esphome/blob/884448b9ff45dc98ecaa1ec7c6fd701fb8623f4b/AGENTS.md),
  never this repository's AGENTS.md.
- `esphome/components/<c>/` means `components/<c>/`. `esphome/core/…`,
  `esphome/const.py` and `helpers.h` mean the installed package at the
  [requirements_test.txt](../../../requirements_test.txt) pin (`esphome==2026.11.0`, F4).
  A helper absent there is **not available at pin**, non-blocking, and never
  grounds for editing esphome core. Stay external-component-safe.
- A hardware test report means `verify.py` exit 0, or `[bench-pending]` per
  AGENTS.md. The excluded skills `hardware-test`, `pr-workflow`,
  `mipi-display-review` and `display-test` are not available; ignore them.
  Use ESPCars' bench rules, MAC identity, locks and selftest instead.
- The closing PR-review/comment step in `silent-failure-review` uses
  `gh pr view <n> --comments` and
  `gh api repos/esphome/esphome/pulls/<n>/comments`. The repository is
  `kipp-ing/ESPCars`; use `gh pr view <n> --repo kipp-ing/ESPCars --comments`
  and `gh api --paginate repos/kipp-ing/ESPCars/pulls/<n>/comments`, never
  the `repos/esphome/esphome` endpoint. Reviewers A and B skip this step entirely
  to preserve independence under AGENTS.md §Review rounds: no PR body and no
  earlier A findings; only the Verifier may read earlier round records.
- PR hygiene means AGENTS.md §The PR description is your report: the local
  [PR template](../../../.github/pull_request_template.md), filled in. Upstream's
  `[tag]` titles and `.github/PULL_REQUEST_TEMPLATE.md` do not apply.

## Findings format

Use the verbatim record in AGENTS.md §Review rounds: ID, by, skill §, sev,
file:line, finding, verdict, fix. Severity is blocker, should or nit. Keep a
`silent-failure-review` HIGH, MEDIUM or LOW in the finding text. Verifier verdicts
are confirmed, partial, style or refuted, as in
[the 2026-11 review](https://github.com/kipp-ing/ESPCars/blob/d32cd38600b4614fb22c2b0dfa08fa229fe3d5a8/docs/REVIEW-esphome-2026-11.md#L9).
`fix` is a commit SHA, `—` or `won't fix: <reason>`.

# ESPCars — guide for Codex and other agents

Use the KI Ping method, see skill `ki-ping` and [`ki-ping.md`](ki-ping.md).

Read [`CLAUDE.md`](CLAUDE.md) first. It is the agent guide for this repo and
applies to every agent, not only Claude. Its hard rules hold here too, above
all: TX on a vehicle bus is safety-relevant, stay external-component-safe, and
never commit real vehicle data (`script/check_no_private_data.py` guards it).

Current focus and bench state: [`docs/HANDOVER.md`](docs/HANDOVER.md). Open items
are GitHub issues, labelled per component and `bench-pending` where a bench run is
owed; package names in them (F1, A1, S1, …) refer to
[`docs/PLAN-robustness.md`](docs/PLAN-robustness.md). The behavior-neutrality rules cited
below are in [`docs/CONVENTIONS.md`](docs/CONVENTIONS.md#behavior-neutrality);
the bench debt is the `bench-pending` issue label, with H1
([#132](https://github.com/kipp-ing/ESPCars/issues/132)) as its umbrella.

## What differs for an agent without the bench

- **You cannot run `verify.py`.** The HIL bench is not reachable from your
  sandbox, and it may be offline. So a change must be either
  *mechanical* (behavior-neutral) or *bench-pending*, as defined in
  `docs/CONVENTIONS.md` (section "Behavior neutrality"). Mark a bench-pending
  PR with `[bench-pending]` in its title, and reference its issue with
  `Refs #N`, not `Closes #N`, so the merge leaves the issue open. Label that
  issue `bench-pending` (open one if none, with the component label,
  `robustness` and `hil`) and give its body a **Bench check.** section: what
  could differ, and how the bench checks it. It is merged after review; the
  bench check happens once, in H1
  ([#132](https://github.com/kipp-ing/ESPCars/issues/132)), which closes the
  issue with the evidence.
- **Gates you can run:** `script/check.sh` (pytest, host C++ tests, clang-format,
  `esphome config` on all build YAMLs) and `script/test_build_components.py compile` on the affected
  `tests/components/` fixtures. CI runs the full compile matrix. `script/check.sh`
  must pass before every commit.
- Ruff, Ruff format, pyupgrade, yamllint, EOF and trailing-whitespace findings now block both `script/check.sh` and CI.
- **`gateway_core.h` and other ISR or lock-free code:** change it only together
  with new host test cases in `tests/host/`. A concurrency change needs a case
  with a real thread, not an argument.

## The PR description is your report

A reviewer (Claude) reads the PR, not your session, so the description must
stand on its own: fill the template,
[`.github/pull_request_template.md`](.github/pull_request_template.md). Its
sections carry the work package and kind (*mechanical*, *bench-pending* or
behavior change), what changed and what was left out with the reason, the
exact gate commands with their results (name a gate you could not run, and
say why), finding counts before and after, what could differ at runtime (see
`docs/CONVENTIONS.md` "Behavior neutrality"), and your questions. Ask them,
then stop. Don't guess.

If the plan is wrong or no longer matches upstream, fix the plan in the same
PR and say so under "What changed / left out".

## Working rules

- Branch off `main`, open a PR, merge with a merge commit. Never push to `main`.
  A component PR in a wave targets its `train/<wave>` branch, not `main`
  (`docs/CONVENTIONS.md`, "Trains").
- Never mix reformatting with logic changes in one PR.
- Don't silence a linter with `NOLINT` or `noqa` unless a comment says why.
- If a step needs a decision the plan doesn't cover, stop and ask. Don't guess.

## Review rounds

Review the diff against `origin/main` (base: `git merge-base origin/main HEAD`)
and the work-package spec. Run at most 3 rounds, then Jan decides.

| Round | Input | Skills and order | Output |
|---|---|---|---|
| Reviewer A (Codex) | Diff against `origin/main` plus spec | Load order below, then applicable detail skills | Independent findings with skill §, severity and file:line |
| Reviewer B (Claude) | Diff against `origin/main` plus spec; never the PR body or A's findings | Same load order as A | Independent findings with skill §, severity and file:line |
| Verifier (Claude) | Diff against `origin/main` plus spec and A/B findings; never the PR body | `espcars-review-context`, then the skill each finding cites | confirmed, partial, style or refuted, as in [the 2026-11 review](https://github.com/kipp-ing/ESPCars/blob/d32cd38600b4614fb22c2b0dfa08fa229fe3d5a8/docs/REVIEW-esphome-2026-11.md#L9) |

A and B load these skills **in order**:

1. `espcars-review-context`
2. All four rule skills: `espcars-tx-safety`, `espcars-isr-iram`,
   `espcars-no-private-data`, `espcars-led-rule`
3. `code-review`
4. `silent-failure-review`
5. Each detail skill that `code-review` points to for the touched paths:
   `component-codegen`, `config-validation`, `component-tests`,
   `embedded-memory`, `automations`, `breaking-changes`.

Codex receives explicit file paths with `codex exec -s read-only`; never rely
on auto-discovery. For example, pass `.agents/skills/espcars-review-context/SKILL.md`,
then `.agents/skills/<name>/SKILL.md` for every required skill above, along with
the spec path and the diff command. Claude sees the same 13 skills via the
`.claude/skills` directory symlink. Follow the context skill's reference mappings
and findings format. Keep A and B independent until the Verifier receives both.

Post one PR comment per round using this record verbatim:

```
### Review round <n> — head <sha7>
Skills: upstream esphome/esphome@884448b (code-review, silent-failure-review, <detail skills used>),
        espcars-* @ <git log -1 --format=%h -- .agents/skills>; drift vs dev: <0 | N findings, dev@sha7>
Agents: A = Codex <model>, B = Claude <model>, Verifier = Claude <model>
| ID | by | skill § | sev | file:line | finding | verdict | fix |
|----|----|---------|-----|-----------|---------|---------|-----|
| r<n>-1 | A | silent-failure-review §What to look for, 4 | blocker | `x.cpp:12` | … | confirmed | <sha7> |
| r<n>-2 | B | espcars-tx-safety §… | should | … | … | refuted: <one line why> | — |
Confirmed blockers open: <k>  →  <round closed | round n+1 | 3 rounds reached: Jan>
```

`sev` is blocker, should or nit: `blocker` would stop an upstream PR, `should`
is a requested change, `nit` is optional
([2026-11 review](https://github.com/kipp-ing/ESPCars/blob/d32cd38600b4614fb22c2b0dfa08fa229fe3d5a8/docs/REVIEW-esphome-2026-11.md#L18-L19)).
A `silent-failure-review` HIGH, MEDIUM or LOW
goes into the finding text. `fix` is a commit SHA, `—` or `won't fix: <reason>`.
The orchestrator posts the comment with `gh pr comment`.

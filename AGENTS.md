# ESPCars — guide for Codex and other agents

Read [`CLAUDE.md`](CLAUDE.md) first. It is the agent guide for this repo and
applies to every agent, not only Claude. Its hard rules hold here too, above
all: TX on a vehicle bus is safety-relevant, stay external-component-safe, and
never commit real vehicle data (`script/check_no_private_data.py` guards it).

Currently running work: the robustness push,
[`docs/PLAN-robustness.md`](docs/PLAN-robustness.md) — your task names its work
package (F1, A1, S1, …). Open items are GitHub issues, labelled per component
and `bench-pending` where a bench run is owed. The bench state is
[`docs/HANDOVER.md`](docs/HANDOVER.md). The earlier upstream-quality plan,
[`docs/PLAN-esphome-quality.md`](docs/PLAN-esphome-quality.md), keeps the
behavior-neutrality rules and the P9 ledger cited below.

## What differs for an agent without the bench

- **You cannot run `verify.py`.** The HIL bench is not reachable from your
  sandbox, and it may be offline. So a change must be either
  *mechanical* (behavior-neutral) or *bench-pending*, as defined in the plan
  (section "Behavior neutrality"). Mark a bench-pending PR with
  `[bench-pending]` in its title, and add a row for it to the P9 ledger in
  the plan: what could differ, and how P9 checks it. It is merged after
  review; the bench check happens once, in P9.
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
stand on its own:

1. **Phase**: which plan phase this is, e.g. `P1a`, and whether it is
   *mechanical* or *bench-pending*.
2. **What changed**, and what was deliberately left out, with the reason.
3. **Gates run**: the exact commands and their results (pass/fail, counts).
   Name a gate you could not run, and say why.
4. **Finding counts** before and after, for every lint or tidy tool the
   phase touches.
5. **Behavior**: anything that could differ at runtime, even if it is
   near-identical (see the plan's "Behavior neutrality").
6. **Questions**: decisions you need from someone. Then stop. Don't guess.

If the plan is wrong or no longer matches upstream, fix the plan in the same
PR and say so under 2.

## Working rules

- Branch off `main`, open a PR, merge with a merge commit. Never push to `main`.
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
| Verifier (Claude) | Diff against `origin/main` plus spec and A/B findings; never the PR body | `espcars-review-context`, then the skill each finding cites | confirmed, partial, style or refuted, per `docs/REVIEW-esphome-2026-11.md` |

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

`sev` is blocker, should or nit. A `silent-failure-review` HIGH, MEDIUM or LOW
goes into the finding text. `fix` is a commit SHA, `—` or `won't fix: <reason>`.
The orchestrator posts the comment with `gh pr comment`.

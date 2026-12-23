# Plan: robustness push, December 2026

**Goal:** over the next several days, bring ESPCars from "conventions fixed" to
"engineered". That means a written architecture, specs with traceability, measured
timing and heap, recorded reviews held to the ESPHome guidelines, and real gates.
No small-fix work: every package goes through the loop below.

Jan decided on 2026-12-06 to run this strongly multi-agent, with explicit roles and
review rounds, and to use esp_timing often for timing and heap. The
[decisions](#decisions-jan-2026-12-06) are recorded below.

This plan rests on three read-only gap reports from 2026-12-06:

- [The architecture gap report](https://github.com/kipp-ing/ESPCars/blob/6911c4cb9a0ed5440b5443eec69375250c92b869/docs/robustness/gap-architecture.md) (superseded by [ARCHITECTURE.md](ARCHITECTURE.md)): the architecture is
  sound, with no cycles, pure cores and bounded rings. It has no written contract
  across components. §4 proposes ten rules and ranks ten refactorings.
- [The process gap report](https://github.com/kipp-ing/ESPCars/blob/d32cd38600b4614fb22c2b0dfa08fa229fe3d5a8/docs/robustness/gap-process.md) (deleted in F5; its
  items are GitHub issues) ranks 15 gaps: hardware
  debt, unrecorded reviews, missing specs, no coverage, thin glue tests, heap churn,
  unpinned dependencies, no releases, and missing measurement.
- [The esp_timing gap report](https://github.com/kipp-ing/ESPCars/blob/6911c4cb9a0ed5440b5443eec69375250c92b869/docs/robustness/gap-esp-timing.md) covers what the tool
  can do today, including heap levels H0–H6. It lists what blocks routine use (C5, the
  bench collision, the host pin, IRAM) and ranks 12 improvements. **That repo's own
  session owns this report.** See [Two sessions](#two-sessions-two-contexts).

This push builds on earlier quality work, deleted in F5 and now tracked in issues:
the [upstream-quality plan](https://github.com/kipp-ing/ESPCars/blob/d32cd38600b4614fb22c2b0dfa08fa229fe3d5a8/docs/PLAN-esphome-quality.md) (P0–P7 done; P8 is
[#92](https://github.com/kipp-ing/ESPCars/issues/92); the P9 bench run is H1 [#132](https://github.com/kipp-ing/ESPCars/issues/132), with one `bench-pending` issue per
component, [#140](https://github.com/kipp-ing/ESPCars/issues/140)–[#145](https://github.com/kipp-ing/ESPCars/issues/145), plus [#70](https://github.com/kipp-ing/ESPCars/issues/70) for the C5 bus-off gate (P9-01)) and the [2026-11 review ledger](https://github.com/kipp-ing/ESPCars/blob/d32cd38600b4614fb22c2b0dfa08fa229fe3d5a8/docs/REVIEW-esphome-2026-11.md)
(171 rows, 80 fixed; the 91 open rows are R1 [#64](https://github.com/kipp-ing/ESPCars/issues/64), [#72](https://github.com/kipp-ing/ESPCars/issues/72) and the Q6 issues
[#133](https://github.com/kipp-ing/ESPCars/issues/133)–[#139](https://github.com/kipp-ing/ESPCars/issues/139)).

## Findings that shape the plan

1. **Hardware debt.** 111 commits since the P9 reference have not run on hardware.
   P9 is written for boards that have left the bench. Rig v2 is green for the first
   time on `codex/rig-v2` (#68), so a reference rig exists again from there on.
2. **No ESPCars PR has a recorded review.** The review process exists only as
   prose in `AGENTS.md`. The ESPHome RMT driver work used upstream's own agent skills
   (`.agents/skills/code-review`, `silent-failure-review` and nine more). This repo
   has none of them.
3. **No architecture document, and nobody owns the rules that span components.**
   The rules affected are task priorities, setup order, TX gating, failure
   propagation and hardware ownership:
   - The gateway switch gates only forwarding.
   - A failed component does not propagate its failure.
   - Hardware ownership is not checked.
4. **Coverage is not measured.** can_gateway is the safety-relevant TX/ISR component,
   and it has no spec in this repo.
5. **esp_timing's bench boards are rig v2 boards.** Its C6 is Cyan, its ESP32 is
   Purple, and its S3 is White. Its rule is "leave the latest test image
   installed, never restore". The rig needs the opposite. Without a contract, each
   repo breaks the other's bench.
6. **esp_timing's heap analysis targets crash forensics.** Routine numbers must
   come from the untraced product image, because a traced image costs up to about 94 KB
   of heap and can lose CAN frames.

## Decisions (Jan, 2026-12-06)

| # | Question | Decision |
|---|---|---|
| D1 | Bench | **One shared rig, one lock, separate boards for tool development.** See [Bench contract](#bench-contract). |
| D2 | Reviews | **Codex + Claude are enough; Copilot is not needed.** The point is *known prompts* and the ESPHome guidelines met as strictly as for the RMT driver PRs. The prompts are upstream's agent skills, vendored and pinned (F6). |
| D3 | TX defaults | Left to us. **Keep the defaults**: `listen_only: false` matches ESPHome `canbus`, and changing it breaks configs. Make every TX path explicit in the TX gate matrix (A1). Make the config-time checks errors (A3). Decide the switch semantics in A5. The hard rule stays: never widen a TX default. |
| D4 | Tracking | **Fold everything in, then work it off step by step.** ESPCars: all open items become GitHub issues (F5). esp_timing keeps its own ledger. |
| D5 | esp_timing scope | **Two multi-agent sessions with fully separate contexts.** ESPCars *uses* esp_timing and never develops it. esp_timing answers ESPCars' requests and improves itself, working its own backlog. |
| D6 | Bench-gated refactorings | Left to us. **Allowed in this push**, one at a time, after the F1 baseline exists. Each needs verify.py before and after, plus an esp_timing measurement. H1 (P9 remap) is not a precondition. |

## Two sessions, two contexts

| | ESPCars session | esp_timing session |
|---|---|---|
| Repo | `kipp-ing/ESPCars` (GitHub) | `git.kipp.ing/jan/esp_timing` |
| Kickoff | this plan, [prompt below](#kickoff-prompt-espcars-session) | `esp_timing/docs/handover-2026-12-06-espcars-robustness.md` |
| Owns | components, specs, architecture, rig v2 images, verify/selftest | the tool, its specs/ledger, its dev boards, its matrix |
| Never | edits esp_timing, opens an esp_timing worktree | edits ESPCars, flashes a rig board without the lock |
| Uses the other | runs esp_timing from a **pinned esp_timing commit** (recorded per measurement) | builds ESPCars YAMLs read-only from a recorded ESPCars commit |

**Request protocol.** The two sessions talk via `SendMessage` (`ListAgents` shows the
other local session). A request is one message in this form:

```
REQ-ESPCARS-<n>: <one-line need>
why:       <which ESPCars package needs it>
example:   <yaml + board + command the answer must make work>
done when: <observable result in ESPCars>
```

The esp_timing session records each request in its own ledger. When it has an
answer, it replies with the esp_timing commit and the exact command. ESPCars logs
the request and the reply in its tracking issue (`label: esp_timing`). Neither session
reads the other's files to find out what happened, so the contexts stay separate.

## Bench contract

- **Boards.**
  - Rig v2 is **Cyan (C6), Yellow (C5) and Purple (ESP32)**, plus foreign
    Green/Orange (never touched). The ESPCars session owns the rig.
  - **Tool development uses its own boards**, so its matrix can keep its own
    "leave the image installed" rule. Since 2026-12-06 these are **White (S3)
    `DC:54:75:E1:B2:8C`, timing-c5 `14:C1:9F:8B:24:DC` and timing-c6 `AC:EB:E6:D4:00:CC`**.
    ESPCars' `ports.py` refuses all three. timing-c5 differs from Yellow only in the last byte.
  - esp_timing has no classic ESP32 of its own. ESP32 runs use Purple under the lock until a devkit is added.
- **Lock.** One lock file both repos honour: `~/.local/state/kipp-bench/bench.lock`,
  in the fixed `kipp-bench-lock/1` format from esp_timing@`759ce3ca`:
  [rules](../tests/hil/fixtures/kipp-bench-lock/bench-lock-v1.json) and
  [example](../tests/hil/fixtures/kipp-bench-lock/bench-lock-example.json).
  `held` entries contain owner, purpose, token, started_utc, boards, host and pid;
  the top-level `left` map contains each board's last released image/hash/commit.
  - **The lock is per board.** The esp_timing matrix on its own boards does not block `verify.py`.
  - ESPCars' `script/hil/*` requires the target held by `BENCH_LOCK_TOKEN` before
    any flash, reset, probe or console open, even on a free board. Refusals exit 3.
    One outer `script/hil/bench_lock.py run` session spans reflash and gates.
  - esp_timing refuses rig boards unless the lock names them.
- **Handback.** Nobody restores the previous image as cleanup. Whoever takes a
  board flashes what they need. On release, the top-level `left` map records an
  image per board. ESPCars stores upload evidence in `x_espcars.flashed[MAC]` on
  its own entry; unknown keys from the other implementation survive rewrites.
  `verify.py` refuses without this session's three matching ring images;
  `selftest --no-flash` requires this session's selftest images.
- **Board names.** For rig boards, esp_timing resolves `--board cyan|yellow|purple`
  through ESPCars' `script/hil/ports.py` (by MAC; positional selection requires
  the holder's token, Purple confirmation resets only its rear-hub bridge).
  Passive `ports.py --json` stays lock-free.

F2 (ESPCars side) and the esp_timing session's first package implement this.

## Roles (ESPCars session)

Each role is a separate agent with a short brief: under about 150k context, one
package per run, no anchoring conclusion. The orchestrator holds the plan.
Agents share the limit, about four Codex jobs at once **across both sessions**.

| Role | Played by | Owns | Must not |
|---|---|---|---|
| **Orchestrator** | main Claude session | plan, dispatch, merge order, gates, talking to Jan and to the esp_timing session | implement packages itself |
| **Architect** | Claude agent | `docs/ARCHITECTURE.md`, layer and context rules, ADRs (`docs/adr/NNNN-*.md`), architecture check on every PR | write production code |
| **Spec owner** | Claude agent | specs per component with requirement IDs, acceptance criteria **before** the engineer starts, traceability table (requirement → test) | judge code by the PR's own claims |
| **Engineer** | Codex (`codex exec -s workspace-write`, worktree per package) | implementation against the spec | widen a TX default, edit esphome core, add real vehicle data |
| **Test engineer** | Claude agent (not the engineer) | tests from spec and data, not from code; glue tests, fault injection, fuzz, TSan, never-compiled config shapes | weaken an existing assertion |
| **Reviewer A** | Codex, read-only | review with the vendored upstream skills | fix what it reviews |
| **Reviewer B** | fresh Claude agent | the same skills, independently, given the diff and spec, never the PR body or A's verdict | see A's findings first |
| **Verifier** | fresh Claude agent | confirms or refutes each A/B finding against the code; disagreements and blockers only | |
| **Code-quality owner** | Claude agent → Codex | CI and tooling: pins, coverage, ci-custom parity, RAM/flash delta, clang-tidy targets, TSan job | make a check blocking before it reaches zero findings |
| **Measurement owner** | Claude agent | esp_timing runs (pinned tool commit) before and after every hot-path package; sends requests to the esp_timing session | develop esp_timing; supply the laps/s gate from a traced image |
| **Bench lead** | orchestrator | lock, `selftest.py`, `verify.py`, scope, the bench-pending queue | infer a wiring fault from symptoms |

### Review prompts (D2)

- **Source of the prompts.** Upstream ships 12 skills at
  `884448b9ff45dc98ecaa1ec7c6fd701fb8623f4b`. F6 vendors the eight needed by
  review rounds byte-identically into `.agents/skills/`: `code-review`,
  `silent-failure-review`, `component-codegen`, `config-validation`,
  `component-tests`, `embedded-memory`, `automations`, `breaking-changes`.
  Exclude `hardware-test` (large board tooling conflicts with the ESPCars bench
  contract), `display-test` (depends on it; no displays), `mipi-display-review`
  (no displays), and `pr-workflow` (upstream repository and PR rules).
  `.agents/upstream.json` classifies all 12 and records hashes;
  `.agents/UPSTREAM.md` records provenance, the MIT notice and bump procedure.
  `.claude/skills` is one directory symlink to `../.agents/skills`.
- **Local skills.** Five separate skills adapt the upstream rules without
  editing their copies: `espcars-review-context`, `espcars-tx-safety`,
  `espcars-isr-iram`, `espcars-no-private-data`, `espcars-led-rule`.
- **Recorded on the PR.** AGENTS.md §Review rounds assigns skill order and
  independent inputs to A, B and the Verifier, and supplies the record template.
  Each round posts skill versions, findings, verdicts and fix commits.
- **Stays current.** `script/vendor_skills.py verify` blocks offline in both
  `check.sh` and CI; `drift` compares all 12 with upstream `dev`, report-only,
  with a total network deadline of 15 seconds. `update --from <checkout>` bumps
  from a clean checkout after every new upstream skill has been classified.

## The loop, per work package

```
 1 Spec owner      acceptance criteria + req IDs  ─┐ behavior change? → Jan approves
 2 Measurement     baseline (timing + heap) if the package touches a hot path
 3 Engineer        implement in .claude/worktrees/<branch>; Test engineer writes tests
 4 Gates           script/check.sh, make -C tests/host, compile matrix, tidy target n/n
 5 Review round    A (Codex) + B (Claude) with the vendored skills → Verifier → Engineer fixes
                   repeat until zero confirmed blockers; at most 3 rounds, then Jan
 6 Measurement     after: compare vs baseline (regression = finding, back to 3)
 7 Bench           take lock → verify.py exit 0 for any behavior change (else bench-pending)
 8 Merge           orchestrator; review recorded on the PR; `Closes #N` closes the issue,
                   but a bench-pending PR says `Refs #N`, not `Closes #N` (open until H1)
```

**Definition of done for a package:**
- The acceptance criteria are covered by tests named in the traceability table.
- All gates are green.
- There are zero confirmed blockers.
- The measurement shows no regression.
- The review is recorded on the PR.

## Work packages (ESPCars), in order

Sizes: S is less than half a day of agent work, M is about a day, L is several days.
**B** means bench-gated.

### Phase 0: foundation

| ID | Issue | Package | Size | Notes |
|---|---|---|---|---|
| F1 | done: [#67](https://github.com/kipp-ing/ESPCars/pull/67), [#68](https://github.com/kipp-ing/ESPCars/pull/68) | Land #67 (C1) and #68 (rig v2); record the rig v2 baseline in HIL.md and CLAUDE.md | S | Jan, 2026-12-06: the lap rate is accepted as it is (8.3/s vs 10–12/s on the old firmware). Record the baseline; the A/B explanation is deferred to a later package, not a blocker |
| F2 | [#100](https://github.com/kipp-ing/ESPCars/issues/100), done: [#104](https://github.com/kipp-ing/ESPCars/pull/104) | Bench contract, ESPCars side: the per-board `kipp-bench-lock/1` lock in `script/hil/*`, `left` records, reflash before gates | S–M | Done; the esp_timing side is that session's first package |
| F4 | [#97](https://github.com/kipp-ing/ESPCars/issues/97), done: [#101](https://github.com/kipp-ing/ESPCars/pull/101) | Pin esphome exactly, pin the test dependencies, fix the `CONVENTIONS.md` claim | S | Done |
| F5 | [#99](https://github.com/kipp-ing/ESPCars/issues/99), done: [#153](https://github.com/kipp-ing/ESPCars/pull/153) | Tracking: HANDOVER §1, the 91 open ledger rows (grouped per component), P9 rows and the gap reports become GitHub issues with labels (`bench-pending`, `spec`, `arch`, `esp_timing`, …). Add a PR template that carries the DoD. HANDOVER keeps bench state only | S | Done: HANDOVER §1/§3, the M6 headroom note, ROADMAP and the bench-HMI todo became #70–#93 in the docs purge; the ledger rows, P9 rows and gap reports became #64, #70, #72, #92 and #109–#152; the PR template is `.github/pull_request_template.md`. HANDOVER is bench state only |
| F6 | [#98](https://github.com/kipp-ing/ESPCars/issues/98), done: [#103](https://github.com/kipp-ing/ESPCars/pull/103) | Review prompts: 12 upstream skills classified, 8 vendored at the pin, 5 local skills; `.agents/upstream.json` and `.agents/UPSTREAM.md`; blocking offline verify, report-only drift and mechanical update; AGENTS.md review rounds | S | Done; tooling + docs, mechanical |

### Phase 1: architecture

| ID | Issue | Package | Size | B |
|---|---|---|---|---|
| A1 | [#109](https://github.com/kipp-ing/ESPCars/issues/109), done: [#156](https://github.com/kipp-ing/ESPCars/pull/156) | `docs/ARCHITECTURE.md` covering 5 layers, context tags, dependency rules, the TX gate matrix and the priority table (gap-architecture §4) | S | |
| A2 | [#110](https://github.com/kipp-ing/ESPCars/issues/110), done: [#158](https://github.com/kipp-ing/ESPCars/pull/158) | A central task-priority header with `static_assert`s | S | |
| A3 | [#111](https://github.com/kipp-ing/ESPCars/issues/111), done: [#159](https://github.com/kipp-ing/ESPCars/pull/159) | Config-time errors for transmitting isotp/ccp/uds constructs on a `listen_only` port and SPI2/ADC1 clashes; runtime refusal of subscribe-after-setup | S–M | |
| A4 | [#112](https://github.com/kipp-ing/ESPCars/issues/112), done: [#163](https://github.com/kipp-ing/ESPCars/pull/163) | Health propagation: dependent components see a failed or bus-off port | S–M | marginal |
| A5 | [#113](https://github.com/kipp-ing/ESPCars/issues/113), done: [#165](https://github.com/kipp-ing/ESPCars/pull/165) | Switch semantics: the switch either gates every TX path, or it is renamed or documented to say exactly what it gates (D3) | M | B |

### Phase 2: specs and traceability

| ID | Issue | Package | Size |
|---|---|---|---|
| S1 | [#114](https://github.com/kipp-ing/ESPCars/issues/114), done: [#168](https://github.com/kipp-ing/ESPCars/pull/168) | can_gateway spec (TX/ISR first), requirement IDs, traceability table | M |
| S2 | [#115](https://github.com/kipp-ing/ESPCars/issues/115), done: [#172](https://github.com/kipp-ing/ESPCars/pull/172) | linbus spec, including `no_responses` and the LIN fault budget | S–M |
| S3 | [#116](https://github.com/kipp-ing/ESPCars/issues/116), done: [#179](https://github.com/kipp-ing/ESPCars/pull/179) | isotp + ccp specs | M |
| S4 | [#117](https://github.com/kipp-ing/ESPCars/issues/117), done: [#186](https://github.com/kipp-ing/ESPCars/pull/186) | Traceability for sd_logger (V4 and V9 have no tests citing them), uds, portal | S |

### Phase 3: measurement as a routine (ESPCars side only)

| ID | Issue | Package | Size | Needs from esp_timing |
|---|---|---|---|---|
| M1 | [#118](https://github.com/kipp-ing/ESPCars/issues/118) | Routine heap and stack numbers through esp_timing's untraced gauge, replacing the regex heap lines in `p9_measure.py` | S | REQ: untraced heap and stack gauge, trend and gate |
| M2 | [#119](https://github.com/kipp-ing/ESPCars/issues/119) | `script/hil/timing.py <board> <yaml> --component X --ladder`: one command, boards by MAC, takes the lock | M | REQ: `--board` resolution via ports.py |
| M3 | [#120](https://github.com/kipp-ing/ESPCars/issues/120) | First full timing and heap baseline on Cyan and Purple, recorded with the tool commit | S | |
| M4 | [#121](https://github.com/kipp-ing/ESPCars/issues/121) | TWAI RX ISR → forward latency | S | REQ: IRAM-safe callback endpoint hook |

The tool work behind these REQs, including the C5 port, the context-light build
and per-caller heap, belongs to the esp_timing session.

### Phase 4: robustness fixes (measured before and after)

| ID | Issue | Package | Size | B |
|---|---|---|---|---|
| R1 | [#64](https://github.com/kipp-ing/ESPCars/issues/64) | Heap-churn blockers: the per-frame vector in linbus, the ccp packet and DAQ vectors, the 7 heap rows of the 2026-11 review, and #64's original report | M | B |
| R2 | [#122](https://github.com/kipp-ing/ESPCars/issues/122) | Bounded waits: `portMAX_DELAY` in linbus (8), portal and sd_logger becomes a timeout plus a counter | S–M | B |
| R3 | [#123](https://github.com/kipp-ing/ESPCars/issues/123) | Re-arm after a VCC trip (logging stays off after one brown-out) | S | B |
| R4 | [#124](https://github.com/kipp-ing/ESPCars/issues/124) | No user automations inside another component's drain (isotp `on_message`, ccp, gateway decode) | M | B |
| R5 | [#125](https://github.com/kipp-ing/ESPCars/issues/125) | One shared ring core; the sd record and text rings move onto it | M | B |
| R6 | [#126](https://github.com/kipp-ing/ESPCars/issues/126) | Boot mount moves off the main loop | M | boot timing |

### Phase 5: quality gates (report-only until zero, then blocking)

| ID | Issue | Package | Size |
|---|---|---|---|
| Q1 | [#127](https://github.com/kipp-ing/ESPCars/issues/127) | Coverage: host C++ (llvm-cov) + pytest-cov, per PR | S–M |
| Q2 | [#128](https://github.com/kipp-ing/ESPCars/issues/128) | ThreadSanitizer build for all 23 host binaries (7 of them start threads) | S |
| Q3 | [#129](https://github.com/kipp-ing/ESPCars/issues/129) | Fuzz targets for the 8 parsers of bus, network and card input: blocking `fuzz-smoke` (host-tests, `script/check.sh`), libFuzzer job (report-only, blocking since [#211](https://github.com/kipp-ing/ESPCars/issues/211)), seeded mutation test for the Python card reader; see CONVENTIONS § Fuzzing | M |
| Q4 | [#130](https://github.com/kipp-ing/ESPCars/issues/130) | ci-custom parity at pinned ESPHome 2026.11.0 (36 → 39 applicable checks; omissions explained in `script/ci_custom.py`); the schema dumper in CI | S–M |
| Q5 | [#131](https://github.com/kipp-ing/ESPCars/issues/131) | A RAM/flash delta job per PR; more clang-tidy targets (variants, taponly). `open_drain_tx` dropped: the option does not exist in linbus; the gap report was wrong | S–M |
| Q6 | [#133](https://github.com/kipp-ing/ESPCars/issues/133)–[#139](https://github.com/kipp-ing/ESPCars/issues/139) | The open 2026-11 review rows, as one package per component | M each |

### Phase 6: hardware truth

| ID | Issue | Package | Size |
|---|---|---|---|
| H1 | [#132](https://github.com/kipp-ing/ESPCars/issues/132) | Remap P9 to Cyan/Yellow/Purple and run it for everything bench-pending. The sd_logger, uds and portal checks become automated exit-code gates | L |

### Later

- Split `sd_logger.cpp` (4414 lines) along its five contexts. L, B: [#151](https://github.com/kipp-ing/ESPCars/issues/151).
- Add a frame-port interface, so isotp, uds and ccp also run on stock `canbus:` (MCP2515).
  Do this after C1–C3. M–L, B: [#152](https://github.com/kipp-ing/ESPCars/issues/152).
- Done in [#247](https://github.com/kipp-ing/ESPCars/issues/247), bench pending. Schedule `cyclic_sends` between component loop passes on the main-loop task.
- Done: C2 and C3 (the C5 bus-off gate, then accepting the C5 by default), [#70](https://github.com/kipp-ing/ESPCars/issues/70).

## Suggested days (ESPCars session)

| Day | Morning | Afternoon |
|---|---|---|
| 1 | F1, F4, F6 | F2, F5, A1 draft |
| 2 | A1 review round, S1 | A2, A3, M1 (once the gauge REQ is answered) |
| 3 | S2, S3, M2 | M3 baseline; R1 |
| 4 | R2, R3, A4 | Q1, Q2 |
| 5 | R4, R5 (B) | Q3, Q4, Q5; H1 for everything bench-pending so far |

## Bench state at handover (2026-12-06)

- The esp_timing boards are plugged in and registered (`0c7f983` on #68).
- After a full power cycle and a reflash, Purple is healthy. `verify.py` passes ALL GREEN:
  8.3 laps/s, LIN 2.5 % / 3.2 % within budget, 0 unaccounted.
- 8.3 laps/s is below the old firmware's 10–12/s. Jan accepts it for now; explaining it comes later.

## Kickoff prompt (ESPCars session)

> Read `docs/PLAN-robustness.md`, then CLAUDE.md, AGENTS.md, `tests/hil/HIL.md`
> and the memory index. The decisions are made (§Decisions). Do not re-ask them.
> You are the orchestrator of the ESPCars session. A separate esp_timing session
> runs in parallel. Talk to it only through the request protocol, and never edit
> or develop esp_timing. Start Phase 0 with the role loop: one worktree per package
> under `.claude/worktrees/`, Codex as the engineer, review rounds A/B plus the
> verifier using the vendored skills (F6 first), and gates plus the bench lock before every
> merge. Report per package: spec IDs covered, gates, review verdicts, measurement delta.

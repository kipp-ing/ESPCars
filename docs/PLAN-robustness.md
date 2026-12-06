# Plan: robustness push, December 2026

**Goal:** over the next several days, bring ESPCars from "conventions fixed" to
"engineered": a written architecture, specs with traceability, measured timing
and heap, recorded reviews, and real gates. The sibling tool repo `esp_timing`
gets the same treatment, as far as ESPCars needs it for routine timing and heap
measurement. No small-fix work. Every package goes through the loop below.

Decided by Jan on 2026-12-06: run it strongly multi-agent, with explicit roles,
review rounds by Codex and Copilot, and frequent use of esp_timing for both
timing and heap.

The gap analyses this plan is built on are read-only reports from 2026-12-06:

- [`robustness/gap-architecture.md`](robustness/gap-architecture.md): the architecture is
  sound, with no cycles, pure cores and bounded rings. It lacks a written cross-component
  contract. Ten rules and ten refactorings are ranked in §4.
- [`robustness/gap-process.md`](robustness/gap-process.md): 15 ranked gaps covering
  hardware debt, unrecorded reviews, missing specs, no coverage, thin glue tests,
  heap churn, pins, releases and measurement.
- [`robustness/gap-esp-timing.md`](robustness/gap-esp-timing.md): what the tool can do
  today, its heap levels H0–H6, what blocks routine use (C5, bench collision, host pin,
  IRAM), and 12 ranked improvements.

Earlier quality work this builds on: [`PLAN-esphome-quality.md`](PLAN-esphome-quality.md)
(P0–P7 done) and [`REVIEW-esphome-2026-11.md`](REVIEW-esphome-2026-11.md)
(171 rows: 80 fixed, 91 open).

## Findings that shape the plan

1. **Hardware debt.** 111 commits since the P9 reference have not been checked on
   hardware. P9 is written for boards that have left the bench. Rig v2 is green for the
   first time on `codex/rig-v2` (#68), so the reference rig exists again from that point.
2. **No PR in this repo has ever had a recorded review.** The review process exists only as
   prose in `AGENTS.md`.
3. **No architecture document, and no owner for rules that span components.** Examples:
   task priorities, setup order, TX gating (the gateway switch gates forwarding only),
   failure propagation (none), and hardware ownership (unchecked).
4. **Coverage is not measured.** can_gateway, the safety-relevant TX/ISR component,
   has no spec in this repo.
5. **esp_timing's bench boards are rig v2 boards.** Its C6 is Cyan, its ESP32 is Purple,
   and it also uses an S3 (`DC:54:75:E1:B2:8C`). Its matrix reflashes them, and the
   two repos share no lock. Until that is fixed, every esp_timing run can break the
   ESPCars bench, and the reverse.
6. **esp_timing heap analysis exists (H0–H6) but targets crash forensics.** Routine
   numbers have to come from the untraced product image, because a traced image costs
   up to ~94 KB of heap and can lose CAN frames.

## Roles

Each role is a separate agent with a short brief. Keep each agent under about 150k
context, one package per run, and give it no anchoring conclusion. The orchestrator
holds the plan.

| Role | Played by | Owns | Must not |
|---|---|---|---|
| **Orchestrator** | main Claude session | plan, dispatch, merge order, gates, talking to Jan | implement packages itself |
| **Architect** | Claude agent | `docs/ARCHITECTURE.md`, layer and context rules, ADRs (`docs/adr/NNNN-*.md`), architecture check on every PR | write production code |
| **Spec owner** | Claude agent | specs per component with requirement IDs, acceptance criteria per package **before** the engineer starts, traceability table (req → test) | judge code by the PR's own claims |
| **Engineer** | Codex (`codex exec -s workspace-write`, worktree per package) | implementation and tests against the spec, one package per PR | widen any TX default, edit esphome core, add real vehicle data |
| **Test engineer** | Codex or Claude agent | glue tests, fault injection, fuzz targets, TSan build, never-compiled config shapes | weaken an existing assertion |
| **Reviewer A** | Codex, read-only, with upstream esphome's `code-review` + `silent-failure-review` skills | findings with severity, `file:line` | fix what it reviews |
| **Reviewer B** | GitHub Copilot code review on the PR (ESPCars only) | second, independent opinion | (Copilot is not available on git.kipp.ing; esp_timing PRs get Reviewer A + C) |
| **Reviewer C, verifier** | fresh Claude agent per round, given the diff and the spec, never the PR body | confirms or refutes each A/B finding against the code; adds what both missed | see earlier verdicts before forming its own |
| **Code-quality owner** | Claude agent → Codex | CI and tooling: pins, coverage, ci-custom parity, RAM/flash delta, clang-tidy targets, TSan job | turn on a blocking check before it reaches zero findings |
| **Measurement owner** | Claude agent | esp_timing runs: timing ladder + heap/stack gauge before and after every hot-path package, `compare` verdicts | supply the laps/s gate from a traced image |
| **Bench lead** | orchestrator, on the bench | `selftest.py`, `verify.py`, scope, bench lock, the bench-pending queue | infer a wiring fault from symptoms |

## The loop, per work package

```
 1 Spec owner      acceptance criteria + req IDs  ─┐ behavior change? → Jan approves
 2 Measurement     baseline (timing + heap) if the package touches a hot path
 3 Engineer        implement + tests in .claude/worktrees/<branch>
 4 Gates           script/check.sh, make -C tests/host, compile matrix, tidy target n/n
 5 Review round    A (Codex) + B (Copilot) in parallel → C verifies → engineer fixes
                   repeat until zero confirmed blockers; at most 3 rounds, then escalate to Jan
 6 Measurement     after: compare vs baseline (regression = finding, back to 3)
 7 Bench           verify.py exit 0 for any component-behavior change (else [bench-pending])
 8 Merge           orchestrator; ledger rows closed in the same PR; review verdicts posted on the PR
```

Definition of done for a package: the acceptance criteria are covered by tests
named in the traceability table, all gates are green, there are zero confirmed
blockers, the measurement shows no regression, and the review is recorded on the
PR. A package without its tests is not done.

## Work packages, in order

Sizes: S is under half a day of agent work, M is about a day, L is several days.
**B** means bench-gated (changes wire timing or a hot path).

### Phase 0: foundation (first day)

| ID | Package | Repo | Size | Notes |
|---|---|---|---|---|
| F1 | Land #67 (C1) and #68 (rig v2), record the rig v2 baseline in HIL.md and CLAUDE.md | ESPCars | S | first clear up the open laps/s A/B: 10–12/s old, 7–9/s new. Use esp_timing; this is the first measurement case |
| F2 | **Bench ownership contract**: one lock shared by `script/hil/*` and `esp_timing/core/bench_lock.py`; esp_timing resolves boards by ESPCars `ports.py` names; the ESPCars image is restored after a run | both | M | needs Jan's ownership decision (Q1) |
| F3 | esp_timing green baseline: fix the 1 failing test (vendored `can_gateway` drifted from ESPCars), review the 205 skips, `testpaths`, a fast tier (< 2 min) for agents | esp_timing | S | agents must be able to tell their own breakage from old breakage |
| F4 | Pin esphome exactly, pin test dependencies, fix the `CONVENTIONS.md` claim | ESPCars | S | |
| F5 | One tracking queue: HANDOVER §1 + review ledger + P9 ledger + issues → GitHub issues with labels (`bench-pending`, `spec`, `arch`, …); a PR template carrying the DoD | ESPCars | S | process owner = orchestrator |

### Phase 1: architecture

| ID | Package | Size | B |
|---|---|---|---|
| A1 | `docs/ARCHITECTURE.md`: 5 layers, context tags, dependency rules, TX gate matrix, priority table (gap-architecture §4) | S | |
| A2 | Central task-priority header with `static_assert`s | S | |
| A3 | Config-time checks: isotp/ccp/uds on a `listen_only` port, SPI2/ADC1 clashes, subscribe-after-setup refused | S–M | |
| A4 | Health propagation: dependents see a failed or bus-off port | S–M | marginal |
| A5 | TX gate matrix enforced at the send choke point (the switch gates every TX path, or the docs say exactly what it gates) | M | B |

### Phase 2: specs and traceability

| ID | Package | Size |
|---|---|---|
| S1 | can_gateway spec (TX/ISR first), requirement IDs, traceability table | M |
| S2 | linbus spec, including the new `no_responses` and the LIN fault budget | S–M |
| S3 | isotp + ccp specs | M |
| S4 | Traceability tables for sd_logger (V4/V9 uncited), uds, portal | S |

### Phase 3: measurement as a routine

| ID | Package | Repo | Size |
|---|---|---|---|
| M1 | Untraced heap + stack gauge (HM1) and heap trend/gate (HM2) via `--app-metrics`; replace the regex heap lines in `p9_measure.py` | both | S–M |
| M2 | `script/hil/timing.py <board> <yaml> --component X --ladder`: one command, ports by MAC, untraced → aggregate → lean | ESPCars (+ small CLI flag) | M |
| M3 | Per-task stack high-water report (the linbus 4096 B task first) | esp_timing | S |
| M4 | Context-light build for high-IRQ CAN images | esp_timing | M |
| M5 | IRAM-safe callback endpoint hook: TWAI RX ISR → forward latency | esp_timing (+1 macro per callback) | M–L |
| M6 | Per-caller heap aggregate (HM3) + cost runs M1/M2/M4/M12 on Cyan under load | esp_timing | M |
| M7 | ESP32-C5 port (refusal-safe lookup first, untraced HM1 on C5 next) | esp_timing | L |

### Phase 4: robustness fixes (measured before/after)

| ID | Package | Size | B |
|---|---|---|---|
| R1 | Heap-churn blockers: the per-frame vector in linbus, ccp packet/DAQ vectors, the 7 ledger rows + #64 | M | B |
| R2 | Bounded waits: `portMAX_DELAY` in linbus (8), portal, sd_logger → timeout + counter | S–M | B |
| R3 | VCC trip re-arm (logging stays off after one brown-out) | S | B |
| R4 | No user automations inside another component's drain (isotp `on_message`, ccp, gateway decode) | M | B |
| R5 | One shared ring core; move the sd record/text rings onto it | M | B |
| R6 | Boot mount off the main loop | M | boot timing |

### Phase 5: quality gates (report-only until zero, then blocking)

| ID | Package | Size |
|---|---|---|
| Q1 | Coverage: host C++ (llvm-cov) + pytest-cov, published per PR | S–M |
| Q2 | ThreadSanitizer build for the 10 threaded host binaries | S |
| Q3 | Fuzz targets for the 8 parsers of bus/network input | M |
| Q4 | ci-custom parity (36 → 48 checks), the schema dumper in CI | S–M |
| Q5 | RAM/flash delta job per PR; more clang-tidy targets (variants, taponly) | S–M |
| Q6 | The 91 open ledger rows, by component, as one package per component | M each |

### Phase 6: hardware truth

| ID | Package | Size |
|---|---|---|
| H1 | Remap P9 to Cyan/Yellow/Purple and run it for every bench-pending change; automate the sd_logger/uds/portal checks into exit-code gates | L |

### Later (after the above)

- Split `sd_logger.cpp` (4414 lines) along its five contexts: L, B.
- A frame-port interface, so that isotp/uds/ccp can run on stock `canbus:` (MCP2515). Start after C1–C3 land: M–L, B.
- Move `cyclic_sends` off the main loop: M, B, needs a TX-safety review.
- C2/C3 (C5 bus-off gate, remove the C5 rejection): already planned in HANDOVER §1.11.

## Suggested days

| Day | Morning | Afternoon |
|---|---|---|
| 1 | F1 (incl. laps/s A/B with esp_timing), F3, F4 | F2 (after Q1 decided), F5, A1 draft |
| 2 | A1 review round, S1 | A2, A3, M1 |
| 3 | S2, S3, M2 | first full timing+heap baseline on Cyan + Purple; R1 |
| 4 | R2, R3, A4 | Q1, Q2 |
| 5 | R4, R5 (B) | Q3, Q4, Q5; H1 for everything bench-pending so far |

Run at most four Codex jobs at once: a fifth hits the usage limit. A cut-off job resumes
with `codex exec resume <id>`.

## Decisions needed from Jan before dispatch

1. **Bench ownership.** Cyan, Purple (and the S3) are both rig v2 and esp_timing's bench.
   One lock, plus a rule for who restores which image? Or a dedicated esp_timing board?
2. **Copilot.** Is Copilot code review enabled for `kipp-ing/ESPCars`? So far no PR has
   any review at all. For esp_timing on git.kipp.ing, is Codex + Claude review enough?
3. **TX-safe defaults.** `listen_only: false` and LIN `mode: commander` are the defaults
   today. Should they change (breaking, with deprecation), or only be documented in the
   TX gate matrix?
4. **Tracking.** Move all open work into GitHub issues (F5), or keep HANDOVER as the
   queue?
5. **Scope of esp_timing work.** Only what ESPCars needs (F2, F3, M1–M7), or also its own
   backlog (29 open openspec changes, 60 ledger todos)?
6. **Bench-gated refactorings** R4/R5/A5: allowed in this push, or after H1?

## Kickoff prompt for the new session

> Read `docs/PLAN-robustness.md` and the three reports in `docs/robustness/`. Then read
> CLAUDE.md, AGENTS.md, `tests/hil/HIL.md` and the memory index. Settle the open
> decisions with Jan first (sketch them if they are geometric, ask in chat, no
> agents before the answers). Then run Phase 0 with the role loop: one worktree per
> package under `.claude/worktrees/`, Codex as the engineer, review rounds A/B/C,
> and gates before every merge. Report per package: spec IDs covered, gates, review
> verdicts, measurement delta.

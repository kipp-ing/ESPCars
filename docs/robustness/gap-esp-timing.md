# esp_timing gap analysis for routine ESPCars timing + heap measurement

Read-only audit, 2026-12-06. Repo `$ESP_TIMING_DIR` at `d11aa06a` (main == origin/main,
remote `git.kipp.ing/jan/esp_timing`). Nothing was edited, committed, flashed or touched on hardware.
The only process run: the host test suite (`pytest tests -p no:cacheprovider`) and `openspec validate --all`.

## 0. Repo at a glance

| Fact | Value | Evidence |
|---|---|---|
| History | 3,380 commits, 2026-11-03 .. 2026-12-03 (340 since 11-30); idle since 12-03 | `git log` |
| Product code | ~25.8 k lines Py/C++ in `esp_timing/` (layers build/core/decode/analyse/cli), `components/` (runtime_trace, trace_v1, trace_isr, loop_metrics, ...), `scripts/` | `wc -l` |
| Biggest units | `heap_analysis.py` 2,287; `core/trace_v1.py` 1,748; `build/semantic_build.py` 1,416; `cli/commands.py` 1,074; `trace_heap_idf.cpp` 763 | `wc -l` |
| Tests | 224 `tests/test_*.py`, **6,068 collected**; result of a full run: see §4 | `pytest --collect-only` |
| Specs | 18 capabilities in `openspec/specs/` (143 requirements, 220 scenarios); 29 open changes, only 4 archived | `openspec/` |
| Ledger | `docs/ledger.md` 1,746 lines, D-001..D-109, **60 open todo rows** | `docs/ledger.md#open-todos` |
| Disk | `firmware/` 690 MB, `evidence/` 863 MB (gitignored bulk + 20 kept reports), `.work/` (IDF, esphome checkout) several GB | `du` |
| Branches | 133 local (121 merged into main, 12 unmerged), 3 extra worktrees (`esphome-11b`, `heap-faults2`, `heap-study-tests`) | `git branch`, `git worktree list` |
| CI | none (no `.github/`, no server CI); only a pre-commit hook (`.githooks/pre-commit`: evidence policy + swap sentinel) | |
| Status page | `review.md` is a German status snapshot from **2026-11-15** (W0..W9 plan), stale; it still lists the D-102 T test breakage | `review.md` |

## 1. What the tool can do today

**Targets.** ESP32-S3 (dual core, USB-Serial/JTAG), ESP32-C6 (single core RISC-V, USJ), classic ESP32 (UART0 via
CP2102 at 921,600 baud). Profiles are data: `openspec/changes/port-single-core/data/target-profiles-v1.json`.
C2/C3/C5/H2 have `"support": "profile_only"` entries (C5: `unverified: CLIC mask path, systimer_ticks_per_us`).
Pinned backend: ESPHome 2026.11.1 (`3f5bf1bb`), IDF 5.5.6, from an editable checkout `.work/esphome-2026.11.1`
(`openspec/changes/specify-tracing-system/data/build-adapter-v1.json#backend`, D-104).

**What it measures.**

- *Function timing*: build-time instrumentation (own GCC front end / semantic instrumenter, "provider") of selected
  `sources`/`functions` (qualified names, wildcards, `origins`, `contexts`, `cpus`); ENTRY/EXIT words in a RAM ring
  (`ring_words` 8..16384, default 8192 continuous / 16384 windowed), streamed by a reader task. Report: calls,
  durations, self time, loop share, slow iterations, preemption-free time (`docs/runtime-trace.md`, `docs/timing-diagnosis.md`).
- *Context (always on, D-079/D-087)*: task switches, wakes, ISR enter/exit per CPU, ISR→task latency,
  `interrupt_holdoff` from late ticks, ISRs per loop pass, shared-interrupt source names (`ESP_TIMING_INTR` lines).
- *Aggregate/lean modes*: on-device counters (`trace_aggregate.h`, IRAM) instead of per-event streams
  (`profile --aggregate --lean`), untraced product A/B (`product-ab`), observer cost (`observer-cost`).
- *Loop/task metrics*: `loop_metrics` component: Application active-pass count/max/p50/p99, longest gap; optional
  task runtime snapshot (`--task-runtime`, needs SDK runtime stats); schedule diagnostics (esp_timer/FreeRTOS timer
  lateness, callback PC). Firmware `k=v` lines via `--app-metrics PREFIX` into `app-metrics.json`.
- *Signals*: named variables (`docs/signal-tracing.md`).
- *Triggered / post-mortem capture*: trigger windows, retained `.noinit` ring read at next boot, crash join with
  ESPHome's `CRASH DETECTED` lines (`docs/howto-glitch-hunt.md`).
- *Heap*: H0–H6 (see §2). *Stack*: only the reader task's own HWM (`runtime_trace.cpp:649`); **no per-task stack
  high-water-mark report**.
- *Not traceable*: functions returning structs by value, ctors/dtors, templates, generic lambdas, variadic, asm;
  **ISR functions other than level-1 GPTimer callbacks** (RMT/TWAI/IRAM/cache-off callbacks are only seen as
  contexts) — `docs/runtime-trace.md:160`, `docs/driver-measurement.md:74-79`.

**Outputs** (README "Outputs"): `capture.json`, `serial.bin(.gz)`, `generated/`, `app-lines.txt`,
`app-metrics.json`, `boot-N/report/summary.md` (start here), `timing-report.md/.json` (schema
`esp-timing/timing-report` 3), `timeline.json` (Perfetto), `export/*.csv`, `receiver.json`, `events.jsonl`
(opt-in in lean/aggregate), `heap.md/heap.json/heap-arm.json`, `profile.md`, `observer-cost.md`, agent report →
`report.html` (`html`). CLI (`scripts/esp_timing.py`): `capture receive report timeline export compare profile
html window observer-cost product-ab heap`. Exit codes 0/1/2/3 (+4 regression, 5 not comparable for `compare`).

**End to end.** (a) Manual: `sh scripts/esphome.sh compile Y.yaml` (patched entry `esp_timing/build/esphome_entry.py`,
bench lock check) → `upload --device` → `esp_timing.py capture DIR --generated <build>/trace_generated --seconds N`
(resets board, records, receives, reports) → `heap DIR` / `compare A B`. The user YAML must hold a
`runtime_trace:` block plus session-control lambdas (start/start_reader/stop/drain).
(b) One command: `esp_timing.py profile Y.yaml --component C [--aggregate --lean|--untraced] --esphome 'sh scripts/esphome.sh' --usb-serial S --seconds N --out DIR`
writes an overlay (user YAML untouched), auto-excludes ISR/IRAM callbacks by source scan, builds, flashes, captures
(`docs/howto-component-profile.md`).

**Run time.** First C6 compile with selected functions 6–7 min (front end ~5 min, ~4 GB clone, ~6 GB peak; README).
Later compiles: a normal ESPHome incremental build (minutes; a header change rebuilds every unit, D-047 F5).
Capture: 5–30 s per angle; the measurement ladder needs 4 images (untraced, aggregate, lean, deep), so one
component profile ≈ 4 builds + 4 flashes ≈ 15–30 min. Matrix runs gate on a host preflight of ~20–24 min each
(D-091, D-104 stage 3: "~8 h over 25 invocations"); the test manager (`bench/test_manager.py`) still selects
almost the whole suite on any code change (D-091 T b).

## 2. Heap analysis

**It exists, and it is large** — `openspec/changes/add-heap-diagnostics/` (tasks 9/14 ticked, not archived into
`openspec/specs/`), design D-103, critic D-105, rig/field follow-up D-106. One YAML key
`runtime_trace.heap.level: H0..H6` (`data/heap-levels-v1.json`), records as trace type 7 `extended/heap` in the same
ring (`data/heap-format-v1.json`), host `esp_timing.py heap DIR` (`esp_timing/analyse/heap_analysis.py`, 2,287 lines),
`build/heap_build.py`, `components/trace_v1/trace_heap_idf.cpp` + `trace_heap_watch_idf.cpp`, skill playbook
`.claude/skills/esp-timing/playbooks/heap.md`.

| Question | Status | Where |
|---|---|---|
| Heap snapshots / trend (free, min_free, largest block per caps class) | **Yes, H1**: `gauge` records from the reader task, largest-block walk every 1,000 ms, `gauge_trends()` | `heap_analysis.py:40-72`, task 1.2 [x] |
| Fragmentation | **Yes, H1**: `1 - largest/free` per caps class (last sample only, not a series metric) | `heap_analysis.py:69-70` |
| OOM (size, caps, task, traced function) | Yes, H1 failed-alloc callback | task 1.2 [x] |
| Per-function allocations / leak per caller | **H2**: wraps of the five `heap_caps_*_base` symbols, alloc/free/realloc records, host replay, owner + freer per block, `leak` finding with growth | task 2.2 [x], **2.1 [ ] (target cost M1/M2/M4/M6/M12 not done)** |
| Leak over time | H1 trend (indirect) + H2 replay `leaks()` (`heap_analysis.py:645`) | |
| Corruption (overflow, UAF, double free) | H3 canaries + `.noinit` owner table, H4 integrity window, H5 watchpoints armed from `heap-arm.json`, H6 comprehensive poisoning | 3.1/3.2/3.3 [ ], 4.1/5.1/5.2/6.1 [x] |
| Field delivery without USB | spec only | `openspec/changes/add-rig-and-field-targets/` 0/13 |

Verification state: fixtures `firmware/heap_faults` on S3/C6/ESP32; D-105 a+b 24/24 healthy-control target PASS
(2026-11-30), analyzer false positives fixed (`70282460`, 0/118). Costs: of M1–M12 only M10, M11 measured; M1, M3,
M5–M8 partial; **M2 (op rate under real load), M4 (flash/IRAM/DRAM per level), M9, M12 (observer cost per level) not
measured** (`data/heap-costs-v1.json`). Critic D-105: "partly fulfils its purpose" — never run on a real device
(R1), fixtures are friendly (~76 live blocks, 1.7 s ring history), no churn-heavy control, no real fragmentation.

**Fit for "routine ESPCars heap"**: the design targets *crash/corruption forensics*. Routine questions
(steady-state headroom per phase, slow leak over minutes/hours, fragmentation trend under CAN/LIN load, who holds
the bytes, per-task stack margin) are only partly served:

1. Every heap level needs a traced `runtime_trace` image with a USB reader. That image costs RAM itself
   (ring 32–64 KiB; C6 customer study −94 KB free heap, reader 2.6 % CPU, **lost CAN frames the untraced build kept**,
   `docs/runtime-trace.md` "Costs"). A heap gauge measured inside such an image is not the product's heap.
2. H2 streams one record per alloc/free; under ESPCars load (ISO-TP, sd_logger, API) M2 is unknown and the ring
   history was 1.7 s on the friendly fixture — a 10-minute leak run would overflow or drop.
3. No `compare`-style gate for heap numbers; no series metric (slope, p-min, fragmentation over time).
4. ESPCars already measures heap ad hoc: `tests/hil/heap_loop_probe.yaml` and `p9_setup.yaml` log
   `free/largest/min` lines, parsed by regex in `script/hil/p9_measure.py:23`.

**Smallest sound design (fits the existing architecture, reuses `--app-metrics`, aggregate tables, `compare`):**

- **HM1 – untraced heap gauge (S/M).** A tiny component (or a `loop_metrics` option) that needs no
  `runtime_trace`: every N ms (default 1 s) and at named phases (`after_setup`, `steady`, user action), print one
  `k=v` line per caps class: `heap_caps_get_info()` → free, min_free, largest, alloc/free block counts; plus
  `uxTaskGetSystemState` stack HWM per task (bounded table). The existing `--app-metrics PREFIX` path ingests it
  (`app-metrics.json`). Reuse H1's field names from `heap-levels-v1.json` so `heap_analysis.gauge_trends()` can read
  both. Cost: one `heap_caps_get_info` walk per sample — that is M3, already measured as O(blocks) with IRQs masked,
  so the period must stay ≥ 1 s and the walk cost must be reported (it is exactly the H1 largest-block walk).
- **HM2 – host heap trend + gate (S).** `esp_timing.py heap DIR` (or `profile.md`) gains a trend table per phase:
  min, final, least-squares slope of `free` over the steady window with a confidence bound, fragmentation series,
  per-task stack margin; and `compare` gains `heap.*` policy paths (e.g. `heap.steady.min_free` may not drop >5 %,
  slope must be within noise). That turns ESPCars' regex scripts into a routine gate.
- **HM3 – per-caller allocation aggregate (M).** Instead of H2's per-op stream, an H2-aggregate mode: the existing
  five wraps update an on-device table keyed by caller PC (alloc count, bytes, live count, live bytes, peak live),
  exported once after the window like `trace_aggregate.h` does for functions. Host symbolizes (already does for H2).
  Bounded RAM (e.g. 128 rows, overflow counted), no ring pressure, works for 10-min leak hunts. Needs M1/M4/M12 under
  load before it is called routine.
- Keep H3–H6 for crash hunts; they are not needed for routine runs.

## 3. Gaps blocking frequent use on the ESPCars bench

**3.1 ESP32-C5 (Yellow) — not supported.** `target-profiles-v1.json` "ESP32-C5": `support: profile_only`,
`systimer_ticks_per_us: null`, timebase `esp_timer` only, unverified CLIC mask path. No C5 symbol in `components/`
(only `CONFIG_IDF_TARGET_ESP32C6` once), the context build parses `riscv/vectors_intc.S`
(`esp_timing/build/context_build.py:110`) — the C5 uses CLIC vectors, so the ISR line table, the active-path mask
and the C6-built front end acceptance (`acceptance-contract-c6-*`) all need a C5 port + matrix (Q0/Q3/cost runs, per
`port-single-core-v1.json:334`). Note `support` is not enforced in code (`target_profile.lookup()` only refuses
`riscv_smp`), so a C5 build may get further than it should before failing — a refusal is needed first.
ESPCars-side C5 CAN itself is still gated (`HANDOVER.md` §1.10/1.11, C1–C3).

**3.2 Bench ownership collides with ESPCars rig v2.** esp_timing's three bench boards are exactly ESPCars rig v2
boards: C6 `A0:F2:62:45:E0:C0` (43 matrix entries) = **Mr. Cyan**, S3 `DC:54:75:E1:B2:8C` (47) = **Mr. White**,
ESP32 `94:b9:7e:e4:80:c0` (35) = **Mr. Purple** (`firmware/matrix-*.json` vs `ESPCars/docs/HANDOVER.md` §1.11).
The esp_timing matrix reflashes them with its own images. `add-rig-and-field-targets` still names the old rig
(Orange/Green, `data/rig-targets-v1.json`), and its rule "one port owner per run, known image before/after" is
specified but not built (0/13). A shared lock/handover between `ESPCars/script/hil/*` and `esp_timing/core/bench_lock.py`
does not exist.

**3.3 Host restrictions.** S3 and classic ESP32 images with selected functions build only on the accepted host:
Apple Silicon, **Xcode 27.2 (27B52), macOS 27.2, Homebrew GMP 6.3.0, hash-checked**; "no workaround yet"
(README "Accepted host"). C6: warns, builds the front end, refuses if it differs. Linux is in the uv lock but not an
accepted build host. So no CI runner and no second dev machine can build traced images; an Xcode update silently
blocks S3/ESP32 tracing. Untraced images and offline analysis work anywhere. Also: `build_identity` differs between
two checkouts of the same commit (D-107 F, cause unknown).

**3.4 IRAM/ISR functions not traceable.** Only level-1 GPTimer callbacks. ESPCars' key metric
(`GatewayPort::handle_rx_isr` / `on_rx_done_cb`, `IRAM_ATTR`, forward via `twai_node_transmit` in the ISR) is
therefore not measurable; ESPCars P9 records it as missing (`script/hil/p9_measure.py:26`,
`tests/hil/P9-RUNBOOK.md` "esp_timing feasibility audit"). The tool documents the fix: an explicitly IRAM-safe,
bounded count/cycle-sum endpoint hook per chosen callback, RAM/ROM closure verified, calibrated on target
(`docs/driver-measurement.md:74-79`). The IRAM-resident aggregate primitives exist (`trace_aggregate.h`,
`trace_aggregate_function` IRAM in `trace_context_idf.cpp:38`), so this is an extension, not a new recorder.
`lower-isr-hooks` (6/7) is only an include-cycle refactor, not this feature.

**3.5 Overhead.** Per traced call ≈6 µs (S3) / 5.7 µs (C6); reader 0.66/1.18 µs per word; interrupt response up to
+19.5/+18.1 µs while the reader drains; RAM −77..−94 KB free heap; the USB sink ISR alone 3.6–5 % of the loop CPU on
S3 (`docs/runtime-trace.md` "Costs" and "Recorded context"). Context tracing is mandatory in every traced image, so
on a C6 at ≈20k CAN IRQ/s the context stream dominates (D-100/D-101: recorder 1.4–4.2 pp, schedule 2.1–6.2 pp).
ESPCars rule: "traced images never supply the laps/s gate". A context-off or ISR-aggregate-only build option is in
`measure-driver-efficiently` 2a.1 (open). D-099 T (observer folding, untraced profile) partly done via
`observer-cost`/`--untraced`.

**3.6 Integration friction with ESPCars (manual steps today, one traced run):**
1. Export `ESP_TIMING_DIR`, use esp_timing's venv and `scripts/esphome.sh` (pinned 2026.11.1; ESPCars venv runs
   2026.11.0) — two ESPHome installs, two build dirs.
2. Pick the board by hand: for USB-Serial/JTAG chips (C6/S3/C5) the USB serial string is the MAC, so
   `--usb-serial A0:F2:62:45:E0:C0` works; Purple (CP2102) needs the port path from ESPCars `ports.py` plus
   `--port DEV --baud 921600`. Neither tool knows the other's board names.
3. Hold ESPCars' own serial owners off the port (no shared lock; `verify.py` and capture must not overlap).
4. Write or let `profile` write the `runtime_trace` overlay; pick functions with fully qualified names that change
   across ESPCars refactors (P9 table: `master_send` → `commander_send`), so `compare` sees different function sets.
5. Keep `trace_generated/` sidecars outside git per build (ESPCars no-private-data rule; the sidecars live in the
   shared build dir — ESPCars memory "shared node name = shared build dir").
6. Run ≥3 boots per side, `compare` pairwise, and separately the untraced laps/s gate.
7. Restore the ESPCars image afterwards (no handback tooling).
ESPCars integration status: P9 harness (`script/hil/p9_*.py`, 1,930 lines) exposes **no** esp_timing option on
purpose ("No trace wrapper YAML / p9_build --esp-timing-dir option ... is exposed"). esp_timing vendors an ESPCars
`can_gateway` copy pinned to ESPCars `fffea06` (`firmware/c6/d101_components/espcars-port/`, `docs/d101-port-handoff.md`,
target-unverified) — a drift risk; ESPCars `can_gateway` has moved since (e.g. `379210c` review batch 2).

**3.7 CI.** None in either direction for esp_timing. Full host suite ~20–25 min (D-091; earlier 78 min before a
decoder fix). The test manager's selection is too coarse to make preflights cheap (D-091 T b: 808 files opened at
import map to all test files).

## 4. Engineering quality

**Tests.** 6,068 tests in 224 files (`tests/`), process rule "spec owner, programmer, tester are different agents;
proof is a test" (AGENTS.md, D-109). Full host run on 2026-12-06 (19 min): **5,862 passed, 205 skipped, 1 failed**. The one failure: esp_timing's vendored
copy of ESPCars `can_gateway` no longer matches ESPCars' `__init__.py` (drift, see improvement 12).
The "10 host tests fail (+7 errors)" that README/`review.md` still report (D-102 T) are gone; collecting from the repo root fails on `examples/rmt_reference/host_test.py` (stale header assertion),
there is no `testpaths` in `pyproject.toml`. Target ("done = integration test on real target") is respected in
the ledger but many rows are explicitly *unverified on target* (D-107 W0–W4, D-107 F, D-109).

**Spec traceability.** Good intent, uneven state: 18 specs, every capability has data files linked from specs
(code/data separation). But 29 changes are open and only 4 archived; at least 10 changes have all tasks ticked
and were never moved into `openspec/specs/` (e.g. `specify-toolchain` 18/18, `specify-tracing-system` 19/19,
`port-single-core` 10/10, `enforce-architecture-layers` 5/5, `register-data-paths`, `probe-real-load-rate`,
`implement-lockfree-reject`, `improve-usb-output`, `specify-component-profile`, `specify-trace-output`) — this breaks
the AGENTS.md rule "only specs/ says what is true now". **Heap-diagnostics is not in `openspec/specs/` at all.**
`openspec validate --all`: 40 passed, **7 failed** (e.g. `add-test-manager`, `harden-bench-workflow`: no deltas;
`measure-driver-efficiently`, `package-scripts`: requirements without scenarios), plus many ">500 chars" warnings.

**Open tasks (unchecked boxes per change):** measure-driver-efficiently 12, add-rig-and-field-targets 13,
reduce-trace-overhead 5, optimize-active-path 6, specify-context-tracing 5, add-heap-diagnostics 5,
generate-driver-wraps 3, package-scripts 3, build-c6-frontend-reproducibly 3, add-test-manager 3, prove-by-test 3,
accept-provider-at-any-path 2, harden-bench-workflow 2, port-classic-esp32 2, specify-agent-report 2, and 1 each in
lower-isr-hooks, specify-trace-window, specify-triggered-capture. Ledger: 60 open todo rows.

**Known defects (ledger/review):**
- D-109 a: `trace_context.py` `tracer_feedback` AttributeError when an ISR context name is `None`.
- D-109 b: `esphome_entry.py` imports `function_instrument`/`idf_instrument` that no spec covers.
- D-104: matrix runner rewrites `capture.json budget.bytes` of already published runs.
- D-085 O / D-104: `c6-reopen` FAILs and wedges the C6 until replug; C6 `rtc_wdt` FAIL (no boot after RWDT).
- D-098 F: hold-off detection misses masked sections < 1 tick (phase aliasing).
- D-107 F: `build_identity` differs between two checkouts of one commit.
- D-093 I: every new PASS raw breaks two inventory tests until a JSON is hand-updated.
- D-089 O: 15 timing-only damages accepted open in negative controls.
- D-083 C2: compare-policy rev 7 (S3 p50 floor) not built.
- D-062 T9: `p2_diag` refused (`USE_RUNTIME_STATS`) unexplained.
- D-086 E: classic ESP32 UART sink fixture baseline dominates the envelope.
- `review.md` itself is stale (2026-11-15).

**Process cost.** Very high rigour per change (separate spec owner/programmer/tester agents, target matrix
re-baselines of ~280 cells, ledger entries with evidence). Good for trust, but it means a small feature (e.g. a C5
profile) needs spec + data + code + tests + S3/C6/ESP32 matrix runs before it counts as done.

## 5. Ranked improvements for "measure ESPCars timing + heap routinely"

| # | Improvement | Repo | Size | Why first |
|---|---|---|---|---|
| 1 | **Bench ownership contract**: one lock/handover shared by ESPCars `script/hil/*` and `esp_timing/core/bench_lock.py`; esp_timing resolves boards by ESPCars `ports.py` name/MAC (`--board cyan`); restore the ESPCars image after a run; update `add-rig-and-field-targets` data from Orange/Green to Cyan/Yellow/Purple/White | both | M | All three esp_timing bench boards *are* rig v2 boards; without this every run risks breaking the other repo's bench state |
| 2 | **Untraced heap + stack gauge (HM1) and heap trend/gate (HM2)**, fed through `--app-metrics`; replace ESPCars' regex heap lines (`heap_loop_probe.yaml`, `p9_measure.py`) with it | both | S–M | Routine heap numbers must come from the product image, not a traced one (−94 KB, CAN loss); cheapest real value |
| 3 | **`espcars` profile wrapper**: one command in ESPCars (`script/hil/timing.py <board> <yaml> --component can_gateway --ladder`) that sets `ESP_TIMING_DIR`, picks the port by MAC, runs untraced → aggregate → lean, keeps sidecars outside git, writes a run index; plus a stable function-alias map (old→new names) so `compare` survives renames | ESPCars (+small esp_timing CLI flag) | M | Today 7 manual steps per run (§3.6) |
| 4 | **IRAM-safe callback endpoint hook** (bounded count/cycle-sum and optional ring mark, explicit macro, RAM/ROM closure check, target calibration) for TWAI RX ISR → forward | esp_timing (+one macro line per ESPCars callback, compiled out by default) | M–L | The one ESPCars metric that is "not feasible" today (P9 runbook) |
| 5 | **Context-light build** (ISR aggregate only, no per-event context stream) for high-IRQ CAN images | esp_timing | M | C6 at ≈20k IRQ/s: the observer is the load; `measure-driver-efficiently` 2a.1 open |
| 6 | **ESP32-C5 port** (profile → refusal-safe lookup, CLIC vector parsing, systimer ticks, front end acceptance on riscv, Q0/Q3/cost runs) | esp_timing | L | Yellow is a bench board; start with untraced HM1 + `--untraced` profile on C5, which needs no instrumenter |
| 7 | **Per-caller heap aggregate (HM3)** + measure M1/M2/M4/M12 on Cyan under CAN load | esp_timing | M | "Who holds the bytes" without per-op ring pressure |
| 8 | **Test hygiene**: fix D-102 T (committed mini-fixtures or explicit skips), `testpaths = ["tests"]`, D-109 a, D-093 I inventory derivation; a fast tier (< 2 min) for agents | esp_timing | S | Green baseline before multi-agent work; agents otherwise can't tell their breakage from old breakage |
| 9 | **Spec closure sweep**: archive the ≥10 fully ticked changes into `openspec/specs/`, fix 7 validation failures, add `heap-diagnostics` to specs; refresh `review.md` | esp_timing | S–M | Agents read specs as truth; today truth is spread over 29 changes |
| 10 | **CI for host tier** (git.kipp.ing runner or local cron): host suite + `openspec validate` on Linux/arm64 (offline analysis works on any host) | esp_timing | S–M | Catch regressions without the bench |
| 11 | **Host restriction relief**: document/automate an Xcode-independent front-end build (e.g. pinned container/Linux build of the S3/ESP32 front end) | esp_timing | L | Unblocks CI builds and survives the next Xcode update |
| 12 | Vendored ESPCars `can_gateway` copy (`fffea06`): replace with a read-only link to the ESPCars checkout at a recorded commit | esp_timing | S | Removes drift; matches "drivers live in ESPCars" |

Suggested multi-agent order: 8 + 9 (green baseline, specs) in parallel with 1 (bench contract, needs Jan for
board ownership), then 2 → 3 (first routine heap+timing run on Cyan/Purple), then 5/4/7, C5 (6) last or in parallel
once ESPCars C3 (C5 enable) is green.

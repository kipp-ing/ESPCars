# ESPCars: gap analysis for the robustness and ESPHome-standard sprint

Read-only analysis of `ESPCars`, main at `2d48162`, 2026-12-06.
Nothing was edited, committed, flashed or touched on the bench.

**Status note (docs purge, later on 2026-12-06):** gap 13's split tracking is
resolved — the open items of `HANDOVER.md` §1/§3, `HANDOVER-m6-headroom.md`,
`ROADMAP.md` and `TODO-bench-hmi.md` became issues [#70](https://github.com/kipp-ing/ESPCars/issues/70)–[#93](https://github.com/kipp-ing/ESPCars/issues/93),
those files were deleted (`HANDOVER.md` now holds bench state only), and the
rig v2 baseline (8.3 laps/s) is recorded. References below to those files and
sections are to the tree this report analysed.
Upstream reference: esphome `dev` `.github/workflows/ci.yml` and `script/ci-custom.py`, fetched on 2026-12-06
(https://github.com/esphome/esphome/tree/dev/.github/workflows,
https://github.com/esphome/esphome/blob/dev/script/ci-custom.py).

## 0. Ranked gap table

| # | Gap | Evidence | Impact | Suggested owner role |
|---|---|---|---|---|
| 1 | **Bench-verification debt, and the reference rig is gone** | The P9 ledger in `docs/PLAN-esphome-quality.md` has 20 rows, all "Pending bench". `docs/HANDOVER.md` §1 has 6 more items owed to hardware: 1.0 (#4 was merged without the ring gate), 1.0a, 1.0b, 1.0c, 1.1 and 1.8. Two open PRs, #67 and #68, are also `[bench-pending]`. The last green `verify.py` predates `dbcfa30` (2026-07-30). Since the P9 reference `cb0db60` there are 111 commits and `components/` changed by +4021/−2261 lines. `verify.py` `CRITERIA` on main still names mr-green, mr-blue and mr-orange (`script/hil/verify.py:36`), but those three C6 boards have left the bench (§1.11). `tests/hil/P9-RUNBOOK.md` assumes those boards (§1.10 says so). | Every robustness fix from batches 1 and 2 is proven on the host only. "Compare against cb0db60 on the same boards" cannot be done as written. | Bench/HIL lead, with the spec owner (who decides the new reference baseline and how to remap P9) |
| 2 | **No recorded, independent review** | Batch-2 PRs #55, #58 and #61 have 0 GitHub reviews and 0 comments; each was merged within about an hour (all on 2026-11-24). The same holds for #67, which is open. `.github/` has only `workflows/`: no `PULL_REQUEST_TEMPLATE.md`. The PR contract lives only in prose in `AGENTS.md`. `CODEOWNERS` maps to two accounts, both the owner's. | Review findings and sign-off exist only in agent sessions. Nobody can audit afterwards who checked what against which spec. | Process owner and reviewer role |
| 3 | **Specs missing for the safety-relevant TX components; no traceability or owner model** | Specs in the repo cover sd_logger (spec, clock, collection design, Phase B wire contract), sdlog decode/fleet/publish/relay, portal, uds (DESIGN plus the normative catalog format) and the rig. **can_gateway has none**: its "spec history" lives in the external PCB repo (`docs/CONVENTIONS.md` §Provenance). linbus, isotp and ccp have no spec; their guides are 427, 35 and 55 lines. Only `docs/portal-spec.md:55-61,847` defines a spec owner. There is no requirement→test matrix; IDs like V1–V29 are cited ad hoc in tests (V4 and V9 are never cited). | The components that transmit on a vehicle bus (ISR forwarding, `cyclic_sends`, e2e/`set_signal`, LIN commander/responder, CCP write, ISO-TP flow control) have no normative contract to review or test against. | Spec owner (one per component) |
| 4 | **Coverage is not measured at all** | No `--cov`, gcov, llvm-cov or codecov anywhere (grep over `tests/host/Makefile`, `script/`, `pyproject.toml`, `requirements_*.txt`, `ci.yml`). Upstream's `pytest` job uploads `--cov-report=xml` to Codecov, and a Codecov status is required. | "Done = green tests" cannot show which glue paths are untested, and gap 5 can only be judged by hand. | Code-quality role |
| 5 | **Glue/runtime tests are thin where the review says the bugs are** | Review lesson 1: "Bugs live in the glue". Host glue cases: can_gateway 13 across 5 binaries (`test_glue_gateway_frame_data.cpp` has 1 case, `_switch` 2; `_rx` has 5 generated cases, from `gateway_rx_test.inc`); portal 9; uds hub 17; linbus 29; ccp/isotp 30. Pytest: ccp 23 tests, linbus 31, versus sd_logger 462 and portal 293. Open ledger rows uds#12, lin#13 and ci#14 are exactly "runtime glue lacks coverage". | Setup ordering, subscription timing, stop/undo paths and task boundaries are still checked mainly by review. | Test engineer |
| 6 | **Heap churn on hot paths (7 open "blocker" rows plus issue #64)** | `linbus/linbus.cpp:219` builds a `std::vector` per delivered frame. `ccp/ccp.cpp:87,113,460`: a vector per packet, nested vectors per DAQ sample. `ccp` has 37 `std::vector` and 18 `std::function` in total. sd_logger builds path `std::string`s in rotation, retention and confirmation (`sd_logger.cpp:1547,1594,1629,2052,3176,3202,3435`). `portal.cpp:702` calls `get_header` per POST. Static/literal actions copy a vector on every execution: cg#13, sdc#8, sdr#5, ci#6. No gate measures the heap floor over time (see gap 10). | Fragmentation over long car uptimes. This works today and fails late. | Engineer (fix); measurement owner (ranking by P9 heap floor) |
| 7 | **The esphome version is not pinned, though the docs say it is** — resolved by F4 (#101) | `requirements_test.txt`: `esphome>=2026.11.0`, plus unpinned `pytest`, `cantools` and `aiohttp`. No lock or constraints file. `docs/CONVENTIONS.md` says "Version against pinned esphome… bump deliberately". | The next esphome release silently changes CI (cg#1: `#error` on IDF ≥ 5.6, which upstream dev already defaults to). Results are not reproducible. | Code-quality / CI |
| 8 | **91 ledger rows still open, and CI does not catch their classes** | `docs/REVIEW-esphome-2026-11.md`: 91 open, 80 fixed (see §1). Schema-extractor blockers (uds#10, cg#10, po#4, sdr#6): no CI step runs upstream's language-schema dump. `CONF_` redefinitions (lin#12): `lint_conf_from_const_py` is omitted in `script/ci_custom.py:14`, although it could be checked against the installed `esphome.const`. Two omissions are justified as "deferred to P6" (`ci_custom.py:22-23`), but P6 is merged. | Convention drift waits for the next human or agent review. Review lesson 6 ("port the rest of ci-custom") is not done. | Code-quality role |
| 9 | **No fuzzing, partial fault injection, no TSan** | The only fuzz test is the uds catalog truncation fuzz (`tests/host/test_uds_catalog.cpp:205`). No fuzz or property harness covers the untrusted-input parsers: LIN `receive_decode`, ISO-TP reassembly, UDS/CCP response decode, the portal action/POST parser, collection HTTP requests, or `sdlog_decode` card reading. Host builds use ASan+UBSan but **no ThreadSanitizer** (`tests/host/Makefile:33`), although 10 binaries use `std::thread` (seqlocks, rings, collection concurrency). No `-Werror`. On hardware, bus-off is unreachable on the current wiring (§1.5, JP20), and card removal and power cut are manual procedures (`HIL.md` §Power-loss). | Robustness against malformed bus traffic and races rests on reasoning and on a few targeted cases. | Test engineer (fuzz/TSan); bench lead (HW fault injection) |
| 10 | **Measurement gaps** | `script/hil/p9_measure.py:25-34` lists 8 metrics that are explicitly not printed: RX-ISR→forward latency, LIN break/sync/first-response/window, cyclic jitter, `slots.in_use`, max loop iteration. Wire timing comes only from the scope. `verify.py` checks only log strings and lap rate: no heap floor, no "took a long time" loop warnings, no stack HWM. There is no stack high-water probe on the linbus task (fixed 4096 B, `lin_communication.cpp:100`). No per-PR RAM/flash delta, while upstream runs memory-impact jobs. The host microbenchmarks (`tests/host/bench.cpp`, `make bench`) are not in CI. esp_timing cannot instrument IRAM callbacks (P9-RUNBOOK §esp_timing). | Performance and memory regressions are invisible until a bench session, and the bench has been unavailable for months. | Measurement / bench role |
| 11 | **No release, version or changelog** | One tag in total, `sdlog_relay-v0.1.0`. No `CHANGELOG`. Components have no version, and users pull `main` through `external_components`. `docs/ROADMAP.md` already says "no release/tag yet". `docs/CONVENTIONS.md` requires deprecation "for one release cycle", but there are no releases to count. | Schema breaks reach users with no warning window, and there is no rollback point for a car config. | Release / process owner |
| 12 | **Unbounded blocking waits** | `linbus/lin_communication.cpp` has 8 `xSemaphoreTake(data_mutex_, portMAX_DELAY)` (lines 243–541), shared between the main loop and the `lin_uart_evt` task; `lin_protocol_handler.h:252` defaults to `portMAX_DELAY`. Also `portal/portal.cpp:407` and the sd_logger guard `sd_logger.h:127`. | A stalled lock holder freezes the main loop until the WDT resets it. There is no timeout path to report. | Engineer / reviewer |
| 13 | **Tracking is split, and the docs drift** | Open work lives in 4 places: HANDOVER §1/§3, the review ledger, the P9 ledger, and GitHub issues (only #64 is open; #1/#2 cited in `CONVENTIONS.md` belong to the archived repo). The P9 ledger still says "PR pending" for `uds-tx-gates` and `ccp-gate-cal-page`, which were merged as #49 and #46. Batch-2 PRs #55–#61 lack the `[bench-pending]` title that `AGENTS.md` requires. `docs/ROADMAP.md` (status 2026-07-31) lists five components, without ccp and portal. `AGENTS.md` points at a Codex-run plan. | Agents start from stale queues. Bench-pending changes are easy to miss. | Process owner / spec owner |
| 14 | **clang-tidy and compile scope is narrow** | `script/clang_tidy.py --list-targets` gives 7 targets, one `test.*.yaml` per component, all C6 except linbus on esp32. `sd_logger/test-taponly` has 2 known findings that CI ignores (HANDOVER §1.9). Shapes never compiled: `open_drain_tx`, templated `set_patch` `can_id` (§3.8), and 3 config-only fixtures (LIN dual, ISR hook, CAN tap). There is no S3 leg, and the C5 is rejected. Upstream splits clang-tidy per variant (S3/P4/C6) with `--all-headers`. | Code paths specific to variants or rare configs escape static analysis. | Code-quality role |
| 15 | **Python static analysis is below upstream** | Only ruff's `PL` subset (`pyproject.toml`). There is no full `pylint` job, no type checker (upstream runs `ty check`), and no import-time check. About 20k lines of Python live in codegen and the `script/sdlog_*` / `uds_catalog.py` tools. | Lower priority. Codegen type errors show up only as compile failures. | Code-quality role |

## 1. ESPHome-standard gaps

### 1.1 Review ledger (`docs/REVIEW-esphome-2026-11.md`): 171 rows, 80 fixed, 91 open

These rows were counted by parsing the table status and sev columns. The total is 171, not the ~140 the brief mentions.

| component | open blocker | open should | open nit | open total | fixed |
|---|---|---|---|---|---|
| uds | 2 | 11 | 1 | 14 | 9 |
| linbus | 3 | 14 | 2 | 19 | 14 |
| can_gateway | 4 | 8 | 0 | 12 | 13 |
| ccp / isotp | 2 | 9 | 2 | 13 | 12 |
| portal | 2 | 7 | 0 | 9 | 13 |
| sd_logger core | 2 | 6 | 4 | 12 | 12 |
| sd_logger rest | 2 | 8 | 2 | 12 | 7 |
| **total** | **17** | **63** | **11** | **91** | **80** |

The 17 open blockers fall into four groups:
- **Heap on hot paths (7):** lin#6, cg#13, ci#6, po#14, sdc#8, sdc#9, sdr#5.
- **Schema extraction / conventions (6):** uds#10, cg#10, po#4, sdr#6, lin#12, cg#1 (`#error` IDF ≥ 5.6).
- **Functional / safety (2):** uds#7 (rebinding a flashed catalog publishes wrong values silently), cg#2 (ISR rings may land in PSRAM; latent on C6, real on S3/P4).
- **Tests (2):** lin#13, ci#14.

By review skill, the open rows split into code-review 28, embedded-memory 11, config-validation 8, Testing 4, automations 4 and silent-failure 2. The rest are mixed.

### 1.2 CI here compared with upstream dev CI

| upstream job | here | gap |
|---|---|---|
| `ci-custom` (48 checks) | `script/ci_custom.py`: 36 checks ported, 12 omitted | `lint_conf_from_const_py` and `lint_unit_from_const_py` are portable against the installed `esphome.const` (this would catch lin#12). `lint_test_package_key_matches_bus` and `lint_grouped_test_ids` were "deferred to P6", which is done. |
| `pylint` (full) | ruff `PL` subset | no full pylint |
| `ty` type check | none | none |
| `lint-format` (prek/pre-commit) | `lint_report.py` hooks, blocking | equivalent |
| `pytest` + `--cov` + Codecov (required) | pytest without coverage | **no coverage measurement** |
| `cpp-unit-tests` (`script/cpp_unit_test.py`) | `make -C tests/host` (ASan/UBSan) | stronger in places; no TSan, no coverage |
| `integration-tests` (host platform) | none (components are ESP32-only; the host cores cover part of this) | runtime glue only via stubs |
| `clang-tidy` split per platform/variant, `--all-headers` | 7 targets, `--strict`, header filter `components/` | no variant split; taponly findings missed |
| `test-build-components` (changed components, config+compile) | 17-config compile matrix + all-config validate | fine. No `-e compile` for the validate-only fixtures |
| `memory-impact-*` (RAM/flash delta comment) | none | **no size tracking** |
| `benchmarks` (CodSpeed) | `make bench` exists, not in CI | not gated |
| `import-time` | none | n/a for external components |
| `ci-status` aggregate | `required-checks` | equivalent |
| `determine-jobs` | everything every time | fine at this size |

Also note: the HA-glue job pins Python 3.14 while the other jobs use 3.12, and `esphome` is unpinned (gap 7).

## 2. Specification gaps

| component | spec in repo | normative IDs | spec owner named | tests cite IDs |
|---|---|---|---|---|
| can_gateway | **none** (user guide 769 lines; §6 "Safety model" is the closest thing) | none | no | ledger IDs only (Todo 1–8) |
| linbus | **none** (user guide 427 lines) | none | no | no |
| isotp | **none** (guide 35 lines) | none | no | no |
| ccp | **none** (guide 55 lines) | none | no | no |
| uds | `DESIGN-uds.md` (438), `uds-catalog-format.md` (477, normative v1) | few (§-numbered) | no | the format §2 truncation contract is cited in the fuzz test |
| sd_logger | `sd_logger-spec.md` (1307), clock spec, collection design, Phase B wire contract (1144) | V0–V29, F1–F3, H1–H6, R1–R6, M0–M6, D1–D9 | no | V-rules cited in pytest/host tests (V4 and V9 never); 16 test references from the spec side |
| sdlog host tools | decode/fleet/publish/relay specs | yes | fleet: status line only | partly |
| portal | `portal-spec.md` (848), v1.5 | PS-M*, D1–D4 | **yes**: the only file-ownership and spec-owner model (§2, §8) | 309 hits for `portal-spec`/`PS-` in tests |
| HIL rig | `hil-rig-spec.md` ("spec, not built") | yes | no | n/a |

Behaviours with no spec anywhere in the repo:
- can_gateway forwarding, the slot tracker, the bus-off contract (being rewritten for the C5 in #67), `cyclic_sends` timing (issue #2), e2e/`set_signal`, and `inject` task rules
- LIN commander/responder timing windows and self-test semantics
- ISO-TP flow-control and timeout parameters
- the CCP write gate
- UDS P2/P2* handling (only in DESIGN prose)

The P9 ledger rows effectively act as the spec for many behaviours, such as "inject refuses off-task" and "bus_off publishes at startup".

There is no traceability matrix (requirement → host/pytest/HIL test → status) for any component. `portal-spec.md` §2/§8 is the template to reuse: a spec owner, file ownership, and the rule "spec changes by the spec owner only".

## 3. Test gaps per component

| component | pytest (files/tests) | host core cases | host glue cases | CI compile fixtures | HIL gate with exit code |
|---|---|---|---|---|---|
| can_gateway | 16 / 222 | rules 29, slots 18, observe 18, backoff 15, patch 22, decode 30, e2e 7, snapshot 9, ring_wrap 3, tap 9 | **13** (port 4, decode 4, switch 2, frame_data 1, rx 5 via .inc) | 5 (C6 ×4, esp32) | `verify.py` (ring lap, "bus-off" absent): **not runnable on the current rig until R1/#68** |
| linbus | 4 / 31 | none (no freestanding core) | 29 (runtime 20, self_test 9) | 3 (esp32, C3, C6); dual config-only | `verify.py` "LIN sniff 48" on Orange (board gone); `selftest.py` `lin.selftest` |
| isotp | 4 / 55 | isotp_core 8 | shared transport_runtime 30 (with ccp) | 1 | none (manual) |
| ccp | 2 / 23 | ccp_proto 8 | in transport_runtime | 2 | none (manual P9 row) |
| uds | 12 / 169 | catalog 26, decode 23, proto 12, sched 19, fixture 7 | hub 17 | 2 | none (manual) |
| portal | 14 / 293 | core 106, actions 33, limits 18, review_b2 5 | 9 | 3 | none (§1.8 owed) |
| sd_logger | 10 / 462 | log_format 68, collection_policy 74, clock 33, recovery 30, torn_seal 17, card_reset 17, … | 26 | 1 in the matrix (taponly) + standalone in tidy; cantap config-only | none automated. HIL.md M1/M6/power-loss are manual; H5 `dropped=0` is read off the console |
| host tools (`script/sdlog_*`, relay) | relay 22, sd_logger tool tests, `tests_ha` | n/a | n/a | n/a | n/a |
| HIL scripts | `tests/hil/test_p9*.py` (fixture log is fictional) | n/a | n/a | n/a | n/a |

### 3.1 Paths with no automated test at all
- **can_gateway:**
  - `cyclic_sends` scheduling (issue #2, open)
  - `open_drain_tx` and templated `set_patch` `can_id`, which are never compiled (§3.8)
  - the C5 v2 HAL path (#67, host only)
  - Todo 3's `inject` TOCTOU race, which was never exercised on hardware (§3.3)
- **ccp/isotp runtime:** subscription ordering (ci#14, partly met).
- **uds:** runtime rebinding of a flashed catalog (uds#7, open); `uds.execute` was never fired on hardware (§1.7).
- **sd_logger:**
  - OTA-under-load `#close` (1.0c) and torn-file sealing on a real power cut (1.0b)
  - collection with more than 256 chunks (1.3, design question open)
  - `/sdlog/status` blocked during a transfer (1.6)
- **Never compiled:** the three `validate-*.yaml` fixtures (config only).
- **Hardware:** no automated HIL gate for uds, ccp, isotp, portal or sd_logger. Every check there is a manual runbook step.

### 3.2 Fault injection and robustness

| fault | host | HIL |
|---|---|---|
| bus-off | `test_backoff.cpp`, `gateway_bus_off_initial_state_and_recovery_are_published` | needs JP20 open on Green (§1.5); on rig v2, C2 (#67 follow-up) plans a forced bus-off gate |
| card removal / mount failure | `test_mount_failure_facts`, `test_card_reset`, `test_glue_sd_logger`, collection concurrency | manual card swap (P9 row sdlog-core-b2) |
| queue overflow | many (`overflow`/`full` in 20 files, about 42 cases) | M2 stress rig, manual |
| power loss / torn file | `test_torn_seal` (17, with fault injection on every step) | manual power-cut procedure (`HIL.md`) |
| malformed frames/input | uds catalog/proto/decode, e2e, portal core/actions, tap_translate | none |
| allocation failure | `test_writer_stack`, `test_log_format` (6). Policy F-069 excludes OOM fault injection | none |
| concurrency | real-thread cases in 10 binaries | none systematic |
| **fuzzing** | uds catalog truncation fuzz only | none |
| **TSan** | **not run** | n/a |

Missing fuzz targets, ranked by exposure to bus or network input:
1. LIN byte decoder: `lin_protocol_handler.cpp` `receive_decode`
2. ISO-TP reassembly
3. UDS response/NRC parsing
4. CCP DTO/CRM decode
5. Portal POST/action parser and origin checks
6. sd_logger collection HTTP request parsing
7. `gateway_core.h` rule/patch/e2e on random frames
8. The Python `sdlog_decode` reader on corrupted files

## 4. Robustness hotspots

Construct counts in `components/*/*.{cpp,h}`:

| component | std::vector | std::string | std::function | new | malloc | portMAX_DELAY | tasks | stack HWM probe | heap probe |
|---|---|---|---|---|---|---|---|---|---|
| can_gateway | 4 | 0 | 3 | 10 | 0 | 0 | 0 | 0 | 0 |
| ccp | **37** | 0 | **18** | 0 | 0 | 0 | 0 | 0 | 0 |
| isotp | 6 | 0 | 4 | 1 | 0 | 0 | 0 | 0 | 0 |
| linbus | 18 | 2 | 2 | 11 | 0 | **9** | 1 (`lin_uart_evt`, 4096 B) | **0** | 0 |
| portal | 2 | 4 | 0 | 1 | 0 | 1 | 0 | 1 | 0 |
| sd_logger | 5 | 19 | 2 | 18 | 19 | 3 | 4 (`sdlog_wr`, `sdlog_tap`, `sdlog_vcc`, server) | 7 | 14 |
| uds | 5 | 1 | 2 | 0 | 0 | 0 | 0 | 0 | 0 |

Concrete hotspots:
- **Per-frame or per-action heap allocation:**
  - `linbus/linbus.cpp:219` (`data_vec` per frame); `LinFrameTrigger` is typed on `std::vector` (`linbus.h:19`)
  - `ccp/ccp.cpp:87` (payload vector per response), `:113` (vector per DAQ callback), `:460` (`vector<vector>` per DAQ read)
  - `ccp.h:203-293`: static `data_` is copied per action
  - `can_gateway.h` templated payload (cg#13)
  - sd_logger literal `LogAction` (sdc#8/sdr#5) and path strings (sdc#9)
  - `portal.cpp:702`
- **ISR memory placement:** cg#2. ISR rings and tables come from plain `new`/`malloc` (`can_gateway.cpp:168,469,891`) and are not forced to internal RAM. This is latent on the C6, but is a real hazard on an S3/P4 with PSRAM.
- **Unbounded waits:** the 8 linbus `portMAX_DELAY` mutex takes are shared between the main loop and the UART event task; `portal.cpp:407`; `sd_logger.h:127` (documented as non-recursive). There is no timeout or diagnostic path, so a stuck holder looks like a watchdog reset.
- **Fixed task stacks without measurement:** the linbus 4096 B task has no HWM probe. sd_logger does have one (`sd_logger.cpp:2495`, `sd_diagnostics.h:426`). That is the pattern to copy.
- **Shutdown budget:** `on_shutdown` and `teardown` must finish within ESPHome's 1000 ms safe-reboot cap (`HANDOVER` §1.0c). A slow card operation can still be cut off, and F2c is the fallback. Hardware is unverified.
- **Unbounded growth or capacity cliffs:**
  - the collection index is capped at 256 chunks; chunks refused at seal stay orphaned forever (§1.3, design open)
  - httpd is single-threaded, so status cannot be served during a transfer (§1.6)
  - `cyclic_sends` is floored by the main-loop period (§3.2)
- **Loop-time:** `verify.py` does not fail on ESPHome "took a long time" warnings. `p9_measure.py` reads them only in the P9 profile.

## 5. Process gaps

- **Review loop:** `AGENTS.md` defines "Codex implements, Claude reviews", but the review is not recorded on the PR (gap 2). The independent-review step C1r in §1.11 is the right pattern, but it covers only C1. There is no rule saying who reviews which risk class (ISR/lock-free, TX gate, on-card format, schema).
- **PR template:** none. `AGENTS.md`'s 6-point description lives in prose and is not enforced (no template, no CI title or label check). `[bench-pending]` is applied inconsistently: #39, #44, #46, #67 and #68 have it; batch 2 (#55–#61) does not.
- **Definition of done:** `docs/CONVENTIONS.md` items 1–7 exist and are good. Item 7 (`verify.py` exit 0) has been deferred wholesale to P9 since 2026-11-22. Coverage, spec trace, memory delta and fuzz are not in the DoD.
- **Release/versioning:** no component versions, no tags (except `sdlog_relay-v0.1.0`), no CHANGELOG. The deprecation rule depends on releases that do not exist (gap 11).
- **Bench-pending tracking:** 4 lists — P9 ledger (20 rows), HANDOVER §1 (1.0–1.8), review ledger "fixed #PR (bench-pending until P9)", and PR titles. Some of it is stale (gap 13). No single bench-debt queue with an owner and an expiry.
- **Bug tracker:** GitHub has 1 open issue (#64). Issue numbers #1 and #2 in `CONVENTIONS.md` refer to the archived repo.
- **Stale docs:** `ROADMAP.md` (2026-07-31; five components); `AGENTS.md` "currently running work" pointer; `tests/hil/BENCH-STATE.md` (2026-08-04, old cast).
- **Worktrees:** 4 active worktrees under `.claude/worktrees/` (c5-tracker, rig-v2, diag-server, perf-gateway-idle-notify); draft PRs #26, #63 and #68 are open.

## 6. Measurement gaps

What exists:
- **Heap and loop on device:**
  - `tests/hil/heap_loop_probe.yaml` (free, largest and min-since-boot heap; loop max µs and >50 ms gaps)
  - `cpu_stats.yaml`; `p9_probe.yaml` (the loaded variant is in git history)
  - parsed by `script/hil/p9_measure.py` (HEAP/LOOP regex) and compared by `p9_compare.py`
- **Wire timing:** `script/hil/p9_scope*.py`, PicoScope 3203D. RX-wire EOF → forwarded SOF, LIN break/sync/response windows, cyclic intervals. All of it is offline analysis of a captured trace.
- **sd_logger internals:** writer stack HWM, card stall instrumentation, `MountFailureFacts` heap snapshot, the `/sdlog/status` JSON.
- **Host microbenchmarks:** `tests/host/bench.cpp` (rule match, process_frame, slot pool, observe ring); run with `make bench`; not in CI.
- **esp_timing (`ESP_TIMING_DIR`):** the feasibility audit (`P9-RUNBOOK.md` §esp_timing) concludes that it **cannot** measure RX-ISR→forward (IRAM callbacks are excluded). LIN task tracing is possible but deferred. Nothing is integrated into the build (`p9_build.py` has no `--esp-timing-dir`).

What is not measured:
- Per-PR RAM/flash delta: nothing in CI. Numbers are noted by hand in HANDOVER, for example §1.8's "151316 → 151324 B".
- True ISR→forward latency and printed slot-tracker counters (`slots.in_use`).
- Max loop iteration without perturbation: `runtime_stats` images change timing.
- Cyclic-send jitter, a direct metric for issue #2.
- Stack HWM for linbus, the portal httpd handler (one probe at `portal.cpp:588`), and the uds/ccp/isotp code that runs in the main loop.
- Long-run heap-floor trend: the P9 plan names it, but it has never been captured. Ranking the 7 heap blockers needs it.
- Tolerances: P9 uses a provisional `max(2 sample intervals, 5%)`. There is no agreed per-metric budget (latency, jitter, heap floor, loop max) written into a spec.
- Baseline: 19.4 laps/s belongs to the dismantled ring. The new rig has no baseline yet.

## 7. Suggested coverage per role (for the multi-agent process)

- **Spec owner (per component):**
  - write the missing normative specs: can_gateway first (TX/ISR/bus-off/C5 v2 contract), then linbus, isotp, ccp
  - adopt `portal-spec.md`'s ownership model
  - turn the P9 ledger rows into spec requirements with IDs
  - add a traceability table (req → test → HIL) and fix the stale ROADMAP, AGENTS and P9 rows
- **Engineer:**
  - heap blockers (lin#6 → ccp → sd_logger → cg#13 → portal)
  - `portMAX_DELAY` → bounded waits with a reported timeout
  - cg#2 internal-RAM allocation for ISR data
  - uds#7
  - schema extractors
- **Test engineer:**
  - glue cases for can_gateway, portal, ccp and isotp
  - fuzz harnesses (libFuzzer or deterministic random in `harness.h`) for the 8 parsers in §3.2
  - a TSan build of the threaded host binaries
  - compile the never-compiled shapes
- **Code-quality:**
  - pin esphome and the test dependencies
  - gcov/llvm-cov for host plus pytest-cov, with a published number
  - port `lint_conf_from_const_py`, `lint_unit_from_const_py` and the two P6-deferred checks
  - a schema-dump check, a clang-tidy variant leg and taponly, `-Werror` on host builds
  - a RAM/flash delta job (`esphome compile` size output vs. the base branch)
- **Reviewer:** an independent review recorded as a GitHub review on every PR, with risk-class checklists (ISR/lock-free, TX gate, on-card/on-wire format, schema). Review against the spec, not against the PR's claims (the C1r pattern).
- **Bench/HIL lead:**
  - land R1 (#68)
  - set the new ring baseline
  - remap the P9 runbook to Cyan/Yellow/Purple, and decide with the spec owner how "reference cb0db60 vs HEAD" is done on new boards
  - burn down the 20 P9 rows plus 6 HANDOVER items
  - automate the sd_logger/uds/portal checks into exit-code gates
- **Process owner:**
  - add a PR template
  - add a CI check that enforces the bench-pending title
  - make one bench-debt queue
  - define release tags and a CHANGELOG, giving the deprecation rule a clock

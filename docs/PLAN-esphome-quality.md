# Plan — ESPHome upstream quality

**Goal:** every component in this repo meets the standard that esphome/esphome
enforces on code it merges. Upstreaming itself is *not* scheduled. The goal is
that it could start any time without a cleanup first.

Decided 2026-11-22 (Jan):

1. Target is **upstream-mergeable**, not just "ESPHome-style external".
2. While the bench is offline, changes stay **behavior-neutral where it
   matters** (definition below). A result that is almost identical is fine.
3. The esphome pin is **bumped regularly**: every esphome release, in its own PR,
   with the full compile matrix. Phase 0 bumps it to 2026.11.0.

Executed mostly by Codex, one phase per branch and per PR. Agent rules are in
[`AGENTS.md`](../AGENTS.md).

## Sources

The standard, as read from esphome `dev` on 2026-11-22:

- https://developers.esphome.io/contributing/code/ — naming, memory, logging, `final`
- https://developers.esphome.io/architecture/components/ — `DOMAIN`, `CODEOWNERS`, `MULTI_CONF`, setup/loop rules
- https://developers.esphome.io/architecture/ci/component_tests/ — `tests/components/<name>/` layout
- https://developers.esphome.io/contributing/submitting-your-work/ — PR size and scope rules, AI policy
- https://github.com/esphome/esphome/blob/dev/script/ci-custom.py — the custom lint checks
- https://github.com/esphome/esphome/blob/dev/.clang-tidy — `Checks: '*'`, `WarningsAsErrors: '*'`
- https://github.com/esphome/esphome/blob/dev/pyproject.toml — ruff rule set
- https://github.com/esphome/esphome/blob/dev/.pre-commit-config.yaml — tool versions
- https://github.com/esphome/esphome/blob/dev/requirements_test.txt — tool pins

Pinned upstream versions on that date: ruff 0.17.5, pyupgrade 3.22.0 (`--py312-plus`),
yamllint 1.38.0, clang-format 23.1.3, pylint 4.1.4, prek 0.5.11. Re-read the
sources at the start of each phase, because upstream moves.

## Behavior neutrality

The bench (`verify.py`) is the gate for component behavior, and it may be
offline. Every PR is therefore one of two kinds:

- **mechanical**: the gates `script/check.sh` and the CI compile matrix are
  enough to merge.
- **bench-pending**: `[bench-pending]` in the title. It is merged once the
  review and CI are green, and gets a row in the P9 ledger below. Its bench
  check happens in P9, not per PR (decided 2026-11-22).

These must stay **exactly** the same, and any change to them is bench-pending:

- whatever goes on the wire: CAN/LIN frames, IDs, payloads, TX timing and TX
  conditions
- the RX ISR path, the slot tracker, rings, seqlocks, and everything else in
  `gateway_core.h`
- on-card and on-wire formats: the sd_logger record format and file naming, the
  collection protocol, the portal JSON and the UDS catalog format. These are
  contracts with code outside the device.
- the YAML schema: what validates, defaults, error behavior. Deprecate rather
  than break (`docs/CONVENTIONS.md`).

These may differ when the result is near-identical, so they count as mechanical:

- log text, log level, `dump_config()` output
- internal container types and buffer sizes, as long as capacity limits stay
  the same or grow
- the order of initialization inside one component's `setup()`, if nothing
  observable depends on it
- RAM and flash use, as long as nothing regresses by more than a few percent

When in doubt, call it bench-pending.

## Phases

P0–P7 are done (2026-11-22 to 2026-11-24): pin bump and agent setup, upstream
tooling, Python cleanup, C++ format and custom lint, the linbus restructure,
clang-tidy, the upstream test layout and esphome.io-format docs. Their scope and
done-criteria are in git history (this file at `0ace418`). Follow-up work is in
[`PLAN-robustness.md`](PLAN-robustness.md) and the GitHub issues. Two phases
remain:

### P8 — Upstream split · only when upstreaming is scheduled

Upstream rejects PRs over ~1000 lines outside `tests/`, and takes a hub plus one
platform first. Plan the split for can_gateway and isotp. sd_logger (~12k
lines) and portal may stay external. Decide that when P8 is scheduled.

### P9 — Hardware verification with ESP timing · after P7, on the bench

This is the one bench gate for everything above (decided 2026-11-22). It runs
the firmware from the end of P7 against the reference, which is `main` at
`cb0db60`: P0 merged, before any component code changed. Both builds come from
the same YAML on the same boards.

1. `selftest.py`, then `verify.py --seconds 45 --min-laps 75`: exit 0, zero
   errors, laps/s no worse than the reference built and run on the same rig
   (rig v2 baseline 8.3 laps/s at 125 kbit/s, accepted 2026-12-06).
2. ESP timing, reference vs. now, on each affected board:
   - main-loop period and the longest loop iteration (blocking warnings)
   - RX-wire EOF to forwarded-wire SOF via PicoScope (includes arbitration/queueing); true RX ISR to forward-call latency and unprinted slot tracker counters remain REVIEW until safe endpoint instrumentation exists
   - LIN frame timing: header break/sync and the response window, in
     commander, responder and listener modes
   - cyclic-send interval jitter (issue #2 floor)
   - heap: free and largest block after setup, and during load
3. sd_logger: the files written decode identically with `sdlog_decode`, and a
   rotation and a collection run are clean.
4. Each ledger row below is checked off with its evidence, or it gets a fix PR.

**Ledger of merged bench-pending PRs**

| PR | Phase | What could differ | P9 check | Result |
|---|---|---|---|---|
| C1 (#67) | C1; bench-pending | C5 bench opt-in uses HAL v2 exact-pointer completion for batches and no eager bus-off reclaim; C5 remains rejected by default. Ownership checks refuse anomalous releases and stats expose retained slots. Normal C6/classic ESP32 FIFO/reclaim behavior stays unchanged. | C2: on both C5 ports force bus-off with mounted + queued numbered frames, recover, witness no stale/duplicate replay; untracked/refusal counters zero and all tracker/pool occupancies drain to zero. Then verify.py on rig v2 (new baseline), plus C6/classic regression. | Pending silicon/bench ([#70](https://github.com/kipp-ing/ESPCars/issues/70)); host evidence only |
| rig-v2 (#68) | R1, bench-pending | New C6/C5/classic-ESP32 cast, PD power, bounded MCP2515 echo, token path and LIN lap echo; new load/timing baseline. Retired SD/stress roles are not reassigned. | Compile after C1, selftest all three, exact bidirectional topology, C2 both Yellow ports, verify 45s/75 laps; establish first green rig-v2 baseline. Preserve deferred SD/listener/ISR evidence as open. | `verify.py` ALL GREEN 2026-12-06: 8.3 laps/s, LIN within budget — the rig v2 baseline. C2 open ([#70](https://github.com/kipp-ing/ESPCars/issues/70)). |
| ccp-isotp-receive (#53) | Review fixes ci#1/2/3/5/8/9; bench-pending | CCP receives configured responses/DAQ and therefore progresses through requested sequences; refused memory sends release state; failed cleanup reports failure. ISO-TP requires an explicit local extended address, filters received addresses and reports local overflow. Existing CCP TX/write gate and command types stay unchanged. | Check configured CCP reads/DAQ end to end, including a predeclared templated DTO ID and refusal of an undeclared ID before CRO; inject initial/continuation send refusal and failed stop/status replies; verify one failure and recovery. Exercise extended SF/FF/CF/FC for own/other addresses (no FC for another node), and overflow error/counter delivery. Compare unrelated traffic/timing against cb0db60. | Pending bench; no measurements claimed. |
| gateway-restore-taps (#52) | Review fixes cg#4, cg#8, cg#6; bench-pending | Switch boot restoration now applies inversion before controller startup; route-less statistics/snapshot consumers receive frames; deferred on_frame actions retain fixed-size payload copies. Forwarding gates/defaults are unchanged. | Reboot after both physical forwarding states with inversion on/off; confirm no forwarding boot window after a saved physical OFF. Exercise route-less statistics-only and last_frame-only monitors and a destination-only port without consumers. Check delayed on_frame payloads during repeated RX and compare forwarding timing/load against cb0db60 outside these fixes. | Pending bench; host regressions only. |
| linbus-selftest-stop (#51) | Safety fixes (review linbus #1/#11/#9), bench-pending | Self-test installs all nine cases atomically or refuses TX with INCOMPLETE; explicit stop restores exact pre-test schedule and responses. BASIC PASS latches and test traffic continues until stopped, preserving the existing bench behavior. UART2 rejected on targets without a third HP UART; direct UART enum codegen removes fallback. Two fixed table snapshots add 512 bytes per LIN instance. | Compare normal LIN traffic/cadence against cb0db60; confirm PASS latches and the dual-LIN listener receives at least 100 synthetic frames over the 40 s P4 window. Explicitly stop mid-run and after PASS: verify no test-only headers/responses (including 0x3C/0x3D), restored user payload/checksum/intervals, and re-arm. Exhaust each table: warning, false pass sensor, no partial test TX. Confirm C3/C6 reject UART2; measure setup heap. | Pending bench; no measurements claimed. |
| portal-origin (#50) | Safety fixes portal#1/#2/#9; bench-pending | Shared origin policy now gates portal requests and body chunks; failed or unconfirmed UI prerequisites abort dependent actions; non-text unknown/trust targets fail validation. No TX defaults widened. | With unchanged safe YAML, verify public GETs and authenticated/unauthenticated same-origin POSTs; foreign form/text POSTs return 403 with unchanged seq and zero action/TX. Confirm sequential prerequisites, abort on network loss/timeout, and compare httpd stack headroom with reference. | Pending bench. |
| portal-b2 (#59) | Review fixes po#3/5/6/7/8/10/11/12/13/22; bench-pending | Main-loop absence/AP snapshots replace live HTTP reads; generated path buffers accept long configured IDs with after; invalid IDs, duplicate keys, float limits, overflowing budgets/indices and oversized role/select strings are rejected. Large finite numbers retain magnitude, non-finite series become SNA, decoded NULs are refused, and mutex failure retains its reason. JSON keys, origin policy and TX defaults stay unchanged. | Against cb0db60, toggle switch_off and AP during polling: consistent state/why/seq/links and no HTTP entity reads. Exercise longest dotted paths with after, valid/oversized UTF-8 select options, NUL refusals without action/TX, and large/non-finite numeric sensors/series. Confirm safe YAML behavior, public GET/authenticated POST and origin refusals; compare heap and httpd stack headroom (buffers now scale with path length). | Pending bench |
| ccp-isotp-b2 (#56) | Review fixes ci#4/7/10/11/12/13; bench-pending | Busy CCP connect preserves callback ownership; oversized static/templated payloads and unsupported signed deadlines are refused before TX; negative replies log and warn until a positive response. ISO-TP drops obsolete/expired pending FC and ignores PCI-only CF without extending N_Cr. Valid wire formats and the #46 CCP write gate stay unchanged. | Against cb0db60, check valid CCP/ISO-TP payload boundaries and unchanged bytes/timing; concurrent connect callbacks, negative-response warning/recovery and failed DAQ cleanup warning. Verify zero TX for 257-byte CCP and 65,537-byte ISO-TP actions, including lambdas; reject timeouts above 2147483647 ms. Refuse FC, then complete/timeout/replace reception: no stale CTS; overflow retries expire once. Send empty CF in normal/extended addressing: no new FC, original N_Cr expires, valid same-SN CF still works. | Pending bench |
| uds-tx-gates (#49) | Safety fixes uds#1/#3/#2/#4, bench-pending | Unsafe polls, unresolved-ECU actions and oversized requests are refused; permanent refusals no longer starve polling. Error automations receive static reasons, with group context in logs. | Confirm zero TX for a flashed catalog without SAFE_READ, unresolved ECU and oversized raw/group requests; verify safe polling and explicitly enabled execute/raw still work, busy retries recover, other groups progress, and delayed on_error retains its reason. Compare safe traffic with cb0db60. | Pending bench; no measurements claimed. |
| sdlog-core-b2 (#61) | Review fixes sdc#1–7, #10–14; bench-pending | Reader cancellation/release now gates unmount; confirmations are mount-bound and cleared on unmount; shutdown wakes the writer and polls a completion acknowledgement; freeze callbacks run on the main loop and format/emergency requests exit the wait. Task creation failures gate logging/protection visibly. Only nonempty queues with no successful pop for ten minutes expire; steady consumer progress preserves continuously nonempty streams. Expired entries retain existing card-loss markers. Text-loss baselines survive rotation; HTTP failure facts are synchronized and card outages set a warning. No format, TX default, ISR or task-structure changes. | Against cb0db60: collect across a >2.5 s transfer and card recovery (no released-card reads); swap cards with overlapping sequences/pending confirms (no uncollected .UPL); OTA/reboot and format/emergency-close while frozen under ring load (#close and responsive main loop within ESPHome deadline); inject writer/VCC task allocation failure; hold recovery/freeze beyond 36/72 min and verify stalled-queue loss markers with no wrong timestamp epoch; stream continuously nonempty queues for over ten minutes and confirm zero expiry/card losses; overflow text immediately before rotation; poll status through failures/recovery and check component warnings. Compare normal decoded bytes, drop counts, writer/tap throughput, stack and bus timing outside these fixes. | Pending bench |
| sdlog-rest-b2 (#60) | Review fixes sdr#1/#2/#3/#4/#7/#8/#9; bench-pending | SPI trace clear uses a display baseline; summaries inspect at most 512 slots; seqlock reads reject torn entries (2048 B extra static trace RAM). Combined sources/taps capped at 255, nonfinite sizes and newline labels rejected, freeze switch restricted to boot-off modes. Final recovery attempt receives its full busy budget. On-card records and HTTP schemas unchanged; diagnostic trace sequence values no longer restart on clear. | Compare against cb0db60: clear /sdlog/spitrace during writes/failures and confirm no watchdog, coherent rows or detectable missing sequences, correct command counts and recovery classification. Stage recovery with max_attempts 3/4 and verify final busy budgets 4/8 s at default settings. Reboot the freeze switch and confirm writer unfrozen; compare decoded files, collection/status responses, setup heap and normal bus timing/load outside these fixes. | Pending bench |
| gateway-b2 (#58) | Review fixes cg#3/5/7/9/11/12/14/15/16/25; bench-pending | Injection is restricted to the owning main-loop task; non-power-of-two observation/tap FIFOs keep physical indices across uint32 rollover; RTR frames never decode; hooks disable hardware offload; filters receive steady samples (subject to explicit throttle); bus-off publishes on startup; startup failures retain a reason. Enum codegen escapes controls and set_patch rejects duplicate/oversized lists. Snapshot runtime is unchanged; its host test now serializes plain payload access and no longer claims portable overlapping-copy coverage. | On rig v2 confirm the 8.3 laps/s baseline, zero errors and unchanged forwarding timing/load; compare depth 32/1024 hot paths and depth 48 rings under load (uint32 rollover is host-tested), raw RTR observation with no decode output, hook delivery of route-rejected IDs, timeout/window/sample filters on steady signals with and without explicit throttle, unchanged change-only rate without filters, healthy/bus-off/recovered boot states, startup-failure diagnostics and off-task inject rejection with zero TX. Check snapshot consistency under ISR preemption and loop stalls; host serialization does not prove that property. | Pending bench |
| linbus-b2 (#57) | Review fixes lin#2/3/4/5/7/8/10/19/20/21/22; bench-pending | UART ownership/pin/length clashes now refuse configuration or setup; hints/tables precede task startup; every matching on_frame handler receives the same coalesced update. Response length follows updates with a per-header snapshot; failed response writes report send faults without answer/echo expectations. CS inversion is honored; listener fault rate and observed bus load are corrected, contended counters retained, and failed task startup unwinds resources. Fixed atomic deltas/derived lengths and a 64-byte self-test length snapshot add RAM. | P4 LIN: compare wire bytes, response latency and schedule cadence against cb0db60 using the same safe YAML, including PASS-latched self-test traffic for the full 40 s window, explicit stop/restore/re-arm, classic/diagnostic checksums and busy-bus boot. Exercise two handlers per ID, response resize/clear and explicit-hint refusal, installed-driver/mutex/task/TX failures and inverted CS. Reconcile listener/responder/commander load and valid/corrupt frame fault rates; stress table-lock contention and measure setup heap. No intended wire-format, timer, priority or schedule-policy changes. | Pending bench |
| uds-b2 (#55) | Review fixes uds#5/#6/#8/#9/#11; bench-pending | P2 waits for ISO-TP sent notification; group names/aliases resolve within the selected ECU; signed/unsigned 64-bit decode follows the catalog spec; config validates scheduler/binding limits; failures set a warning and the next accepted response clears it. TX gates/defaults, retry backoff, catalog layout and ISR/RX hot path stay unchanged. | Compare safe polling/one-shot/raw traffic with cb0db60 under CAN backpressure and paced multi-frame requests: no P2 expiry during TX, full P2 afterward, unchanged retry count/backoff and receive/P2* handling. Use fictional duplicated ECU names and shared 64-bit boundary vectors to confirm correct requests/values. Disconnect/reconnect the ECU and check warning transitions without additional per-loop logs. Confirm existing safe configs still validate and limit errors name their bound. | Pending bench |
| ccp-gate-cal-page (#46) | Safety fix (Jan, 2026-11-23) | `SELECT_CAL_PAGE` and `SET_S_STATUS` refused when `allow_write: false` (narrower TX). | On the bench BMS config, confirm DAQ read with `allow_write: true` still works end to end; with `false`, confirm raw `SET_S_STATUS` (including STORE/RESUME) and `select_cal_page` are refused; with `true`, confirm `select_cal_page` is accepted. | |
| P3b-sd_logger | P3 step 2 | Five `new (std::nothrow)` allocations → RAMAllocator PREFER_INTERNAL (record ring, text ring, writer block, clock-tail scanner, collection serve block); same sizes and lifetimes, same region on the C6 (no PSRAM). On exhaustion the existing nullptr path now runs instead of an abort. | Compare heap free and largest block after setup and under load vs reference; decoded files identical; one rotation + collection run clean. Allocation failure is outside the design envelope (F-069): no allocation-failure checks or fault injection. | |
| P4 | P4 | Commander timing after namespace/file/role renames and constant conversion; intended wire behavior unchanged, with no new low-level RX/TX/event-task log calls at DEBUG. | Compare break length (half-baud 0x00), sync/PID order, 20 ms TX completion timeout, schedule cadence/jitter, idle gate and inter-byte windows against reference at DEBUG; repeat during main-loop stalls. | |
| P4 | P4 | Responder RX-to-TX path after namespace/file/role renames; intended response timing and payloads unchanged, with no new low-level RX/TX/event-task log calls at DEBUG. | Compare first-response-byte latency, response window, payload/checksum, length-hint and timeout finalization, echo/collision and framing recovery against reference at DEBUG. | |
| P4 | P4 | Listener RX path after namespace/file/role renames and constant conversion; intended passive behavior unchanged, with no new low-level RX/TX/event-task log calls at DEBUG. | Confirm zero TX; compare decoded IDs/data/checksums, inter-byte finalization, hardware-break/error resynchronization and reboot-on-busy-bus recovery against reference at DEBUG. | |
| P4 | P4 | The six existing low-level ERROR calls now route through ESPHome instead of IDF. All 28 former W/I/D calls are VERBOSE, compiled out at DEBUG; no dump/action exceptions. VERBOSE diagnosis deliberately adds logging cost. | At DEBUG, confirm no new low-level diagnostics during RX/TX/event-task traffic and no timing/counter regression; exercise existing initialization-error paths and compare reporting through ESPHome. Record any timing impact separately when explicitly enabling VERBOSE diagnosis. | |
| P4 | P4 | YAML modes normalize old spellings with warnings; commander_requests keeps the released sensor spelling as an alias. | Build reference/new firmware from unchanged bench YAML; confirm mode/TX conditions, counters, sensor totals and self-test outcome match. Schema/codegen equivalence is also covered by pytest. | |
| P6 | P6 | Explicit ESP32/ESP-IDF schema guards reject unsupported platform/framework combinations earlier. Existing supported configs and generated runtime code must remain equivalent; can_gateway retains V27 C5 rejection and sd_logger retains C6-only support. | Build unchanged supported bench YAML on reference/new firmware and run selftest/verify; schema rejection tests and old-to-new codegen comparison cover config behavior outside the bench. | |
| P9 harness | P9 | Bench-only retained setup heap snapshot and existing CPU/task/loop probes add RAM and sampling cost; separate runtime_stats images add per-dispatch timer reads. No component or TX-default changes. | Same frozen YAML at cb0db60/HEAD; gate images omit runtime_stats; compare separate profiles and setup/load heap. Hashed 3203D raw blocks via pico-bench x86 helper and stdlib LIN/CAN/forward analysis supply wire evidence (P9-RUNBOOK.md); compare with max(2 sample intervals, 5%) provisional tolerance and independent protocol/error hard limits. Current esp_timing excludes the IRAM RX/forward callbacks on both refs, so true ISR-entry→forward-call latency and unprinted tracker diagnostics remain REVIEW pending safe instrumentation; wire latency includes arbitration/queueing. Traced images never supply the laps/s gate. | Pending bench; no measurements claimed. |

**Done:** every row is checked off, with no regression against the reference
outside what the rows allow.

## Recurring

- **esphome pin:** one PR per esphome release. Bump `requirements_test.txt`,
  run the full matrix, then re-read the upstream sources above and update the
  tool pins (`requirements_lint.txt`, `.pre-commit-config.yaml`) to match.

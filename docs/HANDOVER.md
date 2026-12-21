# Handover — focus and bench state

This file holds the current focus (§0) and the bench state a fresh session needs
before touching the rig. Everything else has a home of its own:

- **Open work** is in [GitHub issues](https://github.com/kipp-ing/ESPCars/issues),
  labelled per component and `bench-pending` where a bench run is owed.
- **The bench contract with esp_timing** (one shared rig, per-board lock) is in
  [`PLAN-robustness.md`](PLAN-robustness.md). That push is closed as the focus since
  2026-12-08; its open packages remain issues.
- **The binding cast, topology and gate contract** is
  [`../tests/hil/HIL.md`](../tests/hil/HIL.md); this page is its summary.

Closed milestones are deleted, not archived. Git history keeps them: this file
at `0ace418` has the old work queue and the 2026-07 `can_gateway` findings
ledger, and the retired three-C6 ring's configs and measurements are there too.

## 0. Next session: on the M3 Ultra. Move the bench host first, then rebuild `can_gateway` with esp_timing

Jan, 2026-12-08: "ich brauche robuste schnelle Treiber. da sind wir noch nicht. wir
zäumen das nicht von hinten auf. für das nächste Handover picken wir uns einen Treiber
und optimieren den von Grund auf. mit esp_timing. inkl. heap und timing und effizienzen."
The next session starts on the new host, an M3 Ultra.

### 0.1 Move the bench host first, before any gate

The rig and everything that refers to the old host move together. Work through this
list and fix what breaks. Record what changed here and in `tests/hil/HIL.md`.

1. **Claude Code state** (not in this repo; copy it from the old host):
   - `~/.claude/CLAUDE.md`
   - `~/.claude/hooks/`: `block-fable.sh`, `block-steuerdaten.sh`, `worktrees.py`
   - the hook wiring in `~/.claude/settings.json`
   - this project's memory, `~/.claude/projects/-Users-jan-dev-repos-ESPCars/memory/`.
     The directory name encodes the repo path: keep the clone at
     `/Users/jan/dev/repos/ESPCars`, or rename the directory to match the new path.
2. **Repos and tools.**
   - Clone ESPCars, then `.venv` with the pinned requirements
     (`pip install -r requirements_test.txt -r requirements_lint.txt`).
   - `gh auth`, the Codex CLI, and git identity `kipp-ing`.
   - Worktrees live in `~/dev/worktrees/ESPCars/<name>` (hook).
3. **usb_pd fork, hard-coded path.** `tests/hil/cyan_power.yaml:4` pins
   `/Users/jan/dev/repos/esphome-usb-pd/esphome/components`. Clone the fork at that
   path, or do [#95](https://github.com/kipp-ing/ESPCars/issues/95) (E16: an env var)
   now. Until #95 is done, CI compiles `ring-yellow` and `ring-purple` only.
4. **Shared bench lock and esp_timing.**
   - `~/.local/state/kipp-bench/` holds `bench.lock`, its `.mutex` and the read-only
     clone `esp_timing-ro`.
   - The lock is shared with the esp_timing session (esp-timing-38), so both sessions
     move together. Re-create the clone at the current pin (§0.3) with its
     `sh scripts/setup-bench.sh`.
   - Tell esp_timing the new host via #96.
5. **USB topology. Done 2026-12-10: identity is MAC only.** Hub ports move with
   every replug (Cyan/Yellow swapped, Purple moved hubs on 2026-12-10), so no
   script keys on a hub prefix any more: native-USB boards by descriptor MAC,
   Purple by his single CP2102 candidate plus an esptool chip-MAC read.
6. **Re-test [#164](https://github.com/kipp-ing/ESPCars/issues/164)** (opening a
   console reboots the board). It may behave differently on another host's USB stack.
7. **Prove the move with one routine gate. Done 2026-12-08: ALL GREEN on the Ultra**
   (§1). Steps 1–3, 5 and 7 are done (the usb_pd fork was restored from a bundle at
   `1ce10ee26`; it is on no remote). Step 4 is done except the #96 note. #95 and #164
   stay open.

### 0.2 `can_gateway` from the ground up

**Driver:** `can_gateway`. It is the hot path of every lap, and isotp, uds, ccp and the
sd_logger tap all ride on it. The order after it stays: `linbus`, `isotp`, `ccp`,
`uds`, `portal`, `sd_logger` last (on Yellow's card since 2026-12-19). The next driver
starts only after the previous one merges. **ESPCars optimizes drivers, not tooling.**
esp_timing is a black box here: tool friction goes to its session as an exact error
message in [#96](https://github.com/kipp-ing/ESPCars/issues/96).

**Status 2026-12-11 (train w3, #249 merged):** steps 2 and 3 below and the first loop lever are in main.
- Spec re-pin (#245).
- Latency endpoints `cg_fwd` (index 0) and `cg_obs` (index 1) plus memory marks (#244).
- The RX ISR wakes the loop for observed frames (#248): Yellow `cg_obs` p50 ≤8.2 ms → ≤14 µs.
- **2026-12-13 (train w4, #252 merged):** #246 is closed. No `can_gateway` ISR path calls into flash any more
  (bench ELFs had 4/3/2 such calls, now 0). CI runs `script/isr_flash_calls.py` on the bench ELFs. The guarantee
  holds at -Os and -O2. -O0 debug builds are outside it, because libstdc++ atomics and core `wake_loop_isrsafe()`
  stay out of line there. Gate ALL GREEN, 8.3 laps/s.
- **2026-12-13 (loop profile, #243):** an A/B run showed that the long loop passes are the periodic stats logging.
  Over USB-Serial-JTAG each byte costs about 6–7 µs, written synchronously. Yellow's `cg_fwd` tail
  (max ~3.4–3.7 ms) persists with the stats off, so it is bus queuing.
- **2026-12-13 (train w5, #256, closes #254):** linbus has `statistics: log_interval` (default 60 s; rig YAMLs
  set 10 s). The LIN and CAN statistics are one line each, and can_gateway emits at most one statistics line per
  loop pass. Loop max: Cyan 15.3 → 5.7 ms, Yellow 3.7 → 1.7 ms. Gate ALL GREEN, 17.2 laps/s.
  Cyan's remaining 5.7 ms pass is the LIN line plus one CAN port line falling into the same pass.

- **2026-12-14 (train w6, #260, closes #258):** per-port `tx_order: fifo | priority` (default `fifo`; rig YAMLs
  use `priority`). At most one frame per port sits in the driver; the rest are ordered by arbitration rank. Switch-off
  and bus-off drop the held frames. Yellow `cg_fwd`: p99 ≤2048 → ≤1920 µs, max 2792 → 3417 µs (high-priority IDs
  overtake the token). At full load the throughput is unchanged (97.1 % TX bus load in both modes). Gate ALL GREEN, 7.8 laps/s
  (final gate after #261; an earlier run's 17.8 was an outlier, the rig's usual rate is 6–9 laps/s).
  Whether `priority` becomes the default is still open and needs more bench data (per-ID `cg_fwd`).

- **2026-12-14 (heap/quality push, H1/H2/Q1):** static heap sweep refreshed on #64 (no allocation reachable
  from ISR/IRAM). The esp_timing untraced memory gauge gives the first heap/stack baseline (#118, #120). The heap
  is flat over a 1 h soak at 80 % load on all three boards; the linbus task peaks at about 700 B of its 4096 B
  stack. The baseline memory.json files live outside the repo. Silent-failure review filed as #264, #265, #266.
- **2026-12-15 (train w7, #271):** heap churn fixes (#64: ccp, the `play()` copies in linbus and sd_logger, sd_logger
  paths, portal headers) and the three Q1 blockers (#264 ccp `read_memory` callback, #265 stale UDS value after
  an on-demand read, #266 `#drop` durability). Gate ALL GREEN, 8.3 laps/s. The memory gauge is unchanged
  against the baseline. Next in this push: Q2, tests for the untested error paths in the coverage report.
- **2026-12-15 (train w8, #277, Q2):** 78 host tests for untested error paths in portal, sd_logger, can_gateway,
  linbus, ccp, isotp and uds (tests only). They reproduced defects that are recorded in #264, #265 and #266.
- **2026-12-15 (train w9, #281):** fixes for the important ones: a portal action dispatched from a stale body
  after an aborted upload, a uds P2* deadline shortened by a reassembly, and sd_logger scan errors and a failed
  `confine_format` (both now enter recovery). Gate ALL GREEN twice. The same images gave 5.6 and 17.8 laps/s
  (#282), so the lap rate is not a regression signal. Still open: #264 B2/I1-I3, #265 P2/P3, #266 findings 4 on.
- **2026-12-15 (#282, branch `hil/ring-rtt`):** Purple echoes a new CAN token at once; Cyan logs the cumulative CAN
  round-trip time every 10 s. With the standard `ring-*` images, `verify.py` gates Cyan on the last `RING rtt` line with at least one sample,
  mean ≤ 3900 µs, p99 ≤ 8500 µs, and zero lost tokens after the #247 re-baseline. Laps/s is for orientation.
- **2026-12-16 (#247, `can_gateway/cyclic-scheduler`):** Yellow's `id_timings` measured Cyan's cyclic periods at
  4.00 and 10.00 ms. Cyan's task CPU (`cpu_stats`) rose from 5.3% to 9.4% with 2.8× as many frames and scheduler
  wakes. Seven 90 s runs gave mean RTT 3046–3549 µs (average 3320 µs), p99 5700–7460 µs, min 2043–2072 µs
  (unchanged), and zero lost tokens. Run-to-run spread grew from about ±2% to ±5%, and the reliably detectable
  slowdown grew from about 10% to about 20%.
- **2026-12-17 (linbus round, branch `linbus/optimize`):** the second driver, after `can_gateway`. The endpoints
  `lin_rsp` (2) and `lin_obs` (3) are in. On Cyan, `lin_obs` p50 went from 6.7–10.2 ms to 72–88 µs: an accepted
  observed frame now wakes the loop. `lin_rsp` is unchanged at the wire floor (min about 2.65 ms, 2604 µs is the
  4-byte response). Every linbus data-lock wait is bounded and counted (`lock_timeouts`). The response budget is
  anchored at the PID's arrival. RX drains the whole ring buffer on every DATA event. The `lin_uart_evt` stack
  stays at 4096 B because IDF UART error paths log on that task. The heap is flat over a 1 h Cyan soak. The CAN
  RTT mean rose by about 12 % with the observe-path change; dropping the wake did not undo it (spread 2971–3819 µs,
  all gates green). #295 later showed this to be inside the per-boot spread, not a slowdown.
- **2026-12-18 (#295, branch `rtt/layout`):** the CAN RTT does not depend on code layout. A 3 KB layout shift on
  Cyan moved nothing, and C6 cache line fills cost 20–50 per round trip. The RTT mean varies about 400 µs from
  boot to boot with identical images, so one A/B pair cannot resolve ±10 %; compare 8 boots per side. The split
  packages (`rtt-split-cyan`, `rtt-echo-purple`) show the code-side parts: Cyan's loop wait is about 40 µs and
  Purple's echo about 700 µs (floor about 420 µs). Both are steady per boot. The spread sits in bus queuing behind the
  8-byte load frames. Purple's own load phase is ruled out; the LIN-schedule phase is untested (#295). #293 was
  measured this way: no RTT penalty (mean −110 µs, not significant). #296: an IRAM→flash call on Purple's TWAI
  path.
- **2026-12-18 (isotp round, branch `isotp/optimize`):** the third driver. Diag bench: Cyan tester, Yellow simulated
  ECU on segA (`diag-cyan`, `diag-yellow`; endpoints `itp_fc`/`itp_msg` on Cyan, `itp_cf`/`itp_xfer` on Yellow). The
  loop now wakes after an accepted CTS or send() and when the STmin hold ends (one-shot esp_timer). Reply RTT at
  STmin 0: 7 B 26.6 → 1.9 ms, 62 B 54.3 → 15.4 ms, 180 B 127.5 → 43.3 ms, which is the bus floor with the ring
  load (Yellow `itp_cf` 15–17.6 ms → 17.5–44 µs). At STmin 1 ms: 180 B 345 → 54.5 ms. YAML `on_message`/`on_error`
  run from isotp's loop, no longer inside the CAN drain (#124 R4). Also `max_wait_frames` (N_WFTmax), refusing sends
  on listen-only ports, `sends_refused`. The esp_timer costs 5.2 kB heap in an image without Wi-Fi; the
  scheduler alternative was 34 % slower (ARCHITECTURE). `script/hil/isotp_p9.py` covers #142's isotp rows (19/19).
  Found on the way: #298 (a port stays mute after a bus-off that recovers during setup).
- **2026-12-18 (uds round, #302):** the fourth driver, on the diag bench. The scheduler went from 57 to 417 DIDs/s,
  and `uds_gap` from 15 ms to 32 µs. Root cause: ESPHome's `disable_component_loop_()` reorders the looping
  components, so uds no longer relies on loop order. It wakes the loop from callback-context completions and at
  the next due time (U1, U2). `script/hil/uds_p9.py` covers #144. A capture with lost console lines (USB-Serial-JTAG)
  is a rerun, not a firmware fault. Open from the round: #303.
- **2026-12-19 (sd_logger round, branch `sd/optimize`):** on Yellow (C5) with a card; endpoints `sd_rec` (sampled
  from the tap ISR) and `sd_wr`. The writer runs at loop priority and writes ≥ 8 sectors or 100 ms per batch:
  ring load `sd_wr` max 148 → 14.8 ms, `cg_obs` max 137 → 1.6 ms, writes 6128 → 2216 per 5 min, 0 drops at
  1116 rec/s under stress. Stats line gains `tap_hw`/`ring_hw`. C5 RAM: SDSPI trace 16 slots by default (−28 KB
  with the server), FAT sectors 512 B by default. WiFi collection on the C5 stalled on heap (~22 KB free under
  load); capped WiFi buffers plus WiFi/lwIP out of IRAM give +18 KB with no throughput loss, so the WiFi bench
  image keeps the default ring (chunk pull ~560 KB/s; C6 same setup 124 KB free). Boot recovery now removes a
  headerless `.LOG` instead of sealing it. `script/hil/sd_check.py` runs F2c/OTA/clock/collection end to end (two
  clean campaigns). Measurements in `sdlog-collection-design.md` §9 item 5.
- **2026-12-20 (sd_logger full load, branch `sd/full-load`):** full load is 500 kbit at 90 % on both segments
  (`load-*.yaml`, ~8000 rec/s into Yellow). WiFi collection works there with 0 new drops; pull 270–330 KB/s; heap
  46–49 KB under load, 26.8 KB minimum during a pull. Task CPU: writer ~24–28 %, httpd 16–24 % + wifi 8–11 % + lwIP
  6–8 % during a pull; ISR share unmeasured (esp_timing build fails, REQ-ESPCARS-8 item 5 in #96). A full card no
  longer stops logging when retention is on (#306): retention at mount, ENOSPC → discard and retry, else a visible
  hold. `serve: true` sets the WiFi heap options at codegen (SDL-V36). One ring instead of two: dropped (no RAM
  gain, tap task 3 % CPU). Open: writer pass gap up to 578 ms vs ~510 ms buffer reserve; status during a pull
  (#304); retention-off full card stops serving (#307).
- **2026-12-21 (C5 PSRAM round, #310):** Yellow has 8 MB in-package PSRAM. With guaranteed `psram:` sd_logger puts
  its record ring there; min free internal heap during a full-load pull 13–29 → 70–74 KB, pull rate unchanged
  within the session spread. Measured and left internal: task stacks (SDSPI buffers on a PSRAM stack bounce per
  SPI transaction: −30..40 %, writer saturated) and WiFi/lwIP (−22..24 %). Yellow flash now QIO + generic driver
  (QIO alone +25 %). 120 MHz flash/PSRAM +16 % but tuned once at boot with no temperature re-tuning: opt-in.

Baseline numbers and the ranked candidates are in [#243](https://github.com/kipp-ing/ESPCars/issues/243).

**Before any code change:**

1. **Targets, agreed with Jan in chat.** "Robust and fast" needs numbers to be
   checkable. Proposed axes:
   - RX ISR → forward latency (p50/p99, from the REQ-5 endpoints);
   - zero heap allocation at runtime;
   - stack headroom per task;
   - drops and sheds under load;
   - CAN round-trip time on the ring (`RING rtt` p50/p99, #282), not laps/s.
2. **Spec re-pin for this driver only** (E15). Bring `docs/can_gateway-spec.md` and
   ARCHITECTURE's can_gateway rows to HEAD, so the tests and cites describe the code
   being rebuilt. The cites drifted in waves 1 and 2, for example the TX-gate-matrix
   rows (e)–(l) `inject` cite.
3. **Memory marks:** phase marks under `#ifdef ESPT_MEMORY_GAUGE` (§0.3).
4. **Baseline (M3 [#120](https://github.com/kipp-ing/ESPCars/issues/120), this driver only):**
   - the esp_timing ladder plus the memory gauge on the ring boards;
   - `verify.py` RTT line (#282);
   - all recorded with the esp_timing SHA.

   Raw captures stay outside the repo; PR bodies quote only the numbers.
5. **Draft [#26](https://github.com/kipp-ing/ESPCars/pull/26)** (TX-idle suppression,
   hardware filter offload, episode warnings): take its ideas into the plan or close it.
   Its worktree `.claude/worktrees/perf-gateway-idle-notify` is on the old host only.
6. **Open rate question [#89](https://github.com/kipp-ing/ESPCars/issues/89):** the
   rig v2 lap rate is below the retired firmware's, but it is bound to the 50 ms timer
   phases ([#282](https://github.com/kipp-ing/ESPCars/issues/282)); compare round-trip
   times, not lap rates.

**Loop:**
1. Take the largest cost in the profile.
2. Make one change, with host tests and a compile.
3. Review it: one reviewer, or two for a TX path or a changed default.
4. Re-measure with the same commands.
5. Merge only with `verify.py` exit 0 and the measured delta in the PR.

Repeat while the profile still shows a clear cost. Plan the whole rebuild first, with
multiple agents; Codex implements and Claude orchestrates, reviews and runs the gates.

### 0.3 esp_timing: the reference, as of 2026-12-08

- **esp_timing is the timing reference** (Jan, 2026-12-08). A scope or other hardware
  measurement is planned only after esp_timing explicitly declines a question (a
  REQ in #96).
- **Pin.** The read-only clone is pinned at `3c6eab53` (2026-12-11). It fixes both #96
  overlay bugs: traced overlays compile, and `--untraced` runs on Purple.
  Invoke it as `<clone>/.venv/bin/python <clone>/scripts/esp_timing.py profile <absolute yaml> …`.
- **Routine ladder.** Three `profile` runs:
  1. `--untraced`;
  2. `--component C --aggregate --lean --baseline <untraced dir>`;
  3. `--component C --lean`.

  Every run takes `--board <MAC>` (Purple also `--port <CP2102 port>`),
  `--esphome 'sh <clone>/scripts/esphome.sh'` (an absolute path) and a fresh `--out`
  dir outside the repo.
- **Memory gauge (REQ-3, done, [#118](https://github.com/kipp-ing/ESPCars/issues/118)).**
  - Mark phases with `esphome::loop_metrics::memory_mark("name")` under
    `#ifdef ESPT_MEMORY_GAUGE`. A name is a literal matching `[A-Za-z0-9_.-]{1,24}`,
    at most 32 marks.
  - Run `profile <yaml> --untraced --memory-tasks loopTask <tasks…> --board <MAC> …
    --until <end line> --out <dir> [--memory-baseline base/memory.json]`.
  - It writes `<dir>/memory.json` with free, min_free and largest block per mark, plus
    the stack high-water per task.
  - The gate policy breaches at min_free −1024 B, largest −2048 B and stack −128 B.
    Exit codes: 4 breach, 5 not comparable, 3 end row missing.
  - Classic ESP32 runs `--untraced` with `--port <CP2102>` plus `--board <chip MAC>` (first run in #96, 2026-12-11).
- **Latency endpoints (REQ-5, done, [#121](https://github.com/kipp-ing/ESPCars/issues/121)).**
  This is how the TWAI RX ISR → forward path gets timed.
  - Under `#ifdef ESPT_LATENCY`, call
    `esphome::loop_metrics::latency_start(0, key)` in the RX ISR (IRAM-safe: no flash,
    lock or alloc) and `latency_end(0, key)` in the forward path. Use a sequence
    counter as the key.
  - Run `profile <yaml> --untraced --latency rx_to_forward [--memory-tasks …] … --until
    ESPT_DIAG_END --out <dir>`. Timing, heap and stack come in one run.
  - It writes `<dir>/latency.json` with count, min/p50/p99/max µs, lost, unmatched and
    hook_ns. The percentiles are bucket upper edges, at most 12.5 % high. On the C6/C5
    the clock is the cycle counter; on Purple (classic ESP32) it is esp_timer at 1 µs.
  - The hook costs about 0.8 µs per pair on the C6. Subtract it, or report it next to
    every number.
  - `--latency` names bind to endpoint indices in order: can_gateway needs `--latency cg_fwd cg_obs`.
    Naming only `cg_obs` labels index 0 and reports count 0.
- **REQ-7 (wire-to-wire observer) is parked.** Jan doesn't need an end-to-end latency.
- **Run esp_timing inside `bench_lock.py run`.** It honours our lock (`BENCH_LOCK_TOKEN`).
- **Clean up and reflash after each run.** Delete the `<stem>.untraced.yaml` /
  `<stem>.profile.yaml` files it writes beside the YAML. Reflash the ring before
  `verify.py`.

### 0.4 How we work (decided 2026-12-08)

- **Train PRs** (`docs/CONVENTIONS.md`, #241):
  - Component PRs go into `train/<wave>`, get the fast CI tier, and are reviewed there.
  - One train PR into main gets the full CI and the bench gate (`verify.py` exit 0,
    result posted on it).
  - `Closes #N` lines go in the train PR body.
  - Libfuzzer and coverage run nightly.
- **Bench gate budget:** 15 min, capped at 30.
  - Build outside the lock; the lock covers upload and verify only.
  - No routine selftest or settle run; selftest diagnoses a red gate.
  - Measured on 2026-12-08: 76–78 s under the lock.
- **Robustness push waves 1 and 2 are merged**: 11 PRs, 19 issues closed. Still open
  from them:
  - [#132](https://github.com/kipp-ing/ESPCars/issues/132): H1, including the bench
    check of bus-off recovery via WARNING/PASSIVE;
  - [#233](https://github.com/kipp-ing/ESPCars/issues/233): uds config-time refusal;
  - [#196](https://github.com/kipp-ing/ESPCars/issues/196): tracking.

  The small leftovers (#106/#107/#108, #177, #95, the Q6 C rows) are not on the
  critical path. Do #95 during the move.

## 1. State (2026-12-08, M3 Ultra)

- **The bench is green on the new host.** The first routine gate on the Ultra
  (main `81258f2` plus the hub-prefix change) was ALL GREEN:
  - 375 laps in 45 s (lap rates are timer-phase bound, #282);
  - LIN 4.0 % / 2.4 % lost, within the 10 % budget;
  - Cyan's `rail_ok` passed; Purple's chip MAC read back `94:B9:7E:E4:80:C0`;
  - 74 s under the lock, compile outside it 3 min 17 s cold.

  The ring boards run those `ring-*` images. The last gate on the old host
  (`train/w2` `e6d34db`) was green too.
  - The accepted rig v2 state (2026-12-06) is 125 kbit/s, zero errors and LIN within
    the 10 % fault budget. The performance figure is the CAN round-trip time
    (`RING rtt`, µs); its baseline comes from the run-to-run spread (#282).
- **Opening a bench console reboots the board**
  ([#164](https://github.com/kipp-ing/ESPCars/issues/164)). It shows as
  `rst:0x15` on the C5/C6 and as `POWERON_RESET` on Purple. A bench step that depends
  on uptime or on state since boot must keep one capture open from the flash on.
  Re-test it on the Ultra.
- **The C5 is still rejected by default.** Yellow builds only with the
  bench-only `allow_unverified_hal: true`; the silicon gate C2 and the enable
  step C3 are [#70](https://github.com/kipp-ing/ESPCars/issues/70).
- **Yellow (C5) carries the bench SD card** (SCK 6, MOSI 7, MISO 5, CS 23, 20 MHz):
  `ring-yellow-sd.yaml` is the gate image, `ring-yellow-sd-wifi.yaml` +
  `script/hil/sd_check.py` the WiFi/collection campaign (HIL.md). Cyan also takes a
  card on GPIO21/22/20/15, which are its USB-PD pins: comparison runs only, without
  `cyan_power`, then reflash `ring-cyan`.
- `verify.py` refuses unless this held session flashed all three matching
  `ring-*.yaml` or all three matching `ring-perf-*.yaml` images. Nobody restores
  images on handback: the shared lock's `left` map reports what the previous holder
  left. Bench lock acceptance B1–B3 (#100) is still owed by the orchestrator.

## 2. Cast

| board | chip, MAC | role on the rig |
|---|---|---|
| **Mr. Cyan** | C6, `A0:F2:62:45:E0:C0` | node 0: bus0 GPIO2/3, bus1 GPIO10/11, LIN master; negotiates the rig's 12 V over USB-PD |
| **Mr. Yellow** | C5 (OBDC5 sample 2), `14:C1:9F:8B:24:FC` | node 1: `can_gateway` can1 (RX GPIO0 / TX GPIO8) → can2 (RX GPIO12 / TX GPIO11); USB-powered only, so its `rail` gate is n/a |
| **Mr. Purple** | classic ESP32, `94:B9:7E:E4:80:C0` | node 3: native TWAI RX GPIO25 / TX GPIO26, MCP2515 CS GPIO5 at 16 MHz, lin0 slave; CP2102 serial `0001` is only a candidate, confirm the chip MAC |
| Mr. White, timing-c5, timing-c6 | S3 `DC:54:75:E1:B2:8C`, C5 `14:C1:9F:8B:24:DC`, C6 `AC:EB:E6:D4:00:CC` | esp_timing's tool boards: `ports.py` refuses them; never flash or reset |
| front hub (not on the Ultra yet; was `2-1.4.4.2.*`) | `F0:F5:BD:0E:DD:50`, `20:6E:F1:0A:D1:E0` | foreign: never flash or reset |

The rig hub is `5-1.*` on the M3 Ultra (Purple `.1`, Yellow `.2`, Cyan `.3`). timing-c5 differs from Yellow only in the last MAC byte.

## 3. Topology

Three two-node segments at 125 kbit/s, each terminated at both ends (Yellow's
CAN1 has `R_BIAS1` DNP and needs an external 120 Ω). Beacon ID =
`0x0C0 + node*2 + bus`; node 2 is reserved.

```text
segA: Cyan.bus0   ===== Yellow.bus0 (can1)
segB: Yellow.bus1 ===== Purple.bus0 (native TWAI)
segC: Purple.bus1 ===== Cyan.bus1   (MCP2515 -> C6)
LIN:  Cyan master ----- Purple lin0 slave, 19200 baud
token: Cyan.bus0 -> Yellow can_gateway -> segB -> Purple TWAI rx
       -> MCP2515 tx -> segC -> Cyan.bus1 rx, plus the LIN echo = lap closed
```

## 4. Crib

```bash
.venv/bin/python script/hil/ports.py --json          # passive MAC inventory
.venv/bin/python script/hil/bench_lock.py status
for b in cyan yellow purple; do .venv/bin/esphome compile tests/hil/ring-$b.yaml & done; wait   # outside the lock
.venv/bin/python script/hil/bench_lock.py run --purpose "gate" cyan yellow purple -- sh -c '
  script/hil/flash.sh &&
  .venv/bin/python script/hil/verify.py --seconds 45 --min-laps 75
'
# Diagnosis, only when verify is NOT GREEN (selftest flashes its own images):
.venv/bin/python script/hil/bench_lock.py run --purpose "diagnose" cyan yellow purple -- sh -c '
  .venv/bin/python script/hil/selftest.py &&
  .venv/bin/python script/hil/topology.py \
    --expect cyan.bus0=yellow.bus0 --expect yellow.bus1=purple.bus0 --expect purple.bus1=cyan.bus1
'
```

- Cyan's measured `rail` gate must pass before any CAN result means anything.
  Its USB-PD contract survives a reflash or reset, not a USB replug or a source
  reset.
- Never infer a wiring fault from symptoms: an unpowered transceiver
  reproduces every one of them. Read the selftest report; it refuses a wiring
  verdict for a port whose transceiver gate failed.
- Hygiene traps that have each cost a session are in
  [`../tests/hil/HIL.md`](../tests/hil/HIL.md) (bench hygiene).

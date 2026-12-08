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

## 0. Next session: optimize the drivers with esp_timing, one at a time

Decided by Jan on 2026-12-08. **This repo optimizes ESPCars only.** esp_timing is a
separate repo and a black-box measuring tool here: we use what it offers to make our
drivers better, we never develop it, and tool friction goes to the esp_timing session
as an exact error message ([#96](https://github.com/kipp-ing/ESPCars/issues/96)).
Before any tooling work, name the driver it improves and when; without an answer, skip it.

**Order, one driver at a time, with the next driver starting only after the previous one merges:**

1. `can_gateway`: the hot path of every lap. Its rate (8.3 laps/s) is below the retired
   firmware's, and the reason is still open
   ([#89](https://github.com/kipp-ing/ESPCars/issues/89)).
2. `linbus`
3. `isotp`
4. `ccp`
5. `uds`
6. `portal`
7. `sd_logger` last: no SD-capable board is on the rig (§1).

**Loop per driver**, kept lean, with the review depth matched to the risk:

1. **Baseline:**
   - Run esp_timing's routine ladder on the driver's ring board under one
     `bench_lock.py run` session (crib below), and record `verify.py` laps/s.
   - Raw captures stay outside the repo; PR bodies quote only the numbers and the
     esp_timing SHA.
2. Pick the **one largest cost** in the component profile, and open or name its issue.
3. Make one change, with host tests (`make -C tests/host`, compile).
   - Review by one reviewer; a TX path or a changed default needs two.
4. Re-measure with the same commands. Merge only with `verify.py` exit 0 and the measured delta in the PR.
5. Repeat while the profile still shows a clear cost, then move to the next driver.

**esp_timing, as used today** (pin `045522a6`; esp_timing names any newer pin in #96):

- ESPCars keeps its own read-only clone at `~/.local/state/kipp-bench/esp_timing-ro`.
  It is detached at the pin and set up with its `sh scripts/setup-bench.sh`. Never
  commit there, and never touch the esp_timing dev checkout.
- The routine ladder is three `profile` runs: `--untraced`, then
  `--component C --aggregate --lean --baseline <untraced dir>`, then
  `--component C --lean`. Every run also takes `--board <MAC>` (Purple also
  `--port <CP2102 port>`), `--esphome 'sh <clone>/scripts/esphome.sh'` (an absolute
  path, because esp_timing splits it without a shell) and a new `--out` dir outside
  the repo.
- esp_timing honours our lock. Run it inside `bench_lock.py run`, which exports
  `BENCH_LOCK_TOKEN`. While an `esp_timing/…` entry is held, every board refuses.
- esp_timing writes `<yaml stem>.untraced.yaml` / `<yaml stem>.profile.yaml` beside
  the YAML. Delete them, or move them out of the repo, after each run.
- After a timing run, reflash the ring (`script/hil/flash.sh`) before `verify.py`.
- Known limits: IRAM callbacks are not instrumented (TWAI RX ISR → forward latency
  waits on esp_timing REQ-5, [#121](https://github.com/kipp-ing/ESPCars/issues/121)).
  Heap and stack per phase come with esp_timing REQ-3
  ([#118](https://github.com/kipp-ing/ESPCars/issues/118)), which is in progress there.

**Left from the robustness push** (tracking: [#196](https://github.com/kipp-ing/ESPCars/issues/196);
Jan decided E1–E16 on 2026-12-08, which settle the open N items).

**Bench gates run as trains** (Jan, 2026-12-08: budget 15 min per gate, cap 30):
the ready PRs of a wave are merged in order onto one `train/<wave>` branch, which
gets one routine gate (crib §4). On green they merge in that order, and main's tree
must equal the verified tree. Bisect along PR boundaries only when red. No routine
selftest or settle run: selftest is the diagnosis for a red gate.

- **Wave 1: merged 2026-12-08.** #222 linbus, #224 ccp, #225 isotp, #223 can_gateway.
  The `train/w1` gate was green: 375 laps in 45 s (8.3/s), LIN 3.0 % / 2.0 %. It took
  76 s under the lock. #225's CF-spacing measurement moved to #142 (H1).
- **Wave 2: merged 2026-12-08.** #236 linbus, #232 isotp, #238 ccp, #234 uds,
  #235 portal, #239 can_gateway, #237 sd_logger. They close 19 issues (E1–E16 in #196).
  The `train/w2` gate was green: 400 laps (8.9/s), LIN 4.2 % / 3.8 %. It took 78 s
  under the lock plus 152 s cold build outside. Main's tree equals `train/w2`.
  Still open from it:
  - #173 scope measurement;
  - #233 (uds config-time refusal of session groups);
  - #132 bench check of the can_gateway bus-off WARNING/PASSIVE recovery.
- Next:
  - #226 docs (#240);
  - the fillers #106/#107/#108, #177, #95 (E16), Q6 C rows;
  - the spec and cite re-pin (E15);
  - phase 3 driver optimization with esp_timing, can_gateway first. esp_timing
    REQ-ESPCARS-3 (#118, memory gauge per phase) is ready for it; report the first
    Purple run in #96.
- H1 (#132, #140–#145) is off the critical path: a separate session, no merge waits on it.

## 1. State (2026-12-08)

- **The bench is blocked: no 12 V.** On 2026-12-08 at 07:45 the gate on main
  `6e7cdda` failed at `rail`: Cyan read 2.55 V and Purple 4.36 V.
  - Cyan's console shows the FUSB302 alive (`usb_pd: ev=fusb.id id=0x81`) and then
    `ev=vbus on=false`. The rear USB-C PD source delivers no VBUS at all; a lost
    contract would still show 5 V.
  - Restore the source first, then rerun the crib below. No CAN reading was taken,
    and no wiring verdict was given.
  - The ring boards are on the quiet selftest images.
- **The last green gate** ran on 2026-12-07 at the A5 head (#165, cb2c88c):
  `verify.py --seconds 45 --min-laps 75` was ALL GREEN at about 8.9 laps/s, LIN
  2.5 % / 2.4 % lost, with Cyan's rail at 11.89 V.
  - The accepted baseline (2026-12-06) is **8.3 laps/s** at 125 kbit/s, with zero
    errors and LIN within the 10 % fault budget.
- **Opening a bench console reboots the board**
  ([#164](https://github.com/kipp-ing/ESPCars/issues/164)). It shows as
  `rst:0x15` on the C5/C6 and as `POWERON_RESET` on Purple. A bench step that depends
  on uptime or on state since boot must keep one capture open from the flash on.
  A second capture in the middle of the window restarts the board.
- **The C5 is still rejected by default.** Yellow builds only with the
  bench-only `allow_unverified_hal: true`; the silicon gate C2 and the enable
  step C3 are [#70](https://github.com/kipp-ing/ESPCars/issues/70).
- **No SD-capable board is on the rig.** Cyan's GPIO0/21/22 belong to its
  USB-PD sink, so every `sd_logger` bench item waits for one (issues labelled
  `sd_logger` + `bench-pending`).
- `verify.py` refuses unless this held session flashed all three matching
  `ring-*.yaml` or all three matching `ring-perf-*.yaml` images. Selftest flashes
  its quiet images by default; `--no-flash` requires this session's selftest
  records. Nobody restores images on handback: the shared lock's `left` map
  reports what the previous holder left. Bench lock acceptance B1–B3 (#100)
  remains owed by the orchestrator.

## 2. Cast

| board | chip, MAC | role on the rig |
|---|---|---|
| **Mr. Cyan** | C6, `A0:F2:62:45:E0:C0` | node 0: bus0 GPIO2/3, bus1 GPIO10/11, LIN master; negotiates the rig's 12 V over USB-PD |
| **Mr. Yellow** | C5 (OBDC5 sample 2), `14:C1:9F:8B:24:FC` | node 1: `can_gateway` can1 (RX GPIO0 / TX GPIO8) → can2 (RX GPIO12 / TX GPIO11); USB-powered only, so its `rail` gate is n/a |
| **Mr. Purple** | classic ESP32, `94:B9:7E:E4:80:C0` | node 3: native TWAI RX GPIO25 / TX GPIO26, MCP2515 CS GPIO5 at 16 MHz, lin0 slave; CP2102 serial `0001` is only a candidate, confirm the chip MAC |
| Mr. White, timing-c5, timing-c6 | S3 `DC:54:75:E1:B2:8C`, C5 `14:C1:9F:8B:24:DC`, C6 `AC:EB:E6:D4:00:CC` | esp_timing's tool boards: `ports.py` refuses them; never flash or reset |
| front hub (`2-1.4.4.2.*`) | `F0:F5:BD:0E:DD:50`, `20:6E:F1:0A:D1:E0` | foreign: never flash or reset |

The rig is the rear Ugreen hub, `2-1.4.4.3.*`. timing-c5 differs from Yellow
only in the last MAC byte.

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

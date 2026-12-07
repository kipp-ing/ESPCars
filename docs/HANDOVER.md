# Handover — bench state

This file holds only the bench state a fresh session needs before touching the
rig. Everything else has a home of its own:

- **Open work** is in [GitHub issues](https://github.com/kipp-ing/ESPCars/issues),
  labelled per component and `bench-pending` where a bench run is owed.
- **The plan** is [`PLAN-robustness.md`](PLAN-robustness.md), including the
  bench contract with esp_timing (one shared rig, per-board lock).
- **The binding cast, topology and gate contract** is
  [`../tests/hil/HIL.md`](../tests/hil/HIL.md); this page is its summary.

Closed milestones are deleted, not archived. Git history keeps them: this file
at `0ace418` has the old work queue and the 2026-07 `can_gateway` findings
ledger, and the retired three-C6 ring's configs and measurements are there too.

## 1. State (2026-12-07)

- **Rig v2 is green.** The baseline Jan accepted on 2026-12-06 is **8.3 laps/s** at
  125 kbit/s with zero errors and LIN within the 10 % fault budget. That is below the
  retired firmware's rate; the explanation is deferred
  ([#89](https://github.com/kipp-ing/ESPCars/issues/89)). The last gate ran on
  2026-12-07 at the A5 head (#165, cb2c88c): `verify.py --seconds 45 --min-laps 75`
  was ALL GREEN at about 8.9 laps/s, LIN 2.5 % / 2.4 % lost, with Cyan's rail at 11.89 V.
  The A5 switch-off check also passed: Yellow stayed silent on both segments while
  its transmit switch was off, and it kept receiving.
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
.venv/bin/python script/hil/bench_lock.py run --purpose "bench gates" cyan yellow purple -- sh -c '
  .venv/bin/python script/hil/selftest.py &&
  script/hil/flash.sh &&
  .venv/bin/python script/hil/topology.py \
    --expect cyan.bus0=yellow.bus0 --expect yellow.bus1=purple.bus0 --expect purple.bus1=cyan.bus1 &&
  .venv/bin/python script/hil/verify.py --seconds 45 --min-laps 75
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

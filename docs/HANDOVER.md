# Handover — focus and bench state

## Focus

1. Bus-off round: `script/hil/busoff_check.py` is the gate for every change to the bus-off path
   (HIL.md, "Bus-off check"). Left over: [#331](https://github.com/kipp-ing/ESPCars/issues/331).
   The C5 passed it and is accepted by default ([#70](https://github.com/kipp-ing/ESPCars/issues/70)).
2. v0.1 ([#91](https://github.com/kipp-ing/ESPCars/issues/91)): changes go into `CHANGELOG.md` with the PR that makes them.
3. IDF 6.1 ([#326](https://github.com/kipp-ing/ESPCars/issues/326)), gated by the same script.

The timing analysis of v0.1 found no cost in our code worth a change; its figures are under
"Reference numbers".

## How we work

Only what [`CLAUDE.md`](../CLAUDE.md), [`CONVENTIONS.md`](CONVENTIONS.md) and
[`HIL.md`](../tests/hil/HIL.md) do not already say.

- **Agree targets with Jan before changing code.** Latency, heap, stack, drops
  and CAN round-trip time, not laps/s
  ([#282](https://github.com/kipp-ing/ESPCars/issues/282)).
- **Optimize drivers, not tooling.** esp_timing is the timing reference and a
  black box: report friction as an exact error message in
  [#96](https://github.com/kipp-ing/ESPCars/issues/96). Plan a scope measurement
  only after esp_timing declines the question.
- **Loop:** take the largest cost in the profile, change one thing, add host
  tests, review (two reviewers for a TX path or a changed default), re-measure
  with the same commands, and put the delta in the PR. Raw captures stay outside
  the repo.
- **Comparing timings:** the RTT mean varies by up to about 570 µs from boot to boot with
  identical images. Most of it comes from Yellow's own cyclic load on segment B: without
  it the spread is 230 µs and the mean 530 µs lower. The load stays in the ring.
  Compare 8 boots per side
  ([#295](https://github.com/kipp-ing/ESPCars/issues/295)).
- **esp_timing** runs from the read-only clone
  `~/.local/state/kipp-bench/esp_timing-ro` inside `bench_lock.py run`; record its
  SHA with every number. HIL.md shows a `profile` call. Also:
  - Ladder: `--untraced`, then
    `--component C --aggregate --lean --baseline <untraced dir>`, then
    `--component C --lean`; each with `--board <MAC>` (Purple also
    `--port <CP2102>`) and a fresh `--out` outside the repo.
  - Latency: `esphome::loop_metrics::latency_start(i, key)` / `latency_end(i, key)`
    under `#ifdef ESPT_LATENCY`. `--latency` names bind to indices in order.
    The hook costs about 0.8 µs per pair on the C6.
  - Heap and stack: `esphome::loop_metrics::memory_mark("name")` under
    `#ifdef ESPT_MEMORY_GAUGE`, run with `--memory-tasks …`.
  - Afterwards delete the `*.untraced.yaml` / `*.profile.yaml` it wrote and
    reflash the ring images.

## Reference numbers

The gate limits are binding; the rest is what the driver rounds measured, for
comparison.

| Figure | Value | Source |
|---|---|---|
| Ring CAN RTT gate (Cyan) | mean ≤ 3900 µs, p99 ≤ 8500 µs, lost 0 | HIL.md |
| Ring CAN RTT observed | mean 3087–3488 µs, p99 5600–6160 µs | [#310](https://github.com/kipp-ing/ESPCars/pull/310) |
| `cg_obs` p50 / p99 (Yellow ring; full app) | 9 / 18–22 µs; 11–12 / 960–1024 µs | v0.1 timing analysis |
| `cg_fwd` p99 / max (Yellow, `tx_order: priority`) | 1792–2304 µs / 3.3–5.9 ms | v0.1 timing analysis |
| `lin_obs` p50 (Cyan) | 96–104 µs | v0.1 timing analysis |
| `lin_rsp` min (Cyan) | about 2.65 ms, the wire floor | [#294](https://github.com/kipp-ing/ESPCars/pull/294) |
| ISO-TP reply RTT, STmin 0, 7 / 62 / 180 B | 1.75 / 16.0 / 43.7 ms | v0.1 timing analysis |
| UDS scheduler, `uds_gap` p50 | 415 DIDs/s, 30 µs | v0.1 timing analysis |
| Full app on the C5, 8000 records/s: idle | 52 %, 40 % with `/api/v1/state` 5/s | v0.1 timing analysis |
| … SD writer task | 23.7 % of the core, 11.7 of it waiting for the card in ESP-IDF's `poll_busy` | v0.1 timing analysis |
| … loop task, interrupts, tap drain | 11.0 %, 8.6 %, 3.3 % | v0.1 timing analysis |
| SD full load (500 kbit/s, 90 %, Yellow) WiFi pull | 270–330 KB/s | full-load round, 2026-12-20 |

## Bench state

- Host: M3 Ultra. The ring boards run `ring-*` images; `bench_lock.py status`
  (`left`) says which image and commit each one was released with.
- Opening a console reboots the board
  ([#164](https://github.com/kipp-ing/ESPCars/issues/164)). A step that depends
  on uptime or state since boot keeps one capture open from the flash on.
- `tests/hil/cyan_power.yaml` pulls `usb_pd` from a local fork by fixed path, and
  the fork is on no remote
  ([#95](https://github.com/kipp-ing/ESPCars/issues/95)); CI therefore does not
  build `ring-cyan`.
- Yellow has 8 MB PSRAM and carries the bench SD card. Cyan's card pins are its
  USB-PD pins: comparison runs only, without `cyan_power`, then reflash
  `ring-cyan`.

## Cast

| board | chip, MAC | role |
|---|---|---|
| **Mr. Cyan** | C6, `A0:F2:62:45:E0:C0` | node 0: bus0 GPIO2/3, bus1 GPIO10/11, LIN master; negotiates the rig's 12 V over USB-PD |
| **Mr. Yellow** | C5, `14:C1:9F:8B:24:FC` | node 1: `can_gateway` can1 (RX GPIO0 / TX GPIO8) → can2 (RX GPIO12 / TX GPIO11); USB-powered, `rail` gate n/a |
| **Mr. Purple** | classic ESP32, `94:B9:7E:E4:80:C0` | node 3: TWAI RX GPIO25 / TX GPIO26, MCP2515 CS GPIO5 at 16 MHz, lin0 slave; its CP2102 serial is only a candidate, confirm the chip MAC |
| Mr. White, timing-c5, timing-c6 | S3 `DC:54:75:E1:B2:8C`, C5 `14:C1:9F:8B:24:DC`, C6 `AC:EB:E6:D4:00:CC` | esp_timing's boards: never flash or reset |
| foreign | `F0:F5:BD:0E:DD:50`, `20:6E:F1:0A:D1:E0` | never flash or reset |

timing-c5 differs from Yellow only in the last MAC byte. Hub ports move with a
replug: identity is the MAC.

## Topology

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

## Crib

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

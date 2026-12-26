# Hardware-in-the-loop bench — rig v2

The isolated rig hub (`5-1.*` on the M3 Ultra bench host) carries the rig v2 cast below;
this file is the binding cast, topology and gate contract (the short bench
state is `docs/HANDOVER.md`). These images transmit; never connect a vehicle.
The retired Green/Blue/Orange ring and its measurements live in git history.

## Cast and identity

| Board | Chip / MAC | Ports | LIN | LED |
|---|---|---|---|---|
| Mr. Cyan | C6 / `A0:F2:62:45:E0:C0` | bus0 TX2/RX3; bus1 TX10/RX11 | master TX19/RX18/CS7, UART1 | cyan, GPIO8 WS2812 |
| Mr. Yellow | OBDC5 sample 2, C5 / `14:C1:9F:8B:24:FC` | bus0 can1 TX8/RX0; bus1 can2 TX11/RX12 | none | yellow, GPIO25, 4 SM16703-compatible LEDs |
| Mr. Purple | classic ESP32 / `94:B9:7E:E4:80:C0` | bus0 native TX26/RX25; bus1 MCP2515 CLK18/MISO19/MOSI23/CS5, 16MHz | lin0 slave TX12/RX13/CS27, UART1 | n/a; console only |
| Mr. White | S3 / `DC:54:75:E1:B2:8C` | none | none | esp_timing's board — never flash/reset |
| timing-c5 | C5 / `14:C1:9F:8B:24:DC` | none | none | esp_timing's board — never flash/reset (differs from Yellow in the last byte) |
| timing-c6 | C6 / `AC:EB:E6:D4:00:CC` | none | none | esp_timing's board — never flash/reset |

Front-hub boards `F0:F5:BD:0E:DD:50` and `20:6E:F1:0A:D1:E0` are **foreign:
never flash or reset**. `ports.py` lists them but refuses name, MAC and raw-port
mutation selection. White, the esp_timing boards and unknown boards are likewise refused. Port paths
renumber on reset; every mutation resolves identity again.

Purple's CP2102 matches VID:PID `10c4:ea60`, serial `0001`. That factory-default
serial identifies a **candidate**, not a chip. Mutation requires one unambiguous
candidate, followed by esptool reading the expected chip MAC; the hub port is
never identity. Only that bridge is probed/reset; there is no sweep over other
boards. A mismatch, timeout or ambiguous bridge refuses upload. Inspection is passive:

```bash
.venv/bin/python script/hil/ports.py --json
# Explicitly probe ONLY the selected rear-hub CP2102, verify MAC, then hard-reset it:
.venv/bin/python script/hil/bench_lock.py run --purpose "confirm Purple" purple -- \
  .venv/bin/python script/hil/ports.py --confirm-purple
```

A positional `ports.py purple` performs the same confirmation and requires the
session token. Cyan/Yellow descriptor resolution needs no reset.

## Bench lock

Both repos share `~/.local/state/kipp-bench/bench.lock` and its separate
`bench.lock.mutex`. The fixed format is `kipp-bench-lock/1`, pinned from
esp_timing@`759ce3ca`: [format rules](fixtures/kipp-bench-lock/bench-lock-v1.json),
[example](fixtures/kipp-bench-lock/bench-lock-example.json) and
[provenance](fixtures/kipp-bench-lock/PROVENANCE.txt). Writers take an exclusive
`flock` on the mutex and atomically replace the lock file; disjoint holders coexist.

**Every ESPCars hardware step requires the board held by the entry whose token
is `BENCH_LOCK_TOKEN`, including when the board is free.** This covers probes,
flashes, resets and console opens. Name/MAC selectors are checked before USB
enumeration, and Purple before esptool opens the bridge. Passive `ports.py` /
`ports.py --json` stay lock-free. Lock refusals exit **3**, name the holder or
missing ownership and print a `run` command. Invalid lock files fail closed.
A multi-board command checks all targets before opening the first port.

Use one outer session for reflash → selftest → ring flash → verify; scripts do
not take or release for themselves. `run` takes only Cyan/Yellow/Purple (names
or MACs), exports the token to its child, waits, then releases in `finally`.
SIGINT/SIGTERM/SIGHUP/SIGQUIT are forwarded to the child's process group;
SIGINT returns 130, the others 128+signal. A signal during acquisition never
starts the command. Nested sessions refuse. SIGKILL leaves the entry for a
human to inspect.

```bash
.venv/bin/python script/hil/bench_lock.py status
.venv/bin/python script/hil/bench_lock.py status --json
.venv/bin/python script/hil/bench_lock.py run --purpose "quiet selftest" cyan yellow purple -- \
  .venv/bin/python script/hil/selftest.py
# Manual multi-command session (take prints only an export line on stdout):
eval "$(.venv/bin/python script/hil/bench_lock.py take --owner espcars/manual --purpose 'bench gates' cyan yellow purple)"
.venv/bin/python script/hil/selftest.py
script/hil/flash.sh
.venv/bin/python script/hil/verify.py --seconds 45 --min-laps 75
.venv/bin/python script/hil/bench_lock.py release
unset BENCH_LOCK_TOKEN
# Break a holding entry with a reason.
.venv/bin/python script/hil/bench_lock.py break --board cyan --reason "previous session stopped"
```

Owners must start with `espcars/`. Status hides tokens and shows owner, purpose,
start, boards/names, host, PID (liveness only on this host), and the `left` map.
There is no TTL or automatic liveness break. `break` requires a reason and
removes the whole holding entry, recording `unknown`, the reason and the PID
state for every board in it. A dead local PID needs no prompt. A live or unknown
PID requires a person on a stdin TTY to type the full board MAC, in upper or
lower case. The TTY check prevents accidental breaks but can be deliberately bypassed.
A PID on another host or a nonpositive PID is unknown. Manual `take` records
the terminal session leader, or its parent if it leads its own session. An
agent keeping a token across Claude Code Bash calls should pass `--pid $PPID`
to record the live Claude process. `run` records the wrapper process's PID.

Every upload first invalidates its session record to `unknown`. A successful
upload records the repo-relative YAML, `ESPCars@<commit>` (`+dirty` for tracked
changes), factory-image SHA256 when exactly one fresh factory binary is known,
and flash time in `x_espcars.flashed[MAC]`. `sha256: null` = no fresh build this
upload (unchanged ESPHome build). Positional `ports.py` (e.g. `ports.py cyan`)
marks the board `unknown`, because its printed port feeds a manual upload.
Release writes each board's `left`
record from that session evidence, otherwise carries forward the previous
`left` image/hash/commit, otherwise uses `unknown`/null. Nobody restores images.
`verify.py` refuses unless this session flashed all three matching `ring-*.yaml`
or all three matching `ring-perf-*.yaml`; it prints the records before capture.
`selftest.py --no-flash` requires each target's selftest image in this session.

Tests set `ESPCARS_TEST_BENCH_LOCK_DIR` to an isolated temporary directory for
both files and clear `BENCH_LOCK_TOKEN`. Every take and hardware check announces
`bench lock: TEST override <dir>` on stderr when this override is set. This is
test-only: do not set it for bench work, because it hides the shared lock.

## Power and bring-up order

Cyan negotiates the bench's own **12V** using FUSB302 U16 at I2C
`0x22`: SCL GPIO22 via JP14, SDA GPIO21 via JP15, INT_N GPIO0. Both Cyan test
images include `cyan_power.yaml`, which pulls ESPHome's `fusb302b` at a pinned
commit. The driver requests the full current the source offers at 12V.
Leave the other ports of a multi-port charger empty: it cuts Cyan's VBUS for
about 1 s each time it shares its power anew. A second device once caused this
every 13.5 s, with every driver and at 5, 9 and 12V (2026-12-26).
Never request more than 12V. **The measured rail gate remains the guard.**

Cyan's GPIO7 must be high before its GPIO6 divider (×10.8673) is meaningful.
Purple measures the shared supply at GPIO36 (×11). Yellow is USB-powered only:
J4.1 KL30_CAN is unconnected, so its 12V `rail` gate is **n/a**, not failed.
Its CAN/SD switched domain still requires **AWAKE GPIO9 high and ≥10ms settling**.
Yellow's logger uses USB-Serial-JTAG: UART0 is CAN2, never a console.

1. Identify the cast and stop the previous stress firmware. Flash the quiet
   selftests on all three CAN boards; never judge echo against a live flood.
2. Let Cyan's PD loop negotiate and require its measured rail to pass. The
   selftest command captures a 22s warm-up before resetting the quiet images:
   cold-start GPIO echo precedes CAN setup and may have run before PD existed.
   The second boot measures echo with the contract established. The contract
   survives a reflash/reset; USB replug/source reset loses it.
3. If Cyan's rail still fails, restore its PD source/contract first; an external
   USB-PD image is also a recovery option. Re-run selftest **before reading any
   CAN result**. Do not interpret topology symptoms as a cable diagnosis.
4. Require the report and all three target segments to pass before the ring.

**JP14 documentation conflict remains open.** Older bench comments call JP14 a
+5V-enable jumper; the PCB netlist reading (issue [#87](https://github.com/kipp-ing/ESPCars/issues/87), SW-9) and the
measured PD pin assignment call it GPIO22↔FUSB_SCL. Do not decide a solder-jumper change from the old text.
`rail_check.yaml` reports voltage, never a JP14 diagnosis. Cyan has
`sd_expected: false` and no SD probe: GPIO0/21/22 belong exclusively to PD.

## Selftest — one command, all three CAN boards

```bash
.venv/bin/python script/hil/bench_lock.py run --purpose "selftest" cyan yellow purple -- \
  .venv/bin/python script/hil/selftest.py
.venv/bin/python script/hil/bench_lock.py run --purpose "Purple selftest" purple -- \
  .venv/bin/python script/hil/selftest.py --board purple
# Within a held session that already flashed the target selftest images:
.venv/bin/python script/hil/selftest.py --no-flash --seconds 35 --report /tmp/bench-state.md
```

The full run requires Cyan, Yellow **and** Purple, including a `reach` failure
row for an absent board. `--board`, `--mac` and `--port` select a partial run
through the same identity guard; an unmatched selector never falls back to all.
`--no-flash` supplies no reach evidence. Partial/no-flash runs are labelled.
The report is `tests/hil/BENCH-STATE.md`; prefer an external `--report` for
retained bench evidence. The checked-in file is a pending-measurement marker.

| Gate, in dependency order | Evidence |
|---|---|
| `reach` | upload accepted; identity/probe/upload/reset failure retains its own row and does not erase other boards |
| `rail` | Cyan/Purple measured ≥11V; Yellow n/a (no rail measurement; it kept running with its USB cable out on 2026-12-22, second source not measured), after AWAKE initialization |
| `xcvr.<port>` | native TWAI: idle-window GPIO TXD→RXD dominant/recessive echo; Purple SPI port: bounded fault-confinement probe below |
| `bus` | native error-counter movement plus current TEC/REC; Purple also reads MCP2515 status; first/missing measurements are unproven |
| topology | fresh beacons in both directions for every target segment, only from ports whose rail/xcvr gates qualify |
| `lin` | Cyan master polls Purple lin0 slave; detected faults (checksum + no response) within the 10 % LIN fault budget; Yellow n/a |
| `lin.selftest` | Cyan's built-in schedule exerciser passes on-time responses; initial binary-sensor publication is enabled |
| `sd` | n/a in R1: Cyan pins reserved for PD; no card requirement on Yellow/Purple |

Missing gate lines or a missing verdict fail the host gate. **The report refuses
a wiring verdict for any port whose xcvr gate did not pass**, and does not trust
a peer reference until that peer's own gates qualify. No port is declared loose.

### Purple MCP2515 transceiver probe

Before stock SPI/controller initialization, bit-banged SPI resets the MCP2515,
checks its reset registers, selects 16MHz/125kbps normal mode with retransmission
on, and requests one frame (`0x3E0`). The observation window is **300ms** on segC.
It latches TXBO, samples TEC twice at least 50ms apart, and reads TXREQ **before**
ABAT. Abort itself clearing TXREQ is never accepted as an ACK. Afterwards ABAT
is bounded, the controller is reset, and stock ESPHome reinitializes it from TEC0.

- TXREQ cleared, TEC0, no error: PASS (frame ACKed).
- Pending TXREQ, stable TEC128/error-passive, no TXBO: PASS (own echo works,
  unacknowledged transmission). This is **not** a wiring/partner verdict.
- TXBO: FAIL (bit-error path); pending TXREQ with TEC0: FAIL (no idle bus).
- SPI/mode/reset failure, a moving counter, or any other state: INDETERMINATE.

This follows the CAN error-passive ACK-error exception; see the
[Microchip MCP2515 datasheet, error handling](https://www.microchip.com/content/dam/mchp/documents/APID/ProductDocuments/DataSheets/MCP2515-Family-Data-Sheet-DS20001801K.pdf)
and [error-state thresholds](https://onlinedocs.microchip.com/oxy/GUID-D6315DA4-4399-4D39-80F4-F1F66A173640-en-US-4/GUID-E85179AF-461C-4830-BBF3-0333F7A2242F.html).
Internal loopback does not test the physical transceiver and is not used.

## Topology and beacons

125kbps, three separate two-node segments, **two 120Ω terminations per segment**.
Yellow CAN1's R_BIAS1 is DNP: the bench supplies its external 120Ω termination.

```text
segA: Cyan.bus0  ===== Yellow.bus0 (can1)
segB: Yellow.bus1 ==== Purple.bus0 (native TWAI)
segC: Purple.bus1 ==== Cyan.bus1   (MCP2515 -> C6)
LIN:  Cyan master ---- Purple lin0 slave, 19200 baud, Cyan master pull-up
```

Beacon ID = **`0x0C0 + node*2 + bus`**. Cyan node0 uses C0/C1, Yellow node1
C2/C3, node2 C4/C5 is reserved, Purple node3 C6/C7. Beacons remain segment-local;
Yellow forwards only ring token/load IDs. Native ports include `topology_rx.yaml`
and `topology_tx.yaml`; stock MCP uses `topology_mcp.yaml` with the same slots
and `[topo]` format. Byte5 rolls so decode-on-change refreshes timestamps.

Run inside one held session (`bench_lock.py run … --` or `take`):

```bash
.venv/bin/python script/hil/topology.py \
  --expect cyan.bus0=yellow.bus0 \
  --expect yellow.bus1=purple.bus0 \
  --expect purple.bus1=cyan.bus1
```

Each expectation requires fresh reports **both ways**. SAME-WIRE/ECHO fail.
Missing reports never pass. Topology describes observations, not causes; always
read rail/xcvr gates before interpreting absence.

The optional live catcher (`topology_live.h`, `topo-live*.yaml`, `topo-watch.py`)
uses full-MAC payloads with the same slot IDs. It is a **different wire format**:
do not mix it with slot-beacon firmware. Cyan/Purple have the same final MAC
byte, so deriving IDs from that byte is forbidden. Unknown/foreign live nodes
are refused TX. These generic catcher fixtures are not the ring/selftest images.

## Ring and release gate

`ring-cyan.yaml`, `ring-yellow.yaml`, `ring-purple.yaml` implement:

1. Cyan retransmits lap N on bus0 / `0x3B0` every 50ms, each send dithered by a
   uniform 0–19 ms inside the period so the token samples every phase of the 4/10 ms
   load (#282).
2. Yellow's `can_gateway` forwards can1→can2, exercising the C5 v2 HAL.
3. Purple receives through native TWAI, echoes a new N at once on stock MCP2515,
   and restages N every 50ms there and in its LIN0 `0x30` response. ESPHome 2026.12's
   mcp2515 can refuse the echo with buffers free; it is then retried every 1ms, and
   `echo refused` in the relay line counts the refusals.
4. Cyan receives N on bus1 and polls the LIN response. **Both must equal N**
   before it closes the lap and advances. A stale echo cannot close a new lap.

All segments carry cyclic high-priority background load (0x15x/0x16x at
4/10ms). A dropped token/response retransmits next cycle; only a dead path stalls
progress. Yellow never forwards beacons. Purple does not route via a nonexistent
SPI `can_gateway` port. LIN remains on the critical path of every lap.

```bash
# Routine gate, budget 15 min (cap 30). Build outside the lock: ring and selftest images
# share node names and so build directories, and every switch between them rebuilds all.
for b in cyan yellow purple; do .venv/bin/esphome compile tests/hil/ring-$b.yaml & done; wait
.venv/bin/python script/hil/bench_lock.py run --purpose "ring gate" cyan yellow purple -- sh -c '
  script/hil/flash.sh &&
  .venv/bin/python script/hil/verify.py --seconds 45 --min-laps 75 --outdir /tmp/hil
'
# Diagnosis, only when verify is NOT GREEN (selftest flashes its own images):
.venv/bin/python script/hil/bench_lock.py run --purpose "diagnose" cyan yellow purple -- sh -c '
  .venv/bin/python script/hil/selftest.py &&
  .venv/bin/python script/hil/topology.py \
    --expect cyan.bus0=yellow.bus0 --expect yellow.bus1=purple.bus0 --expect purple.bus1=cyan.bus1
'
```

`verify.py` captures all three consoles concurrently. Cyan needs increasing lap
reports and LIN echoes; Yellow must report gatewayed tokens; Purple must report
relays. `TOKEN LOST`, `degraded`, `bus-off`, moving CAN fault
counters and nonzero current TEC/REC fail; LIN is judged by its fault budget below. Lifetime startup scars alone do not. Empty evidence or a decreasing/reset lap counter fails.

### LIN fault budget

Bench LIN is lossy hardware, and the gate is built around that. PicoScope,
2026-12-06, 30 s / 600 Cyan headers, channel A on the LIN wire, channel B on
Purple's LIN0 TXD (GPIO12):

- Wire is clean: recessive 10.8 V, dominant 1.05 V, rise 6.3 µs / fall 9 µs
  against a 52 µs bit, every bit 1.00 ± 0.01 bit times. Cyan's headers: 600/600.
- 2-4 % of Purple's responses fail, two different ways. **No response**: Purple
  never drives TXD (it misses the header). **Dropped bits**: TXD is correct but
  U6 does not pull the wire dominant for 1-2 bits. Purple counts that one itself
  as `collision` + `checksum`.

Decision (Jan): bench hardware, live with it. A receiver has to detect bus
faults anyway, so the gate checks **detection**, not a silent wire:

- `verify.py`, Cyan: over the capture window, lost = requests − frames must be
  ≤ 10 % of requests, and every loss must be counted as checksum, no-response,
  framing or PID error (≤ 2 unaccounted for snapshot skew). The gate subtracts
  the first `LIN stats (window|lifetime):` line's lifetime counters from the last
  line's. Ring and self-test images explicitly use a 10 s log interval.
  Firmware emitting the old multiline statistics block fails with "reflash".
- `verify.py`, Purple: checksum + framing + PID faults ≤ 10 % of its answers.
- selftest `lin`: (checksum errors + no responses) × 9 ≤ frames.

A dead slave, a wrong baud rate or a missing CS line still fails at ~100 %.
`no_responses` exists because this bench found the gap: until 2026-12-06 the
commander silently dropped unanswered headers (799 requests, 763 frames,
12 checksum errors: 24 lost, none reported).

### Performance figure: CAN round-trip time

Opening a console resets the boards (#164). On Cyan's USB-Serial-JTAG that
reset sometimes drops the device for a moment, and the first read failed with
`[Errno 6] Device not configured` in 2 of 15 study runs. `verify.py` reopens the
same port, at most twice, and prints `note: port dropped and was reopened`; a
board that keeps dropping still fails the gate.

The lap rate is not a performance figure
([#282](https://github.com/kipp-ing/ESPCars/issues/282)). Cyan's token, Purple's
restage and Cyan's LIN poll each run on their own 50 ms timer, so a lap takes
k × 50 ms and the rate jumps as the phases drift: the same images gave 5.6 to
17.8 laps/s. `verify.py` still prints the lap count, and a rate over the steady
window (first to last logged lap, by host receive time), for orientation only.

The figure is Cyan's CAN round-trip time per token, in µs
(`tests/hil/ring_rtt.h`): first submit of token N on bus0 → first return
carrying N on bus1, through Yellow's gateway and Purple's immediate echo. The
clock starts after the send-phase dither, so the dither is not counted; without
the dither p50 locked to the token/load timer phase: eight 90 s runs gave
p50 2320–3720 µs (drifting within a run too) and p99 3420–6360 µs, while min
stayed at 2057–2103 µs. With the dither, five 90 s runs (one more lost its
capture, below) gave mean 2821–2937 µs, p99 5760–6180 µs and min 2038–2069 µs
from run to run; p50 still moved, 2240–2800 µs, because the distribution has two
humps (direct pass vs. waiting behind a load frame) and the median sits between
them. Read mean and p99, not p50. Only a
return matching the token in flight makes a sample; the first one after boot
only arms the histogram. Every 10 s Cyan logs one cumulative line:

```text
RING rtt n=<samples> p50=<us>us p99=<us>us min=<us>us max=<us>us mean=<us>us lost=<n> over=<n>
```

- Histogram: 20 µs buckets to 10 ms, 1 ms buckets to 110 ms; `over` counts
  samples above that. p50/p99 are the bucket's upper edge (capped at the exact
  `max`), so they read "at most".
- `lost`: tokens whose return came only after Cyan resent them 50 ms later; the
  sample is still timed from the first submit.
- Both ends are taken in loop context (decode `on_value`, after the RX ISR wakes
  the loop; Purple echoes from its decode `on_value` over SPI), so loop latency
  on Cyan and Purple is part of the figure.

`verify.py` gates Cyan on the last cumulative `RING rtt` line. It requires at
least one sample, mean ≤ 3900 µs, p99 ≤ 8500 µs, and `lost == 0`.
The limits account for the configured 4/10 ms cyclic load after
[#247](https://github.com/kipp-ing/ESPCars/issues/247). Yellow's `id_timings`
measured Cyan's periods at 4.00 and 10.00 ms. Across seven 90 s runs, mean RTT
ranged from 3046 to 3549 µs (average 3320 µs), p99 ranged from 5700 to
7460 µs, and min stayed at 2043–2072 µs with zero lost tokens. Cyan's
task-level CPU usage (`cpu_stats`) rose from 5.3% to 9.4% with 2.8× as many
frames and additional scheduler wakes. Run-to-run spread grew from about ±2%
to ±5%, so the gate now reliably detects slowdowns of about 20%, up from
about 10%.

The previous dithered [#282](https://github.com/kipp-ing/ESPCars/issues/282)
baseline was mean 2821–3012 µs, p99 5760–6280 µs, and zero lost tokens across
seven 90 s runs, with limits of 3300 µs mean and 7000 µs p99.

The RTT gate applies to the standard `ring-*` images, while `ring-perf-*` reports RTT as `info` because its tracing overhead is outside the measured baseline.

Rig v2 acceptance (2026-12-06): `verify.py` ALL GREEN, zero errors, LIN 2.5 % /
3.2 % lost within the 10 % budget, 0 unaccounted. Never apply the retired
ring's lap rate to this topology
([#89](https://github.com/kipp-ing/ESPCars/issues/89)).

## SD on Yellow (ring-yellow-sd)

Use [ring-yellow-sd.yaml](ring-yellow-sd.yaml) on Yellow. The card uses
GPIO6 (CLK), GPIO7 (MOSI), GPIO5 (MISO), and GPIO23 (CS) at a configured
20 MHz (the Yellow PCB limit). Yellow's shared AWAKE line is GPIO9. The image records CAN RX on
both ports and reports the working SPI frequency at mount.

For SD stress on the isolated bench, use [stress-cyan.yaml](stress-cyan.yaml)
on Cyan. After the 12 V rail passes its check, it offers two eight-byte CAN
frames (0x170 and 0x171) every millisecond on bus0 (segA, 125 kbit/s).
Yellow logs them on segA. Its ring route admits only the ring IDs onto segB.
Cyan's 10 s summary reports accepted submissions, refused attempts (including
retries), and failed TX completions.

During a held bench session, resolve serial ports read-only with
`script/hil/ports.py --json` and match the board identity by MAC. A positional
`script/hil/ports.py <board>` invalidates that board's flash record to
`unknown` because it prepares for a manual upload.

### sd_check on Yellow (WiFi)

Keep the normal ring images on Cyan and Purple. Use
[ring-yellow-sd-wifi.yaml](ring-yellow-sd-wifi.yaml) on Yellow
(`14:C1:9F:8B:24:FC`) on the isolated bench WiFi. Put the credentials in the
bench's ignored `tests/hil/secrets.yaml`. The console supplies the DHCP address
or you can pass `--host <IPv4>`. The 120 s chunk limit gives the normal ring two
minutes of traffic to build a sizeable transfer sample.

From the repo root, flash and run in one held session. Each campaign
**erases Yellow's built-in microSD** and formats a 400 MB confined volume.
Keep the bench's campaign card dedicated to this run.

```bash
.venv/bin/python script/hil/bench_lock.py run --purpose "Yellow SD WiFi" cyan yellow purple -- bash -c '
  .venv/bin/python script/hil/hil_flash.py yellow tests/hil/ring-yellow-sd-wifi.yaml &&
  .venv/bin/python script/hil/sd_check.py --out "/tmp/yellow-sd-$(date +%Y%m%d-%H%M%S)"
'
```

The runner captures a Yellow boot and presses **SD Bench Format** over the
native API. The action seals and parks the writer, formats and remounts the
volume, opens a new log, and resumes writing. The runner waits for the remount
and successful format messages on the console before resolving Yellow by MAC
and pulsing EN. The first file after that reset is the H1 sample. The run
refuses to proceed if the console cannot confirm the format.

The image always caps the WiFi buffers (TX 18, dynamic RX 12, static RX 6)
and keeps WiFi/lwIP out of IRAM: the C5 needs that heap to serve under load
(`docs/sdlog-collection-design.md` §9 item 5). For A/B runs, export
`ESPCARS_WIFI_POWER_SAVE=none` and/or `ESPCARS_LWIP_CORE_LOCKING=n` (or `y`)
before flashing. Keep that environment for the check's OTA. The default is
ESPHome light power save. If the bench uses a local NTP source, set `ESPCARS_SD_NTP_SERVER`
before flashing. H3 requires a real SNTP clock step after the warm boot.
Optionally pass `--ref-heap SETUP_FREE SETUP_LARGEST LOAD_FREE LOAD_LARGEST`
with the radio-off measurements in bytes from the same heap pool.

- I1 checks the MAC-48 and all 16 ELF digits from `dump_config` against each
  collected file. H1 checks the first post-EN header against the reported
  reset reason and the [clock spec §3 T2a/T3/T4 and §5 C1–C4](../../docs/sd_logger-clock-spec.md#3-sources-best-first).
  A plausible retained clock uses `utc,warm` for a non-power-on EN reset.
  Without retained time, the formatter's new log can supply the card floor.
  H2 checks the first SNTP anchor.
  H3 checks the warm-to-sync correction. H7 records the SW and EN reset
  reasons and which retained UTC.
- F2c pulses EN while the writer is receiving ring records, checks recovery
  and zero drops, and compares the recovered bytes after another reboot. OTA
  checks the previous file's close marker and captures teardown diagnostics.
- P9-10 checks the chunk transfer and measures parallel status latency. The
  status request that is answered must start before the transfer ends;
  otherwise the run refuses (nothing was measured). P9-11
  samples SPI trace clears during writes, then reboots with the freeze switch
  on and checks the restored switch state and writer progress.
- P9-16 reports free heap and largest block. The native API is used for format,
  restart, and freeze control over the existing WiFi connection. Its listener,
  connection state, and TCP buffers consume heap. The radio-off comparison
  includes both WiFi and API overhead. Periodic SD stats outside reset windows
  are graded for zero producer, tap and card drops.

The output directory holds the console, chunks, upload and fleet logs, and
`report.json` and `report.md`. Exit 0 means the graded checks passed, 1 means a
check failed and 2 means the campaign lacked required evidence. The fleet pass
confirms the collected chunks on the dedicated card.

Outside this campaign are deep sleep (AWAKE stays high on Yellow), USB or
12 V replug as reset tests, card swap, 36/72-minute holds and queues older than
10 minutes.

### portal_check on Yellow (WiFi)

[portal-check-yellow.yaml](portal-check-yellow.yaml) has template entities and the restart button
only; WiFi from the ignored `tests/hil/secrets.yaml`. Flash it with `hil_flash.py yellow` in a
session holding all three boards, run `script/hil/portal_check.py --out <new dir>` (about 10 min,
5 of them waiting for a nonce to expire), then restore the ring with `flash.sh` and `verify.py`.
The command, the rows and the manual remainder are in [BENCH.md](../portal/BENCH.md).
`--grade <dir>/capture.json` grades a finished run again. The output holds the board's IP address:
keep it outside the repo.

## Full-load SD collection (500 kbit, 90 %)

Use these images only on the isolated HIL bench. Each generator offers
4,000 frames/s, or 89.6% including actual bit stuffing and interframe space.
Run both segments together and leave segC quiet.

- [load-cyan.yaml](load-cyan.yaml) drives segA from GPIO2/3 after
  `rail_ok` passes. It stops scheduling load if the rail check fails.
- [load-purple.yaml](load-purple.yaml) drives segB from native TWAI on
  GPIO26/25 after a 10 s boot delay. Purple reports state via its console.
- [load-yellow-sd-wifi.yaml](load-yellow-sd-wifi.yaml) acknowledges and
  records both segments, with WiFi collection on port 8080. It has no
  forwarding route, ring cyclic sends or TX beacons. The 10 s `FULL LOAD`
  line derives each port's frames/s and utilization from RX bit deltas and
  the known frame size. The separate gateway load estimate omits stuffing.
- [fullapp-yellow.yaml](fullapp-yellow.yaml) is the #311 acceptance image. Require boot, collection serving, zero drops after boot, and minimum internal heap above 25 KB during a pull.
- [fullapp-yellow-nopsram.yaml](fullapp-yellow-nopsram.yaml) is the #311 negative control for the same boot, serving, drop and heap criteria. Expect compilation to succeed and boot to fail without PSRAM.

Hold all three boards with the bench lock. Start with the quiet selftests
and complete the power and topology checks. Keep Cyan and Purple in reset
or in their bootloaders until each is flashed so the old 125 kbit/s beacons
cannot overlap the new traffic. Flash the load images with
`script/hil/hil_flash.py` in order **Yellow → Cyan → Purple**. Confirm that
Yellow is up before starting the generators so it can ACK both segments.
Wait for a chunk to rotate, then collect it over WiFi while both generators
are running. Require simultaneous 88–90% readings, zero SD drops and no
CAN errors. Stop the run if either segment exceeds 90% or shows CAN errors.
The offered-load calculation assumes ACKed, error-free traffic.
Stop both generators before resetting or reflashing Yellow to avoid
unacknowledged retransmissions. The regular `sd_check.py` campaign uses
the ring WiFi image for its OTA step.

For the full-card restart check, flash [load-yellow-sd-fill.yaml](load-yellow-sd-fill.yaml)
on Yellow and run both generators until Yellow logs `card full (retention off)`
and the writer stops. Stop the generators, then flash
[load-yellow-sd-wifi.yaml](load-yellow-sd-wifi.yaml) with the same card.
Expect the `retention: card … full at mount` line. Restart the generators and
check that logging continues with zero new drops.

After collection, stop both generators by holding them in reset or in the
bootloader. Restore the standard `ring-*.yaml` gate images with
`script/hil/flash.sh yellow cyan purple`. `verify.py` refuses the load
images and requires the matching gate images flashed in its held session.

## LEDs

Hue is identity: Cyan cyan, Yellow yellow. Brightness is state: steady 20% idle,
20↔35% activity, a 35% fault blip. Always below 40%; red is reserved for errors.
Yellow uses SM16703 timing on GPIO25 with four LEDs and ≥1ms refresh spacing
(B-037 requires ≥80us reset). Purple has no LED and reports through its console.

## Bench hygiene

A held board is not a reach fault: lock refusals write no selftest report or
reach row. Acquire ownership before diagnosing reach.

Clear DTR/RTS **before opening** a console. Native USB boot controls and CP2102
reset lines must not be asserted by a read-only capture. All readers here use
that pattern. Topology/verify captures do not intentionally reset boards and
can observe a run; they still need exclusive console ownership.

Flashing, explicit Purple MAC confirmation and `reset_all` really reset their
selected boards. Stop the prior load before echo, stage every quiet selftest,
then reset. A board that enumerates may still be in ROM or unreachable: USB
identity alone is not reach evidence. Diagnose reach first; avoid indiscriminate
hub/source resets, which also lose Cyan's PD contract.

A reset during SD writes can wedge a card; retention can delete chunks on a
timer. No SD stress/retention/format procedure is part of R1, and no retired
Orange SD config is silently mapped to Yellow. See `P9-RUNBOOK.md` for current
supported roles and deferred evidence.

## can_gateway check (#74, #140)

`gateway_check.py` grades the `gw-*` images (they transmit). Run it in one held
session and restore the ring images afterwards; logs go outside the repo.

```sh
for b in cyan yellow purple; do
  .venv/bin/python script/hil/hil_flash.py $b tests/hil/gw-$b.yaml || exit 1
done
.venv/bin/python script/hil/gateway_check.py capture "$LOGS"   # 100 s, exit 0 = all rows
# verify.py with the #74 rule loaded:
script/hil/flash.sh cyan purple && .venv/bin/python script/hil/hil_flash.py yellow tests/hil/ring-yellow-e2e.yaml &&
.venv/bin/python script/hil/verify.py --seconds 45 --min-laps 75
```

## Bus-off check (#298, #70, #77, #331)

`script/hil/busoff_check.py` is the bus-off gate for can_gateway. A neighbour hits the frames of the
port under test with a short dominant pulse until its TEC passes 255, or the board loses its own RXD
in the GPIO matrix; no cable or supply is touched. `--list` prints the rows and their images:

| Rows | Proves |
| --- | --- |
| `base-can1`, `base-can2`, `base-cyan` | Single bus-offs on both C5 ports and on the C6: recovery, no duplicate or stale frame, and every missing number was refused or counted as `tx_fail`. |
| `fifo-purple` | The same on the classic ESP32 with frames in the driver queue. |
| `c5-can1`, `c5-can2` | [#70](https://github.com/kipp-ing/ESPCars/issues/70): bus-off with frames mounted and queued, then a full drain of `outstanding` and the pool. Prints `tx_slot_num`, the failed completions while bus-off and their order. |
| `flap-can1`, `flap-can2` | [#77](https://github.com/kipp-ing/ESPCars/issues/77): one forwarding port flaps for 60 s, the sibling loses no received frame, its shed counter follows the wire and its decode sensor keeps updating. |
| `rxd-cyan` | [#298](https://github.com/kipp-ing/ESPCars/issues/298): no mute port after 283 ms and 200 ms of recessive RXD. |
| `errata-purple` | [#331](https://github.com/kipp-ing/ESPCars/issues/331): the classic ESP32 takes the full recovery and sends again after the driver's errata reset has ended a bus-off. The image does that reset itself at every first bus-off: noise alone gave none in 230 runs. |

The flapping rows ask for one bus-off per second, but the recovery backoff doubles from 100 ms to
3.2 s and resets only after 10 s without bus-off. That allows about 21 bus-offs in 60 s, one per 3.4 s
in the end. The row prints the measured rate and fails below 70 % of that.

The injector boots disarmed, listens for 5 s and locks itself on an ID outside its bench list. One
command gives at most 48 pulses, 60 shots or 60 s ([busoff_bench.h](busoff_bench.h)). Never connect
these images to a vehicle.

Build outside the lock, then run the session. It flashes each setup, captures its rows, grades them,
restores the ring images and runs `verify.py`:

```bash
for f in inj-cyan inj-purple inj-yellow inj-yellow-b vic-cyan vic-purple vic-yellow \
         gate-yellow flap-yellow rx-cyan rx-purple rx-yellow; do
  .venv/bin/esphome compile "tests/hil/busoff-$f.yaml" || break
done
for b in cyan yellow purple; do .venv/bin/esphome compile "tests/hil/ring-$b.yaml" & done; wait
.venv/bin/python script/hil/bench_lock.py run --purpose "busoff_check" cyan yellow purple -- \
  script/hil/busoff_session.sh "$(mktemp -d)/busoff"
```

The session takes `--quick` (fewer shots, 20 s of flapping) and `--only ROW[,ROW]`. Exit 0 means every
selected row passed and `verify.py` is green; 1 a row failed, 2 a row did not run. Regrade the
evidence with `busoff_check.py --grade OUT/rows`; a quick capture never answers for the full gate.

### Stalled recovery on the classic ESP32 (#328)

`busoff-rx-purple.yaml` with Yellow on `busoff-rx-yellow.yaml` as the listener. The console line
`RX can0 T Q F 50 0 40 0` gives 40 runs with 50 ms of random levels on Purple's RXD, which end before the
first recovery attempt. Random levels must already cause the bus-off: after a bus-off from a recessive RXD
(kind `Y`) REC stays 0. Every run prints one `RXQ` line: REC before and after the recovery start, recovery
start to ACTIVE (11.0-11.3 ms at 125 kbit/s, sampled every 250 us), ACTIVE to the first frame and the highest
TEC after it (0). The batch line must say `mute=0`. A stalled run prints its register trace, then what a repeated `twai_node_recover()` and a
cleared REC change; the last number of the command selects how ([busoff_rx.h](busoff_rx.h)).

## UDS timing on segA

Use the isolated Cyan–Yellow pair at 125 kbit/s. Build and flash Yellow's
`diag-yellow-uds.yaml` before profiling Cyan's `diag-cyan-uds.yaml`. The two
images use the fictional MINI address pair (request `0x7E7`, response `0x7EF`)
and have separate build directories from the ISO-TP diagnostic images.
Hold both boards in one existing bench session for flash and capture.

From the ESPCars worktree, inside that session. `R` is the read-only esp_timing
clone; every `profile` run, `--untraced` included, builds through its wrapper
`$R/scripts/esphome.sh`, because plain ESPHome fails for lack of esp_timing's
launch index ([#96](https://github.com/kipp-ing/ESPCars/issues/96)):

```bash
R=$HOME/.local/state/kipp-bench/esp_timing-ro
.venv/bin/python script/hil/hil_flash.py yellow tests/hil/diag-yellow-uds.yaml
$R/.venv/bin/python $R/scripts/esp_timing.py profile "$PWD/tests/hil/diag-cyan-uds.yaml" \
  --board A0:F2:62:45:E0:C0 --esphome "sh $R/scripts/esphome.sh" --untraced --seconds 30 \
  --latency cg_fwd cg_obs uds_rtt uds_gap --memory-tasks loopTask
```

For publish latency, replace `uds_gap` with `uds_pub` and pass
`--esphome "sh $R/scripts/esphome.sh -s uds_followup_flag -DESPCARS_UDS_LATENCY_PUB"`
using `-DESPCARS_UDS_LATENCY_PUB` as the build flag value. The ESPHome interval
substitution is `uds_interval` (default `1ms`).

Cyan waits for the measured 12 V rail before starting CAN. Its 10 s
`UDS role=tester` lines show cumulative accepted responses, error callbacks
(including timeouts), timeouts, and valid publications from one reference
binding per DID. DID `0x0318` requires session and security access and stays
bound on demand. Yellow's `UDS role=ecu` lines show admitted positive and
NRC `0x31` replies, transport errors, and completed RX/TX messages. Compare
deltas between summaries after startup.

## U13 UDS P9 on segA

Use the isolated Cyan bus0–Yellow can1 pair at 125 kbit/s. These images only
transmit on the fictional MINI bench pair, `0x7E7` and `0x7EF`. Cyan starts CAN
after the measured rail passes `rail_guard`, then sends one start marker.
Yellow owns the step clock and returns markers on `0x7EF`, so a zero-TX step
contains no Cyan control frames. Both consoles record step boundaries in their
local clocks. Step 4 sends NRC `0x31` to retire the remaining poll before the
isolated action windows. Step 24 ends the run and reports observer drops.

The Cyan build validates against the stock mini catalog and reads the flashed
`diag` partition at runtime. All five runs reuse the same firmware. The grader
identifies the run by the CRC Cyan computes from the flashed blob. The
`catalogs` command uses the repo writer to generate the three variants, and
copies the stock `mini.dcat` and `mini-multi.dcat` into the run directory.
Use a fresh scratch directory for each campaign.

From the repo root, build outside the lock:

```bash
export UDS_P9_DIR="$(mktemp -d)"
.venv/bin/python script/hil/uds_p9.py catalogs "$UDS_P9_DIR"
.venv/bin/esphome compile tests/hil/diag-cyan-uds-p9.yaml
.venv/bin/esphome compile tests/hil/diag-yellow-uds-p9.yaml
```

Upload the prebuilt images, flash each catalog, and capture both consoles
inside one bench session. Resolve the USB ports again after each reset or
upload. `ports.py <board>` applies the normal manual-upload ownership and
flash-proof invalidation rules.

```bash
.venv/bin/python script/hil/bench_lock.py run --purpose "U13 UDS P9" cyan yellow -- sh -ec '
  py=.venv/bin/python
  yellow_port=$($py script/hil/ports.py yellow)
  .venv/bin/esphome upload tests/hil/diag-yellow-uds-p9.yaml --device "$yellow_port"
  cyan_port=$($py script/hil/ports.py cyan)
  .venv/bin/esphome upload tests/hil/diag-cyan-uds-p9.yaml --device "$cyan_port"
  for run in mini unsafe missing forged multi; do
    cyan_port=$($py script/hil/ports.py cyan)
    $py script/uds_catalog.py flash "$UDS_P9_DIR/$run.dcat" \
      --build-dir tests/hil/.esphome/build/mr-cyan-uds-p9 \
      --port "$cyan_port" --esptool .venv/bin/esptool
    $py script/hil/uds_p9.py capture "$UDS_P9_DIR/$run"
  done
'
.venv/bin/python script/hil/uds_p9.py grade \
  "$UDS_P9_DIR"/{mini,unsafe,missing,forged,multi}
```

Each capture resets both held boards and takes 45 seconds. The five captures
take 3 min 45 s plus resets and uploads. Allow about 6–8 minutes in the
session and up to 15 minutes for the campaign with cached builds. Initial
toolchain setup is outside the lock. The grader exits 0 only when all five
captures and every check pass. Keep both logs from each run with the verdict.

| Grader row | Capture | Step(s) | Evidence |
| --- | --- | --- | --- |
| P9-09a | `unsafe` | 1, 23 | Cleared SAFE_READ on `DT_Mini_Voltage`. No voltage polling or on-demand frames. The other group keeps polling. |
| P9-09b | `missing` | 1–23 | MINI is absent from the flashed catalog. No post-handshake tester frames and each action reports refusal. |
| P9-09-cadence | `mini` | 1 | Both SAFE_READ requests maintain a 400 ms cadence. |
| P9-09-read | `mini` | 5 | `uds.read` of the on-demand mini temperature group sends once and publishes 7 °C. |
| P9-09e | `forged` | 1–23 | SAFE_READ asserted on the existing routine SID. The entire catalog is refused and no post-handshake tester frames appear. |
| P9-09-multi | `multi` | 1, 5 | Firmware selects the named MINI ECU in `mini-multi.dcat` and reads its groups. |
| P9-14-execute | `mini` | 6 | `RT_Mini_Routine_Start` sends the exact request and accepts the positive response ([#72](https://github.com/kipp-ing/ESPCars/issues/72)). |
| P9-14-raw-static, P9-14-raw-template | `mini` | 7, 8 | Each action sends its exact bytes and accepts one response. |
| P9-14-raw-33, P9-14-raw-29 | `mini` | 9, 10 | Separate raw-buffer and transport-capacity errors, each with zero tester frames. |
| P9-14-busy, P9-14-unsupported | `mini` | 2, 3 | NRC `0x21` backs off to 800 ms and recovers to 400 ms. NRC `0x31` suspends voltage while state polling continues. |
| P9-14-delay | `mini` | 2, 3 | The busy and unsupported poll errors occur before the first delayed callback resumes. Each callback retains its original reason. |
| P9-14-P2-from-sent | `mini` | 11 | A 27-byte request spans more than P2 under Yellow's 100 ms STmin. The silence timeout occurs one P2 after the final CF. |
| P9-14-P2-slide | `mini` | 12 | A slow positive response spans three FC blocks and completes beyond initial P2. |
| P9-14-P2-star | `mini` | 13 | Two pending NRCs extend P2. Slow foreign reassembly completes, followed by a gap longer than P2 and a positive response within P2*. |
| P9-14-warning | `mini` | 14, 15 | Silence produces one warning edge. The next accepted response clears it with one edge. |
| P9-14-64-bit | `mini` | 16–22 | Raw response bytes and exact UDS extractor bits match each CSV vector, including signed and byte-swapped values. The hardware hook checks exact bits before float conversion. |

## CCP check on segA

`script/hil/ccp_check.py` runs the CCP rows of [#142](https://github.com/kipp-ing/ESPCars/issues/142)
and reproduces [#322](https://github.com/kipp-ing/ESPCars/issues/322) items 1 and 4 on the isolated
Cyan bus0–Yellow can1 pair: [diag-cyan-ccp.yaml](diag-cyan-ccp.yaml) is the master,
[diag-yellow-ccp.yaml](diag-yellow-ccp.yaml) a simulated slave with a fictional station and data.
Never point the master at an ECU. It listens for at least 5 s before its first frame and stays
silent if anything is on the segment. Exit 0 means all rows passed; the `#322` rows pass while the
current behaviour reproduces, so a fix for #322 has to change them.

Compile the two images and the three ring images outside the lock, then from the repo root:

```bash
export CCP_DIR="$(mktemp -d)"
.venv/bin/python script/hil/bench_lock.py run --purpose "ccp check" cyan yellow purple -- bash -c '
  restore() { script/hil/flash.sh && .venv/bin/python script/hil/verify.py --seconds 45 --min-laps 75; }
  trap "restore || exit 1" EXIT
  .venv/bin/python script/hil/hil_flash.py yellow tests/hil/diag-yellow-ccp.yaml &&
  .venv/bin/python script/hil/hil_flash.py cyan tests/hil/diag-cyan-ccp.yaml &&
  .venv/bin/python script/hil/ccp_check.py capture "$CCP_DIR" &&
  .venv/bin/python script/hil/ccp_check.py grade "$CCP_DIR"
'
```

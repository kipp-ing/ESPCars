# Using `can_gateway` — a CAN observer, decoder and gateway in an ESPHome project

Supported platform: **ESP32 with ESP-IDF only**. Arduino and non-ESP32
targets are rejected during config validation. TWAI-capable variants only.

A practical guide: what the component does, how a project is actually put
together, and the end-to-end workflow from a wired-up transceiver to decoded
entities and (if you need it) a bridged bus. This document only covers the
*how*; there is no separate design doc for `can_gateway` — the C++ sources
(`can_gateway.cpp`, `gateway_core.h`) carry the "why" in their own comments,
and §8 points at the specific ones worth reading.

## 1. The shape of it

```
one port, no routes                  two ports, routes:
────────────────────                 ──────────────────────────────────
observe + decode + send on           port A ──[rule table]──▶ port B
one bus — the safe starting          port B ──[rule table]──▶ port A
shape; nothing can bridge            (bridging is two independent,
because there is nowhere             one-directional routes — declare
else to forward to)                  only the one(s) you need)
```

`can_gateway` runs entirely in the ESP-IDF TWAI (CAN) driver's ISR/loop
context on the ESP32. A **port** is one physical CAN controller: pins, bit
rate, its own RX/TX queues. A **route** is a one-directional link from one
port to another, carrying a rule table (accept/drop/modify, matched
in order); declaring a route is what turns two ports into a bridge. With no
`routes:` at all, one or two ports are independent single-bus nodes: read
with `sensor:`/`binary_sensor:`/`text_sensor:` decode entities or a raw
`on_frame:` sniffer, write with `can_gateway.send`. Bridging genuinely needs
two on-chip TWAI controllers; observing/decoding/sending needs one, which is
why observe-only configs run on far more targets than bridging ones (§15 of
the research behind this guide, distilled into §5's target table).

Two things make this different from a normal ESPHome sensor component:

- **There is no signal-decode step by default.** A decode `sensor:`/
  `binary_sensor:`/`text_sensor:` entry names exactly one CAN ID plus a byte
  or bit position — there is no DBC parser in firmware. `script/dbc2yaml.py`
  (§8) turns a DBC's `SG_`/`BO_`/`VAL_` definitions into that YAML
  mechanically, the same role `uds_catalog.py` plays for `uds`, but the DBC
  itself never ships to the device — only the positions it implies do.
- **Nothing is transmit-gated behind a flag.** Unlike `uds`'s
  `allow_active_services`, there is no opt-in switch that has to be flipped
  before `can_gateway.send`, `cyclic_sends:`, or a `routes:` bridge can put a
  frame on the wire. The gate is the YAML shape itself — declare a second
  port and a route, or a `cyclic_sends:` entry, or call `can_gateway.send`,
  and it transmits from boot. The optional transmit switch defaults on; it
  can only turn transmission off. §6 covers what "passive" actually has to look
  like in a config as a result.

## 2. The three things a working setup needs

1. **A transceiver wired to `rx_pin`/`tx_pin`** on a free TWAI-capable
   controller (any ESP32 variant has at least one; §5 lists which variants
   have two). `bit_rate` is the other required key — it must match every
   other node already on that bus.
2. **Firmware YAML** — one or two `can_gateway.ports:` entries, decode
   `sensor:`/`binary_sensor:`/`text_sensor:` entries for the signals you
   want, and (only if you're actually bridging) a `routes:` block naming
   which port forwards to which.
3. **Nothing to read back offline.** Like `linbus` and unlike `sd_logger`,
   there's no workstation tool — every fact about what a flashed image is
   doing comes from the live log: `dump_config` at boot, the periodic
   statistics line, and the entities themselves. `script/dbc2yaml.py` is a
   build-time helper, not a runtime one.

## 3. Workflow, step by step

### 3.1 Wire it, start as a single-bus observer

```yaml
external_components:
  - source: github://kipp-ing/ESPCars@v0.2
    components: [can_gateway]

can_gateway:
  id: gw
  ports:
    - id: car
      rx_pin: GPIO25
      tx_pin: GPIO26
      bit_rate: 500kbps
      observe_queue_depth: 48    # raise it on a busy bus feeding several decode entities

sensor:
  - platform: can_gateway
    port_id: car
    can_id: 0x2A0
    offset: 2
    length: 2
    byte_order: big
    name: "Engine RPM"
    filters: [{multiply: 0.25}]
```

`rx_pin`/`tx_pin`/`bit_rate` are the only required port keys. One port with
no `routes:` **cannot forward anything** — there's no second port to send
to — which makes it the safe default shape to start a bus you don't fully
understand yet: full sub-component test (`tests/components/can_gateway/
common_monitor.yaml`) even calls `can_gateway.send` from this exact shape,
because a single-bus node is a legitimate read-and-write node, just never a
bridge. Add a second port and a `routes:` block only once you actually need
to move frames between two buses (§3.4).

### 3.2 Read a signal — decode `sensor:`/`binary_sensor:`/`text_sensor:`

A decode entity names a port, a CAN ID, and a position — nothing else. Two
position forms, mutually exclusive:

```yaml
sensor:
  - platform: can_gateway
    port_id: car
    can_id: 0x2A0
    offset: 2          # byte-aligned form: 0-7
    length: 2           # 1-4 bytes (≤32-bit decode only)
    byte_order: big
    signed: false
    name: "Engine RPM"
    filters: [{multiply: 0.25}]
  - platform: can_gateway
    port_id: car
    can_id: 0x2A0
    bit_offset: 24      # bit-level form: 0-63
    bit_length: 4        # 1-32 bits
    name: "Selected gear"
    throttle: 200ms
    sna: all_ones        # raw 0xF here means "not available" -> NAN, not gear 15
  - platform: can_gateway
    port_id: car
    can_id: 0x2A0
    bit_offset: 36      # Motorola: the DBC start bit verbatim = the MSB
    bit_length: 13
    byte_order: big
    name: "Pack voltage"
    filters: [{multiply: 0.1}]
```

The bit-level form takes a DBC position as written. `byte_order: little`
(Intel, `@1`): `bit_offset` is the LSB and the field is bits
`[bit_offset, bit_offset + bit_length)` of the payload read as one 64-bit
little-endian word. `byte_order: big` (Motorola, `@0`): `bit_offset` is the
**MSB** in DBC "sawtooth" numbering (bit b of byte B = 8·B + b); from there
the field runs down within the byte and continues at bit 7 of the **next**
byte — `bit_offset: 4, bit_length: 13` is byte 0 bits 4..0 plus all of byte 1.
A Motorola field that would leave byte 7 is rejected at config time.

`sna:` is tested against the **raw extracted value**, before sign extension
and before ESPHome `filters:` — give the unsigned raw bit pattern a DBC
reserves, or the literal `all_ones` for that convention. `binary_sensor:`
takes a whole-frame `bit:` (0-63) instead of offset/length; `text_sensor:`
takes `offset`/`length`/`byte_order` plus a `map:` of raw integer → string,
publishing unmapped values as raw hex rather than failing. A frame shorter
than a decode entity's position is skipped, not zero-filled — that's a
normal, silent no-publish, not a defect.

For a real DBC instead of hand-transcribing bit offsets, generate the
decode YAML instead of writing it by hand:

```bash
script/dbc2yaml.py my-car.dbc --id 0x100 --id 0x101 --port car > decode.yaml
```

See `tests/hil/decode-example.yaml` for a worked example, including the
`sna: all_ones` control-sensor pattern that proves the decode path is
actually live rather than silently NaN-ing everything.

For raw access to every frame regardless of ID, `on_frame:` on a port is a
sniffer, not a decode entity — it fires with `can_id`, `data` (an owning
eight-byte value), `dlc`, `extended`, and `rtr` bound as lambda variables.
Each automation retains its own bytes across `delay:` actions, without a
payload heap allocation. Read only `dlc` bytes; an RTR frame keeps its `dlc`
but its `data` is all zeros. Existing `data[i]` expressions and calls taking
`const uint8_t *` still work; a separately retained pointer borrows the value's lifetime:

```yaml
can_gateway:
  ports:
    - id: car
      rx_pin: GPIO25
      tx_pin: GPIO26
      bit_rate: 500kbps
      on_frame:
        - then:
            - lambda: |-
                ESP_LOGD("sniff", "%s%03X [%u]%s", extended ? "x" : "",
                         (unsigned) can_id, dlc, rtr ? " rtr" : "");
```

Decode entities ignore RTR frames even when their DLC is nonzero; raw
`on_frame` and `last_frame` observation still include those frames. Entities
without ESPHome filters publish only when the decoded value changes. With
`filters:` configured, every valid sample enters the filter chain, subject
to an explicitly configured numeric/text `throttle:`. This lets timeout,
window and sample-count filters observe a steady signal.

Every key a port subscribes shares one budget of 128 distinct
`can_id`/`use_extended_id` pairs: its decode entities (all three platforms),
each isotp `rx_id` (uds included) and its ccp hub's receive IDs. Entities on
one ID share a slot. More is a config error (V48), unless the port has
`on_frame`, which observes every frame.

### 3.3 Bridge two buses — `routes:` and filters

```yaml
can_gateway:
  id: gw
  ports:
    - id: port_a
      rx_pin: GPIO3
      tx_pin: GPIO2
      bit_rate: 125kbps
    - id: port_b
      rx_pin: GPIO11
      tx_pin: GPIO10
      bit_rate: 125kbps
  routes:
    - id: route_ab
      from: port_a
      to: port_b
      default_action: drop      # bench-safe: nothing crosses unless a rule says so
      filters:
        - can_id: 0x100
          modify:
            can_id: 0x200        # ID-translate on the way through
        - id: charge_limit        # a rule id makes its modify values runtime-updatable
          can_id: 0x355
          modify:
            can_id: 0x581
            data:
              - index: 2
                value: 0x64        # patch byte 2 to a fixed value
        - can_id: 0x700
          can_id_mask: 0x780       # wildcard match
          action: drop
```

A route is one-directional; a two-way bridge is two routes (`from`/`to`
swapped), each with its own rule table. Rules are matched in order; the
first match wins, `default_action` decides everything that falls through.
`modify:` needs at least one of `can_id`/`use_extended_id`/`data`; a byte
index can only be patched once per rule. Give a rule an `id:` only if you
want `can_gateway.set_patch` to update its `modify` values at runtime — a
rule id with no `modify:` block is rejected at config time, since there
would be nothing for `set_patch` to target.

**Bridging needs two ports on a chip with two on-chip TWAI controllers**
(C5, C6, P4 — §5); declaring `routes:` on a chip with only one controller fails at `esphome config` (§7). `tests/components/
can_gateway/common_bridge.yaml` is the minimal always-on two-port bridge —
deliberately stripped of every diagnostic surface (no `statistics:`, no
decode entity, no switch) to prove the plain forwarding path compiles clean
on its own.

### 3.3a Rewrite signals in flight — `modify.signals`, `set_signal`, `e2e`

`modify.data` patches whole bytes (with a mask). `modify.signals` patches a
field by its DBC position — Intel or Motorola, any width up to 32 bits — and
`can_gateway.set_signal` changes it at runtime in physical units:

```yaml
can_gateway:
  routes:
    - id: to_ecu
      from: car
      to: ecu
      filters:
        - id: current_limit           # needed for set_signal
          can_id: 0x1D0
          modify:
            signals:
              - bit_offset: 4           # Motorola 13-bit field, DBC start bit
                bit_length: 13
                byte_order: big         # no value: passes through until set_signal
              - bit_offset: 24          # Intel 8-bit field, stamped from boot
                bit_length: 8
                value: 0x3C             # RAW value
            e2e:
              crc_byte: 7               # keep the frame's CRC valid (see below)

number:
  - platform: template
    name: "Current limit"
    min_value: 0
    max_value: 400
    step: 0.5
    optimistic: true
    set_action:
      - can_gateway.set_signal:
          id: current_limit
          bit_offset: 4
          bit_length: 13
          byte_order: big
          value: !lambda "return x;"    # physical; NAN = pass-through again
          factor: 0.1                    # raw = round((value - offset) / factor)
          offset: 0
          enabled: true                  # templatable; false = pass-through
```

The ISR path is unchanged — the value is converted once in loop context and
published into the rule's double-buffered AND/OR mask, which the ISR stamps
onto every forwarded frame. `set_signal` can only reach a field the rule
declared (checked at config time, and fenced again at runtime); signals and
`data` entries must not share a bit. The value saturates at the field's
range (two's complement with `signed: true`).

**`e2e` — CRC repair.** Many frames end in a CRC-8 plus a message counter;
change one bit and the receiver drops the frame. With `e2e:` the gateway
corrects the CRC byte by the CRC of *what it changed*:
`crc(new) = crc(old) ^ L(old ^ new)`, where `L` is the plain CRC (init 0,
no xor-out). A CRC is affine for a fixed length, so this is exact **without
knowing init, xor-out or a leading data-ID** — only the polynomial
(`polynomial`, default `0x1D` = SAE J1850, MSB-first) and the covered bytes
(`first_byte` default 0, `last_byte` default `crc_byte - 1`). An unpatched
frame keeps its CRC bit for bit; a frame that arrived with a bad CRC keeps
exactly that error. The message counter is forwarded untouched. Not covered:
reflected CRCs, CRCs wider than 8 bits, and a data-ID appended after the data.


One-shot, from an automation:

```yaml
esphome:
  on_boot:
    then:
      - can_gateway.send:
          port: port_a           # omittable if this is the gateway's only port
          can_id: 0x100
          data: [0x01, 0x02, 0x03]
      - can_gateway.send:            # templatable id and data
          can_id: !lambda "return 0x18DAF110;"
          use_extended_id: true
          data: !lambda 'return {(uint8_t) (millis() & 0xFF), 0x02};'
      - can_gateway.send:               # string payload, like canbus.send
          can_id: 0x101
          data: "abc"
```

`can_gateway.inject` is the same action under its pre-v0.6 name — it still
works, logged once per build as deprecated (`'can_gateway.inject' is
deprecated and will be removed in a future release. Rename it to
'can_gateway.send'; the options are identical.`). Neither action works on a
`listen_only` port, and RTR frames can't carry a literal `data` list (an RTR
frame carries no data by definition). `can_gateway.send` and `cyclic_sends`
always transmit an RTR frame with DLC 0; there is no way to request a remote
frame with a nonzero DLC from them. Forwarding is different: a forwarded RTR
frame keeps the DLC it arrived with.

Cyclic (timed) sends are declared once at the gateway level and start
running from boot unless `enabled: false`:

```yaml
can_gateway:
  cyclic_sends:
    - id: heartbeat
      port: port_a
      can_id: 0x700
      interval: 100ms
      data: [0x01, 0x00]
    - id: keepalive
      port: port_b
      can_id: 0x18FF0102
      use_extended_id: true
      interval: 500ms
      enabled: false
```

```yaml
# update the staged payload and/or start/stop from an automation
- can_gateway.set_cyclic_data:
    id: heartbeat
    data: !lambda "return {(uint8_t) (millis() & 0xFF), 0x00};"
- can_gateway.start_cyclic: heartbeat
- can_gateway.stop_cyclic: keepalive
```

An enabled sender schedules its first frame one interval after the gateway
ports start. Starting a stopped sender with `can_gateway.start_cyclic` also
waits one interval. The scheduler runs on the main-loop task and honours
intervals down to about 1 ms.

**Upgrading from loop-paced cyclic sends:** intervals below about 16 ms produce
more frames per second. A 4 ms interval schedules 250 frames/s and a 10 ms
interval schedules 100 frames/s when TX capacity allows. Configuration
validation warns when the combined cyclic traffic for a port could exceed
50% of its bit rate, using the configured payload lengths and worst-case CAN
bit stuffing.

If the TX queue or inject slot pool is full, the sender retries 1 ms later
within the same period. At the next deadline it drops any outstanding retry
and attempts the new period. Each capacity refusal counts in `inject_refused`;
a tick that succeeds on retry still delivers its frame. Other refusals wait
until the next period. A stalled main loop skips missed periods.

### 3.5 Bus-off recovery

The first loop-observed transition out of bus-off counts as recovery, including
ERROR_WARNING or ERROR_PASSIVE. It fires `on_recovered` once, clears the bus-off
sensor, increments `recoveries` and starts the backoff reset window. A later
transition to ERROR_ACTIVE does not count again. If the port recovers and goes bus-off
again before the loop looks, that is still the same outage: no trigger, sensor change,
log line or `recoveries` count, only `tx_fail` counts the lost frames.

No YAML tunes the recovery schedule — it's a fixed exponential backoff (100
ms doubling to a 3.2 s cap, `gateway_core.h`'s `RecoveryBackoff`) that only
resets to the base delay after the bus has stayed healthy for 10 s, so a
permanently dead bus settles at retrying every 3.2 s instead of flapping at
~5 Hz forever. On the classic ESP32, receive errors during the outage would block
the recovery for good (chip errata); each attempt clears them first. The only
config surface is a pair of plain (argument-less) triggers per port:

```yaml
can_gateway:
  ports:
    - id: port_a
      rx_pin: GPIO3
      tx_pin: GPIO2
      bit_rate: 125kbps
      on_bus_off:
        then:
          - lambda: 'ESP_LOGW("app", "port A bus-off");'
      on_recovered:
        then:
          - lambda: 'ESP_LOGI("app", "port A recovered");'
```

The firmware logs the same transition on its own:

```
[W][can_gateway:XXX]: Port 0: bus-off, starting recovery
[I][can_gateway:XXX]: Port 0: recovered
```

A port whose *forwarding* stops for any reason — **shed** before forwarding was
attempted (the transmit switch turned off (§6), the destination's bus-off, no free
route TX slot), or refused late by the destination's full TX queue, which is not
shed (`docs/sd_logger-user-guide.md` §3.4; the no-free-slot shed and the late
refusal both count in `tx_full`) — keeps
observing, tapping and counting the whole time; only the forward itself
stops. (A port in bus-off of its own receives nothing, so it has nothing to
forward; there is no separate gate for it.) That was Issue #1 (`docs/CONVENTIONS.md`'s "known
sharp edges"), fixed 2026-07-25: a healthy port used to go silent on every
counter, not just its forwarding, whenever its sibling shed a frame for any
reason. If a route's `disabled`/`bus_off`/`tx_full` diagnostic counter (§5)
is climbing while the *source* port's own `observed`/`bus_load` counters
keep moving, that's the fixed, expected behavior — the source is fine, the
destination is the one to look at.

### 3.5a A port that waits for its bus (ESP32-C5)

The C5 controller starts only after its RXD was recessive for 11 bits in a row. If that does not
happen within 480 bit times at boot (shorted bus, unpowered or dead transceiver, traffic without
a gap at a wrong bit rate), the port waits and the rest of the node runs:

- log at ERROR: `Port N: not started, no bus idle on RXD (GPIOx) within 480 bits: ...`, the
  component has the error status, and `dump_config` shows `NOT STARTED`
- the port sends nothing, not even ACKs. Sends to it are refused with "port not running", isotp,
  uds, ccp and `sd_logger` report it as `not running`, and its `bus_off` sensor has no state yet
- routes from or to it are not wired, so the other port's `disabled`/`bus_off`/`tx_full` route
  counters do not move
- one attempt per second; when the bus is idle the port starts by itself and logs
  `Port N: bus idle seen, started`. Nothing from the waiting time is sent late

Each attempt holds the main loop for up to 480 bit times: 1 ms at 500 kbit/s, 48 ms at
10 kbit/s. Other chips do not wait for the bus and start at once.

### 3.5b A TX pin that is also U0TXD

The boot ROM prints its log on U0TXD (GPIO11 on the ESP32-C5, GPIO16 on the C6, GPIO1 on the ESP32). If a transceiver
hangs on that pin, every restart by software, OTA or panic puts the log on the bus. Measured on the C5 at 500 kbit/s:
22 ms of dominant pulses, and the sending peer went bus-off in 11 of 11 restarts. A pull-down on the standby pin does
not help, because the transceiver is still active when the ROM starts to print. Choose another pin if you can.
Otherwise suppress the log at boot:

```yaml
esphome:
  includes:
    - rom_log.h # contains: #include "esp32c5/rom/rtc.h"
  on_boot:
    - priority: 900
      then:
        - lambda: rtc_suppress_rom_log();
```

The setting survives a restart by software and a panic, not a power loss. With it, 6 of 6 restarts under traffic caused no
bus-off. The first update to such an image still restarts from the old one and prints once more. Power-up is not measured.

### 3.6 Flash, confirm from the log

```
[C][can_gateway:XXX]: CAN gateway:
[C][can_gateway:XXX]:   Transmit: enabled
[C][can_gateway:XXX]:   Interrupt priority: 2
[C][can_gateway:XXX]:   Port 0 (TWAI0):
[C][can_gateway:XXX]:     TX pin: GPIO2, RX pin: GPIO3
[C][can_gateway:XXX]:     Bit rate: 125000 bit/s
[C][can_gateway:XXX]:     TX queue depth: 8
[C][can_gateway:XXX]:     Hardware filter offload: NO
[C][can_gateway:XXX]:   Port 1 (TWAI1):
[C][can_gateway:XXX]:     TX pin: GPIO10, RX pin: GPIO11
[C][can_gateway:XXX]:     Bit rate: 125000 bit/s
[C][can_gateway:XXX]:     TX queue depth: 8
[C][can_gateway:XXX]:     Hardware filter offload: NO
[C][can_gateway:XXX]:   Route: port 0 -> port 1
[C][can_gateway:XXX]:     Rules: 4, default: drop
[C][can_gateway:XXX]:     Slots in use: 0/10
[C][can_gateway:XXX]:   Cyclic send: port 0, ID 0x700, every 100 ms, running: YES
[C][can_gateway:XXX]:   Statistics log interval: 30000 ms
[C][can_gateway:XXX]:   Per-ID timings: YES
```

A single-bus observer's block is much shorter — no `Route:` or `Cyclic
send:` lines at all, because those loops are simply empty:

```
[C][can_gateway:XXX]: CAN gateway:
[C][can_gateway:XXX]:   Transmit: enabled
[C][can_gateway:XXX]:   Interrupt priority: 2
[C][can_gateway:XXX]:   Port 0 (TWAI0):
[C][can_gateway:XXX]:     TX pin: GPIO26, RX pin: GPIO25
[C][can_gateway:XXX]:     Bit rate: 500000 bit/s
[C][can_gateway:XXX]:     TX queue depth: 8
[C][can_gateway:XXX]:     Hardware filter offload: NO
[C][can_gateway:XXX]:   Statistics log interval: 30000 ms
```

`Hardware filter offload: NO` here is expected, not a problem: any port with
a decode/diagnostic/observe consumer needs every frame to reach software, so
the hardware acceptance filter stays open. `Listen only:`, `Self test
(bench aid):` and `Open-drain TX (bench aid):` lines only print when set —
the latter two are bench aids for sharing one wire between two
transceiver-less controllers, never for a real vehicle bus.

### 3.7 Watch the statistics

With `statistics:` configured, each `log_interval` (default `60s`, `0` disables
periodic logging) starts an INFO summary. It emits one port or route line per
loop pass, with ports first. A port's first line reports `TX ownership` while
seeding the load window. Later lines calculate load through the current pass.
Route lines report `forward_pool_used`. An unfinished summary produces a WARN
when the next interval restarts it.

```
[I][can_gateway:XXX]: Port 0 stats: bus load 24.3% (rx 11.9% / tx 12.4%), bus_err 0, err_events 3, tx_fail 0, TEC 0, REC 0; TX ownership: untracked_completions 0, double_release_refusals 0, outstanding 0, inject_pool_used 0, inject_isr_refusals 0, idle_skip N
```

On single-core variants with ESP-IDF 5.5 and 6.1, the gateway skips the FreeRTOS timer task notification for its
unused TWAI TX-idle event when it captures exactly one non-null event group.
The configuration dump then shows `TX-idle suppression: on, N skipped`. If
capture fails, the port starts with stock IDF notifications, logs one warning
with the capture count and IDF version, and shows
`TX-idle suppression: off (captured N groups)`. The periodic statistics field
`idle_skip N` counts skipped notifications since boot for that port. The suppression
diagnostics appear only on supported single-core builds. On the dual-core ESP32 it added
~180 µs to the receive-to-echo path on the bench (mechanism not identified, #243).

`bus_err` counts genuine faults only — TEC/REC actually moving upward,
polled every 500 ms — while `err_events` counts every raw controller error
flag including benign arbitration loss, which climbs on any bus this port
transmits into and is not itself a problem. `TEC`/`REC` at 0 with the port
otherwise healthy is normal; climbing TEC without recovering is the bus-off
warning sign (§3.5).

`statistics.id_timings: true` adds a bounded per-ID arrival-timing dump —
at most one line per port per loop pass, so a full table never blocks the
loop, resuming across passes if it doesn't finish in one:

```
[I][can_gateway:XXX]:   Port 0 ID 0x700: avg 100230 us, n 42
[I][can_gateway:XXX]:   Port 0 ID 0x18FF0102: n 1
[W][can_gateway:XXX]:   Port 0 ID table full: 3 frames untracked (raise id_timings_max)
```

Raise `id_timings_max` (default 32) if the table-full warning appears — it
means more distinct IDs crossed the port than the table can track, not that
anything was lost from the bus itself.

### 3.8 Feed `sd_logger`'s native CAN tap

`log_tap: true` on a port arms a dedicated RX-ISR ring for `sd_logger`'s
native tap (S2) — every frame the port receives, forwarded, filtered or
**shed**, lands in the file with a capture-time stamp (an RTR frame as its `r`
flag and DLC zero bytes, at most 8). `log_tap_queue_depth` (gateway-level, 64–8192)
sizes the single ring type every armed port instantiates. Without PSRAM the default
is 1024, enough for one SD write-latency spike (~280 ms at 90% load on a 500 kbps
segment). With guaranteed PSRAM it is 256, because `sd_logger`'s record ring absorbs
the spike there. To set it yourself:

```yaml
can_gateway:
  log_tap_queue_depth: 256
  ports:
    - id: port_a
      # ...
      log_tap: true
```

See `docs/sd_logger-user-guide.md` §3.2 for the `sd_logger:` side
(`can_ports:` naming the tapped port, and why it rejects a port with no
`log_tap: true`). `can_gateway` itself places no requirement in the other
direction — an armed tap with no `sd_logger` consumer is legal, just wasted.

### 3.9 Observe frames from C++

Set `observe_timestamps: true` under `can_gateway:` to expose `t_us` in the
`FrameView` received by C++ RX subscribers. The RX ISR captures the stamp before
route patches. The YAML `on_frame` arguments stay the same. The option grows each
RX observation record from 16 to 20 bytes.

Set `observe_tx: true` under `can_gateway:` to use
`GatewayPort::subscribe_tx(fn, ctx)`. Register before gateway setup, for example
from a C++ consumer's constructor. The callback takes
`(void *ctx, const esphome::can_gateway::TxFrameView &frame)` and runs in the main loop.
`frame` carries `can_id`, `data`, `dlc`, `extended`, `rtr`, `t_us` and `injected`.
Copy anything you need after the callback returns. `injected` is true for frames
from the inject path and false for forwarded frames. The timestamp is taken in
the TX completion ISR. The driver must report success and the frame must still be
tracked. Failed, dropped and untracked frames are skipped. A successful `inject()`
call confirms admission only. Use the TX callback to observe successful completion.

Both timestamps are `esp_timer_get_time()` truncated to 32 bits. They count
microseconds since boot and wrap about every 71 minutes. When the SD log tap
also captures a frame, it uses the same RX or TX timestamp.

Each port with a TX subscriber gets a separate TX ring, sized to the largest
`observe_queue_depth` among the ports. Each loop pass drains up to
`max_frames_per_loop` TX records per port in addition to the RX drain.
`GatewayPort::observe_tx_overflow()` counts the newest records dropped when
the TX ring fills. TX subscribers preserve eligible hardware filter offload.

## 4. `packages:` — splitting "this board" from "this bus setup"

Same pattern as every other component in this repo: a leaf file carries
what is genuinely per-board (pins, board type, other automations); a
package carries the `can_gateway:` block and its entities, reusable across
any board wired the same way.

```yaml
# tests/hil/ring-cyan.yaml — layers can_gateway (+ linbus) onto hil_common.yaml
packages:
  base: !include 'hil_common.yaml'   # board bring-up: LED, logger
  power: !include 'cyan_power.yaml'  # this board's USB-PD sink
  rail: !include 'rail_check.yaml'   # this board's supply measurement
```

`tests/hil/ring-cyan.yaml` is the real worked example: two ports with
cyclic sends and diagnostic sensors, alongside a `linbus:` commander on the
same board — proving the two components coexist in one firmware without
either needing to know about the other. `tests/hil/ring-yellow.yaml` is the
forwarding counterpart: a two-port bridge whose routes pass only the ring's
token and load IDs.
`tests/hil/decode-example.yaml` is the worked example for the other end of
the spectrum: a genuinely passive single-port decode config, with its own
header comment spelling out exactly why it cannot transmit (§6).

## 5. Config reference

### `can_gateway:` (one instance)

| key | meaning |
|---|---|
| `id` | this gateway's id |
| `ports` | required, 1–2 entries — see below; capped by the target's on-chip TWAI controller count |
| `routes` | optional, ≥1 entry if present — see below; requires 2 ports |
| `interrupt_priority` | default `2`, `1`–`3` |
| `cyclic_sends` | optional, max 32 — see below |
| `observe_timestamps` | default `false` — adds ISR timestamps to C++ RX observations (§3.9) |
| `observe_tx` | default `false` — enables C++ subscriptions to successful own TX completions (§3.9) |
| `log_tap_queue_depth` | default `256` with guaranteed PSRAM, otherwise `1024`; `64`–`8192` — one shared ring depth for every port that sets `log_tap: true` |
| `log_tap_tx_queue_depth` | default `128`, `16`–`8192` — one shared depth for the separate TX tap ring of every port that sets `log_tap_tx: true` |
| `statistics` | optional — `log_interval` (default `60s`, `0` disables the periodic line), `id_timings` (default `false`), `id_timings_max` (default `32`, `1`–`128`) |

### `ports:` entries

| key | meaning |
|---|---|
| `id` | required |
| `rx_pin` / `tx_pin` | required, internal GPIO |
| `bit_rate` | required, `10kbps`–`1000kbps` |
| `listen_only` | default `false` — never transmits, including `can_gateway.send`/cyclic; mutually exclusive with `self_test` |
| `tx_queue_depth` | default `8`, `1`–`64` |
| `tx_order` | per-port CAN transmit order, `fifo` (default) or `priority` |
| `observe_queue_depth` | default `32`, `4`–`128` — raise it on a busy bus feeding several decode/observe consumers. Set per port, but every observing port's ring is sized to the largest value across all ports; the per-port value only bounds and defaults `max_frames_per_loop` (V23). On a single-core chip a busy port also sheds observations while the loop is held: during boot (about 3900 frames on one port) and when WiFi connects with WPA2 (about 300 per port), measured on the ESP32-C5 at about 4000 frames/s per port; `observe_overflow` counts them |
| `log_tap` | default `false` — arms the `sd_logger` native tap ring (§3.8) |
| `log_tap_tx` | default `false` — also taps this port's own transmissions that completed successfully, into a separate TX ring; requires `log_tap: true`; records only, never transmits |
| `max_frames_per_loop` | cap per RX or TX observation ring per pass; defaults to `observe_queue_depth` and cannot exceed it |
| `self_test` | default `false` — bench aid: a frame this port transmits completes without an ACK instead of being retried until one arrives. It generates no frames of its own and loops nothing back (no loopback mode is offered); mutually exclusive with `listen_only` |
| `open_drain_tx` | default `false` — bench aid for sharing one wire between two transceiver-less controllers with an external pull-up; never with a real transceiver |
| `on_bus_off` / `on_recovered` | plain (argument-less) automations — §3.5 |
| `on_frame` | automation, fires per received frame with `can_id`/`data`/`dlc`/`extended`/`rtr` — forces the raw observation path on (§3.2) |

### `routes:` entries

| key | meaning |
|---|---|
| `id` | auto-generated |
| `from` / `to` | required port ids, must differ; `to` cannot be a `listen_only` port |
| `default_action` | default `accept`; `accept`/`drop` |
| `filters` | optional, 1–255 entries — see below |

A port can be the `from` of at most one route — one outbound rule table per
source.

### `filters:` entries (one rule)

| key | meaning |
|---|---|
| `id` | optional — only meaningful with `modify:`; makes the rule's values updatable via `can_gateway.set_patch` |
| `can_id` | required, `0`–`0x1FFFFFFF` |
| `can_id_mask` | defaults to the full ID-type bound; narrows the match for a wildcard rule |
| `use_extended_id` | default `false` |
| `remote_transmission_request` | unset = don't check RTR; `true`/`false` to match on it |
| `action` | default `accept`; `accept`/`drop` |
| `modify` | optional — `can_id`, `use_extended_id`, `data: [{index: 0-7, value: 0-255, mask: 0xFF}]`, `signals: [{bit_offset, bit_length, byte_order, value}]` (§3.3a; no `value` = pass-through until `set_signal`, needs the rule `id`), `e2e: {crc_byte, first_byte, last_byte, polynomial}`; needs at least one of `can_id`/`use_extended_id`/`data`/`signals`; no payload bit may be patched twice; `e2e` needs a payload patch and an unpatched CRC byte; incompatible with `action: drop` |

### `cyclic_sends:` entries

| key | meaning |
|---|---|
| `id` | required |
| `port` | required, cannot be `listen_only` |
| `can_id` | required, `0`–`0x1FFFFFFF` |
| `interval` | required, positive whole milliseconds, §3.4 |
| `use_extended_id` / `remote_transmission_request` | default `false` |
| `data` | default `[]`, 0–8 hex bytes |
| `enabled` | default `true` — starts transmitting from boot unless set `false` |

### Actions

| action | needs | does |
|---|---|---|
| `can_gateway.send: {port, can_id, use_extended_id, remote_transmission_request, data}` | — | one-shot TX; `port` omittable with exactly one declared port; `data` accepts a hex list, an ASCII string, or a `!lambda` |
| `can_gateway.inject` | — | pre-v0.6 name for `can_gateway.send`, identical options, deprecated |
| `can_gateway.set_patch: {id, can_id, data}` | the target filter rule declared `id:` + `modify:` | runtime-update a rule's `modify` values; only the fields the rule's `modify:` already declared; `data` has 1–8 entries with unique byte indices |
| `can_gateway.set_signal: {id, bit_offset, bit_length, byte_order, value, factor, offset, signed, enabled}` | the rule declares that exact field in `modify.signals` | stamp a physical value into the field, or (`enabled: false` / NaN) restore pass-through |
| `can_gateway.set_cyclic_data: {id, data}` | — | update a cyclic sender's staged payload |
| `can_gateway.start_cyclic: <id>` / `can_gateway.stop_cyclic: <id>` | — | start/stop a cyclic sender |

The C++ `GatewayPort::inject()` API is main-loop-task only. Port startup
records ESPHome's owning task before allocating the TWAI interrupts on that
pinned core. Calls from other FreeRTOS tasks return `false` with a throttled
warning before acquiring slots or submitting TX; callers must hand work to
the main loop. Calls from ISRs return `false` before task APIs or TX state
access, increment the port's `inject_isr_refusals` counter (reported in the
statistics `TX ownership` line) and do not log. This
keeps the forwarding and TX-completion ISRs free of additional locks. A direct RX ISR hook must
be registered before port setup and keeps hardware filter offload disabled,
so it receives route-rejected IDs too.

Read `GatewayPort::waiting_for_bus()` in the main loop to tell whether a TWAI-FD
port is waiting for RXD to become idle during bring-up. A successful retry clears
the flag before publishing the initial bus-off state. If enable fails during retry,
the flag is restored for the next attempt. It reads false on HAL v1 and after a
gateway setup failure.

Runtime rewrite writers (`can_gateway.set_patch`, `can_gateway.set_signal` and
`RulePatch::set_byte`, `set_can_id`, `set_signal`, `commit`) also enforce the
main-loop task captured during codegen rule initialization, on the forwarding
ISR's core. A foreign task cannot stage or publish a patch and gets a warning
at most once per second per rule; an ISR call is refused without logging. That
refusal is a backstop only: the writers are not IRAM-resident, so an ISR hook
must not call them.
`set_signal` returns `false` on refusal; the void writers leave state unchanged.

### `sensor: platform: can_gateway` — two shapes

A **decode sensor** names a signal:

| key | meaning |
|---|---|
| `port_id`, `can_id`, `use_extended_id` | which frame |
| `offset` + `length` | byte-aligned form: `offset` `0`–`7`, `length` `1`–`4` (≤32-bit) |
| `bit_offset` + `bit_length` | bit-level form: `0`–`63` / `1`–`32`; with `byte_order: big` the DBC Motorola start bit (MSB), §3.2 |
| `byte_order` | default `little`; `big` = big-endian bytes (byte form) or Motorola bit numbering (bit form) |
| `signed` | default `false` |
| `throttle` | optional — rate-limit publish of a fast-changing signal |
| `sna` | optional — `all_ones`, or a raw value that must fit the signal's own bit width; tested before sign extension and before `filters:` |

A **diagnostic sensor** names counters/gauges instead — exactly one of
`route_id`/`port_id`, plus at least one of:

| scope | keys |
|---|---|
| route (`route_id`) | `forwarded`, `filtered`, `tx_full`, `bus_off`, `disabled` — all counters |
| port (`port_id`) | `injected`, `tx_fail`, `bus_err`, `recoveries` (counters); `tec`, `rec` (gauges); `bus_load` (%, received plus own transmitted traffic; offered on a route source or a port without routes, rejected on a port that is only a route destination (V24), although such a port does receive); `observed`, `observe_overflow` (counters); `inject_refused` (inject calls refused, except while the transmit switch is off; not a loss count, retries count again); `tx_switch_drops` (held frames dropped at switch-off, already counted `forwarded`/`injected`; requires `tx_order: priority`) |

Owner is a shared polling hub, `update_interval` default `60s`.

### `binary_sensor: platform: can_gateway` — two shapes

| shape | keys |
|---|---|
| bus-off flag | `port_id` + `bus_off:` — publishes the current state after successful startup, then `true` on entering bus-off and `false` on recovery |
| decode bit | `port_id`, `can_id`, `use_extended_id`, `bit` (`0`–`63`, whole-frame index) |

### `text_sensor: platform: can_gateway` — two shapes

| shape | keys |
|---|---|
| last frame (debug) | `port_id`, `throttle` (default `1s`) + `last_frame:` — pre-filter formatted frame, e.g. `0x2A0 [8] 01 02 03 04 05 06 07 08` |
| decode enum | `port_id`, `can_id`, `offset`, `length`, `byte_order`, `map:` (raw int → string, unmapped values publish as raw hex) |

### `switch: platform: can_gateway`

One instance total per config, and only valid when at least one port is not
`listen_only` (an all-listen-only gateway transmits nothing to gate). The
switch is a transmit switch: off refuses every new CAN frame admission on
every port — forwarding, `can_gateway.send`, `cyclic_sends`, isotp (including
flow control), uds, ccp and lambda inject calls. Controller ACK/error frames
continue. In `fifo` mode, up to `tx_queue_depth` frames per port already admitted can
still transmit or retry, and driver-queued frames can replay after bus-off recovery.
In `priority` mode, held frames stay out of the driver while TX is off.
The next loop pass that sees TX off releases them and increments the port's
`tx_switch_drops` counter (statistics log and optional port sensor). Up to one frame per port
already handed to the driver can still transmit or retry. Bus-off discards
held frames as `tx_fail`, so they never replay after recovery. Hardware retries remain unlimited (`fail_retry_cnt = -1`): without an
ACKing peer the retry duration is unbounded, even after switch-off. A bus
without an ACKing peer is outside the design envelope (F-069, #161); the bound
is on the number of admitted frames, not their retries. On a dual-core ESP32, an RX
interrupt that is already past the switch check when the switch turns off
can still admit one frame per route. An empty priority port can hand that
frame directly to the driver. Held frames from that race are dropped when the loop sees TX off. Reception, decode, diagnostics,
recovery and the sd_logger tap keep running; isotp still delivers
single-frame messages, and isotp/uds/ccp on a `listen_only` port are not
paused by the switch (such a port never transmits). Defaults `RESTORE_DEFAULT_ON`, and runs its restore
*before* the TWAI controllers come up, so a persisted OFF is honored from
boot; **with no switch declared at all, the gateway transmits from boot by
construction** — see §6.

### CAN transmit order

Priority mode requires a transmit-capable port and applies to forwarding and injection. It hands at most one frame
per port to TWAI and holds other admitted frames within the same
`tx_queue_depth` limit. The next frame is chosen in CAN arbitration order.
Lower identifiers win when compared in wire bit order. At the same 11-bit
base identifier, standard frames win over extended frames. At the same
identifier and format, data frames win over remote frames. Equal ranks
keep admission order. A frame already handed to TWAI keeps its place.

A firmware build with any priority port adds a fixed pointer array to each port,
using 4 bytes per entry on ESP32 plus up to 8 bytes for the count, flag and
counter. The array length is the sum of the build's forward and inject pool
sizes (`CAN_GATEWAY_TX_SLOTS + CAN_GATEWAY_INJECT_SLOTS`). FIFO-only builds
omit this storage.

## 6. Safety model

TX on a vehicle bus is safety-relevant (repo-wide rule) — but `can_gateway`
has no config-time opt-in for it, unlike `uds`'s `allow_active_services`.
The optional transmit switch gates every new CAN TX admission at runtime, but
it defaults **on**. Whether a config can transmit is therefore a property of
what you declare:

- **A single port with no `routes:`, no `cyclic_sends:`, and no
  `can_gateway.send`/`inject` calls anywhere in the config cannot transmit
  at all** — that's the genuinely passive shape, and it's a config-writing
  discipline, not a built-in mode. `tests/hil/decode-example.yaml`'s header
  comment states this explicitly: passive has to mean passive at the
  routing table, not merely the absence of a `cyclic_sends:` block — a
  single port still has a live TX pin, and `can_gateway.send` fires on it
  the instant something calls it.
- **A route transmits the moment both its ports are up in `setup()`** — no
  separate arm step. The optional `switch: platform: can_gateway` gates
  every transmission at runtime (forwarding, sends, cyclic sends,
  isotp/uds/ccp), but it defaults **on** (`RESTORE_DEFAULT_ON`), and its own
  config-time validator refuses it only on a gateway whose ports are all
  `listen_only` — it exists to let you turn transmission off, never to
  require turning it on. Use `restore_mode: ALWAYS_OFF` while commissioning.
- **A `cyclic_sends:` entry runs from boot** unless you set `enabled:
  false` explicitly.
- **`modify.signals` with a `value`, and `data` patches, rewrite frames from
  boot.** A signal declared without a value passes through until
  `can_gateway.set_signal` enables it — the safer default for a rule that is
  meant to be switched on deliberately. `e2e` makes a patched frame valid for
  the receiver; that is the point, and also why a wrong field position is
  no longer caught by the receiver's CRC check. Verify positions against a
  log before enabling.
- **`self_test`/`open_drain_tx`** are bench aids: `self_test` lets a
  transmitted frame complete without an ACK (it sends nothing of its own and
  loops nothing back), and `open_drain_tx` shares a transceiver-less wire
  between two controllers with an external pull-up — never set either on
  hardware wired to a real vehicle bus.

Start every new bus with a single port, no `routes:`, decode entities only
— exactly §3.1 — and only add a second port plus `routes:` once you've
confirmed what's actually on the wire from the decode/diagnostic entities
and the log.

## 7. Troubleshooting

| symptom | what it means |
|---|---|
| `Port N: not started, no bus idle on RXD ...` (ESP32-C5) | RXD is held dominant or the traffic never pauses for 11 bits. Check the transceiver supply, the bus and the bit rate; the port starts by itself afterwards (§3.5a) |
| `allow_unverified_hal was removed ...` (config error) | the ESP32-C5 needs no opt-in any more: delete the line |
| `can_gateway: N ports configured but the <variant> has M on-chip TWAI controller(s)` | too many ports for this chip — one-controller variants (ESP32, S2, S3, C3, H2) take exactly one port |
| `routes require two ports; a single-port can_gateway is a monitor/node with no forwarding` | `routes:` declared with only one port — add a second port or drop `routes:` |
| `port '<id>' already has a route; at most one route per direction` | two `routes:` entries share a `from:` — one outbound rule table per source port |
| `route cannot target listen-only port` / `cyclic_send cannot target listen-only port` | `listen_only: true` ports never transmit, including as a route destination or cyclic target |
| `a filter rule id makes its modify values updatable at runtime; without a modify block there is nothing can_gateway.set_patch could target` | gave a rule an `id:` with no `modify:` — drop the id or add a modify block |
| `byte index N may only be patched once` | two `modify.data` entries in one rule target the same index |
| `self_test and listen_only are mutually exclusive` | both set on one port — pick one |
| `max_frames_per_loop (N) cannot exceed observe_queue_depth (M)` | raise `observe_queue_depth` or lower `max_frames_per_loop` |
| `'<action>' needs a 'port': more than one port is declared, so it cannot be inferred` | `can_gateway.send`/`inject` with no `port:` on a gateway with 2 ports |
| `tx_switch_drops on port '<id>' requires tx_order: priority; a FIFO port holds no backlog to drop` | a `tx_switch_drops` sensor on a FIFO port, where it would read 0 forever; set `tx_order: priority` or remove the sensor |
| `bus_load on port '<id>' is not supported: the port is a route destination only, and bus_load is offered only on a route source or on a port without routes` | `bus_load` diagnostic sensor on a port that is a route's `to` and no route's `from`. V24 keeps the gauge off such a port by design, although the port does receive; remove the sensor from it |
| `port '<id>' subscribes N distinct CAN IDs for its decode entities, isotp and ccp, but a port without on_frame observes at most 128` | the port's decode entities (sensor, binary_sensor and text_sensor together), isotp `rx_id`s (uds included) and ccp hub receive IDs (`response_id`, `daq_ids`, literal `ccp.daq_read` `dto_id`s) name more than 128 distinct `can_id`/`use_extended_id` pairs. Owners of one ID share a slot; each listed ID names its owners. The IDs listed after "A surplus over the cap" are a surplus, not necessarily the ones the runtime would have dropped. Drop subscribers until 128 IDs remain, or move some to another port (V48). A port with `on_frame` observes every frame and is exempt |
| `Port N: inject failed (driver refused: queue full or not ready)` | the TWAI driver refused an inject that had passed the gateway's own queue check — a full driver queue or a node that is not ready. The inject came from a `send` action, a `cyclic_sends` entry, or an isotp, uds or ccp frame. `tx queue full` in that place means the gateway's own check refused it before the driver was called. Neither counts in `tx_full`; both count in the port's `inject_refused`. Check the port's state and TX load |
| `sna (N) does not fit this W-bit signal` | `sna:` value wider than the signal itself — give the raw unsigned bit pattern, not a filtered/signed one |
| a decode sensor never publishes | check the frame is actually ≥ `offset+length`/`bit_offset+bit_length` bytes — a too-short frame is skipped, not zero-filled; confirm with a `last_frame` text sensor or `on_frame:` sniffer first |
| `Port N stats: ... err_events` climbing but `bus_err` staying flat | expected — `err_events` counts every raw controller error flag including benign arbitration loss on a bus this port transmits into; `bus_err` (genuine TEC/REC movement) is the one to actually watch |
| `Port N: bus-off, starting recovery` repeating roughly every 3.2 s | the backoff has escalated to its cap — the bus has not stayed healthy for the 10 s needed to reset it; fix the underlying fault rather than the retry cadence |
| a route's `disabled`/`bus_off`/`tx_full` counter climbs while the *source* port's `observed`/`bus_load` keep moving | expected since the 2026-07-25 Issue #1 fix — only the forward stops (shed, or refused late), observation/diagnostics on the source stay live; look at the destination port |
| `Port N ID table full: M frames untracked` | more distinct IDs crossed the port than `id_timings_max` tracks — raise it, no frames were dropped from the bus itself |
| cyclic sends measure slower than their configured `interval:` | check for main-loop stalls, bus load, and increases in the port’s `inject_refused` counter |
| `dump_config` shows `Hardware filter offload: NO` even though I only route on a couple of IDs | expected whenever the port also has a decode/diagnostic/observe consumer — those need every frame in software, so the hardware filter stays open |

## 8. Going deeper

- `components/can_gateway/__init__.py` — every config key, schema and
  validator (V1–V38), if a message here doesn't say enough;
  `docs/can_gateway-spec.md` §5 lists every rule, including the ones the code
  leaves unnumbered.
- `components/can_gateway/can_gateway.cpp` — `dump_config()`, the ISR data
  plane, bus-off recovery, and the driver contract of both TWAI HALs.
- `components/can_gateway/gateway_core.h` — the host-testable pure core:
  rule engine, slot pools, `RecoveryBackoff`, decode primitives. This is
  what `tests/host/` exercises under ASan/UBSan — read it before touching
  anything ISR-side.
- `script/dbc2yaml.py` — DBC → decode-sensor YAML generator; Motorola (`@0`)
  signals come out in the byte form when byte-aligned and in the bit-level
  `byte_order: big` form otherwise; only >32-bit and out-of-frame signals are
  refused. `tests/can_gateway/test_dbc2yaml.py` pins the SNA and Motorola cases.
- `tests/components/can_gateway/common.yaml` — full-feature worked example:
  routes, cyclic sends, all four decode platforms, statistics, `log_tap`,
  runtime patch, the switch.
- `tests/components/can_gateway/common_bridge.yaml` — minimal always-on two-port
  bridge, diagnostics-free.
- `tests/components/can_gateway/common_monitor.yaml` /
  `common_sniffer.yaml` — single-bus node shapes: decode entities, and a raw
  `on_frame:` sniffer.
- `tests/hil/ring-cyan.yaml` / `tests/hil/ring-yellow.yaml` — real bench
  boards: `packages:` split, two ports, diagnostic sensors, `linbus` alongside
  (Cyan), and a filtered two-port bridge (Yellow).
- `tests/hil/decode-example.yaml` — a passive single-port decode config,
  with the `sna:` control-sensor pattern and the "why this can't transmit"
  rationale spelled out in its header.
- `docs/CONVENTIONS.md` §"Known sharp edges" and the GitHub issues labelled
  `can_gateway` — the open findings. The closed 2026-07 findings
  ledger is in git history (`docs/HANDOVER.md` §3 at `0ace418`).

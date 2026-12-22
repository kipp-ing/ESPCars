# Using `linbus` — LIN commander/responder/sniffer in an ESPHome project

Supported platform: **ESP32 with ESP-IDF only**. Arduino and non-ESP32
targets are rejected during config validation. The compile fixtures cover classic ESP32, ESP32-C3 and ESP32-C6.

A practical guide: what the component does, how a project is actually put
together, and the end-to-end workflow from a wired-up transceiver to
statistics and frame data flowing into ESPHome. This document only covers the
*how*; the exact contract is in the [specification](linbus-spec.md), and §8 points
at the sources worth reading.

## 1. The shape of it

Every `linbus:` block is one independent instance — its own UART, its own
pins, its own state — running in exactly one of three modes:

| Mode | Behavior |
|---|---|
| `listener` | Watches only; never transmits. |
| `responder` without `responses:` | Watches only; no response registered for any PID, and no action can add one. |
| `responder` with `responses:` | Answers matching PIDs with published data. |
| `commander` | Drives break, sync and PID on its own schedule, from boot. With `responses:` it also answers matching PIDs, whoever sent the header. |

The role names follow ISO 17987. For one release cycle, the old YAML values
`master` and `slave` remain accepted as aliases for `commander` and `responder`.
Validation logs a deprecation warning naming the replacement, then normalizes
the alias before code generation; both spellings generate identical C++.

There is no built-in signal decoder. `linbus` publishes **bus-level
statistics** (frame counts, checksum errors, bus load) as sensors and a
self-test-pass flag as a binary sensor — never a decoded signal value. To read
an actual payload you write your own `on_frame:` automation and pull bytes out
of `data[]` yourself; see §3.2. This is the same division of labor as
`sd_logger`'s "nothing to decode" — `linbus` hands you raw frames, not
interpreted ones.

The other structural difference from `can_gateway`: there is no `ports:` list.
Each LIN segment is its own top-level `linbus:` block — a single mapping for
one segment, or a YAML list under `linbus:` for several (`MULTI_CONF`, no
shared state between instances) — because there is no shared C++ object two
segments could reasonably share; a chip's only real ceiling is how many spare
UARTs it has.

## 2. The three things a working setup needs

1. **A transceiver wired to `tx_pin`/`rx_pin`** on a free UART, plus
   `cs_pin` if the transceiver has an enable/sleep pin (a TJA1021, the
   reference part, does) — `linbus` first disables it (honoring inversion), then enables it
   only after UART initialization, just before the worker starts. Setup failure leaves it disabled;
   there is no runtime sleep control.
2. **Firmware YAML** — one `linbus:` block per physical segment, in the mode
   that segment actually needs. **The default mode is `commander`** — an
   instance with a `schedule:` starts driving the bus from the moment it
   boots, with no separate enable step (§6). Set `mode: listener` explicitly
   while you're still characterizing a bus you don't own the schedule for.
3. **Nothing to read back offline.** Unlike `sd_logger`, there is no
   workstation-side tool — every fact about what a flashed image is actually
   doing comes from the live log (`dump_config` at boot, a statistics line
   every 60 s by default) and from the `sensor:`/`binary_sensor:` entities themselves.

## 3. Workflow, step by step

### 3.1 Wire it, start as a listener

```yaml
external_components:
  - source: github://kipp-ing/ESPCars@v0.1
    components: [linbus]

linbus:
  id: lin1
  tx_pin: GPIO17
  rx_pin: GPIO16
  cs_pin: GPIO18       # transceiver enable/sleep pin, if it has one
  baud_rate: 19200      # 1000-20000; 19200 is the common LIN rate
  uart_port: UART_NUM_1 # UART_NUM_0/1/2 — each linbus instance needs its own
  mode: listener         # never answers, never drives the bus — the safe start
```

`tx_pin`/`rx_pin` are the only required keys. `mode: listener` is worth
setting explicitly even though it's not the default: it's the one mode that
is safe to leave on a bus you don't fully understand yet, since it can never
answer a poll or drive a header (`on_id()` returns immediately for a listener
— it's not "answers nothing by omission", it's a mode the C++ special-cases).

### 3.2 Sniff traffic — `rx_ids:` and `on_frame:`

```yaml
linbus:
  id: lin1
  tx_pin: GPIO17
  rx_pin: GPIO16
  mode: listener
  rx_ids:
    - lin_id: 0x22
      length: 4
  on_frame:
    - lin_id: 0x22
      then:
        - lambda: |-
            ESP_LOGI("lin", "0x22: %02X %02X %02X %02X",
                     data[0], data[1], data[2], data[3]);
```

`rx_ids:` is a discovery/statistics hint, not a filter — declaring an id
tells the decoder its expected `length`/`checksum` so counters and
rediscovery behave correctly; an entry needs **at least one** of those two
keys. `on_frame:` fires per update on `data` (a byte vector) and
`data_length`; it takes the same optional `length`/`checksum` keys, and
firing is driven by the frame's internal update counter changing — including
resetting back down, so a rediscovered id after an LRU eviction still fires. Every handler for the
same ID receives that update; coalescing is counted once per ID, rather than once per handler.
Only checksum-valid frames ever reach this stage; there is no
checksum-valid/invalid flag exposed to the automation because an invalid one
never gets this far. Every checksum declared for one id must be the same: each
`checksum` in `rx_ids:` and `on_frame:`, and the one that id's `responses:` entry
transmits with (its `checksum`, or `enhanced` when it has none). Two different ones
are a config error that names both entries, so they must agree; neither overrides the other.
The diagnostic ids `0x3C`/`0x3D` are exempt, because they always use classic on the wire.

### 3.3 Answer as a responder

```yaml
linbus:
  id: lin1
  tx_pin: GPIO17
  rx_pin: GPIO16
  mode: responder
  responses:
    - lin_id: 0x22
      data: [0x01, 0x02, 0x03, 0x04]
      checksum: enhanced   # default; classic is the other option
```

A responder only ever answers an id it has a `responses:` entry for; every other
poll on the wire is silently not its problem. It also stays silent when it is too late: if more
than 4 bit times per response byte (checksum included) have passed since it picked up the header, if
another byte has already arrived after the PID, or if the response table is busy. Such a skipped answer
counts in `lock_timeouts` in the statistics line. For a value that changes at
runtime, publish the static entry above (it's what gives the id its length
and checksum mode) and update it from an automation:

```yaml
interval:
  - interval: 1s
    then:
      - linbus.update_response:
          id: lin1
          lin_id: 0x22
          data: !lambda "return std::vector<uint8_t>{0xAA, 0x55, 0xAA, 0x55};"
```

`linbus.update_response` on an id that already has a `responses:` entry keeps
that entry's checksum mode. The id must be declared under this instance's `responses:`:
a constant undeclared `lin_id` is a configuration error; a templated undeclared id is refused at
runtime with an error log, a component warning and no slot taken. A cleared configured id can be
re-enabled (using enhanced checksum); self-test IDs do not authorize new action IDs.
The derived RX length follows payload-size changes for subsequent headers, leaving an in-flight frame's boundary intact. An explicit `length` in `rx_ids`, `on_frame`
or `schedule` must match: incompatible updates, like templated `data` longer than 8 bytes, set the
component warning and retain the old publication. Empty data clears
the response and its derived length, retaining explicit hints. TX/RX require internal, non-inverted
ESP32 pins; CS continues to use the GPIO abstraction. There is no `linbus.send` — a `linbus`
instance can only publish response data for an id it's declared, never fire
an arbitrary one-off frame.

### 3.4 Drive the bus as a commander

```yaml
linbus:
  id: lin1
  tx_pin: GPIO17
  rx_pin: GPIO16
  mode: commander        # drives break+sync+header from boot — see §6
  schedule:
    - lin_id: 0x22
      interval: 100ms
      length: 4
    - lin_id: 0x30
      interval: 50ms
  responses:               # a commander can also answer ids in its own schedule
    - lin_id: 0x30
      data: [0xAA]
```

A `schedule:` entry only declares an id and a polling `interval:` (≥1 ms) and
optionally `length:`; it does not declare a checksum. The checksum a commander
expects back for that id's response is resolved at runtime — from a matching
`responses:`/`rx_ids:`/`on_frame:` entry if one exists, otherwise enhanced; on a
mismatch the other mode is tried (§5's `checksum_fallback` counter is exactly
this path, and it's expected, not an error, on a bus that mixes LIN 1.x and
2.x nodes).

### 3.5 Flash, confirm from the log

```
[linbus:XXX]: LIN Bus:
[linbus:XXX]:   UART Port: 1
[linbus:XXX]:   Baud Rate: 19200
[linbus:XXX]:   TX Pin: GPIO17
[linbus:XXX]:   RX Pin: GPIO16
[linbus:XXX]:   CS Pin: GPIO18
[linbus:XXX]:   Mode: Commander
[linbus:XXX]:   Self-Test: disabled
```

That's the whole `dump_config` block — **it does not echo the
`schedule:`/`responses:`/`rx_ids:` tables**, only mode, pins, baud rate and
whether self-test is on. To confirm what a flashed image is actually doing on
the wire, read the mode line together with the statistics line (§3.6), not
`dump_config` alone.

### 3.6 Read the statistics

The component logs one INFO line every 60 s by default. Set
`statistics.log_interval` to change the cadence, or to `0` to disable the line.

```
[I][linbus:XXX]: LIN stats (window|lifetime): req 41|1230 ans 39|1180 rx_bytes 156|4720 frames 39|1180 bus_bytes 640 ids 5 csum 0|2 send_fail 0|0 no_resp 2|48 framing 0|0 pid 0|0 coll 0|0 load 3.2% err 0.15% lock_timeouts 0|0 rx_overflow 0|0 truncated_slots 0|0
```

Paired counters appear as `window|lifetime`. Window counters, `bus_bytes`,
`load`, and `err` describe the last completed window of at least 10 s.
Lifetime values are current when the line is logged. `ids` counts unique
identifiers across the lifetime. `lock_timeouts` counts timed-out table waits and responses skipped as too
late (§3.3), `rx_overflow` the overflow part of `framing`, and `truncated_slots` the headers a listener or
responder saw answered with 0–1 bytes; these three have no sensor.

To count events over a capture, subtract the lifetime values in the first
line from the values in the last line. The `sensor: platform: linbus` entities
publish lifetime totals as `TOTAL_INCREASING` every 10 s, independent of the
logging interval. The lambda getters return the same completed-window counts,
bus load, and error rate as the log.

`self_test: true` (commander-mode only) is a real bus-driving loopback test, not
a software check — it schedules nine fixed ids, including the diagnostic `0x3C`/`0x3D`, against itself and needs a
live transceiver and pull-up looped back to pass. Toggle it at runtime with
`linbus.run_self_test: {id: lin1, enable: true}`; like the key, the action is a
config error when it targets a `responder` or `listener` instance. It publishes through
`binary_sensor: platform: linbus, self_test_pass:` once every id has been
seen twice and 5 s have elapsed. BASIC PASS latches; test traffic continues
until explicitly stopped, preserving the bench's 40 s observation window.
Only stopping with `enable: false` clears the pass latch and restores the exact
schedule and response tables saved before the run, including user entries
temporarily overridden by test IDs. Each test ID uses its test payload length even if the user
configured a shorter response or explicit length; stopping restores the user lengths too.
Runtime table edits made during a run are temporary, and may also fail framing
until stop, because test IDs keep their test payload lengths.
User traffic from the restored tables resumes; stopping the test is not a
bus-wide TX disable. A frame already handed to the UART may still finish.

All nine cases must fit in both tables. If either table lacks capacity, no
test traffic starts: the tables stay unchanged, a warning reports
`INCOMPLETE`, the component sets its warning status, and `self_test_pass`
stays false. Free table capacity before starting another run.

## 4. `packages:` — splitting "this board" from "this LIN setup"

Same pattern as every other component in this repo: a leaf file carries what
is per-board (pins, board type, other automations); a package carries the
`linbus:` block(s), reusable across any board wired the same way.

```yaml
# a board file, layering a LIN segment onto a proven board config
packages:
  board: !include my-board.yaml
  lin: !include my-lin-segment.yaml   # linbus: + its sensor:/binary_sensor: block
```

`tests/components/linbus/common_dual.yaml` is the worked example for **two**
segments on one chip — a responder on `UART_NUM_1` answering a partner's poll,
and a listener on `UART_NUM_2` sniffing the same wire — proving two instances
stay independently addressable (`linbus_id:` on every sensor/action). Two
instances sharing a `uart_port` or a physical pin is a config-time error
(§5), not a runtime surprise.

`tests/hil/ring-cyan.yaml` (commander polling `0x30` every 50 ms) and
`tests/hil/ring-purple.yaml` (responder updating its `0x30` answer with
`linbus.update_response`) are the real board pair on the bench rig, each next to
CAN on the same chip. An earlier bring-up recorded a cross-bus lesson worth
generalizing: on a board that also runs
`can_gateway`, a dead/unterminated CAN segment is not quiet — with nobody to
ACK, every beacon retransmits forever and ESP-IDF's TWAI error interrupt
fires continuously (~4750 events/s measured on a C6). That storm starved the
LIN commander's own scheduling task and stalled its schedule dead at 198
requests — "a broken CAN segment silently invalidates a healthy LIN one." If
a commander's `req` lifetime count stops climbing on a board that also has
CAN, check the CAN side before assuming the LIN wiring is at fault.

## 5. Config reference

### `linbus:` (one instance per physical segment; list or single mapping)

| key | meaning |
|---|---|
| `id` | this instance's id — required explicitly whenever more than one exists |
| `tx_pin` / `rx_pin` | the only required keys |
| `cs_pin` | optional; transceiver enable/sleep, written disabled before it becomes an output and kept disabled during setup, enabled after UART init just before the worker starts (disabled again if that fails); inversion and expanders supported |
| `baud_rate` | default `19200`; `1000`–`20000` |
| `uart_port` | default `UART_NUM_1`; one of `UART_NUM_0`/`UART_NUM_1`/`UART_NUM_2` — only HP UARTs physically available on the target are accepted; each instance needs its own, checked against LIN instances, active hardware logger and stock UART allocations at config time; an installed driver fails setup before UART reconfiguration |
| `mode` | default `commander`; `commander` / `responder` / `listener` |
| `schedule` | list, max 16, unique `lin_id`; **commander only** |
| `responses` | list, max 16, unique `lin_id`; **not valid with `mode: listener`** |
| `rx_ids` | list, max 32, unique `lin_id` |
| `statistics` | optional; `log_interval` defaults to `60s` with or without the block, and `0` disables the periodic INFO log |
| `self_test` | default `false`; **commander only** — a real bus-driving loopback test, see §3.6 |
| `on_frame` | automation, fires per frame update — see §3.2 |
| `on_error` | automation, fires once per fault class per loop pass in which that class's lifetime count rose — not once per fault: three checksum errors between two passes fire `checksum` once; `x` names the class (`checksum`, `framing`, `pid`, `collision`, `send`, `no_response`) |

### `schedule:` entries (commander)

| key | meaning |
|---|---|
| `lin_id` | required, `0`–`63` |
| `interval` | required, `≥1ms` |
| `length` | optional, `1`–`8`; if omitted, length is resolved from a matching `rx_ids:`/`on_frame:`/`responses:` entry |

### `responses:` entries

| key | meaning |
|---|---|
| `lin_id` | required, `0`–`63` |
| `data` | required, `0`–`8` hex bytes |
| `checksum` | default `enhanced`; `classic` or `enhanced` — diagnostic ids `0x3C`/`0x3D` always use classic regardless of this setting, per the LIN spec; must match any `checksum` in `rx_ids:`/`on_frame:` for the same id |

### `rx_ids:` / `on_frame:` entries

| key | meaning |
|---|---|
| `lin_id` | required, `0`–`63` |
| `length` | optional, `1`–`8`; `rx_ids:` needs at least one of `length`/`checksum` |
| `checksum` | optional, `classic`/`enhanced` |

`0` is not a valid `length` anywhere — LIN 2.1 frames carry 1–8 data bytes,
and `0` doubles as the internal "unknown length" sentinel.

### Actions

| action | does |
|---|---|
| `linbus.update_response: {id, lin_id, data}` | publish new response bytes only for an id declared under this instance's `responses:`; templatable `data` |
| `linbus.run_self_test: {id, enable}` | start/stop the loopback self-test at runtime; `enable` defaults to `true`; commander only, a config error on any other mode |

### `sensor: platform: linbus` (bus statistics, not frame values)

All keys optional, all tied to a parent via `linbus_id:`. Every value is the
**lifetime total** (`TOTAL_INCREASING`), not the windowed count from §3.6's
log block.

`master_requests` remains a deprecated alias for `commander_requests` for one
release cycle. Its warning names the replacement; the sensor configuration
and generated code are identical. Specifying both keys is an error.

| key | meaning |
|---|---|
| `commander_requests` | headers this instance sent (commander only) |
| `id_requests_answered` | polls this instance answered |
| `data_bytes_received` | bytes of every finalized response slot of 2 or more bytes, **checksum byte included**, counted before the checksum check — so frames that fail it count too, and own response echoes count as well |
| `frames_received` | checksum-valid frames received |
| `uart_breaks` | `UART_BREAK` events delivered by the UART driver; a break that arrives as an in-band `0x00` data byte instead (as on a C6 self-loopback) is not counted |
| `checksum_errors` | frames where **both** checksum modes failed — a real defect |
| `checksum_fallback` | frames accepted on the non-preferred checksum mode — expected on a mixed LIN 1.x/2.x bus |
| `pid_errors` | parity errors on the id/PID byte |
| `framing_errors` | UART framing/parity/overflow errors |
| `collisions` | a self-transmitted byte didn't echo back as sent — a competing publisher answered the same id |
| `no_responses` | commander only: every valid-PID slot this instance observes that closed on bus silence or a UART break with 0–1 bytes (a slot cut short by a UART framing, parity or overflow error counts only as `framing_errors`) — usually the responder stayed silent on a header this instance sent; on a bus with a second commander, that commander's unanswered headers count too; a response this node failed to write counts as `send_failures` instead |
| `frames_coalesced` | `on_frame:` update-count jumps by more than one — the automation is missing intermediate frames |
| `send_failures` | header or response TX errors; a failed response counts no answer and queues no echo expectation |
| `bus_load` | `%`, observed headers (3 byte equivalents) plus finalized response bytes including checksum, counting local echo once (assumes 8N1) |
| `error_rate` | `%`, `100 * faults / (frames_received + faults)`; faults = send failures, PID/checksum/framing errors, collisions, no responses and received frames dropped on a busy table; empty window = 0 |

Bus load is an estimate, excluding break-length differences, gaps and discarded partial/noise bytes;
without readback, local transmission is not observable. Error rate is a fault-event fraction in every
role, including a listener: fallback, coalescing and normal breaks are excluded, and several faults
may belong to one damaged transaction. Fault counters are retained across table-lock contention.

### `binary_sensor: platform: linbus`

| key | meaning |
|---|---|
| `self_test_pass` | true once every self-test id has updated at least twice and 5 s have elapsed since it started |

## 6. Safety model

**There is no opt-in gate for transmission** — nothing like `uds`'s
`allow_active_services`. `mode: commander` defaults, and an instance with a
`schedule:` starts sending break+sync+header on its own cadence the moment
`setup()` runs, with no separate enable action. `mode: responder` only
transmits an answer for an id it has a `responses:` entry for, and `linbus.update_response`
cannot add ids to that set; a commander with `responses:` answers those ids too, also when another
node sent the header. `mode:
listener` never transmits at all — that check is unconditional in the C++,
not a config option that could be silently widened.

`self_test: true` is exactly as real a transmitter as a `schedule:` — it's a
genuine bus-driving loopback exerciser, not a self-contained software check —
so treat it with the same caution. It sends diagnostic ids and keeps sending after PASS until stopped.

Follow the repo-wide rule (`README.md`, `CLAUDE.md`): start a bus you don't
fully understand at `mode: listener`, characterize it with `rx_ids:` /
`on_frame:`, and only move to `mode: responder` or `mode: commander` once you know
what you're answering or scheduling. Confirm what's actually flashed from the
`Mode:` line in `dump_config` and from the request/failure counters in §3.6
— not from reading the YAML, since a stale build can outlive a YAML edit.

## 7. Troubleshooting

| symptom | what it means |
|---|---|
| `uart_port N is already used by linbus '<id>'` | two instances on one chip share a UART — give one a different `uart_port` |
| `GPIOn is already used as <key> by linbus '<id>'` | two instances share a physical pin |
| `linbus schedule is only valid with mode: commander` | `schedule:` set on a `responder`/`listener` instance |
| `linbus responses are not valid with mode: listener` | `responses:` set on a `listener` instance |
| `linbus self_test requires mode: commander` | `self_test: true` on a `responder`/`listener` instance |
| `linbus.run_self_test targets linbus '<id>' in mode: <mode>; the self-test requires mode: commander` | a `linbus.run_self_test` action, anywhere in the config, aimed at a `responder`/`listener` instance; the error is shown at the action |
| `conflicting checksum declarations for LIN ID N: <key>[i] declares …, <key>[j] declares …` | `responses:`/`rx_ids:`/`on_frame:` entries for the same id disagree on `checksum` — make them equal or drop one; `responses[i] declares enhanced by default` means that response has no `checksum` and transmits the default `enhanced` |
| `each rx_ids entry needs at least one of 'length' or 'checksum'` | a bare `rx_ids:` entry with only `lin_id` |
| `duplicate lin_id N in <schedule/responses/rx_ids>` | the same id declared twice in one list |
| `interval must be at least 1ms` | a `schedule:` entry has `interval: 0ms` |
| `dump_config` doesn't show my `schedule:`/`responses:`/`rx_ids:` | expected — §3.5; read the statistics line instead to confirm behavior |
| `checksum_fallback` climbing, `checksum_errors` not | expected on a bus mixing LIN 1.x (classic) and 2.x (enhanced) nodes — not a defect |
| `checksum_errors` climbing | a real defect — both checksum modes failed for that frame; check wiring/termination and bus load |
| `collisions` climbing | another node is answering the same id — check for a duplicate responder `responses:` entry, on this board or another |
| `frames_coalesced` climbing | `on_frame:` automations (or the main loop) can't keep up with frame arrival — do less work per automation, or read the id via `sensor:`/manual polling instead |
| `no_responses` climbing | the commander polls an id nobody answers, the responder misses headers or skips late answers, or a second commander on the bus sends headers nobody answers — check the responder's `responses:` entry and its LIN wake/CS line; on a noisy bus a small rate is the receiver doing its job |
| `send_failures` climbing | this node's UART could not send a header or response (write, TX-done wait or baud switch failed); a silent responder shows as `no_responses` instead |
| `self_test_pass` never goes true | needs `mode: commander` **and** a real transceiver looped back with a pull-up — it is not a software-only check |
| a commander's request count stops climbing on a board that also runs `can_gateway` | check the CAN side first — a bus-off CAN segment can flood the TWAI driver with error events fast enough to stall the LIN commander's own task (§4) |
| `UART_NUM_2 is not available as an HP UART on ...` | configuration rejected before touching hardware; use `UART_NUM_0` or `UART_NUM_1` on targets such as C3/C6 (C6's LP UART is not supported here) |

## 8. Going deeper

- `components/linbus/lin_protocol_handler.cpp` — the checksum algorithm
  (`calculate_checksum`), the classic/enhanced runtime fallback, and why
  diagnostic ids `0x3C`/`0x3D` are always classic.
- `components/linbus/lin_communication.cpp` — schedule execution, response
  registration, and the self-test's fixed nine-id loopback table.
- `components/linbus/linbus.cpp` — `dump_config()` and the periodic statistics log format.
- `tests/components/linbus/common.yaml` — a single commander instance exercising
  every config key (`schedule`, `responses`, `rx_ids`, `on_frame`,
  `on_error`, both actions, every sensor).
- `tests/components/linbus/common_dual.yaml` — two independent instances (a responder
  and a listener) on one chip, the worked `packages:`-style example for §4.
- `tests/hil/ring-cyan.yaml` / `tests/hil/ring-purple.yaml` — the bench rig's
  commander and responder, each sharing its chip with CAN (§4 has the CAN/LIN
  cross-talk lesson).

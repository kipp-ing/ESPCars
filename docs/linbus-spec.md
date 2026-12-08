# `linbus` — specification v1

## 1. Status, scope, owner, change process

- **Status:** v1, as-is. The spec states what the code at `45f5b13` does. It prescribes nothing
  new. Where code, docs or comments disagree, or where as-is behavior looks unsafe for TX, the
  requirement says `(as-is, see D<n>)` and §9 lists the conflict. Nothing there is decided here.
- **Scope:** `components/linbus/` with its `sensor` and `binary_sensor` platforms: transmit (§3),
  receive (§4), faults and statistics (§5), tasks and resources (§6), configuration (§7). The bench
  gates in `script/hil/verify.py` and `tests/hil/selftest_report.yaml` appear only where they judge
  LIN (LIN-FLT-10).
- **Owner:** the spec owner role ([PLAN-robustness.md §Roles](PLAN-robustness.md#roles-espcars-session)).
- **Change process:** changes go through a PR and a review round ([PLAN §The loop](PLAN-robustness.md#the-loop-per-work-package)).
  A change to required behavior needs Jan's approval at spec time, before the engineer starts.
  A PR that changes cited code updates the cite and the §8 row in the same PR.
- **Form:** each requirement is `**LIN-<AREA>-<n>**` and one normative *shall* sentence, then
  *Acceptance* (one observable criterion) and *Source*. `file:line` is relative to
  `components/` unless it names another root (the [ARCHITECTURE.md](ARCHITECTURE.md) convention).
  Usage, YAML and the safety model are in the [user guide](linbus-user-guide.md); this spec
  does not repeat them.

## 2. Terms and contexts

| Term | Meaning |
|---|---|
| commander | `mode: commander` (default; released alias `master`): sends headers on its schedule and may answer headers |
| responder | `mode: responder` (released alias `slave`): answers headers for IDs it has a response entry for |
| listener | `mode: listener`: decodes the bus, never transmits |
| header | break, sync byte `0x55`, PID |
| break (sent) | one `0x00` byte at half the configured baud: 18 nominal bit times dominant, 2 recessive (`linbus/lin_serial.cpp:69-84`) |
| PID | 6-bit ID plus parity: bit 6 = ID0⊕ID1⊕ID2⊕ID4, bit 7 = ¬(ID1⊕ID3⊕ID4⊕ID5) (`linbus/lin_protocol_handler.cpp:563-568`) |
| slot | the response phase after a header with a valid PID (decoder state `READ_STATE_DATA`) until the frame is finalized |
| classic / enhanced checksum | inverted 8-bit sum with end-around carry over the data bytes; enhanced adds the PID. IDs `0x3C`/`0x3D` are always classic (`linbus/lin_protocol_handler.cpp:271-293`) |
| response entry | one of 16 slots in `responses_`: payload plus checksum byte, checksum mode; `data_length == 0` marks it free |
| explicit length | a `length:` from `schedule:`, `rx_ids:` or `on_frame:`; immutable after the event task starts |
| derived length | the payload length of this node's own response entry for an ID; changes with `linbus.update_response` |
| inter-byte timeout | queue wait of the event task: ⌈3 byte times in ms⌉ ticks, at least 2 ticks (`linbus/lin_communication.cpp:72`, `:135-137`) |
| window / lifetime | windowed counters are zeroed at each statistics rollover (≥ 10 s); `*_total` counters never reset |
| event task | `lin_uart_evt`, one per instance |
| table mutex | `LINCommunication::data_mutex_`, over schedule, responses, discovered frames and statistics |

Contexts and priorities are defined in [ARCHITECTURE.md §Execution contexts](ARCHITECTURE.md#execution-contexts).
For linbus:

| Context | Runs |
|---|---|
| setup (loop task, before the event task exists) | pin setup, UART install, initial tables and RX hints (LIN-RES-6) |
| event task `lin_uart_evt` | byte decoding, response TX (`on_id`), commander header TX (`commander_send`), fault deltas, echo FIFO |
| loop | `lin_process()` (self-test tick and verdict, statistics rollover), publication, `on_frame`/`on_error` dispatch, both actions |

Row letters (a)–(d) refer to [ARCHITECTURE.md §TX gate matrix, LIN](ARCHITECTURE.md#lin).

## 3. Transmit (LIN-TX)

What a configuration can put on the wire:

| Source | On the wire | Modes | Changes at runtime |
|---|---|---|---|
| `schedule:` | a header per entry, on its interval | commander | no action edits the schedule; the self-test overlays it |
| `responses:` | the stored answer when a matching header is seen, whoever sent the header | commander, responder | payload by `linbus.update_response`; cleared by empty data |
| `linbus.update_response` | as `responses:`, **including IDs that have no `responses:` entry** (#155) | commander, responder (a listener stores, never sends) | per action |
| self-test (`self_test: true`, `linbus.run_self_test`) | headers and answers for nine fixed IDs, including diagnostic `0x3C`/`0x3D` | commander | start and stop by action; stop restores pre-run tables; a response cleared during the run is sent again |
| listener | nothing | — | — |

**LIN-TX-1** The component shall put bytes on the LIN wire from exactly two places, both in the
event task: the header in `LinProtocolHandler::commander_send` (break, sync, PID) and the response
write in `LinProtocolHandler::on_id`.
*Acceptance:* `send_break` and `write_bytes` have no other caller in `components/linbus/`; no loop,
setup or action path writes to the UART.
*Source:* `linbus/lin_protocol_handler.cpp:231-238`, `:67`; `linbus/lin_communication.cpp:216-218`, `:186`, `:176`.
*Rationale:* two choke points make the mode, idle and table-lock gates complete.

**LIN-TX-2** An instance in `mode: listener` shall transmit nothing, even when its response table
holds entries written at runtime by `linbus.update_response`.
*Acceptance:* a listener with a stored response entry, fed a matching header, run through
`commander_send` and `loop()`, writes zero bytes and sends no break.
*Source:* `linbus/lin_protocol_handler.cpp:56-58`, `:209-210`; `linbus/lin_communication.cpp:216`.
*Rationale:* the listener is the documented safe start on an unknown bus (user guide §6).

**LIN-TX-3** A commander shall send at most one header per event-task wake, for an occupied schedule
slot that was never sent or whose interval has elapsed since its last attempt, scanning round-robin
from the slot after the last one sent, and only when the bus is idle (decoder not in a slot, at
least 3 bit times since the last received byte, UART TX done); a wake skipped because the loop holds
the table mutex or the bus is busy shall not consume due-ness, a failed send shall.
*Acceptance:* with nine due entries one call sends one header; a slot interval of 0 is never sent;
a busy bus or held mutex sends nothing and the next wake sends the same slot; a failed break still
moves `last_send_time_ms`.
*Source:* `linbus/lin_protocol_handler.cpp:208-267`, `:542-560`; `linbus/lin_communication.cpp:216-218`.
*Rationale:* there is no enable gate: a commander with a schedule transmits from boot (row (a)).

**LIN-TX-4** A header shall be a break (LIN-TX terms: one `0x00` at half baud, wait for TX done
bounded at 20 ms, baud restored even on failure), then `0x55`, then the PID; a failed break or write
shall count one send failure and register no echo expectation; after a failed sync write the PID
shall still be written (as-is, see D13).
*Acceptance:* PID of `0x00` is `0x80`, of `0x3C` is `0x3C`, of `0x3D` is `0x7D`; after a failed
`uart_wait_tx_done` the UART runs at the configured baud; on the wire the dominant break lasts
18 nominal bit times.
*Source:* `linbus/lin_serial.cpp:69-84`; `linbus/lin_protocol_handler.cpp:231-261`, `:563-568`.

**LIN-TX-5** In commander and responder mode, on every header with a valid PID the event task shall,
under the table mutex, latch the slot's frame length and write the response entry for that ID if one
exists, immediately after the PID byte (as-is, see D7); a successful write counts one answer and queues its echo
expectation, a failed write counts one send failure, no answer and no echo expectation.
*Acceptance:* each answered ID costs exactly one `write_bytes` of payload plus checksum; an ID
without an entry writes nothing; a header from another node for an entry's ID is answered too.
*Source:* `linbus/lin_protocol_handler.cpp:54-94`, `:485-498`.

**LIN-TX-6** `linbus.update_response` shall, under the table mutex, replace the payload of an
existing entry keeping its checksum mode, or **create a new enhanced entry in a free slot when the
ID has none** (as-is, see D1); empty data shall clear the entry and its derived length; more than
8 bytes shall be logged and refused without setting a component warning (as-is, see D12); an ID
above `0x3F`, a length conflicting with an explicit length, or a full table shall be refused with a
component warning, leaving the old publication intact in all cases. Mode is not checked (a listener
stores the entry; LIN-TX-2 keeps it off the wire).
*Acceptance:* a responder updated on an ID absent from `responses:` answers that ID's next header;
a 9-byte update logs "data too long" without setting the component warning; the other refusals
set it, and the previous bytes keep going out in all cases.
*Source:* `linbus/linbus.cpp:283-304`; `linbus/lin_communication.cpp:303-377`; `linbus/linbus.h:187-198`.
*Rationale:* this widens the TX set without config ([#155](https://github.com/kipp-ing/ESPCars/issues/155), row (c)).

**LIN-TX-7** The self-test shall do nothing outside commander mode, with no component warning and
PASS false (as-is, see D2); in commander mode it shall install from the loop all nine cases
(`0x00`, `0x01`, `0x15`, `0x1F`, `0x3B`, `0x3C`, `0x3D`, `0x3E`, `0x3F`, fixed intervals 120–330 ms,
payload bytes `0xA0 + id + k`, enhanced) into both tables at once under the table mutex, overriding
user entries for those IDs, or on installation failure (no table lock or tables full) install
nothing, set `incomplete`, keep a component warning and keep `self_test_pass` false; a stale shorter
derived or explicit length for a test ID prevents PASS (as-is, see D11); test traffic shall continue
after PASS until stopped.
*Acceptance:* with either table lacking room for the cases it does not already hold, the tables are
byte-identical before and after start and no test header or answer is sent; with room, every case
transmits until `enable: false`.
*Source:* `linbus/lin_communication.cpp:481-489`, `:533-615`, `:617-641`; `linbus/linbus.cpp:73-75`, `:92-93`.
*Rationale:* the self-test sends diagnostic IDs `0x3C`/`0x3D` on whatever bus is attached (row (d)).

**LIN-TX-8** Stopping the self-test shall, under the table mutex, restore the schedule, responses and
derived lengths captured at start byte for byte, discarding action edits made during the run, and
clear the PASS latch; once the stop returns, no test header or answer shall start, and a send already
in progress finishes first.
*Acceptance:* after `enable: false` no test-only ID is sent, restored user entries transmit as before
the run, and a stop issued during a header send returns only after that send.
*Source:* `linbus/lin_communication.cpp:446-479`; `linbus/lin_protocol_handler.cpp:211`, `:60`.

**LIN-TX-9** The component shall send no LIN wake-up pulse and no go-to-sleep frame of its own, and
shall drive `cs_pin` logically high once in `setup()` and never change it.
*Acceptance:* no code path writes `cs_pin` after setup; an inverted `cs_pin` ends physically low.
*Source:* `linbus/linbus.cpp:29-32`.

**LIN-TX-10** No TX shall happen before the event task starts, and the task shall start only after
the initial schedule, responses and RX hints are applied; a failed init or task start shall leave no
task running and mark the component failed (as-is, see D8).
*Acceptance:* at task creation both tables hold their configured entries; with an installed UART
driver, a failed mutex or a failed task, the component is failed and no worker exists.
*Source:* `linbus/linbus.cpp:19-84`; `linbus/lin_communication.cpp:51-120`.

Cross-check with [ARCHITECTURE.md §TX gate matrix, LIN](ARCHITECTURE.md#lin):

| Row | Spec | Agrees? |
|---|---|---|
| (a) commander headers | LIN-TX-3, LIN-TX-4 | yes; the row's cites match the code |
| (b) response publishing | LIN-TX-5 | yes; the row omits that a commander answers foreign headers and that a failed write counts a send failure |
| (c) `linbus.update_response` | LIN-TX-6 | yes (D1) |
| (d) self-test | LIN-TX-7, LIN-TX-8 | the config gate `linbus/__init__.py:213` covers `self_test:` only, not the action (D2) |
| "`mode: listener` transmits nothing" | LIN-TX-2 | yes |
| not in the matrix | LIN-TX-9, LIN-TX-10 | transceiver enable and the TX pin before the UART owns it are not frame paths (D8) |

## 4. Receive and frame handling (LIN-RX)

**LIN-RX-1** The event task shall feed every received byte to the decoder in order: on `UART_DATA` the
event's bytes; on `UART_BREAK`, `UART_FRAME_ERR` and `UART_PARITY_ERR` first every byte still
buffered, then the resync; on `UART_FIFO_OVF` and `UART_BUFFER_FULL` it shall flush input and count
one framing error; on an inter-byte timeout it shall close the open slot. At task start it shall
discard buffered input and pending events.
*Acceptance:* a break event behind unread bytes decodes those bytes before resyncing; an overflow
discards the ring and counts one framing error.
*Source:* `linbus/lin_communication.cpp:122-207`.

**LIN-RX-2** The decoder shall enter a header on a `0x00` byte or a `UART_BREAK` event, accept `0x55`
as sync (a further `0x00` keeps it waiting, any other byte returns to break search), and on the PID
byte either start a slot (valid parity: `on_id`, then `READ_STATE_DATA`) or count one PID error and
return to break search; every PID byte adds 3 bytes to the bus-load count.
*Acceptance:* `00 55 <bad PID>` counts one PID error, calls no `on_id` and opens no slot;
`00 00 55 <PID>` opens a slot.
*Source:* `linbus/lin_protocol_handler.cpp:454-508`, `:413-430`.

**LIN-RX-3** A slot shall collect up to 9 bytes and be finalized (a) after length + 1 bytes when a
length is known, explicit length first, else the derived length latched at the header; (b) on an
inter-byte timeout or a `UART_BREAK` event with at least 2 bytes; (c) when a 10th byte arrives,
with the 9 it has, dropping the 10th. A slot closed with fewer than 2 bytes is empty (LIN-FLT-3).
*Acceptance:* a known 2-byte ID finalizes on its 3rd byte without waiting; a length change by action
after the header does not move that slot's boundary; an idle gap of one inter-byte timeout inside a
response closes the slot early.
*Source:* `linbus/lin_protocol_handler.cpp:329-336`, `:395-404`, `:419-427`, `:510-532`, `:64`.

**LIN-RX-4** A UART framing or parity error shall drop the open slot without finalizing it (decoder to
break search), except while waiting for sync, where it shall keep waiting; it shall clear the echo
expectations without counting a collision.
*Acceptance:* a framing error mid-slot produces no frame and no checksum error; a framing error
right after a break event still decodes the following `0x55`.
*Source:* `linbus/lin_protocol_handler.cpp:438-452`.

**LIN-RX-5** A finalized frame's checksum shall be checked first in the preferred mode (declared RX
mode, else the mode of this node's response entry for the ID, else enhanced) and then in the other;
a match in the other mode accepts the frame and counts one fallback; no match counts one checksum
error and drops the frame. Declared RX modes are set at setup from `responses:` first, then from
`schedule:`/`rx_ids:`/`on_frame:` hints in config order (as-is, see D10).
*Acceptance:* a classic frame on an ID declared enhanced is accepted with `checksum_fallback` +1;
a frame failing both modes is never stored; `0x3C`/`0x3D` frames are checked classic in both passes.
*Source:* `linbus/lin_protocol_handler.cpp:116-150`; `linbus/linbus.cpp:57-70`.

**LIN-RX-6** An accepted frame shall be stored by ID in the 32-entry frame table (data, length =
bytes − 1, update count + 1, timestamp): an existing entry is updated, else the first free one is
taken, else the least recently updated entry is evicted and restarts its count at 1. Frames this node
sent itself are decoded and stored like any other.
*Acceptance:* the 33rd distinct ID replaces the oldest; a responder's own echoed answer counts in
`frames_received`.
*Source:* `linbus/lin_protocol_handler.cpp:152-201`.

**LIN-RX-7** On each loop pass, for each distinct ID with an `on_frame` trigger, the loop shall read
the stored frame under the table mutex and, when its update count differs from the last one seen
(including a drop after eviction), fire every trigger for that ID once with `data` and
`data_length`, and add `count − last − 1` to `frames_coalesced` when the count rose by more than one.
*Acceptance:* three frames between two passes fire each handler once and count 2 coalesced, once per
ID; an evicted and rediscovered ID fires again.
*Source:* `linbus/linbus.cpp:200-241`.

**LIN-RX-8** RX hints (explicit length, declared checksum mode) shall be applied only before the event
task starts; a later call shall be refused with a warning and change nothing.
*Acceptance:* `configure_rx_hint` after `setup()` leaves the expected frame bytes and mode unchanged.
*Source:* `linbus/lin_communication.cpp:379-390`.

## 5. Faults and statistics (LIN-FLT)

| Counter (sensor key) | Counts | Context | Source |
|---|---|---|---|
| `commander_requests` | headers whose break, sync and PID were written | event task, under mutex | `linbus/lin_protocol_handler.cpp:240-243` |
| `id_requests_answered` | response writes that succeeded | event task, under mutex | `:76-77` |
| `send_failures` | failed header or response writes | event task, under mutex | `:69-70`, `:244-248` |
| `frames_received` | accepted frames (preferred or fallback checksum), own echoes included | event task, under mutex | `:153-154` |
| `data_bytes_received` | bytes of every finalized slot ≥ 2 bytes, checksum byte and failed frames included (D5) | event task, under mutex | `:105-107` |
| `checksum_errors` / `checksum_fallback` | LIN-RX-5 | event task, under mutex | `:138-149` |
| `pid_errors` | PID parity failures | event task, atomic delta | `:501` |
| `framing_errors` | UART frame, parity, FIFO overflow, buffer full | event task, atomic delta | `:443`; `linbus/lin_communication.cpp:188-200` |
| `collisions` | echo mismatches and lost echoes (LIN-FLT-4) | event task, atomic delta | `:347` |
| `no_responses` | empty slots seen by a commander (LIN-FLT-3) | event task, atomic delta | `:349-352` |
| `uart_breaks` | `UART_BREAK` events delivered by the driver (D6) | event task, atomic delta | `:435` |
| `frames_coalesced` | LIN-RX-7 | loop, atomic delta | `:338-342` |
| unique IDs (log only) | distinct IDs of finalized slots since boot, failed frames included | event task, under mutex | `:110-114` |

**LIN-FLT-1** Every counter shall exist as a windowed and a lifetime value; on each loop pass the
statistics shall roll over when at least 10 s have passed since the last rollover, computing rates,
bus load and error rate over the closing window and zeroing the windowed counters only; lifetime
counters never reset.
*Acceptance:* after a rollover `no_responses` is 0 and `no_responses_total` unchanged.
*Source:* `linbus/lin_protocol_handler.cpp:613-674`; `linbus/lin_communication.cpp:238`.

**LIN-FLT-2** A fault counted in the event task without the table mutex shall be kept as an atomic
pending delta and merged exactly once into both its windowed and lifetime counter by the next
statistics reader that holds the mutex; table-lock contention shall lose no count.
*Acceptance:* faults raised while another thread holds the mutex appear exactly once after release;
10 000 concurrent faults read back as 10 000 across repeated windows.
*Source:* `linbus/lin_protocol_handler.cpp:580-600`, `:602-611`, `:676-683`; `linbus/lin_protocol_handler.h:246-257`.

**LIN-FLT-3** In commander mode, a slot with a valid PID that closes on an inter-byte timeout or a
`UART_BREAK` event with fewer than 2 bytes shall count one `no_responses`, unless this node's own
response write for that header failed (then only `send_failures`); a listener or responder shall never
count it (as-is, see D9).
*Acceptance:* silent, one-byte and break-closed slots count one each, an idle timeout with no slot
open counts nothing, and a commander's requests equal frames + checksum errors + no responses for
host-driven headers.
*Source:* `linbus/lin_protocol_handler.cpp:349-352`, `:395-404`, `:419-427`, `:55`, `:68`.

**LIN-FLT-4** After each successful TX the expected echo (break marker, bytes) shall be queued in a
16-entry FIFO; each received byte shall be compared with the front and a mismatch counted as one
collision without disturbing decoding; expectations still queued at the next TX or at an inter-byte
timeout shall count one collision and be cleared. The own break may echo as a `0x00` byte or as a
`UART_BREAK` event.
*Acceptance:* a response echo with one wrong byte counts one collision and the frame still decodes;
an echo that never returns counts one collision at the next timeout.
*Source:* `linbus/lin_protocol_handler.cpp:354-393`, `:405-410`, `:414-417`, `:459-467`, `:82-89`, `:256-261`.

**LIN-FLT-5** Each loop pass in which `send_failures_total` changed shall log `LIN UART transmission
failed` and set the component warning; the warning stays until `linbus.run_self_test` clears all
component warnings.
*Acceptance:* one failed response write yields the warning on the next pass and not again until the
total changes.
*Source:* `linbus/linbus.cpp:95-100`, `:280`.

**LIN-FLT-6** Bus load shall be `100 × 10 × bus bytes / (baud × window seconds)` with bus bytes = 3
per PID byte observed plus the bytes of every finalized slot (own echoes counted once); error rate
shall be `100 × faults / (frames_received + faults)` with faults = send failures + PID + checksum +
framing errors + collisions + no responses, and 0 for an empty window, in every mode.
*Acceptance:* a header plus a 2-byte response counts 6 bus bytes in all three modes; fallback and
coalescing do not raise the error rate.
*Source:* `linbus/lin_protocol_handler.cpp:636-654`, `:105-107`, `:506`.

**LIN-FLT-7** Every 10 s of loop time the loop shall publish the lifetime totals to the counter sensors
(`TOTAL_INCREASING`), the last window's bus load and error rate (`MEASUREMENT`) and the self-test
latch, and log one statistics block with `window | lifetime` per counter (as-is, see D3).
*Acceptance:* sensors never decrease; the log lines `Commander Requests`, `ID Answers`, `Frames RX`,
`Checksum Errors`, `No Responses`, `Framing Errors`, `PID Errors` match `verify.py`'s `LIN_STAT_RE`.
*Source:* `linbus/linbus.cpp:127-198`; `linbus/sensor/__init__.py:34-79`; `script/hil/verify.py:57-60`.

**LIN-FLT-8** The statistics getters callable from lambdas (`get_commander_requests_sent()` and
siblings) shall return the current window's values, not lifetime totals.
*Acceptance:* a getter reads 0 right after a rollover while the sensor keeps its total.
*Source:* `linbus/linbus.h:72-89`; `linbus/linbus.cpp:306-347`.

**LIN-FLT-9** When `on_error` is configured, each loop pass shall fire every `on_error` trigger once per
fault class whose lifetime total changed since the previous pass, with the class name `checksum`,
`framing`, `pid`, `collision`, `send` or `no_response` (as-is, see D4).
*Acceptance:* one new no-response fires `no_response` once; a later pass with no new fault fires
nothing.
*Source:* `linbus/linbus.cpp:102-125`.

**LIN-FLT-10** *(bench)* On the rig v2 release gate, `verify.py` shall pass the LIN budget: on the
commander (Cyan), lost = requests − frames ≤ 10 % of requests with at most 2 losses not counted as
checksum, no-response, framing or PID error; on the responder (Purple), checksum + framing + PID
faults ≤ 10 % of answers, using lifetime counter deltas between the first and last statistics
block. Separately, the selftest `lin` gate shall require
(checksum errors + no responses) × 9 ≤ frames using lifetime totals since boot, without subtracting
a snapshot.
*Acceptance:* `verify.py --seconds 45 --min-laps 75` exits 0 (baseline 2026-12-06: 2.5 % / 3.2 % lost,
0 unaccounted, [tests/hil/HIL.md §LIN fault budget](../tests/hil/HIL.md#lin-fault-budget)).
*Source:* `script/hil/verify.py:50-113`; `tests/hil/selftest_report.yaml:25`.

## 6. Tasks, UART and resources (LIN-RES)

**LIN-RES-1** Each instance shall run one `lin_uart_evt` task at `LIN_UART_EVT_PRIORITY` (18), or
`configMAX_PRIORITIES − 2` when 18 does not fit, with a 4096-byte stack and no core affinity; the
priority relation to the sd_logger tasks and the loop is held by `static_assert`s.
*Acceptance:* the creation site uses the named constant; the header copies in linbus and sd_logger are
identical except for the namespace.
*Source:* `linbus/lin_communication.cpp:100-103`; `linbus/espcars_task_priorities.h:9-27`.

**LIN-RES-2** The decoder state, echo FIFO, header TX and response TX shall run only in the event
task; schedule, responses, frame table and statistics shall be read and written under the table
mutex, derived lengths through atomics, and fault deltas through atomics (LIN-FLT-2).
*Acceptance:* a response update racing a header sends either the old or the new response and frames
the slot to match the one sent; a self-test stop waits for an in-flight send.
*Source:* `linbus/lin_protocol_handler.h:187-191`, `:204-220`; `linbus/lin_protocol_handler.cpp:60-64`, `:211`.

**LIN-RES-3** Each instance shall own one HP UART, installed with a 512-byte RX ring, no TX buffer
(a write returns once its bytes are in the FIFO), a 20-event queue, RX FIFO threshold 1 and RX timeout
1 symbol, and shall refuse setup without touching the UART if a driver is already installed on it.
*Acceptance:* with a pre-installed driver, `init()` returns `ESP_ERR_INVALID_STATE` before any
parameter or pin call and the existing driver stays.
*Source:* `linbus/lin_serial.cpp:17-60`.

**LIN-RES-4** Waits shall be as follows (as-is, see D7; [#122](https://github.com/kipp-ing/ESPCars/issues/122)):
the event task takes the table mutex without blocking in `commander_send` and with `portMAX_DELAY`
in `on_id` and `on_data`; the loop takes it with `portMAX_DELAY` in every table and statistics
access; the only bounded waits are the break's `uart_wait_tx_done` (20 ms), the idle check (0) and
the queue wait (inter-byte timeout). The mutex is held across the physical header and response writes.
The loop logs a length-conflict warning while holding the table mutex
(`linbus/lin_communication.cpp:315`); a waiting `on_id` can then send a late response without a bound (D7).
*Acceptance:* the eight `portMAX_DELAY` sites in `lin_communication.cpp` and the default
`lock_data_()` callers are the complete list of unbounded waits.
*Source:* `linbus/lin_communication.cpp:245`, `:281`, `:309`, `:401`, `:421`, `:449`, `:490`, `:543`;
`linbus/lin_protocol_handler.h:262`; `linbus/lin_protocol_handler.cpp:60`, `:101`, `:211`, `:297`, `:603`, `:614`, `:677`; `linbus/lin_serial.cpp:79`.

**LIN-RES-5** The event task shall not allocate after start; heap shall be used at setup (the
`LINCommunication`, `LinSerial` and `LinProtocolHandler` objects, mutex, task, UART driver, staging
vectors) and, as-is, in the loop per fired `on_frame` update (a `std::vector`), on the first update
of each trigger ID (an `unordered_map` node) and per `linbus.update_response` (a `std::vector`;
`on_error` builds a short `std::string` per fire, within small-string storage for the six class names) ([#64](https://github.com/kipp-ing/ESPCars/issues/64)).
Static per instance: 16 schedule slots, 16 response entries, 32 frame entries, 16-entry echo FIFO,
self-test snapshots of both tables and of 64 derived lengths.
*Acceptance:* a counting allocator sees no allocation from the decoder, `on_id` or `commander_send`.
*Source:* `linbus/lin_protocol_handler.h:138-140`, `:214-218`; `linbus/lin_communication.h:121-126`, `:153-159`;
`linbus/linbus.cpp:228`, `:235`, `:122`; `linbus/linbus.h:36`, `:187-198`.

**LIN-RES-6** `setup()` (priority `BUS`) shall set up the TX and RX pins, drive `cs_pin`, install the
UART, create the protocol handler, apply schedule, responses with their RX checksum hints, explicit
hints and the self-test flag, then start the event task; on any failure it shall release what it
created and mark the component failed with a reason (as-is, see D8).
*Acceptance:* a failed task start deletes the UART driver and the mutex and leaves `lin_comm_` null.
*Source:* `linbus/linbus.cpp:19-84`; `linbus/linbus.h:47`; `linbus/lin_communication.cpp:51-120`.

**LIN-RES-7** Instances shall share no runtime state: each owns its UART, task, mutex, tables and
statistics.
*Acceptance:* two instances on one chip (responder plus listener) validate, compile and run
independently.
*Source:* `linbus/__init__.py:36-42`; `linbus/lin_communication.h:110-159`.

## 7. Configuration rules (LIN-V)

**ID convention.** The code cites one rule number: `V5` (`components/linbus/__init__.py:170`), kept
as **LIN-V5**. No test cites a V number. V1–V4 are unassigned. Uncited rules are numbered from
LIN-V6 on, each *(new ID, uncited in code)*. All paths are repo-relative. All rules are enforced at
`esphome config` time (`CONFIG_SCHEMA`, action schemas or `FINAL_VALIDATE_SCHEMA`); a rejected config
produces no firmware.

**LIN-V5** — Each `rx_ids` entry shall carry `length`, `checksum` or both.
*Acceptance:* `{lin_id: 4}` alone is rejected with "needs at least one of".
*Source:* `components/linbus/__init__.py:169-189`

**LIN-V6** — The component shall validate only on ESP32 with ESP-IDF. *(new ID, uncited in code)*
*Acceptance:* ESP8266 and ESP32-Arduino are rejected.
*Source:* `components/linbus/__init__.py:255-256`

**LIN-V7** — `mode` shall be `commander` (default), `responder` or `listener`, case-insensitive;
`master` and `slave` shall be accepted for one release cycle with one deprecation warning and
generate code identical to `commander` and `responder`. *(new ID, uncited in code)*
*Acceptance:* `slave` and `responder` produce equal validated configs and equal C++; errors name only
the canonical values.
*Source:* `components/linbus/__init__.py:87-107`, `:271`

**LIN-V8** — `schedule:` and `self_test: true` shall require `mode: commander`; `responses:` shall be
rejected with `mode: listener`. *(new ID, uncited in code)*
*Acceptance:* each of these on the wrong mode is rejected; `responses:` on a responder validates.
*Source:* `components/linbus/__init__.py:206-215`

**LIN-V9** — `schedule` and `responses` shall hold at most 16 entries and `rx_ids` at most 32, each
list with unique `lin_id`, every `lin_id` in 0–63. *(new ID, uncited in code)*
*Acceptance:* a 17th schedule entry, a duplicate `lin_id` in one list and `lin_id: 64` are rejected.
*Source:* `components/linbus/__init__.py:150-203`, `:272-286`

**LIN-V10** — A `schedule` `interval` shall be at least 1 ms. *(new ID, uncited in code)*
*Acceptance:* `interval: 0ms` is rejected with "at least 1ms"; `500us` is rejected with
"Maximum precision is milliseconds".
*Source:* `components/linbus/__init__.py:140-146`

**LIN-V11** — `length` shall be 1–8 wherever it appears and response `data` 0–8 bytes; explicit
lengths for one ID across `schedule`, `rx_ids` and `on_frame` shall agree, and a non-empty response
shall match the explicit length of its ID. *(new ID, uncited in code)*
*Acceptance:* `length: 0`, conflicting hints, and a 2-byte response against `length: 4` are rejected;
matching ones validate.
*Source:* `components/linbus/__init__.py:150-166`, `:184`, `:234-250`, `:292`

**LIN-V12** — `baud_rate` shall be 1000–20000, default 19200. *(new ID, uncited in code)*
*Acceptance:* 999 and 20001 are rejected.
*Source:* `components/linbus/__init__.py:267-269`

**LIN-V13** — `uart_port` shall be `UART_NUM_0`/`1`/`2` (default `UART_NUM_1`), and `UART_NUM_2` only
on variants with a third HP UART (ESP32, S3, P4, C61, S31). *(new ID, uncited in code)*
*Acceptance:* `UART_NUM_2` is rejected on C2/C3/C5/C6/S2/H2/H4/H21 and accepted on the five above;
codegen emits the chosen enum.
*Source:* `components/linbus/__init__.py:111-137`, `:270`, `:445`

**LIN-V14** — `uart_port` shall not be the logger's hardware UART (logger baud > 0), not a port the
stock `uart` allocator assigns (sequential, skipping the logger's), and not another linbus instance's
port; the error names the other owner. *(new ID, uncited in code)*
*Acceptance:* each clash is rejected from either instance; USB-serial-JTAG or a logger at baud 0
frees its UART.
*Source:* `components/linbus/__init__.py:352-411`

**LIN-V15** — No GPIO shall serve two linbus instances in any combination of `tx_pin`, `rx_pin` and
`cs_pin`, comparing pin identity (number plus expander) and ignoring drive options. *(new ID, uncited in code)*
*Acceptance:* the error names the other instance's role and points at this instance's key; absent
`cs_pin`s never collide.
*Source:* `components/linbus/__init__.py:314-349`, `:413-420`

**LIN-V16** — `tx_pin` and `rx_pin` shall be internal, non-inverted ESP32 GPIOs; `cs_pin` may be any
output pin, inverted or on an expander. *(new ID, uncited in code)*
*Acceptance:* an inverted or expander TX/RX pin is rejected; an inverted expander `cs_pin` validates.
*Source:* `components/linbus/__init__.py:218-231`, `:260-266`

**LIN-V17** — The sensor platform shall publish counters as `TOTAL_INCREASING` with 0 decimals and
`bus_load`/`error_rate` as `MEASUREMENT` in %; `master_requests` shall be a one-cycle alias of
`commander_requests`, and both keys together shall be rejected. *(new ID, uncited in code)*
*Acceptance:* the alias warns once and generates the same setter; both keys fail.
*Source:* `components/linbus/sensor/__init__.py:34-79`

**LIN-V18** — `linbus.update_response` shall take a templatable `lin_id` 0–63 and templatable `data`
of 0–8 bytes; `linbus.run_self_test` a templatable `enable` defaulting to `true`; neither schema
checks the instance's mode (as-is, see D1, D2). *(new ID, uncited in code)*
*Acceptance:* both actions validate on a listener; nine data bytes are rejected.
*Source:* `components/linbus/__init__.py:517-570`

**LIN-V19** — Codegen shall map an optional `checksum` to −1 (absent), 0 (`classic`) or 1
(`enhanced`) for every RX hint, and pass a `schedule` `length` as a hint with no checksum.
*(new ID, uncited in code)*
*Acceptance:* `rx_ids: [{lin_id: 16, checksum: classic}]` emits `add_rx_hint(16, 0, 0)`.
*Source:* `components/linbus/__init__.py:457-502`
*Rationale:* treating the enum object as truthy shipped classic declarations as enhanced (comment `:452-456`).

## 8. Traceability

Host tests are named as the harness prints them; they run in the glue binary named by their file
(`glue_linbus_runtime`, `glue_linbus_self_test`). Status: **covered** (the tests assert the acceptance
criterion), **partial** (they assert part of it; the GAP line names the rest), **GAP (host|compile|bench)**.
The compile fixtures `tests/components/linbus/test.esp32-idf.yaml`, `test.esp32-c3-idf.yaml`,
`test.esp32-c6-idf.yaml` (every key, both actions, every sensor) prove that code generates and
compiles; `test-dual.esp32-idf.yaml` compiles a responder plus a listener, and
`validate-dual.esp32-idf.yaml` config-validates the same pair on the bench pinout. These fixtures
assert no behavior.
[#141](https://github.com/kipp-ing/ESPCars/issues/141) holds the bench re-checks (P9-05, P9-13) of
host-covered rows; they are marked "bench re-check #141".

| ID | Test(s) | Status |
|---|---|---|
| LIN-TX-1 | `tests/linbus/test_spec.py: test_only_two_wire_write_callers`; `tests/host/test_glue_linbus_runtime.cpp: linbus_listener_with_action_entries_never_transmits`; `tests/host/test_glue_linbus_runtime.cpp: linbus_cs_is_written_once_across_loops_and_actions` | covered |
| LIN-TX-2 | `tests/host/test_glue_linbus_runtime.cpp: linbus_listener_with_action_entries_never_transmits` | covered |
| LIN-TX-3 | `tests/host/test_glue_linbus_self_test.cpp: linbus_pass_latches_and_keeps_transmitting_until_stopped` (one header per call with nine due slots), `linbus_stop_self_test_stops_headers_and_responses` (empty schedule sends nothing); `tests/host/test_glue_linbus_runtime.cpp: linbus_scheduler_preserves_due_slots_on_busy_and_locked_wakes`; `tests/host/test_glue_linbus_runtime.cpp: linbus_header_vectors_and_failed_attempts_consume_due_without_echo` | covered |
| LIN-TX-4 | `tests/host/test_glue_linbus_runtime.cpp: linbus_header_vectors_and_failed_attempts_consume_due_without_echo` | partial. **GAP (bench)**: break length on the wire (P9 `lin.break_us`, `lin.sync_us`). |
| LIN-TX-5 | `tests/host/test_glue_linbus_self_test.cpp: linbus_pass_latches_and_keeps_transmitting_until_stopped` (one write per answered ID, `0x3C`/`0x3D` included), `linbus_stop_self_test_restores_exact_user_tables`; `tests/host/test_glue_linbus_runtime.cpp: linbus_failed_response_has_no_answer_or_echo_and_warns_in_loop`, `linbus_own_failed_response_is_not_also_a_no_response`, `linbus_response_update_and_header_snapshot_share_tx_lock`; `tests/host/test_glue_linbus_runtime.cpp: linbus_responder_answers_new_action_id_and_ignores_absent_id` | partial. **GAP (bench)**: response latency (bench re-check #141). |
| LIN-TX-6 | `tests/host/test_glue_linbus_runtime.cpp: linbus_updated_response_length_decodes_complete_echo`, `linbus_explicit_length_refuses_incompatible_response_update`, `linbus_response_clear_removes_derived_length_but_keeps_explicit_hint` (keeps classic mode, clears); `tests/host/test_glue_linbus_runtime.cpp: linbus_responder_answers_new_action_id_and_ignores_absent_id`; `tests/host/test_glue_linbus_runtime.cpp: linbus_refused_id_and_full_table_preserve_publications`, `linbus_oversized_update_logs_without_component_warning_as_is` (acceptance restated as-is (D12)) | covered |
| LIN-TX-7 | `tests/host/test_glue_linbus_self_test.cpp: linbus_full_schedule_self_test_never_passes_on_subset`, `linbus_full_responses_self_test_is_incomplete_and_restores`, `linbus_full_tables_with_all_case_ids_can_run_and_restore`, `linbus_pass_latches_and_keeps_transmitting_until_stopped`, `linbus_repeated_start_preserves_original_snapshot`, `linbus_passed_self_test_restores_tables_on_stop_and_can_rearm`; `tests/host/test_glue_linbus_runtime.cpp: linbus_noncommander_self_test_installs_nothing`, `linbus_incomplete_self_test_warns_in_component_loop`, `linbus_self_test_stale_lengths_prevent_pass_through_framing_as_is` (as-is reproduction of D11, not acceptance) | covered. Noncommander no-op, full-table and no-lock warnings covered. Bench re-check #141. |
| LIN-TX-8 | `tests/host/test_glue_linbus_self_test.cpp: linbus_stop_self_test_stops_headers_and_responses`, `linbus_stop_self_test_restores_exact_user_tables`, `linbus_stop_waits_for_inflight_send_then_prevents_more_tx`, `linbus_passed_self_test_restores_tables_on_stop_and_can_rearm`; `tests/host/test_glue_linbus_runtime.cpp: linbus_self_test_restores_derived_lengths_after_temporary_action` | covered. Bench re-check #141. |
| LIN-TX-9 | `tests/host/test_glue_linbus_runtime.cpp: linbus_cs_inversion_survives_setup`; `tests/host/test_glue_linbus_runtime.cpp: linbus_cs_is_written_once_across_loops_and_actions` | covered |
| LIN-TX-10 | `tests/host/test_glue_linbus_runtime.cpp: linbus_late_hint_is_refused_and_initial_tables_precede_worker`, `linbus_hints_present_at_worker_start`, `linbus_uart_owner_refused_before_reconfiguration`, `linbus_mutex_failure_marks_setup_failed_without_uart`, `linbus_task_failure_unwinds_resources_and_retains_reason` | partial. **GAP (bench)**: TX pin level between pin setup and UART claim, on success and on a failed init (D8). |
| LIN-RX-1 | `tests/host/test_glue_linbus_runtime.cpp: linbus_event_task_drains_before_resync_and_flushes_overflow` | covered |
| LIN-RX-2 | the `header()` helper in `tests/host/test_glue_linbus_runtime.cpp` (valid header opens a slot, used throughout); `linbus_contended_worker_faults_are_retained_exactly_once` (bad parity counts one PID error); `tests/host/test_glue_linbus_runtime.cpp: linbus_sync_noise_and_invalid_pid_cannot_answer` | covered |
| LIN-RX-3 | `tests/host/test_glue_linbus_runtime.cpp: linbus_updated_response_length_decodes_complete_echo`, `linbus_response_length_change_keeps_inflight_frame_boundary`, `linbus_response_update_and_header_snapshot_share_tx_lock`, `linbus_hints_present_at_worker_start`, `linbus_response_clear_removes_derived_length_but_keeps_explicit_hint`; `tests/host/test_glue_linbus_runtime.cpp: linbus_unknown_length_overflow_drops_tenth_and_idle_splits_slot` | covered |
| LIN-RX-4 | `tests/host/test_glue_linbus_runtime.cpp: linbus_fault_event_rate_includes_all_wire_faults_but_not_fallback_or_coalescing` (partial frame discarded); `tests/host/test_glue_linbus_runtime.cpp: linbus_framing_error_keeps_sync_but_drops_partial_and_echo` | covered |
| LIN-RX-5 | `tests/host/test_glue_linbus_runtime.cpp: linbus_self_test_preserves_initial_classic_rx_preference` (fallback counted), `linbus_listener_error_rate_uses_observed_frames` (both modes fail), `linbus_hints_present_at_worker_start` (declared mode); `tests/host/test_glue_linbus_runtime.cpp: linbus_checksum_vectors_fallback_and_rejected_frame_storage` | covered |
| LIN-RX-6 | `tests/host/test_glue_linbus_runtime.cpp: linbus_updated_response_length_decodes_complete_echo` (stored length), `linbus_bus_load_counts_foreign_header_and_own_echo_once` (own echo decoded); `tests/host/test_glue_linbus_runtime.cpp: linbus_lru_refresh_eviction_and_rediscovery_dispatch` | covered |
| LIN-RX-7 | `tests/host/test_glue_linbus_runtime.cpp: linbus_all_matching_frame_triggers_fire_once_and_coalescing_is_per_id`; `tests/host/test_glue_linbus_runtime.cpp: linbus_lru_refresh_eviction_and_rediscovery_dispatch` | covered |
| LIN-RX-8 | `tests/host/test_glue_linbus_runtime.cpp: linbus_late_hint_is_refused_and_initial_tables_precede_worker` | covered |
| LIN-FLT-1 | `tests/host/test_glue_linbus_runtime.cpp: linbus_commander_counts_every_unanswered_header_once`, `linbus_contended_fault_deltas_survive_repeated_statistics_windows`; `tests/host/test_glue_linbus_runtime.cpp: linbus_statistics_publication_and_window_getters` | covered |
| LIN-FLT-2 | `tests/host/test_glue_linbus_runtime.cpp: linbus_contended_worker_faults_are_retained_exactly_once`, `linbus_contended_fault_deltas_survive_repeated_statistics_windows` | covered |
| LIN-FLT-3 | `tests/host/test_glue_linbus_runtime.cpp: linbus_commander_counts_every_unanswered_header_once`, `linbus_listener_and_responder_never_count_no_response`, `linbus_own_failed_response_is_not_also_a_no_response`; `tests/host/test_glue_linbus_runtime.cpp: linbus_local_requests_reconcile_with_all_slot_outcomes` | covered |
| LIN-FLT-4 | `tests/host/test_glue_linbus_runtime.cpp: linbus_echo_mismatch_decodes_and_missing_echo_counts_once`; `tests/host/test_glue_linbus_runtime.cpp: linbus_framing_error_keeps_sync_but_drops_partial_and_echo` | covered |
| LIN-FLT-5 | `tests/host/test_glue_linbus_runtime.cpp: linbus_failed_response_has_no_answer_or_echo_and_warns_in_loop`; `tests/host/test_glue_linbus_runtime.cpp: linbus_failed_header_warning_logs_only_on_total_change` | covered |
| LIN-FLT-6 | `tests/host/test_glue_linbus_runtime.cpp: linbus_bus_load_counts_foreign_header_and_own_echo_once`, `linbus_listener_error_rate_uses_observed_frames`, `linbus_fault_event_rate_includes_all_wire_faults_but_not_fallback_or_coalescing`, `linbus_commander_counts_every_unanswered_header_once`; `tests/host/test_glue_linbus_runtime.cpp: linbus_statistics_publication_and_window_getters` | covered |
| LIN-FLT-7 | `tests/host/test_glue_linbus_runtime.cpp: linbus_statistics_publication_and_window_getters`; `tests/linbus/test_spec.py: test_production_statistics_log_matches_verify_parser` | covered |
| LIN-FLT-8 | `tests/host/test_glue_linbus_runtime.cpp: linbus_statistics_publication_and_window_getters` | covered |
| LIN-FLT-9 | `tests/host/test_glue_linbus_runtime.cpp: linbus_no_response_fires_on_error_once_per_new_count`; `tests/host/test_glue_linbus_runtime.cpp: linbus_all_error_classes_fire_once_per_pass_for_every_trigger` | covered |
| LIN-FLT-10 | `tests/hil/test_rig_v2.py::test_verify_lin_budget_and_accounting`, `::test_verify_purple_lin_budget` (gate logic) | partial: gate logic host-tested. **GAP (bench)**: the level itself is the `verify.py` run (last ALL GREEN 2026-12-06); the selftest `lin` formula has no host test. |
| LIN-RES-1 | `tests/host/test_task_priorities.cpp: linbus_task_priorities_match_pre_a2_literals`; `tests/ci_custom/test_task_priorities.py::test_task_creation_sites_use_named_priorities`, `::test_priority_header_copies_identical`; the `static_assert`s compile in every linbus fixture; `tests/host/test_glue_linbus_runtime.cpp: linbus_task_and_uart_parameters_are_observed_at_setup` | covered |
| LIN-RES-2 | `tests/host/test_glue_linbus_runtime.cpp: linbus_response_update_and_header_snapshot_share_tx_lock`, `linbus_response_length_change_keeps_inflight_frame_boundary`; `tests/host/test_glue_linbus_self_test.cpp: linbus_stop_waits_for_inflight_send_then_prevents_more_tx` | covered |
| LIN-RES-3 | `tests/host/test_glue_linbus_runtime.cpp: linbus_uart_owner_refused_before_reconfiguration`; `tests/host/test_glue_linbus_runtime.cpp: linbus_task_and_uart_parameters_are_observed_at_setup` | covered |
| LIN-RES-4 | `tests/host/test_glue_linbus_self_test.cpp: linbus_stop_waits_for_inflight_send_then_prevents_more_tx` (loop blocks while the event task holds the mutex); `tests/host/test_glue_linbus_runtime.cpp: linbus_runtime_mutex_wait_contract`; `tests/linbus/test_spec.py: test_unbounded_wait_inventory` | covered |
| LIN-RES-5 | `tests/host/test_glue_linbus_runtime.cpp: linbus_worker_paths_allocate_zero_and_frame_dispatch_allocates` | covered |
| LIN-RES-6 | `tests/host/test_glue_linbus_runtime.cpp: linbus_task_failure_unwinds_resources_and_retains_reason`, `linbus_mutex_failure_marks_setup_failed_without_uart`, `linbus_late_hint_is_refused_and_initial_tables_precede_worker`, `linbus_self_test_preserves_initial_classic_rx_preference` (response checksum becomes the RX hint); `tests/host/test_glue_linbus_runtime.cpp: linbus_setup_failures_explain_reason_and_create_no_worker` | covered (the TX-pin question is D8) |
| LIN-RES-7 | `tests/linbus/test_multi_instance.py::test_component_is_multi_conf`, `::test_two_segments_accepted`; compiles `tests/components/linbus/test-dual.esp32-idf.yaml`, config-validates `validate-dual.esp32-idf.yaml` | partial. **GAP (bench)**: two instances on one chip running at once (bench re-check #141, P9-05 dual listener). |
| LIN-V5 | `tests/linbus/test_spec.py: test_rx_id_requires_information` | covered |
| LIN-V6 | `tests/test_platform_limits.py::test_platform_rejected` | covered |
| LIN-V7 | `tests/linbus/test_modes.py::test_deprecated_modes_normalize_and_warn`, `::test_canonical_modes_accept_case_without_warning`, `::test_default_remains_commander`, `::test_invalid_mode_errors_use_canonical_terms`, `::test_deprecated_mode_generates_identical_code` | covered |
| LIN-V8 | `tests/linbus/test_modes.py::test_active_options_require_commander`, `::test_listener_still_rejects_responses`; `tests/linbus/test_multi_instance.py::test_mode_validation_still_applies_per_instance`; `tests/linbus/test_spec.py: test_active_config_positive_modes` | covered |
| LIN-V9 | `tests/linbus/test_spec.py: test_table_limits_duplicates_and_id_range` | covered |
| LIN-V10 | `tests/linbus/test_spec.py: test_schedule_interval_floor` | covered |
| LIN-V11 | `tests/linbus/test_review_b2.py::test_response_conflicting_explicit_length_rejected`, `::test_matching_explicit_lengths_and_responses_stay_valid`, `::test_conflicting_length_hints_rejected`; `tests/linbus/test_spec.py: test_length_bounds`; `tests/linbus/test_spec.py: test_response_data_bound` | covered |
| LIN-V12 | `tests/linbus/test_spec.py: test_baud_bounds_and_default` | covered |
| LIN-V13 | `tests/linbus/test_uart_ports.py::test_uart_port_matches_available_hp_uarts`, `::test_uart2_remains_valid_where_physically_available`, `::test_uart_port_codegen_emits_selected_enum` | covered |
| LIN-V14 | `tests/linbus/test_review_b2.py::test_logger_uart_clash_rejected`, `::test_unused_logger_uart_accepted`, `::test_stock_uart_allocation_clash_rejected`, `::test_stock_uart_allocator_skips_logger_in_middle`; `tests/linbus/test_multi_instance.py::test_shared_uart_port_rejected` | covered |
| LIN-V15 | `tests/linbus/test_multi_instance.py::test_shared_pin_rejected`, `::test_distinct_pins_and_uarts_survive_both_directions`, `::test_cs_pin_is_optional_and_not_compared_when_absent`; `tests/linbus/test_spec.py: test_all_pin_role_conflicts_name_owner_and_path` | covered |
| LIN-V16 | `tests/linbus/test_review_b2.py::test_inverted_uart_pin_rejected`, `::test_expander_uart_pin_rejected`, `::test_cs_inversion_and_expander_remain_valid` | covered |
| LIN-V17 | `tests/linbus/test_modes.py::test_request_sensor_alias_normalizes_and_warns`, `::test_request_sensor_alias_rejects_both_keys`, `::test_request_sensor_alias_generates_identical_code`; `tests/linbus/test_spec.py: test_sensor_metadata` | covered |
| LIN-V18 | `tests/linbus/test_spec.py: test_actions_accept_listener_and_enforce_bounds` | covered |
| LIN-V19 | `tests/linbus/test_spec.py: test_rx_hint_codegen_tristate`; `tests/linbus/test_spec.py: test_rx_checksum_only_codegen` | covered |

## 9. Divergences and open questions

Related open issues, referenced and not re-filed: [#155](https://github.com/kipp-ing/ESPCars/issues/155)
(`update_response` widens TX), [#122](https://github.com/kipp-ing/ESPCars/issues/122) (bounded waits),
[#64](https://github.com/kipp-ing/ESPCars/issues/64) (heap in the runtime path),
[#134](https://github.com/kipp-ing/ESPCars/issues/134) (open ESPHome-review rows, e.g. lin#16 the
`unordered_map`, lin#25 the 10 s work in `loop()`, lin#33 the stale `LinStateMachine` comment at
`linbus/lin_communication.h:32`), [#141](https://github.com/kipp-ing/ESPCars/issues/141) (bench re-checks).

- **D1 (TX safety, #155).** `linbus.update_response` on an ID without a `responses:` entry creates
  one in a free slot (`linbus/lin_communication.cpp:358-373`), so a responder or commander starts
  answering an ID the config never declared. The user guide's action table says it publishes "for an
  id already known to this instance" (`docs/linbus-user-guide.md:329`); §3.3 of the same guide says
  it creates one (`docs/linbus-user-guide.md:147-148`); ARCHITECTURE row (c) agrees with the code.
  Neither the action schema nor the runtime checks the mode (`linbus/__init__.py:517-530`). Affects
  LIN-TX-6, LIN-V18.
- **D2.** ARCHITECTURE row (d) cites `linbus/__init__.py:213` as the commander-only config gate for
  both `self_test: true` and `linbus.run_self_test`. That check covers only the `self_test:` key; the
  action validates on any mode (`linbus/__init__.py:552-563`). Only the runtime check
  (`linbus/lin_communication.cpp:482`) stops it: no TX, but a silent no-op with no warning and
  `self_test_pass` false. Affects LIN-TX-7, LIN-V18.
- **D3.** The user guide calls the first column a "10s window" and says to read it as "is this
  happening right now" (`docs/linbus-user-guide.md:204-222`); the getter comment says the same
  (`linbus/linbus.h:72-82`). The rollover runs on the `esp_timer` clock from `lin_process()`
  (`linbus/lin_protocol_handler.cpp:617-621`, `linbus/lin_communication.cpp:238`), the log on the
  independent loop clock (`linbus/linbus.cpp:128-130`). The printed and returned window values are
  the counts since the last rollover, a partial window of drifting length, while Bus Load and Error
  Rate are the last completed window. `verify.py` reads lifetime values only, so the gate is not
  affected. Affects LIN-FLT-1, LIN-FLT-7, LIN-FLT-8.
- **D4.** `on_error` fires once per fault class per loop pass in which the total changed
  (`linbus/linbus.cpp:118-124`), not once per fault: three checksum errors between two passes fire
  once. The class comment says "fired once per newly-counted error" (`linbus/linbus.h:31-33`); the
  user guide says "fires on a transport error" (`docs/linbus-user-guide.md:296`). Affects LIN-FLT-9.
- **D5.** `data_bytes_received` adds every finalized slot's bytes, checksum byte included, before the
  checksum is checked (`linbus/lin_protocol_handler.cpp:105-107` before `:135`); the code comment's
  "4 data + checksum" arithmetic agrees (`linbus/linbus.cpp:175-176`). The user guide says "payload
  bytes received" (`docs/linbus-user-guide.md:346`). Affects the LIN-FLT counter table.
- **D6.** `uart_breaks` counts only `UART_BREAK` events from the driver
  (`linbus/lin_protocol_handler.cpp:431-435`); a break that arrives as an in-band `0x00` byte (the
  code's HW-0b case) is not counted. The user guide says "LIN break conditions seen"
  (`docs/linbus-user-guide.md:348`). Affects the LIN-FLT counter table.
- **D7 (TX safety, #122).** The header comment says fault paths "never wait for the table mutex"
  (`linbus/lin_protocol_handler.h:246-249`). Checksum errors are counted in `on_data` under a
  `portMAX_DELAY` lock (`linbus/lin_protocol_handler.cpp:101`, `:145-146`) and response send failures
  under `on_id`'s (`:60`, `:69-70`). Nothing is lost, but these fault paths wait, in the
  priority-18 task, on a loop that may hold the mutex. In particular, the loop logs `ESP_LOGW`
  inside `set_response_data` before releasing the table mutex (`linbus/lin_communication.cpp:315-316`).
  `on_id` can wait without a bound and write its response after the slot is no longer current: a late
  response is TX-relevant. Leave the behavior as is for #122. Affects LIN-RES-4, LIN-FLT-2, LIN-TX-5.
- **D8 (TX safety, open).** `setup()` configures `tx_pin` as a plain GPIO output and drives `cs_pin`
  to enable the transceiver (`linbus/linbus.cpp:23-32`) before the UART takes the pin
  (`linbus/lin_serial.cpp:40`, reached from `linbus/linbus.cpp:41`). ESPHome's pin setup sets the
  mode without a level (esphome `components/esp32/gpio.cpp:162-193`, 2026.11.0). If init fails, e.g.
  on an already installed UART (`linbus/lin_serial.cpp:18-21`), the pin stays a GPIO output with the
  transceiver enabled for the rest of the run. Whether that holds the bus dominant, and whether the
  short window on a good boot produces a dominant pulse, has not been measured. Affects LIN-TX-10,
  LIN-RES-6.
- **D9.** `no_responses` is counted for every empty slot a commander observes
  (`linbus/lin_protocol_handler.cpp:349-352`), including a slot opened by another node's header. The
  comment (`linbus/lin_protocol_handler.h:222-225`) and the user guide
  (`docs/linbus-user-guide.md:354`) say "a header this instance sent". They differ only on a bus with
  a second commander. Affects LIN-FLT-3.
- **D10 (open).** RX checksum declarations are not cross-validated: `_validate_lengths` compares
  lengths only (`linbus/__init__.py:234-250`). Setup applies the `responses:` mode as an RX hint first,
  then `schedule`/`rx_ids`/`on_frame` hints in config order (`linbus/linbus.cpp:57-70`,
  `linbus/__init__.py:465-502`), so a later `checksum:` silently overrides an earlier one for RX.
  No doc states the precedence. Affects LIN-RX-5.
- **D11 (host-reproduced).** The self-test installs its cases without updating derived lengths
  (`linbus/lin_communication.cpp:552-555`, `:588-599`). A test ID that already has a shorter user
  response, or an explicit length, keeps that length for framing (`linbus/lin_protocol_handler.cpp:329-336`):
  the commander finalizes the test frame early, fails its checksum and never passes that case.
  The user guide says test IDs may override user entries (`docs/linbus-user-guide.md:235-237`) and
  does not mention this case. `linbus_self_test_stale_lengths_prevent_pass_through_framing_as_is`
  reproduces this through production decoding: two full laps with a stale derived or explicit
  payload length of 1 or 2 for ID 0 yield two checksum errors, no stored ID 0 frame and PASS false;
  the no-hint control passes. This is an as-is reproduction, not acceptance. Affects LIN-TX-7.
- **D12 (component warning).** A 9-byte `linbus.update_response` logs "data too long" and returns
  without setting the component warning (`linbus/linbus.cpp:289-292`); only refusals from
  `set_response_data` set it (`:301-302`). `linbus_oversized_update_logs_without_component_warning_as_is`
  pins the missing warning and unchanged publication as an as-is reproduction, not acceptance.
  Affects LIN-TX-6.
- **D13 (TX safety).** After a good break and a failed sync write, the PID is still written
  (`linbus/lin_protocol_handler.cpp:235-237`), so a header without a sync byte can reach the wire.
  The real-world risk is low: with no TX buffer, a write fails only on a parameter error, and then
  the PID write fails too. Affects LIN-TX-4.

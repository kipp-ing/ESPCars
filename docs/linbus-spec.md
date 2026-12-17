# `linbus` — specification v1

## 1. Status, scope, owner, change process

- **Status:** v1, based on the as-is snapshot at `45f5b13`, with approved fixes below.
  Source citations follow HEAD. Remaining divergences carry `(as-is, see D<n>)`; §9 records
  unresolved behavior and bench debt for implemented fixes.
  Jan approved four of them for change on 2026-12-07 (D2, D10, D12, D13,
  [#175](https://github.com/kipp-ing/ESPCars/issues/175)); their requirements state the fixed behavior
  and §9 no longer lists them. D1 (#155), D8 (#173) and D11 (#174) were also approved
  on 2026-12-07 and reconfirmed on 2026-12-08; those requirements below state the
  fixed behavior, with bench debt recorded in §9.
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
| PID | 6-bit ID plus parity: bit 6 = ID0⊕ID1⊕ID2⊕ID4, bit 7 = ¬(ID1⊕ID3⊕ID4⊕ID5) (`linbus/lin_protocol_handler.cpp:595-600`) |
| slot | the response phase after a header with a valid PID (decoder state `READ_STATE_DATA`) until the frame is finalized |
| classic / enhanced checksum | inverted 8-bit sum with end-around carry over the data bytes; enhanced adds the PID. IDs `0x3C`/`0x3D` are always classic (`linbus/lin_protocol_handler.cpp:296-318`) |
| response entry | one of 16 slots in `responses_`: payload plus checksum byte, checksum mode; `data_length == 0` marks it free |
| explicit length | a `length:` from `schedule:`, `rx_ids:` or `on_frame:`; immutable after the event task starts |
| derived length | the payload length of this node's own response entry for an ID; changes with `linbus.update_response` |
| inter-byte wait | UART queue wait of approximately 3 byte times, rounded up to milliseconds and converted to ticks, with a minimum of 2 ticks. Used in DATA or while TX echo is pending, including immediately after a local header. |
| idle event-task wait | With no open slot or pending echo, responders and listeners wait for UART events indefinitely. A commander waits for the earliest active schedule deadline, capped at 1 s and floored at 1 tick. A skipped table lock retries in 1 tick. |
| known response budget | From the observed valid PID to the end of the checksum, LIN 2.2A allows 1.4 × 10 × (payload length + 1) bit times, at 1/baud per bit. The task rounds the budget up to microseconds and checks it only on an inter-byte timeout. |
| window / lifetime | snapshots report the last completed window (≥ 10 s) and current lifetime counters |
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
| `linbus.update_response` | updates or re-enables only IDs declared under `responses:` | commander, responder | per action; undeclared IDs are refused |
| self-test (`self_test: true`, `linbus.run_self_test`) | headers and answers for nine fixed IDs, including diagnostic `0x3C`/`0x3D` | commander | start and stop by action; stop restores pre-run tables; a response cleared during the run is sent again |
| listener | nothing | — | — |

**LIN-TX-1** The component shall put bytes on the LIN wire from exactly two places, both in the
event task: the header in `LinProtocolHandler::commander_send` (break, sync, PID) and the response
write in `LinProtocolHandler::on_id`.
*Acceptance:* `send_break` and `write_bytes` have no other caller in `components/linbus/`; no loop,
setup or action path writes to the UART.
*Source:* `linbus/lin_protocol_handler.cpp:263-273`, `:83`; `linbus/lin_communication.cpp:224-226`, `:178-206`.
*Rationale:* two choke points make the mode, idle and table-lock gates complete.

**LIN-TX-2** An instance in `mode: listener` shall transmit nothing, even when its response table
holds response entries supplied through C++.
*Acceptance:* a listener with a stored response entry, fed a matching header, run through
`commander_send` and `loop()`, writes zero bytes and sends no break.
*Source:* `linbus/lin_protocol_handler.cpp:72-74`, `:237-240`; `linbus/lin_communication.cpp:224-226`.
*Rationale:* the listener is the documented safe start on an unknown bus (user guide §6).

**LIN-TX-3** A commander shall send at most one header per event-task wake, for an occupied schedule
slot that was never attempted or whose scheduled deadline has arrived, scanning round-robin
from the slot after the last attempt and requiring an idle bus (decoder outside DATA, no pending
echo, at least 3 bit times since the last received byte, UART TX done). The first attempt sets the schedule
timestamp to the attempt time. Later attempts advance it by the configured interval only when
lateness is less than half the interval, with the half interval rounded down to whole
milliseconds. At or beyond that threshold the attempt time becomes the new schedule timestamp.
A held table mutex or busy bus
leaves the deadline due; a failed send advances it by the same rule as a successful send.
*Acceptance:* with nine due entries one call sends one header; a zero interval is inactive;
a busy bus or held mutex leaves the same slot eligible on retry; a failed break consumes the
attempt; for a 50 ms interval, an attempt 24 ms late keeps phase and leaves 26 ms until the
next deadline. At 25 ms late or later, the next deadline is a full 50 ms from the attempt.
*Source:* `linbus/lin_protocol_handler.cpp:209-310`; `linbus/lin_communication.cpp:164-227`.
*Rationale:* there is no enable gate: a commander with a schedule transmits from boot (row (a)).

**LIN-TX-4** A header shall be a break (LIN-TX terms: one `0x00` at half baud, wait for TX done
bounded at 20 ms, baud restored even on failure), then `0x55`, then the PID; each byte shall be
written only if the step before it succeeded, so a failed sync write ends the header without a PID
byte. A failed break, nominal-baud restore or write shall count one send failure and register no
echo expectation. If the nominal baud cannot be restored, response writes remain disabled until a
later break attempt successfully restores the configured baud.
*Acceptance:* PID of `0x00` is `0x80`, of `0x3C` is `0x3C`, of `0x3D` is `0x7D`; after a failed
`uart_wait_tx_done` the UART runs at the configured baud; a failed sync write is followed by no PID
byte, counts one send failure, registers no echo, consumes the slot, and the next due slot sends a
whole header; on the wire the dominant break lasts 18 nominal bit times.
*Source:* `linbus/lin_serial.cpp:69-84`; `linbus/lin_protocol_handler.cpp:263-303`.

**LIN-TX-5** In commander and responder mode, on every header with a valid PID the event task shall,
under the table mutex, latch the slot's frame length and write the response entry for that ID if one
exists, immediately after the PID byte. The event task waits at most one tick for that mutex.
If the wait times out or leaves too little time for the response, the task skips TX and counts a
response lock skip. A successful write counts one answer and queues its echo expectation. A failed
write counts one send failure without an answer or echo expectation.
*Acceptance:* each answered ID costs exactly one `write_bytes` of payload plus checksum; an ID
without an entry writes nothing; a header from another node for an entry's ID is answered too.
*Source:* `linbus/lin_protocol_handler.cpp:70-110`, `:512-530`.

**LIN-TX-6** `linbus.update_response` shall refuse any ID not declared under this instance's
`responses:` with `ESP_LOGE`, a component warning and no table or length change; for a declared ID it
shall, under the table mutex, replace an existing payload keeping its checksum mode, or re-enable a
cleared entry using enhanced checksum; empty data shall clear the entry and derived length without
revoking that configured ID. More than 8 bytes, an ID above `0x3F`, a conflicting explicit length or
no free slot shall be logged and refused, preserving existing publications. Listener mode still
never transmits (LIN-TX-2). Constant undeclared IDs fail configuration validation (LIN-V18).
*Acceptance:* an unconfigured action ID takes no slot and answers no header, even during self-test;
a configured ID still updates, clears and re-enables; a refusal leaves all stored responses intact.
*Source:* `linbus/linbus.cpp:75-85`, `:317-345`; `linbus/linbus.h:115-117`;
`linbus/__init__.py:510-523`; `linbus/lin_communication.cpp:302-376`.
*Rationale:* actions cannot widen the configured TX ID set (#155, row (c)).

**LIN-TX-7** A `linbus.run_self_test` aimed at an instance outside commander mode shall be a config
error, like `self_test: true` (LIN-V8); the runtime gate shall still do nothing outside commander
mode, with no component warning and PASS false; in commander mode it shall install from the loop all nine cases
(`0x00`, `0x01`, `0x15`, `0x1F`, `0x3B`, `0x3C`, `0x3D`, `0x3E`, `0x3F`, fixed intervals 120–330 ms,
payload bytes `0xA0 + id + k`, enhanced) into both tables at once under the table mutex, overriding
user entries for those IDs, or on installation failure (no table lock or tables full) install
nothing, set `incomplete`, keep a component warning and keep `self_test_pass` false; each test ID
shall use its test payload length for derived length and framing, temporarily overriding explicit
lengths without mutating them; test traffic shall continue after PASS until stopped.
*Acceptance:* with either table lacking room for the cases it does not already hold, the tables are
byte-identical before and after start and no test header or answer is sent; with room, every case
transmits until `enable: false`; two complete decoded laps pass even with stale shorter derived or
explicit lengths, and stopping restores the user framing.
*Source:* `linbus/__init__.py:222`, `:409-424`, `:497-507`;
`linbus/lin_communication.cpp:482-492`, `:528-614`, `:616-640`;
`linbus/lin_protocol_handler.cpp:354-363`; `linbus/lin_protocol_handler.h:161-162`, `:193-195`.
*Rationale:* the self-test sends diagnostic IDs `0x3C`/`0x3D` on whatever bus is attached (row (d)).

**LIN-TX-8** A stop request pauses new headers and responses while the event task finishes any send
it has already admitted. The loop restores the schedule, responses and derived lengths byte for byte
under the table mutex, removes the test lengths so user framing applies again, discards action edits
made during the run, and clears PASS. If the lock times out, the component keeps its warning and
retries restoration every loop pass. User traffic can resume once restoration succeeds.
*Acceptance:* while a real worker thread holds the lock, stop returns with restoration pending and
the loop retries. No new transmission starts before restoration, even if the table mutex becomes
free in the meantime. Restored user entries transmit with their pre-test configuration.
*Source:* `linbus/lin_communication.cpp` (`lin_process`, `enable_self_test`, `self_test_restore_`);
`linbus/lin_protocol_handler.cpp` (`on_id`, `commander_send`).

**LIN-TX-9** The component shall send no LIN wake-up pulse and no go-to-sleep frame of its own,
and shall write `cs_pin` logically low before its pad becomes an output (a held pad keeps its latch
until its own setup) and again before TX/RX pin setup, then high only after successful UART
initialization, immediately before event-task creation; a failed task start drives it low again.
Successful setup leaves it high with no runtime sleep control.
*Acceptance:* the first level written is the disabled level for both polarities; inverted CS honors
both levels; no loop or action changes CS; failure leaves CS disabled.
*Source:* `linbus/linbus.cpp:24-117`; `linbus/lin_communication.cpp:50-120`.

**LIN-TX-10** No TX shall happen before the event task starts, and the task shall start only after
the initial schedule, responses and RX hints are applied; the transceiver shall stay disabled until
the UART owns TX and shall be enabled before the worker starts, so its first header never meets a
disabled transceiver; failed init or task start shall leave CS disabled, no task running and the
component failed.
*Acceptance:* at task creation both tables hold their configured entries and CS is enabled; an
installed UART, failed mutex, UART parameter/pin/driver failure or failed task leaves no enabled
transceiver or worker.
*Source:* `linbus/linbus.cpp:24-117`; `linbus/lin_communication.cpp:50-120`.

Cross-check with [ARCHITECTURE.md §TX gate matrix, LIN](ARCHITECTURE.md#lin):

| Row | Spec | Agrees? |
|---|---|---|
| (a) commander headers | LIN-TX-3, LIN-TX-4 | yes; the row's cites match the code |
| (b) response publishing | LIN-TX-5 | yes; the row omits that a commander answers foreign headers and that a failed write counts a send failure |
| (c) `linbus.update_response` | LIN-TX-6 | yes; configured IDs only (#155) |
| (d) self-test | LIN-TX-7, LIN-TX-8 | yes; the config gates are `linbus/__init__.py:222` (`self_test:`) and `:497-507` (`linbus.run_self_test`), the runtime gate `linbus/lin_communication.cpp:483` |
| "`mode: listener` transmits nothing" | LIN-TX-2 | yes |
| not in the matrix | LIN-TX-9, LIN-TX-10 | CS stays disabled until the UART owns TX and is enabled just before the worker starts; physical boot waveforms remain unmeasured (#173) |

## 4. Receive and frame handling (LIN-RX)

**LIN-RX-1** On `UART_DATA`, the event task shall decode the RX ring's buffered snapshot in order,
including bytes whose data notification was dropped. On `UART_BREAK`, `UART_FRAME_ERR` and
`UART_PARITY_ERR` it shall drain the ring before resyncing. On `UART_FIFO_OVF` and
`UART_BUFFER_FULL` it shall flush input and record one overflow event in both `rx_overflow` and
the aggregate framing counter. On an inter-byte timeout it shall apply LIN-RX-3 and LIN-FLT-4.
At task start it shall discard buffered input and pending events.
*Acceptance:* a surviving data notification drains bytes from a dropped notification. A break event
behind unread bytes decodes those bytes before resyncing. A FIFO or ring overflow discards the ring
and increments both counters once.
*Source:* `linbus/lin_communication.cpp` (`uart_event_task_trampoline`).

**LIN-RX-2** The decoder shall enter a header on a `0x00` byte or a `UART_BREAK` event, accept `0x55`
as sync (a further `0x00` keeps it waiting, any other byte returns to break search), and on the PID
byte either start a slot (valid parity: `on_id`, then `READ_STATE_DATA`) or count one PID error and
return to break search; every PID byte adds 3 bytes to the bus-load count.
*Acceptance:* `00 55 <bad PID>` counts one PID error, calls no `on_id` and opens no slot;
`00 00 55 <PID>` opens a slot.
*Source:* `linbus/lin_protocol_handler.cpp:481-540`, `:440-457`.

**LIN-RX-3** A slot shall collect up to 9 bytes and finalize at payload length plus checksum
when the length is known (latched at the PID from the self-test override, explicit hint, or
derived response length, in that order), or on an inter-byte timeout if no response byte has
arrived, the length is unknown, or the PID-relative response deadline has been reached. A slot
with zero response bytes closes at the first inter-byte timeout in every mode. A hardware break
ends an open slot. A 10th byte in an unknown-length slot finalizes the first 9, then enters break
search with that byte. A `0x00` there starts the next header.
A slot closed with fewer than 2 bytes is empty (LIN-FLT-3).
*Acceptance:* a known-length response that has started survives a gap inside the budget; a
timeout at or beyond the deadline finalizes the collected bytes through the usual checksum or
empty-slot path. Delayed task reads alone leave the slot open. After an unanswered header and
one inter-byte timeout, the next header decodes normally. A length update after the PID
leaves the open slot's length and deadline intact.
*Source:* `linbus/lin_protocol_handler.cpp` (`receive_decode`, `finalize_slot_`, `on_inter_byte_timeout`, `on_uart_break`).

**LIN-RX-4** A UART framing or parity error shall drop the open slot without finalizing it (decoder to
break search), except while waiting for sync, where it shall keep waiting; it shall clear the echo
expectations without counting a collision.
*Acceptance:* a framing error mid-slot produces no frame and no checksum error; a framing error
right after a break event still decodes the following `0x55`.
*Source:* `linbus/lin_protocol_handler.cpp:465-479`.

**LIN-RX-5** A finalized frame's checksum shall be checked first in the preferred mode (declared RX
mode, else the mode of this node's response entry for the ID, else enhanced) and then in the other;
a match in the other mode accepts the frame and counts one fallback; no match counts one checksum
error and drops the frame. Declared RX modes are set at setup from `responses:` first, then from
`rx_ids:`/`on_frame:` hints; a response's checksum (explicit or the default `enhanced`) and the hints
for one ID must agree (LIN-V20), so neither overrides the other.
*Acceptance:* a classic frame on an ID declared enhanced is accepted with `checksum_fallback` +1;
a frame failing both modes is never stored; `0x3C`/`0x3D` frames are checked classic in both passes.
*Source:* `linbus/lin_protocol_handler.cpp:132-166`; `linbus/linbus.cpp:76-91`.

**LIN-RX-6** An accepted frame shall be stored by ID in the 32-entry frame table (data, length =
bytes − 1, update count + 1, timestamp): an existing entry is updated, else the first free one is
taken, else the least recently updated entry is evicted and restarts its count at 1. Frames this node
sent itself are decoded and stored like any other.
*Acceptance:* the 33rd distinct ID replaces the oldest; a responder's own echoed answer counts in
`frames_received`.
*Source:* `linbus/lin_protocol_handler.cpp:168-223`.

**LIN-RX-7** On each loop pass, for each distinct ID with an `on_frame` trigger, the loop shall read
the stored frame under the table mutex and, when its update count differs from the last one seen
(including a drop after eviction), fire every trigger for that ID once with `data` and
`data_length`, and add `count − last − 1` to `frames_coalesced` when the count rose by more than one.
*Acceptance:* three frames between two passes fire each handler once and count 2 coalesced, once per
ID; an evicted and rediscovered ID fires again.
*Source:* `linbus/linbus.cpp:231-269`.

**LIN-RX-8** RX hints (explicit length, declared checksum mode) shall be applied only before the event
task starts; a later call shall be refused with a warning and change nothing.
*Acceptance:* `configure_rx_hint` after `setup()` leaves the expected frame bytes and mode unchanged.
*Source:* `linbus/lin_communication.cpp:378-389`.

## 5. Faults and statistics (LIN-FLT)

| Counter (sensor key) | Counts | Context | Source |
|---|---|---|---|
| `commander_requests` | headers whose break, sync and PID were written | event task, under mutex | `linbus/lin_protocol_handler.cpp:265-268` |
| `id_requests_answered` | response writes that succeeded | event task, under mutex | `:92-93` |
| `send_failures` | failed header or response writes | event task, under mutex | `:85-86`, `:269-272` |
| `frames_received` | accepted frames (preferred or fallback checksum), own echoes included | event task, under mutex | `:169-170` |
| `data_bytes_received` | bytes of finalized slots ≥ 2 bytes processed under the table lock, including checksums and checksum failures | event task, under mutex | `:121-123` |
| `checksum_errors` / `checksum_fallback` | LIN-RX-5 | event task, under mutex | `:154-165` |
| `pid_errors` | PID parity failures | event task, atomic delta | `:533` |
| `framing_errors` | UART frame, parity, FIFO overflow, buffer full | event task, atomic delta | `:470`; `linbus/lin_communication.cpp:187-199` |
| `collisions` | echo mismatches and lost echoes (LIN-FLT-4) | event task, atomic delta | `:374` |
| `no_responses` | empty slots seen by a commander (LIN-FLT-3) | event task, atomic delta | `:376-379` |
| `uart_breaks` | `UART_BREAK` events delivered by the driver; a break received as an in-band `0x00` byte is not counted | event task, atomic delta | `:462` |
| `frames_coalesced` | LIN-RX-7 | loop, atomic delta | `:365-369` |
| `lock_timeouts` (log only) | bounded table waits that fail and response admissions whose lock delay exhausts the response timing budget | atomic pending deltas from loop and event task | `linbus/lin_protocol_handler.cpp` (`merge_pending_statistics_`) |
| `rx_overflow` (log only) | delivered UART FIFO overflow and ring-buffer-full events, also included once in `framing_errors` | event task, atomic delta | `linbus/lin_protocol_handler.cpp` (`on_rx_overflow`) |
| `truncated_slots` (log only) | listener or responder slots finalized with 0–1 response bytes (LIN-FLT-3) | event task, atomic delta | `linbus/lin_protocol_handler.cpp` (`note_empty_slot_`) |
| unique IDs (log only) | distinct IDs of finalized slots since boot, failed frames included | event task, under mutex | `:126-130` |

**LIN-FLT-1** Every counter shall exist as a windowed and a lifetime value; on each loop pass the
statistics shall roll over when at least 10 s have passed since the last rollover, computing rates,
bus load and error rate over the closing window. The handler saves the completed window and clears the
active window. Each snapshot reports the completed counters and rates alongside the current lifetime
counts. Before the first rollover, window fields report zero.
*Acceptance:* immediately after rollover and during the next window, the snapshot retains the completed
`no_responses` count while `no_responses_total` continues to accumulate.
*Source:* `linbus/lin_protocol_handler.cpp:645-707`; `linbus/lin_communication.cpp:237`.

**LIN-FLT-2** A fault counted in the event task without the table mutex shall be kept as an atomic
pending delta and merged exactly once into both its windowed and lifetime counter by the next
statistics reader that holds the mutex; table-lock contention shall lose no count.
*Acceptance:* faults raised while another thread holds the mutex appear exactly once after release;
10 000 concurrent faults read back as 10 000 across repeated windows.
*Source:* `linbus/lin_protocol_handler.cpp:612-632`, `:634-643`, `:709-716`; `linbus/lin_protocol_handler.h:252-263`.

**LIN-FLT-3** In commander mode, a slot with a valid PID that closes with fewer than 2 bytes on a timeout, response deadline or
`UART_BREAK` event shall count one `no_responses`, unless this node's own
response write for that header failed (then only `send_failures`); a listener or responder shall never
count it. The commander counts every such slot it observes, including one opened by another
commander's header. In listener and responder modes, each such slot increments `truncated_slots`.
These modes can observe legitimately unanswered headers, so this counter is excluded from the error rate.
*Acceptance:* silent, one-byte and break-closed slots count one each, an idle timeout with no slot
open counts nothing, and a commander's requests equal frames + checksum errors + no responses for
host-driven headers.
*Source:* `linbus/lin_protocol_handler.cpp` (`on_id`, `note_empty_slot_`, `finalize_slot_`, `on_inter_byte_timeout`, `on_uart_break`).

**LIN-FLT-4** After each successful TX the expected echo (break marker, bytes) shall be queued in a
16-entry FIFO; each received byte shall be compared with the front and a mismatch counted as one
collision without disturbing decoding; expectations still queued at the next TX or at an inter-byte
timeout shall count one collision and be cleared. The own break may echo as a `0x00` byte or as a
`UART_BREAK` event.
*Acceptance:* a response echo with one wrong byte counts one collision and the frame still decodes;
an echo that never returns counts one collision at the next timeout.
*Source:* `linbus/lin_protocol_handler.cpp:381-420`, `:432-437`, `:441-444`, `:486-494`, `:98-105`, `:281-286`.

**LIN-FLT-5** Each loop pass in which `send_failures_total` changed shall log `LIN UART transmission
failed`. The component warning uses send failures and lock timeouts from the last completed window.
An unavailable snapshot or pending lock timeout can also set a lock warning immediately.
*Acceptance:* a failed response write is logged on the next pass. After rollover the warning reflects
the completed window and clears when the next fault-free window completes, subject to other warnings.
*Source:* `linbus/linbus.cpp:183-188`, `:314`.

**LIN-FLT-6** Bus load shall be `100 × 10 × bus bytes / (baud × window seconds)` with bus bytes = 3
per PID byte observed plus the bytes of finalized slots processed under the table lock (own echoes
counted once). Error rate shall be `100 × faults / (frames_received + faults)` with faults = send
failures + PID + checksum + framing errors + collisions + no responses + RX lock drops. An empty
window reports 0 in every mode.
*Acceptance:* a header plus a 2-byte response counts 6 bus bytes in all three modes; fallback and
coalescing do not raise the error rate.
*Source:* `linbus/lin_protocol_handler.cpp:669-687`, `:121-123`, `:538`, `:631`.

**LIN-FLT-7** Every 10 s of loop time the loop shall publish lifetime totals to counter sensors
(`TOTAL_INCREASING`), the last completed window's bus load and error rate (`MEASUREMENT`), and the
self-test latch. An independent `statistics.log_interval` shall emit one INFO line beginning
`LIN stats (window|lifetime):`. Paired counters give the count in the last completed LIN-FLT-1
window and the current lifetime total. `bus_bytes`, `load`, and `err` describe the same completed window.
`ids` is lifetime-only. The paired `lock_timeouts`, `rx_overflow`, and `truncated_slots`
fields follow the prefix parsed by `verify.py`. RX drops from a timed-out `on_data` wait contribute
to the error rate.
A timed-out statistics update skips publication and logging for that pass.
*Acceptance:* sensor totals use lifetime counts at every log interval setting. The line matches
`verify.py`'s parser and fits within 480 message bytes with maximum counters and 100% rates, leaving 32 bytes in the
default ESPHome logger buffer for framing.
*Source:* `linbus/linbus.cpp:119-172`, `:215-229`; `linbus/sensor/__init__.py:35-80`; `script/hil/verify.py:62-82`.

**LIN-FLT-8** The statistics getters callable from lambdas (`get_commander_requests_sent()` and
siblings) shall return the counts from the last completed LIN-FLT-1 window.
*Acceptance:* a getter holds the completed count until the next rollover while the sensor publishes
the lifetime total.
*Source:* `linbus/linbus.h:76-87`; `linbus/linbus.cpp:348-388`.

**LIN-FLT-9** When `on_error` is configured, each loop pass shall fire every `on_error` trigger once per
fault class whose lifetime total changed since the previous pass, with the class name `checksum`,
`framing`, `pid`, `collision`, `send` or `no_response`; several faults of one class between two passes
fire once.
*Acceptance:* one new no-response fires `no_response` once; a later pass with no new fault fires
nothing.
*Source:* `linbus/linbus.cpp:190-213`.

**LIN-FLT-10** *(bench)* On the rig v2 release gate, `verify.py` shall pass the LIN budget: on the
commander (Cyan), lost = requests − frames ≤ 10 % of requests with at most 2 losses not counted as
checksum, no-response, framing or PID error; on the responder (Purple), checksum + framing + PID
faults ≤ 10 % of answers, using lifetime counter deltas between the first and last statistics
lines. Separately, the selftest `lin` gate shall require
(checksum errors + no responses) × 9 ≤ frames using lifetime totals since boot, without subtracting
a snapshot.
*Acceptance:* `verify.py --seconds 45 --min-laps 75` exits 0 (baseline 2026-12-06: 2.5 % / 3.2 % lost,
0 unaccounted, [tests/hil/HIL.md §LIN fault budget](../tests/hil/HIL.md#lin-fault-budget)).
*Source:* `script/hil/verify.py:55-115`; `tests/hil/selftest_report.yaml:25`.

## 6. Tasks, UART and resources (LIN-RES)

**LIN-RES-1** Each instance shall run one `lin_uart_evt` task at `LIN_UART_EVT_PRIORITY` (18), or
`configMAX_PRIORITIES − 2` when 18 does not fit, with a 4096-byte stack and no core affinity; the
priority relation to the sd_logger tasks and the loop is held by `static_assert`s.
*Acceptance:* the creation site uses the named constant; the header copies in linbus and sd_logger are
identical except for the namespace.
*Source:* `linbus/lin_communication.cpp:100-103`; `linbus/espcars_task_priorities.h:9-27`.

**LIN-RES-2** The decoder state, echo FIFO, header TX and response TX shall run only in the event
task; schedule, responses, frame table and statistics shall be read and written under the table
mutex (including commander self-test framing overrides), derived lengths through atomics, and fault
deltas through atomics (LIN-FLT-2).
*Acceptance:* a response update racing a header sends either the old or the new response and frames
the slot to match the one sent; a self-test stop waits for an in-flight send.
*Source:* `linbus/lin_protocol_handler.h:190-197`, `:210-226`; `linbus/lin_protocol_handler.cpp:76-80`, `:233`.

**LIN-RES-3** Each instance shall own one HP UART, installed with a 512-byte RX ring, no TX buffer
(a write returns once its bytes are in the FIFO), a 20-event queue, RX FIFO threshold 1 and RX timeout
1 symbol, and shall refuse setup without touching the UART if a driver is already installed on it.
*Acceptance:* with a pre-installed driver, `init()` returns `ESP_ERR_INVALID_STATE` before any
parameter or pin call and the existing driver stays.
*Source:* `linbus/lin_serial.cpp:17-60`.

**LIN-RES-4** The UART event task takes the table mutex without blocking in
`commander_send` and during its next-deadline lookup. It waits at most one tick in `on_id` and
`max(1, pdMS_TO_TICKS(5))` ticks in `on_data`. The 512-byte RX ring buffers arrivals during the
latter wait. A response lock timeout suppresses that response and uses gap-based RX framing for the
slot. It leaves empty-slot accounting active. Even if the lock is acquired, a response is suppressed
if the time since the worker dequeued the UART_DATA event that triggered the drain exceeds the
available response slack (four bit times per response byte, including checksum), or if bytes follow
the PID anywhere in the drained snapshot or RX ring. The same timestamp covers the entire snapshot.
The UART event does not
carry a hardware arrival timestamp. An RX lock timeout drops one finalized frame
and contributes to the error rate.

Loop and setup table waits use `pdMS_TO_TICKS(25) + 2` ticks, allowing at least 25 ms after tick
rounding and covering the break's 20 ms `uart_wait_tx_done` timeout. Setup fails before enabling TX
if a schedule entry, response or RX hint is refused. A response update that times out keeps the
previous publication. Length conflicts are logged after releasing the mutex. A frame lookup timeout
ends the dispatch pass and rearms the pending observation. Statistics update skips the pass on
timeout, and the getter returns its previous snapshot. Only the constructor's statistics reset uses
a blocking table wait. The idle responder/listener can still wait indefinitely on its UART event queue.

The mutex is held through header and response writes. Schedule additions, self-test installation and
restoration post a non-blocking marker on the UART queue after releasing the mutex, so the commander
recalculates the next idle deadline. A full queue already has work to wake the task. Response-only
updates leave schedule deadlines intact. Self-test installation tries at most three loop passes
before reporting incomplete. A self-test observation timeout skips the pass and excludes the
interval spanned by the gap from missed-window and timing calculations.

The component recomputes its warning each loop pass from the last refused response update
(cleared by the next successful update), send failures and lock timeouts in the current statistics
window, an incomplete self-test, and a self-test stop awaiting restoration.
*Acceptance:* every timed-out table operation is counted, with retained atomic deltas merged exactly
once by a statistics reader. A PID decoded after its event-relative response budget, or with trailing
RX bytes, cannot start a response. A contended self-test
stop remains pending until the full pre-test state can be restored.
*Source:* `linbus/lin_protocol_handler.h` (`LIN_LOOP_LOCK_TICKS`), `linbus/lin_protocol_handler.cpp`,
`linbus/lin_communication.cpp`, `linbus/linbus.cpp` (`setup`, `loop`, `update_response`).

**LIN-RES-5** The event task shall not allocate after start; heap shall be used at setup (the
`LINCommunication`, `LinSerial` and `LinProtocolHandler` objects, mutex, task, UART driver, staging
vectors). The loop builds one `std::vector` per changed ID with `on_frame` triggers and shares it
among all matching triggers. The first update per triggered ID also allocates an `unordered_map` node.
`linbus.update_response` reuses static data by reference. A template returns a vector on each play
and may allocate. `on_error` builds a short `std::string` per fire, within small-string storage for
the six class names ([#64](https://github.com/kipp-ing/ESPCars/issues/64)).
Static per instance: 16 schedule slots, 16 response entries, 32 frame entries, 16-entry echo FIFO,
self-test snapshots of both tables and of 64 derived lengths, 64 test framing override bytes and a
64-bit configured response ID bitmap.
*Acceptance:* a counting allocator sees no allocation from the decoder, `on_id`, `commander_send`
or repeated static `linbus.update_response` plays with log capture disabled.
*Source:* `linbus/lin_protocol_handler.h:139-141`, `:220-224`; `linbus/lin_communication.h:112-117`, `:144-150`;
`linbus/linbus.cpp:259`, `:269`, `:210`; `linbus/linbus.h:35-39`, `:186-197`.

**LIN-RES-6** `setup()` (priority `BUS`) shall disable `cs_pin`, set up TX and RX pins, install the
UART, create the protocol handler, apply schedule, responses with their RX checksum hints, explicit
hints and the self-test flag, then enable `cs_pin` and start the event task; on any failure it shall
leave CS disabled (a failed task start disables it again), release what it created and mark the
component failed with a reason.
*Acceptance:* a failed task start deletes the UART driver and the mutex and leaves `lin_comm_` null.
*Source:* `linbus/linbus.cpp:24-117`; `linbus/lin_communication.cpp:50-120`.

**LIN-RES-7** Instances shall share no runtime state: each owns its UART, task, mutex, tables and
statistics.
*Acceptance:* two instances on one chip (responder plus listener) validate, compile and run
independently.
*Source:* `linbus/__init__.py:47-53`; `linbus/lin_communication.h:101-150`.

## 7. Configuration rules (LIN-V)

**ID convention.** The code cites one rule number: `V5` (`components/linbus/__init__.py:177`), kept
as **LIN-V5**. No test cites a V number. V1–V4 are unassigned. Uncited rules are numbered from
LIN-V6 on, each *(new ID, uncited in code)*. All paths are repo-relative. All rules are enforced at
`esphome config` time (`CONFIG_SCHEMA`, action schemas or `FINAL_VALIDATE_SCHEMA`); a rejected config
produces no firmware.

| Configuration | Default | Behaviour |
|---|---|---|
| `statistics.log_interval` | `60s`, including when the block is omitted | `0` disables the periodic INFO line (LIN-FLT-7). |

*Source:* `components/linbus/__init__.py:295-305`, `:327`, `:533-537`.

**LIN-V5** — Each `rx_ids` entry shall carry `length`, `checksum` or both.
*Acceptance:* `{lin_id: 4}` alone is rejected with "needs at least one of".
*Source:* `components/linbus/__init__.py:176-196`

**LIN-V6** — The component shall validate only on ESP32 with ESP-IDF. *(new ID, uncited in code)*
*Acceptance:* ESP8266 and ESP32-Arduino are rejected.
*Source:* `components/linbus/__init__.py:310-311`

**LIN-V7** — `mode` shall be `commander` (default), `responder` or `listener`, case-insensitive;
`master` and `slave` shall be accepted for one release cycle with one deprecation warning and
generate code identical to `commander` and `responder`. *(new ID, uncited in code)*
*Acceptance:* `slave` and `responder` produce equal validated configs and equal C++; errors name only
the canonical values.
*Source:* `components/linbus/__init__.py:94-114`, `:326`

**LIN-V8** — `schedule:`, `self_test: true` and every `linbus.run_self_test` action aimed at the
instance shall require `mode: commander`; `responses:` shall be rejected with `mode: listener`.
*(new ID, uncited in code)*
*Acceptance:* each of these on the wrong mode is rejected; a `linbus.run_self_test` aimed at a
responder or listener, with either `enable` and at any nesting depth (a button's `if:`, a `script:`,
an `interval:`'s `repeat:`), is rejected in final validation with a message naming the instance and
its mode and an error path to the action; one aimed at a commander validates and does not
taint a listener beside it; `responses:` on a responder validates.
*Source:* `components/linbus/__init__.py:215-224`, `:409-424`, `:497-507`

**LIN-V9** — `schedule` and `responses` shall hold at most 16 entries and `rx_ids` at most 32, each
list with unique `lin_id`, every `lin_id` in 0–63. *(new ID, uncited in code)*
*Acceptance:* a 17th schedule entry, a duplicate `lin_id` in one list and `lin_id: 64` are rejected.
*Source:* `components/linbus/__init__.py:157-212`, `:328-342`

**LIN-V10** — A `schedule` `interval` shall be at least 1 ms. *(new ID, uncited in code)*
*Acceptance:* `interval: 0ms` is rejected with "at least 1ms"; `500us` is rejected with
"Maximum precision is milliseconds".
*Source:* `components/linbus/__init__.py:147-153`

**LIN-V11** — `length` shall be 1–8 wherever it appears and response `data` 0–8 bytes; explicit
lengths for one ID across `schedule`, `rx_ids` and `on_frame` shall agree, and a non-empty response
shall match the explicit length of its ID. *(new ID, uncited in code)*
*Acceptance:* `length: 0`, conflicting hints, and a 2-byte response against `length: 4` are rejected;
matching ones validate.
*Source:* `components/linbus/__init__.py:157-173`, `:191`, `:245-261`, `:348`

**LIN-V12** — `baud_rate` shall be 1000–20000, default 19200. *(new ID, uncited in code)*
*Acceptance:* 999 and 20001 are rejected.
*Source:* `components/linbus/__init__.py:322-324`

**LIN-V13** — `uart_port` shall be `UART_NUM_0`/`1`/`2` (default `UART_NUM_1`), and `UART_NUM_2` only
on variants with a third HP UART (ESP32, S3, P4, C61, S31). *(new ID, uncited in code)*
*Acceptance:* `UART_NUM_2` is rejected on C2/C3/C5/C6/S2/H2/H4/H21 and accepted on the five above;
codegen emits the chosen enum.
*Source:* `components/linbus/__init__.py:118-144`, `:325`, `:551`

**LIN-V14** — `uart_port` shall not be the logger's hardware UART (logger baud > 0), not a port the
stock `uart` allocator assigns (sequential, skipping the logger's), and not another linbus instance's
port; the error names the other owner. *(new ID, uncited in code)*
*Acceptance:* each clash is rejected from either instance; USB-serial-JTAG or a logger at baud 0
frees its UART.
*Source:* `components/linbus/__init__.py:427-486`

**LIN-V15** — No GPIO shall serve two linbus instances in any combination of `tx_pin`, `rx_pin` and
`cs_pin`, comparing pin identity (number plus expander) and ignoring drive options. *(new ID, uncited in code)*
*Acceptance:* the error names the other instance's role and points at this instance's key; absent
`cs_pin`s never collide.
*Source:* `components/linbus/__init__.py:371-406`, `:488-495`

**LIN-V16** — `tx_pin` and `rx_pin` shall be internal, non-inverted ESP32 GPIOs; `cs_pin` may be any
output pin, inverted or on an expander. *(new ID, uncited in code)*
*Acceptance:* an inverted or expander TX/RX pin is rejected; an inverted expander `cs_pin` validates.
*Source:* `components/linbus/__init__.py:227-242`, `:315-321`

**LIN-V17** — The sensor platform shall publish counters as `TOTAL_INCREASING` with 0 decimals and
`bus_load`/`error_rate` as `MEASUREMENT` in %; `master_requests` shall be a one-cycle alias of
`commander_requests`, and both keys together shall be rejected. *(new ID, uncited in code)*
*Acceptance:* the alias warns once and generates the same setter; both keys fail.
*Source:* `components/linbus/sensor/__init__.py:35-80`

**LIN-V18** — `linbus.update_response` shall take a templatable `lin_id` 0–63 and templatable `data`
of 0–8 bytes; `linbus.run_self_test` a templatable `enable` defaulting to `true`; the
`update_response` final validation shall reject a constant `lin_id` absent from the target's
`responses:`; templated IDs validate and are checked at runtime (LIN-TX-6), while a
`run_self_test` on a non-commander fails final validation (LIN-V8). *(new ID, uncited in code)*
*Acceptance:* both action schemas, on their own, validate against a listener instance (final
validation then rejects the `run_self_test` there, LIN-V8, and rejects an undeclared constant update
ID); configured constant and templated IDs validate; nine data bytes are rejected.
*Source:* `components/linbus/__init__.py:626-689`

**LIN-V19** — Codegen shall map an optional `checksum` to −1 (absent), 0 (`classic`) or 1
(`enhanced`) for every RX hint, and pass a `schedule` `length` as a hint with no checksum.
*(new ID, uncited in code)*
*Acceptance:* `rx_ids: [{lin_id: 16, checksum: classic}]` emits `add_rx_hint(16, 0, 0)`.
*Source:* `components/linbus/__init__.py:562-611`
*Rationale:* treating the enum object as truthy shipped classic declarations as enhanced (comment `:558-561`).

**LIN-V20** — Every checksum declared for one ID shall agree: each `rx_ids:` and `on_frame:`
`checksum`, and the checksum a `responses:` entry transmits with (its explicit `checksum`, else the
default `enhanced`); identical repeats validate. The diagnostic IDs 0x3C and 0x3D are exempt, because
their checksum is always classic on the wire. *(new ID, uncited in code)*
*Acceptance:* `rx_ids` `classic` and `on_frame` `enhanced` for ID 16 are rejected with a message
naming both declarations (`rx_ids[0] declares classic, on_frame[0] declares enhanced`), as are two
`on_frame` triggers that disagree and a response that disagrees with a hint, explicitly or by default
(`responses[0] declares enhanced by default, on_frame[0] declares classic`); repeated identical
declarations and a response whose explicit or default checksum matches its hints validate, as do
disagreeing declarations for 0x3C/0x3D.
*Source:* `components/linbus/__init__.py:264-292`, `:361`; the 0x3C/0x3D exemption `linbus/lin_protocol_handler.cpp:302-303`; the default `components/linbus/__init__.py:86`, `:169-171`, `:580-591`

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
| LIN-TX-1 | `tests/linbus/test_spec.py: test_only_two_wire_write_callers`; `tests/host/test_glue_linbus_runtime.cpp: linbus_listener_with_action_entries_never_transmits`; `tests/host/test_glue_linbus_runtime.cpp: linbus_cs_is_unchanged_across_loops_and_actions` | covered |
| LIN-TX-2 | `tests/host/test_glue_linbus_runtime.cpp: linbus_listener_with_action_entries_never_transmits` | covered |
| LIN-TX-3 | `tests/host/test_glue_linbus_self_test.cpp: linbus_pass_latches_and_keeps_transmitting_until_stopped` (one header per call with nine due slots), `linbus_stop_self_test_stops_headers_and_responses` (empty schedule sends nothing); `tests/host/test_glue_linbus_runtime.cpp: linbus_scheduler_preserves_due_slots_on_busy_and_locked_wakes`; `tests/host/test_glue_linbus_runtime.cpp: linbus_header_vectors_and_failed_attempts_consume_due_without_echo`, `linbus_schedule_preserves_phase_through_late_wakes_and_wrap` | covered |
| LIN-TX-4 | `tests/host/test_glue_linbus_runtime.cpp: linbus_header_vectors_and_failed_attempts_consume_due_without_echo` (no PID after a failed sync write; the next slot sends a whole header) | partial. **GAP (bench)**: break length on the wire (P9 `lin.break_us`, `lin.sync_us`). |
| LIN-TX-5 | `tests/host/test_glue_linbus_self_test.cpp: linbus_pass_latches_and_keeps_transmitting_until_stopped` (one write per answered ID, `0x3C`/`0x3D` included), `linbus_stop_self_test_restores_exact_user_tables`; `tests/host/test_glue_linbus_runtime.cpp: linbus_failed_response_has_no_answer_or_echo_and_warns_in_loop`, `linbus_own_failed_response_is_not_also_a_no_response`, `linbus_response_update_and_header_snapshot_share_tx_lock`; `tests/host/test_glue_linbus_runtime.cpp: linbus_responder_refuses_unconfigured_action_id_and_ignores_absent_id` | partial. **GAP (bench)**: response latency (bench re-check #141). |
| LIN-TX-6 | `tests/host/test_glue_linbus_runtime.cpp: linbus_updated_response_length_decodes_complete_echo`, `linbus_explicit_length_refuses_incompatible_response_update`, `linbus_response_clear_removes_derived_length_but_keeps_explicit_hint` (keeps classic mode, clears); `tests/host/test_glue_linbus_runtime.cpp: linbus_responder_refuses_unconfigured_action_id_and_ignores_absent_id`; `tests/host/test_glue_linbus_runtime.cpp: linbus_refused_out_of_range_and_unconfigured_ids_preserve_publications`, `linbus_oversized_update_logs_and_sets_component_warning`, `linbus_configured_response_can_clear_and_reenable_without_authorizing_test_ids` | covered |
| LIN-TX-7 | `tests/host/test_glue_linbus_self_test.cpp: linbus_full_schedule_self_test_never_passes_on_subset`, `linbus_full_responses_self_test_is_incomplete_and_restores`, `linbus_full_tables_with_all_case_ids_can_run_and_restore`, `linbus_pass_latches_and_keeps_transmitting_until_stopped`, `linbus_repeated_start_preserves_original_snapshot`, `linbus_passed_self_test_restores_tables_on_stop_and_can_rearm`; `tests/host/test_glue_linbus_runtime.cpp: linbus_noncommander_self_test_installs_nothing`, `linbus_incomplete_self_test_warns_in_component_loop`, `linbus_self_test_overrides_stale_lengths_and_restores_on_stop`, `linbus_self_test_length_install_serializes_with_header`; `tests/linbus/test_modes.py::test_run_self_test_action_requires_commander`, `::test_run_self_test_action_checks_only_its_target` | covered. Noncommander config error and runtime no-op, full-table and no-lock warnings covered. Bench re-check #141. |
| LIN-TX-8 | `tests/host/test_glue_linbus_self_test.cpp: linbus_stop_self_test_stops_headers_and_responses`, `linbus_stop_self_test_restores_exact_user_tables`, `linbus_stop_waits_for_inflight_send_then_prevents_more_tx`, `linbus_passed_self_test_restores_tables_on_stop_and_can_rearm`; `tests/host/test_glue_linbus_runtime.cpp: linbus_self_test_restores_derived_lengths_after_temporary_action` | covered. Bench re-check #141. |
| LIN-TX-9 | `tests/host/test_glue_linbus_runtime.cpp: linbus_cs_inversion_survives_setup`, `linbus_cs_first_driven_level_is_disabled`; `tests/host/test_glue_linbus_runtime.cpp: linbus_cs_is_unchanged_across_loops_and_actions` | covered |
| LIN-TX-10 | `tests/host/test_glue_linbus_runtime.cpp: linbus_late_hint_is_refused_and_initial_tables_precede_worker`, `linbus_hints_present_at_worker_start`, `linbus_uart_owner_refused_before_reconfiguration`, `linbus_mutex_failure_marks_setup_failed_without_uart`, `linbus_task_failure_unwinds_resources_and_retains_reason` | covered by `linbus_cs_enables_after_uart_claim_before_worker_and_ends_disabled_on_failure` for ordering (CS enabled at task creation) and failure levels. **GAP (bench)**: physical boot/failure waveforms, scope box remains unticked (#173). |
| LIN-RX-1 | `tests/host/test_glue_linbus_runtime.cpp: linbus_event_task_drains_before_resync_and_flushes_overflow`, `linbus_l5_data_event_drains_bytes_from_dropped_event` | covered |
| LIN-RX-2 | the `header()` helper in `tests/host/test_glue_linbus_runtime.cpp` (valid header opens a slot, used throughout); `linbus_contended_worker_faults_are_retained_exactly_once` (bad parity counts one PID error); `tests/host/test_glue_linbus_runtime.cpp: linbus_sync_noise_and_invalid_pid_cannot_answer` | covered |
| LIN-RX-3 | `tests/host/test_glue_linbus_runtime.cpp: linbus_updated_response_length_decodes_complete_echo`, `linbus_response_length_change_keeps_inflight_frame_boundary`, `linbus_response_update_and_header_snapshot_share_tx_lock`, `linbus_hints_present_at_worker_start`, `linbus_response_clear_removes_derived_length_but_keeps_explicit_hint`; `tests/host/test_glue_linbus_runtime.cpp: linbus_unknown_length_overflow_drops_tenth_and_idle_splits_slot`; `linbus_known_response_budget_expires_on_timeout`, `linbus_late_task_reads_keep_response_bytes_in_the_open_slot`, `linbus_responder_decodes_next_header_after_hinted_silent_slot`, `linbus_l13_full_unknown_slot_preserves_next_in_band_break` | covered |
| LIN-RX-4 | `tests/host/test_glue_linbus_runtime.cpp: linbus_fault_event_rate_includes_all_wire_faults_but_not_fallback_or_coalescing` (partial frame discarded); `tests/host/test_glue_linbus_runtime.cpp: linbus_framing_error_keeps_sync_but_drops_partial_and_echo` | covered |
| LIN-RX-5 | `tests/host/test_glue_linbus_runtime.cpp: linbus_self_test_preserves_initial_classic_rx_preference` (fallback counted), `linbus_listener_error_rate_uses_observed_frames` (both modes fail), `linbus_hints_present_at_worker_start` (declared mode); `tests/host/test_glue_linbus_runtime.cpp: linbus_checksum_vectors_fallback_and_rejected_frame_storage` | covered |
| LIN-RX-6 | `tests/host/test_glue_linbus_runtime.cpp: linbus_updated_response_length_decodes_complete_echo` (stored length), `linbus_bus_load_counts_foreign_header_and_own_echo_once` (own echo decoded); `tests/host/test_glue_linbus_runtime.cpp: linbus_lru_refresh_eviction_and_rediscovery_dispatch` | covered |
| LIN-RX-7 | `tests/host/test_glue_linbus_runtime.cpp: linbus_all_matching_frame_triggers_fire_once_and_coalescing_is_per_id`; `tests/host/test_glue_linbus_runtime.cpp: linbus_lru_refresh_eviction_and_rediscovery_dispatch` | covered |
| LIN-RX-8 | `tests/host/test_glue_linbus_runtime.cpp: linbus_late_hint_is_refused_and_initial_tables_precede_worker` | covered |
| LIN-FLT-1 | `tests/host/test_glue_linbus_runtime.cpp: linbus_commander_counts_every_unanswered_header_once`, `linbus_contended_fault_deltas_survive_repeated_statistics_windows`; `tests/host/test_glue_linbus_runtime.cpp: linbus_statistics_publication_and_window_getters` | covered |
| LIN-FLT-2 | `tests/host/test_glue_linbus_runtime.cpp: linbus_contended_worker_faults_are_retained_exactly_once`, `linbus_contended_fault_deltas_survive_repeated_statistics_windows` | covered |
| LIN-FLT-3 | `tests/host/test_glue_linbus_runtime.cpp: linbus_commander_counts_every_unanswered_header_once`, `linbus_listener_and_responder_never_count_no_response`, `linbus_own_failed_response_is_not_also_a_no_response`; `tests/host/test_glue_linbus_runtime.cpp: linbus_local_requests_reconcile_with_all_slot_outcomes`; `linbus_silent_commander_slot_counts_after_one_gap_with_or_without_hint` | covered |
| LIN-FLT-4 | `tests/host/test_glue_linbus_runtime.cpp: linbus_echo_mismatch_decodes_and_missing_echo_counts_once`; `tests/host/test_glue_linbus_runtime.cpp: linbus_framing_error_keeps_sync_but_drops_partial_and_echo` | covered |
| LIN-FLT-5 | `tests/host/test_glue_linbus_runtime.cpp: linbus_failed_response_has_no_answer_or_echo_and_warns_in_loop`; `tests/host/test_glue_linbus_runtime.cpp: linbus_failed_header_warning_logs_only_on_total_change` | covered |
| LIN-FLT-6 | `tests/host/test_glue_linbus_runtime.cpp: linbus_bus_load_counts_foreign_header_and_own_echo_once`, `linbus_listener_error_rate_uses_observed_frames`, `linbus_fault_event_rate_includes_all_wire_faults_but_not_fallback_or_coalescing`, `linbus_commander_counts_every_unanswered_header_once`; `tests/host/test_glue_linbus_runtime.cpp: linbus_statistics_publication_and_window_getters` | covered |
| LIN-FLT-7 | `tests/host/test_glue_linbus_runtime.cpp: linbus_statistics_publication_and_window_getters`, `linbus_statistics_log_format_fits_budget_at_max_counters`, `linbus_statistics_log_interval_is_independent_of_publication`; `tests/linbus/test_spec.py: test_production_statistics_log_matches_verify_parser` | covered |
| LIN-FLT-8 | `tests/host/test_glue_linbus_runtime.cpp: linbus_statistics_publication_and_window_getters` | covered |
| LIN-FLT-9 | `tests/host/test_glue_linbus_runtime.cpp: linbus_no_response_fires_on_error_once_per_new_count`; `tests/host/test_glue_linbus_runtime.cpp: linbus_all_error_classes_fire_once_per_pass_for_every_trigger` | covered |
| LIN-FLT-10 | `tests/hil/test_rig_v2.py::test_verify_lin_budget_and_accounting`, `::test_verify_purple_lin_budget` (gate logic) | partial: gate logic host-tested. **GAP (bench)**: the level itself is the `verify.py` run (last ALL GREEN 2026-12-06); the selftest `lin` formula has no host test. |
| LIN-RES-1 | `tests/host/test_task_priorities.cpp: linbus_task_priorities_match_pre_a2_literals`; `tests/ci_custom/test_task_priorities.py::test_task_creation_sites_use_named_priorities`, `::test_priority_header_copies_identical`; the `static_assert`s compile in every linbus fixture; `tests/host/test_glue_linbus_runtime.cpp: linbus_task_and_uart_parameters_are_observed_at_setup` | covered |
| LIN-RES-2 | `tests/host/test_glue_linbus_runtime.cpp: linbus_response_update_and_header_snapshot_share_tx_lock`, `linbus_response_length_change_keeps_inflight_frame_boundary`, `linbus_self_test_length_install_serializes_with_header`; `tests/host/test_glue_linbus_self_test.cpp: linbus_stop_waits_for_inflight_send_then_prevents_more_tx` | covered |
| LIN-RES-3 | `tests/host/test_glue_linbus_runtime.cpp: linbus_uart_owner_refused_before_reconfiguration`; `tests/host/test_glue_linbus_runtime.cpp: linbus_task_and_uart_parameters_are_observed_at_setup` | covered |
| LIN-RES-4 | `tests/host/test_glue_linbus_self_test.cpp: linbus_stop_waits_for_inflight_send_then_prevents_more_tx` (stop returns pending while the event task holds the mutex); `tests/host/test_glue_linbus_runtime.cpp: linbus_runtime_mutex_wait_contract`; `tests/linbus/test_spec.py: test_unbounded_wait_inventory`; `linbus_event_wait_follows_role_frame_and_earliest_slot`, `linbus_loop_schedule_change_wakes_blocked_commander` | covered |
| LIN-RES-5 | `tests/host/test_glue_linbus_runtime.cpp: linbus_worker_paths_allocate_zero_and_frame_dispatch_allocates`, `linbus_update_response_reuses_static_data_and_evaluates_templates_each_play` | covered |
| LIN-RES-6 | `tests/host/test_glue_linbus_runtime.cpp: linbus_task_failure_unwinds_resources_and_retains_reason`, `linbus_mutex_failure_marks_setup_failed_without_uart`, `linbus_late_hint_is_refused_and_initial_tables_precede_worker`, `linbus_self_test_preserves_initial_classic_rx_preference` (response checksum becomes the RX hint); `tests/host/test_glue_linbus_runtime.cpp: linbus_setup_failures_explain_reason_and_create_no_worker` | covered; `linbus_cs_enables_after_uart_claim_before_worker_and_ends_disabled_on_failure` checks CS on all setup failures. Scope measurement pending (#173) |
| LIN-RES-7 | `tests/linbus/test_multi_instance.py::test_component_is_multi_conf`, `::test_two_segments_accepted`; compiles `tests/components/linbus/test-dual.esp32-idf.yaml`, config-validates `validate-dual.esp32-idf.yaml` | partial. **GAP (bench)**: two instances on one chip running at once (bench re-check #141, P9-05 dual listener). |
| LIN-V5 | `tests/linbus/test_spec.py: test_rx_id_requires_information` | covered |
| LIN-V6 | `tests/test_platform_limits.py::test_platform_rejected` | covered |
| LIN-V7 | `tests/linbus/test_modes.py::test_deprecated_modes_normalize_and_warn`, `::test_canonical_modes_accept_case_without_warning`, `::test_default_remains_commander`, `::test_invalid_mode_errors_use_canonical_terms`, `::test_deprecated_mode_generates_identical_code` | covered |
| LIN-V8 | `tests/linbus/test_modes.py::test_active_options_require_commander`, `::test_listener_still_rejects_responses`, `::test_run_self_test_action_requires_commander`, `::test_run_self_test_action_checks_only_its_target`; `tests/linbus/test_multi_instance.py::test_mode_validation_still_applies_per_instance`; `tests/linbus/test_spec.py: test_active_config_positive_modes` | covered |
| LIN-V9 | `tests/linbus/test_spec.py: test_table_limits_duplicates_and_id_range` | covered |
| LIN-V10 | `tests/linbus/test_spec.py: test_schedule_interval_floor` | covered |
| LIN-V11 | `tests/linbus/test_review_b2.py::test_response_conflicting_explicit_length_rejected`, `::test_matching_explicit_lengths_and_responses_stay_valid`, `::test_conflicting_length_hints_rejected`; `tests/linbus/test_spec.py: test_length_bounds`; `tests/linbus/test_spec.py: test_response_data_bound` | covered |
| LIN-V12 | `tests/linbus/test_spec.py: test_baud_bounds_and_default` | covered |
| LIN-V13 | `tests/linbus/test_uart_ports.py::test_uart_port_matches_available_hp_uarts`, `::test_uart2_remains_valid_where_physically_available`, `::test_uart_port_codegen_emits_selected_enum` | covered |
| LIN-V14 | `tests/linbus/test_review_b2.py::test_logger_uart_clash_rejected`, `::test_unused_logger_uart_accepted`, `::test_stock_uart_allocation_clash_rejected`, `::test_stock_uart_allocator_skips_logger_in_middle`; `tests/linbus/test_multi_instance.py::test_shared_uart_port_rejected` | covered |
| LIN-V15 | `tests/linbus/test_multi_instance.py::test_shared_pin_rejected`, `::test_distinct_pins_and_uarts_survive_both_directions`, `::test_cs_pin_is_optional_and_not_compared_when_absent`; `tests/linbus/test_spec.py: test_all_pin_role_conflicts_name_owner_and_path` | covered |
| LIN-V16 | `tests/linbus/test_review_b2.py::test_inverted_uart_pin_rejected`, `::test_expander_uart_pin_rejected`, `::test_cs_inversion_and_expander_remain_valid` | covered |
| LIN-V17 | `tests/linbus/test_modes.py::test_request_sensor_alias_normalizes_and_warns`, `::test_request_sensor_alias_rejects_both_keys`, `::test_request_sensor_alias_generates_identical_code`; `tests/linbus/test_spec.py: test_sensor_metadata` | covered |
| LIN-V18 | `tests/linbus/test_spec.py: test_actions_accept_listener_and_enforce_bounds`; `tests/linbus/test_update_response.py` (constant rejection, configured/template acceptance, target and nested action paths) | covered |
| LIN-V19 | `tests/linbus/test_spec.py: test_rx_hint_codegen_tristate`; `tests/linbus/test_spec.py: test_rx_checksum_only_codegen` | covered |
| LIN-V20 | `tests/linbus/test_spec.py: test_conflicting_checksum_declarations_rejected`, `test_response_checksum_conflicting_with_a_hint_rejected`, `test_identical_checksum_declarations_and_other_ids_stay_valid`, `test_response_checksum_codegen_defaults_to_enhanced` | covered |

## 9. Divergences and open questions

Related open issues, referenced and not re-filed: [#155](https://github.com/kipp-ing/ESPCars/issues/155)
(`update_response` restriction implemented; bench-pending), [#122](https://github.com/kipp-ing/ESPCars/issues/122) (bounded waits),
[#64](https://github.com/kipp-ing/ESPCars/issues/64) (heap in the runtime path),
[#134](https://github.com/kipp-ing/ESPCars/issues/134) (open ESPHome-review rows, e.g. lin#16 the
`unordered_map`, lin#25 the 10 s work in `loop()`), [#141](https://github.com/kipp-ing/ESPCars/issues/141)
(bench re-checks).

- **D1 (#155, fixed; bench-pending).** Constant action IDs absent from the target's `responses:`
  fail final validation; templated/C++ updates are refused at runtime with `ESP_LOGE` and no slot
  taken. Configured IDs remain usable after an empty-data clear. LIN-TX-6 and LIN-V18 describe
  the restriction; the guide, ESPHome page and ARCHITECTURE row (c) agree. Bench: refused updates
  leave the wire unchanged while configured responses continue publishing (H1 #132).
- **D7 (bounded table waits, #122, bench-pending).** UART response TX skips a slot when the mutex
  wait times out or consumes the response slack. RX lock drops and loop lock timeouts are visible in
  the statistics. Length-conflict logging releases the table lock first. Bench check (H1 #132):
  exercise response updates during traffic, watch response timing and lost slots under contention,
  and stop an active self-test while TX is in progress. Verify that only pre-test traffic resumes.
- **D8 (#173, fixed; scope and bench pending).** CS is written disabled before its pad becomes an
  output and again after pin setup, and is enabled only after the UART owns TX, just before the event
  task starts; a failed task start disables it again, so every setup failure leaves CS disabled.
  Jan approved fixing without measuring first on 2026-12-08. LIN-TX-9, LIN-TX-10 and LIN-RES-6
  specify this order, covered on the host for both CS polarities and UART/task failures.
  - [ ] Scope result: dominant level/pulse and duration on normal boot and forced init failure.
  - [ ] `verify.py` exit 0 (orchestrator / H1 #132).
- **D11 (#174, fixed; bench-pending).** Self-test uses each case's payload length for framing,
  overriding stale shorter explicit or derived lengths until stop. User explicit hints remain
  unchanged; derived lengths are snapshotted/restored. The inverted host reproduction passes two
  complete decoded laps for all original variants and verifies restored framing on stop;
  a real-thread test covers header serialization. LIN-TX-7/8 and the guide now require this behavior.
  Bench: self-test PASS with a short pre-existing length and restored user traffic after stop;
  `verify.py` exit 0 is still owed (H1 #132).

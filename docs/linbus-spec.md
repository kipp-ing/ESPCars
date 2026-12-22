# `linbus` — specification v1

## 1. Scope and form

- **Scope:** `components/linbus/` with its `sensor` and `binary_sensor` platforms: transmit (§3),
  receive (§4), faults and statistics (§5), tasks and resources (§6), configuration (§7). The bench
  gates appear only where they judge LIN (LIN-FLT-10). Usage, YAML and the safety model are in the
  [user guide](linbus-user-guide.md).
- **Change process:** changes go through a PR and a review round
  ([PLAN §The loop](PLAN-robustness.md#the-loop-per-work-package)). A change to required behavior needs
  Jan's approval at spec time. A PR that changes cited code or tests updates the *Source* and the §8 row.
- **Form:** each requirement is `**LIN-<AREA>-<n>**` with normative *shall* sentences, then *Acceptance*
  (observable criteria, where the rule does not already state them) and *Source* (file and symbol).
  IDs are cited in code, tests and issues and are never reused. *Source* files are relative to
  `components/linbus/`, with these short forms:

| Short | File |
|---|---|
| `handler` | `lin_protocol_handler.cpp` / `.h` (`LinProtocolHandler`) |
| `comm` | `lin_communication.cpp` / `.h` (`LINCommunication`) |
| `serial` | `lin_serial.cpp` (`LinSerial`) |
| `cpp`, `h` | `linbus.cpp`, `linbus.h` (`LinBusComponent`, triggers, actions) |
| `py` | `__init__.py` |

## 2. Terms and contexts

| Term | Meaning |
|---|---|
| commander | `mode: commander` (default): sends headers on its schedule and may answer headers |
| responder | `mode: responder`: answers headers for IDs it has a response entry for |
| listener | `mode: listener`: decodes the bus, never transmits |
| header | break, sync byte `0x55`, PID |
| break (sent) | one `0x00` byte at half the configured baud: 18 nominal bit times dominant, 2 recessive (`LinSerial::send_break`) |
| PID | 6-bit ID plus parity: bit 6 = ID0⊕ID1⊕ID2⊕ID4, bit 7 = ¬(ID1⊕ID3⊕ID4⊕ID5) (`calculate_pid_`) |
| slot | the response phase after a header with a valid PID (decoder state `READ_STATE_DATA`) until it is finalized or dropped |
| classic / enhanced checksum | inverted 8-bit sum with end-around carry over the data bytes; enhanced adds the PID. IDs `0x3C`/`0x3D` are always classic (`calculate_checksum`) |
| response entry | one of 16 slots in `responses_`: payload plus checksum byte, checksum mode; `data_length == 0` marks it free |
| explicit length | a `length:` from `schedule:`, `rx_ids:` or `on_frame:`; immutable after the event task starts |
| derived length | the payload length of this node's own response entry for an ID; changes with `linbus.update_response` |
| inter-byte wait | 3 byte times = `30 bit / baud`, rounded up to whole milliseconds, converted to ticks, at least 2 ticks. It applies while a slot is open or an echo is pending |
| response slack | `4 bit / baud` per response byte, checksum included: the 40 % by which LIN 2.2A lets a response exceed its nominal `10 bit / baud` per byte |
| response budget | `1.4 × 10 bit / baud` per response byte, checksum included, rounded up to microseconds, counted from the decoded PID; the deadline of a known-length slot |
| window / lifetime | snapshots report the last completed window (≥ 10 s) and the current lifetime counters |
| event task | `lin_uart_evt`, one per instance |
| table mutex | `data_mutex_`, over schedule, responses, frame table and statistics |

Priorities are in [ARCHITECTURE.md §Execution contexts](ARCHITECTURE.md#execution-contexts).

| Context | Runs |
|---|---|
| setup (loop task, before the event task exists) | pin setup, UART install, initial tables and RX hints (LIN-RES-6) |
| event task `lin_uart_evt` | byte decoding, response TX (`on_id`), header TX (`commander_send`), echo FIFO, fault deltas |
| loop | `lin_process()` (self-test install, verdict and restore; statistics), publication, `on_frame`/`on_error` dispatch, both actions |

Row letters (a)–(d) refer to [ARCHITECTURE.md §TX gate matrix, LIN](ARCHITECTURE.md#lin).

## 3. Transmit (LIN-TX)

What a configuration can put on the wire. There is no enable switch: a commander with a schedule
transmits from boot.

| Source | On the wire | Modes | Changes at runtime | Row | Requirements |
|---|---|---|---|---|---|
| `schedule:` | a header per entry, on its interval | commander | no action edits the schedule; the self-test overlays it | (a) | LIN-TX-3, -4 |
| `responses:` | the stored answer when a matching header is seen, **whoever sent the header** | commander, responder | payload by `linbus.update_response`; silenced by empty data | (b) | LIN-TX-5 |
| `linbus.update_response` | nothing itself; changes, clears or re-enables what (b) sends, only for IDs declared under `responses:` | commander, responder | per action | (c) | LIN-TX-6 |
| self-test (`self_test: true`, `linbus.run_self_test`) | headers and answers for nine fixed IDs, including diagnostic `0x3C`/`0x3D`, beside the user's other traffic | commander | start and stop by action | (d) | LIN-TX-7, -8 |
| listener | nothing | — | — | — | LIN-TX-2 |

**LIN-TX-1** The component shall put bytes on the LIN wire from exactly two places, both in the
event task: the header in `commander_send` (break, sync, PID) and the response write in `on_id`.
*Acceptance:* `send_break` and `write_bytes` have no other caller in `components/linbus/`; no loop,
setup or action path writes to the UART.
*Source:* `handler`: `commander_send`, `on_id`; `comm`: `uart_event_task_trampoline`.
*Rationale:* two choke points make the mode, idle, lateness and table-lock gates complete.

**LIN-TX-2** An instance in `mode: listener` shall transmit nothing, even when its response table
holds entries supplied through C++.
*Acceptance:* a listener with a stored response entry, fed a matching header, run through
`commander_send` and `loop()`, writes zero bytes and sends no break.
*Source:* `handler`: `on_id`, `commander_send`; `comm`: `uart_event_task_trampoline`.
*Rationale:* the listener is the safe start on an unknown bus.

**LIN-TX-3** A commander shall send at most one header per handled UART event or event-wait timeout,
and only when all of these hold:
- the schedule entry was never attempted or its deadline has arrived (an entry with interval 0 is free);
- the decoder is outside a slot and no echo is pending;
- at least 3 bit times have passed since the decoder last handled a byte or break event, and UART TX is done;
- the table mutex is free at once;
- no self-test stop is pending.

Entries shall be scanned round-robin from the one after the last attempt. A busy bus, a held mutex or a
pending stop shall leave the entry due. Every attempt, successful or failed, shall consume the entry: the
first attempt sets its timestamp to the attempt time; a later one advances it by the interval when it is
late by less than half the interval (rounded down to whole milliseconds), else sets it to the attempt
time. A schedule-change marker (LIN-RES-4) shall not itself give a TX opportunity.
*Acceptance:* with nine due entries one call sends one header; for a 50 ms interval an attempt 24 ms
late keeps phase and leaves 26 ms until the next deadline, one 25 ms late or more leaves 50 ms.
*Source:* `handler`: `commander_send`, `frame_pending`, `is_bus_idle`; `comm`: `uart_event_task_trampoline`.
*Rationale:* round-robin keeps an always-due entry from starving the others; the half-interval limit
prevents a burst of catch-up headers.

**LIN-TX-4** A header shall be a break, then `0x55`, then the PID, each step only if the one before it
succeeded. The break shall switch to half baud, write one `0x00`, wait at most 20 ms for TX done, and
restore the configured baud even if the write or the wait failed. A failed header shall count one send
failure and register no echo expectation. While the configured baud is not restored, every sync, PID and
response write shall be refused, until a later break attempt restores it.
*Acceptance:* the PID of `0x00` is `0x80`, of `0x3C` is `0x3C`, of `0x3D` is `0x7D`; a failed sync write
is followed by no PID byte and the next due entry sends a whole header; if half baud cannot be set
nothing is written; on the wire the dominant break lasts 18 nominal bit times.
*Source:* `serial`: `send_break`, `write_bytes`; `handler`: `commander_send`.
*Rationale:* a PID without sync, or bytes at half baud, would be malformed traffic for every node.

**LIN-TX-5** In commander and responder mode, on every header with a valid PID, the event task shall
latch the slot's frame length and, if a response entry for that ID exists, write its payload plus
checksum in one write, both under one hold of the table mutex. It shall write **nothing** when any of
these holds:

| Gate | Counted as |
|---|---|
| the table mutex is not free within one tick | `lock_timeouts`, if the ID has a derived length |
| a byte follows the PID: later in the drained snapshot, or still in the RX ring (an unreadable ring level counts as a byte) | `lock_timeouts` |
| the PID was drained on a break, framing or parity event | `lock_timeouts` |
| more than the response slack has passed since the event task dequeued the `UART_DATA` event of this drain | `lock_timeouts` |
| a self-test stop is pending | not counted |
| the configured baud is not restored (LIN-TX-4), or the write fails | `send_failures` |

One timestamp shall cover a whole drained snapshot. A successful write shall count one answer and queue
its echo expectation; a failed or suppressed one shall do neither.
*Acceptance:* each answered ID costs exactly one `write_bytes`; an ID without an entry writes nothing;
a header from another node for an entry's ID is answered too; a PID decoded after its slack, or with
trailing bytes in the same chunk, the next chunk or the ring, starts no response.
*Source:* `handler`: `on_id`, `receive_decode`; `comm`: `uart_event_task_trampoline` (`drain_rx`).
*Rationale:* a late response collides with the next header. The UART event carries no arrival time, so
the elapsed-time gate cannot see bytes that aged in the ring before the dequeue; only the
no-later-byte gate catches those. Neither replaces the other.

**LIN-TX-6** `linbus.update_response` shall act only on IDs declared under this instance's `responses:`:

| Case | Result |
|---|---|
| ID above `0x3F` or not declared | refused, `ESP_LOGE` |
| more than 8 bytes, length different from an explicit length, no free slot, or table mutex busy | refused, `ESP_LOGW` |
| 1–8 bytes, entry exists | payload replaced, checksum mode kept |
| 1–8 bytes, entry cleared or declared with empty data | entry enabled with the **enhanced** checksum |
| empty data | entry and derived length cleared; the ID stays declared |

A refusal shall change no table and no length and set the component warning (LIN-FLT-5). Each accepted
change shall be made under the table mutex. A self-test shall not make its IDs declared. Constant
undeclared IDs fail validation (LIN-V18).
*Acceptance:* an undeclared action ID takes no slot and answers no header, also during a self-test.
*Source:* `cpp`: `LinBusComponent::update_response`, `configured_response_ids_`; `comm`: `set_response_data`.
*Rationale:* actions cannot widen the configured TX ID set.

**LIN-TX-7** The self-test shall run in commander mode only: configuration rejects it elsewhere
(LIN-V8), and at runtime it does nothing there. The loop shall install all nine cases at once under the
table mutex, each as a schedule entry and a response entry, overriding user entries for those IDs and
leaving the others running:

| ID | `0x00` | `0x01` | `0x15` | `0x1F` | `0x3B` | `0x3C` | `0x3D` | `0x3E` | `0x3F` |
|---|---|---|---|---|---|---|---|---|---|
| interval, ms | 120 | 150 | 180 | 200 | 220 | 250 | 280 | 300 | 330 |
| payload bytes | 3 | 2 | 4 | 8 | 3 | 2 | 2 | 6 | 1 |

- Payload byte k is `0xA0 + id + k`; the checksum is enhanced, classic on `0x3C`/`0x3D`.
- If a table lacks room, or the mutex is not obtained in three loop passes, nothing shall be installed,
  the run ends as incomplete with a component warning, and `self_test_pass` stays false.
- Each test ID shall be framed with its test length, overriding derived and explicit lengths without
  changing the explicit ones.
- PASS shall latch once every case was received at least twice and more than 5 s have passed since
  installation, evaluated at most every 2 s. **Test traffic continues after PASS until it is stopped.**
- All gates of LIN-TX-3 to LIN-TX-5 apply to test traffic.

*Acceptance:* with either table short of room, both are byte-identical before and after and no test
header or answer is sent; two decoded laps pass even with stale shorter derived or explicit lengths.
*Source:* `comm`: `enable_self_test`, `self_test_tick_`, `self_test_init_if_needed_`,
`self_test_evaluate_`; `handler`: `expected_frame_bytes_`.
*Rationale:* it sends diagnostic IDs on whatever bus is attached.

**LIN-TX-8** Stopping a self-test shall first block every new header and response, user traffic
included, while a send the event task already admitted finishes. It shall then restore schedule, responses
and derived lengths byte for byte under the table mutex, remove the test lengths, discard action edits
made since the start, release the block and clear PASS. If the mutex times out, the block and a
component warning shall stay, a new start shall be refused, and every loop pass shall retry.
*Acceptance:* with the mutex held by another thread, stop returns with restoration pending and no
transmission starts before restoration, even if the mutex becomes free in between; restored user entries
transmit with their pre-test configuration.
*Source:* `comm`: `enable_self_test`, `self_test_restore_`, `lin_process`; `handler`: `on_id`, `commander_send`.
*Rationale:* stop is not a TX disable: the restored user traffic resumes.

**LIN-TX-9** The component shall send no LIN wake-up pulse and no go-to-sleep frame of its own. It shall
write `cs_pin` logically low before its pad becomes an output (skipped for a held pad, which keeps its
latch) and again after its setup, before TX/RX pin setup. It shall write it high only once the UART owns TX
and all tables are applied, immediately before the event task is created; a failed task creation shall
drive it low again. After that no loop or action changes it.
*Acceptance:* the first level written is the disabled level for both polarities.
*Source:* `cpp`: `LinBusComponent::setup`.

**LIN-TX-10** No byte shall be sent before the event task starts, and the task shall start only after the
initial schedule, responses and RX hints are applied and CS is enabled, so its first header never meets
a disabled transceiver. Any setup failure shall leave CS disabled, no task running and the component failed.
*Acceptance:* at task creation both tables hold their configured entries and CS is enabled; an
installed UART driver, a failed mutex, UART parameter, pin or driver call, or a failed task leaves
no enabled transceiver and no worker.
*Source:* `cpp`: `LinBusComponent::setup`; `comm`: `init`, `start`.

## 4. Receive and frame handling (LIN-RX)

**LIN-RX-1** The event task shall handle UART events so:

| Event | Action |
|---|---|
| task start | discard buffered input and pending events |
| `UART_DATA` | decode the ring's current content in order, including bytes whose own event was dropped |
| `UART_BREAK` | decode the ring until empty, then resync to the sync byte |
| `UART_FRAME_ERR`, `UART_PARITY_ERR` | decode the ring until empty, then LIN-RX-4 |
| `UART_FIFO_OVF`, `UART_BUFFER_FULL` | flush input, count one overflow (`rx_overflow` and `framing_errors`), then LIN-RX-4 |
| inter-byte timeout | LIN-RX-3 and LIN-FLT-4 |

*Source:* `comm`: `uart_event_task_trampoline`.
*Rationale:* an event describes the wire now, the ring holds bytes from before it; resyncing first would
misalign the decoder.

**LIN-RX-2** The decoder shall enter a header on a `0x00` byte or a `UART_BREAK` event, accept `0x55`
as sync (a further `0x00` keeps it waiting, any other byte returns to break search), and on the PID
byte either open a slot (valid parity) or count one PID error and return to break search. Every PID byte
adds 3 bytes to the bus-load count.
*Acceptance:* `00 55 <bad PID>` counts one PID error, answers nothing and opens no slot;
`00 00 55 <PID>` opens a slot.
*Source:* `handler`: `receive_decode`, `on_uart_break`.

**LIN-RX-3** The frame length shall be latched at the PID from the self-test length, else the explicit
length, else the derived length; without one, or when LIN-TX-5 did not get the mutex, it is unknown. A
slot shall be finalized when the first of these happens:
- payload plus checksum have arrived (length known);
- an inter-byte timeout finds no response byte yet, an unknown length, or the response budget used up;
- a hardware break arrives;
- a 10th byte arrives (length unknown): the first 9 are finalized and the 10th goes to break search,
  where `0x00` starts the next header.

The budget shall be checked only on an inter-byte timeout. A slot finalized with fewer than 2 bytes is
empty (LIN-FLT-3); any other goes to LIN-RX-5.
*Acceptance:* a known-length response that has started survives a gap inside the budget; after an
unanswered header and one inter-byte timeout the next header decodes normally; a length update after the
PID leaves the open slot's length and deadline intact.
*Source:* `handler`: `receive_decode`, `expected_frame_bytes_`, `finalize_slot_`, `on_inter_byte_timeout`, `on_uart_break`.
*Rationale:* task read times lag wire arrivals, so checking the budget per byte would cut frames that
arrived in time.

**LIN-RX-4** A UART framing, parity or overflow error shall drop the open slot without finalizing it and
return to break search, except while waiting for sync, where the decoder keeps waiting. It shall clear
the echo expectations without counting a collision.
*Acceptance:* an error mid-slot produces no frame and no checksum error; one right after a break event
still decodes the following `0x55`.
*Source:* `handler`: `on_frame_error`, `on_rx_overflow`, `recover_frame_error_`.

**LIN-RX-5** A frame's checksum shall be checked first in the preferred mode (declared RX mode, else the
mode of this node's response entry, else enhanced), then in the other. A match in the other mode accepts
the frame and counts one fallback; no match counts one checksum error and drops the frame. RX modes are
declared at setup by `responses:` (explicit or default checksum), `rx_ids:` and `on_frame:`, which must
agree (LIN-V20).
*Acceptance:* a classic frame on an ID declared enhanced is accepted with `checksum_fallback` +1;
a frame failing both is never stored; `0x3C`/`0x3D` are checked classic in both passes.
*Source:* `handler`: `on_data`, `calculate_checksum`; `cpp`: `LinBusComponent::setup`.

**LIN-RX-6** An accepted frame shall be stored by ID in the 32-entry frame table (data, length, update
count + 1, timestamp): an existing entry is updated, else the first free one is taken, else the least
recently updated one is evicted and the count restarts at 1. Frames this node sent itself are decoded
and stored like any other.
*Source:* `handler`: `on_data`.

**LIN-RX-7** On a loop pass after a new frame, for each distinct ID with an `on_frame` trigger, the loop
shall read the stored frame under the table mutex and, when its update count differs from the last one
seen (a drop after eviction included), fire every trigger for that ID once with `data` and `data_length`,
and add `count − last − 1` to `frames_coalesced` when the count rose by more than one. A lookup that
times out shall end the dispatch pass and be retried on the next one.
*Acceptance:* three frames between two passes fire each handler once and count 2 coalesced, once per
ID, not per handler.
*Source:* `cpp`: `LinBusComponent::dispatch_events_`; `comm`: `get_response_4id`.

**LIN-RX-8** RX hints (explicit length, declared checksum mode) shall be applied only before the event
task starts; a later call shall be refused with a warning and change nothing.
*Source:* `comm`: `configure_rx_hint`.

## 5. Faults and statistics (LIN-FLT)

| Counter (sensor key) | Counts | Counted in |
|---|---|---|
| `commander_requests` | headers whose break, sync and PID were written | event task, under mutex |
| `id_requests_answered` | response writes that succeeded | event task, under mutex |
| `send_failures` | failed header or response writes | event task, under mutex |
| `frames_received` | accepted frames (preferred or fallback checksum), own echoes included | event task, under mutex |
| `data_bytes_received` | bytes of finalized slots of ≥ 2 bytes, including checksums and frames that fail them | event task, under mutex |
| `checksum_errors`, `checksum_fallback` | LIN-RX-5 | event task, under mutex |
| `pid_errors` | PID parity failures | event task, atomic delta |
| `framing_errors` | UART framing, parity, FIFO overflow and buffer-full events | event task, atomic delta |
| `collisions` | echo mismatches and lost echoes (LIN-FLT-4) | event task, atomic delta |
| `no_responses` | empty slots seen by a commander (LIN-FLT-3) | event task, atomic delta |
| `uart_breaks` | `UART_BREAK` events; a break received as an in-band `0x00` byte is not counted | event task, atomic delta |
| `frames_coalesced` | LIN-RX-7 | loop, atomic delta |
| `lock_timeouts` (log only) | table waits that timed out, and responses suppressed as LIN-TX-5 lists | loop and event task, atomic deltas |
| `rx_overflow` (log only) | the overflow part of `framing_errors` | event task, atomic delta |
| `truncated_slots` (log only) | empty slots seen by a listener or responder (LIN-FLT-3) | event task, atomic delta |
| unique IDs (log only) | distinct IDs of finalized slots of ≥ 2 bytes since boot, failed frames included | event task, under mutex |

**LIN-FLT-1** Every counter except unique IDs shall exist as a window and a lifetime value. The first
statistics update at least 10 s after the last rollover shall close the window: it computes rates, bus
load and error rate over it, saves it as the completed window and clears the active one. A snapshot
shall report the completed window beside the current lifetime counts; before the first rollover its
window fields are zero.
*Source:* `handler`: `update_statistics`, `copy_statistics_snapshot_`; `comm`: `lin_process`.

**LIN-FLT-2** A fault counted without the table mutex shall be kept as an atomic pending delta and merged
exactly once into both its window and lifetime counter by the next statistics reader that holds the
mutex; contention shall lose no count.
*Acceptance:* 10 000 concurrent faults read back as 10 000 across repeated windows.
*Source:* `handler`: `merge_pending_statistics_`.

**LIN-FLT-3** In commander mode an empty slot shall count one `no_responses`, unless this node's own
response write for that header failed (then only `send_failures`). This includes slots opened by another
commander's header. In listener and responder mode it shall count one `truncated_slots` instead, which is
not part of the error rate, because those modes also see headers that legitimately stay unanswered.
*Acceptance:* silent, one-byte and break-closed slots count one each; a timeout with no slot open
counts nothing; a commander's requests equal frames + checksum errors + no responses for its own headers when no other fault occurs.
*Source:* `handler`: `note_empty_slot_`, `finalize_slot_`, `on_id`.

**LIN-FLT-4** After each successful TX the expected echo (break marker, bytes) shall be queued in a
16-entry FIFO. Each received byte shall be compared with the front and a mismatch counted as one
collision, without disturbing decoding. Expectations left at the next TX or at an inter-byte timeout
shall count one collision and be cleared. The own break may echo as a `0x00` byte, a `UART_BREAK` event
or both.
*Acceptance:* a response echo with one wrong byte counts one collision and the slot still decodes.
*Source:* `handler`: `echo_begin_tx_`, `echo_push_`, `echo_compare_`, `on_inter_byte_timeout`, `on_uart_break`.

**LIN-FLT-5** A loop pass that sees `send_failures_total` changed shall log `LIN UART transmission failed`
once. Each loop pass shall set the component warning to the first of these that holds, else clear it:
1. the last self-test start ended incomplete;
2. a self-test stop awaits restoration;
3. the last response update was refused;
4. send failures in the last completed window;
5. lock timeouts in the last completed window or not yet merged, or no statistics snapshot in this pass.

*Acceptance:* a failed response write is logged on the next pass; its warning appears with the
rollover that completes the window and clears when a fault-free window completes.
*Source:* `cpp`: `LinBusComponent::loop`, `dispatch_events_`.

**LIN-FLT-6** Bus load shall be `100 × 10 × bus bytes / (baud × window seconds)`, with bus bytes = 3 per
PID byte observed plus the `data_bytes_received` of the window (own echoes counted once). Error rate shall
be `100 × faults / (frames_received + faults)`, with faults = send failures + PID + checksum + framing
errors + collisions + no responses + frames dropped by an RX lock timeout (LIN-RES-4). An empty window
reports 0.
*Acceptance:* a header plus a 2-byte response counts 6 bus bytes in all three modes; fallback and
coalescing do not raise the error rate.
*Source:* `handler`: `update_statistics`, `on_data`, `receive_decode`.

**LIN-FLT-7** Every 10 s the loop shall publish lifetime totals to the counter sensors, the completed
window's bus load and error rate, and the self-test latch. Independently, every `statistics.log_interval`
(default `60s`, also without the block; `0` disables it) it shall emit one INFO line beginning
`LIN stats (window|lifetime):`, with counters as completed window`|`lifetime, `bus_bytes`, `load` and
`err` of the completed window, and `ids` lifetime only. `lock_timeouts`, `rx_overflow` and
`truncated_slots` follow the part that `verify.py` parses. A timed-out statistics update shall skip that
publication or line.
*Acceptance:* the line matches `LIN_STAT_RE` and is at most 480 bytes with maximum counters and 100 %
rates, which leaves 32 bytes of the default ESPHome logger buffer for framing.
*Source:* `cpp`: `schedule_statistics_`, `publish_statistics_`, `log_statistics_`; `py`: `STATISTICS_SCHEMA`; `script/hil/verify.py`.

**LIN-FLT-8** The statistics getters callable from lambdas (`get_commander_requests_sent()` and
siblings) shall return the values of the last completed window, not lifetime totals.
*Source:* `cpp`, `h`: `LinBusComponent::get_*`; `handler`: `get_statistics`.

**LIN-FLT-9** Each loop pass shall fire every `on_error` trigger once per fault class whose lifetime total
changed since the previous pass, with the class name `checksum`, `framing`, `pid`, `collision`, `send`
or `no_response`; several faults of one class between two passes fire once.
*Source:* `cpp`: `LinBusComponent::dispatch_events_`.

**LIN-FLT-10** *(bench)* On the rig v2 release gate, `verify.py` shall pass the LIN budget, using lifetime
deltas between the first and last statistics lines: on the commander (Cyan), lost = requests − frames
≤ 10 % of requests, with at most 2 losses not counted as checksum, no-response, framing or PID error; on
the responder (Purple), checksum + framing + PID faults ≤ 10 % of answers. Separately, the selftest `lin`
gate shall require (checksum errors + no responses) × 9 ≤ frames, on lifetime totals since boot.
*Acceptance:* `verify.py --seconds 45 --min-laps 75` exits 0
([HIL.md §LIN fault budget](../tests/hil/HIL.md#lin-fault-budget)).
*Source:* `script/hil/verify.py`: `lin_gate`, `lin_window`; `tests/hil/selftest_report.yaml`.

## 6. Tasks, UART and resources (LIN-RES)

**LIN-RES-1** Each instance shall run one `lin_uart_evt` task at `LIN_UART_EVT_PRIORITY` (18), or
`configMAX_PRIORITIES − 2` where 18 does not fit, with a 4096-byte stack and no core affinity. Its
relation to the sd_logger tasks and the loop is held by `static_assert`s, in header copies that are
identical in linbus and sd_logger except for the namespace.
*Source:* `comm`: `start`, `UART_EVENT_TASK_STACK_BYTES`; `espcars_task_priorities.h`.

**LIN-RES-2** The decoder state, echo FIFO, header TX and response TX shall run only in the event task.
Schedule, responses, self-test lengths, frame table and statistics shall be accessed under the table
mutex; derived lengths and fault deltas are atomics. The mutex shall be held through header and
response writes.
*Acceptance:* a response update racing a header sends either the old or the new response and frames the
slot to match the one sent; a self-test restore waits for an in-flight send.
*Source:* `handler`: `on_id`, `commander_send`, `response_lengths_`, `self_test_lengths_`.

**LIN-RES-3** Each instance shall own one HP UART, installed with a 512-byte RX ring, no TX buffer
(a write returns once its bytes are in the FIFO), a 20-event queue, RX FIFO threshold 1 and RX timeout
1 symbol. If a driver is already installed on it, setup shall fail with `ESP_ERR_INVALID_STATE` before any
parameter or pin call and leave that driver alone.
*Source:* `serial`: `LinSerial::init`.

**LIN-RES-4** No table wait shall be unbounded after construction, and a timed-out one shall be
counted in `lock_timeouts` unless the table says otherwise:

| Wait | Bound | On timeout |
|---|---|---|
| `commander_send`, next-deadline lookup | none, does not block | not counted; the next event wait is 1 tick |
| `on_id` | 1 tick | no response, counted as in LIN-TX-5; the slot's length is unknown |
| `on_data` | `max(1, pdMS_TO_TICKS(5))` ticks; the RX ring buffers meanwhile | the finalized frame is dropped and enters the error rate |
| loop and setup | `pdMS_TO_TICKS(25) + 2` ticks, longer than a break's 20 ms TX wait | setup fails; an update, publication or dispatch is refused, skipped or retried; a getter returns its previous snapshot |

A self-test observation that times out shall exclude the spanned interval from its missed-window and
timing figures. The event wait on the UART queue shall be:

| State | Wait |
|---|---|
| slot open or echo pending | inter-byte wait |
| responder, listener, or self-test stop pending | indefinite |
| idle commander | until the earliest schedule deadline, 1 tick to 1 s |

Schedule additions, self-test installation and restoration shall post a non-blocking marker on the UART
queue after releasing the mutex, so an idle commander recalculates its wait. A marker shall not restart
a running inter-byte wait. A full queue needs none: it already wakes the task.
*Source:* `handler`: `LIN_LOOP_LOCK_TICKS`, `event_wait_ticks`, `on_data`; `comm`: `lock_loop_data_`,
`wake_schedule_`, `uart_event_task_trampoline`, `self_test_tick_`.

**LIN-RES-5** The event task shall not allocate after start. Heap shall be used at setup (the
`LINCommunication`, `LinSerial` and `LinProtocolHandler` objects, mutex, task, UART driver, staging
vectors that are freed again) and in the loop only so: one `std::vector` per changed ID with `on_frame`
triggers, shared by all of them; the vector a `linbus.update_response` template returns. Static action
data is passed by reference, and the `on_error` class names fit the small-string storage.
Fixed per instance: 16 schedule, 16 response and 32 frame entries, the 16-entry echo FIFO, snapshots of
both TX tables and 64 derived lengths, 64 self-test lengths, a 64-bit bitmap of declared response IDs.
*Acceptance:* a counting allocator sees no allocation from the decoder, `on_id`, `commander_send` or
repeated static `linbus.update_response` plays with log capture disabled.
*Source:* `comm`, `handler`, `h`: member arrays; `cpp`: `dispatch_events_`; `h`: `UpdateResponseAction`.

**LIN-RES-6** `setup()` (priority `BUS`) shall, in this order: disable CS, set up TX and RX pins, install
the UART, create the handler, apply schedule, responses with their RX checksum modes, explicit hints and
the self-test flag, enable CS, start the event task. Any failure, a refused table entry or hint included,
shall leave CS disabled, release what was created and mark the component failed with a reason.
*Acceptance:* a failed task start deletes the UART driver and the mutex and leaves `lin_comm_` null;
actions on a failed instance only log.
*Source:* `cpp`: `LinBusComponent::setup`; `comm`: `init`, `start`, `~LINCommunication`.

**LIN-RES-7** Instances shall share no runtime state: each owns its UART, task, mutex, tables and
statistics.
*Source:* `py`: `MULTI_CONF`; `comm`: `LINCommunication`.

## 7. Configuration rules (LIN-V)

All rules are enforced at `esphome config` time (`CONFIG_SCHEMA`, action schemas or
`FINAL_VALIDATE_SCHEMA`); a rejected config produces no firmware. LIN-V1 to LIN-V4 are unassigned. *TX*
marks a rule that limits what can be transmitted. The source is `py` unless named.

**LIN-V5** Each `rx_ids` entry shall carry `length`, `checksum` or both.
*Source:* `_validate_rx_id_entry` (cites it as V5).

**LIN-V6** The component shall validate only on ESP32 with ESP-IDF.
*Source:* `CONFIG_SCHEMA`.

**LIN-V7** `mode` shall be `commander` (default), `responder` or `listener`, case-insensitive. `master` and
`slave` shall be accepted for one release cycle with a deprecation warning and generate code identical to
`commander` and `responder`; errors name only the canonical values. *TX:* the default transmits as soon as
a `schedule:` exists.
*Source:* `_validate_mode`, `_DEPRECATED_MODES`.

**LIN-V8** `schedule:`, `self_test: true` and every `linbus.run_self_test` action aimed at the instance shall
require `mode: commander`; `responses:` shall be rejected with `mode: listener`. *TX.*
*Acceptance:* the action is rejected with either `enable` and at any nesting depth (a button's `if:`, a
`script:`, an `interval:`'s `repeat:`), with a message naming the instance and its mode and an error path
to the action; one aimed at a commander does not taint a listener beside it.
*Source:* `_validate_mode_config`, `_final_validate`, `_linbus_actions`.

**LIN-V9** `schedule` and `responses` shall hold at most 16 entries and `rx_ids` at most 32, each list with
unique `lin_id`, every `lin_id` in 0–63.
*Source:* `CONFIG_SCHEMA`, `_no_duplicate_lin_ids`.

**LIN-V10** A `schedule` `interval` shall be at least 1 ms, in whole milliseconds.
*Acceptance:* `0ms` is rejected with "at least 1ms", `500us` with "Maximum precision is milliseconds".
*Source:* `_check_interval_floor`.
*Rationale:* 0 marks a free slot in the scheduler, so such an entry would silently never be sent.

**LIN-V11** `length` shall be 1–8 wherever it appears and response `data` 0–8 bytes. Explicit lengths for
one ID across `schedule`, `rx_ids` and `on_frame` shall agree, and a non-empty response shall match them.
*Source:* `_validate_lengths`, `SCHEDULE_SCHEMA`, `RESPONSE_SCHEMA`, `RX_ID_SCHEMA`.

**LIN-V12** `baud_rate` shall be 1000–20000, default 19200.
*Source:* `CONFIG_SCHEMA`.

**LIN-V13** `uart_port` shall be `UART_NUM_0`, `UART_NUM_1` (default) or `UART_NUM_2`, the last only on variants
with a third HP UART (ESP32, S3, P4, C61, S31).
*Source:* `_validate_uart_port`, `_UART2_VARIANTS`.

**LIN-V14** `uart_port` shall not be the logger's hardware UART (logger baud > 0), a port the stock `uart`
allocator assigns (sequential, skipping the logger's), or another linbus instance's port; the error names
the other owner.
*Source:* `_final_validate`.

**LIN-V15** No GPIO shall serve two linbus instances in any combination of `tx_pin`, `rx_pin` and `cs_pin`,
comparing pin identity (number plus expander) and ignoring drive options. The error names the other
instance's role and points at this instance's key.
*Source:* `_pin_identity`, `_pin_identities`, `_final_validate`.

**LIN-V16** `tx_pin` and `rx_pin` shall be internal, non-inverted ESP32 GPIOs; `cs_pin` may be any output pin,
inverted or on an expander.
*Source:* `_validate_uart_pin`, `CONFIG_SCHEMA`.

**LIN-V17** The sensor platform shall publish counters as `TOTAL_INCREASING` with 0 decimals and
`bus_load`/`error_rate` as `MEASUREMENT` in %. `master_requests` shall be a one-cycle alias of
`commander_requests` that warns and generates the same code; both keys together shall be rejected.
*Source:* `sensor/__init__.py`: `CONFIG_SCHEMA`.

**LIN-V18** `linbus.update_response` shall take a templatable `lin_id` 0–63 and templatable `data` of 0–8
bytes; `linbus.run_self_test` a templatable `enable`, default `true`. *TX:* final validation shall reject a
constant `lin_id` that is not declared under the target's `responses:`, at any nesting depth; a templated
one validates and is checked at runtime (LIN-TX-6).
*Source:* `update_response_to_code`, `run_self_test_to_code` (action schemas), `_final_validate`.

**LIN-V19** Codegen shall map an optional RX hint `checksum` to −1 (absent), 0 (`classic`) or 1 (`enhanced`),
and pass a `schedule` `length` as a hint with −1.
*Acceptance:* `rx_ids: [{lin_id: 16, checksum: classic}]` emits `add_rx_hint(16, 0, 0)`.
*Source:* `to_code`, `_checksum_mode`.
*Rationale:* the enum object is truthy for both values, so testing it directly declares classic as enhanced.

**LIN-V20** Every checksum declared for one ID shall agree: each `rx_ids:` and `on_frame:` `checksum`, and the
checksum its `responses:` entry is configured with (explicit, else `enhanced`). `0x3C` and `0x3D` are
exempt, because they are always classic on the wire. The error names both declarations and says when one
is the default.
*Acceptance:* `responses[0] declares enhanced by default, on_frame[0] declares classic` is rejected;
identical repeats validate.
*Source:* `_validate_checksums`, `RESPONSE_DEFAULT_CHECKSUM`.

## 8. Traceability

| Key | File |
|---|---|
| R | `tests/host/test_glue_linbus_runtime.cpp` |
| T | `tests/host/test_glue_linbus_self_test.cpp` |
| P | `tests/host/test_task_priorities.cpp` |
| S, M, I, B, U, A | `tests/linbus/`: `test_spec.py`, `test_modes.py`, `test_multi_instance.py`, `test_review_b2.py`, `test_uart_ports.py`, `test_update_response.py` |

A key applies to every name after it. Every row is **covered** (the tests assert the rule and its
acceptance criterion) unless it names a **GAP**. The compile fixtures in `tests/components/linbus/` prove that
code generates and compiles, nothing more. Bench-pending checks are in
[#132](https://github.com/kipp-ing/ESPCars/issues/132).

| ID | Tests |
|---|---|
| LIN-TX-1 | S: `test_only_two_wire_write_callers`; R: `linbus_cs_is_unchanged_across_loops_and_actions` |
| LIN-TX-2 | R: `linbus_listener_with_action_entries_never_transmits` |
| LIN-TX-3 | R: `linbus_scheduler_preserves_due_slots_on_busy_and_locked_wakes`, `linbus_header_vectors_and_failed_attempts_consume_due_without_echo`, `linbus_schedule_preserves_phase_through_late_wakes_and_wrap`, `linbus_loop_schedule_change_wakes_blocked_commander`; T: `linbus_pass_latches_and_keeps_transmitting_until_stopped`, `linbus_stop_self_test_stops_headers_and_responses` |
| LIN-TX-4 | R: `linbus_header_vectors_and_failed_attempts_consume_due_without_echo`, `linbus_break_baud_refusal_then_hardware_echo_and_collision`, `linbus_baud_restore_failure_aborts_header_and_blocks_wrong_baud_responses`. **GAP (bench)**: break length on the wire. |
| LIN-TX-5 | R: `linbus_uart_data_uses_event_time_and_refuses_a_pid_with_trailing_bytes`, `linbus_lock_acquired_after_response_slack_still_writes_nothing`, `linbus_contended_pid_without_publication_does_not_count_as_response_skip`, `linbus_failed_response_has_no_answer_or_echo_and_warns_in_loop`, `linbus_response_update_and_header_snapshot_share_tx_lock`, `linbus_responder_refuses_unconfigured_action_id_and_ignores_absent_id`; T: `linbus_pass_latches_and_keeps_transmitting_until_stopped`. **GAP (bench)**: response latency. |
| LIN-TX-6 | R: `linbus_updated_response_length_decodes_complete_echo`, `linbus_explicit_length_refuses_incompatible_response_update`, `linbus_response_clear_removes_derived_length_but_keeps_explicit_hint`, `linbus_responder_refuses_unconfigured_action_id_and_ignores_absent_id`, `linbus_refused_out_of_range_and_unconfigured_ids_preserve_publications`, `linbus_oversized_update_logs_and_sets_component_warning`, `linbus_configured_response_can_clear_and_reenable_without_authorizing_test_ids`, `linbus_full_tables_reject_without_eviction_and_reuse_holes` |
| LIN-TX-7 | T: `linbus_full_schedule_self_test_never_passes_on_subset`, `linbus_full_responses_self_test_is_incomplete_and_restores`, `linbus_full_tables_with_all_case_ids_can_run_and_restore`, `linbus_pass_latches_and_keeps_transmitting_until_stopped`, `linbus_repeated_start_preserves_original_snapshot`, `linbus_passed_self_test_restores_tables_on_stop_and_can_rearm`; R: `linbus_noncommander_self_test_installs_nothing`, `linbus_incomplete_self_test_warns_in_component_loop`, `linbus_self_test_overrides_stale_lengths_and_restores_on_stop`, `linbus_self_test_length_install_serializes_with_header` |
| LIN-TX-8 | T: `linbus_stop_self_test_stops_headers_and_responses`, `linbus_stop_self_test_restores_exact_user_tables`, `linbus_stop_waits_for_inflight_send_then_prevents_more_tx`, `linbus_passed_self_test_restores_tables_on_stop_and_can_rearm`; R: `linbus_stop_retries_and_pauses_tx_until_exact_restore`, `linbus_self_test_restores_derived_lengths_after_temporary_action` |
| LIN-TX-9 | R: `linbus_cs_inversion_survives_setup`, `linbus_cs_first_driven_level_is_disabled`, `linbus_cs_is_unchanged_across_loops_and_actions`, `linbus_cs_enables_after_uart_claim_before_worker_and_ends_disabled_on_failure` |
| LIN-TX-10 | R: `linbus_late_hint_is_refused_and_initial_tables_precede_worker`, `linbus_hints_present_at_worker_start`, `linbus_uart_owner_refused_before_reconfiguration`, `linbus_mutex_failure_marks_setup_failed_without_uart`, `linbus_task_failure_unwinds_resources_and_retains_reason`, `linbus_cs_enables_after_uart_claim_before_worker_and_ends_disabled_on_failure` |
| LIN-RX-1 | R: `linbus_event_task_drains_before_resync_and_flushes_overflow`, `linbus_l5_data_event_drains_bytes_from_dropped_event`, `linbus_short_uart_read_does_not_spin_or_block_commander` |
| LIN-RX-2 | R: `linbus_sync_noise_and_invalid_pid_cannot_answer`, `linbus_contended_worker_faults_are_retained_exactly_once` |
| LIN-RX-3 | R: `linbus_response_length_change_keeps_inflight_frame_boundary`, `linbus_hints_present_at_worker_start`, `linbus_response_clear_removes_derived_length_but_keeps_explicit_hint`, `linbus_unknown_length_overflow_drops_tenth_and_idle_splits_slot`, `linbus_known_response_budget_expires_on_timeout`, `linbus_late_task_reads_keep_response_bytes_in_the_open_slot`, `linbus_responder_decodes_next_header_after_hinted_silent_slot`, `linbus_l13_full_unknown_slot_preserves_next_in_band_break` |
| LIN-RX-4 | R: `linbus_framing_error_keeps_sync_but_drops_partial_and_echo`, `linbus_fault_event_rate_includes_all_wire_faults_but_not_fallback_or_coalescing` |
| LIN-RX-5 | R: `linbus_checksum_vectors_fallback_and_rejected_frame_storage`, `linbus_self_test_preserves_initial_classic_rx_preference`, `linbus_listener_error_rate_uses_observed_frames`, `linbus_hints_present_at_worker_start` |
| LIN-RX-6 | R: `linbus_lru_refresh_eviction_and_rediscovery_dispatch`, `linbus_updated_response_length_decodes_complete_echo`, `linbus_bus_load_counts_foreign_header_and_own_echo_once` |
| LIN-RX-7 | R: `linbus_all_matching_frame_triggers_fire_once_and_coalescing_is_per_id`, `linbus_lru_refresh_eviction_and_rediscovery_dispatch`, `linbus_worker_requests_another_pass_during_dispatch`, `linbus_observer_retries_timed_out_read_without_fresh_traffic` |
| LIN-RX-8 | R: `linbus_late_hint_is_refused_and_initial_tables_precede_worker` |
| LIN-FLT-1 | R: `linbus_statistics_publication_and_window_getters`, `linbus_statistics_log_keeps_completed_window_after_loop_rollover`, `linbus_contended_fault_deltas_survive_repeated_statistics_windows` |
| LIN-FLT-2 | R: `linbus_contended_worker_faults_are_retained_exactly_once`, `linbus_contended_fault_deltas_survive_repeated_statistics_windows`, `linbus_missing_protocol_lock_preserves_pending_faults` |
| LIN-FLT-3 | R: `linbus_commander_counts_every_unanswered_header_once`, `linbus_listener_and_responder_never_count_no_response`, `linbus_own_failed_response_is_not_also_a_no_response`, `linbus_local_requests_reconcile_with_all_slot_outcomes`, `linbus_silent_commander_slot_counts_after_one_gap_with_or_without_hint` |
| LIN-FLT-4 | R: `linbus_echo_mismatch_decodes_and_missing_echo_counts_once`, `linbus_break_baud_refusal_then_hardware_echo_and_collision`, `linbus_idle_guard_and_echo_fifo_recover` |
| LIN-FLT-5 | R: `linbus_failed_header_warning_logs_only_on_total_change`, `linbus_failed_response_has_no_answer_or_echo_and_warns_in_loop`, `linbus_response_warning_tracks_last_result_and_lock_window`, `linbus_incomplete_self_test_warns_in_component_loop` |
| LIN-FLT-6 | R: `linbus_bus_load_counts_foreign_header_and_own_echo_once`, `linbus_listener_error_rate_uses_observed_frames`, `linbus_fault_event_rate_includes_all_wire_faults_but_not_fallback_or_coalescing`, `linbus_each_bounded_table_wait_counts_and_rx_drop_affects_error_rate` |
| LIN-FLT-7 | R: `linbus_statistics_publication_and_window_getters`, `linbus_statistics_log_format_fits_budget_at_max_counters`, `linbus_statistics_log_interval_is_independent_of_publication`; S: `test_production_statistics_log_matches_verify_parser`, `test_statistics_log_defaults_to_60s`, `test_statistics_log_disabled_accepted` |
| LIN-FLT-8 | R: `linbus_statistics_publication_and_window_getters` |
| LIN-FLT-9 | R: `linbus_no_response_fires_on_error_once_per_new_count`, `linbus_all_error_classes_fire_once_per_pass_for_every_trigger` |
| LIN-FLT-10 | `tests/hil/test_rig_v2.py`: `test_verify_lin_budget_and_accounting`, `test_verify_purple_lin_budget`; the level itself is the `verify.py` run. **GAP (host)**: the selftest `lin` formula. |
| LIN-RES-1 | P: `linbus_task_priorities_match_scheduling_contract`; `tests/ci_custom/test_task_priorities.py`: `test_task_creation_sites_use_named_priorities`, `test_priority_header_copies_identical`; R: `linbus_task_and_uart_parameters_are_observed_at_setup` |
| LIN-RES-2 | R: `linbus_response_update_and_header_snapshot_share_tx_lock`, `linbus_response_length_change_keeps_inflight_frame_boundary`, `linbus_self_test_length_install_serializes_with_header`; T: `linbus_stop_waits_for_inflight_send_then_prevents_more_tx` |
| LIN-RES-3 | R: `linbus_uart_owner_refused_before_reconfiguration`, `linbus_task_and_uart_parameters_are_observed_at_setup` |
| LIN-RES-4 | R: `linbus_runtime_mutex_wait_contract`, `linbus_each_bounded_table_wait_counts_and_rx_drop_affects_error_rate`, `linbus_event_wait_follows_role_frame_and_earliest_slot`, `linbus_loop_schedule_change_wakes_blocked_commander`, `linbus_self_test_observation_gap_does_not_count_as_missed_windows`; S: `test_unbounded_wait_inventory` |
| LIN-RES-5 | R: `linbus_worker_paths_allocate_zero_and_frame_dispatch_allocates`, `linbus_update_response_reuses_static_data_and_evaluates_templates_each_play` |
| LIN-RES-6 | R: `linbus_setup_failures_explain_reason_and_create_no_worker`, `linbus_setup_table_failures_mark_failed_before_uart_task`, `linbus_task_failure_unwinds_resources_and_retains_reason`, `linbus_cs_enables_after_uart_claim_before_worker_and_ends_disabled_on_failure`, `linbus_failed_setup_actions_remain_inert` |
| LIN-RES-7 | I: `test_component_is_multi_conf`, `test_two_segments_accepted`. **GAP (bench)**: two instances running at once. |
| LIN-V5 | S: `test_rx_id_requires_information` |
| LIN-V6 | `tests/test_platform_limits.py`: `test_platform_rejected` |
| LIN-V7 | M: `test_deprecated_modes_normalize_and_warn`, `test_canonical_modes_accept_case_without_warning`, `test_default_remains_commander`, `test_invalid_mode_errors_use_canonical_terms`, `test_deprecated_mode_generates_identical_code` |
| LIN-V8 | M: `test_active_options_require_commander`, `test_listener_still_rejects_responses`, `test_run_self_test_action_requires_commander`, `test_run_self_test_action_checks_only_its_target`; I: `test_mode_validation_still_applies_per_instance`; S: `test_active_config_positive_modes` |
| LIN-V9 | S: `test_table_limits_duplicates_and_id_range` |
| LIN-V10 | S: `test_schedule_interval_floor` |
| LIN-V11 | B: `test_response_conflicting_explicit_length_rejected`, `test_matching_explicit_lengths_and_responses_stay_valid`, `test_conflicting_length_hints_rejected`; S: `test_length_bounds`, `test_response_data_bound` |
| LIN-V12 | S: `test_baud_bounds_and_default` |
| LIN-V13 | U: `test_uart_port_matches_available_hp_uarts`, `test_uart2_remains_valid_where_physically_available`, `test_uart_port_codegen_emits_selected_enum` |
| LIN-V14 | B: `test_logger_uart_clash_rejected`, `test_unused_logger_uart_accepted`, `test_stock_uart_allocation_clash_rejected`, `test_stock_uart_allocator_skips_logger_in_middle`; I: `test_shared_uart_port_rejected` |
| LIN-V15 | I: `test_shared_pin_rejected`, `test_distinct_pins_and_uarts_survive_both_directions`, `test_cs_pin_is_optional_and_not_compared_when_absent`; S: `test_all_pin_role_conflicts_name_owner_and_path` |
| LIN-V16 | B: `test_inverted_uart_pin_rejected`, `test_expander_uart_pin_rejected`, `test_cs_inversion_and_expander_remain_valid` |
| LIN-V17 | M: `test_request_sensor_alias_normalizes_and_warns`, `test_request_sensor_alias_rejects_both_keys`, `test_request_sensor_alias_generates_identical_code`; S: `test_sensor_metadata` |
| LIN-V18 | S: `test_actions_accept_listener_and_enforce_bounds`; A: `test_constant_unconfigured_id_is_config_error`, `test_configured_constant_and_templated_ids_validate_only_for_target`, `test_actions_without_explicit_id` |
| LIN-V19 | S: `test_rx_hint_codegen_tristate`, `test_rx_checksum_only_codegen` |
| LIN-V20 | S: `test_conflicting_checksum_declarations_rejected`, `test_response_checksum_conflicting_with_a_hint_rejected`, `test_identical_checksum_declarations_and_other_ids_stay_valid`, `test_response_checksum_codegen_defaults_to_enhanced` |

## 9. Known limits

- **No `cs_pin`, no boot isolation.** The CS order (LIN-TX-9) protects the bus only when `cs_pin` is wired.
  `setup()` makes `tx_pin` a plain GPIO output, without writing a level, before the UART claims it; without
  `cs_pin` the transceiver follows that level ([#321](https://github.com/kipp-ing/ESPCars/issues/321)).
- **A cleared classic response comes back enhanced** (LIN-TX-6), also when `responses:` declares it with
  empty data and `checksum: classic` ([#321](https://github.com/kipp-ing/ESPCars/issues/321)).
- **An ID evicted and seen again with the same update count does not fire** `on_frame` until its next frame
  (LIN-RX-7).

D numbers in tests and issues refer to closed divergences.

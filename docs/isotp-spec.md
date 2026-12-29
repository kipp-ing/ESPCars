# `isotp` — specification v1

## 1. Scope and form

- **Scope:** `components/isotp/` with its `sensor` platform: transmit (§3), receive (§4), port health,
  the transmit switch and the idle loop (§5), counters, sensors and logs (§6), configuration (§7).
  `GatewayPort::inject`, `tx_state()` and the observation drain are specified in
  [can_gateway-spec.md](can_gateway-spec.md) and appear here only where isotp depends on them. The
  layer above (`uds`) is out of scope.
- **Change process:** changes go through a PR and a review round
  ([PLAN §The loop](PLAN-robustness.md#the-loop-per-work-package)). A change to required behavior needs
  Jan's approval at spec time. A PR that changes cited code or tests updates the *Source* and the §8 row.
- **Form:** each requirement is `**ITP-<AREA>-<n>**` with normative *shall* sentences, then *Acceptance*
  (observable criteria) and *Source* (file and symbol). Bare symbols are in `isotp/isotp.cpp` or
  `isotp/isotp_core.h`; paths are relative to `components/` unless they name another root. IDs are
  cited in code, tests and issues and are never reused.
- Usage and YAML are in the [user guide](isotp-user-guide.md) and the
  [ESPHome page](esphome.io/components/isotp/index.mdx).

## 2. Terms and contexts

| Term | Meaning |
|---|---|
| role | tester/client only: segments requests, reassembles responses, never emulates an ECU |
| SF / FF / CF / FC | Single, First, Consecutive, Flow Control frame: PCI type nibble 0, 1, 2, 3 (`PciType`) |
| AE byte | with `addressing: extended`, byte 0 of every frame: `target_address` on frames we send, `source_address` required on frames we accept |
| capacity | data bytes per frame: SF 7, FF 6, CF 7; one less each with an AE byte |
| CTS / WAIT / OVFLW | FC flow status 0, 1, 2 (`FlowStatus`) |
| BS, STmin | block size and minimum CF separation carried in an FC; STmin raw `0x00`–`0x7F` ms, `0xF1`–`0xF9` 100–900 µs, rest reserved |
| N_Bs | sender: wait for an FC after an FF or an exhausted block, `n_bs_timeout`; runs from the loop-start tick of the pass that sent that frame |
| WAIT budget | sender: consecutive peer WAIT frames accepted per FC phase, `max_wait_frames` |
| N_Cr | receiver: wait for the next CF, `n_cr_timeout` |
| stall | sender: how long the CAN layer has refused the same offered frame, `tx_stall_timeout`. There is no N_As, N_Ar, N_Br or N_Cs timer; a frame counts as sent when `inject()` accepts it, not when it is ACKed |
| TX machine / RX machine | `TxTransfer` / `RxTransfer`; neither transmits nor allocates, the glue `IsoTpProtocol` does |
| pending FC | the one refused FC the glue keeps for retry (`pending_fc_`) |
| tx_state | `GatewayPort::tx_state()`: `UP`, `BUS_OFF`, `NOT_RUNNING` or `TX_OFF` (switch off); a `listen_only` port reports its controller health and never `TX_OFF` |
| down | tx_state ≠ `UP`. The down or up edge is the first `loop()` pass that sees the change (`HealthWatch`) |

ISO-TP protocol state belongs to the ESPHome main loop
([ARCHITECTURE.md §Execution contexts](ARCHITECTURE.md#execution-contexts)).

| Context | Runs |
|---|---|
| setup | buffer allocation (ITP-RX-10, ITP-RX-11), port edge registration, one STmin wake timer per instance |
| loop, inside can_gateway's bounded observation drain | `on_frame`: decode, receiver FC sent inline, FC fed to the TX machine, C++ consumer callbacks, YAML messages and RX errors parked (ITP-RX-8) |
| loop, `IsoTpProtocol::loop()` while enabled (ITP-HLT-8) | in this order: parked messages and errors, health edge, deferred refusals; then, only while `UP`: N_Cr, pending FC retry, TX machine |
| loop, an action or a caller's `loop()` | `send()` (`isotp.send`, uds, lambdas) |
| ESP Timer task | the STmin one-shot callback, which only calls `wake_loop_threadsafe()` |

Row letters (f), (g), (l), (n) refer to [ARCHITECTURE.md §TX gate matrix, CAN](ARCHITECTURE.md#can).

## 3. Transmit (ITP-TX)

What an isotp instance can put on the wire, all with CAN ID `tx_id` and the instance's IDE flag:

| Source | On the wire | Trigger | Row | Requirements |
|---|---|---|---|---|
| TX machine | SF, or FF then CFs | `send()`: `isotp.send`, uds, lambdas (lambdas bypass V12 and V13) | (g); via uds (h)–(j); lambdas (l) | ITP-TX-1…-8, ITP-HLT-3…-6, ITP-V13 |
| receiver FC, inline or retried once refused | CTS after an accepted FF and after every `block_size` CFs; OVFLW on an FF larger than `max_message_size`; never WAIT | any valid FF on `rx_id`, whoever it was meant for; **no action, no enable** | (f) | ITP-TX-1, -9, -10, ITP-HLT-1…-3, -6, -7 |

**ITP-TX-1** The component shall put frames on CAN only through `IsoTpProtocol::inject_frame_`, which
calls `GatewayPort::inject` (never RTR) only when `tx_ready()` is true at that moment; it shall have
exactly three callers: the inline receiver FC, the pending FC retry and the TX machine.
*Acceptance:* no other `inject` call exists in `components/isotp/`; with tx_state `BUS_OFF`,
`NOT_RUNNING` or `TX_OFF`, `inject_frame_` returns false without calling `inject`.
*Source:* `inject_frame_`, `handle_frame_`, `process_`.
*Rationale:* one choke point makes the port gates (§5) and inject's own gates complete for every frame.

**ITP-TX-2** `send(data, size)` shall accept a message only when the port can transmit (else
ITP-HLT-4, checked first), `data` is not null, `1 ≤ size ≤ max_message_size` (checked on the full
`size_t` before narrowing) and no transfer is in flight. An accepted send shall copy the bytes into the
TX buffer and return true. A payload or busy rejection shall log a WARN, return false, increment only
`sends_refused`, by one, and leave the in-flight transfer untouched, without any callback.
*Acceptance:* a 65537-byte payload on an 8-byte instance sends nothing, also from `isotp.send`; an
oversize `send()` during an in-flight transfer leaves that transfer's FF on the wire unchanged.
*Source:* `IsoTpProtocol::send`, `TxTransfer::begin`, `SendAction` in `isotp/isotp.h`.

**ITP-TX-3** The TX machine shall send a message of at most SF capacity as one SF
(`[AE] 0x0L data`), and a longer one as one FF (`[AE] 0x1H LL` + the first FF-capacity bytes) followed
by CFs (`[AE] 0x2N` + up to CF capacity bytes, the last one shorter), with N = 1 on the first CF and
incrementing modulo 16.
*Acceptance:* a 7-byte message is one frame; 62 bytes are FF + 8 CFs; 430 bytes are FF + 61 CFs
whose sequence wraps 15 → 0, reassembled byte-exact; an 8-byte message starts `10 08` + 6 bytes.
*Source:* `encode_single_frame`, `encode_first_frame`, `encode_consecutive_frame`, `TxTransfer::poll`.

**ITP-TX-4** Every frame the instance emits (SF, FF, CF, FC) shall carry the AE byte when extended
addressing is configured and, when `padding` is set, be filled to DLC 8 with the padding byte;
without `padding` the DLC shall be the bytes used.
*Acceptance:* with `padding: 0xCC` a 1-byte SF is `01 xx CC CC CC CC CC CC`, DLC 8; without it DLC 2;
an FC is DLC 3 unpadded, 8 padded; with `target_address: 0x13` byte 0 of every emitted frame is `0x13`.
*Source:* `finish_frame`.

**ITP-TX-5** After its FF, and after each BS CFs if BS ≠ 0 and data remains, the TX machine shall wait
for an FC, with N_Bs restarted:

| Event while waiting | Result |
|---|---|
| CTS | CFs start with the peer's BS (0 = no further FC) and STmin; the WAIT count resets |
| WAIT within `max_wait_frames` | N_Bs restarts |
| WAIT beyond it (0: the first one) | fails with `TIMEOUT_FC`, log `WAIT limit (N) exceeded` |
| OVFLW | fails with `OVERFLOW_REMOTE` |
| N_Bs elapsed | fails with `TIMEOUT_FC` |

The WAIT count shall also reset when a new transfer starts. An FC in any other state shall be ignored
and not counted. A failure raised by an FC shall be reported from the next `loop()`, unless a down
edge supersedes it (ITP-HLT-3).
*Acceptance:* with a lost second FC the sender fails `TIMEOUT_FC`; a WAIT at 900 ms with N_Bs 1000 ms
moves the timeout to 1900 ms; peer BS 0 lets every CF go without another FC; at the default, three
WAITs then CTS leave a fresh budget of three at the next FC phase, a fourth consecutive WAIT fails.
*Source:* `TxTransfer::poll`, `confirm_sent`, `on_flow_control`.
*Rationale:* N_WFTmax in ISO 15765-2:2016 §9.7 limits the WAITs a receiver sends; the sender applies the
same count, so WAIT delays one FC phase by at most `max_wait_frames` × N_Bs.

**ITP-TX-6** A CF shall be offered to `inject` no sooner than the peer's STmin after the estimated end
of the previous CF of the block: its acceptance by `inject` plus the worst-case wire time of a full
CF at the port's `bit_rate`, `132 bit / bit_rate` with an 11-bit ID and `157 bit / bit_rate` with a
29-bit ID.
- Time shall be kept with `micros()` read just before the offer and just after the acceptance, never
  on the loop-start clock. Reserved STmin values count as 127 ms. STmin 0 shall hold nothing.
- The first CF after each CTS shall be unpaced, also when that CTS arrives in the pass that sent the
  block's last CF.
- One `loop()` pass shall emit at most `TX_FRAMES_PER_LOOP` = 8 frames of the TX machine.
- When a hold stops the pass, a one-shot ESP Timer shall be armed for the remaining time; an armed
  timer keeps its deadline. Its callback only wakes the loop, where the pacing check still governs
  the offer. The timer shall be unarmed when idle, waiting for an FC, refused or complete, and stopped
  at a down edge. If it cannot be created or armed, one WARN is logged and loop polling takes over.

*Acceptance:* 430 bytes at BS 8 take at least (61 CFs − 8 blocks) × STmin; `frame_wire_us` is 1056 µs
at 125 kbit/s, 264 µs at 500 kbit/s and 1256 µs extended at 125 kbit/s; for `0xF5`, `0x14` and reserved
`0x80` a CF is held 1 µs before the hold ends and offered at its end, wherever the loop-start tick or a
late pass falls; with STmin 0 and BS 0 one pass sends 8 CFs. `micros()` wrapping can delay a CF by at
most one hold, never hasten it.
*Source:* `st_min_to_us`, `frame_wire_us`, `TxTransfer::cf_due`, `pacing_remaining_us`,
`confirm_sent`, `IsoTpProtocol::setup`, `process_`, `stop_pacing_timer_`.
*Rationale:* STmin is the peer's receive limit, measured from the end of one CF to the start of the next
([ISO 15765-2](https://en.wikipedia.org/wiki/ISO_15765-2)); undershooting it can overrun an ECU. isotp
gets no transmit-complete signal, so it assumes worst-case
[bit stuffing](https://en.wikipedia.org/wiki/CAN_bus#Bit_stuffing). Known limit: a CF that waits in
can_gateway's TX queue or for the bus ends later by that wait, and the next CF can then follow it
sooner than STmin (row (n)). The frame cap bounds one instance's work per pass and its share of the
port's TX queue.

**ITP-TX-7** A frame that `inject_frame_` refuses shall be backpressure, not an error: the pass ends,
the identical frame (same sequence number, not yet committed) shall be offered again on the next pass
and no later frame of the transfer sent first. When the same frame has been refused for
`tx_stall_timeout` since its first offer, the transfer shall fail with `TX_STALLED`. A down edge and a new
`send()` shall clear the pending offer, so no later transfer inherits its stall timer.
*Acceptance:* an FF refused at 0 ms and 500 ms is sent at the next accepted pass and the transfer
completes; a CF refused once is re-sent with the same N; continuous refusal fails `TX_STALLED` at
`tx_stall_timeout`, and a WAIT phase longer than that without refusals does not; after a refused SF or
FF and a down edge, a send from the recovery callback is offered, even when its `millis()` is later than
the loop-start snapshot.
*Source:* `TxTransfer::offer_`, `begin`, `abort`, `confirm_sent`, `process_`.

**ITP-TX-8** When `inject` has accepted the final frame, the instance shall count one `messages_sent`
and call the consumer's `on_sent()` exactly once, in the same `loop()` pass, also when that frame is
the pass's eighth; "sent" does not mean ACKed (row (n)). There is no YAML trigger for it. A `send()`
from that callback shall put its first frame out on the next pass.
*Acceptance:* with refused frames and a paced multi-frame send, `on_sent` stays 0 until the last CF is
accepted and is 1 afterwards, also after further passes.
*Source:* `TxTransfer::poll`, `is_complete`, `process_`, `IsoTpConsumer::on_sent` in `isotp/isotp.h`.

**ITP-TX-9** As receiver the instance shall emit an FC on `tx_id` inline from `on_frame`: CTS with
BS = `block_size` and STmin = `st_min` on every accepted FF and after every `block_size`-th accepted CF
that does not complete the message; OVFLW with BS 0 and STmin 0 on an FF declaring more than
`max_message_size`. It shall never emit WAIT.
*Acceptance:* 17 bytes → 1 FC; 62 bytes at BS 8 → 1 FC; 63 bytes → 2; 430 bytes → 8; BS 1 on 63 bytes
→ 9; an FF declaring 9 bytes on an 8-byte instance → one FC `32 00 00`; the FC has reached the port
when `on_frame` returns.
*Source:* `RxTransfer::on_frame`, `encode_flow_control`, `handle_frame_`.
*Rationale:* inline, because a deferred FC would add a loop period to every block. This is automatic TX:
on a transmit-capable port with the switch on, any FF on `rx_id`, including one answering another
tester, makes this instance transmit, so two testers on one ID pair conflict.

**ITP-TX-10** A receiver FC that `inject_frame_` refuses shall be kept as the single pending FC and
retried from `loop()` while tx_state is `UP`, after the N_Cr check. It shall be dropped without
sending when a valid SF or FF arrives, the reception completes or fails, the port goes down, or
`n_cr_timeout` has passed since the refusal (WARN "dropping expired flow control", no error event).
*Acceptance:* a refused CTS is sent by a retry at 999 ms and not at 1000 ms (also across the 2³² ms
wrap); a refused OVFLW is never sent after 1000 ms and `transfers_failed` stays 1; a replacement FF
or SF or a wrong-sequence CF leaves nothing to retry.
*Source:* `handle_frame_`, `process_`.

**ITP-TX-11** A transfer shall end only by completion, a failure (§3, §4) or a down edge (§5); the
component shall offer no cancel operation, and `ABORTED` shall never be reported.
*Acceptance:* no caller of `TxTransfer::abort()` without an error or of `RxTransfer::reset()` exists;
`IsoTpProtocol` has no abort method.
*Source:* `IsoTpProtocol` in `isotp/isotp.h`; `TxTransfer::abort`, `RxTransfer::reset`.

**ITP-TX-12** The loop-task query `tx_started()` shall report whether the CAN port has accepted the
SF or FF of the most recent successfully queued send. It shall be false before the first send and
after each successful `send()` until that first frame is accepted. A refused `send()` shall leave it
unchanged.
*Acceptance:* for both an SF and an FF, the query is false while port backpressure holds the frame and
true after the port accepts it. It is true while the FF waits for flow control and stays true after
`on_sent`. A refused new send while the FF is waiting leaves the query true.
*Source:* `IsoTpProtocol::tx_started`, `TxTransfer::started`, `begin`, `confirm_sent`.

## 4. Receive and frame handling (ITP-RX)

**ITP-RX-1** Each instance shall subscribe at codegen to exactly one (`rx_id`, IDE flag) pair on its
port and receive frames only through `on_frame` from can_gateway's observation drain; FCs for the TX
machine arrive on the same `rx_id`.
*Acceptance:* generated code holds one `subscribe_consumer(<rx_id>, <use_extended_id>, <instance>)`
per instance; a frame on `rx_id` with the other IDE flag is not delivered.
*Source:* `to_code` in `isotp/__init__.py`, `IsoTpProtocol::on_frame`.

**ITP-RX-2** With extended addressing, an SF, FF, CF or FC whose byte 0 is not `source_address`
shall be ignored and counted in `frames_ignored` before it can deliver data, change either machine's
state, restart N_Cr or trigger an FC.
*Acceptance:* a foreign SF/FF delivers nothing and sends nothing; a foreign CF neither completes nor
extends a transfer; a foreign FC does not release CFs.
*Source:* `decode_pci`, `RxTransfer::on_frame`.

**ITP-RX-3** A frame shall be ignored and counted in `frames_ignored` when it is one of the following;
any other DLC shall be accepted (padding is never assumed):
- shorter than its own PCI, or an unknown type nibble;
- an SF with length 0 (including the CAN-FD escape), above SF capacity or beyond its DLC;
- an FF with fewer than 8 bytes, or declaring no more than SF capacity (including the length-0 escape);
- a CF carrying no data byte;
- an FC shorter than 3 PCI bytes or with flow status > 2.

*Acceptance:* an SF with DLC 0 or 1 for declared length 1 is not delivered; a PCI-only CF neither
consumes a sequence number nor grants a block nor restarts N_Cr.
*Source:* `decode_pci`, `RxTransfer::on_frame`.

**ITP-RX-4** An accepted SF shall be delivered at once as a complete message, replacing any
reassembly in progress. A valid SF or FF that interrupts a reassembly shall first report the
interrupted one, once, as `RX_SUPERSEDED`.
*Acceptance:* an SF mid-transfer delivers the SF, and a replacement FF starts a fresh transfer; each
interruption gives one error and no later timeout for the old transfer; an oversized replacement FF
gives `RX_SUPERSEDED` then `OVERFLOW_LOCAL`; a malformed SF leaves the reassembly running.
*Source:* `RxTransfer::on_frame`, `RxTransfer::abort`, `handle_frame_`.

**ITP-RX-5** An accepted FF declaring at most `max_message_size` bytes shall start, or restart, a
reassembly (expected sequence 1, N_Cr from now, a full `block_size`) and trigger CTS (ITP-TX-9). An FF
declaring more shall leave the buffer untouched, trigger OVFLW and report `OVERFLOW_LOCAL` exactly
once, even when the FC is refused; the next valid transfer starts with a cleared error.
*Acceptance:* an FF for 9 bytes on an 8-byte instance gives one `OVERFLOW_LOCAL` with FC refused or
sent; a following 8-byte FF+CF delivers one message and no further error.
*Source:* `RxTransfer::on_frame`, `handle_frame_`.
*Rationale:* a repeated FF usually means the peer lost our FC; refusing it would deadlock the session.

**ITP-RX-6** A CF shall be ignored and counted when no reassembly is in progress. Otherwise a CF whose
sequence is not (last + 1) mod 16 shall fail the transfer with `WRONG_SEQUENCE`, without
resynchronisation, and an in-sequence CF shall append min(data bytes, bytes missing), restart N_Cr
and complete the message when the declared length is reached.
*Acceptance:* a 430-byte transfer with sequence wrap reassembles byte-exact; a CF with N = 2 after the
FF reports one `WRONG_SEQUENCE`; a stray CF with no transfer raises `frames_ignored` by 1.
*Source:* `RxTransfer::on_frame`.

**ITP-RX-7** A reassembly shall fail with `TIMEOUT_CF` on the first `loop()` pass, with tx_state
`UP`, at which `n_cr_timeout` has elapsed since the FF or the last accepted CF (modular 32-bit ms).
*Acceptance:* FF at 0, nothing else: still receiving at 999 ms, `TIMEOUT_CF` at 1000 ms; across the
2³² wrap the same; ignored frames and FCs do not move the deadline.
*Source:* `RxTransfer::poll`, `elapsed_ms`, `process_`.

**ITP-RX-8** A completed message shall count one `messages_received` and reach the C++ consumer's
`on_message` inline in can_gateway's drain, as a `MessageView` that is valid only during the call. An
RX error shall reach the consumer's `on_error` inline as well. YAML automations shall not normally run
in the drain:
- With a YAML `on_message`, completion swaps the RX and delivery buffers and parks one message for the
  next `loop()`. YAML `on_error` events raised in the drain use a four-entry FIFO.
- Both hooks share one event order per instance; `loop()` delivers all parked events, oldest first,
  before the health edge and new outcomes. A port-down edge does not discard them.
- When storage is full, the oldest parked events are delivered inline until a slot is free; each
  counts in `deliveries_inline` or `errors_inline`.
- A message hook registered in C++ after `setup()` has no delivery buffer and is called inline, with one WARN.
- `x.data` is valid only until the automation first returns; config validation shall warn, not
  reject, when `on_message` contains a deferred action at any depth. `script.execute` with an owning
  value derived from `x` is the way to keep data.

*Acceptance:* an SF `03 62 01 02` reaches the consumer as `62 01 02` in the drain, and the automation
runs once on the next pass; two messages in one drain reach YAML intact and in order, with one inline
delivery counted; a fifth parked error dispatches the oldest and keeps the order.
*Source:* `deliver_message_`, `dispatch_next_`, `dispatch_message_`, `dispatch_error_`, `report_error_`,
`_warn_deferred_on_message` in `isotp/__init__.py`.
*Rationale:* a user automation must not run inside another component's drain
([#124](https://github.com/kipp-ing/ESPCars/issues/124)); inline delivery at capacity loses nothing.

**ITP-RX-9** `on_frame` shall ignore a remote (RTR) frame on `rx_id`, whatever its DLC, before it is
decoded: it starts, feeds and ends no transfer, releases no waiting sender, sends no FC and counts
nothing.
*Acceptance:* RTR frames whose bytes form an FF, an SF, a CTS and a CF have no effect; the same bytes as
data frames then complete both transfers, with `frames_ignored`, `transfers_failed` and errors at 0.
*Source:* `handle_frame_`.

**ITP-RX-10** The TX and RX buffers, `max_message_size` bytes each, shall be allocated once in
`setup()`, plus one delivery buffer of the same size for an instance with a message hook registered
before `setup()`. ISO-TP shall allocate nothing after setup, except that a templated `isotp.send`
builds one `std::vector` per call.
*Acceptance:* with an allocation counter, a 430-byte send and a 430-byte receive after `setup()`
allocate zero bytes; only the instance with a message hook allocates a third payload buffer.
*Source:* `IsoTpProtocol::setup`, `deliver_message_`, `SendAction::play` in `isotp/isotp.h`.

**ITP-RX-11** When PSRAM is guaranteed (`psram:` enabled with `ignore_not_found: false`), codegen shall
define `USE_ISOTP_PSRAM` and all buffers of ITP-RX-10 shall come from PSRAM; otherwise they are in
internal RAM. If any PSRAM allocation fails, the instance shall not fall back to internal RAM. It shall
log one ERROR, mark itself failed, keep no buffer, and stay inert until reboot:
- `send()` returns false and counts `sends_refused`, without the deferred `PORT_DOWN` of ITP-HLT-4 or
  any other callback; the first refusal logs one WARN naming the missing PSRAM buffers, later ones none;
- received frames are dropped before decoding, so nothing is delivered, counted or answered with an FC;
- `port_health()` reports `NOT_RUNNING` and `reported_port_up()` false, so uds treats the port as down;
- `loop()` does nothing, and `dump_config` reports the buffers as unavailable.

*Acceptance:* for a failure of the TX, RX or delivery allocation in turn: the instance is failed, two
sends raise `sends_refused` to 2 and log one WARN, an SF, FF and FC cause no `inject` call and no callback; with
successful allocation a send goes out. The define appears only for guaranteed, enabled `psram:`.
*Source:* `IsoTpProtocol::setup`, `send`, `handle_frame_`, `loop`, `dump_config`; `port_health`,
`reported_port_up` in `isotp/isotp.h`; `to_code` in `isotp/__init__.py`.
*Rationale:* a silent fallback would take the internal heap the configuration set out to protect.

## 5. Port health and the transmit switch (ITP-HLT)

**ITP-HLT-1** While tx_state is `BUS_OFF` or `NOT_RUNNING`, `on_frame` shall drop every frame,
transmit switch on or off: no delivery, no state change, no count, no `inject` call.
*Acceptance:* an SF delivers nothing and an FF calls `inject` zero times, for both states and both
switch positions.
*Source:* `handle_frame_`.

**ITP-HLT-2** While tx_state is `TX_OFF`, `on_frame` shall deliver SFs and drop every other frame before
it reaches either machine, so no FC is triggered, now or after switch-on. Dropped frames are not
counted, malformed and foreign ones included.
*Acceptance:* with the switch off an SF is delivered once to consumer, automation and counter; an FF
and a CF leave `receiving()` false and `inject` uncalled, also after switch-on.
*Source:* `handle_frame_`.

**ITP-HLT-3** At a down edge the instance shall log one WARN naming the cause, drop the pending FC, park
both machines and then report `PORT_DOWN` once for an aborted TX transfer and once for an aborted
reassembly. A TX outcome not yet reported (DONE or FAILED) counts as aborted: it gives `PORT_DOWN`, and
neither the success nor the original error follows. An idle machine reports nothing.
*Acceptance:* exactly one WARN per down transition ("bus-off", "transmit switched off", …); repeated
down passes give no further errors; a refused FC is not sent after recovery; a fresh send is
accepted after recovery, even before the first UP pass.
*Source:* `process_`, `TxTransfer::abort`, `RxTransfer::abort`.

**ITP-HLT-4** `send()` on a `listen_only` port or while down shall return false without touching the TX
machine, count one `sends_refused` and queue one `PORT_DOWN` for the consumer and the automations, which
the next `loop()` pass reports. A refusal raised during that delivery shall be reported on the following
pass. These events do not count in `transfers_failed`. Refusals log at DEBUG, except the first
listen-only refusal per instance at WARN. `port_health()` reports tx_state, so a client recognises a
healthy listen-only port by `can_transmit()`, not by `TX_OFF`.
*Acceptance:* five refused calls before one `loop()` give five errors in that pass and zero `inject`
calls; an `on_error` automation that retries once per refusal gets one notification per pass, and its
first send after recovery is offered once.
*Source:* `send`, `process_`; `port_health`, `can_transmit` in `isotp/isotp.h`.

**ITP-HLT-5** While down, `loop()` shall run no N_Cr check, no FC retry and no TX work; at the up edge
it shall log one INFO "recovered" and send nothing that was refused or aborted.
*Acceptance:* two down/up cycles give exactly two WARN and two INFO lines; after recovery nothing is
sent until a new `send()`; a healthy instance logs no health line.
*Source:* `process_`.

**ITP-HLT-6** A frame shall not be passed to `inject` when `tx_ready()` is false at that moment, even
if `loop()` read tx_state as `UP` earlier in the same pass.
*Acceptance:* an `on_error` automation that switches transmit off during the refusal delivery leaves
the queued SF unsent and `inject` uncalled.
*Source:* `inject_frame_`.

**ITP-HLT-7** On a `listen_only` port the transmit switch shall not affect the instance (no
`TX_OFF`, no edge): it shall receive SFs and FFs normally, attempt its FCs through `inject`, which
refuses them, and still reassemble a message whose CFs another node's FC releases.
*Acceptance:* with `listen_only` and the switch off, no "transmit switched off" line; an SF and a
9-byte FF+CF are both delivered; nothing is sent.
*Source:* `port_tx_state`, `inject_gate` in `can_gateway/gateway_core.h`; `handle_frame_`.

**ITP-HLT-8** `loop()` shall end in `disable_loop()` when the instance has no work: no transfer in
either direction, no pending FC, no parked message or error, no deferred refusal, and its health
state equal to the one the gateway last reported (`reported_up()`). Every source of work outside
`loop()` shall enable the loop, and only the events marked *pass* shall also request an immediate
main-loop pass, which removes the `loop_interval` delay:

| Event | Loop | Pass |
|---|---|---|
| `send()` accepted | enabled | yes |
| `send()` refused for the port (ITP-HLT-4) | enabled | no |
| `send()` rejected for payload or busy | unchanged | no |
| received CTS that releases the TX machine | enabled | yes |
| received frame that parks a YAML message or error | enabled | yes |
| any other received frame that leaves work | enabled | no |
| received frame that leaves no work | unchanged | no |
| eighth frame of a pass accepted and the next CF already due | stays enabled | yes |
| end of an STmin hold (ESP Timer) | stays enabled | yes |
| refused `inject`, for a CF or an FC | stays enabled | no |
| gateway port edge, also forwarded to the `set_port_edge_listener()` listener | enabled | no |

*Acceptance:* an idle instance is disabled and ignored frames do not enable it; N_Bs and N_Cr expire on
the same millisecond as with a permanently enabled loop; a port edge during idle logs once; a `send()`
from a callback keeps the loop running; an edge the instance saw before the gateway reported it keeps
the loop running; the wake count rises by one for each *pass* event and by none for the others.
*Source:* `IsoTpProtocol::loop`, `has_work_`, `wake_`, `on_frame`, `on_port_health_edge`, `send`,
`process_`; `request_health_listener` in `isotp/__init__.py`.
*Rationale:* the last idle condition closes a race: the transmit switch can change from any task, and an
instance that slept on an unreported edge would not be woken for it.

## 6. Counters, sensors and logs (ITP-STAT)

**ITP-STAT-1** The counters are lifetime totals:

| Counter | Counts |
|---|---|
| `messages_sent` | completed sends (ITP-TX-8) |
| `messages_received` | completed messages (ITP-RX-8) |
| `transfers_failed` | reported transfer errors, one per error; no refused sends |
| `sends_refused` | every `send()` returning false |
| `deliveries_inline`, `errors_inline` | YAML events delivered in the drain because storage was full (ITP-RX-8) |
| `frames_ignored` | frames ignored under ITP-RX-2 and ITP-RX-3, and stray CFs (ITP-RX-6) |

*Acceptance:* nine PCI-only CFs raise `frames_ignored` by 9; one overflow raises `transfers_failed`
by 1; a TX abort followed by 21 refusals raises `transfers_failed` by 1 and `sends_refused` by 21.
*Source:* `process_`, `send`, `deliver_message_`, `dispatch_next_`, `report_error_`, `RxTransfer::ignored`.

**ITP-STAT-2** The `isotp` sensor platform shall create one polling component per entry (default
`update_interval` 60 s) that publishes each configured counter as a diagnostic `total_increasing`
sensor with 0 decimals, on its first update and then only when the value changed.
*Acceptance:* an unchanged counter is not republished; a counter at 0 is published once on the
first update.
*Source:* `IsoTpDiagnostics::update`, `publish_changed`; `_counter_schema` in `isotp/sensor.py`.

**ITP-STAT-3** Every log line of an instance shall name it by its YAML id. Every transfer error shall go
once each to the log, the consumer, the `on_error` automations and `transfers_failed`; it logs at WARN,
except `PORT_DOWN` and `RX_SUPERSEDED` at DEBUG, so a down port costs one WARN per transition.
*Acceptance:* two instances generate `set_log_name("<id>")` each; 20 refused sends while down add 20
DEBUG lines and no WARN beyond the transition's one.
*Source:* `report_error_`, `send`, `process_`; `to_code` in `isotp/__init__.py`.

**ITP-STAT-4** With esp_timing's latency profile and exactly one of the build flags
`ESPCARS_ISOTP_LATENCY_RX` or `_TX`, the instance shall emit two latency pairs on endpoints 2 and 3. RX:
`itp_fc`, FF decoded to its CTS accepted by `inject`; `itp_msg`, completion to YAML dispatch, or to the consumer
call without a delivery buffer. TX: `itp_cf`, CTS decoded to the first CF accepted; `itp_xfer`, `send()`
accepted to completion. Because linbus uses the same endpoints, either flag together with `linbus` and
`esp_timing` shall be rejected at config time.
*Acceptance:* one sample per accepted CTS and per transfer; a stalled or replaced transfer never ends
another one's pair; the flag with linbus and esp_timing is rejected naming endpoints 2 and 3.
*Source:* `BLOCK_LATENCY_ENDPOINT`, `MESSAGE_LATENCY_ENDPOINT`, `advance_latency_key_` in
`isotp/isotp.h`; `_validate_latency_endpoints` in `isotp/__init__.py`.

## 7. Configuration rules (ITP-V)

Code, tests and error messages cite these as V1, V3 and so on; V2 and V7 are unassigned. All rules are
enforced at `esphome config` time, except ITP-V8, which is codegen. Unless noted, the *Source* is
`CONFIG_SCHEMA` in `isotp/__init__.py`.

**ITP-V1** — `tx_id` and `rx_id` shall differ, after `normal_fixed` derivation.
*Acceptance:* equal IDs are rejected with "must differ" in `normal`, `extended` and (equal
`source`/`target`) `normal_fixed`.
*Source:* `_validate_addressing`.

**ITP-V3** — `addressing` shall select one of three modes; there is no mixed and no functional addressing:

| Mode | Required | Rejected | IDs |
|---|---|---|---|
| `normal` (default) | `tx_id`, `rx_id` | `source`, `target`, `target_address`, `source_address` | as given |
| `extended` | `tx_id`, `rx_id`, `target_address`, `source_address` | `source`, `target` | as given |
| `normal_fixed` | `source`, `target` | `tx_id`, `rx_id`, `target_address`, `source_address` | `tx_id = 0x18DA<target><source>`, `rx_id = 0x18DA<source><target>`, `use_extended_id` forced true |

*Acceptance:* `source: 0xF1, target: 0x01` yields `0x18DA01F1`/`0x18DAF101` and extended IDs even
with `use_extended_id: false`; `addressing: mixed` is rejected.
*Source:* `_validate_addressing`, `ADDRESSING_MODES`.

**ITP-V4** — `max_message_size` shall be 8–4095, default 256.
*Acceptance:* 7 and 4096 are rejected; 8 and 4095 accepted.

**ITP-V5** — The port's `observe_queue_depth` shall be at least the sum of `block_size` over every
isotp instance on that port, plus 4; the error shall name each instance with its block size.
*Acceptance:* block 8 needs 12; two instances with block 8 need 20, and either is rejected on depth 12
naming both; an instance on another port does not count; an equal copy of an instance counts once
(matched by id); when the sum exceeds can_gateway's maximum depth of 128, the error says to lower
`block_size` or split the instances across ports; an unknown port is not an isotp error.
*Source:* `_final_validate`, `BLOCK_SIZE_RING_MARGIN`, `OBSERVE_QUEUE_DEPTH_MAX`.
*Rationale:* every instance can receive a granted block as one burst in the same pass; a smaller ring
drops CFs, which surfaces only as N_Cr timeouts.

**ITP-V6** — `block_size` shall be 1–255, default 8; 0 is never granted, because it would invite a burst
the ring cannot hold.
*Acceptance:* 0 and 256 are rejected; 1, 8, 255 accepted.

**ITP-V8** — Codegen shall define `USE_CAN_GATEWAY_OBSERVE`, so an isotp-only config compiles the
observation path.
*Acceptance:* a config with isotp and no can_gateway decode platform compiles and subscribes.
*Source:* `to_code`.

**ITP-V9** — `tx_id` and `rx_id` shall fit 11 bits unless `use_extended_id` is true (29 bits), in
`normal` and `extended` addressing.
*Acceptance:* `0x800` is rejected with "does not fit a 11-bit identifier" and accepted with
`use_extended_id: true`; `0x7FF` is accepted.
*Source:* `_validate_addressing`.

**ITP-V10** — `st_min` shall be a whole number of ms 0–127 (raw `0x00`–`0x7F`) or 100–900 µs in
100 µs steps (raw `0xF1`–`0xF9`), default 0; a reserved encoding is never emitted.
*Acceptance:* `20ms` → `0x14`, `500us` → `0xF5`; `128ms`, `150us`, `1500us` are rejected naming `st_min`.
*Source:* `_encode_st_min`, `_validate_st_min`.

**ITP-V11** — The component shall validate only on ESP32 with ESP-IDF.
*Acceptance:* ESP8266 and ESP32-Arduino are rejected.

**ITP-V12** — `isotp.send` `data` shall be a byte list or a string (UTF-8) of 1–4095 bytes, and a
static payload shall not exceed its instance's `max_message_size`; lambda payloads are checked at
runtime (ITP-TX-2). A string shall be sent as its UTF-8 bytes even when it reads as a number.
*Acceptance:* `"0x22"` is 4 bytes and `"22"` 2 bytes, while unquoted `0x22` is one byte; `[]`, `""`, 65537 bytes and 2048 × `é` are rejected with "1-4095"; 9 bytes or 9 × `é`
on an 8-byte instance are rejected naming `max_message_size` and 8; a lambda, or 9 bytes for another
instance, are accepted.
*Source:* `_send_data`, `_validate_send_actions`.

**ITP-V13** — An `isotp.send` that targets an instance on a `listen_only` port shall be rejected; an
instance without such an action stays valid there.
*Acceptance:* a static or lambda `isotp.send` nested in an `if` is rejected with "transmits … could
never send"; a passive instance, a transmitting port and an action for another instance are accepted.
*Source:* `_validate_send_actions`.

**ITP-V14** — `n_bs_timeout`, `n_cr_timeout` and `tx_stall_timeout` shall be millisecond periods
from 1 through 4294967295 ms, default 1000 ms each. Out-of-range values are rejected naming the key.
*Acceptance:* `2500ms` and `1ms` are kept; `0ms` is rejected with "'<key>' must be at least 1ms" at the
key's path; `4294967295ms` is accepted and `4294967296ms` rejected; the language schema keeps the type.
*Source:* `_validate_timeout`.

**ITP-V15** — `port_id` shall be required; `padding`, `source`, `target`, `target_address` and
`source_address` shall be single bytes; unknown keys shall be rejected; `padding` absent means
unpadded frames.
*Acceptance:* no `port_id` → "required key not provided"; `padding: 0x100` and `not_a_real_key` are
rejected; `padding` is absent from a default config.

**ITP-V16** — An `isotp` sensor entry shall declare at least one of the seven counters of ITP-STAT-1.
*Acceptance:* an entry with only `isotp_id` is rejected.
*Source:* `CONFIG_SCHEMA`, `COUNTERS` in `isotp/sensor.py`.

**ITP-V17** — `max_wait_frames` shall be 0–255, default 3 (ITP-TX-5).
*Acceptance:* the bounds are accepted; values outside them are rejected naming the key.

## 8. Traceability

| Key | File |
|---|---|
| C | `tests/host/test_isotp_core.cpp`: the freestanding `isotp_core.h` |
| R | `tests/host/test_glue_transport_runtime.cpp`: the production glue against `tests/host/transport_stubs.h` |
| S | `tests/host/test_glue_isotp_spec.cpp`: same glue |
| P | `tests/host/test_glue_isotp_psram.cpp`: same glue with `USE_ISOTP_PSRAM` |
| L | `tests/host/test_glue_isotp_latency_rx.cpp` and `test_glue_isotp_latency_tx.cpp` |
| A, G, D, V, N, T | `tests/isotp/`: `test_addressing.py`, `test_codegen.py`, `test_ring_sizing.py`, `test_schema.py`, `test_sensor.py`, `test_spec_structure.py` |

A key applies to every name after it. Every row is **covered** (the tests assert the acceptance
criterion) unless it names a **GAP**. The compile fixture
`tests/components/isotp/test.esp32-c6-idf.yaml` proves that code generates and compiles, nothing more. Bench-pending checks are in
[#142](https://github.com/kipp-ing/ESPCars/issues/142).

| ID | Tests |
|---|---|
| ITP-TX-1 | R: `isotp_inject_frame_refuses_down_port`, `isotp_inject_frame_gate_catches_switch_off_mid_loop`, `isotp_port_down_drops_pending_fc_no_replay_after_recovery`; S: `isotp_spec_wire_bytes_address_padding_and_flags`; T: `test_inject_has_one_choke_point_and_three_callers` |
| ITP-TX-2 | R: `isotp_b2_payload_action_rejects_before_narrowing`, `isotp_b2_payload_capacity_accepted_and_oversize_preserves_inflight`, `isotp_healthy_no_health_lines`; S: `isotp_spec_send_rejections_preserve_copy_and_counters` |
| ITP-TX-3 | C: `isotp_core_single_frame_roundtrip`, `isotp_core_exactly_one_full_block_62_bytes`, `isotp_core_eight_flow_controls_430_bytes`, `isotp_single_frame_bounds_and_reserved_stmin`; R: `isotp_b2_payload_capacity_accepted_and_oversize_preserves_inflight`, `isotp_resumes_after_recovery`; S: `isotp_spec_wire_bytes_address_padding_and_flags` |
| ITP-TX-4 | S: `isotp_spec_wire_bytes_address_padding_and_flags` |
| ITP-TX-5 | C: `isotp_core_second_block_begins_at_63_bytes`, `isotp_core_block_size_1_paces_every_frame`, `isotp_core_a_lost_second_fc_is_TIMEOUT_FC_then_TIMEOUT_CF`, `tx_abort_with_error_replaces_failed_cause`; R: `isotp_runtime_reports_sent_only_after_final_frame`, `isotp_runtime_extended_rejects_other_address_sf_ff_cf_fc`; S: `isotp_spec_wait_restarts_n_bs_and_remote_overflow_is_deferred`, `isotp_spec_fc_outside_wait_changes_nothing`, `isotp_spec_parked_outcome_aborted_at_down_edge`, `isotp_spec_default_wait_budget_resets_on_cts_and_new_transfer`, `isotp_spec_wait_limit_accepts_zero_and_does_not_wrap_at_255`, `isotp_repeated_wait_then_silence_releases_sender_across_wrap` |
| ITP-TX-6 | C: `isotp_core_eight_flow_controls_430_bytes`; R: `isotp_runtime_reports_sent_only_after_final_frame`; S: `isotp_spec_stmin_never_early_and_eight_frame_cap`, `isotp_spec_first_cf_after_each_cts_is_unpaced`, `isotp_spec_stmin_timer_arms_once_per_hold_and_leaves_sending_to_loop`, `isotp_spec_stmin_timer_stops_on_abort`, `isotp_spec_due_cfs_wake_after_full_budget_only`, `isotp_spec_stmin_timer_create_failure_uses_loop_cadence`. **GAP (bench)**: end of CF n to start of CF n+1 on the wire, idle and with competing TX. |
| ITP-TX-7 | C: `tx_abort_discards_unconfirmed_frame`, `tx_begin_resets_pending_before_first_offer`, `tx_abort_then_begin_works`; R: `isotp_runtime_reports_sent_only_after_final_frame`; S: `isotp_spec_refused_cf_retries_identically_and_stall_deadline`, `isotp_spec_long_wait_without_refusal_is_not_stalled`, `isotp_spec_stale_pending_recovery_callback_offers_new_frame` |
| ITP-TX-8 | R: `isotp_runtime_reports_sent_only_after_final_frame`; S: `isotp_spec_eighth_frame_completion_same_pass`, `isotp_spec_eighth_frame_completion_callback_resend_obeys_budget`, `isotp_spec_parked_outcome_aborted_at_down_edge` |
| ITP-TX-9 | C: `isotp_core_one_block_17_bytes_the_size_the_bench_proved`, `isotp_core_exactly_one_full_block_62_bytes`, `isotp_core_second_block_begins_at_63_bytes`, `isotp_core_four_flow_controls_192_bytes`, `isotp_core_eight_flow_controls_430_bytes`, `isotp_core_block_size_1_paces_every_frame`; R: `isotp_runtime_overflow_notifies_consumer_callback_counter_once`, `isotp_runtime_extended_rejects_other_address_sf_ff_cf_fc`, `isotp_b2_empty_cf_cannot_extend_n_cr`; S: `isotp_spec_overflow_fc_zero_fields_and_inline_cts`, `isotp_spec_rtr_frames_are_ignored`; T: `test_receiver_never_encodes_wait` |
| ITP-TX-10 | R: `isotp_b2_pending_fc_dropped_on_transfer_end`, `isotp_b2_refused_overflow_fc_retry_expires`, `isotp_b2_pending_fc_live_retry_and_clock_wrap`, `isotp_b2_timeout_callback_can_replace_transfer_before_next_retry`, `isotp_runtime_overflow_notifies_even_when_fc_is_refused`, `isotp_port_down_drops_pending_fc_no_replay_after_recovery` |
| ITP-TX-11 | T: `test_no_cancel_call_or_aborted_report_as_is` |
| ITP-TX-12 | S: `isotp_spec_tx_started_tracks_port_acceptance_of_sf_and_ff` |
| ITP-RX-1 | S: `isotp_spec_dispatch_filters_id_and_ide`; G: `test_codegen_subscribes_once_per_instance_with_id_and_ide` |
| ITP-RX-2 | C: `isotp_core_accepts_predecoded_extended_pci`; R: `isotp_runtime_extended_rejects_other_address_sf_ff_cf_fc`, `isotp_runtime_foreign_cf_does_not_extend_receive_timeout`; S: `isotp_spec_foreign_frames_count_and_timeout_reason`; G: `test_codegen_configures_distinct_extended_receive_address` |
| ITP-RX-3 | R: `isotp_runtime_extended_rejects_other_address_sf_ff_cf_fc`, `isotp_b2_empty_cf_cannot_extend_n_cr`, `isotp_b2_empty_cf_does_not_consume_sequence`; S: `isotp_spec_malformed_pci_vectors_count_once` |
| ITP-RX-4 | R: `isotp_switch_off_delivers_single_frames`, `isotp_b2_pending_fc_dropped_on_transfer_end`; S: `isotp_spec_replacement_reports_interrupted_reassembly`, `isotp_spec_oversized_replacement_reports_both_failed_receptions` |
| ITP-RX-5 | C: `rx_abort_with_error_only_when_receiving`; R: `isotp_runtime_overflow_notifies_even_when_fc_is_refused`, `isotp_runtime_overflow_notifies_consumer_callback_counter_once`, `isotp_b2_pending_fc_dropped_on_transfer_end`; S: `isotp_spec_oversized_replacement_reports_both_failed_receptions` |
| ITP-RX-6 | C: `isotp_core_eight_flow_controls_430_bytes`; R: `isotp_b2_pending_fc_dropped_on_transfer_end`; S: `isotp_spec_wrong_sequence_reports_reason_and_stray_cf_counts` |
| ITP-RX-7 | C: `isotp_core_a_lost_second_fc_is_TIMEOUT_FC_then_TIMEOUT_CF`, `isotp_reset_discards_partial_and_fc_cannot_extend_n_cr`; R: `isotp_runtime_foreign_cf_does_not_extend_receive_timeout`, `isotp_b2_empty_cf_cannot_extend_n_cr`, `isotp_b2_pending_fc_live_retry_and_clock_wrap`; S: `isotp_spec_n_cr_boundary_and_wrap_reports_once` |
| ITP-RX-8 | R: `isotp_switch_off_delivers_single_frames`, `isotp_listen_only_port_unaffected_by_switch_as_is`; S: `isotp_spec_consumer_precedes_automation_and_view_uses_rx_buffer`, `isotp_spec_late_yaml_message_hook_delivers_inline_and_warns_once`, `isotp_spec_yaml_buffers_swap_during_extended_address_reception`, `isotp_spec_yaml_error_overflow_dispatches_oldest_and_preserves_fifo`, `isotp_spec_yaml_message_and_error_delivery_share_one_order`, `isotp_spec_yaml_parked_message_survives_port_down`; V: `test_on_message_warns_for_nested_deferred_actions`, `test_sync_on_message_and_unrelated_delay_do_not_warn`, `test_on_message_can_copy_values_into_script_parameters_without_warning` |
| ITP-RX-9 | S: `isotp_spec_rtr_frames_are_ignored` |
| ITP-RX-10 | S: `isotp_spec_buffers_allocate_once_and_430_byte_paths_allocate_nothing`, `isotp_spec_yaml_message_buffer_allocates_only_in_setup` |
| ITP-RX-11 | P: `isotp_psram_allocation_failure_fails_the_instance_and_stays_inert` (one ERROR, no buffer kept, `reported_port_up()` false), `isotp_psram_buffers_allow_a_transfer_when_allocation_succeeds`; G: `test_psram_transport_buffers_codegen` |
| ITP-HLT-1 | R: `isotp_switch_off_delivers_single_frames`, `isotp_port_down_drops_pending_fc_no_replay_after_recovery`; S: `isotp_spec_down_frames_leave_machines_counters_and_port_untouched` |
| ITP-HLT-2 | R: `isotp_switch_off_delivers_single_frames`, `isotp_ff_while_switch_off_no_fc_after_on`; S: `isotp_spec_switch_off_fc_cannot_release_waiting_sender`. **GAP (host)**: malformed and foreign frames stay uncounted with the switch off. |
| ITP-HLT-3 | C: `tx_abort_with_error_only_when_busy`, `rx_abort_with_error_only_when_receiving`, `tx_abort_with_error_discards_done`, `tx_abort_with_error_replaces_failed_cause`; R: `isotp_port_down_aborts_tx_once_and_refuses_send`, `isotp_port_down_aborts_rx_reassembly_with_port_down`, `isotp_switch_off_aborts_and_refuses_no_replay`, `isotp_switch_off_aborts_rx`, `isotp_cause_once_per_transition`, `isotp_switch_off_cause_once_per_transition`, `isotp_port_down_drops_pending_fc_no_replay_after_recovery`; S: `isotp_spec_down_edge_parks_both_before_callbacks_as_is`, `isotp_spec_parked_outcome_aborted_at_down_edge` |
| ITP-HLT-4 | R: `isotp_port_down_refused_send_reports_once_per_request`, `isotp_port_down_reentrant_refusal_is_deferred_and_recovers`, `isotp_switch_off_reentrant_refusal_is_deferred_and_recovers`, `isotp_port_down_aborts_tx_once_and_refuses_send`; S: `isotp_spec_port_down_refusal_burst`, `isotp_spec_stale_pending_recovery_callback_offers_new_frame`, `isotp_spec_listen_only_refuses_send_without_frame_offer` |
| ITP-HLT-5 | R: `isotp_resumes_after_recovery`, `isotp_switch_off_aborts_and_refuses_no_replay`, `isotp_cause_once_per_transition`, `isotp_switch_off_cause_once_per_transition`, `isotp_healthy_no_health_lines` |
| ITP-HLT-6 | R: `isotp_inject_frame_gate_catches_switch_off_mid_loop`, `isotp_inject_frame_refuses_down_port` |
| ITP-HLT-7 | R: `isotp_listen_only_port_unaffected_by_switch_as_is`. **GAP (bench)**: passive multi-frame reassembly beside another tester. |
| ITP-HLT-8 | S: `isotp_idle_loop_is_disabled_and_ignored_frames_do_not_wake`, `isotp_idle_send_wakes_and_n_bs_still_expires_at_its_time`, `isotp_idle_single_frame_send_completes_and_sleeps`, `isotp_idle_reception_wakes_and_n_cr_still_expires_at_its_time`, `isotp_idle_parked_message_wakes_is_delivered_and_sleeps`, `isotp_idle_parked_error_wakes_is_delivered_and_sleeps`, `isotp_idle_refused_flow_control_keeps_loop_until_sent`, `isotp_idle_send_from_message_callback_keeps_loop_running`, `isotp_idle_refused_send_wakes_and_reports_port_down`, `isotp_idle_port_edges_wake_log_once_forward_and_sleep`, `isotp_idle_stays_awake_on_an_edge_the_gateway_has_not_reported`, `isotp_spec_send_wakes_only_on_acceptance`, `isotp_spec_cts_wakes_only_when_it_releases_tx`, `isotp_spec_refused_receiver_fc_does_not_wake`, `isotp_spec_due_cfs_wake_after_full_budget_only`, `isotp_spec_send_does_not_wake_when_port_down_or_tx_off`, `isotp_spec_stmin_timer_arms_once_per_hold_and_leaves_sending_to_loop`. **GAP (bench)**: runtime_stats of an idle instance. |
| ITP-STAT-1 | R: `isotp_b2_empty_cf_cannot_extend_n_cr`, `isotp_port_down_aborts_tx_once_and_refuses_send`, `isotp_runtime_overflow_notifies_consumer_callback_counter_once`, `isotp_runtime_reports_sent_only_after_final_frame`, `isotp_switch_off_delivers_single_frames`; S: `isotp_spec_send_rejections_preserve_copy_and_counters`, `isotp_spec_fc_outside_wait_changes_nothing`, `isotp_spec_down_frames_leave_machines_counters_and_port_untouched` |
| ITP-STAT-2 | S: `isotp_spec_diagnostics_first_zero_then_changed_only`; N: `test_sensor_counter_defaults_and_metadata`, `test_sensor_codegen_attaches_only_configured_counters` |
| ITP-STAT-3 | R: `isotp_cause_once_per_transition`, `isotp_switch_off_cause_once_per_transition`; S: `isotp_spec_transfer_warn_names_instance_and_reason`, `isotp_spec_inflight_port_down_logs_one_warn_and_debug_failure`; G: `test_codegen_names_each_instance` |
| ITP-STAT-4 | L: `isotp_latency_rx_initial_fc_retry_and_message_dispatch_share_key`, `isotp_latency_rx_replacement_and_counter_wrap_keep_keys_scoped`, `isotp_latency_rx_back_to_back_messages_end_with_their_own_keys`, `isotp_latency_tx_one_sample_per_accepted_cts_and_transfer`, `isotp_latency_tx_stalled_block_does_not_end_on_next_send`; V: `test_latency_flags_conflict_with_linbus` |
| ITP-V1 | A: `test_v1_normal_rejects_equal_identifiers`, `test_v1_extended_rejects_equal_identifiers`, `test_v1_normal_fixed_rejects_equal_source_and_target` |
| ITP-V3 | A: `test_v3_normal_accepts_raw_identifiers`, `test_v3_normal_is_the_default_addressing`, `test_v3_normal_rejects_source`, `test_v3_normal_rejects_target`, `test_v3_normal_requires_tx_id`, `test_v3_normal_requires_rx_id`, `test_v3_normal_fixed_requires_source`, `test_v3_normal_fixed_requires_target`, `test_v3_normal_fixed_rejects_tx_id`, `test_v3_normal_fixed_rejects_rx_id`, `test_v3_normal_fixed_derives_identifiers`, `test_v3_normal_fixed_forces_extended_id`, `test_v3_extended_requires_target_address`, `test_v3_extended_requires_source_address`, `test_v3_extended_accepts_separate_local_address`, `test_v3_source_address_only_for_extended`, `test_v3_extended_accepts_target_address`, `test_v3_normal_rejects_target_address`, `test_v3_normal_fixed_rejects_target_address`; V: `test_addressing_mode_accepted`, `test_unknown_addressing_mode_rejected` |
| ITP-V4 | V: `test_v4_max_message_size_accepted`, `test_v4_max_message_size_rejected`, `test_defaults` |
| ITP-V5 | D: `test_ring_depth_sufficient_accepted`, `test_ring_depth_insufficient_rejected`, `test_rejection_names_both_numbers`, `test_missing_gateway_config_is_not_an_error`, `test_unknown_port_id_is_not_an_error`, `test_v5_blocks_sum_over_instances_on_one_port`, `test_v5_summed_blocks_at_the_boundary_accepted`, `test_v5_instances_on_another_port_do_not_count`, `test_v5_four_instances_need_the_sum_plus_margin`, `test_v5_a_copy_of_the_instance_is_not_counted_twice`, `test_v5_over_the_ring_ceiling_says_to_lower_or_split`, `test_v5_within_the_ceiling_says_to_raise_the_depth`, `test_v5_ceiling_matches_can_gateway` |
| ITP-V6 | V: `test_v6_block_size_zero_rejected`, `test_v6_block_size_accepted`, `test_v6_block_size_above_255_rejected`, `test_defaults` |
| ITP-V8 | G: `test_codegen_subscribes_once_per_instance_with_id_and_ide`. Compile fixture without a decode platform. |
| ITP-V9 | A: `test_v9_eleven_bit_rejects_tx_id_above_7ff`, `test_v9_eleven_bit_rejects_rx_id_above_7ff`, `test_v9_eleven_bit_accepts_boundary`, `test_v9_same_values_accepted_with_extended_id`, `test_v9_extended_addressing_also_width_checked` |
| ITP-V10 | C: `isotp_single_frame_bounds_and_reserved_stmin`; V: `test_v10_st_min_encoding`, `test_v10_st_min_rejected`, `test_v10_st_min_keeps_its_type_for_the_language_schema`, `test_v10_st_min_preserves_base_validator_errors`, `test_defaults` |
| ITP-V11 | `tests/test_platform_limits.py`: `test_platform_rejected` |
| ITP-V12 | V: `test_v12_quoted_numeric_string_is_utf8_text_not_one_byte`, `test_v12_unquoted_number_and_list_elements_stay_bytes`, `test_b2_send_static_payload_rejects_wire_limit`, `test_b2_send_static_payload_wire_boundaries`, `test_b2_send_static_payload_rejects_configured_capacity`, `test_b2_send_final_validate_accepts_capacity_lambda_and_other_instance`, `test_nested_oversized_send_keeps_path_and_precedes_listen_only_error` |
| ITP-V13 | V: `test_send_on_listen_only_port_rejected`, `test_passive_instance_on_listen_only_port_accepted`, `test_send_on_transmitting_port_accepted`, `test_send_for_other_instance_on_listen_only_port_accepted` |
| ITP-V14 | S: `isotp_spec_zero_n_bs_below_config_floor_fails_in_ff_pass`, `isotp_spec_zero_stall_below_config_floor_fails_after_refusal`, `isotp_spec_zero_n_cr_below_config_floor_needs_all_cfs_before_loop`; V: `test_timeout_defaults_are_1000ms`, `test_timeouts_overridable`, `test_v14_zero_timeouts_rejected`, `test_v14_one_ms_timeouts_accepted`, `test_v14_timeout_uint32_millisecond_boundary`, `test_v14_timeout_keeps_its_type_for_the_language_schema` |
| ITP-V15 | V: `test_port_id_is_required`, `test_padding_is_optional`, `test_padding_accepts_a_byte`, `test_padding_rejects_values_above_a_byte`, `test_unknown_key_rejected` |
| ITP-V16 | N: `test_sensor_requires_at_least_one_counter` |
| ITP-V17 | G: `test_codegen_names_each_instance`; V: `test_max_wait_frames_accepts_configured_limit`, `test_max_wait_frames_rejects_invalid_limit` |

## 9. Known limits, kept on purpose

| No. | Limit |
|---|---|
| D1 | Nothing cancels an in-flight transfer; `ABORTED` is unreachable (ITP-TX-11). |
| D2 | `PORT_DOWN` also reports a switch-off; the WARN at the down edge names the cause (ITP-HLT-3). |
| D6 | On a `listen_only` port the instance still attempts its FCs, which `inject` refuses with a rate-limited WARN (ITP-HLT-7). |
| D14 | TX safety: any FF on `rx_id`, also one meant for another tester, makes a transmit-capable instance send CTS or OVFLW (ITP-TX-9). |

Other D numbers in tests and issues refer to closed divergences.

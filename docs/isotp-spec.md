# `isotp` — specification v1

## 1. Status, scope, owner, change process

- **Status:** v1, based on the as-is snapshot at `ba1f628`, with approved fixes below.
  Unless a section explicitly pins a snapshot, code citations follow HEAD. Conflicts still kept
  as-is carry `(as-is, see D<n>)` and are listed in §9.
  Jan approved D3, D5, D8 and D9 on 2026-12-07
  ([#183](https://github.com/kipp-ing/ESPCars/issues/183)), and D11, D12 and D13 on 2026-12-07,
  confirmed on 2026-12-08 ([#178](https://github.com/kipp-ing/ESPCars/issues/178)). Their requirements
  state the fixed behavior; §9 records the D11–D13 fixes as bench-pending.
- **Scope:** `components/isotp/` with its `sensor` platform: transmit (§3), receive (§4), port health
  and the transmit switch (§5), counters, sensors and logs (§6), configuration (§7). The can_gateway
  side of `GatewayPort::inject`, `tx_state()` and the observation drain is specified in
  [can_gateway-spec.md](can_gateway-spec.md) and appears here only where isotp depends on it. The
  layer above (`uds`) is out of scope.
- **Owner:** the spec owner role ([PLAN-robustness.md §Roles](PLAN-robustness.md#roles-espcars-session)).
- **Change process:** changes go through a PR and a review round ([PLAN §The loop](PLAN-robustness.md#the-loop-per-work-package)).
  A change to required behavior needs Jan's approval at spec time, before the engineer starts.
  A PR that changes cited code updates the cite and the §8 row in the same PR.
- **Form:** each requirement is `**ITP-<AREA>-<n>**` and one normative *shall* sentence, then
  *Acceptance* (one observable criterion) and *Source*. `file:line` is relative to
  `components/` unless it names another root (the [ARCHITECTURE.md](ARCHITECTURE.md) convention).
  Usage and YAML are in the [user guide](isotp-user-guide.md) and the
  [ESPHome page](esphome.io/components/isotp/index.mdx); this spec does not repeat them.

## 2. Terms and contexts

| Term | Meaning |
|---|---|
| SF / FF / CF / FC | Single, First, Consecutive, Flow Control frame: PCI type nibble 0, 1, 2, 3 (`isotp/isotp_core.h:35-41`) |
| AE byte | with `addressing: extended`, byte 0 of every frame: `target_address` on frames we send, `source_address` required on frames we accept (`isotp/isotp_core.h:158-160`, `:222-227`) |
| capacity | data bytes per frame: SF 7, FF 6, CF 7; one less each with an AE byte (`isotp/isotp_core.h:145-154`) |
| CTS / WAIT / OVFLW | FC flow status 0, 1, 2 (`FlowStatus::CONTINUE`, `WAIT`, `BUFFER_OVERFLOW`, `isotp/isotp_core.h:45-50`) |
| BS, STmin | block size and minimum CF separation carried in an FC; STmin raw `0x00`–`0x7F` ms, `0xF1`–`0xF9` 100–900 µs, rest reserved |
| N_Bs | sender: wait for an FC after an FF or an exhausted block, `n_bs_timeout` (default 1000 ms) |
| WAIT budget | sender: consecutive peer WAIT frames accepted per FC phase, `max_wait_frames` (0–255, default 3) |
| N_Cr | receiver: wait for the next CF, `n_cr_timeout` (default 1000 ms) |
| stall | sender: how long the CAN layer has refused the same offered frame, `tx_stall_timeout` (default 1000 ms). There is no N_As, N_Ar, N_Br or N_Cs timer; a frame counts as sent when `inject()` accepts it, not when it is ACKed (ARCHITECTURE row (n)) |
| TX machine / RX machine | `TxTransfer` / `RxTransfer` in `isotp/isotp_core.h`; neither transmits nor allocates, the glue in `isotp/isotp.cpp` does |
| pending FC | the one refused FC the glue keeps for retry (`isotp/isotp.h:164-168`) |
| tx_state | `GatewayPort::tx_state()`: `UP`, `BUS_OFF`, `NOT_RUNNING` or `TX_OFF` (switch off); a `listen_only` port reports its controller health and never `TX_OFF` (`can_gateway/gateway_core.h:31-35`, `:52-60`, `can_gateway/can_gateway.h:314-324`) |
| down | tx_state ≠ `UP`; `HealthWatch` reports `WENT_DOWN`/`CAME_UP` on the loop pass that first sees the change (`can_gateway/gateway_core.h:104-112`) |
| role | tester/client only: segments requests, reassembles responses, never emulates an ECU (`isotp/isotp_core.h:7-8`) |

Contexts are defined in [ARCHITECTURE.md §Execution contexts](ARCHITECTURE.md#execution-contexts).
The simulated ECU used for bench measurements is implemented in [test YAML](../tests/hil/diag-yellow.yaml).
ISO-TP protocol state belongs to the ESPHome main loop.

| Context | Runs |
|---|---|
| setup | TX/RX buffer allocation and optional YAML delivery buffer (ITP-RX-10) and creation of one STmin wake timer per instance (ITP-TX-6) |
| loop, inside can_gateway's bounded observation drain | `IsoTpProtocol::on_frame`: decode, receiver FC sent inline, FC fed to the TX machine with a main-loop wake on accepted CTS, inline C++ consumer delivery, park YAML messages and queue RX errors (inline YAML fallback at capacity) |
| loop, `IsoTpProtocol::loop()` | deliver parked YAML message and queued RX errors, health edges, deferred refusal errors, N_Cr, pending FC retry, TX machine (up to 8 frames), STmin timer arm and stop, `on_sent`, TX `on_error` |
| loop, an action or a caller's `loop()` | `IsoTpProtocol::send` (`isotp.send`, uds, lambdas), with a main-loop wake on acceptance |
| ESP Timer task (`ESP_TIMER_TASK`) | The STmin one-shot callback only calls `wake_loop_threadsafe()`. |

`wake_loop_threadsafe()` lets ESPHome run the component phase again without waiting for
`loop_interval`. If ISO-TP still has its turn in the current phase, it can service the work then.

Row letters (f), (g), (l), (n) refer to [ARCHITECTURE.md §TX gate matrix, CAN](ARCHITECTURE.md#can).

## 3. Transmit (ITP-TX)

What an isotp instance can put on the wire, all with CAN ID `tx_id` and the instance's IDE flag:

| Source | On the wire | Trigger | Gate matrix row |
|---|---|---|---|
| TX machine | SF, or FF then CFs | `send()`: `isotp.send`, uds, lambdas | (g); via uds (h)–(j); lambdas (l) |
| receiver FC | CTS after an accepted FF and after every `block_size` CFs; OVFLW on an FF larger than `max_message_size`. Never WAIT | any valid FF on `rx_id`, whoever it was meant for; no action, no enable | (f) |
| pending FC retry | the last refused receiver FC, again | `loop()` | (f) |

**ITP-TX-1** The component shall put frames on CAN only through `IsoTpProtocol::inject_frame_`, which
calls `GatewayPort::inject(tx_id, extended, rtr=false, …)` only when `tx_ready()` is true at that
moment; `inject_frame_` shall have exactly three callers: the inline receiver FC in `on_frame`, the
pending FC retry and the TX machine in `loop()`.
*Acceptance:* no other `inject` call exists in `components/isotp/`; with tx_state `BUS_OFF`,
`NOT_RUNNING` or `TX_OFF`, `inject_frame_` returns false without calling `inject`.
*Source:* `isotp/isotp.cpp:125`, `:211`, `:230`, `:284-286`.
*Rationale:* one choke point makes the port-health and switch gates (§5) and inject's own gates
complete for every isotp frame.

**ITP-TX-2** `send(data, size)` shall accept a message only when tx_state is `UP`, `data` is not null,
`1 ≤ size ≤ max_message_size` (checked on the full `size_t` before narrowing) and no transfer is in
flight. An accepted send shall copy the bytes into the instance's TX buffer, request one main-loop
wake and return true. A size or busy rejection shall log a WARN, return false and leave the in-flight
transfer, callbacks and other counters untouched while incrementing `sends_refused` once.
A rejected send shall request no wake.

The wake removes the `loop_interval` limit on an automation's send rate, so an automation with a
shorter interval can send on its own cadence as transfer completion and gateway admission allow.

*Acceptance:* a 65537-byte payload on an 8-byte instance sends nothing, also from `isotp.send`; an
oversize `send()` during an in-flight transfer leaves that transfer's FF on the wire unchanged.
Each size or busy rejection increments only `sends_refused` by one.
The wake counter increments once per accepted send and stays unchanged on rejection.
*Source:* `IsoTpProtocol::send` in `isotp/isotp.cpp:294`, `TxTransfer::begin` in
`isotp/isotp_core.h:313` and `IsoTpSendAction` in `isotp/isotp.h`.

**ITP-TX-3** The TX machine shall send a message of at most SF capacity as one SF
(`[AE] 0x0L data`), and a longer one as one FF (`[AE] 0x1H LL` + the first FF-capacity bytes) followed
by CFs (`[AE] 0x2N` + up to CF capacity bytes, the last one shorter), with N = 1 on the first CF and
incrementing modulo 16.
*Acceptance:* a 7-byte message is one frame; 62 bytes are FF + 8 CFs; 430 bytes are FF + 61 CFs
whose sequence wraps 15 → 0, reassembled byte-exact; an 8-byte message starts `10 08` + 6 bytes.
*Source:* `isotp/isotp_core.h:170-205`, `:354-360`, `:375-384`, `:401-432`.

**ITP-TX-4** Every frame the instance emits (SF, FF, CF, FC) shall carry the AE byte when extended
addressing is configured and, when `padding` is set, be filled to DLC 8 with the padding byte;
without `padding` the DLC shall be the bytes used.
*Acceptance:* with `padding: 0xCC` a 1-byte SF is `01 xx CC CC CC CC CC CC`, DLC 8; without it DLC 2;
an FC is DLC 3 unpadded, 8 padded; with `target_address: 0x13` byte 0 of every emitted frame is `0x13`.
*Source:* `isotp/isotp_core.h:156-168`, `:207-215`.

**ITP-TX-5** After its FF is accepted the TX machine shall wait for an FC up to N_Bs; CTS shall start
CFs with the peer's BS (0 = no further FC) and STmin. A CTS that releases the TX machine shall
request one main-loop wake. Other FC arrivals shall request no wake. A block that spans multiple
loop passes follows the frame budget and wake rule in ITP-TX-6. Each WAIT within `max_wait_frames` shall
restart N_Bs. The next WAIT shall fail the transfer with `TIMEOUT_FC`, so 0 fails on the first WAIT.
The count resets on each accepted CTS and when a new outgoing transfer starts.

OVFLW shall fail the transfer with `OVERFLOW_REMOTE`. If no FC arrives within N_Bs, the transfer
shall fail with `TIMEOUT_FC`. After BS CFs (if BS ≠ 0) the machine shall wait for the next FC with
N_Bs restarted. An FC that
arrives in any other state shall be ignored and not counted. A failure shall be reported from the
next `loop()` unless a down edge supersedes the parked outcome with `PORT_DOWN` (ITP-HLT-3).
ISO 15765-2:2016 §9.7 N_WFTmax defines a system-configured limit on consecutive WAIT frames sent
by the receiver. ESPCars applies the same consecutive counting rule on the sender side. Its default
of 3 allows brief peer backpressure and caps the extra delay from WAIT at three N_Bs intervals per
FC phase. Each CTS grants at least one CF or releases all remaining CFs, so message size bounds the
number of FC phases. A WAIT-limit failure logs `WAIT limit (N) exceeded` and reports `TIMEOUT_FC`.

*Acceptance:* with a lost second FC the sender fails `TIMEOUT_FC`; after an OVFLW FC the next poll
returns FAILED with `OVERFLOW_REMOTE`; a WAIT FC at 900 ms defers `TIMEOUT_FC` to 1900 ms; peer BS 0
lets every CF go without another FC. The wake counter increments once when CTS releases the TX
machine. With the default, three WAITs followed by CTS leave a fresh budget of three at the next
FC phase. A fourth consecutive WAIT fails. The next transfer starts with a fresh budget.
*Source:* `TxTransfer::poll`, `confirm_sent` and `on_flow_control` in `isotp/isotp_core.h`,
and `IsoTpProtocol::on_frame` and `loop` in `isotp/isotp.cpp`.

**ITP-TX-6** A CF shall be offered to `inject` no sooner than the peer's STmin after the estimated
end of the previous CF of the block: its acceptance by `inject` plus its worst-case wire time, a full
8-byte CF with worst-case bit stuffing (132 bit times with an 11-bit ID, 157 with a 29-bit ID, at the
port's `bit_rate`). Time shall be kept in microseconds with `micros()` read just before the offer and
just after the acceptance, never on the loop-start clock (raw `0x00`–`0x7F` as ms, `0xF1`–`0xF9` as
100–900 µs, reserved values as 127 ms). STmin 0 shall hold nothing. The first CF after each CTS shall
be unpaced, also when that CTS arrives in the pass that sent the block's last CF, and in a later
transfer on the same instance. One `loop()` pass shall emit at most `TX_FRAMES_PER_LOOP` = 8 frames,
which bounds a burst at STmin 0. If the eighth accepted frame leaves another CF due in the same
block, the instance shall request one main-loop wake for the next pass. An inject refusal ends
the pass without a wake from the TX pump. When the TX pump stops for pacing, the instance shall arm a
one-shot ESP Timer for the remaining microseconds of that same hold. An already-armed timer keeps its
deadline. The callback shall only request a main-loop wake, where the normal pacing check still
governs the next offer. The timer shall stay unarmed for idle, FC waits, refused offers and completed
transfers, and shall be stopped on a port-down abort. Timer creation or arm failure leaves the normal
loop cadence as the retry path.
*Acceptance:* 430 bytes at BS 8 / STmin 20 ms take at least 53 × 20 ms; the wire time is 1056 µs at
125 kbit/s and 264 µs at 500 kbit/s (1256 µs extended at 125 kbit/s); with CF 1 accepted 999 µs into
a millisecond, CF 2 is held at STmin after the acceptance and 1 µs before STmin plus the wire time,
and offered then, for `0xF5` (500 µs) and `0x14` (20 ms) at 125 and 500 kbit/s and reserved `0x80`
(127 ms), also on the pass whose loop-start tick has already advanced by STmin; a CF accepted 15 ms
after its pass started holds the next one until 20 ms plus the wire time after its acceptance; with
BS 2 at STmin 20 ms, the block-end CTS answered in the pass that sent CF 2 releases CF 3 in that pass,
and the CTS of a second transfer releases its first CF at once; with STmin 0 and BS 0 one pass sends
8 CFs and requests one wake if another CF is due. A pass that finishes the transfer, reaches
a block boundary or stops on an inject refusal requests no wake from the TX pump.
`micros()` wraps every 2³² µs (about 71.6 min). A wrap can delay a CF by at most STmin plus
the wire time. A host timer stub shall verify the requested delay, one successful arm per hold,
re-arming after expiry, a loop wake without sending from the callback, and cancellation on a port-down abort. The bench variant [diag-cyan-stmin1.yaml](../tests/hil/diag-cyan-stmin1.yaml)
grants Yellow 1 ms STmin for the segmented replies. Use Yellow's `long_reply` override of 4000 for
the long-reply measurement.
*Source:* `TxTransfer::cf_due`, `pacing_remaining_us`, `poll`, `confirm_sent` and `on_flow_control` in
`isotp/isotp_core.h`, and `IsoTpProtocol::setup` and `loop` in `isotp/isotp.cpp`.
*Rationale:* The eight-frame cap bounds one instance's work in a loop pass (N3). It matches the
gateway's default TX queue depth and limits how much a single ISO-TP burst can take from a larger
queue shared with forwarding and other injectors. STmin is the peer's receive limit, and
undershooting it on a vehicle bus can overrun an ECU.
ISO 15765-2 measures it from the end of one CF to the start of the next
([ISO 15765-2](https://en.wikipedia.org/wiki/ISO_15765-2)). isotp gets no per-frame transmit-complete
signal. The can_gateway `tx_done` ISR handles TX completion internally
(`can_gateway/can_gateway.cpp:990-1046` at HEAD), so CF n's end is estimated as its acceptance plus its
worst-case wire time ([CAN bus, bit stuffing](https://en.wikipedia.org/wiki/CAN_bus#Bit_stuffing)).
That estimate is exact or late when CF n goes to the wire at once. What remains: when CF n waits in
can_gateway's TX queue behind other traffic, or for the bus, it ends later by that wait, and CF n+1
can leave that much less than STmin after it (ARCHITECTURE row (n)). The bench measures, on the wire,
the end of CF n to the start of CF n+1, on an idle port and with competing TX on the same port (#142).

**ITP-TX-7** A frame that `inject_frame_` refuses shall be backpressure, not an error: the identical
frame (same sequence number, not yet committed) shall be offered again on the next pass and nothing
after it sent first; when the CAN layer has refused the same frame for `tx_stall_timeout` since it
was first offered, the transfer shall fail with `TX_STALLED`; `abort(IsoTpError)` and a new `begin()` shall
clear the pending offer so no later transfer inherits its stall timer. Refused offers and idle
passes shall request no wake.
*Acceptance:* an FF refused at 0 ms and 500 ms is sent at the next accepted pass and the transfer
completes; a CF refused once is re-sent with the same N; continuous refusal fails `TX_STALLED` at
`tx_stall_timeout`, and a WAIT phase longer than `tx_stall_timeout` without refusals does not. After
a refused SF or FF and a down edge, a recovery callback send is offered even when `begin()` reads
a later millisecond than the loop-start snapshot; it raises no spurious `TX_STALLED`.
*Source:* `isotp/isotp_core.h:311-336`, `:375-383`, `:401-432`, `:487-498`; `isotp/isotp.cpp:222-239`.

**ITP-TX-8** On the `poll()` after the final frame is confirmed accepted by `inject`, the instance
shall count one `messages_sent` and call the consumer's `on_sent()` exactly once, from the same
`loop()` pass, including when that frame is frame 8; there is no YAML trigger for it. A parked
outcome not yet reported shall be discarded with `PORT_DOWN` on a down edge (ITP-HLT-3).
*Acceptance:* with refused frames and a paced multi-frame send, `on_sent` stays 0 until the last CF is
accepted and is 1 afterwards, also after further passes; for 62 bytes at BS 0 / STmin 0, the eighth
CF leaves `on_sent` and `messages_sent` at 1 in that pass. A callback can queue a new transfer, but
its first frame waits for the next pass. A parked DONE or FAILED outcome gives one `PORT_DOWN` at
the down edge, no delayed success or original error, and does not block a fresh send after recovery.
*Source:* `isotp/isotp_core.h:307`, `:328-336`, `:387-389`; `isotp/isotp.cpp:222-251`; `isotp/isotp.h:45-51`.

**ITP-TX-9** As receiver the instance shall emit an FC on `tx_id` from inside `on_frame`, inline:
CTS with BS = `block_size` and STmin = `st_min` on every accepted FF and after every
`block_size`-th accepted CF that does not complete the message; OVFLW with BS 0 and STmin 0 on an FF
declaring more than `max_message_size`; it shall never emit WAIT, and a remote frame triggers no FC
(ITP-RX-9).
*Acceptance:* 17 bytes → 1 FC; 62 bytes at BS 8 → 1 FC; 63 bytes → 2; 430 bytes → 8; BS 1 on 63 bytes
→ 9; an FF declaring 9 bytes on an 8-byte instance → one FC `32 00 00`; the FC is in `port.sent`
when `on_frame` returns.
*Source:* `isotp/isotp_core.h:576-595`, `:598-630`; `isotp/isotp.cpp:107-139`.
*Rationale:* automatic TX with no action and no enable (row (f)): on a transmit-capable port with
the switch on, any FF on `rx_id`, including one answering another tester, makes this instance
transmit, so two testers on one ID pair conflict
(documented in the [user guide](isotp-user-guide.md) and the ESPHome page).

**ITP-TX-10** A receiver FC that `inject_frame_` refuses shall be kept as the single pending FC and
retried from `loop()` while tx_state is `UP`, after the N_Cr check; it shall be dropped without
sending when an SF or FF is accepted, the transfer completes or fails, N_Cr expires, the port goes
down, or `n_cr_timeout` has passed since the refusal (WARN "dropping expired flow control", no
error event). Storing or retrying a refused FC shall request no wake.
*Acceptance:* a refused CTS is sent by a retry at 999 ms and not at 1000 ms (also across the 2³² ms
wrap); a refused OVFLW is never sent after 1000 ms and `transfers_failed` stays 1; a replacement FF
or SF or a wrong-sequence CF leaves nothing to retry.
*Source:* `isotp/isotp.cpp:97-105`, `:125-155`, `:168-176`, `:193-219`.

**ITP-TX-11** A transfer shall end only by completion, a failure (§3, §4) or a down edge (§5); the
component shall offer no cancel operation, and `ABORTED` shall never be reported.
*Acceptance:* no caller of `TxTransfer::abort()` or `RxTransfer::reset()` exists; `IsoTpProtocol`
has no abort method.
*Source:* `isotp/isotp.h:95-122`; `isotp/isotp_core.h:338-344`, `:555-558`.

Cross-check against [ARCHITECTURE.md §TX gate matrix](ARCHITECTURE.md#can), row by row, at HEAD:

| Row | Path | isotp requirements | Result |
|---|---|---|---|
| (f) | automatic FC | ITP-TX-1, -9, -10; ITP-HLT-1, -2, -3, -6, -7 | agrees. Every cite holds: `isotp/isotp_core.h:581`, `:594`, `:626`; `isotp/isotp.cpp:69-80`, `:107-139`, `:166-190`, `:193-219`, `:284-286`. On a `listen_only` port the FC reaches `inject` and is refused there (D6) |
| (g) | `isotp.send` / `send()` | ITP-TX-1…-8; ITP-HLT-4…-6; ITP-V13 | agrees: `isotp/__init__.py:264-289`, `isotp/isotp.cpp:255-263`, `:184-188`, `:264-282`, `:222-251`, `:284-286` |
| (h)–(j) | uds → `isotp_->send` | as (g) | the isotp gates of (g) apply below uds's own gates |
| (l) | lambdas | ITP-TX-2, ITP-HLT-4…-7 | agrees: lambdas bypass V12/V13; `send()` on a `listen_only` port returns false before offering a frame (ITP-HLT-4) |
| (n) | queued frames retried until ACK | ITP-TX-8 | agrees: `on_sent` means "accepted by `inject`" |

## 4. Receive and frame handling (ITP-RX)

**ITP-RX-1** Each instance shall subscribe at codegen to exactly one (`rx_id`, IDE flag) pair on its
port and receive frames only through `on_frame` from can_gateway's observation drain; FCs for the TX
machine arrive on the same `rx_id`.
*Acceptance:* generated code holds one `subscribe_consumer(<rx_id>, <use_extended_id>, <instance>)`
per instance; a frame on `rx_id` with the other IDE flag is not delivered.
*Source:* `isotp/__init__.py:395-399`; `isotp/isotp.h:73-74`; `can_gateway/gateway_core.h:1015-1028`; `can_gateway/can_gateway.cpp:644-658`.

**ITP-RX-2** With extended addressing, an SF, FF, CF or FC whose byte 0 is not `source_address`
shall be ignored and counted in `frames_ignored` before it can deliver data, change either machine's
state, restart N_Cr or trigger an FC.
*Acceptance:* a foreign SF/FF delivers nothing and sends nothing; a foreign CF neither completes nor
extends a transfer (N_Cr still expires at 1000 ms after the FF); a foreign FC does not release CFs.
*Source:* `isotp/isotp_core.h:220-227`, `:637-640`; `isotp/isotp.cpp:76-87`, `:107-108`.

**ITP-RX-3** A frame shall be ignored and counted in `frames_ignored` when it is shorter than its own
PCI, has an unknown type nibble, is an SF with length 0, above SF capacity or beyond its DLC, an FF
declaring no more than SF capacity or with fewer than 8 bytes, a CF carrying no data byte, or an FC
shorter than 3 PCI bytes or with flow status > 2; any other DLC shall be accepted (padding never
assumed).
*Acceptance:* an SF with DLC 0 or 1 for declared length 1 is not delivered; a PCI-only CF neither
consumes a sequence number nor grants a block nor restarts N_Cr; a CAN-FD SF escape (length nibble 0)
and an FF escape (length 0) are ignored.
*Source:* `isotp/isotp_core.h:220-283`, `:637-640`.

**ITP-RX-4** An accepted SF shall be delivered at once as a complete message, replacing any
reassembly in progress. Before processing a replacement SF or FF, report the interrupted
reception once as `RX_SUPERSEDED` through the consumer and `on_error`, incrementing
`transfers_failed` once. An oversized replacement FF additionally reports its own overflow.
*Acceptance:* an SF mid-transfer delivers the SF, and a replacement FF starts a fresh transfer.
Each interruption gives one error with no later timeout for the old transfer; an oversized
replacement FF gives `RX_SUPERSEDED` then `OVERFLOW_LOCAL`; a malformed SF leaves the reassembly running.
*Source:* `isotp/isotp_core.h:568-574`; `isotp/isotp.cpp:97-108`, `:137-149`.

**ITP-RX-5** An accepted FF declaring at most `max_message_size` bytes shall start, or restart, a
reassembly (expected sequence 1, N_Cr from now, BS counter = `block_size`) and trigger CTS
(ITP-TX-9); an FF declaring more shall leave the buffer untouched, trigger OVFLW and report
`OVERFLOW_LOCAL` exactly once through the consumer, the `on_error` automations and
`transfers_failed`, even when the FC is refused; the next valid transfer starts with a cleared error.
*Acceptance:* an FF for 9 bytes on an 8-byte instance gives one `OVERFLOW_LOCAL` with FC refused or
sent; a following 8-byte FF+CF delivers one message and no further error.
*Source:* `isotp/isotp_core.h:576-595`; `isotp/isotp.cpp:107-139`, `:302-313`.

**ITP-RX-6** A CF shall be ignored and counted when no reassembly is in progress; otherwise a CF whose
sequence is not (last + 1) mod 16 shall fail the transfer with `WRONG_SEQUENCE` and no
resynchronisation, and an in-sequence CF shall append min(data bytes, bytes missing), restart N_Cr
and complete the message when the declared length is reached.
*Acceptance:* a 430-byte transfer with sequence wrap reassembles byte-exact; a CF with N = 2 after the
FF reports one `WRONG_SEQUENCE`; a stray CF with no transfer raises `frames_ignored` by 1.
*Source:* `isotp/isotp_core.h:598-630`; `isotp/isotp.cpp:140-156`.

**ITP-RX-7** A reassembly shall fail with `TIMEOUT_CF` on the first `loop()` pass, with tx_state
`UP`, at which `n_cr_timeout` has elapsed since the FF or the last accepted CF (modular 32-bit ms).
*Acceptance:* FF at 0, nothing else: still receiving at 999 ms, `TIMEOUT_CF` at 1000 ms; across the
2³² wrap the same; ignored CFs at 100…900 ms do not move the deadline.
*Source:* `isotp/isotp_core.h:52-59`, `:592-593`, `:615`, `:644-654`; `isotp/isotp.cpp:189-199`.

**ITP-RX-8** A completed message shall count one `messages_received` and be passed as a `MessageView`
into the instance's RX buffer to the C++ consumer's `on_message` inline in can_gateway's drain.
With a YAML `on_message` automation, completion parks the message, swaps RX buffers, and requests a
main-loop wake. `IsoTpProtocol::loop()` delivers the parked message. If another message completes
first, deliver through the older parked message inline before parking the new one. The two YAML
hooks share one event order per instance. The parked message records how many queued errors
precede it, so each dispatch takes the oldest pending event.
The RX latency pair `itp_msg` measures completion to YAML dispatch, including inline fallback.
In YAML, `x.data` is valid only until the automation returns for the first time. Finish using `x` before the first `delay:`, `wait_until:` or other
deferred action. To keep data for later, copy bytes to a global or pass an owning value derived
from `x` as a script parameter. `script.execute` evaluates its parameters immediately.
Config validation warns about deferred actions at any nesting depth.
([#124](https://github.com/kipp-ing/ESPCars/issues/124))
*Acceptance:* an SF `03 62 01 02` reaches the consumer as `62 01 02` and increments the receive
counter in the drain. The automation runs once on the next ISO-TP loop pass. Two messages in one
drain reach YAML intact and in order, with one inline delivery counted. Nested deferred actions log a warning and the config
remains valid. Passing an owning value via `script.execute` is accepted without a warning.
*Source:* `IsoTpProtocol::deliver_message_()`, `dispatch_message_()` and `loop()`, and
`isotp/__init__.py` (`_warn_deferred_on_message`).

YAML `on_error` events raised in the drain use a four-entry FIFO and request a main-loop wake.
A full FIFO delivers through its oldest error inline before enqueueing the new one. This can
also dispatch an older parked message. The ISO-TP loop delivers pending events in order before
processing new transport outcomes. Each inline fallback increments the counter for the hook
actually dispatched (`deliveries_inline` or `errors_inline`). C++ consumer errors retain their
existing timing.

**ITP-RX-9** `on_frame` shall ignore a remote (RTR) frame on `rx_id`, whatever its DLC, before it is
decoded: it starts, feeds and ends no transfer, releases no waiting sender, sends no FC and counts
nothing, as can_gateway's decode consumers skip RTR frames.
*Acceptance:* RTR frames whose bytes form an FF, an SF, a CTS and a CF start no reassembly, send no
FC, deliver nothing and release no sender; the same bytes as data frames then complete both
transfers, with `frames_ignored`, `transfers_failed` and errors at 0.
*Source:* at HEAD: `isotp/isotp.cpp:69-76`; the pattern: `can_gateway/can_gateway.cpp:1447-1450`.

**ITP-RX-10** The TX and RX buffers, `max_message_size` bytes each, shall be allocated once in
`setup()`. An instance with YAML `on_message` shall allocate one additional buffer of the same
size in `setup()`. ISO-TP delivery shall allocate nothing after setup. A templated `isotp.send`
builds one `std::vector` per call ([#64](https://github.com/kipp-ing/ESPCars/issues/64)).
*Acceptance:* with an allocation counter, a 430-byte send and a 430-byte receive after `setup()`
allocate zero bytes; only the instance with a message hook allocates a third payload buffer;
a lambda `isotp.send` allocates once per play.
*Source:* `IsoTpProtocol::setup()`, `deliver_message_()` and `SendAction::play()`.

## 5. Port health and the transmit switch (ITP-HLT)

**ITP-HLT-1** While tx_state is `BUS_OFF` or `NOT_RUNNING`, `on_frame` shall drop every frame,
transmit switch on or off: no delivery, no state change, no `inject` call.
*Acceptance:* an SF delivers nothing and an FF calls `inject` zero times, for both states and both
switch positions.
*Source:* `isotp/isotp.cpp:69-73`.

**ITP-HLT-2** While tx_state is `TX_OFF`, `on_frame` shall deliver SFs and drop FFs, CFs and FCs
before they reach either machine, so no FC is triggered, now or after switch-on.
*Acceptance:* with the switch off an SF is delivered once to consumer, automation and counter; an FF
and a CF leave `receiving()` false and `inject` uncalled, also after switch-on.
*Source:* `isotp/isotp.cpp:76-80`.

**ITP-HLT-3** On the `loop()` pass that sees tx_state leave `UP`, the instance shall log one WARN
naming the cause, drop the pending FC, park both machines and then report `PORT_DOWN` once for an
aborted TX transfer and once for an aborted reassembly (each through consumer, automations and
`transfers_failed`), including a TX outcome parked as DONE or FAILED; an idle machine reports nothing.
*Acceptance:* per down transition exactly one WARN ("bus-off", "transmit switched off", …); a
transfer in flight or a parked DONE/FAILED gives one `PORT_DOWN`; a reassembly gives one
`PORT_DOWN`; a refused FC is not sent after recovery. Repeated down passes give no additional
errors; a fresh send is accepted after recovery, even before the first UP pass.
*Source:* `isotp/isotp.cpp:166-180`, `:302-313`; `isotp/isotp_core.h:328-336`, `:547-553`.

**ITP-HLT-4** `send()` on a `listen_only` port or while tx_state is other than `UP` shall return
false without touching the TX machine, count one `sends_refused` and queue one
`PORT_DOWN` for the consumer and automations at the start of the next `loop()` pass. A refusal
raised during that delivery shall be reported on the following pass. Refusals log at DEBUG except
the first listen-only refusal per instance, which logs at WARN. The public ISO-TP `port_health()`
reports a healthy listen-only port as `TX_OFF` to send clients such as UDS, which can refuse a
request before queueing it. Passive ISO-TP receive continues to use the gateway port's `tx_state()`.
*Acceptance:* five refused calls before one `loop()` give five errors in that pass, one per refusal,
and zero `inject` calls. A listen-only send is refused with one deferred `PORT_DOWN` and no
frame offer. An `on_error` automation that retries once per refusal gets one refusal notification
per loop pass. Its first send after recovery is offered once, including from the refusal callback with a live
`millis()` later than the loop-start snapshot, with no inherited stall timer or `TX_STALLED`.
*Source:* `isotp/isotp.cpp:163-165`, `:184-188`, `:255-263`.

**ITP-HLT-5** While tx_state is not `UP`, `loop()` shall run no N_Cr check, no FC retry and no TX
work; on the pass that sees `UP` again it shall log one INFO "recovered" and send nothing that was
refused or aborted.
*Acceptance:* two down/up cycles give exactly two WARN and two INFO lines; after recovery `sent` is
empty until a new `send()`; a healthy instance logs no health line.
*Source:* `isotp/isotp.cpp:181-190`.

**ITP-HLT-6** A frame shall not be passed to `inject` when `tx_ready()` is false at that moment, even
if `loop()` read tx_state as `UP` earlier in the same pass.
*Acceptance:* an `on_error` automation that switches transmit off during the refusal delivery leaves
the queued SF unsent and `inject` uncalled.
*Source:* `isotp/isotp.cpp:284-286`.

**ITP-HLT-7** On a `listen_only` port the transmit switch shall not affect the instance (no
`TX_OFF`, no edge): it shall receive SFs and FFs normally, attempt its FCs through `inject`, which
refuses them, and still reassemble a message whose CFs another node's FC releases.
*Acceptance:* with `listen_only` and the switch off, no "transmit switched off" line; an SF and a
9-byte FF+CF are both delivered; `sent` stays empty.
*Source:* `can_gateway/gateway_core.h:57-60`, `:73-83`; `isotp/isotp.cpp:69-80`, `:125-138`, `:211-219`, `:284-286`.

**ITP-HLT-8** `loop()` shall end in `disable_loop()` when the instance has no work: no transfer in
either direction, no pending FC, no parked message or error, no deferred refusal, and no port edge it
has not handled or the gateway has not reported. Every source of work outside `loop()` (a received frame
that leaves work, `send()` accepted or refused for the port, a gateway port edge) shall enable the loop;
the edge is also forwarded to the `set_port_edge_listener()` listener. Timeouts, pacing, delivery and
logs are unchanged by this.
*Acceptance:* an idle instance is disabled and ignored frames do not enable it; N_Bs and N_Cr expire on
the same millisecond; a port edge during idle logs once; a `send()` from a callback keeps the loop running.
*Source:* `isotp/isotp.cpp` `IsoTpProtocol::loop`, `has_work_`, `on_port_health_edge`.

## 6. Counters, sensors and logs (ITP-STAT)

**ITP-STAT-1** `messages_sent` counts completed sends (ITP-TX-8) and `messages_received` counts
delivered messages (ITP-RX-8). `transfers_failed` counts reported transfer errors. `sends_refused`
counts every `send()` returning false, including port, payload and busy refusals. `frames_ignored`
counts the ignored frames in ITP-RX-2 and ITP-RX-3 and stray CFs (ITP-RX-6). These counts are lifetime
totals.
*Acceptance:* nine PCI-only CFs raise `frames_ignored` by 9; one overflow raises `transfers_failed`
by 1. A TX abort followed by 21 refusals increments `transfers_failed` by 1 and `sends_refused` by 21.
*Source:* `isotp/isotp.cpp:245`, `:260`, `:289`, `:303`; `isotp/isotp.h:125-128`; `isotp/isotp_core.h:545`, `:599-602`, `:637-640`.

**ITP-STAT-2** The `isotp` sensor platform shall create one polling component per entry (default
`update_interval` 60 s) that publishes each configured counter as a diagnostic `total_increasing`
sensor with 0 decimals, on its first update and then only when the value changed.
*Acceptance:* an unchanged counter is not republished; a counter at 0 is published once on the
first update.
*Source:* `isotp/sensor.py:40-72`; `isotp/isotp.cpp:334-347`; `isotp/isotp.h:190-214`.

**ITP-STAT-3** Every log line shall name the instance by its YAML id; transfer failures shall log
WARN, except `PORT_DOWN` and `RX_SUPERSEDED` at DEBUG. Port refusals follow ITP-HLT-4, so a down port costs one
WARN per transition.
*Acceptance:* two instances generate `set_log_name("<id>")` each; 20 refused sends while down add 20
DEBUG lines and no WARN beyond the transition's one.
*Source:* `isotp/__init__.py:380`; `isotp/isotp.cpp:169`, `:258-259`, `:302-313`.

## 7. Configuration rules (ITP-V)

**ID convention.** `isotp/__init__.py:3-4` points V1–V10 and V14 to this section. The code and tests cite
V1, V3, V4, V5, V6, V8, V9, V10 and V14, kept as **ITP-V1** etc. V2 and V7 are cited nowhere and stay
unassigned. Uncited rules are numbered from ITP-V11 on, each *(new ID, uncited in code)*. All paths
are repo-relative. All rules are enforced at `esphome config` time (`CONFIG_SCHEMA`, the action
schema or `FINAL_VALIDATE_SCHEMA`), except ITP-V8, which is codegen; a rejected config produces no
firmware.

**ITP-V1** — `tx_id` and `rx_id` shall differ, after `normal_fixed` derivation.
*Acceptance:* equal IDs are rejected with "must differ" in `normal`, `extended` and (equal
`source`/`target`) `normal_fixed`.
*Source:* `components/isotp/__init__.py:189-194`

**ITP-V3** — `addressing` shall be `normal` (default), `normal_fixed` or `extended`; `normal` and
`extended` shall require `tx_id` and `rx_id` and reject `source`/`target`; `normal_fixed` shall
require `source` and `target`, reject `tx_id`/`rx_id`, derive `tx_id = 0x18DA<target><source>` and
`rx_id = 0x18DA<source><target>` and force `use_extended_id: true`; `extended` shall require
`target_address` and `source_address`, which every other mode rejects. There is no mixed and no
functional addressing.
*Acceptance:* `source: 0xF1, target: 0x01` yields `0x18DA01F1`/`0x18DAF101` and extended IDs even
with `use_extended_id: false`; `addressing: mixed` is rejected; `extended` without `source_address`
is rejected.
*Source:* `components/isotp/__init__.py:67-70`, `:88-89`, `:131-187`, `:217-219`

**ITP-V4** — `max_message_size` shall be 8–4095, default 256.
*Acceptance:* 7 and 4096 are rejected; 8 and 4095 accepted.
*Source:* `components/isotp/__init__.py:75-78`, `:227-229`

**ITP-V5** — The port's `observe_queue_depth` shall be at least the sum of `block_size` over every
isotp instance on that port, plus 4; the error shall name each instance with its block size.
*Acceptance:* block 8 needs 12; block 16 on depth 12 is rejected naming 16, 20 and 12; two instances
with block 8 need 20, and either is rejected on depth 12 naming both; an instance on another port
does not count; blocks 8, 16, 8 and 8 on one port need 44; an equal copy of an instance counts once
(instances match by id); past can_gateway's maximum depth of 128 the error says to lower `block_size`
or split the instances across ports instead of raising the depth; a missing gateway or unknown port
is not an isotp error.
*Source:* at HEAD: `components/isotp/__init__.py:80-83`, `:85-86`, `:292-342`

**ITP-V6** — `block_size` shall be 1–255, default 8; 0 is never granted.
*Acceptance:* 0 and 256 are rejected; 1, 8, 255 accepted.
*Source:* `components/isotp/__init__.py:230-232`

**ITP-V8** — Codegen shall define `USE_CAN_GATEWAY_OBSERVE`, so an isotp-only config compiles the
observation path.
*Acceptance:* a config with isotp and no can_gateway decode platform compiles and subscribes.
*Source:* `components/isotp/__init__.py:365-368`

**ITP-V9** — `tx_id` and `rx_id` shall fit 11 bits unless `use_extended_id` is true (29 bits), in
`normal` and `extended` addressing.
*Acceptance:* `0x800` is rejected with "does not fit a 11-bit identifier" and accepted with
`use_extended_id: true`; `0x7FF` is accepted.
*Source:* `components/isotp/__init__.py:167-175`, `:220-222`

**ITP-V10** — `st_min` shall be a whole number of ms 0–127 (raw `0x00`–`0x7F`) or 100–900 µs in
100 µs steps (raw `0xF1`–`0xF9`), default 0; a reserved encoding is never emitted.
*Acceptance:* `20ms` → `0x14`, `500us` → `0xF5`; `128ms`, `150us`, `1500us` are rejected naming `st_min`.
*Source:* `components/isotp/__init__.py:111-128`, `:233`

**ITP-V11** — The component shall validate only on ESP32 with ESP-IDF. *(new ID, uncited in code)*
*Acceptance:* ESP8266 and ESP32-Arduino are rejected.
*Source:* `components/isotp/__init__.py:211-212`

**ITP-V12** — `isotp.send` `data` shall be a byte list or a string (UTF-8) of 1–4095 bytes, and a
static payload shall not exceed its instance's `max_message_size`; lambda payloads are checked at
runtime (ITP-TX-2). *(new ID, uncited in code)*
*Acceptance:* `[]`, `""`, 65537 bytes and 2048 × `é` are rejected with "1-4095"; 9 bytes or 9 × `é`
on an 8-byte instance are rejected naming `max_message_size` and 8; a lambda, or 9 bytes for another
instance, are accepted.
*Source:* `components/isotp/__init__.py:253-283`, `:302-306`, `:411-416`

**ITP-V13** — An `isotp.send` that targets an instance on a `listen_only` port shall be rejected
(A3, [#111](https://github.com/kipp-ing/ESPCars/issues/111), [#159](https://github.com/kipp-ing/ESPCars/pull/159));
an instance without such an action stays valid there. *(new ID, uncited in code)*
*Acceptance:* a static or lambda `isotp.send` nested in an `if` is rejected with "transmits … could
never send"; a passive instance, a transmitting port and an action for another instance are accepted.
*Source:* `components/isotp/__init__.py:264-289`, `:299-306`

**ITP-V14** — `n_bs_timeout`, `n_cr_timeout` and `tx_stall_timeout` shall be millisecond periods
from 1 through 4294967295 ms, default 1000 ms each. Out-of-range values are rejected naming the key.
*Acceptance:* defaults are 1000 ms; `2500ms` and `1ms` are kept; `0ms` is rejected with "'<key>' must
be at least 1ms" at the key's path. `4294967295ms` is accepted and `4294967296ms` is rejected.
*Source:* `_validate_timeout` and `CONFIG_SCHEMA` in `components/isotp/__init__.py`. The check sits behind
`cv.positive_time_period_milliseconds` in a `cv.All`, so the language schema keeps each key's type.

**ITP-V15** — `port_id` shall be required; `padding`, `source`, `target`, `target_address` and
`source_address` shall be single bytes; unknown keys shall be rejected; `padding` absent means
unpadded frames. *(new ID, uncited in code)*
*Acceptance:* no `port_id` → "required key not provided"; `padding: 0x100` and `not_a_real_key` are
rejected; `padding` is absent from a default config.
*Source:* `components/isotp/__init__.py:213-247`, `:389-390`

**ITP-V16** — An `isotp` sensor entry shall declare at least one of the four counters. *(new ID,
uncited in code)*
*Acceptance:* an entry with only `isotp_id` is rejected.
*Source:* `components/isotp/sensor.py:49-60`

## 8. Traceability

Host tests are named as the harness prints them. `tests/host/test_isotp_core.cpp` runs the freestanding
`isotp_core.h`; `tests/host/test_glue_transport_runtime.cpp` runs the real `isotp.h`/`isotp.cpp`
(generated by `tests/host/generate_transport_runtime.py`, without `IsoTpDiagnostics`) against
`tests/host/transport_stubs.h`, whose port models `tx_state()`, the switch, `listen_only` and an
accepting or refusing `inject`. `tests/host/test_ccp_proto.cpp` holds no isotp test. Status:
**covered** (the tests assert the acceptance criterion), **partial** (they assert part; the GAP line
names the rest), **GAP (host|compile|bench)**. The compile fixture `tests/components/isotp/test.esp32-c6-idf.yaml`
(four instances in all three addressing modes, padding, µs STmin, a static and a lambda `isotp.send`,
both sensor entries) proves that code generates and compiles; it asserts no behavior.
[#142](https://github.com/kipp-ing/ESPCars/issues/142) holds the bench-pending isotp checks.

| ID | Test(s) | Status |
|---|---|---|
| ITP-TX-1 | `tests/host/test_glue_transport_runtime.cpp: isotp_inject_frame_refuses_down_port`, `isotp_inject_frame_gate_catches_switch_off_mid_loop`, `isotp_port_down_drops_pending_fc_no_replay_after_recovery`; `tests/host/test_glue_isotp_spec.cpp: isotp_spec_wire_bytes_address_padding_and_flags`; `tests/isotp/test_spec_structure.py::test_inject_has_one_choke_point_and_three_callers` | covered |
| ITP-TX-2 | `tests/host/test_glue_transport_runtime.cpp: isotp_b2_payload_action_rejects_before_narrowing`, `isotp_b2_payload_capacity_accepted_and_oversize_preserves_inflight`, `isotp_healthy_no_health_lines`; `tests/host/test_glue_isotp_spec.cpp: isotp_spec_send_rejections_preserve_copy_and_counters`; `tests/host/test_glue_isotp_spec.cpp: isotp_spec_send_wakes_only_on_acceptance` | covered |
| ITP-TX-3 | `tests/host/test_isotp_core.cpp: isotp_core_single_frame_roundtrip`, `isotp_core_exactly_one_full_block_62_bytes`, `isotp_core_eight_flow_controls_430_bytes` (sequence wrap, byte-exact); `tests/host/test_glue_transport_runtime.cpp: isotp_b2_payload_capacity_accepted_and_oversize_preserves_inflight` (FF bytes), `isotp_resumes_after_recovery` (SF bytes); `tests/host/test_glue_isotp_spec.cpp: isotp_spec_wire_bytes_address_padding_and_flags` | covered |
| ITP-TX-4 | `tests/host/test_glue_isotp_spec.cpp: isotp_spec_wire_bytes_address_padding_and_flags` | covered |
| ITP-TX-5 | `tests/host/test_isotp_core.cpp: isotp_core_second_block_begins_at_63_bytes`, `isotp_core_block_size_1_paces_every_frame`, `isotp_core_a_lost_second_fc_is_TIMEOUT_FC_then_TIMEOUT_CF`, `tx_abort_with_error_replaces_failed_cause` (down edge supersedes parked OVFLW); `tests/host/test_glue_transport_runtime.cpp: isotp_runtime_reports_sent_only_after_final_frame` (peer BS 0), `isotp_runtime_extended_rejects_other_address_sf_ff_cf_fc` (FC releases a CF); `tests/host/test_glue_isotp_spec.cpp: isotp_spec_wait_restarts_n_bs_and_remote_overflow_is_deferred`; `tests/host/test_glue_isotp_spec.cpp: isotp_spec_fc_outside_wait_changes_nothing`; `tests/host/test_glue_isotp_spec.cpp: isotp_spec_parked_outcome_aborted_at_down_edge`; `tests/host/test_glue_isotp_spec.cpp: isotp_spec_cts_wakes_only_when_it_releases_tx`; `tests/host/test_glue_isotp_spec.cpp: isotp_spec_default_wait_budget_resets_on_cts_and_new_transfer`, `tests/host/test_glue_isotp_spec.cpp: isotp_spec_wait_limit_accepts_zero_and_does_not_wrap_at_255` | covered |
| ITP-TX-6 | `tests/host/test_isotp_core.cpp: isotp_core_eight_flow_controls_430_bytes` (≥ 53 × 20 ms); `tests/host/test_glue_transport_runtime.cpp: isotp_runtime_reports_sent_only_after_final_frame` (20 ms steps through the glue); `tests/host/test_glue_isotp_spec.cpp: isotp_spec_stmin_never_early_and_eight_frame_cap` (µs pacing from the accept plus the worst-case wire time at 125 and 500 kbit/s, tick boundaries, a late loop pass, reserved STmin, the eight-frame cap at STmin 0), `isotp_spec_first_cf_after_each_cts_is_unpaced` (block 2 and a second transfer), `isotp_spec_stmin_timer_arms_once_per_hold_and_leaves_sending_to_loop`, `isotp_spec_stmin_timer_stops_on_abort`, `isotp_spec_due_cfs_wake_after_full_budget_only`, `isotp_spec_stmin_timer_create_failure_uses_loop_cadence` | partial. **GAP (bench)**: end of CF n to start of CF n+1 on the wire against the requested STmin, idle and with competing TX on the port (#183, #142). |
| ITP-TX-7 | `tests/host/test_glue_transport_runtime.cpp: isotp_runtime_reports_sent_only_after_final_frame` (FF refused twice, then completes); `tests/host/test_glue_isotp_spec.cpp: isotp_spec_refused_cf_retries_identically_and_stall_deadline`; `tests/host/test_glue_isotp_spec.cpp: isotp_spec_long_wait_without_refusal_is_not_stalled`; `tests/host/test_glue_isotp_spec.cpp: isotp_spec_stale_pending_recovery_callback_offers_new_frame`; `tests/host/test_isotp_core.cpp: tx_abort_discards_unconfirmed_frame`, `tx_begin_resets_pending_before_first_offer`; `tests/host/test_glue_isotp_spec.cpp: isotp_spec_send_wakes_only_on_acceptance` | covered |
| ITP-TX-8 | `tests/host/test_glue_transport_runtime.cpp: isotp_runtime_reports_sent_only_after_final_frame`; `tests/host/test_glue_isotp_spec.cpp: isotp_spec_eighth_frame_completion_same_pass`, `isotp_spec_eighth_frame_completion_callback_resend_obeys_budget`; `tests/host/test_glue_isotp_spec.cpp: isotp_spec_parked_outcome_aborted_at_down_edge` | covered |
| ITP-TX-9 | `tests/host/test_isotp_core.cpp: isotp_core_one_block_17_bytes_the_size_the_bench_proved`, `isotp_core_exactly_one_full_block_62_bytes`, `isotp_core_second_block_begins_at_63_bytes`, `isotp_core_four_flow_controls_192_bytes`, `isotp_core_eight_flow_controls_430_bytes`, `isotp_core_block_size_1_paces_every_frame`; `tests/host/test_glue_transport_runtime.cpp: isotp_runtime_overflow_notifies_consumer_callback_counter_once` (`0x32`, inline), `isotp_runtime_extended_rejects_other_address_sf_ff_cf_fc` (inline, AE `0x13`), `isotp_b2_empty_cf_cannot_extend_n_cr` (empty CFs grant no block); `tests/host/test_glue_isotp_spec.cpp: isotp_spec_overflow_fc_zero_fields_and_inline_cts`, `isotp_spec_rtr_frames_are_ignored` (a remote FF triggers no FC); `tests/isotp/test_spec_structure.py::test_receiver_never_encodes_wait` | covered |
| ITP-TX-10 | `tests/host/test_glue_transport_runtime.cpp: isotp_b2_pending_fc_dropped_on_transfer_end`, `isotp_b2_refused_overflow_fc_retry_expires`, `isotp_b2_pending_fc_live_retry_and_clock_wrap`, `isotp_b2_timeout_callback_can_replace_transfer_before_next_retry`, `isotp_runtime_overflow_notifies_even_when_fc_is_refused`, `isotp_port_down_drops_pending_fc_no_replay_after_recovery`; `tests/host/test_glue_isotp_spec.cpp: isotp_spec_refused_receiver_fc_does_not_wake` | covered |
| ITP-TX-11 | `tests/isotp/test_spec_structure.py::test_no_cancel_call_or_aborted_report_as_is` | covered |
| ITP-RX-1 | `tests/isotp/test_codegen.py::test_codegen_subscribes_once_per_instance_with_id_and_ide`; `tests/host/test_glue_isotp_spec.cpp: isotp_spec_dispatch_filters_id_and_ide` | covered |
| ITP-RX-2 | `tests/host/test_glue_transport_runtime.cpp: isotp_runtime_extended_rejects_other_address_sf_ff_cf_fc`, `isotp_runtime_foreign_cf_does_not_extend_receive_timeout`; `tests/isotp/test_codegen.py::test_codegen_configures_distinct_extended_receive_address`; `tests/host/test_glue_isotp_spec.cpp: isotp_spec_foreign_frames_count_and_timeout_reason` | covered |
| ITP-RX-3 | `tests/host/test_glue_transport_runtime.cpp: isotp_runtime_extended_rejects_other_address_sf_ff_cf_fc` (SF DLC 0/1), `isotp_b2_empty_cf_cannot_extend_n_cr`, `isotp_b2_empty_cf_does_not_consume_sequence`; `tests/host/test_glue_isotp_spec.cpp: isotp_spec_malformed_pci_vectors_count_once` | covered |
| ITP-RX-4 | `tests/host/test_glue_transport_runtime.cpp: isotp_switch_off_delivers_single_frames` (SF delivery), `isotp_b2_pending_fc_dropped_on_transfer_end` (SF mid-transfer); `tests/host/test_glue_isotp_spec.cpp: isotp_spec_replacement_reports_interrupted_reassembly`, `isotp_spec_oversized_replacement_reports_both_failed_receptions` | covered |
| ITP-RX-5 | `tests/host/test_glue_transport_runtime.cpp: isotp_runtime_overflow_notifies_even_when_fc_is_refused`, `isotp_runtime_overflow_notifies_consumer_callback_counter_once`, `isotp_b2_pending_fc_dropped_on_transfer_end` (replacement FF); `tests/host/test_isotp_core.cpp: rx_abort_with_error_only_when_receiving`; `tests/host/test_glue_isotp_spec.cpp: isotp_spec_oversized_replacement_reports_both_failed_receptions` | covered |
| ITP-RX-6 | `tests/host/test_isotp_core.cpp: isotp_core_eight_flow_controls_430_bytes`; `tests/host/test_glue_transport_runtime.cpp: isotp_b2_pending_fc_dropped_on_transfer_end` (wrong N ends the transfer); `tests/host/test_glue_isotp_spec.cpp: isotp_spec_wrong_sequence_reports_reason_and_stray_cf_counts` | covered |
| ITP-RX-7 | `tests/host/test_glue_transport_runtime.cpp: isotp_runtime_foreign_cf_does_not_extend_receive_timeout`, `isotp_b2_empty_cf_cannot_extend_n_cr`, `isotp_b2_pending_fc_live_retry_and_clock_wrap`; `tests/host/test_isotp_core.cpp: isotp_core_a_lost_second_fc_is_TIMEOUT_FC_then_TIMEOUT_CF`; `tests/host/test_glue_isotp_spec.cpp: isotp_spec_n_cr_boundary_and_wrap_reports_once` | covered |
| ITP-RX-8 | `tests/host/test_glue_transport_runtime.cpp: isotp_switch_off_delivers_single_frames`, `isotp_listen_only_port_unaffected_by_switch_as_is`; `tests/host/test_glue_isotp_spec.cpp: isotp_spec_consumer_precedes_automation_and_view_uses_rx_buffer` | covered |
| ITP-RX-9 | `tests/host/test_glue_isotp_spec.cpp: isotp_spec_rtr_frames_are_ignored` | covered |
| ITP-RX-10 | `tests/host/test_glue_isotp_spec.cpp: isotp_spec_buffers_allocate_once_and_430_byte_paths_allocate_nothing`, `isotp_spec_yaml_message_buffer_allocates_only_in_setup` | covered |
| ITP-HLT-1 | `tests/host/test_glue_transport_runtime.cpp: isotp_switch_off_delivers_single_frames` (bus-off and not-running, both switch positions), `isotp_port_down_drops_pending_fc_no_replay_after_recovery`; `tests/host/test_glue_isotp_spec.cpp: isotp_spec_down_frames_leave_machines_counters_and_port_untouched` | covered |
| ITP-HLT-2 | `tests/host/test_glue_transport_runtime.cpp: isotp_switch_off_delivers_single_frames`, `isotp_ff_while_switch_off_no_fc_after_on`; `tests/host/test_glue_isotp_spec.cpp: isotp_spec_switch_off_fc_cannot_release_waiting_sender` | covered |
| ITP-HLT-3 | `tests/host/test_glue_transport_runtime.cpp: isotp_port_down_aborts_tx_once_and_refuses_send`, `isotp_port_down_aborts_rx_reassembly_with_port_down`, `isotp_switch_off_aborts_and_refuses_no_replay`, `isotp_switch_off_aborts_rx`, `isotp_cause_once_per_transition`, `isotp_switch_off_cause_once_per_transition`, `isotp_port_down_drops_pending_fc_no_replay_after_recovery`; `tests/host/test_isotp_core.cpp: tx_abort_with_error_only_when_busy`, `rx_abort_with_error_only_when_receiving`, `tx_abort_with_error_discards_done`, `tx_abort_with_error_replaces_failed_cause`; `tests/host/test_glue_isotp_spec.cpp: isotp_spec_down_edge_parks_both_before_callbacks_as_is`; `tests/host/test_glue_isotp_spec.cpp: isotp_spec_parked_outcome_aborted_at_down_edge` | covered |
| ITP-HLT-4 | `tests/host/test_glue_transport_runtime.cpp: isotp_port_down_refused_send_reports_once_per_request`, `isotp_port_down_reentrant_refusal_is_deferred_and_recovers`, `isotp_switch_off_reentrant_refusal_is_deferred_and_recovers`, `isotp_port_down_aborts_tx_once_and_refuses_send`; `tests/host/test_glue_isotp_spec.cpp: isotp_spec_port_down_refusal_burst`; `tests/host/test_glue_isotp_spec.cpp: isotp_spec_stale_pending_recovery_callback_offers_new_frame`; `tests/host/test_glue_isotp_spec.cpp: isotp_spec_listen_only_refuses_send_without_frame_offer` | covered |
| ITP-HLT-5 | `tests/host/test_glue_transport_runtime.cpp: isotp_resumes_after_recovery`, `isotp_switch_off_aborts_and_refuses_no_replay`, `isotp_cause_once_per_transition`, `isotp_switch_off_cause_once_per_transition`, `isotp_healthy_no_health_lines` | covered |
| ITP-HLT-6 | `tests/host/test_glue_transport_runtime.cpp: isotp_inject_frame_gate_catches_switch_off_mid_loop`, `isotp_inject_frame_refuses_down_port` | covered |
| ITP-HLT-7 | `tests/host/test_glue_transport_runtime.cpp: isotp_listen_only_port_unaffected_by_switch_as_is` | partial. **GAP (bench)**: passive multi-frame reassembly beside another tester (#142). |
| ITP-HLT-8 | `tests/host/test_glue_isotp_spec.cpp: isotp_idle_loop_is_disabled_and_ignored_frames_do_not_wake`, `isotp_idle_send_wakes_and_n_bs_still_expires_at_its_time`, `isotp_idle_single_frame_send_completes_and_sleeps`, `isotp_idle_reception_wakes_and_n_cr_still_expires_at_its_time`, `isotp_idle_parked_message_wakes_is_delivered_and_sleeps`, `isotp_idle_parked_error_wakes_is_delivered_and_sleeps`, `isotp_idle_refused_flow_control_keeps_loop_until_sent`, `isotp_idle_send_from_message_callback_keeps_loop_running`, `isotp_idle_refused_send_wakes_and_reports_port_down`, `isotp_idle_port_edges_wake_log_once_forward_and_sleep`, `isotp_idle_stays_awake_on_an_edge_the_gateway_has_not_reported` | partial. **GAP (bench)**: runtime_stats of an idle instance. |
| ITP-STAT-1 | `tests/host/test_glue_transport_runtime.cpp: isotp_b2_empty_cf_cannot_extend_n_cr` (`frames_ignored` 9), `isotp_port_down_aborts_tx_once_and_refuses_send` (1 failure, 21 refusals), `isotp_runtime_overflow_notifies_consumer_callback_counter_once`, `isotp_runtime_reports_sent_only_after_final_frame` (`messages_sent`), `isotp_switch_off_delivers_single_frames` (`messages_received`); `tests/host/test_glue_isotp_spec.cpp: isotp_spec_send_rejections_preserve_copy_and_counters`; `tests/host/test_glue_isotp_spec.cpp: isotp_spec_fc_outside_wait_changes_nothing`; `tests/host/test_glue_isotp_spec.cpp: isotp_spec_down_frames_leave_machines_counters_and_port_untouched` | covered |
| ITP-STAT-2 | `tests/host/test_glue_isotp_spec.cpp: isotp_spec_diagnostics_first_zero_then_changed_only`; `tests/isotp/test_sensor.py::test_sensor_counter_defaults_and_metadata`, `::test_sensor_codegen_attaches_only_configured_counters` | covered |
| ITP-STAT-3 | `tests/isotp/test_codegen.py::test_codegen_names_each_instance`; `tests/host/test_glue_transport_runtime.cpp: isotp_cause_once_per_transition`, `isotp_switch_off_cause_once_per_transition` (one WARN, 20 DEBUG per cycle); `tests/host/test_glue_isotp_spec.cpp: isotp_spec_transfer_warn_names_instance_and_reason`; `tests/host/test_glue_isotp_spec.cpp: isotp_spec_inflight_port_down_logs_one_warn_and_debug_failure` | covered |
| ITP-V1 | `tests/isotp/test_addressing.py::test_v1_normal_rejects_equal_identifiers`, `::test_v1_extended_rejects_equal_identifiers`, `::test_v1_normal_fixed_rejects_equal_source_and_target` | covered |
| ITP-V3 | `tests/isotp/test_addressing.py::test_v3_normal_accepts_raw_identifiers`, `::test_v3_normal_is_the_default_addressing`, `::test_v3_normal_rejects_source`, `::test_v3_normal_rejects_target`, `::test_v3_normal_requires_tx_id`, `::test_v3_normal_requires_rx_id`, `::test_v3_normal_fixed_requires_source`, `::test_v3_normal_fixed_requires_target`, `::test_v3_normal_fixed_rejects_tx_id`, `::test_v3_normal_fixed_rejects_rx_id`, `::test_v3_normal_fixed_derives_identifiers`, `::test_v3_normal_fixed_forces_extended_id`, `::test_v3_extended_requires_target_address`, `::test_v3_extended_requires_source_address`, `::test_v3_extended_accepts_separate_local_address`, `::test_v3_source_address_only_for_extended`, `::test_v3_extended_accepts_target_address`, `::test_v3_normal_rejects_target_address`, `::test_v3_normal_fixed_rejects_target_address`; `tests/isotp/test_schema.py::test_addressing_mode_accepted`, `::test_unknown_addressing_mode_rejected` | covered |
| ITP-V4 | `tests/isotp/test_schema.py::test_v4_max_message_size_accepted`, `::test_v4_max_message_size_rejected`, `::test_defaults` | covered |
| ITP-V5 | `tests/isotp/test_ring_sizing.py::test_ring_depth_sufficient_accepted`, `::test_ring_depth_insufficient_rejected`, `::test_rejection_names_both_numbers`, `::test_missing_gateway_config_is_not_an_error`, `::test_unknown_port_id_is_not_an_error`, `::test_v5_blocks_sum_over_instances_on_one_port`, `::test_v5_summed_blocks_at_the_boundary_accepted`, `::test_v5_instances_on_another_port_do_not_count`, `::test_v5_four_instances_need_the_sum_plus_margin`, `::test_v5_a_copy_of_the_instance_is_not_counted_twice`, `::test_v5_over_the_ring_ceiling_says_to_lower_or_split`, `::test_v5_within_the_ceiling_says_to_raise_the_depth`, `::test_v5_ceiling_matches_can_gateway` | covered |
| ITP-V6 | `tests/isotp/test_schema.py::test_v6_block_size_zero_rejected`, `::test_v6_block_size_accepted`, `::test_v6_block_size_above_255_rejected`, `::test_defaults` | covered |
| ITP-V8 | compile fixture `tests/components/isotp/test.esp32-c6-idf.yaml` (no decode platform; `subscribe_consumer` exists only under the define); `tests/isotp/test_codegen.py::test_codegen_subscribes_once_per_instance_with_id_and_ide` (asserts the production codegen define) | covered (compile) |
| ITP-V9 | `tests/isotp/test_addressing.py::test_v9_eleven_bit_rejects_tx_id_above_7ff`, `::test_v9_eleven_bit_rejects_rx_id_above_7ff`, `::test_v9_eleven_bit_accepts_boundary`, `::test_v9_same_values_accepted_with_extended_id`, `::test_v9_extended_addressing_also_width_checked` | covered |
| ITP-V10 | `tests/isotp/test_schema.py::test_v10_st_min_encoding`, `::test_v10_st_min_rejected`, `::test_v10_st_min_keeps_its_type_for_the_language_schema`, `::test_v10_st_min_preserves_base_validator_errors`, `::test_defaults` | covered |
| ITP-V11 | `tests/test_platform_limits.py::test_platform_rejected` (parametrized over `isotp`) | covered |
| ITP-V12 | `tests/isotp/test_schema.py::test_b2_send_static_payload_rejects_wire_limit`, `::test_b2_send_static_payload_wire_boundaries`, `::test_b2_send_static_payload_rejects_configured_capacity`, `::test_b2_send_final_validate_accepts_capacity_lambda_and_other_instance`, `::test_nested_oversized_send_keeps_path_and_precedes_listen_only_error` | covered |
| ITP-V13 | `tests/isotp/test_schema.py::test_send_on_listen_only_port_rejected`, `::test_passive_instance_on_listen_only_port_accepted`, `::test_send_on_transmitting_port_accepted`, `::test_send_for_other_instance_on_listen_only_port_accepted` | covered |
| ITP-V14 | `tests/isotp/test_schema.py::test_timeout_defaults_are_1000ms`, `::test_timeouts_overridable`, `::test_v14_zero_timeouts_rejected`, `::test_v14_one_ms_timeouts_accepted`, `::test_v14_timeout_uint32_millisecond_boundary`, `::test_v14_timeout_keeps_its_type_for_the_language_schema`; `tests/host/test_glue_isotp_spec.cpp: isotp_spec_zero_n_bs_below_config_floor_fails_in_ff_pass`, `isotp_spec_zero_stall_below_config_floor_fails_after_refusal`, `isotp_spec_zero_n_cr_below_config_floor_needs_all_cfs_before_loop` (what a C++ caller that sets 0 still gets; unreachable from YAML, not acceptance) | covered |
| ITP-V15 | `tests/isotp/test_schema.py::test_port_id_is_required`, `::test_padding_is_optional`, `::test_padding_accepts_a_byte`, `::test_padding_rejects_values_above_a_byte`, `::test_unknown_key_rejected` | covered |
| ITP-V16 | `tests/isotp/test_sensor.py::test_sensor_requires_at_least_one_counter` | covered |

## 9. Divergences and open questions

Related open issues, referenced and not re-filed: [#124](https://github.com/kipp-ing/ESPCars/issues/124)
(automations inside the drain, ITP-RX-8), [#136](https://github.com/kipp-ing/ESPCars/issues/136)
(open ESPHome-review rows for isotp/ccp), [#142](https://github.com/kipp-ing/ESPCars/issues/142)
(bench-pending isotp/ccp checks), [#64](https://github.com/kipp-ing/ESPCars/issues/64) (heap per
packet, ITP-RX-10), [#152](https://github.com/kipp-ing/ESPCars/issues/152) (frame-port interface; isotp
binds to the concrete `GatewayPort`, `isotp/isotp.h:66`), [#162](https://github.com/kipp-ing/ESPCars/issues/162)
(uds synchronous `on_error`; outside isotp, whose refusals are deferred per ITP-HLT-4).

- **D1 (documented in #184; behavior kept).** `ABORTED` is unreachable and nothing cancels an
  in-flight transfer (ITP-TX-11). The enum comment (`isotp/isotp_core.h:64` at HEAD) and the
  ESPHome page now say so.
- **D2 (documented in #184; behavior kept).** `PORT_DOWN` also reports a switch-off abort or
  refusal. The enum comment (`isotp/isotp_core.h:65` at HEAD) and the ESPHome page now name the
  switch and point to the WARN line at the down edge for the cause.
- **D4 (fixed in w10, #264).** A replacement SF or FF reports `RX_SUPERSEDED` (ITP-RX-4, ITP-RX-5).
- **D6 (documented in #184; behavior kept).** On a `listen_only` port the instance still
  reassembles multi-frame messages that another node's FC releases, and its own FCs are refused by
  `inject` with a rate-limited WARN (ITP-HLT-7). The ESPHome pages and ARCHITECTURE row (f) now say
  so.
- **D7 (fixed in S3).** The isotp compile fixture named a real vehicle make in two comments
  (`tests/components/isotp/common.yaml:26`, `:45` at `4f82d24^`), against CLAUDE.md's rule that no real vehicle name
  goes in this repo. S3 made both comments generic. `script/check_no_private_data.py` does not flag
  vehicle makes; that gap is tracked separately.
- **D10 (fixed in #184).** The `isotp/__init__.py:3-4` spec reference now points to this spec. The
  ARCHITECTURE.md §Layers line counts at the former `7dddd9b` pin are not a divergence:
  isotp's files had 623/236/216 lines there.
- **D11 (fixed in #178; bench-pending).** Completion is consumed in the same pass as the final
  acceptance, including frame 8, without offering a ninth frame; a callback's new send waits for the
  next pass. ITP-TX-8 and its host acceptance tests now require this behavior.
- **D12 (fixed in #178; bench-pending).** The down edge discards every unreported TX outcome,
  including DONE and FAILED, and reports `PORT_DOWN` once. Recovery reports neither stale success
  nor the original error; a fresh `send()` is accepted before the first UP pass. Covered by
  ITP-TX-5, ITP-TX-8 and ITP-HLT-3.
- **D13 (fixed in #178; bench-pending).** `abort(IsoTpError)` and `begin()` clear the pending offer.
  A fresh recovery callback send cannot inherit a refused SF/FF's stall timer, including when live
  `millis()` is later than the loop-start snapshot. Covered by ITP-TX-7 and ITP-HLT-4.
- **D14 (TX safety; documented in #184; behavior kept).** On a transmit-capable port with the
  switch on, any FF on `rx_id`, also one meant for another tester, makes this instance transmit CTS
  or OVFLW (ITP-TX-9). The user guide, the ESPHome page and ARCHITECTURE row (f) now say that two
  testers on one ID pair conflict.

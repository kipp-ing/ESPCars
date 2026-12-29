# `uds` — specification v1

## 1. Scope and form

- **Scope:** `components/uds/` with its `sensor` and `text_sensor` platforms and the config-time catalog
  reader `catalog.py`: transmit (§3), receive and decode (§4), scheduling and the idle loop (§5), the
  catalog loader (§6), port health and the transmit switch (§7), counters, sensors and logs (§8),
  configuration (§9). The transport below (`isotp`) is specified in [isotp-spec.md](isotp-spec.md), the
  port in [can_gateway-spec.md](can_gateway-spec.md); they appear here only where uds depends on them.
  The host tool `script/uds_catalog.py` is out of scope except where §6 needs a compiler obligation.
- **Change process:** changes go through a PR and a review round
  ([PLAN §The loop](PLAN-robustness.md#the-loop-per-work-package)). A change to required behavior needs
  Jan's approval at spec time. A PR that changes cited code or tests updates the *Source* and the §10 row.
- **Form:** each requirement is `**UDS-<AREA>-<n>**` with normative *shall* sentences, then *Acceptance*
  (observable criteria) and *Source* (file and symbol); simple rules of §6 and §9 are rows of a table, where
  refusing the violation is the acceptance. Bare symbols are in `uds/uds.cpp` or `uds/uds.h`
  (§9: `uds/__init__.py`); paths are relative to `components/` unless they name another root. IDs are
  cited in code, tests and issues and are never reused.
- The binary format is normative in [uds-catalog-format.md](uds-catalog-format.md), usage and YAML are in
  the [user guide](uds-user-guide.md) and the [ESPHome page](esphome.io/components/uds/index.mdx).

## 2. Terms and contexts

| Term | Meaning |
|---|---|
| hub | one `UdsHub`: a diagnostic client (never an ECU) with one catalog, one ECU record and one `isotp` instance |
| catalog | a `.dcat` blob, memory-mapped from a data partition or embedded in the firmware |
| catalog ready | catalog opened and ECU resolved (`UdsHub::catalog_ready`) |
| group | one request and every field decodable from its response ([format §4](uds-catalog-format.md#4-group--20-bytes)) |
| read SIDs | `0x22 0x1A 0x21 0x19 0x03 0x07 0x17`, the only SIDs that may carry SAFE_READ (`is_safe_read_sid`, `Group.safe_read` in `uds/catalog.py`) |
| SAFE_READ | group flag bit 0, set by the compiler for read SIDs: the request cannot change ECU state |
| guarded group | a group flagged `NEEDS_SESSION` or `NEEDS_SECURITY` |
| binding | one entity bound to one field element (`UdsBinding`); *polled* when `update_interval` ≠ `never` |
| in-flight slot | the hub's one request slot: a poll, an on-demand group request (`uds.read`, `uds.execute`) or a raw request (`UdsHub::InFlight`) |
| queue | FIFO of 4 on-demand group requests (`UDS_ONDEMAND_QUEUE`) plus one raw slot of 32 bytes (`UDS_MAX_REQUEST`) |
| BUSY / UNSENDABLE | results of a send attempt: isotp refused it for now (retry) / a permission, assembly or capacity refusal (drop) (`UdsHub::SendResult`) |
| P2 / P2* | response deadline / extended deadline after NRC 0x78, from the ECU record; 150 / 2000 ms when the record holds 0 (`UDS_DEFAULT_P2_MS`, `UDS_DEFAULT_P2_EXT_MS`) |
| live port state | `IsoTpProtocol::port_health()` read at that moment: `UP`, `BUS_OFF`, `NOT_RUNNING` or `TX_OFF` (switch off) ([isotp-spec §2](isotp-spec.md#2-terms-and-contexts)) |
| reported port state | up or not up as the gateway last reported it (`IsoTpProtocol::reported_port_up()`) |
| down | live port state ≠ `UP`; the hub's down or up edge is the first `loop()` pass that sees the change |

Everything uds does runs in the ESPHome main loop
([ARCHITECTURE.md §Execution contexts](ARCHITECTURE.md#execution-contexts)), except the wake timer callback:

| Context | Runs |
|---|---|
| before `App.setup()` | generated code installs the static arrays and registers the bindings |
| setup | catalog open, ECU and binding resolution, poll table, wake timer |
| loop, inside can_gateway's drain | `on_message` (validate, decode into value slots) and isotp receive errors; a finished request can fire `on_error` or `on_raw_response` here ([#124](https://github.com/kipp-ing/ESPCars/issues/124)) |
| loop, isotp `loop()` | `on_sent`; transmit errors, `PORT_DOWN` and the N_Cr timeout (`on_error`) |
| loop, `UdsHub::loop()` while enabled (UDS-SCHED-12) | in this order: port edge, deferred refusals, response deadline, at most one request, at most 8 published bindings, wake timer |
| loop, an action or a lambda | `request_read`, `request_execute`, `send_raw`, `set_enabled`, `set_polling` |
| ESP Timer task | the wake one-shot callback, which only enables the hub's loop (UDS-SCHED-11) |

Row letters (h), (i), (j), (l) refer to [ARCHITECTURE.md §TX gate matrix, CAN](ARCHITECTURE.md#can).

## 3. Transmit (UDS-TX)

TX on a vehicle bus is safety-relevant. Diagnostics transmits by definition, so the rules bound *what* can
be sent. Every request a hub can hand to isotp:

| Source | Bytes | Trigger | Gates beyond UDS-TX-1 | Row |
|---|---|---|---|---|
| poll | the group's catalog request | scheduler, **from boot**; a polled binding is the opt-in | config: SAFE_READ (UDS-U14), not guarded (UDS-U24), port not `listen_only` (UDS-U15); runtime: polling enabled (UDS-SCHED-13), SAFE_READ (UDS-TX-2), not guarded (UDS-TX-12) | (h) |
| `uds.read` | the group's catalog request | action | config: SAFE_READ (UDS-U10), UDS-U15, UDS-U24; runtime: SAFE_READ (UDS-TX-2) and unguarded (UDS-TX-12), at the action and at send | (i) |
| `uds.execute` | the group's catalog request, any unguarded group of the ECU | action | config: UDS-U11, UDS-U15, UDS-U24; runtime: `allow_active_services` and not guarded, at the action and at send | (j) |
| `uds.raw` | 1–32 arbitrary bytes, not checked against the catalog | action, static or lambda | config: UDS-U11, UDS-U15; runtime: `allow_active_services` at the action and at send | (j) |

The hub sends nothing else: no TesterPresent, DiagnosticSessionControl or SecurityAccess of its own and no
retransmission of a request isotp accepted. isotp's flow control for the response is isotp row (f). C++
lambdas reach the same methods without the config gates (row (l)); `isotp.send` and `can_gateway.send`
bypass every uds gate ([ARCHITECTURE.md §TX gate matrix](ARCHITECTURE.md#can)).

**UDS-TX-1** The hub shall hand bytes to isotp only through `send_request_`, the only caller of
`isotp_->send`, reached only from `issue_next_`. `loop()` shall call `issue_next_` only when the live port
state is `UP`, the port is not `listen_only`, the catalog is ready, nothing is in flight and the hub is
enabled.
*Acceptance:* `components/uds/` holds one `isotp_->send` call; with any of the five conditions false no
send attempt is made.
*Source:* `UdsHub::loop`, `UdsHub::issue_next_`, `UdsHub::send_request_`, `IsoTpProtocol::can_transmit`.
*Rationale:* one choke point makes the gates below complete for every request.

**UDS-TX-2** At catalog load the hub shall check the stored SAFE_READ bit of every group against the read
SIDs; a bit set on any other SID shall reject the whole catalog (UDS-CAT-11) with a WARN naming the group.
`request_read` shall refuse a group without SAFE_READ before queueing. A poll or `uds.read` request shall
be UNSENDABLE unless the flashed catalog's group carries SAFE_READ. `allow_active_services` shall not
change any of this.
*Acceptance:* a poll lacking the bit is suspended with one error and no send attempt, also with active
services allowed; valid-CRC mini blobs with a forged bit on 0x2E or 0x31 neither poll nor accept `uds.read`.
*Source:* `UdsHub::open_catalog_`, `UdsHub::send_request_`, `UdsHub::request_read`, `is_safe_read_sid` in
`uds/uds_proto.h`.
*Rationale:* polls and `uds.read` can run unattended, and the catalog is flashed separately from the
firmware, so neither the config check nor a valid CRC proves the flag.

**UDS-TX-3** `uds.execute` and `uds.raw` shall be refused at the action and again at send unless the hub was
compiled with `allow_active_services: true`.
*Acceptance:* with the flag false, `request_execute` and `send_raw` return false and no send attempt follows.
*Source:* `UdsHub::request_execute`, `UdsHub::send_raw`, `UdsHub::send_request_`, `allow_active_services_`.

**UDS-TX-4** A group request shall be UNSENDABLE when its group index lies outside the resolved ECU's group
range or outside the catalog.
*Acceptance:* `send_group_` of an index outside `[group_first, group_first + group_count)` makes no send
attempt and raises one `on_error`.
*Source:* `UdsHub::send_group_`, `UdsHub::send_request_`.

**UDS-TX-5** The bytes of a group request shall be the catalog's request bytes, unchanged. A request that is
empty, wider than the 32-byte buffer, outside the request pool, or whose first byte is not the group's `sid`
shall be UNSENDABLE.
*Acceptance:* the bytes isotp receives equal the catalog's request bytes; each refusal case yields no send
attempt.
*Source:* `UdsHub::send_group_`, `build_request` in `uds/uds_proto.h`, `Catalog::request_bytes` in
`uds/uds_catalog.h`.

**UDS-TX-6** Every request shall be checked at send, also when the action already checked it, and be
UNSENDABLE for one of these reasons, each logged as WARN, setting the component warning and raising one
`on_error`:

| Reason at send | `on_error` text, each followed by `; request refused, no transmission` |
|---|---|
| group outside the catalog (UDS-TX-4) | `group index outside catalog` |
| request cannot be built (UDS-TX-5) | `request cannot be assembled` |
| group outside the ECU (UDS-TX-4) | `group outside resolved ECU` |
| guarded group (UDS-TX-12), raised on the next pass | `group requires session or security access` |
| poll or `uds.read` without SAFE_READ (UDS-TX-2) | `group is not SAFE_READ` |
| `uds.execute`, `uds.raw` without the flag (UDS-TX-3) | `active services disabled` |
| longer than isotp's `max_message_size` | `request exceeds isotp max_message_size` |

An UNSENDABLE poll shall suspend its group (UDS-SCHED-8) and publish its bindings unavailable. An UNSENDABLE
queued request shall be dropped. Other groups shall keep being polled.
*Acceptance:* a 9-byte group on an 8-byte transport is suspended once with one error and zero attempts, and
the next group still sends; an oversized queued request does not starve the next one.
*Source:* `UdsHub::issue_next_`, `UdsHub::issue_poll_`, `UdsHub::send_group_`, `UdsHub::send_request_`.
*Rationale:* such a refusal is as true on the next pass, so a retry would log on every pass.

**UDS-TX-7** An isotp refusal while the port can transmit (transfer in flight) shall be BUSY: the identical
request shall be offered again on a later pass with no `on_error`, counter, backoff or failure count.
*Acceptance:* with isotp busy for one pass the poll is sent on the next pass, `requests_sent` is 1, no error,
no suspension; a busy queued `uds.read` stays at the head of the queue and a busy raw request stays pending,
and each is later sent byte-identical.
*Source:* `UdsHub::issue_next_`, `UdsHub::issue_poll_`, `UdsHub::send_request_`,
`GroupScheduler::cancel_in_flight`.

**UDS-TX-8** Once isotp accepted a request the hub shall not send it again: a timed-out or failed on-demand
or raw request is dropped, a failed poll is asked again only when the scheduler next selects it (UDS-SCHED-6).
*Acceptance:* after an on-demand or raw timeout `requests_sent` grows only by the next scheduled poll; a
polled timeout is reissued at 2× and then 4× the interval, not before.
*Source:* `UdsHub::loop`, `UdsHub::issue_next_`, `UdsHub::fail_in_flight_`.

**UDS-TX-9** The queue shall hold at most 4 group requests and 1 raw request. An action shall be refused at
the first matching row, checked in this order: it returns false, queues nothing and causes no transmission.
The `on_error` of a refusal shall be raised once, from the next `loop()` pass and never from inside the
action, so an `on_error` automation that retries gets one notification per pass at callback depth 1.

| Refused when | Actions | Log | `on_error` text | Sets the warning |
|---|---|---|---|---|
| live port state not `UP` (UDS-HLT-3) | all | DEBUG | `CAN port down; request refused, no transmission` | no (the down edge does) |
| port is `listen_only` | all | DEBUG | `CAN port listen-only; request refused, no transmission` | no |
| hub disabled (UDS-TX-10) | all | WARN | none | no |
| catalog not ready (UDS-TX-11) | all | WARN on the next pass | `catalog or ECU unavailable; request refused, no transmission` | yes |
| `allow_active_services` false (UDS-TX-3) | execute, raw | WARN | none | no |
| group not in the flashed catalog's ECU | read, execute | WARN | `group not in the flashed catalog; request refused, no transmission` | no |
| guarded group (UDS-TX-12) | read, execute | WARN | `group requires session or security access; request refused, no transmission` | yes |
| group without SAFE_READ (UDS-TX-2) | read | WARN | none | no |
| 4 group requests queued | read, execute | WARN | `on-demand queue full; request dropped, no transmission` | no |
| raw payload null or outside 1–32 bytes | raw | WARN | `raw request outside 1..32 bytes; request refused, no transmission` | no |
| raw longer than isotp's `max_message_size` | raw | WARN | `raw request exceeds isotp max_message_size; request refused, no transmission` | yes |
| a raw request is already queued | raw | WARN | `a raw request is already queued; request refused, no transmission` | no |

*Acceptance:* a fifth `uds.read` before the queue drains and a second `uds.raw` while one is queued return
false and are never sent; every row yields its listed log, error and warning, with zero send attempts for the
refused request.
*Source:* `UdsHub::request_read`, `UdsHub::request_execute`, `UdsHub::send_raw`, `UdsHub::check_port_`,
`UdsHub::check_ready_`, `UdsHub::check_group_access_`, `UdsHub::enqueue_`, `defer_action_refusal_`,
`ACTION_REFUSAL_WHAT`.

**UDS-TX-10** `set_enabled(false)` shall stop all new requests, clear the queue with one WARN giving the
dropped count, and let a request already in flight finish. Neither the drop nor a refusal because the hub is
disabled shall raise `on_error`. Re-enabling shall resume polling if its scheduler is enabled
(UDS-SCHED-13). Dropped actions shall not be replayed. A hub is enabled at boot.
*Acceptance:* with all three action kinds queued, disabling logs one drop WARN for 3; then all three are
refused with three WARNs and no `on_error`; no attempt for 10 s while disabled, only a scheduled poll after
re-enable; an in-flight response still decodes.
*Source:* `UdsHub::set_enabled`, `UdsHub::check_ready_`, `UdsHub::loop`, `UdsSetEnabledAction`.

**UDS-TX-11** A hub whose catalog does not open or whose ECU does not resolve shall never transmit: setup
shall publish every binding unavailable and set an error status. Its loop shall still run to deliver port
edges and action refusals.
*Acceptance:* missing-catalog and unknown-ECU hubs refuse read, execute and raw with zero send attempts,
error status and NaN entities; a retrying `on_error` gets one notification per pass for 20 passes.
*Source:* `UdsHub::setup`, `UdsHub::loop`, `UdsHub::check_ready_`.
*Rationale:* a missing or stale catalog must read as "no data", never as a decode of unknown bytes.

**UDS-TX-12** The hub shall refuse every guarded group, for polls, `uds.read` and `uds.execute`, also with
`allow_active_services: true`, and shall emit no session, TesterPresent or SecurityAccess request of its own.
The group's security level does not unlock it.
*Acceptance:* each of the two flags independently refuses read, execute and polling with zero send attempts
and an `on_error`; an unsendable poll suspends once.
*Source:* `UdsHub::check_group_access_`, `UdsHub::send_request_`, `GROUP_FLAG_NEEDS_SESSION` and
`GROUP_FLAG_NEEDS_SECURITY` in `uds/uds_catalog.h`.
*Rationale:* no session or security step exists, so the ECU could only refuse such a request.

## 4. Receive and decode (UDS-RX)

**UDS-RX-1** `on_message` shall count a foreign response and change nothing else if the slot is idle
or the CAN port has yet to accept the first frame of the request (ITP-TX-12). Once the first frame is
accepted, normal response handling applies, including before `on_sent`.
*Acceptance:* with the slot idle, a positive response increments `foreign_responses` only. With the
first frame held by backpressure, a matching positive response and NRC 0x78 each count as foreign for a
poll, a read and a raw request. The slot stays in flight, with no raw callback. After first-frame
acceptance, a matching positive response can complete the request before `on_sent`, and an NRC 0x78
can arm P2* before `on_sent`.
*Source:* `UdsHub::on_message`, `IsoTpProtocol::tx_started`.

**UDS-RX-2** A response shall be classified by the first matching row:

| Response | Verdict |
|---|---|
| `7F`, shorter than 3 bytes | TOO_SHORT |
| `7F <other SID>` | NOT_OURS |
| `7F <our SID> <NRC>` | NEGATIVE (UDS-RX-4) |
| first byte ≠ SID + 0x40 | NOT_OURS |
| shorter than `1 + echo_len` | TOO_SHORT |
| echo bytes differ from the request | NOT_OURS |
| shorter than the group's `resp_min_len` | PARTIAL |
| else | ACCEPT |

`echo_len` shall be 2 for SID 0x22, 1 for 0x1A, 0x21 and 0x19, and 0 for every other SID, capped at
`req_len − 1`. A raw request has no `resp_min_len` and never yields PARTIAL.
*Acceptance:* the host vectors for each branch yield the listed verdict; a stale DID echo is NOT_OURS.
*Source:* `classify_response` and `echo_len` in `uds/uds_proto.h`, `UdsHub::on_message`.
*Rationale:* without the echo a stale answer to the previous request looks fresh; an invented echo rule for
other SIDs would reject real ECUs, so for them (0x03, 0x07, 0x17 included) only the SID guards the response.

**UDS-RX-3** NOT_OURS shall increment `foreign_responses` and TOO_SHORT `short_responses`; neither shall
complete the request, clear the warning or touch the deadline.
*Acceptance:* a foreign answer while waiting leaves the warning set and the later real answer still completes
the request; a foreign answer 100 ms after `on_sent` leaves the timeout at P2, for a poll, an on-demand and a
raw request.
*Source:* `UdsHub::on_message`.

**UDS-RX-4** Every NEGATIVE verdict shall increment `negative_responses`, set `last_nrc` and be handled by
its class:

| NRC | Class | Handling |
|---|---|---|
| `0x78` | PENDING | keep waiting (UDS-RX-5) |
| `0x31` | UNSUPPORTED | permanent (UDS-RX-6) |
| `0x33`, `0x35` | DENIED | permanent (UDS-RX-6) |
| `0x21`, `0x22` | BUSY | failure (UDS-RX-7) |
| any other | OTHER | failure (UDS-RX-7) |

*Acceptance:* each NRC of the table classifies as listed.
*Source:* `classify_nrc` in `uds/uds_proto.h`, `UdsHub::on_message`, `UdsHub::handle_negative_`.

**UDS-RX-5** NRC 0x78 shall re-arm the deadline to now + P2* and keep waiting, at most 5 times per request
(`UDS_MAX_PENDING`); the 6th shall fail the request with `on_error` `too many 'response pending' answers`.
*Acceptance:* after a 0x78 at t there is no timeout before t + P2* and one at t + P2*, for a poll, an
on-demand and a raw request, also when a foreign reassembly ends in between; six 0x78 produce one `on_error`
with NRC 0x78.
*Source:* `UdsHub::handle_negative_`, `GroupScheduler::extend_deadline`.
*Rationale:* one slot serves all groups, so an ECU that only answers 0x78 would stop every other poll.

**UDS-RX-6** An UNSUPPORTED or DENIED answer to a group request shall publish the group's bindings
unavailable and raise `on_error` `group unsupported` with the NRC. For a poll it shall also suspend the group
(UDS-SCHED-8) and count `groups_suspended`; an on-demand request suspends nothing. For a raw request it shall
log a WARN with the NRC and raise `raw request: negative response` with the NRC, and touch no group.
*Acceptance:* a polled 0x31 sets the warning, raises one error and the group is never polled again.
*Source:* `UdsHub::suspend_in_flight_`.

**UDS-RX-7** A BUSY or OTHER answer shall fail the request with `on_error` `negative response` and the NRC;
for a poll it counts a scheduler failure (UDS-SCHED-6, UDS-SCHED-7).
*Acceptance:* a polled `7F 22 21` sets the warning and raises exactly one error.
*Source:* `UdsHub::handle_negative_`, `UdsHub::fail_in_flight_`.

**UDS-RX-8** ACCEPT and PARTIAL shall both be a success: increment `responses_accepted` (PARTIAL also
`partial_responses`), clear the component warning, decode a group response into its bindings, report success
to the scheduler and free the slot. A positive raw response shall be logged at DEBUG and delivered
through `on_raw_response` (UDS-RX-17) without decoding.
*Acceptance:* after failures one accepted answer clears the warning; a 0x78 or a foreign answer does not.
*Source:* `UdsHub::on_message`.
*Rationale:* an ECU that answers fewer array elements than its database declares is ordinary; rejecting the
short response would make every element of a healthy unit unavailable.

**UDS-RX-9** The response deadline shall be P2 after isotp reports the request completely sent (`on_sent`).
Before that, isotp's timers bound the slot unless a matching NRC 0x78 has already armed P2* (UDS-RX-5).
`on_sent` shall preserve that P2* deadline. While isotp is receiving, each loop pass shall keep the
later of the current deadline and now + P2. On expiry the request shall fail, count one `timeouts` and raise
`response timeout` (poll, which also counts a scheduler failure) or `response timeout (on demand)`
(on-demand, raw).
*Acceptance:* with P2 150 ms, a request accepted at 0 and fully sent at 500 times out at 650, not at 649; a
reception from 49 to 500 extends the deadline; both survive the `millis()` wrap.
*Source:* `UdsHub::loop`, `UdsHub::on_sent`, `sched_slide_deadline`, `GroupScheduler::arm_deadline`,
`GroupScheduler::slide_deadline`, `GroupScheduler::poll`.
*Rationale:* P2 bounds the start of the response (ISO 14229), so a paced multi-block answer may outlast it;
N_Cr ends a broken reception, so the deadline cannot slide forever.

**UDS-RX-10** An isotp error shall be handled as follows:

| Error | Handling |
|---|---|
| `PORT_DOWN` | abort the request (UDS-HLT-2) |
| `RX_SUPERSEDED` | none: the replacement may be our response |
| `TIMEOUT_FC`, `OVERFLOW_REMOTE`, `TX_STALLED` before `on_sent` | fail the request at once with `transport error` (nrc 0) |
| the same after `on_sent` | none: it belongs to another sender on this instance |
| any other (N_Cr, sequence, overflow) | does not fail the request, P2 decides; if seen after `on_sent` it is latched for this request, and a timeout then reads `response timeout after transport error (<cause>)` |

With nothing in flight only `PORT_DOWN` is looked at, and it finds nothing to abort. isotp logs every error
itself; uds adds a DEBUG line for one it did not attribute.
*Acceptance:* a `TIMEOUT_FC` while sending sets the warning, raises one error, counts no timeout, and the poll
is reissued at 2× the interval; N_Cr, sequence and overflow errors, and a `TIMEOUT_FC` after `on_sent`, raise
nothing and the real answer is still accepted; a timeout after a wrong sequence names it, and the next
request times out with the plain reason.
*Source:* `UdsHub::on_error`, `UdsHub::timeout_reason_`.
*Rationale:* isotp has one `rx_id`, so a broken reception may be another tester's.

**UDS-RX-11** A numeric field shall be extracted per
[format §5.1](uds-catalog-format.md#51-extraction--normative-algorithm): element `k` at
`bit_pos + k · repeat_stride`, MSB first across bytes, then BYTESWAP over `ceil(bit_size / 8)` bytes, then
sign extension for SIGNED, for `bit_size` 1–64. A field not fully inside the response shall not be read and
is not available.
*Acceptance:* the hand-computed and the 64-bit spec vectors decode exactly; every width 1–64 round-trips; a
field past the response end returns false.
*Source:* `extract_raw_bits` and `extract_raw` in `uds/uds_decode.h`.

**UDS-RX-12** ASCII and HEXDUMP fields shall require a byte-aligned position and size. ASCII copies the bytes
and NUL-terminates, HEXDUMP renders uppercase hex pairs. A misaligned, uncovered or over-capacity field is not
available.
*Acceptance:* an unaligned HEXDUMP field yields 0 characters; `0xAB 0x0C` renders `AB0C`.
*Source:* `field_bytes`, `extract_ascii` and `extract_hexdump` in `uds/uds_decode.h`.

**UDS-RX-13** Scale rows shall be tried in table order and the first row whose `[low, high]` contains the raw
value wins: INVALID → not available (a row text is kept), TEXT → text, else `raw · factor + offset`. No
matching row → not available; no rows → the raw value; an unsigned raw above `INT64_MAX` matches no row.
*Acceptance:* sentinel, enum, first-match, no-match, INVALID-without-text, passthrough and negative-bound
vectors decode as listed.
*Source:* `evaluate_scales` and `decode_numeric` in `uds/uds_decode.h`.

**UDS-RX-14** On a PARTIAL response only covered bindings shall be decoded. An uncovered binding shall be
published unavailable and count `fields_uncovered` once per episode (until it decodes again), and log one WARN
with its name once per run.
*Acceptance:* two PARTIAL answers that both miss a field publish it unavailable once, count once, log once.
*Source:* `UdsHub::decode_group_`, `UdsHub::note_uncovered_`, `field_covered` in `uds/uds_decode.h`.

**UDS-RX-15** A text binding shall publish the ASCII or HEXDUMP text or the text of the matched scale row,
also of an INVALID row. With no text it shall publish `""` and count `decode_unmatched`. A covered numeric
binding that is not available shall publish NaN and count `decode_unmatched`.
*Acceptance:* no matching row publishes `""` and counts one; an INVALID row with text publishes that text and
leaves `decode_unmatched` unchanged.
*Source:* `UdsHub::decode_text_`, `UdsHub::decode_group_`, `UdsHub::publish_dirty_`.

**UDS-RX-16** `on_message` shall publish no entity state. `loop()` shall publish at most 8 bindings per pass
(`UDS_PUBLISH_PER_LOOP`) in the order they became dirty, a sensor as value or NaN, a text sensor as text or
`""`, and fire `on_value` once per published binding. A pass that leaves dirty bindings shall request one loop
wake. A binding marked again before it is published shall only take the new value.
*Acceptance:* a response marking 20 bindings publishes 8, 8, 4 over three passes and none from inside
`on_message`, with one wake after each of the first two; bindings of another group are untouched on success
and on group failure.
*Source:* `UdsHub::on_message`, `UdsHub::mark_dirty_`, `UdsHub::publish_dirty_`, `UdsHub::binding_range_`.
*Rationale:* one wide response would otherwise push dozens of states through the API from inside the
gateway's drain.

**UDS-RX-17** The hub shall fire `on_raw_response` once for a matching final positive or negative raw answer,
after freeing the in-flight slot. The existing negative `on_error` shall still run. Pending (0x78), foreign
or incomplete answers, timeouts, port-down aborts and answers to group requests shall never fire this trigger.
The argument shall be an ISO-TP `MessageView` (`x.data`, `x.size`) of the complete payload, valid until the
automation first returns. Queueing a request or changing either switch from the callback shall preserve that
payload for the duration of the callback.
*Acceptance:* a full-size positive response arrives byte-for-byte, and the callback can queue another raw
request and toggle both switches. Negative replies in both failure classes deliver all their bytes plus the
existing error. Positive polls, negative on-demand answers, pending answers including the 6th, foreign
answers, timeouts and port-down aborts produce no raw response event.
*Source:* `UdsHub::on_message`, `UdsHub::handle_negative_`, `UdsHub::add_on_raw_response_callback`.

## 5. Scheduling and the idle loop (UDS-SCHED)

**UDS-SCHED-1** Polling shall be per group: one poll-table entry per resolved polled group, with the smallest
`update_interval` of that group's polled bindings. `never` and unresolved bindings add no entry. A full table
shall log a WARN and leave the group unpolled.
*Acceptance:* three bindings of one group at 10 s, 20 s and `never` give one entry of 10 s.
*Source:* `UdsHub::build_poll_table_`, `GroupScheduler::add`.

**UDS-SCHED-2** A new entry shall be due at setup. A successful poll shall advance its previous due time by
one interval; if the result is more than one interval in the past, the next due time shall be now + one
interval instead, so missed polls are not replayed.
*Acceptance:* a response delayed within the interval preserves the poll phase; a later one postpones the next
poll to one interval after the response, also across the clock wrap.
*Source:* `GroupScheduler::add`, `GroupScheduler::on_success`.

**UDS-SCHED-3** One request shall be in flight per hub. A queued raw request shall take priority over the
on-demand FIFO, and both shall take priority over a poll until one such request has been sent. One due
poll shall then go before the next queued request. With no poll due the next queued request shall send
without delay. A BUSY result shall retain the poll or action turn. A BUSY raw request keeps its pending
slot and a BUSY read or execute request stays at the FIFO head. A raw request queued before the next
action attempt takes priority over that head. The scheduler shall select the most overdue non-suspended
polled group, lowest slot on ties.
*Acceptance:* with a raw request, two reads and a due poll pending, the wire order is raw, poll, read 1,
read 2. Under continuous on-demand load every polled group is served, and at most one poll precedes the
next queued read. A poll that gets BUSY goes ahead of a read queued before retry. A raw request queued
before retry of a BUSY read goes first and leaves the read queued.
*Source:* `UdsHub::issue_next_`, `UdsHub::issue_poll_`, `GroupScheduler::next`.

**UDS-SCHED-4** All due and deadline comparisons shall be modular (`now − due < 2^31`), and an interval
≥ 2^31 ms shall be refused at `add`.
*Acceptance:* ordering and deadlines hold across the 32-bit `millis()` wrap.
*Source:* `sched_time_reached`, `GroupScheduler::add`, `GroupScheduler::next`.

**UDS-SCHED-5** A successful poll shall reset the failure count and the backoff and clear the unavailable flag.
*Acceptance:* after failures, one success restores the plain interval.
*Source:* `GroupScheduler::on_success`.

**UDS-SCHED-6** A failed poll shall be due again at now + backoff. The backoff starts at twice the interval
(at least 2 ms), doubles with each further failure, and is 60 s once the value to double exceeds 30 s
(`SCHED_BACKOFF_CAP_MS`).
*Acceptance:* with a 1 s interval the retries are at +2, +4, +8, +16, +32, +60, +60 s.
*Source:* `GroupScheduler::on_failure`.
*Rationale:* the cap is kept on purpose, although a failing group with an interval above 60 s is then retried
sooner than its interval, and one between 30 s and 60 s later.

**UDS-SCHED-7** The failure that reaches `max_consecutive_failures` shall publish the group's bindings
unavailable, exactly once. Polling shall continue backed off, and the next success shall publish real values.
An accepted on-demand response for the group shall clear the unavailable flag and the failure count but keep
the next due time and the backoff.
*Acceptance:* with threshold 3, the third failure signals once and the fourth does not.
*Source:* `GroupScheduler::on_failure`, `GroupScheduler::on_ondemand_success`, `UdsHub::fail_in_flight_`,
`UdsHub::loop`.

**UDS-SCHED-8** A suspended group shall never be polled again in this run. `uds.read` and `uds.execute` of it
stay possible and do not resume polling.
*Acceptance:* after `suspend`, `next` never returns the slot however much time passes.
*Source:* `GroupScheduler::next`, `GroupScheduler::suspend`.
*Rationale:* polling an identifier the ECU does not implement forever is a nuisance on the bus.

**UDS-SCHED-9** Releasing a slot without a verdict (isotp BUSY, port down) shall change no failure count,
backoff or due time.
*Acceptance:* the same group is selected on the next pass with an unchanged entry.
*Source:* `GroupScheduler::cancel_in_flight`, `UdsHub::issue_poll_`, `UdsHub::abort_port_down_`.

**UDS-SCHED-10** A silent ECU shall fail only the group it was asked for; other groups shall keep being polled.
*Acceptance:* one group that never answers does not stop another from completing.
*Source:* `GroupScheduler::poll`, `UdsHub::loop`.

**UDS-SCHED-11** A hub with polled groups shall create a one-shot wake timer in setup and set it at the end of
each pass to its *target*:

| Hub (enabled, catalog ready, live port state `UP`) | Target |
|---|---|
| idle, polling enabled, port not `listen_only` | the earliest due time of a non-suspended group |
| waiting for a response | the active P2 or P2* deadline |
| otherwise, or any of the three conditions false | none, timer stopped |

An unchanged future target shall keep its arm. A target already due shall wake the main loop directly, unless
the send attempt of that pass was BUSY. The timer callback shall only enable the hub's loop with the
any-context form, which also wakes the main loop. A create or arm failure shall log one WARN and leave the hub
polling its schedule in the normal loop for the rest of the run.

An enabled hub shall also request one loop wake from each isotp callback that accepts a full or partial
response, handles a negative response, arms P2 after a send, or ends the request after a transport error or
port loss; a port-down abort by the hub's own loop shall not. The hub shall not depend on component loop order.
*Acceptance:* a 1 ms poll interval and an active P2 deadline wake the loop before its next periodic pass; a
response delivered after the hub's pass requests another pass; a due poll under isotp backpressure causes no
immediate wake; an in-flight request on a disabled hub still completes or times out.
*Source:* `UdsHub::setup`, `UdsHub::update_wake_timer_`, `UdsHub::stop_wake_timer_`,
`UdsHub::wake_after_callback_`, `GroupScheduler::next_due`.
*Rationale:* ESPHome's `Application::disable_component_loop_()` swaps the disabled component with the last
active one, so the gateway drain can run after the hub in the same pass.

**UDS-SCHED-12** `loop()` shall end in `disable_loop()` exactly when none of these holds:

- a request is in flight or queued, or a deferred refusal is waiting;
- a binding is waiting to be published;
- the port state the hub's edge detector last saw, or the live port state read at the end of the pass, differs
  (up or not up) from the reported port state;
- there is a wake target the hub must watch itself: it is already due (also after BUSY), there is no usable
  timer, or the one-shot has fired before `millis()` reached the target.

The loop shall be enabled again by an accepted action, a refusal with a deferred `on_error`, a change of
`set_enabled` or `set_polling`, the port edge isotp forwards, the wake timer, and every isotp callback that can change the
request in flight. Schedule, deadlines, callbacks and logs shall be the same as with a loop that always runs.
*Acceptance:* a hub between two polls, a disabled hub and a hub without a catalog are disabled; each wake
source re-enables; P2 expires on the same millisecond; a switch that goes off and on again between two gateway
passes neither loses the edge nor stops polling.
*Source:* `UdsHub::loop`, `UdsHub::has_work_`, `UdsHub::update_wake_timer_`, `wake_`, `on_port_health_edge`.
*Rationale:* the gateway wakes the hub only on edges it reports. The live state counts because the TX switch
can change after `loop()` sampled the port: the pass then arms no timer, and no edge would ever come.

**UDS-SCHED-13** Polling shall be enabled at boot. `set_polling(false)` shall stop new scheduled polls,
cancel the poll wake target and clear the poll turn. Queued and new actions shall still run under the existing
gates, and neither switch shall change the other. A poll in flight shall complete or time out at its ordinary
deadline. While paused, time remaining until a poll or backoff retry shall be frozen. On resume, any already
due entry shall be due at the resume time. Successful polls after resume advance their due times
using the normal phase and catch-up rule (UDS-SCHED-2).
*Acceptance:* a paused idle hub sleeps with no armed timer, even after its old due time passes. Re-enabling
restores the remaining time and skips polls missed during the pause. A delayed successful poll after resume
uses the same catch-up rule as any other poll. A response and P2 timeout still work while paused. A real
failure keeps its backoff on resume. Raw, read and execute can send during the pause and earn no poll turn.
With the master switch off no new requests send even if polling is enabled.
*Source:* `UdsHub::set_polling`, `UdsHub::issue_next_`, `UdsHub::update_wake_timer_`,
`GroupScheduler::pause`, `GroupScheduler::resume`, `GroupScheduler::on_success`,
`GroupScheduler::on_failure`.

## 6. Catalog loader (UDS-CAT)

The [format document](uds-catalog-format.md) is normative. Each ID below is one reader rule of it that code
enforces, plus two compiler obligations. "Both readers" are `Catalog::open` in `uds/uds_catalog.h` (device)
and `read_catalog` in `uds/catalog.py` (config time and compiler; stricter, it also validates every record).

UDS-CAT-1 to UDS-CAT-5 are the open checks of
[format §2](uds-catalog-format.md#2-header--64-bytes-at-offset-0), in that order. *Source:* `Catalog::open` with
`Catalog::table_ok`, `Catalog::range_ok` and `crc32_ieee`; `read_catalog` with `check_table`.

| ID | Both readers shall refuse | Acceptance beyond the refusal |
|---|---|---|
| **UDS-CAT-1** | a magic other than `ESPDCAT\0` or a `format_version` ≠ 1 | |
| **UDS-CAT-2** | `total_size` outside `[0x50, mapped size]` | a mapping larger than `total_size` opens |
| **UDS-CAT-3** | a non-empty table that is not 4-aligned or not inside `[0x50, total_size)` | an empty table opens whatever its offset |
| **UDS-CAT-4** | a non-empty pool outside `[0x50, total_size)`; a string pool that is empty or not NUL at its first and last byte | |
| **UDS-CAT-5** | a CRC-32 (IEEE) over `[64, total_size)` that differs from the header | `crc32("123456789")` = `0xCBF43926` |

**UDS-CAT-6** The device reader shall never read outside the mapped region: record accessors bounds-check
their index, `request_bytes` refuses a range outside the request pool, and a blob truncated at any length is
refused without a fault.
*Acceptance:* the every-length truncation fuzz under ASan/UBSan passes; out-of-range indices return false.
*Source:* `Catalog::open`, `Catalog::ecu`, `Catalog::group`, `Catalog::field`, `Catalog::scale`,
`Catalog::request_bytes`, `Catalog::string`.

**UDS-CAT-7** Readers shall not reject a blob for non-zero reserved fields or unknown flag bits
([§1](uds-catalog-format.md#1-conventions), [§9](uds-catalog-format.md#9-versioning)).
*Acceptance:* reserved header words and an undefined header flag still open; the Python reader ignores an
unknown index kind.
*Source:* `Catalog::open`, `read_catalog`.

**UDS-CAT-8** Name lookup shall binary-search the hash index, walk equal hashes, and resolve only an entry of
the asked kind whose own name equals the query and whose target is in range (for groups: in the selected ECU's
range); anything else is a miss ([§7](uds-catalog-format.md#7-name-index--12-bytes-per-entry)).
*Acceptance:* a forged FNV collision misses; an alias resolves to its merged group; an out-of-range target
misses; two ECUs with equal group names resolve each to its own group.
*Source:* `Catalog::find`, `UdsHub::find_group_`.

**UDS-CAT-9** String refs shall be pool-relative; ref 0 and, on the device, an out-of-pool ref shall read
as `""`.
*Acceptance:* both refs return `""`; an index entry with `name_ref` 0 never matches a non-empty query.
*Source:* `Catalog::string`.

**UDS-CAT-10** A group whose `sid` differs from its first request byte shall not be used: the Python reader
refuses the blob, the device refuses to build the request (UDS-TX-5).
*Acceptance:* both refuse a group with `sid` 0x22 and request `2E …`.
*Source:* `read_catalog`, `build_request`.

**UDS-CAT-11** A catalog that fails any check, or an ECU that does not resolve (`ecu:` not found; no `ecu:` and
not exactly one ECU), shall leave the hub inert (UDS-TX-11), with the reason in the setup ERROR and in
`dump_config`.
*Acceptance:* a corrupt embedded blob gives an inert hub with error status, NaN entities and no send attempt.
*Source:* `UdsHub::setup`, `UdsHub::open_catalog_`, `UdsHub::resolve_ecu_`, `UdsHub::dump_config`.

**UDS-CAT-12** A flashed catalog whose CRC differs from the one recorded at `esphome config` shall be used if
it passes the device checks, with one WARN at setup and in `dump_config`. Bindings shall be resolved by name.
A name that no longer resolves, an element beyond `repeat_count`, a field kind that does not fit the entity
(numeric against ASCII, HEXDUMP or enum) or a text too wide for the 64-byte slot with its NUL shall leave the
entity unavailable and unpolled, with one WARN at setup.
*Acceptance:* a different-CRC catalog opens and polls; missing and incompatible bindings publish NaN or empty
text and add no poll entry.
*Source:* `UdsHub::setup`, `UdsHub::resolve_binding_`, `UdsHub::dump_config`.
*Rationale:* the catalog may legitimately be newer than the firmware; an index would silently name another
field.

**UDS-CAT-13** The compiler shall refuse a group whose field names cannot be made distinct
([§5.1a](uds-catalog-format.md#51a-field-names-are-unique-within-a-group--the-compilers-obligation)).
*Acceptance:* duplicate names in one group raise; equal names in two groups are fine.
*Source:* `_check_limits` in `uds/catalog.py`.

**UDS-CAT-14** The compiler shall refuse every breach of the
[§8 limits](uds-catalog-format.md#8-limits-and-what-the-compiler-must-enforce) and the field geometry rules:
at most 65534 records per table and 255 scale rows per field, `bit_size` 1–64 (blocks 8–248, byte-aligned), bit
end ≤ 65535, `req_len` 1–255, fields in bit order, array stride ≥ size, security level ≤ 15.
*Acceptance:* each breach raises `LimitError`.
*Source:* `_check_limits` in `uds/catalog.py`.

## 7. Port health and the transmit switch (UDS-HLT)

**UDS-HLT-1** The hub shall detect a change of the port state (up or not up) on the first loop pass that sees
it and log it once per transition: WARN `CAN port <cause>` naming bus-off, not running or transmit switched
off, and INFO `CAN port recovered`. A healthy port shall log no health line.
*Acceptance:* over repeated down/up cycles, one WARN and one recovery line per cycle.
*Source:* `UdsHub::loop`, `HealthWatch` in `can_gateway/gateway_core.h`.

**UDS-HLT-2** On a down edge the hub shall, before any user callback, empty the queue; then abort the in-flight
request without a scheduler verdict (UDS-SCHED-9), raise one `on_error` `CAN port down` (nrc 0) for the aborted
and for each dropped request, and publish the bindings of polled groups unavailable, except their `never`
bindings, which keep their value. An isotp `PORT_DOWN` error shall abort the in-flight request the same way;
one request is aborted at most once.
*Acceptance:* an in-flight poll plus two queued requests give 3 errors and an empty queue as seen from inside
the callbacks; the poll entry's failure count and due time are unchanged.
*Source:* `UdsHub::loop`, `UdsHub::abort_port_down_`, `UdsHub::on_error`, `UdsHub::publish_group_unavailable_`.

**UDS-HLT-3** While the port is down or `listen_only`, the hub shall issue no request (UDS-TX-1) and refuse
each action (UDS-TX-9).
*Acceptance:* 20 passes down give 0 attempts; an `on_error` that re-issues an action never recurses deeper than
1, and each refusal is reported exactly once; a `uds.read` on a listen-only port gives one error, no warning
and no attempt.
*Source:* `UdsHub::loop`, `UdsHub::check_port_`.
*Rationale:* UDS-U15 rejects these on a `listen_only` port at config time; the runtime gate covers lambdas.

**UDS-HLT-4** After recovery, polling shall resume on the ordinary schedule with no outage backoff, and nothing
dropped while down shall be replayed.
*Acceptance:* after down/up the next poll leaves on the next due time; no queued action is sent.
*Source:* `UdsHub::loop`, `GroupScheduler::cancel_in_flight`.

**UDS-HLT-5** The transmit switch off (`TX_OFF`) shall behave as a down port for UDS-HLT-1 to UDS-HLT-4, and
the abort log shall name `transmit switched off`.
*Acceptance:* the switch-off variants of the port-down tests pass with the switch cause in the log.
*Source:* `UdsHub::loop`, `UdsHub::abort_port_down_`, `UdsHub::check_port_`.

**UDS-HLT-6** The component warning shall be set by every request failure, by the down edge, by every refusal
at send (UDS-TX-6) and by the action refusals marked in UDS-TX-9, and by nothing else. Only an accepted or
partial response shall clear it.
*Acceptance:* timeout, transport error, `7F 22 21` and `7F 22 31` each set the warning once; a foreign answer
or 0x78 leaves it set; a positive answer clears it; the action refusals set or leave it as listed.
*Source:* `UdsHub::report_error_`, `UdsHub::report_group_error_`, `UdsHub::suspend_in_flight_`,
`UdsHub::abort_port_down_`, `UdsHub::check_ready_`, `UdsHub::check_group_access_`, `UdsHub::send_raw`,
`UdsHub::on_message`.

## 8. Counters, sensors and logs (UDS-STAT)

**UDS-STAT-1** `requests_sent` shall count requests isotp accepted (poll, on-demand, raw), never a BUSY or
UNSENDABLE attempt; `timeouts` shall count expired response deadlines; `groups_suspended` shall count
suspensions by NRC or by an UNSENDABLE poll.
*Acceptance:* a busy-then-sent poll counts 1; each P2 expiry counts 1; an unsafe or oversized polled group
counts 1 suspension.
*Source:* `UdsHub::issue_next_`, `UdsHub::issue_poll_`, `UdsHub::send_group_`, `UdsHub::loop`,
`UdsHub::suspend_in_flight_`.

**UDS-STAT-2** The hub shall keep `negative_responses`, `last_nrc`, `foreign_responses`, `short_responses`,
`partial_responses`, `fields_uncovered`, `decode_unmatched` and `responses_accepted` as described in §4.
`dump_config` shall print non-zero foreign and short counts as `Dropped responses: foreign=…, short=…`.
*Acceptance:* each counter moves by one on its event and on nothing else.
*Source:* `UdsHub::on_message`, `UdsHub::decode_group_`, `UdsHub::decode_text_`, `UdsHub::note_uncovered_`,
`UdsHub::dump_config`.

**UDS-STAT-3** `UdsDiagnostics` shall publish each configured counter at its update interval (default 60 s),
the first time always and then only when the value changed since its last publish.
*Acceptance:* two updates with unchanged counters publish once.
*Source:* `UdsDiagnostics::update`, `UdsDiagnostics::publish_changed`, `COUNTERS` in `uds/sensor.py`.

**UDS-STAT-4** `on_error` shall receive a static reason string (`x.what`, never a formatted buffer) and the raw
NRC, 0 for timeouts, transport errors and refusals; the group name goes to the log only.
*Acceptance:* a retained `UdsError` still reads its original reason after later errors.
*Source:* `UdsHub::report_error_`, `UdsHub::report_group_error_`, `UdsError`.

**UDS-STAT-5** `on_value` shall receive per published binding the field name, the catalog unit, the text (`""`
for a numeric field), the value (NaN when not valid) and the validity.
*Acceptance:* a published numeric binding delivers its catalog unit and value.
*Source:* `UdsHub::publish_dirty_`, `UdsValue`.

**UDS-STAT-6** Every hub log line outside `dump_config` shall start with the hub's YAML id, and `dump_config`
shall name it in its first line.
*Acceptance:* two hubs on one catalog emit distinguishable `catalog ok:` lines.
*Source:* `UdsHub::log_report_`, `UdsHub::dump_config`, `UdsHub::set_log_name`.

**UDS-STAT-7** `dump_config` shall report what was found, not what was configured: catalog source and size, CRC
against the config-time value, ECU ids, P2/P2*, polled groups with interval, unresolved bindings, partial and
uncovered counts, and whether active services are `ALLOWED`.
*Acceptance:* an unavailable catalog prints the reason and `This hub sends nothing`.
*Source:* `UdsHub::dump_config`.

**UDS-STAT-8** The hub shall log raw request bytes at DEBUG when queued and when isotp accepted the send. Both
lines and the DEBUG line of the accepted response shall carry the same per-hub sequence number, also when
another raw request was queued in between.
*Acceptance:* with a second raw request waiting, the accepted response carries the first one's number.
*Source:* `UdsHub::send_raw`, `UdsHub::issue_next_`, `UdsHub::on_message`.

**UDS-STAT-9** With the build flag `ESPCARS_UDS_LATENCY` and an active latency profile, the hub shall time each
request from isotp's admission to its accepted response and, as the second endpoint, either from that response
to the next admitted request or (`ESPCARS_UDS_LATENCY_PUB`) to its last published binding. Validation shall
reject the flag beside `linbus` or ISO-TP latency profiling, which use the same two endpoints. Without the
flags no profiling code is built.
*Acceptance:* two concurrent hubs keep their samples apart, and only publishable responses give a publish
sample; each conflict is rejected only while latency profiling is active.
*Source:* `UdsHub::send_request_`, `UdsHub::on_message`, `UdsHub::publish_dirty_`, `latency_key_`,
`_validate_latency_endpoints` in `uds/__init__.py`.

## 9. Configuration rules (UDS-V)

`uds/__init__.py` numbers the validation rules U1–U13 so that tests and errors can cite them; here they are
UDS-U1…UDS-U13. The rules from UDS-U14 on have no number in the code. All are enforced at
`esphome config`, except UDS-U22, UDS-U23 and the codegen parts of UDS-U2 and UDS-U25–UDS-U28. Bare symbols
are in `uds/__init__.py`.

### 9.1 Rules that bound transmission

**UDS-U10** `uds.read` shall accept SAFE_READ groups only, whatever `allow_active_services` says.
*Acceptance:* a read of a 0x31 group is rejected with and without the flag.
*Source:* `_final_validate`.

**UDS-U11** `uds.execute` and `uds.raw` shall be rejected unless their own hub sets
`allow_active_services: true`, wherever in an automation they appear.
*Acceptance:* both are rejected without the flag, including nested; another hub's flag does not unlock them.
*Source:* `_final_validate`, `walk_actions` in `can_gateway/__init__.py`.

**UDS-U14** A polled binding shall bind a SAFE_READ group.
*Acceptance:* a polled binding to a 0x31 group is rejected; the same binding with `never` is valid.
*Source:* `_check_binding_group`.

**UDS-U15** On a port with `listen_only: true` a hub shall have no polled binding and no `uds.read`,
`uds.execute` or `uds.raw` action; an idle hub and `never` bindings stay valid.
*Acceptance:* each case is rejected with "transmits and could never send".
*Source:* `_final_validate`.

**UDS-U16** `allow_active_services` shall default to **false**, a default that must not be widened;
`max_consecutive_failures` shall default to 3 within 1–255.
*Acceptance:* the defaults are false and 3; 0 and 256 are rejected.
*Source:* `CONFIG_SCHEMA`.

**UDS-U24** Any sensor or text sensor binding, `uds.read` or `uds.execute` on a guarded group shall be rejected,
also with `update_interval: never` and with `allow_active_services: true`. The error shall name the group and
the requirement.
*Acceptance:* the fictional guarded group rejects both actions and all bindings, at entity and hub validation.
*Source:* `_check_group_access`, `_check_binding_group`, `_final_validate`.

### 9.2 Other rules

Each row is normative (*shall*). A config that breaks it is rejected, unless the row says otherwise.

| ID | Rule | Source |
|---|---|---|
| **UDS-U1** | `catalog:` names exactly one source, `partition:` or `embed: true`, and `size:` only with `partition:` | `_validate_catalog` |
| **UDS-U2** | `catalog.file` is readable and passes every check of format §2. Codegen emits the CRC stored in the file's header (bytes 0x10–0x13) | `load_catalog`, `to_code` |
| **UDS-U3** | A partition is a non-zero multiple of 4 KB (default 256 KB), at least the blob size, and labelled with 1–16 characters of `[A-Za-z0-9_]`. An embedded blob over 64 KB warns | `_partition_size`, `_partition_name`, `_validate_catalog` |
| **UDS-U4** | `ecu:` resolves, and is required when the catalog holds more than one ECU; the error lists the ECUs | `_ecu_of` |
| **UDS-U5** | `field:` resolves; an unknown name lists close matches | `resolve_field`, `_suggest` |
| **UDS-U6** | A `field:` present in several groups requires `service:`; the error names each candidate group and DID | `resolve_field` |
| **UDS-U7** | `service:` resolves within the selected ECU by canonical name, any original service qualifier, or a DID (`0x0000`–`0xFFFE`, int or `0x…` string). `0xFFFF` is rejected: it is the format's "not a DID" marker and would select an arbitrary routine | `resolve_group`, `_service_ref` |
| **UDS-U8** | `element:` (0–254, default 0) is below the field's `repeat_count`; the error names both numbers ("4 element(s)", "0..3") | `resolve_field`, `BINDING_SCHEMA` |
| **UDS-U9** | A numeric field is declared under `sensor:`; ASCII, HEXDUMP and enumerated fields under `text_sensor:`; the error names the right one | `binding_final_validate` |
| **UDS-U12** | isotp's `max_message_size` holds the largest `resp_min_len` and every request of the groups this hub binds or acts on, and every static `uds.raw` payload; the error names both numbers and OVERFLOW_LOCAL. A catalog block size or STmin that differs from isotp's is logged as information, an `n_cr_timeout` below P2* as a warning. uds never changes the isotp config. An isotp id that is not found skips the check | `_check_transport`, `_check_request_capacity` |
| **UDS-U13** | One hub per isotp instance (`set_consumer` takes one consumer), and hubs sharing a catalog partition agree on its size | `_check_siblings` |
| **UDS-U17** | A hub has at most 255 distinct polled groups and 65535 bindings, and a finite `update_interval` is at most 2147483647 ms. 256 bindings of one group pass | `_final_validate`, `polling_interval` |
| **UDS-U18** | A text binding fits its 64-byte slot including the NUL: HEXDUMP `bit_size / 4`, ASCII `bit_size / 8`, enum the longest text in UTF-8 bytes | `binding_final_validate` |
| **UDS-U19** | A bound group's request and a static `uds.raw` payload are at most 32 bytes, the payload at least 1 | `binding_final_validate`, `RAW_ACTION_SCHEMA` |
| **UDS-U20** | A `platform: uds` sensor is a value sensor (has `field:`, default `update_interval` 60 s, unit from the catalog unless YAML sets one) or a diagnostics block (at least one counter). A text sensor's `update_interval` defaults to `never` | `CONFIG_SCHEMA` in `uds/sensor.py` and `uds/text_sensor.py` |
| **UDS-U21** | The component is accepted only on ESP32 with ESP-IDF | `CONFIG_SCHEMA` |
| **UDS-U22** | Codegen emits names, never indices, for bindings and group actions, with `service:` turned into the canonical group name (reason: UDS-CAT-12) | `register_binding`, `_group_action_to_code` |
| **UDS-U23** | Codegen sizes the binding, text-slot and poll arrays from the config, emits them as static storage before any binding is added, and requests each named partition (data, subtype 0x06) once however many hubs share it | `_sizes`, `to_code` |
| **UDS-U25** | The language schema exposes both forms of `platform: uds` for `sensor:`. A diagnostics block is one polling component with each declared counter wired to its sensor | `CONFIG_SCHEMA` and `to_code` in `uds/sensor.py` |
| **UDS-U26** | `uds.raw` accepts a static byte list or an equivalent templated payload with byte-identical result. The payload storage is fixed-size (`UdsRawPayload`) and a lambda returning a braced list does not allocate; lambdas that return a byte vector stay accepted. An empty or oversized result is refused untruncated (UDS-TX-9) | `uds_raw_to_code`, `UdsRawAction` |
| **UDS-U27** | `uds.set_polling` requires a hub ID and a templatable boolean `enabled` | `SET_ENABLED_SCHEMA`, `register_apply_action` |
| **UDS-U28** | `on_raw_response` accepts automations and warns when any action can defer execution (UDS-RX-17) | `CONFIG_SCHEMA`, `_warn_deferred_on_raw_response`, `to_code` |

## 10. Traceability

Every requirement is covered by the tests of its row unless the row names a GAP and its tier.

| Letter | Tests |
|---|---|
| H | `tests/host/test_glue_uds_hub.cpp`: the real `uds.cpp` against `tests/host/uds_stubs/` |
| S, P, C, D | `tests/host/test_uds_sched.cpp`, `test_uds_proto.cpp`, `test_uds_catalog.cpp`, `test_uds_decode.cpp`: the freestanding headers |
| F | `tests/host/test_uds_fixture.cpp`: the device reader on the compiler's own `tests/uds/fixtures/mini.dcat` |
| A, T, G, M, B, R | `tests/uds/`: `test_acceptance.py`, `test_tx_gates.py`, `test_gates.py`, `test_schema.py`, `test_bindings.py`, `test_runtime_limits.py` |
| L, V, N, O | `tests/uds/`: `test_limits.py`, `test_validation.py`, `test_golden_mini.py`, `test_roundtrip.py` |
| I | `tests/hil/test_uds_p9.py` |

`tests/host/fuzz_uds_response.cpp` fuzzes UDS-RX-2 and UDS-RX-4. A test named `_as_is` pins accepted behavior.
The compile fixtures in `tests/components/uds/` prove that code generates and compiles, not behavior.
`tests/uds/test_crosscheck_bms.py` checks a compiled catalog against independently curated tables; both inputs
are private, so it skips on a fresh clone. On a bench, a responder rig is a second `isotp` instance with `tx_id`
and `rx_id` swapped and canned `on_message` answers: pure YAML, kept under the gitignored `private/hil/`.

| ID | Tests |
|---|---|
| UDS-TX-1 | H: `uds_hub_unresolved_ecu_refuses_every_action`, `uds_hub_port_down_suppresses_polls_and_resumes`, `uds_hub_switch_off_suppresses_polls_and_resumes`, `uds_hub_disable_does_not_cancel_in_flight`, `uds_hub_p2_waits_for_transmission_for_poll_ondemand_and_raw`, `uds_hub_listen_only_read_refuses_once_without_retry`, `uds_hub_wake_timer_listen_only_polled_hub_arms_none`; A: `test_send_has_one_production_call_site`. |
| UDS-TX-2 | H: `uds_hub_unsafe_poll_refused_even_with_active_services`, `uds_hub_explicit_execute_preserves_active_permission`, `uds_hub_forged_safe_read_catalog_is_refused` |
| UDS-TX-3 | H: `uds_hub_active_default_refuses_execute_and_raw`, `uds_hub_active_refused_again_at_send` |
| UDS-TX-4 | H: `uds_hub_duplicate_group_names_resolve_within_selected_ecu`, `uds_hub_group_outside_selected_ecu_refused` |
| UDS-TX-5 | P: `uds_proto_build_request_from_group`; C: `uds_catalog_request_bytes_refuse_a_lying_group`; F: `uds_fixture_request_bytes_are_the_request`, `uds_fixture_build_request_assembles_every_group`; H: `uds_hub_invalid_group_request_is_refused_before_transport` |
| UDS-TX-6 | H: `uds_hub_oversized_raw_fails_once_and_polling_progresses`, `uds_hub_oversized_group_is_suspended_once`, `uds_hub_oversized_ondemand_does_not_starve_next_group`, `uds_hub_queued_raw_capacity_rechecked_at_send`, `uds_hub_catalog_refusal_deferred`, `uds_hub_oversize_raw_retry_is_deferred_to_each_pass` |
| UDS-TX-7 | H: `uds_hub_busy_transport_retries_safe_poll_without_error`, `uds_hub_busy_raw_retries_and_sends_at_capacity`, `uds_hub_busy_ondemand_retries_byte_identical`; S: `uds_sched_cancel_in_flight_is_not_a_failure` |
| UDS-TX-8 | H: `uds_hub_p2_waits_for_transmission_for_poll_ondemand_and_raw`, `uds_hub_failed_ondemand_and_raw_are_not_resent`, `uds_hub_transport_failure_while_sending_does_not_wait_for_p2` |
| UDS-TX-9 | H: `uds_hub_queue_limits_and_priority`, `uds_hub_action_refusals_raise_deferred_on_error`, `uds_hub_listen_only_read_refuses_once_without_retry`, `uds_hub_disabled_drops_and_refuses_actions`, `uds_hub_active_default_refuses_execute_and_raw`, `uds_hub_catalog_refusal_deferred`, `uds_hub_not_ready_reentrant_error_stays_bounded`, `uds_hub_oversize_raw_retry_is_deferred_to_each_pass`, `uds_hub_session_and_security_flags_each_refuse_read_execute_and_poll`, `uds_hub_warning_set_by_send_refusals_not_by_action_refusals` |
| UDS-TX-10 | H: `uds_hub_port_down_refuses_actions_and_drops_queue_no_replay`, `uds_hub_disable_does_not_cancel_in_flight`, `uds_hub_disabled_drops_and_refuses_actions`, `uds_hub_disable_in_send_error_drops_queue_before_callback_returns`. Bench: `tests/hil/diag-cyan-uds.yaml` disables the tester after measured rail loss. |
| UDS-TX-11 | H: `uds_hub_unresolved_ecu_refuses_every_action`, `uds_hub_failed_setup_publishes_all_bindings_and_keeps_loop`, `uds_hub_catalog_refusal_deferred`, `uds_hub_not_ready_reentrant_error_stays_bounded`, `uds_hub_oversize_raw_retry_is_deferred_to_each_pass` |
| UDS-TX-12 | A: `test_session_security_flags_enforced`; H: `uds_hub_guarded_execute_refused_without_session`, `uds_hub_session_and_security_flags_each_refuse_read_execute_and_poll` |
| UDS-RX-1 | H: `uds_hub_idle_and_unrelated_frames_only_count_their_event`, `uds_hub_rejects_replies_until_first_frame_accepted`, `uds_hub_pending_before_sent_hook_keeps_extended_deadline` |
| UDS-RX-2 | P: `uds_proto_accepts_a_good_response`, `uds_proto_rejects_wrong_sid`, `uds_proto_rejects_stale_identifier_echo`, `uds_proto_short_but_valid_response_is_partial`, `uds_proto_rejects_a_response_too_short_to_verify`, `uds_proto_rejects_empty_and_null_inputs`, `uds_proto_negative_for_another_sid_is_not_ours`, `uds_proto_malformed_negative_is_too_short`, `uds_proto_echo_len_by_service`, `uds_proto_local_identifier_echo_guards_0x21`, `uds_proto_echo_len_zero_for_other_safe_sids_as_is` |
| UDS-RX-3 | H: `uds_hub_communication_failure_sets_warning`, `uds_hub_idle_and_unrelated_frames_only_count_their_event`, `uds_hub_each_receive_counter_changes_only_on_its_event`, `uds_hub_foreign_answer_does_not_extend_deadline` |
| UDS-RX-4 | P: `uds_proto_classifies_every_nrc_row`; H: `uds_hub_each_receive_counter_changes_only_on_its_event`, `uds_hub_pending_sixth_answer_fails`, `uds_hub_busy_nrc_is_failure_as_is` |
| UDS-RX-5 | H: `uds_hub_pending_before_sent_hook_keeps_extended_deadline`, `uds_hub_ondemand_pending_extends_to_p2_star`, `uds_hub_communication_failure_sets_warning`, `uds_hub_pending_sixth_answer_fails`, `uds_hub_foreign_reassembly_preserves_p2_star`, `uds_no_bindings_raw_pending_then_success`; S: `uds_sched_extend_deadline_on_response_pending`, `uds_sched_slide_only_extends_across_wrap` |
| UDS-RX-6 | H: `uds_hub_communication_failure_sets_warning`, `uds_hub_denied_suspends_only_polled_group`, `uds_hub_raw_debug_sequence_and_permanent_nrc`, `uds_raw_pending_then_denied_releases_poll`; S: `uds_sched_suspend_stops_polling_permanently` |
| UDS-RX-7 | H: `uds_hub_communication_failure_sets_warning`, `uds_hub_busy_nrc_is_failure_as_is` |
| UDS-RX-8 | H: `uds_hub_communication_failure_sets_warning`, `uds_hub_port_down_retains_ondemand_binding_in_polled_group`, `uds_hub_each_receive_counter_changes_only_on_its_event`, `uds_hub_raw_success_does_not_decode_bindings`; I: `test_mutation_fails_its_check` |
| UDS-RX-9 | H: `uds_hub_p2_waits_for_transmission_for_poll_ondemand_and_raw`, `uds_hub_p2_start_and_receive_extension_survive_clock_wrap`, `uds_ondemand_reassembly_slides_timeout_once`; S: `uds_sched_silent_ecu_fails_on_its_own_deadline`, `uds_sched_arm_deadline_rebases_from_end_of_transmission`, `uds_sched_deadline_survives_the_counter_wrap` |
| UDS-RX-10 | H: `uds_hub_transport_failure_while_sending_does_not_wait_for_p2`, `uds_hub_rx_errors_do_not_fail_the_request_in_flight`, `uds_hub_send_side_error_after_on_sent_is_not_ours`, `uds_hub_timeout_after_rx_error_names_the_error_once`, `uds_hub_communication_failure_sets_warning`, `uds_hub_transport_errors_idle_and_direct_port_down`, `uds_hub_superseded_reassembly_keeps_request_pending` |
| UDS-RX-11 | D: `uds_extract_unsigned_vectors`, `uds_extract_signed_vectors`, `uds_extract_64_bit`, `uds_extract_every_width_1_through_64`, `uds_extract_repeat_array_with_stride`, `uds_extract_skips_fields_the_response_does_not_cover`, `uds_extract_rejects_degenerate_geometry`; F: `uds_fixture_64_bit_spec_vectors`; N: `test_mini_64_bit_spec_vectors` |
| UDS-RX-12 | D: `uds_extract_ascii`, `uds_extract_hexdump_requires_byte_alignment`, `uds_format_hexdump_uppercase_pairs`, `uds_field_refusals_leave_outputs_and_missing_scale_is_invalid` |
| UDS-RX-13 | D: `uds_scale_linear`, `uds_scale_sentinel_is_not_available`, `uds_scale_enum_text`, `uds_scale_first_match_wins`, `uds_scale_no_row_matches_is_not_available`, `uds_scale_invalid_without_text_is_still_not_available`, `uds_scale_count_zero_is_raw_passthrough`, `uds_scale_negative_bounds`, `uds_decode_numeric_end_to_end`, `uds_field_refusals_leave_outputs_and_missing_scale_is_invalid`; F: `uds_fixture_unsigned_64_never_matches_negative_scale`, `uds_fixture_names_resolve_and_decode` |
| UDS-RX-14 | D: `uds_decode_field_covered_scalar`, `uds_decode_field_covered_array_element_by_element`, `uds_decode_field_covered_rejects_impossible_requests`, `uds_decode_field_covered_matches_field_bytes_for_ascii`; H: `uds_hub_partial_counts_once_until_covered_again` |
| UDS-RX-15 | H: `uds_hub_text_ascii_hex_and_unmatched`, `uds_hub_invalid_row_text_not_unmatched_as_is` |
| UDS-RX-16 | H: `uds_hub_failed_setup_publishes_all_bindings_and_keeps_loop`, `uds_hub_publish_budget_and_value_event`, `uds_hub_group_ranges_isolate_interleaved_bindings` |
| UDS-RX-17 | H: `uds_hub_raw_response_positive_delivers_full_view_after_slot_release`, `uds_hub_raw_response_only_fires_for_matching_final_raw_answers` |
| UDS-SCHED-1 | R: `test_many_bindings_share_one_poll_slot`; H: `uds_hub_poll_table_deduplicates_minimum_and_skips_never`, `uds_binding_and_poll_capacity_refusals` |
| UDS-SCHED-2 | S: `uds_sched_add_capacity_and_horizon`, `uds_sched_backoff_resets_on_success`, `uds_sched_success_preserves_phase_and_bounds_late_catch_up`; H: `uds_hub_healthy_no_health_lines` |
| UDS-SCHED-3 | S: `uds_sched_most_overdue_wins`, `uds_sched_one_in_flight`; H: `uds_hub_queue_limits_and_priority`, `uds_hub_due_polls_and_continuous_on_demand_take_turns`, `uds_hub_fairness_retries_busy_poll_and_operator_turns`, `uds_hub_busy_action_keeps_turn_when_poll_becomes_due`, `uds_hub_busy_poll_keeps_its_turn_over_a_later_read`, `uds_hub_raw_overtakes_a_read_that_got_busy` |
| UDS-SCHED-4 | S: `uds_sched_add_capacity_and_horizon`, `uds_sched_due_ordering_across_the_counter_wrap`, `uds_sched_deadline_survives_the_counter_wrap` |
| UDS-SCHED-5 | S: `uds_sched_backoff_resets_on_success` |
| UDS-SCHED-6 | S: `uds_sched_exact_backoff_schedule`, `uds_sched_zero_interval_backoff_still_escapes`; H: `uds_hub_p2_waits_for_transmission_for_poll_ondemand_and_raw`, `uds_hub_large_interval_retries_at_sixty_seconds_as_is` |
| UDS-SCHED-7 | S: `uds_sched_failure_threshold_publishes_unavailable_once`, `uds_sched_deadline_expiry_reaches_the_unavailable_threshold`; H: `uds_hub_ondemand_recovery_rearms_polled_unavailability` |
| UDS-SCHED-8 | S: `uds_sched_suspend_stops_polling_permanently`, `uds_sched_success_and_suspend_abandon_the_deadline` |
| UDS-SCHED-9 | S: `uds_sched_cancel_in_flight_is_not_a_failure`, `uds_sched_cancel_with_nothing_in_flight_is_harmless`; H: `uds_hub_port_down_in_flight_reports_once_without_backoff` |
| UDS-SCHED-10 | S: `uds_sched_one_silent_group_does_not_stop_the_others` |
| UDS-SCHED-11 | H: `uds_hub_wake_timer_idle_due_and_unchanged_target`, `uds_hub_wake_timer_p2_and_p2_star`, `uds_hub_wake_timer_due_now_wakes_without_arming`, `uds_hub_wake_timer_stops_on_port_down_and_disable`, `uds_hub_wake_timer_failure_falls_back_to_polling`, `uds_hub_wake_timer_requires_resolved_poll_table`, `uds_hub_inline_reply_after_loop_wakes_next_pass`, `uds_hub_callback_errors_wake_once_when_enabled`, `uds_hub_disabled_sent_and_accepted_reply_do_not_wake`, `uds_hub_port_abort_wakes_only_from_callback_when_enabled`, `uds_hub_busy_due_poll_does_not_wake_each_pass`, `uds_hub_wake_timer_listen_only_polled_hub_arms_none`. **GAP (bench)**: wake timing. |
| UDS-SCHED-12 | H: `uds_hub_idle_between_polls_is_disabled_and_the_timer_wakes_it`, `uds_hub_idle_timer_that_beats_millis_keeps_polling_until_due`, `uds_hub_idle_in_flight_keeps_loop_and_times_out_on_time`, `uds_hub_idle_disable_sleeps_and_enable_resumes`, `uds_hub_idle_request_wakes_and_is_sent`, `uds_hub_idle_action_refusal_wakes_reports_and_sleeps`, `uds_hub_idle_port_edges_wake_report_and_sleep`, `uds_hub_idle_without_a_catalog_sleeps_and_still_reports`, `uds_hub_idle_without_a_timer_keeps_polling`, `uds_hub_idle_tx_blip_between_gateway_passes_keeps_polling`, `uds_hub_idle_raw_met_by_a_busy_transport_is_retried_until_sent`, `uds_hub_idle_stays_awake_on_an_edge_the_gateway_has_not_reported`, `uds_hub_wake_timer_arm_failure_while_idle_keeps_polling`, `uds_hub_idle_session_refusal_wakes_reports_and_sleeps`. **GAP (bench)**: runtime_stats of an idle hub. |
| UDS-SCHED-13 | H: `uds_hub_polling_pause_disarms_idle_timer_and_resumes_without_catchup`, `uds_hub_polling_pause_keeps_in_flight_response_and_deadline`, `uds_hub_polling_pause_preserves_actions_and_master_switch` |
| UDS-CAT-1 | C: `uds_catalog_rejects_bad_magic`, `uds_catalog_rejects_unknown_version`, `uds_catalog_opens_valid_blob_and_reads_records`; V: `test_bad_magic`, `test_wrong_version`; F: `uds_fixture_from_the_python_compiler_opens` |
| UDS-CAT-2 | C: `uds_catalog_rejects_bad_total_size`, `uds_catalog_oversized_mapping_is_fine`; V: `test_total_size_too_small`, `test_total_size_beyond_region`; O: `test_mapped_region_may_exceed_total_size` |
| UDS-CAT-3 | C: `uds_catalog_rejects_each_table_offset_out_of_bounds`, `uds_catalog_rejects_misaligned_table`; V: `test_table_out_of_bounds`, `test_table_misaligned`, `test_vacuous_table_offset_is_not_checked` |
| UDS-CAT-4 | C: `uds_catalog_rejects_pool_out_of_bounds`, `uds_catalog_rejects_string_pool_not_nul_framed`; V: `test_string_pool_first_byte_not_nul`, `test_string_pool_unterminated` |
| UDS-CAT-5 | C: `uds_catalog_rejects_wrong_crc`, `uds_catalog_crc_matches_ieee_check_value`; V: `test_bad_crc` |
| UDS-CAT-6 | C: `uds_catalog_truncation_fuzz_every_length`, `uds_catalog_accessors_bounds_check_indices`, `uds_catalog_string_refs_degrade_to_empty`, `uds_catalog_request_bytes_refuse_a_lying_group`, `uds_catalog_rejects_null_and_tiny_inputs`, `uds_catalog_empty_request_and_closed_view_refused`; V: `test_truncated_at_every_length`, `test_string_ref_outside_pool` |
| UDS-CAT-7 | C: `uds_catalog_ignores_reserved_fields_and_unknown_flags`; V: `test_reserved_header_fields_are_ignored`, `test_unknown_index_kind_is_ignored` |
| UDS-CAT-8 | C: `uds_catalog_find_resolves_each_kind`, `uds_catalog_find_collision_resolves_to_miss`, `uds_catalog_find_walks_equal_hashes_to_the_right_record`, `uds_catalog_find_same_name_different_kinds`, `uds_catalog_find_resolves_a_merged_group_alias`, `uds_catalog_find_rejects_an_out_of_range_target`, `uds_catalog_find_on_empty_index`, `uds_catalog_index_entry_is_twelve_bytes_at_the_documented_offsets`; H: `uds_hub_duplicate_group_names_resolve_within_selected_ecu`; F: `uds_fixture_group_is_addressable_by_name` |
| UDS-CAT-9 | C: `uds_catalog_string_refs_degrade_to_empty`, `uds_catalog_find_entry_with_an_empty_name_ref_misses` |
| UDS-CAT-10 | P: `uds_proto_build_request_from_group`; A: `test_reader_refuses_sid_request_disagreement` |
| UDS-CAT-11 | H: `uds_hub_unresolved_ecu_refuses_every_action`, `uds_hub_failed_setup_publishes_all_bindings_and_keeps_loop`, `uds_hub_corrupt_catalog_inert_and_dump_reason`, `uds_partition_and_ambiguous_ecu_stay_inert` |
| UDS-CAT-12 | H: `uds_hub_crc_mismatch_uses_catalog_and_missing_name_is_nan`, `uds_hub_changed_catalog_refuses_field_kind_and_text_overflow`, `uds_out_of_range_field_cannot_schedule_poll` |
| UDS-CAT-13 | L: `test_duplicate_field_names_in_a_group_refused`, `test_same_name_in_two_groups_is_fine`; N: `test_a_group_that_cannot_be_made_unique_fails`, `test_every_group_has_unique_field_names` |
| UDS-CAT-14 | L: `test_numeric_bit_size_over_64`, `test_bit_size_zero`, `test_bit_end_over_u16`, `test_ascii_over_248_bits`, `test_ascii_not_byte_multiple`, `test_ascii_unaligned_bit_pos`, `test_hexdump_beyond_248_bits`, `test_req_len_zero_and_over_255`, `test_scale_rows_per_field_over_u8`, `test_scale_bound_outside_i32`, `test_repeat_count_over_u8`, `test_stride_on_a_scalar_refused`, `test_overlapping_array_elements_refused`, `test_array_end_beyond_u16`, `test_fields_out_of_bit_order_refused`, `test_field_count_over_u16`, `test_security_level_over_nibble` |
| UDS-HLT-1 | H: `uds_hub_cause_once_per_transition`, `uds_hub_healthy_no_health_lines`, `uds_hub_not_running_health_names_cause_once` |
| UDS-HLT-2 | H: `uds_hub_port_down_refuses_actions_and_drops_queue_no_replay`, `uds_hub_port_down_in_flight_reports_once_without_backoff`, `uds_hub_port_down_publishes_polled_unavailable_once`, `uds_hub_port_down_retains_ondemand_binding_in_polled_group`, `uds_hub_port_down_clears_queue_before_in_flight_callback` |
| UDS-HLT-3 | H: `uds_hub_port_down_suppresses_polls_and_resumes`, `uds_hub_port_down_refuses_actions_and_drops_queue_no_replay`, `uds_hub_port_down_reentrant_refusal_is_deferred_and_recovers`, `uds_hub_listen_only_read_refuses_once_without_retry` |
| UDS-HLT-4 | H: `uds_hub_port_down_in_flight_reports_once_without_backoff`, `uds_hub_port_down_refuses_actions_and_drops_queue_no_replay`, `uds_hub_port_down_suppresses_polls_and_resumes` |
| UDS-HLT-5 | H: `uds_hub_switch_off_pauses_and_drops_queue_no_replay`, `uds_hub_switch_off_cause_once_per_transition`, `uds_hub_switch_off_in_flight_abort_names_cause`, `uds_hub_switch_off_suppresses_polls_and_resumes`, `uds_hub_switch_off_reentrant_refusal_is_deferred_and_recovers`, `uds_hub_switch_off_single_frame_with_nothing_in_flight_is_ignored`. **GAP (bench)**: switch-off and bus-off against a real ECU on the rig. |
| UDS-HLT-6 | H: `uds_hub_communication_failure_sets_warning`, `uds_hub_unsafe_poll_refused_even_with_active_services`, `uds_hub_transport_failure_while_sending_does_not_wait_for_p2`, `uds_hub_warning_set_by_send_refusals_not_by_action_refusals` |
| UDS-STAT-1 | H: `uds_hub_busy_transport_retries_safe_poll_without_error`, `uds_hub_p2_waits_for_transmission_for_poll_ondemand_and_raw`, `uds_hub_unsafe_poll_refused_even_with_active_services`, `uds_hub_oversized_group_is_suspended_once` |
| UDS-STAT-2 | H: `uds_hub_each_receive_counter_changes_only_on_its_event`, `uds_hub_dropped_responses_are_surfaced_in_diagnostics`, `uds_hub_idle_and_unrelated_frames_only_count_their_event` |
| UDS-STAT-3 | B: `test_diagnostics_shape_accepted`, `test_every_counter_is_settable_at_once`; H: `uds_diagnostics_publish_only_changed_counters` |
| UDS-STAT-4 | H: `uds_hub_error_reason_survives_delayed_automation` |
| UDS-STAT-5 | H: `uds_hub_publish_budget_and_value_event` |
| UDS-STAT-6 | H: `uds_hub_logs_name_each_hub_and_dump_found_state` |
| UDS-STAT-7 | H: `uds_hub_logs_name_each_hub_and_dump_found_state`, `uds_hub_corrupt_catalog_inert_and_dump_reason`, `uds_hub_crc_mismatch_uses_catalog_and_missing_name_is_nan` |
| UDS-STAT-8 | H: `uds_hub_raw_debug_sequence_and_permanent_nrc` |
| UDS-STAT-9 | H: `uds_hub_latency_pairs_concurrent_hubs_and_only_samples_publishable_responses`; G: `test_latency_slots_reject_active_conflicts`, `test_latency_flags_without_conflict`. **GAP (host)**: the response-to-next-request endpoint. **GAP (bench)**. |
| UDS-U1 | M: `test_embedded_source_accepted`, `test_partition_source_accepted`, `test_no_source_rejected`, `test_both_sources_rejected`, `test_size_without_partition_rejected` |
| UDS-U2 | M: `test_missing_file_rejected`, `test_corrupt_catalog_rejected`, `test_truncated_catalog_rejected`, `test_crc_is_read_from_the_file` |
| UDS-U3 | M: `test_partition_size_forms`, `test_unaligned_partition_size_rejected`, `test_partition_exactly_big_enough_accepted`, `test_partition_names_accepted`, `test_partition_names_rejected`; A: `test_partition_smaller_than_mini_blob_rejected`, `test_large_mini_embed_warning` |
| UDS-U4 | G: `test_single_ecu_catalog_needs_no_ecu_key`, `test_named_ecu_accepted`, `test_unknown_ecu_lists_what_the_catalog_holds`; A: `test_multi_mini_requires_ecu` |
| UDS-U5 | B: `test_field_resolves_to_its_group`, `test_unknown_field_lists_close_matches`, `test_unknown_field_within_a_named_group`, `test_field_name_that_is_also_a_group_alias_resolves_as_a_field` |
| UDS-U6 | A: `test_ambiguous_mini_field_names_both_groups` |
| UDS-U7 | B: `test_service_reference_forms`, `test_unknown_service_lists_close_matches`, `test_unknown_did_rejected`, `test_the_same_string_under_service_resolves_as_a_group`; A: `test_reserved_did_refused` |
| UDS-U8 | B: `test_array_element_accepted`, `test_element_defaults_to_zero`, `test_element_out_of_range_names_both_numbers`, `test_element_on_a_scalar_rejected` |
| UDS-U9 | B: `test_non_numeric_fields_rejected_on_sensor`, `test_non_numeric_fields_accepted_on_text_sensor`, `test_numeric_fields_rejected_on_text_sensor`, `test_enum_field_on_text_sensor_needs_no_map` |
| UDS-U10 | G: `test_read_of_a_safe_group_accepted`, `test_read_of_an_unsafe_group_rejected`, `test_read_of_an_unsafe_group_rejected_even_with_the_flag`; H: `uds_hub_forged_safe_read_catalog_is_refused` |
| UDS-U11 | G: `test_active_actions_rejected_without_the_flag`, `test_active_actions_accepted_with_the_flag`, `test_another_hubs_flag_does_not_unlock_this_one`, `test_actions_nested_deep_in_an_automation_are_still_gated` |
| UDS-U12 | G: `test_transport_too_small_names_both_numbers`, `test_transport_big_enough_accepted`, `test_only_the_groups_the_config_reads_are_measured`, `test_a_group_reached_only_by_an_action_still_counts`, `test_missing_isotp_config_is_not_an_error`, `test_short_n_cr_timeout_warns_but_builds`, `test_block_size_mismatch_is_information_only`; T: `test_static_raw_request_capacity`, `test_template_raw_capacity_checked_at_runtime`, `test_group_request_capacity` |
| UDS-U13 | G: `test_two_hubs_on_one_isotp_instance_rejected`, `test_two_hubs_on_separate_transports_accepted`, `test_hubs_may_share_one_catalog_partition`, `test_shared_partition_with_two_sizes_rejected` |
| UDS-U14 | T: `test_unsafe_polled_binding_rejected`, `test_unsafe_binding_without_polling_remains_valid`; H: `uds_hub_forged_safe_read_catalog_is_refused` |
| UDS-U15 | T: `test_polled_binding_on_listen_only_transport_rejected`, `test_request_actions_on_listen_only_transport_rejected`, `test_idle_hub_on_listen_only_transport_accepted`, `test_on_demand_binding_on_listen_only_transport_accepted`, `test_request_for_other_hub_on_listen_only_transport_accepted` |
| UDS-U16 | M: `test_defaults`, `test_allow_active_services_is_explicit`, `test_max_consecutive_failures_range` |
| UDS-U17 | R: `test_update_interval_rejects_scheduler_horizon`, `test_update_interval_accepts_scheduler_boundaries`, `test_polled_group_capacity`, `test_binding_capacity`, `test_many_bindings_share_one_poll_slot` |
| UDS-U18 | B: `test_text_wider_than_the_slot_rejected` |
| UDS-U19 | T: `test_static_raw_request_capacity`; A: `test_group_request_thirty_three_bytes_refused`, `test_static_raw_thirty_three_bytes_refused`. Known limit: §11. |
| UDS-U20 | B: `test_sensor_defaults_to_sixty_seconds`, `test_text_sensor_defaults_to_never`, `test_never_becomes_interval_zero`, `test_sensor_platform_needs_field_or_a_counter`, `test_diagnostics_shape_accepted`, `test_catalog_supplies_the_unit`, `test_yaml_unit_wins`, `test_unitless_field_gets_no_unit`, `test_diagnostics_entry_is_not_field_validated` |
| UDS-U21 | A: `test_unsupported_platform_refused` |
| UDS-U22 | B: `test_service_reference_forms`; A: `test_codegen_uses_canonical_names` |
| UDS-U23 | A: `test_codegen_uses_canonical_names`, `test_shared_partition_emitted_once`. Compile fixture `tests/components/uds/test-partition.esp32-c6-idf.yaml`. |
| UDS-U24 | T: `test_guarded_mini_group_requires_access` |
| UDS-U25 | B: `test_language_schema_exposes_both_sensor_shapes`, `test_partial_response_counters_are_declarable`; A: `test_codegen_uses_canonical_names`; H: `uds_diagnostics_publish_only_changed_counters` |
| UDS-U26 | H: `uds_raw_action_fixed_and_legacy_payloads`; A: `test_codegen_uses_canonical_names` |
| UDS-U27 | M: `test_set_polling_accepts_boolean_or_lambda`, `test_set_polling_rejects_missing_or_invalid_fields`; A: `test_codegen_wires_polling_action_and_raw_response`. Compile fixture `tests/components/uds/common.yaml`. |
| UDS-U28 | M: `test_on_raw_response_accepts_sync_action`, `test_on_raw_response_rejects_invalid_action`, `test_on_raw_response_warns_for_nested_deferred_action`; A: `test_codegen_wires_polling_action_and_raw_response`. Compile fixture `tests/components/uds/common.yaml`. |

## 11. Known limits, kept on purpose

- A finished request can fire `on_error` or `on_raw_response` from inside can_gateway's drain
  ([#124](https://github.com/kipp-ing/ESPCars/issues/124)); only entity states are deferred (UDS-RX-16).
- `uds.raw` can carry any service, session and security requests included; `allow_active_services` is its only
  permission gate (UDS-TX-3). A matching final answer fires `on_raw_response` (UDS-RX-17).
- Any reception on the instance's `rx_id`, also another tester's, extends the response deadline (UDS-RX-9).
- A request over 32 bytes of a group that only an action uses passes `esphome config` (UDS-U19 covers bindings
  and raw) and is refused at send (UDS-TX-5).
- A suspended group is polled again only after a restart (UDS-SCHED-8).

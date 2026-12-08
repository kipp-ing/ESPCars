# `uds` — specification v1

## 1. Status, scope, owner, change process

- **Status:** v1, as-is. The spec states what the code at `dedae38` does. It prescribes nothing
  new. Where code, docs or comments disagree, or where as-is behavior looks unsafe for TX, the
  requirement says `(as-is, see D<n>)` and §11 lists the conflict. Nothing there is decided here.
- **Scope:** `components/uds/` with its `sensor` and `text_sensor` platforms and the config-time
  catalog reader `catalog.py`: transmit (§3), receive and decode (§4), scheduling (§5), the catalog
  loader (§6), port health (§7), counters and logs (§8), configuration (§9), traceability (§10). The transport below
  (`isotp`) is specified in [isotp-spec.md](isotp-spec.md), the port in
  [can_gateway-spec.md](can_gateway-spec.md); they appear here only where uds depends on them. The
  host-side toolchain (`script/uds_catalog.py` compile/verify/flash) is out of scope except where
  §6 needs a compiler obligation of the format.
- **Owner:** the spec owner role ([PLAN-robustness.md §Roles](PLAN-robustness.md#roles-espcars-session)).
- **Change process:** changes go through a PR and a review round ([PLAN §The loop](PLAN-robustness.md#the-loop-per-work-package)).
  A change to required behavior needs Jan's approval at spec time, before the engineer starts.
  A PR that changes cited code updates the cite and the §10 row in the same PR.
- **Form:** each requirement is `**UDS-<AREA>-<n>**` and one normative *shall* sentence, then
  *Acceptance* (one observable criterion) and *Source*. `file:line` is relative to `components/`
  unless it names another root (the [ARCHITECTURE.md](ARCHITECTURE.md) convention). The rationale
  is in [DESIGN-uds.md](DESIGN-uds.md), the binary format is normative in
  [uds-catalog-format.md](uds-catalog-format.md), usage and YAML are in the
  [user guide](uds-user-guide.md) and the [ESPHome page](esphome.io/components/uds/index.mdx); this
  spec does not repeat them.

## 2. Terms and contexts

| Term | Meaning |
|---|---|
| hub | one `UdsHub`: one catalog, one ECU record, one `isotp` instance (`uds/uds.h:139-377`) |
| catalog | a `.dcat` blob, memory-mapped from a data partition or embedded (`uds/uds.cpp:125-166`) |
| group | one request and every field decodable from its response ([format §4](uds-catalog-format.md#4-group--20-bytes)) |
| SAFE_READ | group flag bit 0; the compiler sets it only for SIDs `0x22 0x1A 0x21 0x19 0x03 0x07 0x17` (`uds/catalog.py:58`, `:293-296`, `:310-311`) |
| binding | one entity bound to one field element (`UdsBinding`, `uds/uds.h:112-137`); polled when `update_interval` ≠ `never` |
| in-flight slot | the hub's one request slot, owned by `IN_FLIGHT_POLLED`, `IN_FLIGHT_ONDEMAND` (`uds.read`/`uds.execute`) or `IN_FLIGHT_RAW` (`uds/uds.h:244-249`) |
| on-demand queue | FIFO of 4 group requests (`UDS_ONDEMAND_QUEUE`, `uds/uds.h:71`) plus one raw slot of ≤ 32 bytes (`UDS_MAX_REQUEST`, `:62`) |
| SEND_RESULT_BUSY / SEND_RESULT_UNSENDABLE | send outcomes: isotp refused (retry) / permission or capacity refusal (drop) (`uds/uds.h:251-255`) |
| P2 / P2* | response deadline / extended deadline after NRC 0x78, from the ECU record; 150 / 2000 ms when the record holds 0 (`uds/uds.h:82-83`, `uds/uds.cpp:186-187`) |
| port health | `isotp_->port_health()` = `GatewayPort::tx_state()`: `UP`, `BUS_OFF`, `NOT_RUNNING` or `TX_OFF` (switch off) ([isotp-spec §2](isotp-spec.md#2-terms-and-contexts)) |
| catalog ready | catalog opened and ECU resolved (`uds/uds.h:236`) |

Contexts are defined in [ARCHITECTURE.md §Execution contexts](ARCHITECTURE.md#execution-contexts).
Everything uds does runs in the ESPHome main loop:

| Context | Runs |
|---|---|
| before `App.setup()` (codegen statements) | `reserve_*`, `add_*_binding` — the only allocations (`uds/uds.cpp:19-77`) |
| setup | catalog open, ECU and binding resolution, poll table (`uds/uds.cpp:83-123`) |
| loop, inside can_gateway's drain | `on_message` (validate, decode into slots) and isotp RX `on_error`; both can fire the user's `on_error` (D7) |
| loop, isotp `loop()` | `on_sent`; TX `on_error` (incl. `PORT_DOWN`) |
| loop, `UdsHub::loop()` | health edges, deferred refusals, deadlines, issue one request, publish ≤ 8 bindings |
| loop, an action or a lambda | `request_read`, `request_execute`, `send_raw`, `set_enabled` |

Row letters (h), (i), (j), (l) refer to [ARCHITECTURE.md §TX gate matrix, CAN](ARCHITECTURE.md#can).

## 3. Transmit (UDS-TX)

Every request a hub can hand to isotp. All go through `send_request_` → `isotp_->send` and then
isotp's and inject's gates ([isotp-spec §3](isotp-spec.md#3-transmit-itp-tx)); isotp's receiver
flow control for the response is isotp row (f), not uds.

| Source | Bytes | Trigger | Gates (beyond §7 health and the hub enable) | Row |
|---|---|---|---|---|
| poll | the group's catalog request | scheduler, from boot | config: polled binding SAFE_READ (UDS-U14); runtime: flag bit SAFE_READ | (h) |
| `uds.read` | the group's catalog request | action | config U10; runtime SAFE_READ | (i) |
| `uds.execute` | the group's catalog request, any group of the ECU | action | config U11; runtime `allow_active_services` twice | (j) |
| `uds.raw` | 1–32 arbitrary bytes | action, static or lambda | config U11; runtime `allow_active_services` twice | (j) |

The hub sends nothing else: no TesterPresent, no DiagnosticSessionControl, no SecurityAccess of its
own, no retransmission of a request isotp accepted. C++ lambdas reach the same methods without the
config gates (row (l)); `isotp.send` and `can_gateway.send` bypass every uds gate
([ARCHITECTURE.md §TX gate matrix](ARCHITECTURE.md#can), third fact).

**UDS-TX-1** The hub shall hand bytes to isotp only through `send_request_`, which is the only
caller of `isotp_->send` and is reached only from `issue_next_`, which `loop()` calls only when port
health is `UP`, the catalog is ready, nothing is in flight and the hub is enabled.
*Acceptance:* `components/uds/` holds one `isotp_->send` call; with any of the four conditions false
no `send` attempt is made.
*Source:* `uds/uds.cpp:305`, `:343-344`, `:351-409`, `:419-444`.
*Rationale:* one choke point makes every gate in this section complete for every uds request.

**UDS-TX-2** A group request without `allow_active` (poll, `uds.read`) shall be refused as
SEND_RESULT_UNSENDABLE unless the flashed catalog's group carries the SAFE_READ flag bit, whatever
`allow_active_services` says; `request_read` shall refuse a non-SAFE_READ group before queueing.
*Acceptance:* a polled group whose flashed flag lacks SAFE_READ is suspended with one `on_error`
"group is not SAFE_READ; request refused, no transmission" and zero send attempts, also with
`allow_active_services: true`.
*Source:* `uds/uds.cpp:425-432`, `:811-816`.
*Rationale:* the runtime check reads the flashed flag bit, not the SID: it refuses a group that a
newer flashed catalog no longer marks SAFE_READ, but it accepts a non-read SID whose bit is set,
which the config-time check never saw if the flashed blob differs from the validated one (D10, TX safety).

**UDS-TX-3** `uds.execute` and `uds.raw` shall be refused at the action (WARN, false, no queueing)
and again at send (SEND_RESULT_UNSENDABLE, `on_error`) unless the hub was compiled with
`allow_active_services: true`.
*Acceptance:* with the flag false, `request_execute` and `send_raw` return false and no send attempt
follows.
*Source:* `uds/uds.cpp:434-435`, `:825-828`, `:842-845`; default `uds/uds.h:360`.

**UDS-TX-4** A group request shall be refused as SEND_RESULT_UNSENDABLE when its group index lies outside the
resolved ECU's group range or outside the catalog.
*Acceptance:* `send_group_` of an index outside the ECU's `[group_first, group_first+group_count)`
makes no send attempt and raises one `on_error`.
*Source:* `uds/uds.cpp:427-429`, `:447-452`.

**UDS-TX-5** The request bytes shall be the catalog's request bytes for the group, copied by
`build_request`, which shall refuse (length 0 → SEND_RESULT_UNSENDABLE, `on_error`) an empty request, one wider
than the 32-byte buffer, one outside the request pool, and one whose first byte is not the group's
`sid`.
*Acceptance:* the bytes isotp receives equal the catalog's request bytes; each refusal case yields
no send attempt.
*Source:* `uds/uds_proto.h:34-42`; `uds/uds_catalog.h:346-356`; `uds/uds.cpp:453-460`.

**UDS-TX-6** A request longer than isotp's `max_message_size` shall be refused without
transmission: a raw request at the action (`on_error` raised inside the action, false; as-is, see
D6), and any request again at send; a SEND_RESULT_UNSENDABLE poll shall suspend its group and publish it
unavailable, a SEND_RESULT_UNSENDABLE queued request shall be dropped; each refusal shall raise one `on_error`
and polling of other groups shall continue.
*Acceptance:* a 9-byte group on an 8-byte transport is suspended once with one error and zero
attempts; the next group still sends.
*Source:* `uds/uds.cpp:436-437`, `:851-855`, `:353-360`, `:377-380`, `:398-404`.

**UDS-TX-7** An isotp refusal (`send` false: transfer in flight) shall be SEND_RESULT_BUSY: the identical
request shall be re-offered on a later loop pass, with no `on_error`, no counter, no backoff and no
failure count; a polled slot shall be released by `cancel_in_flight`.
*Acceptance:* with isotp busy for one pass, the poll is sent on the next pass, `requests_sent` is 1,
no error, no suspension; a busy queued `uds.read` stays queued and a busy raw request stays pending,
and each is later sent byte-identical.
*Source:* `uds/uds.cpp:353-356`, `:374-376`, `:391-397`, `:443`; `uds/uds_sched.h:183`.

**UDS-TX-8** Once isotp accepted a request, the hub shall not send it again: a timed-out or failed
on-demand or raw request shall be dropped, and a failed poll shall be asked again only when the
scheduler next selects it (UDS-SCHED-6).
*Acceptance:* after an on-demand or raw timeout `requests_sent` grows only by the next scheduled poll;
a polled timeout is reissued at 2× and then 4× the interval, not before.
*Source:* `uds/uds.cpp:335-341`, `:572-580`, `:361-369`, `:381-383`.

**UDS-TX-9** The on-demand queue shall hold at most 4 group requests and 1 raw request; a request
beyond that shall be refused at the action with a WARN, false and no `on_error`.
*Acceptance:* a fifth `uds.read` before the queue drains returns false and is never sent; a second
`uds.raw` while one is queued returns false.
*Source:* `uds/uds.cpp:787-797`, `:856-859`; `uds/uds.h:71`.

**UDS-TX-10** `set_enabled(false)` shall stop the hub from issuing any new request — polled, queued
on-demand and raw — without cancelling the one in flight; actions shall still be accepted and queued
while disabled and shall be sent after `set_enabled(true)` unless a port-down edge dropped them
first (as-is, see D4).
*Acceptance:* while disabled, no send attempt for 10 s of polling; a `uds.execute` accepted while
disabled is sent on the first pass after re-enable.
*Source:* `uds/uds.cpp:343-344`, `:799-863`, `:865-870`; `uds/uds.h:480-486`.

**UDS-TX-11** A hub whose catalog does not open or whose ECU does not resolve shall never transmit:
setup shall publish every binding unavailable, log one ERROR and `mark_failed`; each action shall be
refused with `on_error` "catalog or ECU unavailable; request refused, no transmission", raised
synchronously inside the action (as-is, see D6, D8).
*Acceptance:* with an unknown `ecu:`, `uds.read`, `uds.execute` and `uds.raw` return false, three
errors are raised, zero send attempts, the component is failed and every sensor is NaN.
*Source:* `uds/uds.cpp:86-99`, `:411-416`, `:802-804`, `:823-824`, `:840-841`.

**UDS-TX-12** The hub shall not consult the group flags `NEEDS_SESSION`, `NEEDS_SECURITY` or the
security level, and shall emit no session, TesterPresent or SecurityAccess request of its own; a
group needing a session is sent as-is by `uds.execute` (as-is, see D3).
*Acceptance:* no code in `components/uds/` outside `catalog.py` and the flag constants reads those
bits; the only request bytes are catalog group requests and `uds.raw` payloads.
*Source:* `uds/uds_catalog.h:59-64`; `uds/uds.cpp:419-472`.
*Rationale:* the session/security reaction the design's NRC table assumes does not exist.

## 4. Receive and decode (UDS-RX)

**UDS-RX-1** `on_message` with nothing in flight (or no request bytes recorded) shall count a
foreign response and change nothing else.
*Acceptance:* a positive response with the slot idle increments `foreign_responses` only.
*Source:* `uds/uds.cpp:498-501`.

**UDS-RX-2** A response shall be classified in this order: `7F` shorter than 3 bytes → RESP_VERDICT_TOO_SHORT;
`7F <other SID>` → RESP_VERDICT_NOT_OURS; `7F <our SID> <NRC>` → RESP_VERDICT_NEGATIVE; first byte ≠ SID+0x40 → RESP_VERDICT_NOT_OURS;
shorter than `1 + echo_len` → RESP_VERDICT_TOO_SHORT; echo bytes differ → RESP_VERDICT_NOT_OURS; shorter than `resp_min_len`
→ RESP_VERDICT_PARTIAL; else RESP_VERDICT_ACCEPT, with `echo_len` 2 for SID 0x22, 1 for 0x1A/0x21/0x19, 0 otherwise, capped at
`req_len − 1` (as-is, see D1).
*Acceptance:* the host vectors for each branch yield the listed verdict; a stale DID echo is RESP_VERDICT_NOT_OURS.
*Source:* `uds/uds_proto.h:107-124`, `:145-180`.

**UDS-RX-3** RESP_VERDICT_NOT_OURS shall increment `foreign_responses` and RESP_VERDICT_TOO_SHORT `short_responses`; neither
shall complete the request, clear the warning or touch the deadline.
*Acceptance:* a foreign answer while waiting leaves the warning set, and the later real answer
still completes the request; a foreign answer 100 ms after `on_sent` leaves the timeout at 150 ms,
for a poll and for an on-demand or raw request.
*Source:* `uds/uds.cpp:505-514`.

**UDS-RX-4** NRCs shall be classed `0x78` NRC_CLASS_PENDING, `0x21`/`0x22` NRC_CLASS_BUSY, `0x31` NRC_CLASS_UNSUPPORTED,
`0x33`/`0x35` NRC_CLASS_DENIED, every other code NRC_CLASS_OTHER; every RESP_VERDICT_NEGATIVE shall increment `negative_responses`
and set `last_nrc`.
*Acceptance:* each NRC row of the table classifies as listed.
*Source:* `uds/uds_proto.h:51-75`; `uds/uds.cpp:515-519`.

**UDS-RX-5** NRC 0x78 shall re-arm the deadline to now + P2* and keep waiting, at most 5 times in a
row per request; the 6th consecutive 0x78 shall fail the request with "too many 'response pending'
answers".
*Acceptance:* after a 0x78 at t, no timeout before t + 2000 ms and one at t + 2000 ms, for a poll and
for an on-demand or raw request; six 0x78 in a row produce one `on_error` with NRC 0x78.
*Source:* `uds/uds.cpp:546-559`; `uds/uds.h:77`.
*Rationale:* without the bound an ECU answering only 0x78 holds the single slot and stops all polling.

**UDS-RX-6** NRC_CLASS_UNSUPPORTED and NRC_CLASS_DENIED shall publish the group's bindings unavailable and raise
`on_error` "group unsupported" with the NRC; a polled request shall also suspend its group for the
rest of the run and count `groups_suspended`; an on-demand one shall not suspend anything (as-is, see D3).
*Acceptance:* a polled 0x31 sets the warning, raises one error and the group is never sent again.
*Source:* `uds/uds.cpp:560-565`, `:582-597`.

**UDS-RX-7** NRC_CLASS_BUSY and NRC_CLASS_OTHER shall fail the request: a poll counts a failure in the scheduler
(backoff, threshold), and `on_error` "negative response" with the NRC is raised (as-is, see D2).
*Acceptance:* a polled `7F 22 21` sets the warning and raises exactly one error.
*Source:* `uds/uds.cpp:566-580`.

**UDS-RX-8** RESP_VERDICT_ACCEPT and RESP_VERDICT_PARTIAL shall both count as success: increment `responses_accepted` (RESP_VERDICT_PARTIAL
also `partial_responses`), clear the component warning, decode a group request into its bindings
(raw: DEBUG log only, nothing decoded or delivered), report success to the scheduler for a poll, and
free the slot.
*Acceptance:* after failures, one accepted answer clears the warning; a 0x78 or a foreign answer does not.
*Source:* `uds/uds.cpp:525-542`.

**UDS-RX-9** The response deadline shall start when isotp reports the request sent (`on_sent`):
P2 from then; while isotp is receiving the response the deadline shall slide to now + P2 each loop
pass; on expiry the request shall fail with `timeouts`+1 and `on_error` "response timeout" (poll)
or "response timeout (on demand)" (on-demand, raw); a poll timeout counts a scheduler failure.
While isotp is still sending, only isotp's own timers bound the slot (as-is, see D9).
*Acceptance:* a request accepted at 0 and fully sent at 500 times out at 650, not at 649 and not
before; a response receiving from 49 to 500 extends the deadline; both survive the `millis()` wrap.
*Source:* `uds/uds.cpp:316-341`, `:474-484`; `uds/uds_sched.h:82`, `:164-167`, `:187-197`.

**UDS-RX-10** An isotp error shall be handled as: `PORT_DOWN` → abort per UDS-HLT-2; any other error
with a request in flight → fail it with `on_error` "transport error" (nrc 0) without waiting for P2;
with nothing in flight → ignored.
*Acceptance:* a TIMEOUT while sending sets the warning, raises one error, counts no timeout, and the
poll is reissued at 2× interval.
*Source:* `uds/uds.cpp:622-630`.

**UDS-RX-11** A numeric field shall be extracted per [format §5.1](uds-catalog-format.md#51-extraction--normative-algorithm):
element `k` at `bit_pos + k·repeat_stride`, MSB-first across bytes, then BYTESWAP over
`ceil(bit_size/8)` bytes, then sign extension for SIGNED; `bit_size` 1–64; a field not fully inside
the response shall not be read and shall be not available.
*Acceptance:* the hand-computed vectors and the 64-bit spec vectors decode exactly; every width
1–64 round-trips; a field past the response end returns false.
*Source:* `uds/uds_decode.h:36-105`.

**UDS-RX-12** ASCII and HEXDUMP fields shall require byte alignment of position and size; ASCII
copies the bytes and NUL-terminates, HEXDUMP renders uppercase hex pairs; a misaligned, uncovered
or over-capacity field is not available.
*Acceptance:* an unaligned HEXDUMP field yields 0 characters; `0xAB 0x0C` renders `AB0C`.
*Source:* `uds/uds_decode.h:114-170`; `uds/uds.cpp:678-696`.

**UDS-RX-13** Scale rows shall be tried in table order and the first row whose `[low, high]`
contains the raw value wins: INVALID → not available (keeping a row text), TEXT → text, else
`raw·factor + offset`; no matching row → not available; no rows → the raw value; an unsigned raw
above `INT64_MAX` matches no row.
*Acceptance:* sentinel, enum, first-match, no-match, INVALID-without-text, passthrough and
negative-bound vectors decode as listed.
*Source:* `uds/uds_decode.h:197-238`.

**UDS-RX-14** On a RESP_VERDICT_PARTIAL response each bound field shall be decoded only if covered; an uncovered
binding shall be marked unavailable and count `fields_uncovered` once per uncovered episode (until
it decodes again), and log one WARN by name once per run, without flapping.
*Acceptance:* two RESP_VERDICT_PARTIAL answers that both miss a field publish it unavailable once, count once and log once.
*Source:* `uds/uds.cpp:636-676`; `uds/uds_decode.h:36-42`.

**UDS-RX-15** A text binding shall publish the ASCII/HEXDUMP text, or the matched scale row's text;
with no text it shall publish `""` and count `decode_unmatched`; a numeric binding that is not
available shall count `decode_unmatched`; an INVALID row with text shall publish that text and not
count `decode_unmatched` (as-is, see D13).
*Acceptance:* no matching row publishes `""` and counts one; an INVALID row with text publishes that
text and leaves `decode_unmatched` unchanged.
*Source:* `uds/uds.cpp:650-658`, `:678-696`.

**UDS-RX-16** `on_message` shall publish no entity state; `loop()` shall publish at most 8 dirty
bindings per pass, round-robin, a sensor as its value or NaN, a text sensor as its text or `""`, and
fire `on_value` once per published binding.
*Acceptance:* a response marking 20 bindings dirty publishes 8, 8, 4 over three passes and none
from inside `on_message`.
*Source:* `uds/uds.cpp:698-730`; `uds/uds.h:53`.

## 5. Scheduling (UDS-SCHED)

**UDS-SCHED-1** Polling shall be per group: one poll-table entry per resolved polled group, with the
minimum `update_interval` across that group's polled bindings; `never` bindings and unresolved
bindings add no entry; a full table shall log a WARN and leave the group unpolled.
*Acceptance:* three bindings of one group at 10 s, 20 s and `never` give one entry of 10 s.
*Source:* `uds/uds.cpp:229-257`; `uds/uds_sched.h:114-126`.

**UDS-SCHED-2** A new entry shall be due at setup time, and every entry shall be polled again at
`interval` after a success.
*Acceptance:* the first poll leaves on the first loop pass; the next one at last success + interval.
*Source:* `uds/uds_sched.h:119`, `:202-214`.

**UDS-SCHED-3** One request shall be in flight per hub; the slot shall go first to a queued raw
request, then to the on-demand queue in FIFO order, then to the most overdue non-suspended polled
group (lowest slot on ties).
*Acceptance:* with a raw request, two reads and a due poll pending, the wire order is raw, read 1,
read 2, poll.
*Source:* `uds/uds.cpp:351-409`; `uds/uds_sched.h:138-160`.

**UDS-SCHED-4** All due and deadline comparisons shall be modular (`now − due < 2^31`), and an
interval ≥ 2^31 ms shall be refused at `add`.
*Acceptance:* ordering and deadlines hold across the 32-bit `millis()` wrap.
*Source:* `uds/uds_sched.h:82`, `:114-116`, `:147-149`.

**UDS-SCHED-5** A success shall reset the failure streak and backoff and clear the unavailable flag.
*Acceptance:* after failures, one success restores the plain interval.
*Source:* `uds/uds_sched.h:202-214`.

**UDS-SCHED-6** A failure shall set the next poll at now + backoff, where backoff doubles the
previous backoff (seeded with the interval, 1 ms floor for a 0 interval) while that previous value
is ≤ 30 s, and is 60 s once it exceeds 30 s (as-is, see D5).
*Acceptance:* with a 1 s interval the retries are at +2, +4, +8, +16, +32, +60, +60 s.
*Source:* `uds/uds_sched.h:221-241`; `SCHED_BACKOFF_CAP_MS` `:52`.

**UDS-SCHED-7** The failure that reaches `max_consecutive_failures` shall publish the group's
bindings unavailable exactly once; polling shall continue backed off, and the next success shall
republish real values.
*Acceptance:* with threshold 3, the third failure signals once and the fourth does not.
*Source:* `uds/uds_sched.h:236-240`; `uds/uds.cpp:327-333`, `:574-577`.

**UDS-SCHED-8** A suspended group shall never be selected again in this run.
*Acceptance:* after `suspend`, `next` never returns the slot however much time passes.
*Source:* `uds/uds_sched.h:145-146`, `:245-251`.

**UDS-SCHED-9** Releasing a slot without a verdict (`cancel_in_flight`: isotp busy, port down) shall
change no failure count, backoff or due time.
*Acceptance:* the same group is selected on the next pass with an unchanged entry.
*Source:* `uds/uds_sched.h:183`; `uds/uds.cpp:395`, `:602-603`.

**UDS-SCHED-10** A silent ECU shall fail only its own group, and other groups shall keep being polled.
*Acceptance:* one group that never answers does not stop another from completing.
*Source:* `uds/uds_sched.h:187-197`; `uds/uds.cpp:323-334`.

## 6. Catalog loader (UDS-CAT)

The format document is normative; each ID below is one reader MUST of it that code enforces, plus
two compiler obligations the format names. The device reader is `uds/uds_catalog.h`, the
config-time reader `uds/catalog.py` `read_catalog` (stricter: it also validates every record).

**UDS-CAT-1** Both readers shall refuse a blob whose magic is not `ESPDCAT\0` or whose
`format_version` ≠ 1 ([§2](uds-catalog-format.md#2-header--64-bytes-at-offset-0) step 1).
*Acceptance:* `open()` and `read_catalog` refuse a flipped magic byte and version 2.
*Source:* `uds/uds_catalog.h:201-206`; `uds/catalog.py:879-884`.

**UDS-CAT-2** Both readers shall refuse `total_size` outside `[0x50, mapped size]`, and accept a
mapping larger than `total_size` (step 2).
*Acceptance:* `total_size` 0x4F and mapped+1 are refused; a 256 KB mapping of a small blob opens.
*Source:* `uds/uds_catalog.h:207-210`; `uds/catalog.py:886-887`.

**UDS-CAT-3** Both readers shall refuse a non-empty table that is not 4-aligned or not inside
`[0x50, total_size)`, and shall not check the offset of an empty table (step 3).
*Acceptance:* each table moved out of bounds or misaligned is refused; a vacuous table opens.
*Source:* `uds/uds_catalog.h:228-238`, `:418-425`; `uds/catalog.py:891-900`.

**UDS-CAT-4** Both readers shall refuse pools outside `[0x50, total_size)` and a string pool that is
empty or not NUL at its first and last byte (step 4).
*Acceptance:* each case is refused.
*Source:* `uds/uds_catalog.h:241-248`, `:429-433`; `uds/catalog.py:914-921`.

**UDS-CAT-5** Both readers shall refuse a blob whose CRC-32 (IEEE) over `[64, total_size)` differs
from the header (step 5).
*Acceptance:* one flipped payload byte is refused; `crc32("123456789")` = `0xCBF43926`.
*Source:* `uds/uds_catalog.h:120-128`, `:251-252`; `uds/catalog.py:925-926`.

**UDS-CAT-6** The device reader shall never read outside the mapped region: record accessors
bounds-check indices, `request_bytes` refuses a range outside the request pool, an out-of-pool
string ref reads `""`, and a blob truncated at any length is refused without a fault.
*Acceptance:* the every-length truncation fuzz under ASan/UBSan passes; out-of-range indices return false.
*Source:* `uds/uds_catalog.h:196-199`, `:272-340`, `:346-365`.

**UDS-CAT-7** Readers shall not reject a blob for non-zero reserved fields or unknown flag bits
([§1](uds-catalog-format.md#1-conventions), [§9](uds-catalog-format.md#9-versioning)).
*Acceptance:* reserved header words and an undefined header flag set still open; an unknown index
kind is ignored by the Python reader.
*Source:* `uds/uds_catalog.h:196-256` (no such check); `uds/catalog.py:1016-1027`.

**UDS-CAT-8** Name lookup shall binary-search the hash index, walk equal hashes, and resolve only
an entry of the asked kind whose own `name_ref` string equals the query and whose target is in
range (and, for groups, inside the resolved ECU's range); anything else is a miss
([§7](uds-catalog-format.md#7-name-index--12-bytes-per-entry)).
*Acceptance:* a forged FNV collision misses; an alias resolves to its merged group; an out-of-range
target misses; two ECUs with equal group names resolve each to its own group.
*Source:* `uds/uds_catalog.h:378-412`, `:435-445`; `uds/uds.cpp:191-198`.

**UDS-CAT-9** String refs shall be pool-relative and ref 0 shall read as `""`.
*Acceptance:* ref 0 and out-of-pool refs return `""`; an index entry with name_ref 0 never matches a
non-empty query.
*Source:* `uds/uds_catalog.h:361-365`.

**UDS-CAT-10** A group whose `sid` differs from its first request byte shall not be used: the
Python reader refuses the blob, the device refuses to build the request (UDS-TX-5).
*Acceptance:* both refuse a group with `sid` 0x22 and request `2E …`.
*Source:* `uds/catalog.py:1053-1056`; `uds/uds_proto.h:37-39`.

**UDS-CAT-11** A catalog that fails any check, or an ECU that does not resolve (`ecu:` not found;
no `ecu:` and not exactly one ECU), shall leave the hub inert per UDS-TX-11, with the reason in the
setup ERROR and in `dump_config` (as-is, see D11).
*Acceptance:* a corrupt embedded blob gives a failed component, NaN entities and no send attempt.
*Source:* `uds/uds.cpp:86-99`, `:125-189`, `:876-883`.

**UDS-CAT-12** A flashed catalog whose CRC differs from the one recorded at `esphome config` shall
be used, with one WARN at setup and in `dump_config`; bindings resolve by name, and a name that no
longer resolves (or an element beyond `repeat_count`) leaves that entity unavailable with one WARN.
*Acceptance:* a different-CRC catalog opens and polls; a binding to a vanished field publishes NaN.
*Source:* `uds/uds.cpp:101-118`, `:200-227`, `:892-901`.

**UDS-CAT-13** The compiler shall refuse a group whose field names cannot be made distinct
([§5.1a](uds-catalog-format.md#51a-field-names-are-unique-within-a-group--the-compilers-obligation)).
*Acceptance:* duplicate names in one group raise; equal names in two groups are fine.
*Source:* `uds/catalog.py:507-606` (`_check_limits`).

**UDS-CAT-14** The compiler shall refuse every breach of the [§8 limits](uds-catalog-format.md#8-limits-and-what-the-compiler-must-enforce)
and the field geometry rules: record counts ≤ 65534, `bit_size` 1–64 (blocks 8–248, byte-aligned),
bit end ≤ 65535, `req_len` 1–255, fields in bit order, array stride ≥ size, security level ≤ 15.
*Acceptance:* each breach raises `LimitError`.
*Source:* `uds/catalog.py:507-606`.

## 7. Port health and the transmit switch (UDS-HLT)

**UDS-HLT-1** The hub shall detect a port-health change on the first loop pass that sees it and
log it once per transition: WARN "CAN port <cause>" naming bus-off, not running or transmit
switched off, and INFO "CAN port recovered"; a healthy port shall log no health line.
*Acceptance:* over repeated down/up cycles, one WARN and one recovery line per cycle.
*Source:* `uds/uds.cpp:282-302`.

**UDS-HLT-2** On a down edge the hub shall, before any user callback, empty the on-demand queue and
raw slot, abort the in-flight request without a scheduler verdict, then raise one `on_error`
"CAN port down" (nrc 0) per aborted and per dropped request, set the warning and publish the polled
bindings unavailable while keeping `never` bindings' values; an isotp `PORT_DOWN` error shall abort
the in-flight request the same way, at most once; the queue drop and the unavailable publish happen
on the loop's down edge.
*Acceptance:* an in-flight poll plus two queued requests give 3 errors and an empty queue as seen
from inside the callbacks; the poll entry's failure count and due time are unchanged.
*Source:* `uds/uds.cpp:284-299`, `:599-610`, `:623-625`, `:732-740`.

**UDS-HLT-3** While port health is not `UP`, the hub shall issue no request, and each action shall
be refused (false, DEBUG log) with its `on_error` "CAN port down; request refused, no transmission"
deferred to the next `loop()` pass.
*Acceptance:* 20 passes down give 0 attempts; an `on_error` that re-issues an action never recurses
deeper than 1 and each refusal is reported exactly once.
*Source:* `uds/uds.cpp:278-281`, `:303-305`, `:612-620`.

**UDS-HLT-4** After recovery, polling shall resume on the ordinary schedule with no outage backoff,
and nothing dropped while down shall be replayed.
*Acceptance:* after down/up, the next poll leaves on the next due time; no queued action is sent.
*Source:* `uds/uds.cpp:300-302`, `:343-344`.

**UDS-HLT-5** The transmit switch off (`TX_OFF`) shall behave as a down port for UDS-HLT-1 to -4,
and the abort log shall name "transmit switched off".
*Acceptance:* the switch-off variants of the port-down tests pass with the switch cause in the log.
*Source:* `uds/uds.cpp:285`, `:606-608`, `:616-617`; `can_gateway/gateway_core.h:53-60`.

**UDS-HLT-6** The component warning shall be set by every request failure, by the port's down edge,
by every send-time refusal (`send_request_`, `send_group_`, `check_ready_`) and by a raw request
over isotp's `max_message_size` at the action, and cleared only by an accepted (or partial)
response; the WARN-only refusals at the action (queue full, unknown or non-SAFE_READ `uds.read`,
`allow_active_services` false, unknown-group `uds.execute`, raw outside 1..32 bytes, raw slot
busy) and the deferred port-down refusals do not set it.
*Acceptance:* timeout, transport error, `7F 22 21` and `7F 22 31` each set the warning once; a
foreign answer or 0x78 leaves it set; a positive answer clears it; an oversized raw request sets it
at the action; a non-SAFE_READ or unknown `uds.read`, a refused `uds.execute`, an unknown-group
`uds.execute` with `allow_active_services` true, a raw of 0 or 33 bytes, a busy raw slot and a
full queue leave it clear.
*Source:* `uds/uds.cpp:286`, `:414`, `:439`, `:449`, `:457`, `:531`, `:605`, `:750`, `:760`, `:852`;
WARN-only: `:788-790`, `:808-815`, `:825-827`, `:830-833`, `:842-849`, `:856-858`; deferred: `:303-304`.

## 8. Counters, sensors and logs (UDS-STAT)

**UDS-STAT-1** `requests_sent` shall count requests isotp accepted (polled, on-demand, raw), never a
SEND_RESULT_BUSY or SEND_RESULT_UNSENDABLE attempt; `timeouts` shall count deadline expiries; `groups_suspended` suspensions
by NRC or SEND_RESULT_UNSENDABLE.
*Acceptance:* a busy-then-sent poll counts 1; each P2 expiry counts 1; an unsafe or oversized
polled group counts 1 suspension.
*Source:* `uds/uds.cpp:368`, `:470`, `:329`, `:338`, `:402`, `:588`.

**UDS-STAT-2** The hub shall keep `negative_responses`, `last_nrc`, `foreign_responses`,
`short_responses`, `partial_responses`, `fields_uncovered`, `decode_unmatched` and
`responses_accepted` as described in §4; `foreign_responses` and `short_responses` have getters but
no sensor.
*Acceptance:* each counter moves by one on its event and on nothing else.
*Source:* `uds/uds.h:220-235`; `uds/sensor.py:44-67`.

**UDS-STAT-3** `UdsDiagnostics` shall publish each configured counter at its update interval
(default 60 s) only when the value changed since its last publish.
*Acceptance:* two updates with unchanged counters publish once.
*Source:* `uds/uds.cpp:941-959`; `uds/sensor.py:88-103`.

**UDS-STAT-4** `on_error` shall receive a static reason string (`x.what`, never a formatted buffer)
and the raw NRC, 0 for timeouts, transport and refusal errors; the group name goes to the log only.
*Acceptance:* a retained `UdsError` still reads its original reason after later errors.
*Source:* `uds/uds.h:97-103`; `uds/uds.cpp:749-774`.

**UDS-STAT-5** `on_value` shall receive per published binding the field name, catalog unit, text
(`""` for numeric), value (NaN when not valid) and validity.
*Acceptance:* a published numeric binding delivers its catalog unit and value.
*Source:* `uds/uds.h:89-95`; `uds/uds.cpp:724-728`.

**UDS-STAT-6** Every hub log line outside `dump_config` shall start with the hub's YAML id, and
`dump_config` shall name it in its first line.
*Acceptance:* two hubs on one catalog emit distinguishable `catalog ok:` lines.
*Source:* `uds/uds.h:172`, `:303`; `uds/__init__.py:737`.

**UDS-STAT-7** `dump_config` shall report what was found, not what was configured: catalog source
and size, CRC against the config-time value, ECU ids, P2/P2*, polled groups with interval,
unresolved bindings, partial/uncovered counts, and whether active services are ALLOWED.
*Acceptance:* an unavailable catalog prints the reason and "This hub sends nothing".
*Source:* `uds/uds.cpp:876-938`.

## 9. Configuration rules (UDS-V)

**ID convention.** `uds/__init__.py:13-27` numbers the validation rules U1–U13 "so test names and
error messages stay traceable"; they are kept as **UDS-U1**…**UDS-U13**. Uncited rules are numbered
from UDS-U14 on, each *(new ID, uncited in code)*. All rules are enforced at `esphome config` time
(schema or `FINAL_VALIDATE_SCHEMA`) except UDS-U23, which is codegen; a rejected config produces no
firmware. Catalog reads at config time use `uds/catalog.py`, the same module the compiler uses.

**UDS-U1** `catalog:` shall name exactly one source, `partition:` or `embed: true`, and `size:` only
with `partition:`.
*Acceptance:* neither, both, and `size:` with `embed` are rejected.
*Source:* `uds/__init__.py:365-379`.

**UDS-U2** `catalog.file` shall be readable and pass every format §2 check; codegen shall emit the
file's header CRC.
*Acceptance:* missing, corrupt and truncated files are rejected; the emitted CRC equals bytes 0x10–0x13.
*Source:* `uds/__init__.py:167-193`, `:740-741`.

**UDS-U3** A partition shall be a non-zero multiple of 4 KB (default 256 KB), at least the blob
size, and labelled 1–16 characters of `[A-Za-z0-9_]`; an embedded blob over 64 KB shall warn.
*Acceptance:* `1000` bytes and labels with `-` or 17 characters are rejected; an exact fit is accepted.
*Source:* `uds/__init__.py:312-346`, `:381-398`.

**UDS-U4** `ecu:` shall resolve, and shall be required when the catalog holds more than one ECU.
*Acceptance:* an unknown ECU is rejected listing the catalog's ECUs.
*Source:* `uds/__init__.py:197-213`.

**UDS-U5** `field:` shall resolve, and an unknown name shall list close matches.
*Acceptance:* a typo lists the intended field.
*Source:* `uds/__init__.py:247-272`.

**UDS-U6** A `field:` present in several groups shall require `service:`, and the error shall name
the candidate groups.
*Acceptance:* an ambiguous field without `service:` is rejected naming each group and DID.
*Source:* `uds/__init__.py:273-281`.

**UDS-U7** `service:` shall resolve by canonical name, any original service qualifier, or a DID
(`0x0000`–`0xFFFE`, int or `0x…` string), within the selected ECU.
*Acceptance:* all three forms resolve to the same group; an unknown DID is rejected; `0xFFFF` is refused.
*Source:* `uds/__init__.py:216-239`, `:349-362`.

**UDS-U8** `element:` (0–254) shall be below the field's `repeat_count`, and the error shall name both
numbers.
*Acceptance:* element 4 of a 4-element field is rejected with "4 element(s)" and "0..3".
*Source:* `uds/__init__.py:282-288`, `:779`.

**UDS-U9** A numeric field shall be declared under `sensor:`; ASCII, HEXDUMP and enumerated fields
under `text_sensor:`.
*Acceptance:* each wrong platform is rejected naming the right one.
*Source:* `uds/__init__.py:798-821`.

**UDS-U10** `uds.read` shall accept SAFE_READ groups only, whatever `allow_active_services` says.
*Acceptance:* a read of a 0x31 group is rejected with and without the flag.
*Source:* `uds/__init__.py:642-651`.

**UDS-U11** `uds.execute` and `uds.raw` shall be rejected unless their own hub sets
`allow_active_services: true`, wherever in an automation they appear.
*Acceptance:* both are rejected without the flag, including nested, and another hub's flag does not
unlock them.
*Source:* `uds/__init__.py:619-641`.

**UDS-U12** isotp's `max_message_size` shall hold the largest `resp_min_len` and every request of
the groups this hub binds or acts on, and every static `uds.raw` payload; a catalog block size or
STmin differing from isotp's shall be logged as information and an `n_cr_timeout` below P2* as a
warning; a missing isotp block skips the check.
*Acceptance:* an 11-byte response against an 8-byte transport is rejected naming 11, 8 and
OVERFLOW_LOCAL.
*Source:* `uds/__init__.py:468-538`, `:654-667`.

**UDS-U13** One hub per isotp instance, and hubs sharing a catalog partition shall agree on its size.
*Acceptance:* two hubs on one isotp id are rejected naming `set_consumer`; a shared partition with
two sizes is rejected.
*Source:* `uds/__init__.py:551-579`.

**UDS-U14** *(new ID, uncited in code)* A polled binding (`update_interval` ≠ `never`) shall bind a
SAFE_READ group.
*Acceptance:* a polled binding to a 0x31 group is rejected; the same binding with `never` is valid.
*Source:* `uds/__init__.py:541-548`, `:602`, `:796`.

**UDS-U15** *(new ID, uncited in code)* On a port with `listen_only: true`, a hub shall have no
polled binding and no `uds.read`/`uds.execute`/`uds.raw` action; an idle hub and `never` bindings stay valid.
*Acceptance:* each case is rejected with "transmits and could never send".
*Source:* `uds/__init__.py:588-601`, `:624-629`.

**UDS-U16** *(new ID, uncited in code)* `allow_active_services` shall default to false and
`max_consecutive_failures` shall default to 3 within 1–255.
*Acceptance:* the defaults are false and 3; 0 and 256 are rejected.
*Source:* `uds/__init__.py:424-428`.

**UDS-U17** *(new ID, uncited in code)* A hub shall have at most 255 distinct polled groups and
65535 bindings, and a finite `update_interval` shall be at most 2147483647 ms.
*Acceptance:* 256 polled groups, 65536 bindings and 2^31 ms are rejected; 256 bindings of one group pass.
*Source:* `uds/__init__.py:608-617`, `:856-865`.

**UDS-U18** *(new ID, uncited in code)* A text binding shall fit its 64-byte slot: HEXDUMP
`bit_size/4`, ASCII `bit_size/8`, enum longest UTF-8 text, each plus NUL.
*Acceptance:* a 40-byte HEXDUMP field is rejected.
*Source:* `uds/__init__.py:822-841`.

**UDS-U19** *(new ID, uncited in code)* A bound group's request and a static `uds.raw` payload
shall be 1–32 bytes.
*Acceptance:* a 33-byte group request and a 33-byte raw list are rejected.
*Source:* `uds/__init__.py:842-847`, `:948-955`.

**UDS-U20** *(new ID, uncited in code)* A `platform: uds` sensor shall be a value sensor (has
`field:`, default `update_interval` 60 s, unit from the catalog unless YAML sets one) or a
diagnostics block (at least one counter); a text sensor defaults to `never`.
*Acceptance:* neither shape is rejected; defaults are 60 s and `never`; the catalog unit appears.
*Source:* `uds/sensor.py:78-131`; `uds/text_sensor.py:20-29`.

**UDS-U21** *(new ID, uncited in code)* The component shall be accepted only on ESP32 with ESP-IDF.
*Acceptance:* an Arduino or non-ESP32 config is rejected.
*Source:* `uds/__init__.py:413-415`.

**UDS-U22** *(new ID, uncited in code)* Codegen shall emit names, never indices, for bindings and
group actions (`service:` turned into the canonical group name).
*Acceptance:* generated `add_sensor_binding`/`set_group` calls carry canonical names.
*Source:* `uds/__init__.py:848-853`, `:874-887`, `:914-921`.

**UDS-U23** *(new ID, uncited in code)* Codegen shall size the binding, text-slot and poll-slot
arrays from the config before any binding is added, and request each named partition (data,
subtype 0x06) once however many hubs share it.
*Acceptance:* the two-hub shared-partition fixture compiles with one `diag` partition.
*Source:* `uds/__init__.py:696-759`.

## 10. Traceability

Host tests are named as the harness prints them. `tests/host/test_uds_{catalog,decode,proto,sched}.cpp`
run the freestanding headers on blobs from `tests/host/uds_blob_builder.h`;
`tests/host/test_uds_fixture.cpp` reads the Python compiler's own `tests/uds/fixtures/mini.dcat`;
`tests/host/test_glue_uds_hub.cpp` compiles the real `uds.cpp` against `tests/host/uds_stubs/`,
whose isotp stub models `port_health()` through the real `tx_state()`, the switch, a busy and a
capacity refusal, `complete_send()` and `receiving()`. pytest lives in `tests/uds/`. Host tests run
with ASan/UBSan by default (`tests/host/Makefile:32`). Status: **covered** (the tests assert the
acceptance criterion; for a requirement marked `(as-is, see D<n>)`, covered means an `_as_is` test
pins the as-is behavior its acceptance states. That is an as-is reproduction, not acceptance of the
behavior, and a fix to D<n> inverts it), **partial** (they assert part;
the GAP line names the rest), **GAP (host|compile|bench)**. The compile fixtures `tests/components/uds/test.esp32-c6-idf.yaml`
(embedded mini catalog) and `test-partition.esp32-c6-idf.yaml` (two hubs on one mapped partition,
`uds.read`) prove that code generates and compiles; they assert no behavior.

| ID | Test(s) | Status |
|---|---|---|
| UDS-TX-1 | `tests/host/test_glue_uds_hub.cpp: uds_hub_unresolved_ecu_refuses_every_action`, `uds_hub_port_down_suppresses_polls_and_resumes`, `uds_hub_switch_off_suppresses_polls_and_resumes`, `uds_hub_disable_does_not_cancel_in_flight` (disabled: no attempt for 10 s), `uds_hub_p2_waits_for_transmission_for_poll_ondemand_and_raw` (in flight: no attempt until the slot is free); `tests/uds/test_acceptance.py::test_send_has_one_production_call_site` (`.cpp` and `.h`) | covered |
| UDS-TX-2 | `tests/host/test_glue_uds_hub.cpp: uds_hub_unsafe_poll_refused_even_with_active_services`, `uds_hub_explicit_execute_preserves_active_permission` | covered |
| UDS-TX-3 | `tests/host/test_glue_uds_hub.cpp: uds_hub_active_default_refuses_execute_and_raw`, `uds_hub_active_refused_again_at_send` | covered |
| UDS-TX-4 | `tests/host/test_glue_uds_hub.cpp: uds_hub_duplicate_group_names_resolve_within_selected_ecu` (lookup scoping), `uds_hub_group_outside_selected_ecu_refused` | covered |
| UDS-TX-5 | `tests/host/test_uds_proto.cpp: uds_proto_build_request_from_group` (the buffer cap: a request wider than the buffer builds nothing; the lying sid; out of the pool); `tests/host/test_uds_catalog.cpp: uds_catalog_request_bytes_refuse_a_lying_group`; `tests/host/test_uds_fixture.cpp: uds_fixture_request_bytes_are_the_request`, `uds_fixture_build_request_assembles_every_group`; `tests/host/test_glue_uds_hub.cpp: uds_hub_invalid_group_request_is_refused_before_transport` (end to end; its 33-byte `req_len` is refused by the pool bounds before the cap) | covered |
| UDS-TX-6 | `tests/host/test_glue_uds_hub.cpp: uds_hub_oversized_raw_fails_once_and_polling_progresses` (oversized raw: the exact reason, only the poll on the wire), `uds_hub_oversized_group_is_suspended_once`, `uds_hub_oversized_ondemand_does_not_starve_next_group`, `uds_hub_queued_raw_capacity_rechecked_at_send`, `uds_hub_catalog_refusal_synchronous_as_is` (the error raised inside the action; as-is reproduction of D6, not acceptance) | covered |
| UDS-TX-7 | `tests/host/test_glue_uds_hub.cpp: uds_hub_busy_transport_retries_safe_poll_without_error`, `uds_hub_busy_raw_retries_and_sends_at_capacity`, `uds_hub_busy_ondemand_retries_byte_identical`; `tests/host/test_uds_sched.cpp: uds_sched_cancel_in_flight_is_not_a_failure` | covered |
| UDS-TX-8 | `tests/host/test_glue_uds_hub.cpp: uds_hub_p2_waits_for_transmission_for_poll_ondemand_and_raw` (after a timeout the next request is the poll, and the on-demand or raw bytes never go out again), `uds_hub_failed_ondemand_and_raw_are_not_resent` (the same after a transport error), `uds_hub_transport_failure_while_sending_does_not_wait_for_p2` | covered |
| UDS-TX-9 | `tests/host/test_glue_uds_hub.cpp: uds_hub_queue_limits_and_priority` | covered |
| UDS-TX-10 | `tests/host/test_glue_uds_hub.cpp: uds_hub_port_down_refuses_actions_and_drops_queue_no_replay` (actions accepted while disabled), `uds_hub_disable_does_not_cancel_in_flight`, `uds_hub_disabled_holds_actions_as_is` (as-is reproduction of D4, not acceptance) | covered |
| UDS-TX-11 | `tests/host/test_glue_uds_hub.cpp: uds_hub_unresolved_ecu_refuses_every_action` (three refusals, the exact reason, zero send attempts, failed, NaN), `uds_hub_failed_setup_publishes_all_bindings_before_mark_failed`, `uds_hub_catalog_refusal_synchronous_as_is` (each error raised inside its action; as-is reproduction of D6, not acceptance) | covered |
| UDS-TX-12 | `tests/uds/test_acceptance.py::test_session_security_flags_unused_as_is`; `tests/host/test_glue_uds_hub.cpp: uds_hub_guarded_execute_has_no_session_as_is` (both as-is reproduction of D3, not acceptance) | covered |
| UDS-RX-1 | `tests/host/test_glue_uds_hub.cpp: uds_hub_idle_and_unrelated_frames_only_count_their_event` | covered |
| UDS-RX-2 | `tests/host/test_uds_proto.cpp: uds_proto_accepts_a_good_response`, `uds_proto_rejects_wrong_sid`, `uds_proto_rejects_stale_identifier_echo`, `uds_proto_short_but_valid_response_is_partial`, `uds_proto_rejects_a_response_too_short_to_verify`, `uds_proto_rejects_empty_and_null_inputs`, `uds_proto_negative_for_another_sid_is_not_ours`, `uds_proto_malformed_negative_is_too_short`, `uds_proto_echo_len_by_service`, `uds_proto_local_identifier_echo_guards_0x21`, `uds_proto_echo_len_zero_for_other_safe_sids_as_is` (as-is reproduction of D1, not acceptance) | covered |
| UDS-RX-3 | `tests/host/test_glue_uds_hub.cpp: uds_hub_communication_failure_sets_warning` (foreign answer neither clears nor completes), `uds_hub_idle_and_unrelated_frames_only_count_their_event`, `uds_hub_each_receive_counter_changes_only_on_its_event`, `uds_hub_foreign_answer_does_not_extend_deadline` (deadline untouched for poll, on-demand and raw) | covered |
| UDS-RX-4 | `tests/host/test_uds_proto.cpp: uds_proto_classifies_every_nrc_row`; `tests/host/test_glue_uds_hub.cpp: uds_hub_each_receive_counter_changes_only_on_its_event`, `uds_hub_pending_sixth_answer_fails`, `uds_hub_busy_nrc_is_failure_as_is` | covered |
| UDS-RX-5 | `tests/host/test_glue_uds_hub.cpp: uds_hub_pending_before_sent_hook_keeps_extended_deadline` (poll), `uds_hub_ondemand_pending_extends_to_p2_star` (on-demand, raw), `uds_hub_communication_failure_sets_warning` (0x78 keeps waiting), `uds_hub_pending_sixth_answer_fails`; `tests/host/test_uds_sched.cpp: uds_sched_extend_deadline_on_response_pending` | covered |
| UDS-RX-6 | `tests/host/test_glue_uds_hub.cpp: uds_hub_communication_failure_sets_warning` (0x31: warning, one error), `uds_hub_denied_suspends_only_polled_group_as_is` (0x31, and 0x33/0x35 as-is reproduction of D3, not acceptance); `tests/host/test_uds_sched.cpp: uds_sched_suspend_stops_polling_permanently` | covered |
| UDS-RX-7 | `tests/host/test_glue_uds_hub.cpp: uds_hub_communication_failure_sets_warning` (0x21: warning, one error), `uds_hub_busy_nrc_is_failure_as_is` (2× interval, threshold) — both as-is reproduction of D2, not acceptance | covered |
| UDS-RX-8 | `tests/host/test_glue_uds_hub.cpp: uds_hub_communication_failure_sets_warning`, `uds_hub_port_down_retains_ondemand_binding_in_polled_group` (decoded value published), `uds_hub_each_receive_counter_changes_only_on_its_event`, `uds_hub_raw_success_does_not_decode_bindings` | covered |
| UDS-RX-9 | `tests/host/test_glue_uds_hub.cpp: uds_hub_p2_waits_for_transmission_for_poll_ondemand_and_raw`, `uds_hub_p2_start_and_receive_extension_survive_clock_wrap`; `tests/host/test_uds_sched.cpp: uds_sched_silent_ecu_fails_on_its_own_deadline`, `uds_sched_arm_deadline_rebases_from_end_of_transmission`, `uds_sched_deadline_survives_the_counter_wrap` | covered |
| UDS-RX-10 | `tests/host/test_glue_uds_hub.cpp: uds_hub_transport_failure_while_sending_does_not_wait_for_p2`, `uds_hub_communication_failure_sets_warning`, `uds_hub_transport_errors_idle_and_direct_port_down` | covered |
| UDS-RX-11 | `tests/host/test_uds_decode.cpp: uds_extract_unsigned_vectors`, `uds_extract_signed_vectors`, `uds_extract_64_bit`, `uds_extract_every_width_1_through_64`, `uds_extract_repeat_array_with_stride`, `uds_extract_skips_fields_the_response_does_not_cover`, `uds_extract_rejects_degenerate_geometry`; `tests/host/test_uds_fixture.cpp: uds_fixture_64_bit_spec_vectors`; `tests/uds/test_golden_mini.py::test_mini_64_bit_spec_vectors` | covered |
| UDS-RX-12 | `tests/host/test_uds_decode.cpp: uds_extract_ascii`, `uds_extract_hexdump_requires_byte_alignment`, `uds_format_hexdump_uppercase_pairs` | covered |
| UDS-RX-13 | `tests/host/test_uds_decode.cpp: uds_scale_linear`, `uds_scale_sentinel_is_not_available`, `uds_scale_enum_text`, `uds_scale_first_match_wins`, `uds_scale_no_row_matches_is_not_available`, `uds_scale_invalid_without_text_is_still_not_available`, `uds_scale_count_zero_is_raw_passthrough`, `uds_scale_negative_bounds`, `uds_decode_numeric_end_to_end`; `tests/host/test_uds_fixture.cpp: uds_fixture_unsigned_64_never_matches_negative_scale`, `uds_fixture_names_resolve_and_decode` | covered |
| UDS-RX-14 | `tests/host/test_uds_decode.cpp: uds_decode_field_covered_scalar`, `uds_decode_field_covered_array_element_by_element`, `uds_decode_field_covered_rejects_impossible_requests`, `uds_decode_field_covered_matches_field_bytes_for_ascii`; `tests/host/test_glue_uds_hub.cpp: uds_hub_partial_counts_once_until_covered_again` | covered |
| UDS-RX-15 | `tests/host/test_glue_uds_hub.cpp: uds_hub_text_ascii_hex_and_unmatched`, `uds_hub_invalid_row_text_not_unmatched_as_is` (as-is reproduction of D13, not acceptance) | covered |
| UDS-RX-16 | `tests/host/test_glue_uds_hub.cpp: uds_hub_failed_setup_publishes_all_bindings_before_mark_failed` (9 bindings over two slices), `uds_hub_publish_budget_and_value_event` | covered |
| UDS-SCHED-1 | `tests/uds/test_runtime_limits.py::test_many_bindings_share_one_poll_slot` (config dedup); `tests/host/test_glue_uds_hub.cpp: uds_hub_poll_table_deduplicates_minimum_and_skips_never` | covered |
| UDS-SCHED-2 | `tests/host/test_uds_sched.cpp: uds_sched_add_capacity_and_horizon`, `uds_sched_backoff_resets_on_success`; `tests/host/test_glue_uds_hub.cpp: uds_hub_healthy_no_health_lines` (20 polls in 20 intervals) | covered |
| UDS-SCHED-3 | `tests/host/test_uds_sched.cpp: uds_sched_most_overdue_wins`, `uds_sched_one_in_flight`; `tests/host/test_glue_uds_hub.cpp: uds_hub_queue_limits_and_priority` | covered |
| UDS-SCHED-4 | `tests/host/test_uds_sched.cpp: uds_sched_add_capacity_and_horizon`, `uds_sched_due_ordering_across_the_counter_wrap`, `uds_sched_deadline_survives_the_counter_wrap` | covered |
| UDS-SCHED-5 | `tests/host/test_uds_sched.cpp: uds_sched_backoff_resets_on_success` | covered |
| UDS-SCHED-6 | `tests/host/test_uds_sched.cpp: uds_sched_exact_backoff_schedule`, `uds_sched_zero_interval_backoff_still_escapes`; `tests/host/test_glue_uds_hub.cpp: uds_hub_p2_waits_for_transmission_for_poll_ondemand_and_raw`, `uds_hub_large_interval_retries_at_sixty_seconds_as_is` (as-is reproduction of D5, not acceptance) | covered |
| UDS-SCHED-7 | `tests/host/test_uds_sched.cpp: uds_sched_failure_threshold_publishes_unavailable_once`, `uds_sched_deadline_expiry_reaches_the_unavailable_threshold` | covered |
| UDS-SCHED-8 | `tests/host/test_uds_sched.cpp: uds_sched_suspend_stops_polling_permanently`, `uds_sched_success_and_suspend_abandon_the_deadline` | covered |
| UDS-SCHED-9 | `tests/host/test_uds_sched.cpp: uds_sched_cancel_in_flight_is_not_a_failure`, `uds_sched_cancel_with_nothing_in_flight_is_harmless`; `tests/host/test_glue_uds_hub.cpp: uds_hub_port_down_in_flight_reports_once_without_backoff` | covered |
| UDS-SCHED-10 | `tests/host/test_uds_sched.cpp: uds_sched_one_silent_group_does_not_stop_the_others` | covered |
| UDS-CAT-1 | `tests/host/test_uds_catalog.cpp: uds_catalog_rejects_bad_magic`, `uds_catalog_rejects_unknown_version`; `tests/uds/test_validation.py::test_bad_magic`, `::test_wrong_version` | covered |
| UDS-CAT-2 | `tests/host/test_uds_catalog.cpp: uds_catalog_rejects_bad_total_size`, `uds_catalog_oversized_mapping_is_fine`; `tests/uds/test_validation.py::test_total_size_too_small`, `::test_total_size_beyond_region`; `tests/uds/test_roundtrip.py::test_mapped_region_may_exceed_total_size` | covered |
| UDS-CAT-3 | `tests/host/test_uds_catalog.cpp: uds_catalog_rejects_each_table_offset_out_of_bounds`, `uds_catalog_rejects_misaligned_table`; `tests/uds/test_validation.py::test_table_out_of_bounds`, `::test_table_misaligned`, `::test_vacuous_table_offset_is_not_checked` | covered |
| UDS-CAT-4 | `tests/host/test_uds_catalog.cpp: uds_catalog_rejects_pool_out_of_bounds`, `uds_catalog_rejects_string_pool_not_nul_framed`; `tests/uds/test_validation.py::test_string_pool_first_byte_not_nul`, `::test_string_pool_unterminated` | covered |
| UDS-CAT-5 | `tests/host/test_uds_catalog.cpp: uds_catalog_rejects_wrong_crc`, `uds_catalog_crc_matches_ieee_check_value`; `tests/uds/test_validation.py::test_bad_crc` | covered |
| UDS-CAT-6 | `tests/host/test_uds_catalog.cpp: uds_catalog_truncation_fuzz_every_length`, `uds_catalog_accessors_bounds_check_indices`, `uds_catalog_string_refs_degrade_to_empty`, `uds_catalog_request_bytes_refuse_a_lying_group`, `uds_catalog_rejects_null_and_tiny_inputs`; `tests/uds/test_validation.py::test_truncated_at_every_length`, `::test_string_ref_outside_pool` (the config-time reader refuses where the device degrades to `""`) | covered |
| UDS-CAT-7 | `tests/host/test_uds_catalog.cpp: uds_catalog_ignores_reserved_fields_and_unknown_flags`; `tests/uds/test_validation.py::test_reserved_header_fields_are_ignored`, `::test_unknown_index_kind_is_ignored` | covered |
| UDS-CAT-8 | `tests/host/test_uds_catalog.cpp: uds_catalog_find_resolves_each_kind`, `uds_catalog_find_collision_resolves_to_miss`, `uds_catalog_find_walks_equal_hashes_to_the_right_record`, `uds_catalog_find_same_name_different_kinds`, `uds_catalog_find_resolves_a_merged_group_alias`, `uds_catalog_find_rejects_an_out_of_range_target`, `uds_catalog_find_on_empty_index`, `uds_catalog_index_entry_is_twelve_bytes_at_the_documented_offsets`; `tests/host/test_glue_uds_hub.cpp: uds_hub_duplicate_group_names_resolve_within_selected_ecu`; `tests/host/test_uds_fixture.cpp: uds_fixture_group_is_addressable_by_name` | covered |
| UDS-CAT-9 | `tests/host/test_uds_catalog.cpp: uds_catalog_string_refs_degrade_to_empty`, `uds_catalog_find_entry_with_an_empty_name_ref_misses` | covered |
| UDS-CAT-10 | `tests/host/test_uds_proto.cpp: uds_proto_build_request_from_group` (lying sid); `tests/uds/test_acceptance.py::test_reader_refuses_sid_request_disagreement` | covered |
| UDS-CAT-11 | `tests/host/test_glue_uds_hub.cpp: uds_hub_unresolved_ecu_refuses_every_action`, `uds_hub_failed_setup_publishes_all_bindings_before_mark_failed`, `uds_hub_corrupt_catalog_inert_and_dump_reason` | covered |
| UDS-CAT-12 | `tests/host/test_glue_uds_hub.cpp: uds_hub_crc_mismatch_uses_catalog_and_missing_name_is_nan` | covered |
| UDS-CAT-13 | `tests/uds/test_limits.py::test_duplicate_field_names_in_a_group_refused`, `::test_same_name_in_two_groups_is_fine`; `tests/uds/test_golden_mini.py::test_a_group_that_cannot_be_made_unique_fails`, `::test_every_group_has_unique_field_names` | covered |
| UDS-CAT-14 | `tests/uds/test_limits.py::test_numeric_bit_size_over_64`, `::test_bit_size_zero`, `::test_bit_end_over_u16`, `::test_ascii_over_248_bits`, `::test_ascii_not_byte_multiple`, `::test_ascii_unaligned_bit_pos`, `::test_hexdump_beyond_248_bits`, `::test_req_len_zero_and_over_255`, `::test_scale_rows_per_field_over_u8`, `::test_scale_bound_outside_i32`, `::test_repeat_count_over_u8`, `::test_stride_on_a_scalar_refused`, `::test_overlapping_array_elements_refused`, `::test_array_end_beyond_u16`, `::test_fields_out_of_bit_order_refused`, `::test_field_count_over_u16`, `::test_security_level_over_nibble` | covered |
| UDS-HLT-1 | `tests/host/test_glue_uds_hub.cpp: uds_hub_cause_once_per_transition`, `uds_hub_healthy_no_health_lines`, `uds_hub_not_running_health_names_cause_once` | covered |
| UDS-HLT-2 | `tests/host/test_glue_uds_hub.cpp: uds_hub_port_down_refuses_actions_and_drops_queue_no_replay`, `uds_hub_port_down_in_flight_reports_once_without_backoff`, `uds_hub_port_down_publishes_polled_unavailable_once`, `uds_hub_port_down_retains_ondemand_binding_in_polled_group`, `uds_hub_port_down_clears_queue_before_in_flight_callback` | covered |
| UDS-HLT-3 | `tests/host/test_glue_uds_hub.cpp: uds_hub_port_down_suppresses_polls_and_resumes`, `uds_hub_port_down_refuses_actions_and_drops_queue_no_replay`, `uds_hub_port_down_reentrant_refusal_is_deferred_and_recovers` | covered |
| UDS-HLT-4 | `tests/host/test_glue_uds_hub.cpp: uds_hub_port_down_in_flight_reports_once_without_backoff`, `uds_hub_port_down_refuses_actions_and_drops_queue_no_replay`, `uds_hub_port_down_suppresses_polls_and_resumes` | covered |
| UDS-HLT-5 | `tests/host/test_glue_uds_hub.cpp: uds_hub_switch_off_pauses_and_drops_queue_no_replay`, `uds_hub_switch_off_cause_once_per_transition`, `uds_hub_switch_off_in_flight_abort_names_cause`, `uds_hub_switch_off_suppresses_polls_and_resumes`, `uds_hub_switch_off_reentrant_refusal_is_deferred_and_recovers`, `uds_hub_switch_off_single_frame_with_nothing_in_flight_is_ignored` | covered. **GAP (bench)**: switch-off and bus-off against a real ECU on the rig. |
| UDS-HLT-6 | `tests/host/test_glue_uds_hub.cpp: uds_hub_communication_failure_sets_warning`, `uds_hub_unsafe_poll_refused_even_with_active_services`, `uds_hub_transport_failure_while_sending_does_not_wait_for_p2`, `uds_hub_warning_set_by_send_refusals_not_by_action_warn_refusals` | covered |
| UDS-STAT-1 | `tests/host/test_glue_uds_hub.cpp: uds_hub_busy_transport_retries_safe_poll_without_error`, `uds_hub_p2_waits_for_transmission_for_poll_ondemand_and_raw`, `uds_hub_unsafe_poll_refused_even_with_active_services`, `uds_hub_oversized_group_is_suspended_once` | covered |
| UDS-STAT-2 | `tests/host/test_glue_uds_hub.cpp: uds_hub_each_receive_counter_changes_only_on_its_event`, `uds_hub_idle_and_unrelated_frames_only_count_their_event` | covered |
| UDS-STAT-3 | `tests/uds/test_bindings.py::test_diagnostics_shape_accepted`, `::test_every_counter_is_settable_at_once` (schema); `tests/host/test_glue_uds_hub.cpp: uds_diagnostics_publish_only_changed_counters` | covered |
| UDS-STAT-4 | `tests/host/test_glue_uds_hub.cpp: uds_hub_error_reason_survives_delayed_automation` | covered |
| UDS-STAT-5 | `tests/host/test_glue_uds_hub.cpp: uds_hub_publish_budget_and_value_event` | covered |
| UDS-STAT-6 | `tests/host/test_glue_uds_hub.cpp: uds_hub_logs_name_each_hub_and_dump_found_state` | covered |
| UDS-STAT-7 | `tests/host/test_glue_uds_hub.cpp: uds_hub_logs_name_each_hub_and_dump_found_state`, `uds_hub_corrupt_catalog_inert_and_dump_reason`, `uds_hub_crc_mismatch_uses_catalog_and_missing_name_is_nan` | covered |
| UDS-U1 | `tests/uds/test_schema.py::test_embedded_source_accepted`, `::test_partition_source_accepted`, `::test_no_source_rejected`, `::test_both_sources_rejected`, `::test_size_without_partition_rejected` | covered |
| UDS-U2 | `tests/uds/test_schema.py::test_missing_file_rejected`, `::test_corrupt_catalog_rejected`, `::test_truncated_catalog_rejected`, `::test_crc_is_read_from_the_file` | covered |
| UDS-U3 | `tests/uds/test_schema.py::test_partition_size_forms`, `::test_unaligned_partition_size_rejected`, `::test_partition_exactly_big_enough_accepted`, `::test_partition_names_accepted`, `::test_partition_names_rejected`; `tests/uds/test_acceptance.py::test_partition_smaller_than_mini_blob_rejected`, `::test_large_mini_embed_warning` | covered |
| UDS-U4 | `tests/uds/test_gates.py::test_single_ecu_catalog_needs_no_ecu_key`, `::test_named_ecu_accepted`, `::test_unknown_ecu_lists_what_the_catalog_holds`; `tests/uds/test_acceptance.py::test_multi_mini_requires_ecu` | covered |
| UDS-U5 | `tests/uds/test_bindings.py::test_field_resolves_to_its_group`, `::test_unknown_field_lists_close_matches`, `::test_unknown_field_within_a_named_group` | covered |
| UDS-U6 | `tests/uds/test_acceptance.py::test_ambiguous_mini_field_names_both_groups` | covered |
| UDS-U7 | `tests/uds/test_bindings.py::test_service_reference_forms`, `::test_unknown_service_lists_close_matches`, `::test_unknown_did_rejected`, `::test_the_same_string_under_service_resolves_as_a_group`; `tests/uds/test_acceptance.py::test_reserved_did_refused` | covered |
| UDS-U8 | `tests/uds/test_bindings.py::test_array_element_accepted`, `::test_element_defaults_to_zero`, `::test_element_out_of_range_names_both_numbers`, `::test_element_on_a_scalar_rejected` | covered |
| UDS-U9 | `tests/uds/test_bindings.py::test_non_numeric_fields_rejected_on_sensor`, `::test_non_numeric_fields_accepted_on_text_sensor`, `::test_numeric_fields_rejected_on_text_sensor`, `::test_enum_field_on_text_sensor_needs_no_map` | covered |
| UDS-U10 | `tests/uds/test_gates.py::test_read_of_a_safe_group_accepted`, `::test_read_of_an_unsafe_group_rejected`, `::test_read_of_an_unsafe_group_rejected_even_with_the_flag` | covered |
| UDS-U11 | `tests/uds/test_gates.py::test_active_actions_rejected_without_the_flag`, `::test_active_actions_accepted_with_the_flag`, `::test_another_hubs_flag_does_not_unlock_this_one`, `::test_actions_nested_deep_in_an_automation_are_still_gated` | covered |
| UDS-U12 | `tests/uds/test_gates.py::test_transport_too_small_names_both_numbers`, `::test_transport_big_enough_accepted`, `::test_only_the_groups_the_config_reads_are_measured`, `::test_a_group_reached_only_by_an_action_still_counts`, `::test_missing_isotp_config_is_not_an_error`, `::test_short_n_cr_timeout_warns_but_builds`, `::test_block_size_mismatch_is_information_only`; `tests/uds/test_tx_gates.py::test_static_raw_request_capacity`, `::test_template_raw_capacity_checked_at_runtime`, `::test_group_request_capacity` | covered |
| UDS-U13 | `tests/uds/test_gates.py::test_two_hubs_on_one_isotp_instance_rejected`, `::test_two_hubs_on_separate_transports_accepted`, `::test_hubs_may_share_one_catalog_partition`, `::test_shared_partition_with_two_sizes_rejected` | covered |
| UDS-U14 | `tests/uds/test_tx_gates.py::test_unsafe_polled_binding_rejected`, `::test_unsafe_binding_without_polling_remains_valid` | covered |
| UDS-U15 | `tests/uds/test_tx_gates.py::test_polled_binding_on_listen_only_transport_rejected`, `::test_request_actions_on_listen_only_transport_rejected`, `::test_idle_hub_on_listen_only_transport_accepted`, `::test_on_demand_binding_on_listen_only_transport_accepted`, `::test_request_for_other_hub_on_listen_only_transport_accepted` | covered |
| UDS-U16 | `tests/uds/test_schema.py::test_defaults`, `::test_allow_active_services_is_explicit`, `::test_max_consecutive_failures_range` | covered |
| UDS-U17 | `tests/uds/test_runtime_limits.py::test_update_interval_rejects_scheduler_horizon`, `::test_update_interval_accepts_scheduler_boundaries`, `::test_polled_group_capacity`, `::test_binding_capacity`, `::test_many_bindings_share_one_poll_slot` | covered |
| UDS-U18 | `tests/uds/test_bindings.py::test_text_wider_than_the_slot_rejected` | covered |
| UDS-U19 | `tests/uds/test_tx_gates.py::test_static_raw_request_capacity` (capacity side); `tests/uds/test_acceptance.py::test_group_request_thirty_three_bytes_refused`, `::test_static_raw_thirty_three_bytes_refused` | covered |
| UDS-U20 | `tests/uds/test_bindings.py::test_sensor_defaults_to_sixty_seconds`, `::test_text_sensor_defaults_to_never`, `::test_never_becomes_interval_zero`, `::test_sensor_platform_needs_field_or_a_counter`, `::test_diagnostics_shape_accepted`, `::test_catalog_supplies_the_unit`, `::test_yaml_unit_wins`, `::test_unitless_field_gets_no_unit`, `::test_diagnostics_entry_is_not_field_validated` | covered |
| UDS-U21 | `tests/uds/test_acceptance.py::test_unsupported_platform_refused` | covered |
| UDS-U22 | `tests/uds/test_bindings.py::test_service_reference_forms` (`resolved_group` is the canonical name); `tests/uds/test_acceptance.py::test_codegen_uses_canonical_names` (generated `main.cpp` of the compile fixture) | covered |
| UDS-U23 | `tests/components/uds/test-partition.esp32-c6-idf.yaml` (two hubs, one partition, compiles); `tests/uds/test_acceptance.py::test_codegen_uses_canonical_names` (sizing before bindings), `::test_shared_partition_emitted_once` | covered |

## 11. Divergences and open questions

Decided 2026-12-07: D10 is fixed in [#190](https://github.com/kipp-ing/ESPCars/issues/190); D3 and D4 (refuse session/security groups without a session; drop and refuse actions while disabled) in [#191](https://github.com/kipp-ing/ESPCars/issues/191); D1, D2, D5–D9 and D11–D13 are doc fixes in [#192](https://github.com/kipp-ing/ESPCars/issues/192) (D5 keeps the 60 s cap). Related open issues, referenced and not re-filed: [#162](https://github.com/kipp-ing/ESPCars/issues/162)
(catalog-not-ready refusal calls `on_error` synchronously; its line cites predate this spec: now
`uds/uds.cpp:411-416`, called from `:802`, `:823`, `:840`), [#124](https://github.com/kipp-ing/ESPCars/issues/124)
(no user automations inside another component's drain), [#142](https://github.com/kipp-ing/ESPCars/issues/142)
(bench-pending isotp checks under every uds request), [#178](https://github.com/kipp-ing/ESPCars/issues/178)
(isotp stale TX timer; bounds the uds slot while isotp sends, D9), [#183](https://github.com/kipp-ing/ESPCars/issues/183)
(isotp STmin and timeouts, applied to every uds request).

- **D1.** The echo rule differs. [DESIGN-uds.md:192-200](DESIGN-uds.md) says the echo is
  `req_len − 1` bytes for every service; `echo_len` uses a per-SID table: 2 for 0x22, 1 for
  0x1A/0x21/0x19, 0 for the other SAFE_READ SIDs 0x03/0x07/0x17 and all others
  (`uds/uds_proto.h:100-124`), so only the SID guards those responses. Affects UDS-RX-2.
- **D2.** NRC 0x21/0x22 is "back off, retry later — not an error" in
  [DESIGN-uds.md:220](DESIGN-uds.md) and `uds/uds_proto.h:54`; the code fails the request, counts a
  scheduler failure toward the unavailable threshold, sets the warning and fires `on_error`
  "negative response" (`uds/uds.cpp:566-567`, `:572-580`). Affects UDS-RX-7.
- **D3 (TX safety).** [DESIGN-uds.md:222](DESIGN-uds.md) and `uds/uds_proto.h:56` say 0x33/0x35 mean
  unsupported "unless a session/security step is configured"; no such step exists. The hub never
  reads `NEEDS_SESSION`, `NEEDS_SECURITY` or the security level (`uds/uds_catalog.h:61-64`), and
  `uds.execute` sends a group that needs them without any session. NRC_CLASS_DENIED always suspends a poll
  (`uds/uds.cpp:560-565`). Affects UDS-TX-12, UDS-RX-6.
- **D4 (TX safety).** `uds.set_enabled` is "pause/resume this hub's scheduler entirely"
  ([uds-user-guide.md:271](uds-user-guide.md)) and "stop or resume polling" (`uds/uds.h:480-481`).
  The code also holds queued `uds.read`/`uds.execute`/`uds.raw` (`uds/uds.cpp:343`), still accepts
  new ones while disabled (`:799-863` never read `enabled_`), and sends them after re-enable. An
  active service issued while disabled transmits later. [ARCHITECTURE.md](ARCHITECTURE.md) rows
  (h)–(j) list `enabled_` as a gate of all three, which matches the code. Affects UDS-TX-10.
- **D5 (TX).** The failure backoff is capped at 60 s (`uds/uds_sched.h:52`, `:232-233`), so a group
  polled every more than 30 s is retried after 60 s on its first failure. For an interval above 60 s
  that is sooner than its healthy interval: a failing ECU is asked more often. For an interval
  between 30 s and 60 s it is later. [DESIGN-uds.md:233](DESIGN-uds.md) calls this "backoff".
  Affects UDS-SCHED-6.
- **D6.** [ARCHITECTURE.md](ARCHITECTURE.md) rows (h)–(j) say actions are "refused (reported from
  the next loop pass)"; that holds for port-down refusals only. A catalog-not-ready refusal fires
  `on_error` synchronously inside the action (`uds/uds.cpp:411-416`), and so does a `uds.raw` over
  isotp's `max_message_size` (`:851-854`); both are the #162 class. Affects UDS-TX-11, UDS-TX-6.
- **D7.** `uds/uds.h:11-19` and [DESIGN-uds.md §4.1](DESIGN-uds.md) say `on_message` only parses and
  buffers. NRC handling inside `on_message` fires the user's `on_error` from within can_gateway's
  drain (`uds/uds.cpp:515-519` → `:544-597` → `:759-773`), and so does an isotp RX error
  (`:622-630`). See #124. Affects UDS-RX-5 to -7, UDS-RX-10.
- **D8.** [uds-user-guide.md:293-294](uds-user-guide.md) says a hub whose catalog failed refuses every
  on-demand action "through `on_error`". `check_port_` runs first (`uds/uds.cpp:800`, `:821`,
  `:838`) and defers its error to `loop()`, which ESPHome never calls for a component marked failed
  (`:97`); with the port down, the refusal is never reported. Affects UDS-TX-11.
- **D9.** `uds/uds_sched.h:16-24`, `:128-137` say `next()` arms the deadline at selection "so no
  caller mistake can leave a slot in flight with no deadline". The glue ignores that deadline until
  `on_sent` (`uds/uds.cpp:323`, `:335`, `:474-484`), as [DESIGN-uds.md:228-230](DESIGN-uds.md)
  specifies; while isotp sends, only isotp's timers bound the slot (isotp-spec D12/D13, #178).
  Affects UDS-RX-9.
- **D10 (TX safety).** SAFE_READ has two sources. Config time derives it from the SID
  (`uds/catalog.py:58`, `:293-296`); `read_catalog` reads the group flags (`:1040-1066`) but never
  reads back bit 0, and the host tool uses the derived value as well (`script/uds_catalog.py:685`,
  `:903`). The device reads only the stored flag bit (`uds/uds.cpp:430`, `:813`), with no SID
  cross-check in `uds/uds_catalog.h` or `uds/uds_proto.h`. Polling and `uds.read` need both, but
  the stricter one wins only while the flashed blob is the one validated at config. A different-CRC
  blob with SAFE_READ set on a non-read SID is polled and accepted by `uds.read`; UDS-CAT-12 runs
  such a blob with one WARN. It takes a valid-CRC blob with a wrong bit (a compiler bug or a
  hand-edit). A device-side check that the stored bit agrees with the SAFE_READ SIDs: decided 2026-12-07,
  tracked in [#190](https://github.com/kipp-ing/ESPCars/issues/190). Affects UDS-TX-2, UDS-U10, UDS-U14.
- **D11.** [uds-catalog-format.md:99-100](uds-catalog-format.md) says an unusable catalog "publishes
  nothing"; the hub publishes every binding as NaN or `""` (`uds/uds.cpp:92-96`), as the user guide
  says. Affects UDS-CAT-11.
- **D12.** [ARCHITECTURE.md:54](ARCHITECTURE.md) gives `uds.h` 482 and `uds.cpp` 913 lines; they are
  487 and 972. No requirement is affected.
- **D13.** The comment in `decode_text_` (`uds/uds.cpp:689-691`) says a matched INVALID row's text
  publishes "while the decode still counts as unmatched for the diagnostics counter"; the next line
  (`:692`) sets `b.valid = d.text != nullptr`, so the binding is valid and `:694-695` count nothing.
  `decode_unmatched` therefore misses every INVALID row that carries a text. Affects UDS-RX-15.

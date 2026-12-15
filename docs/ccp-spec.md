# `ccp` — specification v1

## 1. Status, scope, owner, change process

- **Status:** v1, as-is. The spec states what the code at `ba1f628` does. It prescribes nothing
  new. Where code, docs or comments disagree, or where as-is behavior looks unsafe for TX, the
  requirement says `(as-is, see D<n>)` and §9 lists the conflict. Nothing there is decided here.
  Jan approved D4, D6, D8, D9 and D10 for change on 2026-12-07
  ([#182](https://github.com/kipp-ing/ESPCars/issues/182)); their requirements state the fixed
  behavior and §9 no longer lists them. Code cites stay at `ba1f628`, except cites into code #182
  changed: those are marked *after #182* and point at the tree after that change.
  Jan also approved D1–D3 (#181), D5 (#217), and #227/#228 on 2026-12-07/08.
  Requirements changed by those issues and their code cites follow HEAD; other baseline cites remain pinned.
- **Scope:** `components/ccp/` (`__init__.py`, `ccp.h`, `ccp.cpp`, `ccp_proto.h`): transmit (§3),
  receive (§4), port health and the gateway switch (§5), configuration (§6), triggers and status
  (§7). ccp has no sensor or binary_sensor platform. The can_gateway side of every path (inject's
  own gates, the observe drain, the variant check V27) belongs to
  [can_gateway-spec.md](can_gateway-spec.md) and appears here only where ccp depends on it.
- **Owner:** the spec owner role ([PLAN-robustness.md §Roles](PLAN-robustness.md#roles-espcars-session)).
- **Change process:** changes go through a PR and a review round ([PLAN §The loop](PLAN-robustness.md#the-loop-per-work-package)).
  A change to required behavior needs Jan's approval at spec time, before the engineer starts.
  A PR that changes cited code updates the cite and the §8 row in the same PR.
- **Form:** each requirement is `**CCP-<AREA>-<n>**` and one normative *shall* sentence, then
  *Acceptance* (one observable criterion) and *Source*. `file:line` is relative to
  `components/` unless it names another root (the [ARCHITECTURE.md](ARCHITECTURE.md) convention).
  Usage and YAML are in the [user guide](ccp-user-guide.md) and the
  [esphome.io page](esphome.io/components/ccp.mdx); this spec does not repeat them.

## 2. Terms and contexts

| Term | Meaning |
|---|---|
| hub | one `ccp:` entry, a `CcpHub`: a CCP 2.1 master bound to one can_gateway `GatewayPort` (the concrete class, not an interface → [#152](https://github.com/kipp-ing/ESPCars/issues/152)) |
| CRO | Command Receive Object: the 8-byte frame the hub sends on `command_id` (byte 0 command, byte 1 counter, bytes 2–7 parameters) |
| DTO | Data Transmission Object: any frame the hub receives on `response_id` or a registered DAQ ID |
| CRM | Command Return Message: a DTO with byte 0 `0xFF`, byte 1 return code, byte 2 counter, bytes 3.. data |
| DAQ DTO | a DTO whose byte 0 is not `0xFF`; byte 0 is the PID |
| counter | `ctr_`, the 8-bit command counter written into CRO byte 1 |
| in flight | `in_flight_`: one CRO accepted by inject and not yet finished by a CRM, a timeout or a port-down edge |
| sequence | a multi-CRO request: `read_memory`, `write_memory`, `daq_read` |
| follow-up | a CRO of a sequence after its first one, sent from the previous step's completion callback |
| teardown | the two CROs that end a DAQ read: `START_STOP_ALL(0)`, then `SET_S_STATUS(0)` |
| user-visible | a `send_` call with `user_visible = true`: direct commands and the first CRO of a sequence |
| write command | a command code for which `is_write_command()` is true (CCP-TX-4) |
| local codes | return codes the hub generates itself: `0xFB` short memory UPLOAD, `0xFC` port down or switch off, `0xFD` send refused, `0xFE` response timeout (`ccp/ccp_proto.h:15-18`) |
| port UP | `GatewayPort::tx_state() == PortHealth::UP`: controller health plus the gateway switch; a `listen_only` port ignores the switch |

Contexts and priorities are defined in [ARCHITECTURE.md §Execution contexts](ARCHITECTURE.md#execution-contexts).
ccp runs only in the ESPHome main-loop task:

| Context | Runs |
|---|---|
| codegen / pre-setup | receive-ID registration (`register_receive_id`), setters |
| action (`play()`, synchronous) | the first CRO of every request; synchronous `0xFD` `on_error` of a refused sequence |
| can_gateway observe drain (`CcpHub::on_frame`) | CRM completion, every follow-up CRO, DAQ sample handling, teardown after the last sample, and the triggers they fire (R4 → [#124](https://github.com/kipp-ing/ESPCars/issues/124)) |
| `CcpHub::loop()` | deferred `0xFC` `on_error`, port-health edges, response and collect timeouts, teardown after a collect timeout and retry of refused teardown submissions |

Row (k) refers to [ARCHITECTURE.md §TX gate matrix, CAN](ARCHITECTURE.md#can); (l) is the lambda row.

## 3. Transmit (CCP-TX)

What a configuration can put on the wire (all on `command_id`, 11-bit, DLC 8):

| Source | CROs | `allow_write` needed |
|---|---|---|
| `ccp.connect` | `CONNECT` (station from config) | no |
| `ccp.disconnect` | `DISCONNECT` (`end` 0/1, station) | no |
| `ccp.get_version` | `GET_CCP_VERSION` (2.1) | no |
| `ccp.exchange_id` | `EXCHANGE_ID` | no |
| `ccp.set_mta` | `SET_MTA` | no |
| `ccp.upload`, `ccp.short_upload` | `UPLOAD`, `SHORT_UP` | no |
| `ccp.download` | `DNLOAD` (1–5 bytes) | **yes** |
| `ccp.select_cal_page` | `SELECT_CAL_PAGE` | **yes** |
| `ccp.read_memory` | `SET_MTA`, then `UPLOAD` × ⌈len/5⌉ | no |
| `ccp.write_memory` | `SET_MTA`, then `DNLOAD_6` × ⌊len/6⌋, then `DNLOAD` for the rest | **yes** |
| `ccp.start_daq`, `ccp.stop_daq` | `START_STOP_ALL(1)`, `START_STOP_ALL(0)` | no |
| `ccp.daq_read` | `GET_DAQ_SIZE`, `SET_DAQ_PTR`, `WRITE_DAQ` × fields, `SET_S_STATUS(0x82)`, `START_STOP(1)`; teardown `START_STOP_ALL(0)`, `SET_S_STATUS(0)` | **yes** (checked up front) |
| `ccp.raw` | any 1–8 bytes, zero-padded, byte 1 replaced by the counter | only if byte 0 is a write command |
| lambdas, row (l) | every public `CcpHub` method, including `get_seed`, `unlock`, `test`, `move`, `clear_memory`, `program`, `program6`, `build_checksum`, `diag_service`, `action_service`, `get_s_status`, `get_active_cal_page` | per command (CCP-TX-4) |
| `ccp.set_enabled` | nothing | — |

**CCP-TX-1** The hub shall put frames on the bus only through `GatewayPort::inject`, called from
exactly one place, `CcpHub::send_`.
*Acceptance:* `inject(` has no other call site in `components/ccp/`; every CRO in a host run is
recorded by the stub inject.
*Source:* `ccp/ccp.cpp:111`.
*Rationale:* one choke point makes the gate order of CCP-TX-3 complete for every command.

**CCP-TX-2** A hub shall send nothing at setup or from `loop()` unless an action or lambda started
a request; `loop()` shall send only the teardown of a DAQ read that an action started, plus
whatever user automations triggered from `loop()` send.
*Acceptance:* a hub with no request, run through setup and repeated `loop()` passes, healthy or
recovering, records no frame.
*Source:* `ccp/ccp.cpp:21-56` (via `finish_` at `:38`, `:52` → step callback →
`complete_daq_read_`, or directly at `:55`); `ccp/__init__.py:173-245` (codegen emits no request).

**CCP-TX-3** `send_` shall check, in this order, and refuse without transmitting at the first that
fails: port UP; hub enabled; write permission (CCP-TX-4); no CRO in flight; inject accepted. Only a
CRO that passes the first four consumes a counter value.
*Acceptance:* a refusal at any of the first four gates leaves the counter and the inject call count
unchanged; an inject refusal consumes one counter value, logs a warning and leaves nothing in flight.
*Source:* `ccp/ccp.cpp:80-121`.
*Rationale:* the port and switch gate is first, so a down port never reaches inject (A4/A5).

**CCP-TX-4** A command whose code is `DNLOAD`, `DNLOAD_6`, `WRITE_DAQ`, `MOVE`, `CLEAR_MEMORY`,
`PROGRAM`, `PROGRAM_6`, `SELECT_CAL_PAGE`, `SET_S_STATUS`, `ACTION_SERVICE`, `DIAG_SERVICE`,
`UNLOCK`, `GET_SEED` or `TEST` shall be sent only if the firmware was
built with `USE_CCP_WRITE` and the hub's `allow_write_` is true; otherwise it is refused with a
warning log and not sent. The check reads CRO byte 0, so it applies to `ccp.raw` and lambdas alike.
*Acceptance:* with `allow_write: false`, `select_cal_page`, `set_s_status`, `ccp.raw` with byte 0
`0x0C` or `0x11`, and `ccp.download` send nothing; with `allow_write: true` the download is sent.
*Source (HEAD):* `ccp/ccp_proto.h:219-223`; `ccp/ccp.cpp:72-82`; `ccp/ccp.cpp:97-138`.
*Rationale:* `USE_CCP_WRITE` is global to the build, so a second hub with `allow_write: false` is
still held by its own `allow_write_`.

**CCP-TX-5** Every other command code shall pass the write gate, including `GET_DAQ_SIZE`
(`0x14`), `START_STOP` and `START_STOP_ALL`, which DAQ reads need.
*Acceptance:* these three codes pass with `allow_write: false`; `ACTION_SERVICE`, `DIAG_SERVICE`,
`UNLOCK`, `GET_SEED` and `TEST` are refused through raw actions and C++ methods.
*Source (HEAD):* `ccp/ccp_proto.h:219-223`; `ccp/ccp.cpp:295-303`.
*Rationale:* DAQ control remains available; ECU service, security and test commands require explicit opt-in.

**CCP-TX-6** At most one CRO shall be in flight per hub; each sent CRO shall be 8 bytes on the
configured 11-bit `command_id`, standard frame, no RTR, byte 1 set to the counter (which then
increments mod 256), unused bytes zero.
*Acceptance:* a second request while one is in flight is refused and sends nothing; the first CRO
after boot carries counter 0; `ccp.raw` with fewer than 8 bytes is sent as 8 bytes, zero-padded,
with byte 1 replaced.
*Source:* `ccp/ccp.cpp:104-120`, `:261-269`; `ccp/ccp_proto.h:84-89`.

**CCP-TX-7** The CRO encoders shall lay out parameters as `ccp_proto.h` does, multi-byte values in
the configured `byte_order`: `CONNECT` station at 2–3; `DISCONNECT` end flag at 2, station at
4–5; `GET_CCP_VERSION` 2, 1 at 2–3; `SET_MTA` MTA, ext, address 4–7; `UPLOAD` size at 2;
`SHORT_UP` size, ext, address 4–7; `DNLOAD` size at 2, data from 3; `DNLOAD_6` data 2–7;
`GET_DAQ_SIZE` list at 2, DTO ID 4–7; `SET_DAQ_PTR` list, ODT, element at 2–4; `WRITE_DAQ` size,
ext, address 4–7; `START_STOP` mode, list, last ODT, event, rate 6–7; `START_STOP_ALL` and
`SET_S_STATUS` one byte at 2.
*Acceptance:* each encoder, for both byte orders, produces the listed bytes.
*Source:* `ccp/ccp_proto.h:60-177`; callers `ccp/ccp.cpp:171-260`.

**CCP-TX-8** A CRO without a matching CRM shall finish with local code `0xFE` once
`response_timeout` ms have passed, checked in `loop()` while the port is UP, and shall never be
retried or resent.
*Acceptance:* after the timeout `on_error(cmd, 0xFE)` fires once, the warning is set, and the
expired CRO is never resent. A DAQ setup or teardown timeout then proceeds per CCP-TX-13/14.
*Source:* `ccp/ccp.cpp:46-53`, `:118`; signed comparison `:49`.

**CCP-TX-9** Request arguments shall be checked at their full runtime value, before any narrowing
and before any frame is sent: `dnload` 1–5 bytes and `raw` 1–8 bytes; `upload` and `short_up` size
1–5 and `read_memory` length 1–65535, a templated value included; `write_memory` data non-empty;
`unlock`, `diag_service`, `action_service` ≤ 6 bytes, the length taken as `size_t`; `dnload6`
and `program6` data non-null.
Templated DAQ `list`/`event` (0–255), `prescaler` (0–65535) and `samples` (1–65535)
shall likewise retain 32-bit values until validation, before conversion to their wire widths;
zero samples or values outside those ranges log the argument and range at WARNING, set the
warning and send nothing, without `on_error`.
A refusal of `upload`, `short_up`, `read_memory`, `write_memory`, `unlock`, `diag_service`,
`action_service`, `dnload6` or `program6` shall log the request and reason at WARNING and set the
warning (CCP-STAT-3); a refused `dnload` or `raw` logs its reason at WARNING. None fires `on_error`.
*Acceptance:* `ccp.download` with 0, 6, 9 or 257 bytes and `ccp.raw` with 0, 9 or 257 bytes, static
or templated, send nothing; 1 and 5, respectively 1 and 8, are sent with the bytes unchanged.
`upload` and `short_up` with size 0 or 261, a `ccp.upload` action whose size is 261, `read_memory`
length 0 or 65537 (direct or through the action), a `ccp.short_upload` action whose size is 261,
an empty `write_memory`, a 7-byte or 262-byte `unlock`, `diag_service` or `action_service`, and a
null `dnload6` or `program6` each send nothing, log one WARNING naming the request and set the
warning; the next positive CRM clears it. DAQ list/event values 256, prescaler/samples 65536,
and samples 0 are refused before TX; their upper supported bounds remain accepted.
*Source (HEAD):* `ccp/ccp.cpp:90-95`; `ccp/ccp.cpp:236-240`; `ccp/ccp.cpp:241-245`; `ccp/ccp.cpp:319-343`; `ccp/ccp.cpp:421-529`; `ccp/ccp.h:267-312`; `ccp/__init__.py:603-609`; compile fixture `tests/components/ccp/common_write.yaml:31-35`.

**CCP-TX-10** `read_memory(ext, address, len, cb)` shall send `SET_MTA(MTA 0, ext, address)` and
then `UPLOAD` in chunks of at most 5 bytes, each after the previous CRM; it shall call `cb` once
with `(true, data)` after all `len` bytes arrive or `(false, {})` on any failure, including
an immediate refusal. An overlapping memory request is refused with a warning and leaves the
original callback intact, including during `on_response`/`on_connected`. A short positive UPLOAD
fires `on_response`, then logs a WARNING, sets the warning and fires `on_error(UPLOAD, 0xFB)`.
If growth exceeds the largest block available to `malloc`, the read shall warn and fire
`on_error(SET_MTA, 0xFD)` before any transmission.
Refusals call the failure callback synchronously. Defer retries to a later loop pass to avoid recursion.
*Acceptance:* a 12-byte read sends `SET_MTA`, `UPLOAD 5`, `UPLOAD 5`, `UPLOAD 2` and delivers the 12
reply bytes once. A negative or short reply stops the sequence and delivers one failure.
*Source (HEAD):* `ccp/ccp.cpp:321-395`; `ccp/ccp.cpp:740-758`.

**CCP-TX-11** `write_memory(ext, address, data, cb)` shall refuse empty data, a CRO in flight,
an active memory read or write, then the write gate, in that order, before sending, each with a
WARNING reason and the warning set and without calling `cb` or replacing the active sequence's
state or callback; then send `SET_MTA(MTA 0, ext, address)`, `DNLOAD_6` for each full 6 bytes and one `DNLOAD` for the
remainder, each after the previous CRM; after acceptance it shall call `cb(true)` once after the
last positive CRM, or `cb(false)` once on the first failure.
*Acceptance:* with `allow_write: false`, with empty data, or with a CRO in flight, nothing more is
sent, `cb` is not called, `on_error` does not fire and the warning is set; 7 bytes send `SET_MTA`,
`DNLOAD_6`, `DNLOAD(1)`; a refusal at any later step calls `cb(false)` once.
*Source (HEAD):* `ccp/ccp.cpp:368-385`; `ccp/ccp.cpp:386-405`.
*Rationale:* this is the only sequence that writes ECU memory.

**CCP-TX-12** `daq_read` shall refuse before any frame, in this order whenever checks can fail
together: zero `samples`; `collect_timeout` outside 1–2147483647 ms; a `dto_id` that is neither the response ID
nor registered (warning set);
no fields; a field of size 0; `require_anchor` without a configured `daq_anchor`; write gate for
`WRITE_DAQ`; a CRO in flight or a DAQ read active; anchor plus fields over 7 bytes; then `send_`'s
own refusal of `GET_DAQ_SIZE` (port down, disabled, inject). Every refusal shall log its reason
(`send_` logs its own) and set the warning, and fire neither the result callback nor a synchronous
`on_error`; a port-down refusal still queues its deferred `0xFC` (CCP-HLT-2).
*Acceptance:* each refusal returns false, records no frame, logs one reason and sets the warning.
*Source (after #182):* `ccp/ccp.cpp:408-460`, `:476-503`.

**CCP-TX-13** An accepted `daq_read` shall send, each after the previous positive CRM:
`GET_DAQ_SIZE(list, dto_id)`, `SET_DAQ_PTR(list, 0, 0)`, one `WRITE_DAQ` per layout field (the
anchor first when required), `SET_S_STATUS(0x82)`, `START_STOP(1, list, 0, event, prescaler)`; then
collect until `samples` frames or `collect_timeout`. It shall take the list's first PID from byte 4
of the positive `GET_DAQ_SIZE` CRM (CRM data byte 1; the field layout of
[scapy `GET_DAQ_SIZE_DTO`](https://scapy.readthedocs.io/en/latest/api/scapy.contrib.automotive.ccp.html));
a positive reply too short to carry it, or a first PID above `0xFD` (`0xFE` is the Event Message,
`0xFF` the CRM; #217), fails that step with a WARNING log and the warning set. A
failed, refused or timed-out setup step ends the read with that step's name and runs the teardown.
*Acceptance:* with one field and no anchor, five CROs go out in this order with these parameters;
a negative reply to step n sends no step n+1 and starts the teardown; a positive `GET_DAQ_SIZE`
reply with one data byte, or with first PID `0xFE` or `0xFF`, ends the read with `GET_DAQ_SIZE` and
sends only the teardown.
*Source (after #182):* `ccp/ccp.cpp:462-549`; first-PID range check (HEAD) `ccp/ccp.cpp:501-508`.
*Rationale:* `START_STOP(1)` makes the ECU stream; the teardown is what stops it.

**CCP-TX-14** Every end of a DAQ read (sample count reached, collect timeout, failed setup step,
port down) shall send the teardown `START_STOP_ALL(0)` then `SET_S_STATUS(0)`, the second regardless
of the first's result; a submission refused for a transient reason (busy command slot, hub disabled,
port down, switch off, inject refused) shall remain pending, log one "teardown … deferred" WARNING
and retry from `loop()` when the port, switch, enabled gate and command slot permit it. The deferral
alone records no failure. The DAQ read stays active and its callback waits until cleanup finishes.
A negative reply or a timeout to a sent step marks the result failed, logs that the ECU may still
stream, sets the warning and keeps the first failed step; such a step is never resent. A
`START_STOP_ALL` finished with `0xFC` by a port-down edge stays pending and is sent again after
recovery, before `SET_S_STATUS`: it may never have left the queue, and the stop is idempotent. A
`SET_S_STATUS` the write gate refuses (`allow_write` turned off during the read) is not transient:
it is recorded as failed once and the read completes.
*Acceptance:* a busy slot, disabled hub, down port or switch off defers the stop; after recovery
stop/status are sent in order and the callback fires once, with `ok == true` unless a setup step,
the collection or a sent teardown step failed. A resent step that gets a negative reply or times out
gives `ok == false` with that step. A refused status step alone is retried without resending the
stop. A port-down edge during the stop resends the stop, then the status step. No completed or
transmitted-and-failed teardown step is replayed.
*Source (HEAD):* `ccp/ccp.cpp:606-622`; `ccp/ccp.cpp:624-690`; `ccp/ccp.cpp:692-699`; `ccp/ccp.cpp:701-717`.
*Rationale:* a teardown that is not sent leaves the ECU transmitting DAQ DTOs.

**CCP-TX-15** `connect_and(cb)` shall call `cb(true)` without sending only while the hub is marked
connected (CCP-RX-10); otherwise send `CONNECT` and call `cb` once with the CRM outcome. A refused
`connect_and` shall not store its callback, so an in-flight caller's callback stays intact.
*Acceptance:* a second `connect_and` while the first is in flight returns false, sends nothing and
its callback is never called; the first callback fires once with the reply's outcome. After a
port-down edge, a response timeout or a negative CONNECT reply, `connect_and` sends `CONNECT` instead of reporting true.
*Source (HEAD):* `ccp/ccp.cpp:305-317`; `ccp/ccp.cpp:140-168`; `ccp/ccp.cpp:22-60`.

**CCP-TX-16** `ccp.start_daq` and `ccp.stop_daq` shall send `START_STOP_ALL` with mode 1 and 0
respectively and need no `allow_write`.
*Acceptance:* with `allow_write: false` each action sends one CRO, byte 0 `0x08`, byte 2 `1` or `0`.
*Source:* `ccp/__init__.py:475-490`; `ccp/ccp.h:251-256`; `ccp/ccp.cpp:226`.
*Rationale:* `start_daq` restarts any DAQ list already configured in the ECU.

**CCP-TX-17** `ccp.set_enabled: false` shall refuse every later CRO at the enabled gate, including
follow-ups and teardown, without aborting the CRO in flight or an active DAQ read; a refused
teardown remains pending until enabled again (CCP-TX-14).
*Acceptance:* a disabled hub sends nothing for a direct command or a sequence; a sequence refused
through `send_sequence_` reports `on_error(cmd, 0xFD)`; `daq_read` refusals report no
synchronous error and set the warning (CCP-TX-12); after `enabled: true`, pending cleanup is sent
from `loop()` and its callback fires once after stop/status finish, with no failure for the
deferral itself (CCP-TX-14).
*Source (HEAD):* `ccp/ccp.h:47`; `ccp/ccp.cpp:97-138`; `ccp/ccp.cpp:624-690`.

## 4. Receive (CCP-RX)

**CCP-RX-1** The response ID, every `daq_ids` entry and every static `ccp.daq_read` `dto_id`
shall be registered in generated `main()` before gateway setup, one `register_receive_id` per
distinct ID and hub; the runtime shall subscribe each ID once per hub, and a templated `dto_id`
shall not be registered.
*Acceptance:* a hub whose `daq_ids` repeat an ID and the response ID, plus a static action on a
listed ID, generates one `register_receive_id` per distinct ID, whichever codegen job runs first;
two hubs that share an ID each register it once; a hub registering the same ID twice subscribes it
once at runtime.
*Source:* `ccp/ccp.cpp:14-19`; *after #182* `ccp/__init__.py:178-184`, `:196-198`, `:598-600`.

**CCP-RX-2** `on_frame` shall ignore extended and RTR frames and frames whose ID is neither the
response ID nor a registered ID.
*Acceptance:* such a frame changes no state, fires no trigger and sends nothing.
*Source:* `ccp/ccp.cpp:151-157`.

**CCP-RX-3** `decode_dto` shall classify a frame with byte 0 `0xFF` and at least 3 bytes as a CRM
(return code byte 1, counter byte 2, data from byte 3); `0xFF` with fewer than 3 bytes, or an empty
frame, as invalid; PID `0xFE` with at least two bytes as an Event Message with payload from byte 1,
and a shorter Event Message as invalid; PID `0x00`–`0xFD` as DAQ with data from byte 1.
*Acceptance:* `FF 00 42 01..05` decodes to CRM, rc 0, ctr `0x42`, 5 data bytes; `01 09 08 07` to
DAQ PID 1 with 3 bytes; `FF 00` to invalid.
*Source (HEAD):* `ccp/ccp_proto.h:181-216`.

**CCP-RX-4** A CRM shall complete the CRO in flight only if it arrives on the response ID while a
CRO is in flight and its counter equals the in-flight counter; return code 0 is success, any other
code is a failure carrying that code. Any other CRM shall be ignored.
*Acceptance:* a CRM with the wrong counter, or a CRM on a DAQ ID, leaves the request in flight and
fires nothing; a CRM with rc `0x32` fires `on_error(cmd, 0x32)`.
*Source:* `ccp/ccp.cpp:165-168`; `ccp/ccp_proto.h:208`.

**CCP-RX-5** Every DAQ DTO on any subscribed ID, the response ID included, shall fire `on_daq(pid,
data)`, whether or not a DAQ read is active. An Event Message instead shall log and set a warning
and fire `on_error(command=0xFE, return_code=data[0])`, without completing the pending CRO or
counting as a DAQ sample.
*Acceptance:* a `00 2A` frame on the response ID fires `on_daq` once.
*Source (HEAD):* `ccp/ccp.cpp:170-194`.

**CCP-RX-6** While a DAQ read collects, only DAQ DTOs on its `dto_id` whose PID equals the first
PID from the `GET_DAQ_SIZE` reply (CCP-TX-13) shall count: each increments `frames_seen`; with an
anchor required, a frame counts as valid only if the anchor bytes match; a valid frame whose fields
fit its DLC replaces the stored values; the read completes when `frames_seen` reaches `samples`.
*Acceptance:* samples on other IDs are not counted; one `00 2A` frame on `dto_id` with `samples: 1`
and first PID 0 yields `ok`, `frames_seen == 1`, `values[0] == {0x2A}`; with first PID `0x30`, a
`00` frame is not counted and two `30` frames complete the read.
*Source:* `ccp/ccp.cpp:161-162`; `ccp/ccp_proto.h:258-272`; *after #182* `ccp/ccp.cpp:486-487`,
`:551-581`.

**CCP-RX-7** A DAQ read's `failed_step` shall be, first set wins: the failed setup step name
(`GET_DAQ_SIZE`, `SET_DAQ_PTR`, `WRITE_DAQ`, `SET_S_STATUS`, `START_STOP`), `collect_timeout` or
`port_down`; else `anchor` if an anchor was required and none matched; else `sample` if no valid
frame arrived; else a teardown step name. `ok` is true only when it stays null.
*Acceptance:* a port-down edge during collection yields `failed_step == "port_down"`; a collect
timeout with no frames yields `collect_timeout`.
*Source:* `ccp/ccp.cpp:534-548`, `:577-584`.

**CCP-RX-8** The local codes `0xFB`, `0xFC`, `0xFD`, `0xFE` shall be distinct from each other and from the
CRM marker; ECU return codes shall reach `on_error` unchanged.
*Acceptance:* static assertion on the constants; a CRM with rc `0x32` reaches `on_error` as `0x32`.
*Source:* `ccp/ccp_proto.h:11-18`; `ccp/ccp.cpp:168`, `:145`.

**CCP-RX-9** The codec shall stay within the 8-byte frame: `dnload` copies data only for size ≤ 5,
the DAQ layout is at most 7 bytes after the PID, and `daq_anchor_matches` returns false when the
anchor would read past the frame.
*Acceptance:* a 4-byte anchor at offset 1 against a 4-byte frame does not match; a 4+4-byte layout
does not fit one ODT.
*Source:* `ccp/ccp_proto.h:160-166`, `:247-272`.

**CCP-RX-10** The hub shall mark itself connected on a positive `CONNECT` CRM, and not connected
on any negative `CONNECT` CRM (before `on_error`), on a positive `DISCONNECT` CRM, on the loop
pass that first sees the port leave UP, and on the response timeout of any command, `CONNECT` included.
*Acceptance:* `is_connected()` is true after a positive CONNECT reply; false after a positive
DISCONNECT reply, a port-down edge, or a timed-out command or CONNECT; a negative DISCONNECT reply
leaves it true; after any negative CONNECT reply `connect_and` sends a fresh CONNECT.
*Source (HEAD):* `ccp/ccp.cpp:140-168`; `ccp/ccp.cpp:22-60`.
*Rationale:* an ECU that stopped answering, or a bus the hub lost, ends the assumed session, so
`connect_and` reconnects instead of reporting a stale connection (CCP-TX-15).

## 5. Port health and the gateway switch (CCP-HLT)

**CCP-HLT-1** When the port is not UP (bus-off, not running, or the gateway switch off), `send_`
shall refuse before the counter and inject, log the cause at DEBUG, and transmit nothing.
*Acceptance:* with the port bus-off or the switch off, `connect` returns false, inject is not
called and the counter stays 0.
*Source:* `ccp/ccp.cpp:83-97`; `can_gateway/can_gateway.h:282-287`.
*Rationale:* A4/A5: health and the switch gate every ccp CRO before inject.

**CCP-HLT-2** A port-down refusal of a user-visible send shall queue its command byte (at most 8,
excess counted) and `loop()` shall deliver each as `on_error(cmd, 0xFC)` from its next pass,
after snapshotting and emptying the queue, and log the dropped count at DEBUG.
*Acceptance:* 10 refusals before one `loop()` deliver 8 `on_error` calls in order and one
"dropped 2" DEBUG line; a refusal issued from inside `on_error` arrives on the following pass.
*Source:* `ccp/ccp.cpp:22-30`, `:44-45`, `:89-95`; `ccp/ccp.h:135-137`.

**CCP-HLT-3** Only direct commands and the first CRO of a sequence (`SET_MTA` of `read_memory` and
`write_memory`, `GET_DAQ_SIZE` of `daq_read`) shall be user-visible; port-down refusals of
follow-ups, DAQ setup steps and teardown shall queue nothing and fire no `on_error`.
*Acceptance:* a port going down between a CRM and the next follow-up yields no `on_error`, one
inject call total while down; after recovery, only a pending DAQ teardown may send.
*Source (HEAD):* `ccp/ccp.cpp:407-419`; `ccp/ccp.cpp:531-536`; `ccp/ccp.cpp:624-690`.

**CCP-HLT-4** On the loop pass that first sees the port leave UP, the hub shall log the cause once
at WARNING, set the warning, finish a CRO in flight with `0xFC` (logged at DEBUG, `on_error` once,
sequence released) and end a collecting DAQ read with `port_down`; its teardown remains pending
while down, and the DAQ result waits for cleanup. A `START_STOP_ALL` teardown step in flight at the
edge stays pending and is sent again after recovery (CCP-TX-14).
*Acceptance:* 20 `loop()` passes while down yield one port-health WARNING, one `on_error(cmd, 0xFC)`
for an in-flight command, and no frame beyond those sent before the edge; cleanup resumes when UP.
*Source (HEAD):* `ccp/ccp.cpp:22-60`; `ccp/ccp.cpp:140-168`; `ccp/ccp.cpp:606-622`.

**CCP-HLT-5** On the pass that sees the port UP again the hub shall log recovery once at INFO and
shall replay no in-flight CRO, user command or memory follow-up. The sole exception is a refused
DAQ teardown submission (CCP-TX-14), which is sent when the gates and command slot permit it.
*Acceptance:* recovery without pending cleanup sends nothing; recovery with pending cleanup sends
only stop/status in order, using the next unused counters, and fires the DAQ result once.
*Source (HEAD):* `ccp/ccp.cpp:22-60`; `ccp/ccp.cpp:624-690`.
*Rationale:* cleanup stops ECU streaming from an already requested DAQ read; other work is not replayed.

**CCP-HLT-6** A memory-sequence send refused inside `send_sequence_` for a reason other than port
down (disabled, write gate, busy, inject refusal) shall set the warning, release the sequence
(`write_memory` callback `false`, read callback `(false, {})`) and fire `on_error(cmd, 0xFD)` synchronously.
Argument, busy and write-gate refusals (CCP-TX-9, CCP-TX-11) fire no `on_error` and set the warning, except
a refused `dnload` or `raw`, which only logs (CCP-STAT-3). `daq_read` refusals (CCP-TX-12, which
uses `send_` directly) set the warning and fire no synchronous `on_error`; a port-down refusal
there still queues its deferred `on_error(GET_DAQ_SIZE, 0xFC)` for the next loop pass (CCP-HLT-2).
*Acceptance:* a `read_memory` refused inside `send_sequence_` fires `on_error` once before it
returns; a refused continuation fires once and nothing on the next pass; the hub accepts a new request from inside
that callback.
*Source:* `ccp/ccp.cpp:361-373`, `:604-618`.

**CCP-HLT-7** On a `listen_only` port, where `tx_state()` ignores the switch, a lambda-issued CRO
shall pass the health gate and be refused by inject ("cannot transmit"), sending nothing.
*Acceptance:* a hub on a listen-only stub port, `connect()` from C++, records no frame and logs
the inject refusal.
*Source:* `ccp/ccp.cpp:111-114`; `can_gateway/can_gateway.cpp:273-280`.

## 6. Configuration rules (CCP-V)

The code cites no V numbers of its own; the ESP32-C5 rejection is can_gateway's V27
(`can_gateway/__init__.py:422-432`), inherited through the port.

**CCP-V-1** The hub shall validate only on ESP32 with ESP-IDF.
*Acceptance:* ESP8266 and ESP32-Arduino configs fail schema validation.
*Source:* `ccp/__init__.py:115-117`.

**CCP-V-2** Hub keys shall validate as: `id`, `can_gateway_id` required; `command_id` (default
`0x700`) and `response_id` (default `0x701`) 11-bit; `station_address` 16-bit, default `0x0001`;
`byte_order` `little` (default) or `big`; `response_timeout` default 100 ms, at most
2147483647 ms (0 accepted).
*Acceptance:* defaults as listed; `0x800`, `-1`, an unknown byte order or `2147483648ms` fail.
*Source:* `ccp/__init__.py:77-92`, `:118-130`.

**CCP-V-3** `allow_write` shall default to false, and codegen shall emit `USE_CCP_WRITE` only for a
hub with `allow_write: true`; `USE_CAN_GATEWAY_OBSERVE` always.
*Acceptance:* a default hub validates with `allow_write` false and generates no `USE_CCP_WRITE`.
*Source:* `ccp/__init__.py:130`, `:177-179`, `:197`.
*Rationale:* the default must never widen TX (CLAUDE.md).

**CCP-V-4** At most one hub shall reference a given port.
*Acceptance:* two hubs on the same `can_gateway_id` fail final validation with "already used by
another CCP hub".
*Source:* `ccp/__init__.py:142-151`.

**CCP-V-5** On a `listen_only` port, every registered `ccp.*` action other than `ccp.set_enabled`
that targets this hub, including actions registered later, shall fail final validation; a hub
with no such action, with `daq_ids` or `on_daq`, shall validate (A3).
*Acceptance:* each of the 15 TX actions fails with "transmits … could never send … meant to
transmit"; `ccp.set_enabled`, a passive hub, and an action for another hub validate.
*Source:* `ccp/__init__.py:152-166`.

**CCP-V-6** `daq_ids` shall be a list of at most 2048 11-bit IDs, default empty.
*Acceptance:* `[0, 0x702, 0x7FF]` validates; `-1`, `0x800` or 2049 entries fail.
*Source:* `ccp/__init__.py:124-126`.

**CCP-V-7** `daq_anchor` shall need `address` (32-bit) and `expect` (1–7 bytes); `ext` defaults to 0.
*Acceptance:* empty `expect`, more than 7 bytes, or a missing `address` fail.
*Source:* `ccp/__init__.py:104-112`.

**CCP-V-8** Action schemas shall validate: `upload`/`short_upload` size 1–5; `download` data 1–5
bytes and `raw` 1–8 bytes when static (lambdas accepted); `read_memory` length 1–65535;
`write_memory` data per CCP-V-10; `daq_read` fields ≥ 1 with size 1–7 and total ≤ 7,
`dto_id` 11-bit default `0x702`, `samples` 1–65535 default 30, `collect_timeout`
1–2147483647 ms default 5000, `prescaler` default 10, `list` and `event` default 0,
`require_anchor` default true.
*Acceptance:* each bound passes at its edge and fails one past it.
*Source:* `ccp/__init__.py:95-101`, `:264-300`, `:365-470`, `:523-527`.

**CCP-V-9** Write actions (`ccp.download`, `ccp.write_memory`, `ccp.select_cal_page`, `ccp.daq_read`,
`ccp.raw` with a write opcode) shall validate and compile with `allow_write: false`; the refusal is
at runtime (CCP-TX-4).
*Acceptance:* the default compile fixture, `allow_write` unset, compiles with
`ccp.select_cal_page` and `ccp.daq_read`.
*Source:* `ccp/__init__.py:415-470`, `:493-520` (no `allow_write` check).

**CCP-V-10** A static `ccp.write_memory` `data` list shall hold at least one byte; a templated
`data` is checked at runtime (CCP-TX-9).
*Acceptance:* `data: []` fails with "ccp.write_memory data must contain at least 1 byte" at path
`data`; `[1]` and a lambda validate.
*Source (after #182):* `ccp/__init__.py:262-267`, `:541`.

## 7. Triggers, status and contexts (CCP-STAT)

**CCP-STAT-1** The hub shall fire its triggers in these contexts: `on_response`, `on_connected`, and
`on_error` for a negative CRM or an Event Message inside the can_gateway drain; `on_error` for
local timeout code `0xFE`, the port-down edge and queued `0xFC` refusals from `CcpHub::loop()`; `on_error(cmd, 0xFD)` synchronously inside
the action or callback that issued the refused sequence; `on_daq` inside the drain; `on_daq_read`
in whichever context the last transmitted teardown step completes: the drain for a CRM, `loop()`
for a timeout, a port-down edge or a write-gate refusal of the status step; refused submissions
delay this trigger until cleanup finishes (R4 → #124).
*Acceptance:* by construction; an automation in any of them that issues a CCP action runs before
the triggering call returns.
*Source (HEAD):* `ccp/ccp.cpp:22-60`; `ccp/ccp.cpp:140-168`; `ccp/ccp.cpp:170-194`; `ccp/ccp.cpp:701-717`.

**CCP-STAT-2** On a CRM, the hub shall clear `in_flight_`, then fire `on_response` (success) or
`on_error` (failure), then `on_connected` for a positive CONNECT, then the step's internal
callback; memory-sequence ownership remains reserved through the triggers, so a reentrant
memory request is refused (CCP-TX-10/11).
*Acceptance:* an `on_response` automation that turns the port down makes the next follow-up of the
same sequence a refused, silent send.
*Source (HEAD):* `ccp/ccp.cpp:140-168`; `ccp/ccp.cpp:319-343`; `ccp/ccp.cpp:368-385`.

**CCP-STAT-3** The component warning shall be set on an Event Message, a negative CRM, a timeout, a port-down edge,
a short memory UPLOAD, insufficient read buffer space, a refused memory-sequence send that reaches `send_sequence_`, an early refusal of `upload`,
`short_up`, `read_memory`, `unlock`, `diag_service`, `action_service`, `dnload6` or `program6`
(CCP-TX-9) or of `write_memory` (CCP-TX-11), every `daq_read` refusal (CCP-TX-12), a
`GET_DAQ_SIZE` reply without a first PID or with one above `0xFD`, and a failed DAQ teardown (again when the read
completes), and cleared by the next positive CRM. These refusals log their reason and leave the
warning unchanged: a refused `dnload` or `raw` (CCP-TX-9), and a direct command refused inside
`send_` (disabled, write gate, busy, inject; a port-down refusal logs at DEBUG and queues its
deferred `0xFC`, CCP-HLT-2).
*Acceptance:* a negative reply sets the warning before `on_error` runs; the next positive reply
clears it; an early refusal sets it and the next positive reply clears it.
*Source:* `ccp/ccp.cpp:36`, `:129`, `:144`, `:367`, `:580`, `:589-590`; *after #182*
`ccp/ccp.cpp:83-94`, `:364`, `:411-458`, `:481`, `:497`.

**CCP-STAT-4** Trigger arguments shall be: `on_response(command, return_code, data)`,
`on_error(command, return_code)`, `on_daq(pid, data)`, `on_daq_read(ok, anchor_ok, frames_seen,
values)`, `on_connected()`.
*Acceptance:* the compile fixture uses every argument and compiles.
*Source:* `ccp/__init__.py:205-245`; `ccp/ccp.h:163-167`.

Payload vectors for `on_response` and `on_daq` are built per frame on the heap (`ccp/ccp.cpp:130`,
`:160`) → [#64](https://github.com/kipp-ing/ESPCars/issues/64).

## 8. Traceability

Host tests are named as the harness prints them. `tests/host/test_glue_transport_runtime.cpp` runs
the verbatim ccp glue (`generate_transport_runtime.py`) against `transport_stubs.h`, always with
`USE_CCP_WRITE` defined; `tests/host/test_ccp_proto.cpp` runs the codec. Status: **covered** (the
tests assert the acceptance criterion), **partial** (they assert part of it; the GAP line names the
rest), **GAP (host|compile|bench)**. The compile fixtures `tests/components/ccp/test.esp32-c6-idf.yaml`
(`common.yaml`: every action, every trigger, default `allow_write`) and
`test-write.esp32-c6-idf.yaml` (`common_write.yaml`: `allow_write: true`, `daq_ids`, templated
`dto_id`) prove that code generates and compiles; they assert no behavior. No ccp gate runs on the
bench; wire-level re-checks are [#142](https://github.com/kipp-ing/ESPCars/issues/142).

| ID | Test(s) | Status |
|---|---|---|
| CCP-TX-1 | `tests/ccp/test_spec.py: test_single_inject_choke_point` | covered |
| CCP-TX-2 | `tests/host/test_glue_transport_runtime.cpp: ccp_resumes_after_recovery` (loop passes with no request record nothing); `tests/host/test_glue_ccp_spec.cpp: ccp_s3_idle_setup_and_recovery_send_nothing` | covered |
| CCP-TX-3 | `tests/host/test_glue_transport_runtime.cpp: ccp_port_down_refuses_before_counter_and_reports_fc`, `ccp_switch_off_refuses_before_counter` (port gate before counter); `tests/host/test_glue_transport_runtime.cpp: ccp_runtime_read_initial_refusal_releases_state` (enabled gate); `tests/host/test_glue_transport_runtime.cpp: ccp_runtime_undeclared_daq_id_refuses_before_tx_and_write_gate_stays_closed` (write gate); `tests/host/test_glue_transport_runtime.cpp: ccp_b2_connect_busy_preserves_first_callback` (busy); `tests/host/test_glue_transport_runtime.cpp: ccp_b2_connect_refusal_recovers_and_callback_can_reenter` (inject refusal); `tests/host/test_glue_ccp_spec.cpp: ccp_s3_gate_order_and_inject_refusal_counter`; `tests/host/test_glue_ccp_spec.cpp: ccp_s3_send_write_gate_precedes_busy_reason` | covered |
| CCP-TX-4 | `tests/host/test_ccp_proto.cpp: ccp_proto_return_codes_and_write_classification` (DNLOAD, PROGRAM_6, SELECT_CAL_PAGE, SET_S_STATUS); `tests/host/test_glue_transport_runtime.cpp: ccp_runtime_undeclared_daq_id_refuses_before_tx_and_write_gate_stays_closed`; `tests/host/test_glue_transport_runtime.cpp: ccp_b2_payload_boundaries_preserve_write_gate_and_wire_bytes`; `tests/host/test_glue_ccp_spec.cpp: ccp_s3_all_write_opcodes_refused_before_inject`; `tests/host/test_glue_ccp_no_write.cpp: ccp_s3_binary_without_write_support_refuses_all_write_opcodes` | covered |
| CCP-TX-5 | `tests/host/test_ccp_proto.cpp: ccp_proto_return_codes_and_write_classification` (UPLOAD, SHORT_UP, GET_S_STATUS, GET_ACTIVE_CAL_PAGE, START_STOP, START_STOP_ALL not write); `tests/host/test_glue_ccp_spec.cpp: ccp_s3_service_codes_need_allow_write` | covered; D1 regression inverted |
| CCP-TX-6 | `tests/host/test_glue_transport_runtime.cpp: ccp_b2_connect_busy_preserves_first_callback` (one in flight); `tests/host/test_glue_transport_runtime.cpp: ccp_resumes_after_recovery` (first counter 0); `tests/host/test_glue_ccp_spec.cpp: ccp_s3_raw_wire_envelope_and_counter_wrap` | covered |
| CCP-TX-7 | `tests/host/test_ccp_proto.cpp: ccp_proto_connect_and_set_mta_are_little_endian`, `ccp_proto_transfer_encoders`, `ccp_proto_start_stop_prescaler_uses_requested_byte_order`; `tests/host/test_glue_transport_runtime.cpp: ccp_b2_payload_boundaries_preserve_write_gate_and_wire_bytes` (DNLOAD bytes); `tests/host/test_ccp_proto.cpp: ccp_s3_encoder_layouts_both_byte_orders`; `tests/host/test_glue_ccp_spec.cpp: ccp_s3_version_wire_layout` | covered |
| CCP-TX-8 | `tests/host/test_glue_transport_runtime.cpp: ccp_runtime_teardown_stop_refusal_and_timeouts_report_failure` (teardown timeouts finish once, nothing on a later pass); `tests/host/test_glue_ccp_spec.cpp: ccp_s3_plain_timeout_warns_once_without_retry`; `tests/host/test_glue_ccp_spec.cpp: ccp_s3_daq_setup_failures_keep_first_step` | covered |
| CCP-TX-9 | `tests/host/test_glue_transport_runtime.cpp: ccp_b2_payload_actions_reject_before_narrowing`; `tests/host/test_glue_transport_runtime.cpp: ccp_b2_payload_boundaries_preserve_write_gate_and_wire_bytes`; `tests/host/test_glue_ccp_spec.cpp: ccp_s3_invalid_runtime_arguments_send_nothing`, `ccp_s3_argument_refusals_warn_with_reason`; `tests/ccp/test_codegen.py::test_templated_size_and_length_generate_wide_lambdas`, `test_daq_read_generates_wide_lambdas`; `tests/host/test_glue_ccp_spec.cpp: ccp_daq_action_rejects_wide_arguments` | covered |
| CCP-TX-10 | `tests/host/test_ccp_proto.cpp: ccp_proto_read_memory_chunks_twelve_bytes_as_five_five_two`; `tests/host/test_glue_transport_runtime.cpp: ccp_runtime_read_continuation_refusal_completes_once_and_reenters`; `tests/host/test_glue_transport_runtime.cpp: ccp_port_down_refused_followups_are_silent` (failed read completes once); `tests/host/test_glue_ccp_spec.cpp: ccp_s3_read_twelve_bytes_wire_and_callback`; `tests/host/test_glue_ccp_spec.cpp: ccp_s3_read_negative_and_short_crm_release_request`; `tests/host/test_glue_ccp_spec.cpp: ccp_read_heap_refusal_and_exact_fit`; `tests/host/test_glue_ccp_spec.cpp: ccp_s3_read_during_write_is_refused`; `tests/host/test_glue_ccp_spec.cpp: ccp_memory_sequences_refuse_overlap_during_read_response` | covered; D3 regression inverted |
| CCP-TX-11 | `tests/host/test_glue_transport_runtime.cpp: ccp_runtime_write_refusal_completes_once_and_recovers`; `tests/host/test_glue_transport_runtime.cpp: ccp_port_down_refusal_code_survives_completion_callback`; `tests/host/test_glue_ccp_spec.cpp: ccp_s3_write_seven_bytes_wire_and_callback`, `ccp_s3_write_memory_early_refusals_warn_with_reason`; `tests/host/test_glue_ccp_spec.cpp: ccp_s3_reentrant_write_is_refused_first_callback_kept`; `tests/host/test_glue_ccp_spec.cpp: ccp_memory_sequences_refuse_overlap_during_read_response` | covered; D3 regression inverted |
| CCP-TX-12 | `tests/host/test_glue_transport_runtime.cpp: ccp_b2_collect_timeout_rejected_before_tx`; `tests/host/test_glue_transport_runtime.cpp: ccp_runtime_undeclared_daq_id_refuses_before_tx_and_write_gate_stays_closed`; `tests/host/test_glue_ccp_spec.cpp: ccp_s3_daq_refusal_reasons_and_warning`, `ccp_s3_daq_collect_timeout_precedes_undeclared_id_warning`, `ccp_s3_daq_undeclared_id_precedes_no_fields_warning`, `ccp_s3_daq_remaining_refusal_order_pairs`, `ccp_s3_daq_write_gate_precedes_busy_reason` (all 26 pairs that can fail together; no fields excludes a zero-size field or an overfull layout with a valid anchor), `ccp_s3_daq_refusals_warn_without_sequence_errors` (every refusal, the `send_` ones included); `tests/host/test_glue_ccp_spec.cpp: ccp_daq_action_rejects_wide_arguments` | covered |
| CCP-TX-13 | `tests/host/test_glue_transport_runtime.cpp: ccp_runtime_daq_routes_response_and_sample_ids_separately` (five setup replies, then collection); `tests/host/test_glue_transport_runtime.cpp: ccp_port_down_daq_step_in_flight_reports_only_that_step` (five steps); `tests/host/test_glue_ccp_spec.cpp: ccp_s3_daq_setup_wire_parameters`; `tests/host/test_glue_ccp_spec.cpp: ccp_s3_daq_setup_failures_keep_first_step`, `ccp_s3_short_daq_size_reply_fails_step`, `ccp_s3_nonzero_first_pid_counts_samples`; `tests/host/test_glue_ccp_spec.cpp: ccp_daq_read_refuses_non_daq_first_pid` | covered |
| CCP-TX-14 | `tests/host/test_glue_transport_runtime.cpp: ccp_runtime_teardown_negative_reply_reports_failure`, `ccp_runtime_teardown_refusal_defers_without_failure`, `ccp_runtime_teardown_stop_refusal_and_timeouts_report_failure`, `ccp_b2_collect_timeout_maximum_across_clock_wrap`; `tests/host/test_glue_ccp_spec.cpp: ccp_s3_teardown_failure_matrix_resends_refused_only`; `tests/host/test_glue_ccp_spec.cpp: ccp_s3_busy_collection_teardown_is_resent` (deferred then acknowledged: `ok`), `ccp_s3_busy_collection_resent_teardown_failure_reports` (resent step negative or timed out: failed once), `ccp_s3_port_down_during_stop_resends_stop`, `ccp_s3_allow_write_off_mid_read_fails_status_once` | covered; D2 regression inverted |
| CCP-TX-15 | `tests/host/test_glue_transport_runtime.cpp: ccp_b2_connect_busy_preserves_first_callback`, `ccp_b2_connect_refusal_recovers_and_callback_can_reenter`; `tests/host/test_glue_ccp_spec.cpp: ccp_s3_connected_cleared_by_port_down_and_timeouts`; `tests/host/test_glue_ccp_spec.cpp: ccp_negative_connect_clears_session` | covered |
| CCP-TX-16 | `tests/host/test_glue_ccp_spec.cpp: ccp_s3_daq_start_stop_actions_without_write_permission`; `tests/ccp/test_codegen.py::test_start_stop_daq_generated_modes` | covered |
| CCP-TX-17 | `tests/host/test_glue_transport_runtime.cpp: ccp_runtime_read_initial_refusal_releases_state`; `tests/host/test_glue_ccp_spec.cpp: ccp_s3_disable_during_daq_defers_teardown`; `tests/host/test_glue_ccp_spec.cpp: ccp_s3_sequence_refusal_reports_reason_synchronously`; `tests/host/test_glue_ccp_spec.cpp: ccp_s3_daq_refusals_warn_without_sequence_errors` | covered; D2 regression inverted |
| CCP-RX-1 | `tests/ccp/test_codegen.py::test_response_subscription_emitted_before_setup`, `test_static_daq_action_subscribes_dto_id_before_setup`, `test_dynamic_daq_uses_only_predeclared_receive_ids`; `tests/host/test_glue_transport_runtime.cpp: ccp_runtime_pre_setup_registration_receives_response_and_daq_once`; `tests/ccp/test_codegen.py::test_duplicate_receive_registrations_emitted_once`, `test_two_hubs_sharing_a_receive_id_each_register_it` | covered |
| CCP-RX-2 | `tests/host/test_glue_transport_runtime.cpp: ccp_runtime_daq_routes_response_and_sample_ids_separately` (unregistered `0x704`); `tests/host/test_glue_ccp_spec.cpp: ccp_s3_receive_filters_preserve_inflight_and_triggers` | covered |
| CCP-RX-3 | `tests/host/test_ccp_proto.cpp: ccp_proto_decodes_response_matches_counter_and_routes_daq`; `tests/host/test_ccp_proto.cpp: ccp_s3_empty_dto_invalid_and_event_pid_decodes_event` | covered; D5 regression inverted |
| CCP-RX-4 | `tests/host/test_ccp_proto.cpp: ccp_proto_decodes_response_matches_counter_and_routes_daq`; `tests/host/test_glue_transport_runtime.cpp: ccp_b2_negative_response_callback_observes_warning_once` (foreign counter ignored, rc `0x32`); `tests/host/test_glue_transport_runtime.cpp: ccp_runtime_daq_routes_response_and_sample_ids_separately` (CRM on DAQ ID ignored); `tests/host/test_glue_ccp_spec.cpp: ccp_s3_receive_filters_preserve_inflight_and_triggers` | covered |
| CCP-RX-5 | `tests/host/test_glue_transport_runtime.cpp: ccp_runtime_pre_setup_registration_receives_response_and_daq_once`; `tests/host/test_glue_ccp_spec.cpp: ccp_s3_event_message_on_all_subscribed_ids_fires_on_error` | covered; D5 regression inverted |
| CCP-RX-6 | `tests/host/test_glue_transport_runtime.cpp: ccp_runtime_daq_routes_response_and_sample_ids_separately`; `tests/host/test_ccp_proto.cpp: ccp_proto_daq_layout_totals_fit_and_offsets`, `ccp_proto_daq_anchor_comparison`; `tests/host/test_glue_ccp_spec.cpp: ccp_s3_anchor_collection_counts_and_last_valid_sample`; `tests/host/test_glue_ccp_spec.cpp: ccp_s3_nonzero_first_pid_counts_samples` | covered |
| CCP-RX-7 | `tests/host/test_glue_transport_runtime.cpp: ccp_port_down_aborts_daq_collect_teardown_after_recovery`, `ccp_switch_off_daq_teardown_after_on` (`port_down`); `tests/host/test_glue_ccp_spec.cpp: ccp_s3_daq_collection_failure_reasons`; `tests/host/test_glue_ccp_spec.cpp: ccp_s3_daq_setup_failures_keep_first_step` | covered |
| CCP-RX-8 | `tests/host/test_ccp_proto.cpp: ccp_port_down_code_is_distinct`; `tests/host/test_glue_transport_runtime.cpp: ccp_b2_negative_response_callback_observes_warning_once`; `tests/host/test_ccp_proto.cpp: ccp_s3_empty_dto_invalid_and_event_pid_decodes_event` | covered |
| CCP-RX-9 | `tests/host/test_ccp_proto.cpp: ccp_proto_daq_layout_totals_fit_and_offsets`, `ccp_proto_daq_anchor_comparison`; `tests/host/test_ccp_proto.cpp: ccp_s3_oversize_dnload_codec_copies_no_data` | covered |
| CCP-RX-10 | `tests/host/test_glue_transport_runtime.cpp: ccp_runtime_pre_setup_registration_receives_response_and_daq_once` (connected after CONNECT); `tests/host/test_glue_ccp_spec.cpp: ccp_s3_connected_cleared_by_port_down_and_timeouts`; `tests/host/test_glue_ccp_spec.cpp: ccp_negative_connect_clears_session` | covered |
| CCP-HLT-1 | `tests/host/test_glue_transport_runtime.cpp: ccp_port_down_refuses_before_counter_and_reports_fc`, `ccp_switch_off_refuses_before_counter`, `ccp_port_down_direct_refusals_report_once_per_request`, `ccp_switch_off_cause_once_per_transition` (DEBUG per refusal) | covered. Bench re-check #142. |
| CCP-HLT-2 | `tests/host/test_glue_transport_runtime.cpp: ccp_port_down_refusal_queue_is_bounded_and_preserves_commands`, `ccp_port_down_reentrant_refusal_is_deferred_and_recovers`, `ccp_switch_off_reentrant_refusal_is_deferred_and_recovers`, `ccp_port_down_refusal_code_survives_completion_callback` | covered |
| CCP-HLT-3 | `tests/host/test_glue_transport_runtime.cpp: ccp_port_down_refused_followups_are_silent`, `ccp_port_down_daq_step_in_flight_reports_only_that_step`, `ccp_port_down_daq_read_reports_one_deferred_error`, `ccp_port_down_refuses_before_counter_and_reports_fc` | covered |
| CCP-HLT-4 | `tests/host/test_glue_transport_runtime.cpp: ccp_port_down_fails_in_flight_once`, `ccp_switch_off_refuses_and_fails_in_flight_no_replay`, `ccp_port_down_aborts_daq_collect_teardown_after_recovery`, `ccp_switch_off_daq_teardown_after_on`, `ccp_cause_once_per_transition`, `ccp_switch_off_cause_once_per_transition`; `tests/host/test_glue_ccp_spec.cpp: ccp_s3_port_down_during_stop_resends_stop` | covered. Bench re-check #142. |
| CCP-HLT-5 | `tests/host/test_glue_transport_runtime.cpp: ccp_resumes_after_recovery`, `ccp_switch_off_refuses_and_fails_in_flight_no_replay`, `ccp_port_down_aborts_daq_collect_teardown_after_recovery`, `ccp_switch_off_daq_teardown_after_on`, `ccp_cause_once_per_transition`, `ccp_healthy_no_health_lines`; `tests/host/test_glue_ccp_spec.cpp: ccp_s3_health_recovery_preserves_next_unused_counter` | covered. Bench re-check #142. |
| CCP-HLT-6 | `tests/host/test_glue_transport_runtime.cpp: ccp_runtime_read_initial_refusal_releases_state`, `ccp_runtime_read_continuation_refusal_completes_once_and_reenters`, `ccp_runtime_write_refusal_completes_once_and_recovers`, `ccp_sequence_refusal_code_survives_health_flip_after_send_check`; `tests/host/test_glue_ccp_spec.cpp: ccp_s3_sequence_refusal_reports_reason_synchronously`; `tests/host/test_glue_ccp_spec.cpp: ccp_s3_daq_refusals_warn_without_sequence_errors`, `ccp_s3_busy_read_memory_refusal_warns_with_reason`, `ccp_s3_write_memory_early_refusals_warn_with_reason` | covered |
| CCP-HLT-7 | `tests/host/test_glue_ccp_spec.cpp: ccp_s3_listen_only_switch_off_reaches_inject` | covered |
| CCP-V-1 | `tests/test_platform_limits.py::test_platform_rejected` (component `ccp`) | covered |
| CCP-V-2 | `tests/ccp/test_schema.py::test_defaults_are_observe_first_and_little_endian`, `tests/ccp/test_schema.py::test_required_keys_rejected`, `tests/ccp/test_schema.py::test_extended_or_bad_ids_rejected`, `tests/ccp/test_schema.py::test_invalid_byte_order_rejected`, `tests/ccp/test_schema.py::test_b2_response_timeout_rejects_signed_deadline_overflow`, `tests/ccp/test_schema.py::test_b2_response_timeout_supported_maximum`; `tests/ccp/test_spec.py: test_hub_validation_edges` | covered |
| CCP-V-3 | `tests/ccp/test_schema.py::test_defaults_are_observe_first_and_little_endian`; `tests/ccp/test_schema.py::test_codegen_emits_observe_and_configured_write_defines` (both names occur in `to_code`); `tests/ccp/test_spec.py: test_generated_write_define_requires_opt_in` | covered |
| CCP-V-4 | `tests/ccp/test_spec.py: test_two_hubs_on_one_port_rejected_with_reason` | covered |
| CCP-V-5 | `tests/ccp/test_schema.py::test_tx_action_on_listen_only_port_rejected`, `tests/ccp/test_schema.py::test_set_enabled_on_listen_only_port_accepted`, `tests/ccp/test_schema.py::test_passive_hub_on_listen_only_port_accepted`, `tests/ccp/test_schema.py::test_tx_action_on_transmitting_port_accepted`, `tests/ccp/test_schema.py::test_tx_action_for_other_hub_on_listen_only_port_accepted`, `tests/ccp/test_schema.py::test_new_registered_ccp_action_defaults_to_tx_check` | covered |
| CCP-V-6 | `tests/ccp/test_schema.py::test_daq_receive_ids_accepted`, `tests/ccp/test_schema.py::test_daq_receive_ids_reject_invalid_or_unbounded_lists`; `tests/ccp/test_spec.py: test_hub_validation_edges` | covered |
| CCP-V-7 | `tests/ccp/test_schema.py::test_daq_anchor_accepted`, `tests/ccp/test_schema.py::test_daq_anchor_rejections`; `tests/ccp/test_spec.py: test_anchor_expect_seven_accepted_eight_rejected` | covered |
| CCP-V-8 | `tests/ccp/test_schema.py::test_actions_are_registered`, `tests/ccp/test_schema.py::test_b2_payload_length_rejected`, `tests/ccp/test_schema.py::test_b2_payload_length_boundaries_and_lambda_accepted`, `tests/ccp/test_schema.py::test_daq_read_action_accepted`, `tests/ccp/test_schema.py::test_daq_read_action_rejections`, `tests/ccp/test_schema.py::test_b2_collect_timeout_rejects_signed_deadline_overflow`, `tests/ccp/test_schema.py::test_b2_collect_timeout_supported_boundaries`; `tests/ccp/test_spec.py: test_action_numeric_boundaries`; `tests/ccp/test_spec.py: test_daq_action_defaults_and_layout_edges` | covered |
| CCP-V-9 | `tests/ccp/test_schema.py::test_select_cal_page_action_validates_regardless_of_write_permission`; `tests/ccp/test_schema.py::test_tx_action_on_transmitting_port_accepted` (write actions validate); compile fixture `test.esp32-c6-idf.yaml` | covered |
| CCP-V-10 | `tests/ccp/test_spec.py: test_empty_static_write_memory_rejected` | covered |
| CCP-STAT-1 | `tests/host/test_glue_ccp_spec.cpp: ccp_s3_response_automation_executes_in_production_observe_drain`; `tests/host/test_glue_ccp_spec.cpp: ccp_s3_plain_timeout_warns_once_without_retry`, `ccp_s3_sequence_refusal_reports_reason_synchronously`; `tests/host/test_glue_ccp_spec.cpp: ccp_s3_event_message_on_all_subscribed_ids_fires_on_error` | covered |
| CCP-STAT-2 | `tests/host/test_glue_transport_runtime.cpp: ccp_port_down_refused_followups_are_silent` (on_response runs before the follow-up); `tests/host/test_glue_ccp_spec.cpp: ccp_s3_connect_callback_order`; `tests/host/test_glue_ccp_spec.cpp: ccp_s3_read_during_write_is_refused`, `ccp_s3_reentrant_write_is_refused_first_callback_kept` | covered; D3 regression inverted |
| CCP-STAT-3 | `tests/host/test_glue_transport_runtime.cpp: ccp_b2_negative_response_warns_without_callback_and_recovers`, `ccp_b2_negative_response_callback_observes_warning_once`, `ccp_port_down_fails_in_flight_once`, `ccp_runtime_teardown_stop_refusal_and_timeouts_report_failure`; `tests/host/test_glue_ccp_spec.cpp: ccp_s3_plain_timeout_warns_once_without_retry`; `tests/host/test_glue_ccp_spec.cpp: ccp_s3_daq_refusal_reasons_and_warning`; `tests/host/test_glue_ccp_spec.cpp: ccp_s3_daq_refusals_warn_without_sequence_errors`, `ccp_s3_busy_read_memory_refusal_warns_with_reason`, `ccp_s3_write_memory_early_refusals_warn_with_reason`, `ccp_s3_argument_refusals_warn_with_reason`, `ccp_s3_short_daq_size_reply_fails_step`; `tests/host/test_glue_ccp_spec.cpp: ccp_daq_action_rejects_wide_arguments`; `tests/host/test_glue_ccp_spec.cpp: ccp_s3_event_message_on_all_subscribed_ids_fires_on_error` | covered |
| CCP-STAT-4 | compile fixture `test.esp32-c6-idf.yaml` (`common.yaml` uses every argument) | covered (compile) |

Compile coverage: `ccp.disconnect` in `common.yaml` and templated
`ccp.download`/`ccp.raw`/`ccp.write_memory` payloads in `common_write.yaml` — covered (compile fixtures
`test.esp32-c6-idf.yaml` and `test-write.esp32-c6-idf.yaml`).

## 9. Divergences and open questions

Related open issues, referenced and not re-filed: [#124](https://github.com/kipp-ing/ESPCars/issues/124)
(automations inside a drain), [#136](https://github.com/kipp-ing/ESPCars/issues/136) (open
ESPHome-review rows isotp/ccp), [#142](https://github.com/kipp-ing/ESPCars/issues/142)
(bench-pending isotp/ccp), [#64](https://github.com/kipp-ing/ESPCars/issues/64) (heap per packet),
[#152](https://github.com/kipp-ing/ESPCars/issues/152) (frame-port interface). D4, D6, D8, D9
and D10 were fixed in [#182](https://github.com/kipp-ing/ESPCars/issues/182); their numbers stay
retired.

- **D1 (fixed, #181; bench-pending).** `ACTION_SERVICE`, `DIAG_SERVICE`, `UNLOCK`, `GET_SEED`
  and `TEST` now require `allow_write`, including raw actions and C++ methods. `START_STOP`,
  `START_STOP_ALL` and `GET_DAQ_SIZE` stay ungated for DAQ reads. CCP-TX-4/5 and their §8 rows updated.
- **D2 (fixed, #181; bench-pending).** Refused DAQ stop/status submissions stay pending until the
  TX gates and command slot permit them. Cleanup holds the DAQ request and delays its callback,
  preserving the first failure. A deferral alone is no failure: a deferred step that is resent and
  acknowledged leaves the read `ok`; only a negative reply or a timeout to a sent step records one.
  Transmitted negative/time-out steps are not replayed. A stop finished with `0xFC` by a port-down
  edge is the exception: it may never have left the queue and is idempotent, so it is sent again.
  A status step the write gate refuses mid-read fails once instead of retrying.
  CCP-TX-14/17, CCP-HLT-3/4/5, CCP-STAT-1 and their §8 rows updated.
- **D3 (fixed, #181; bench-pending).** A new memory read or write is refused while either sequence
  is active, including during response/connected triggers; the original callback and data survive.
  CCP-TX-10/11, CCP-STAT-2 and their §8 rows updated. Related: #124 (callback ordering unchanged).
- **D5 (fixed, #217; bench-pending).** PID `0xFE` is an Event Message, delivered as
  `on_error(command=0xFE, return_code=data[0])` on every subscribed ID, without consuming the pending
  CRO or a DAQ sample. Events missing the error-code byte are invalid. Only PIDs 0–0xFD reach
  `on_daq`. No YAML PID field exists to validate; the first PID is supplied by GET_DAQ_SIZE, and a first
  PID above `0xFD` fails the read at that step before any DAQ configuration (CCP-TX-13).
  CCP-RX-3/5 and their §8 rows updated; the #184 ESPHome sentence now describes this routing.
- **#227 (fixed; bench-pending).** DAQ list/event/prescaler/samples lambdas retain 32-bit values
  until range checks; zero samples are refused. CCP-TX-9 and its §8 row updated (D8 extension).
- **#228 (fixed; bench-pending).** Any negative CONNECT reply clears `connected_` before on_error,
  so the next `connect_and` sends CONNECT again. CCP-RX-10/CCP-TX-15 and their §8 rows updated.
- **D7 (fixed in #184).** ARCHITECTURE row (k) now names the synchronous `0xFD` report of a refused
  memory-sequence step, the teardown sent from `on_frame` when a DAQ read reaches `samples` or after
  a failed DAQ step, and current cites; the ESPHome page limits "next loop pass" to `0xFC`. The
  §Layers line counts were not a divergence: the table is pinned to `7dddd9b`, where ccp's files have
  273/302/560 lines.

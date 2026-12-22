# `ccp` — specification v1

## 1. Scope and form

- **Scope:** `components/ccp/`: transmit (§3), receive (§4), port health and the gateway switch (§5),
  configuration (§6), triggers and status (§7). ccp has no sensor or binary_sensor platform.
  `GatewayPort::inject`, `tx_state()`, the observation drain and the variant rules are specified in
  [can_gateway-spec.md](can_gateway-spec.md) and appear here only where ccp depends on them.
- **Change process:** changes go through a PR and a review round
  ([PLAN §The loop](PLAN-robustness.md#the-loop-per-work-package)). A change to required behavior needs
  Jan's approval at spec time. A PR that changes cited code or tests updates the *Source* and the §8 row.
- **Form:** each requirement is `**CCP-<AREA>-<n>**` with normative *shall* sentences, then *Acceptance*
  (observable criteria) and *Source* (symbols). Bare C++ symbols are in `ccp/ccp.{h,cpp}` or
  `ccp/ccp_proto.h`, Python symbols in `ccp/__init__.py`; paths are relative to `components/`. IDs are
  cited in tests and issues and are never reused.
- Usage and YAML are in the [user guide](ccp-user-guide.md) and the
  [ESPHome page](esphome.io/components/ccp.mdx).

## 2. Terms and contexts

| Term | Meaning |
|---|---|
| hub | one `ccp:` entry, a `CcpHub`: a CCP 2.1 master bound to one can_gateway `GatewayPort` |
| CRO | Command Receive Object: the 8-byte frame the hub sends on `command_id` (byte 0 command, byte 1 counter, bytes 2–7 parameters) |
| DTO | Data Transmission Object: any frame the hub receives on `response_id` or a registered DAQ ID |
| CRM | Command Return Message: a DTO with byte 0 `0xFF`, byte 1 return code, byte 2 counter, bytes 3.. data |
| Event Message | a DTO with byte 0 `0xFE`; byte 1 is the ECU error code |
| DAQ DTO | a DTO with byte 0 `0x00`–`0xFD`, the PID |
| counter | `ctr_`, the 8-bit command counter written into CRO byte 1 |
| in flight | `in_flight_`: one CRO accepted by inject and not yet finished by a CRM, a timeout or a down edge. Accepted means queued: ccp gets no transmit-complete signal |
| memory sequence | `read_memory` or `write_memory` |
| follow-up | a CRO of a memory sequence or DAQ read after its first one, sent from the completion callback of the previous CRO |
| teardown | the two CROs that end a DAQ read: `START_STOP_ALL(0)` (the stop), then `SET_S_STATUS(0)` (the status step) |
| user-visible | a `send_` call with `user_visible = true`: direct commands and the first CRO of a memory sequence or DAQ read |
| write command | a command code for which `is_write_command()` is true (CCP-TX-4) |
| local codes | return codes the hub generates: `0xFB` short memory UPLOAD, `0xFC` port down or switch off, `0xFD` send refused, `0xFE` response timeout |
| port UP, down edge | `GatewayPort::tx_state() == UP`: controller health plus the gateway switch; a `listen_only` port ignores the switch. The down or up edge is the first `loop()` pass that sees the change (`HealthWatch`) |

ccp runs only in the ESPHome main-loop task
([ARCHITECTURE.md §Execution contexts](ARCHITECTURE.md#execution-contexts)):

| Context | Runs |
|---|---|
| generated `main()`, before setup | setters, receive-ID registration (`register_receive_id`) |
| action or lambda, synchronous | the first CRO of every request; the callbacks and `0xFD` `on_error` of a request refused there |
| can_gateway observation drain (`on_frame`) | CRM completion, every follow-up, DAQ samples, the teardown after the last sample or a failed step, and the triggers they fire ([#124](https://github.com/kipp-ing/ESPCars/issues/124)) |
| `CcpHub::loop()` | in this order: health edge, queued `0xFC` refusals; then, only while UP: response timeout, collect timeout, pending teardown step |

Row letters (k), (l) refer to [ARCHITECTURE.md §TX gate matrix, CAN](ARCHITECTURE.md#can).

## 3. Transmit (CCP-TX)

What a configuration can put on the wire, all on `command_id`, 11-bit, DLC 8. Rows other than the last are (k):

| Source | CROs | `allow_write` needed |
|---|---|---|
| `ccp.connect` | `CONNECT` (configured station) | no |
| `ccp.disconnect` | `DISCONNECT` (`end` 0/1, station) | no |
| `ccp.get_version` | `GET_CCP_VERSION` (2.1) | no |
| `ccp.exchange_id` | `EXCHANGE_ID` | no |
| `ccp.set_mta` | `SET_MTA` | no |
| `ccp.upload`, `ccp.short_upload` | `UPLOAD`, `SHORT_UP` | no |
| `ccp.download` | `DNLOAD` (1–5 bytes) | **yes** |
| `ccp.select_cal_page` | `SELECT_CAL_PAGE` | **yes** |
| `ccp.read_memory` | `SET_MTA`, then `UPLOAD` × ⌈len/5⌉ | no |
| `ccp.write_memory` | `SET_MTA`, then `DNLOAD_6` × ⌊len/6⌋, then one `DNLOAD` for a remainder | **yes** (checked up front and per CRO) |
| `ccp.start_daq`, `ccp.stop_daq` | `START_STOP_ALL(1)`, `START_STOP_ALL(0)` | no |
| `ccp.daq_read` | `GET_DAQ_SIZE`, `SET_DAQ_PTR`, `WRITE_DAQ` × (fields + anchor), `SET_S_STATUS(0x82)`, `START_STOP(1)`; teardown `START_STOP_ALL(0)`, `SET_S_STATUS(0)`, also from `loop()` | **yes** (checked up front and per CRO) |
| `ccp.raw` | any 1–8 bytes, zero-padded, byte 1 replaced by the counter | if byte 0 is a write command |
| `ccp.set_enabled` | no CRO of its own; enabling releases a pending teardown | — |
| lambdas, row (l) | every public `CcpHub` method, also those without an action: `get_seed`, `unlock`, `test`, `move`, `clear_memory`, `program`, `program6`, `build_checksum`, `diag_service`, `action_service`, `get_s_status`, `get_active_cal_page`, the single DAQ commands | per command (CCP-TX-4) |

**CCP-TX-1** The hub shall put frames on the bus only through `GatewayPort::inject`, called from
exactly one place, `CcpHub::send_`.
*Acceptance:* `inject(` has no other call site in `components/ccp/`.
*Source:* `send_`.
*Rationale:* one choke point makes the gate order of CCP-TX-3 complete for every command.

**CCP-TX-2** A hub shall send nothing at setup or from `loop()` unless an action or lambda started
a request. `loop()` itself shall send only the teardown of a DAQ read that was started this way;
automations and callbacks it fires can send what they contain.
*Acceptance:* a hub with no request, run through setup and repeated `loop()` passes, healthy or
recovering, records no frame.
*Source:* `loop`, `teardown_daq_read_`, `to_code`.

**CCP-TX-3** `send_` shall check, in this order, and refuse without transmitting at the first that
fails: port UP; hub enabled; write permission (CCP-TX-4); no CRO in flight; inject accepted. Only a
CRO that passes the first four consumes a counter value. A refused CRO shall not be queued.
*Acceptance:* a refusal at any of the first four gates leaves the counter and the inject call count
unchanged; an inject refusal consumes one counter value, logs a WARNING and leaves nothing in flight.
*Source:* `send_`.
*Rationale:* the port and switch gate is first, so a down port never reaches inject.

**CCP-TX-4** The write commands `DNLOAD`, `DNLOAD_6`, `WRITE_DAQ`, `MOVE`, `CLEAR_MEMORY`,
`PROGRAM`, `PROGRAM_6`, `SELECT_CAL_PAGE`, `SET_S_STATUS`, `ACTION_SERVICE`, `DIAG_SERVICE`,
`UNLOCK`, `GET_SEED` and `TEST` shall be sent only if the firmware was built with `USE_CCP_WRITE` and
the hub's `allow_write_` is true at that moment; otherwise each is refused with a WARNING log. The check reads CRO
byte 0 of every CRO, so it applies alike to `ccp.raw`, lambdas, follow-ups and the teardown.
*Acceptance:* with `allow_write: false` none of these codes reaches inject, by typed method or by
`ccp.raw`; the same holds in a binary without `USE_CCP_WRITE`; with `allow_write: true` a download is sent.
*Source:* `is_write_command`, `write_allowed_`, `send_`.
*Rationale:* `USE_CCP_WRITE` is global to the build, so a second hub with `allow_write: false` is
still held by its own `allow_write_`. `SET_S_STATUS` can request STORE or RESUME, and
`SELECT_CAL_PAGE` changes the data the ECU runs on, so both count as writes. `allow_write` guards only
this hub: `can_gateway.send` and `isotp.send` can emit any CCP command.

**CCP-TX-5** Every other command code, unknown codes in `ccp.raw` included, shall pass the write gate.
This includes the DAQ controls `GET_DAQ_SIZE`, `SET_DAQ_PTR`, `START_STOP` and `START_STOP_ALL`.
*Acceptance:* `GET_DAQ_SIZE`, `START_STOP` and `START_STOP_ALL` pass with `allow_write: false`.
*Source:* `is_write_command`.
*Rationale:* stopping a DAQ must never need write permission. The consequence is that starting one
(`START_STOP(1)` from raw or a lambda, `ccp.start_daq`) needs none either (CCP-TX-16).

**CCP-TX-6** At most one CRO shall be in flight per hub. Each CRO shall be 8 bytes on the
configured 11-bit `command_id`, standard frame, no RTR, byte 1 set to the counter (which then
increments mod 256), unused bytes zero.
*Acceptance:* a second request while one is in flight is refused and sends nothing; the first CRO
after boot carries counter 0; `ccp.raw` with fewer than 8 bytes is sent as 8 bytes, zero-padded,
with byte 1 replaced.
*Source:* `send_`, `raw`, `command`.

**CCP-TX-7** CRO parameters shall be laid out as below, unlisted bytes zero, multi-byte values in the
configured `byte_order`:

| Command | Bytes 2–7 |
|---|---|
| `CONNECT`, `TEST` | station 2–3; a station argument of 0 means the configured `station_address` |
| `DISCONNECT` | end flag 2, station 4–5 |
| `GET_CCP_VERSION` | main 2 (default 2), release 3 (default 1) |
| `SET_MTA` | MTA 2, ext 3, address 4–7 |
| `UPLOAD` | size 2 |
| `SHORT_UP` | size 2, ext 3, address 4–7 |
| `DNLOAD` | size 2, data from 3 |
| `DNLOAD_6`, `PROGRAM_6` | data 2–7 |
| `GET_DAQ_SIZE` | list 2, DTO ID 4–7 |
| `SET_DAQ_PTR` | list 2, ODT 3, element 4 |
| `WRITE_DAQ` | size 2, ext 3, address 4–7 |
| `START_STOP` | mode 2, list 3, last ODT 4, event 5, rate 6–7 |
| `START_STOP_ALL`, `SET_S_STATUS`, `GET_SEED` | mode, status or resource 2 |
| `BUILD_CHKSUM`, `MOVE` | size 2–5 |
| `UNLOCK`, `DIAG_SERVICE`, `ACTION_SERVICE` | up to 6 caller bytes from 2 |

*Acceptance:* the encoders, for both byte orders, produce the listed bytes.
*Source:* the encoders in `ccp/ccp_proto.h`; `CcpHub` command methods.

**CCP-TX-8** A CRO without a matching CRM shall finish with local code `0xFE` on the first `loop()`
pass, while the port is UP, at or after acceptance + `response_timeout`, and shall never be retried.
*Acceptance:* after the timeout `on_error(cmd, 0xFE)` fires once, the warning is set, and the
expired CRO is never resent. A DAQ setup or teardown timeout then proceeds per CCP-TX-13/14.
*Source:* `loop`, `finish_`, `send_`.

**CCP-TX-9** Request arguments shall be checked at their full runtime value, templated values
included, before any narrowing and before any frame is sent:

| Request | Accepted | Refusal also sets the warning |
|---|---|---|
| `dnload` / `raw` | 1–5 / 1–8 bytes | no |
| `upload`, `short_up` size | 1–5 | yes |
| `read_memory` length | 1–65535 | yes |
| `write_memory` data | not empty | yes |
| `unlock`, `diag_service`, `action_service` | ≤ 6 bytes, as `size_t` | yes |
| `dnload6`, `program6` | data not null | yes |
| `ccp.daq_read` `list`, `event` / `prescaler` / `samples` | 0–255 / 0–65535 / 1–65535, checked in the order list, event, prescaler, samples | yes |

Every refusal shall log the request and the reason at WARNING and send nothing; none fires `on_error`.
*Acceptance:* each bound passes at its edge with the bytes unchanged and is refused one past it;
sizes 257, 261 and 65537 and a 262-byte service payload, which would narrow to valid values, are refused.
*Source:* `refuse_`, `refuse_range_`, `dnload`, `raw`, `upload`, `short_up`, `read_memory`, `write_memory`,
`unlock`, `diag_service`, `action_service`, `dnload6`, `program6`, `CcpDaqReadAction`.

**CCP-TX-10** `read_memory(ext, address, len, cb)` shall send `SET_MTA(MTA 0, ext, address)` and
then `UPLOAD` in chunks of at most 5 bytes, each after the previous positive CRM. It shall call `cb`
exactly once: `(true, data)` after all `len` bytes arrived, or `(false, {})` on any failure.
- Before the first frame it shall refuse, in this order: a bad length (CCP-TX-9); a CRO in flight or an active
  read; an active write; a buffer that must grow beyond the largest free block. Each refusal logs its
  reason, sets the warning and calls `cb` synchronously; only the last one also fires
  `on_error(SET_MTA, 0xFD)`. An active sequence and its callback stay intact.
- A positive UPLOAD reply shorter than the chunk shall fire `on_response`, then log a WARNING, set the
  warning, fire `on_error(UPLOAD, 0xFB)` and fail the read.

*Acceptance:* a 12-byte read sends `SET_MTA`, `UPLOAD 5`, `UPLOAD 5`, `UPLOAD 2` and delivers the 12
bytes once; a negative or short reply stops the sequence and delivers one failure; an overlapping
request, also from `on_response` or `on_connected`, is refused.
*Source:* `read_memory`, `continue_read_`, `fail_sequence_`, `read_chunk`.
*Rationale:* the callback can run before `read_memory` returns, so a caller retries from a later loop pass.

**CCP-TX-11** `write_memory(ext, address, data, cb)` shall refuse, in this order, before any frame: empty data; a CRO in
flight; an active memory sequence; the write gate. Each refusal logs its reason, sets the warning,
does not call `cb` and leaves an active sequence intact. Otherwise it shall send `SET_MTA(MTA 0, ext, address)`,
`DNLOAD_6` for each full 6 bytes and one `DNLOAD` for a remainder, each after the
previous positive CRM. The first refused, negative or timed-out CRO, or a down edge, shall end the
sequence with nothing further sent. `cb` shall be called once: `true` after the last positive CRM,
`false` on the first failure, a refusal of `SET_MTA` inside `send_` included.
*Acceptance:* with `allow_write: false`, empty data or a CRO in flight nothing is sent, `cb` and
`on_error` stay silent and the warning is set; 7 bytes send `SET_MTA`, `DNLOAD_6`, `DNLOAD(1)`;
a failure at each step stops the chunks and calls `cb(false)` once.
*Source:* `write_memory`, `continue_write_`, `fail_sequence_`.
*Rationale:* this is the only sequence that writes ECU memory. A sequence that ends early leaves the
bytes already acknowledged written; there is no rollback.

**CCP-TX-12** `daq_read` shall refuse before any frame, in this order: zero `samples`;
`collect_timeout` outside 1–2147483647 ms; a `dto_id` that is neither the response ID nor registered;
no fields; a field of size 0; `require_anchor` without a configured `daq_anchor`; the write gate for
`WRITE_DAQ`; a CRO in flight or an active DAQ read, its teardown included; anchor plus fields over 7
bytes; then `send_`'s own refusal of `GET_DAQ_SIZE`. Every refusal shall log its reason and set the
warning, and fire neither the result callback nor a synchronous `on_error`; a port-down refusal still
queues its `0xFC` (CCP-HLT-2).
*Acceptance:* each refusal returns false, records no frame, logs one reason and sets the warning.
*Source:* `daq_read`.

**CCP-TX-13** An accepted `daq_read` shall send, each after the previous positive CRM:
`GET_DAQ_SIZE(list, dto_id)`, `SET_DAQ_PTR(list, 0, 0)`, one `WRITE_DAQ` per layout field (the
anchor first when required), `SET_S_STATUS(0x82)`, `START_STOP(1, list, 0, event, prescaler)`; then
collect until `samples` frames, `collect_timeout` or a down edge. The list's first PID is byte 4 of the positive
`GET_DAQ_SIZE` CRM ([field layout](https://scapy.readthedocs.io/en/latest/api/scapy.contrib.automotive.ccp.html));
a reply too short to carry it, or a first PID above `0xFD`, shall fail that step with a WARNING log
and the warning set. A failed, refused or timed-out setup step ends the read with that step's name,
sends no further setup step and runs the teardown.
*Acceptance:* with one field and no anchor, five CROs go out in this order with these parameters;
a negative reply to step n sends no step n+1 and starts the teardown; a positive `GET_DAQ_SIZE`
reply with one data byte, or with first PID `0xFE` or `0xFF`, ends the read with `GET_DAQ_SIZE` and
sends only the teardown.
*Source:* `daq_read`, `send_daq_step_`, `continue_daq_write_`, `begin_daq_collect_`.
*Rationale:* `START_STOP(1)` makes the ECU stream; the teardown is what stops it, and it runs after
every accepted `GET_DAQ_SIZE` because a lost reply does not prove that a step had no effect.

**CCP-TX-14** Every end of an accepted DAQ read (sample count, collect timeout, failed setup step,
down edge) shall run the teardown: `START_STOP_ALL(0)`, then `SET_S_STATUS(0)` whatever the first one's
result. The read stays active, its callback waits and no other DAQ read is accepted until both steps finished:

| Teardown step | Result |
|---|---|
| refused: slot busy, hub disabled, port down, switch off, inject refused | stays pending; one "teardown … deferred" WARNING until the step is sent; retried on every `loop()` pass that finds the port UP; no failure |
| positive CRM | done, next step |
| negative CRM or response timeout | failed, **never resent**; next step |
| stop in flight at a down edge (`0xFC`) | pending again, resent after recovery, before the status step; no failure |
| status step in flight at a down edge (`0xFC`) | failed, never resent |
| status step refused by the write gate (`allow_write` turned off during the read) | failed once, not sent; the read completes |

A failed step shall log that the ECU may still stream, set the warning, make `ok` false and be
recorded as `failed_step` unless an earlier failure is.
*Acceptance:* a busy slot, disabled hub, down port, switch off or inject refusal defers the step;
afterwards stop and status step are sent in order and the callback fires once, `ok` unless the setup,
the collection or a sent teardown step failed. A refused status step is retried without resending the
stop. No acknowledged, negative or timed-out step is replayed.
*Source:* `complete_daq_read_`, `teardown_daq_read_`, `advance_daq_teardown_`, `defer_daq_teardown_`,
`fail_daq_teardown_`, `fire_daq_read_`.
*Rationale:* a stop that is not sent leaves the ECU transmitting DAQ DTOs. The stop is idempotent and
may never have left the queue at a down edge, so resending it is safe. A retry that reaches inject and
is refused there costs a counter value and one `send_` WARNING per attempt.

**CCP-TX-15** `connect_and(cb)` shall call `cb(true)` without sending only while the hub is marked
connected (CCP-RX-10); otherwise it shall send `CONNECT` and call `cb` once with the outcome. A refused
`connect_and` shall return false and never call its callback; an in-flight caller's callback stays intact.
*Acceptance:* a second `connect_and` while the first is in flight sends nothing and its callback is
never called; the first callback fires once. After a down edge, a response timeout or a negative
CONNECT reply, `connect_and` sends `CONNECT`.
*Source:* `connect_and`, `send_`.

**CCP-TX-16** `ccp.start_daq` and `ccp.stop_daq` shall send `START_STOP_ALL` with mode 1 and 0
respectively and need no `allow_write`. The hub shall not stop by itself what `ccp.start_daq` started.
*Acceptance:* with `allow_write: false` each action sends one CRO, byte 0 `0x08`, byte 2 `1` or `0`.
*Source:* `ccp_start_daq`, `ccp_stop_daq`, `CcpDaqAction`, `start_stop_all`.
*Rationale:* `start_daq` makes the ECU transmit any DAQ list already configured in it; only an explicit
`ccp.stop_daq` or the teardown of a DAQ read ends that.

**CCP-TX-17** `ccp.set_enabled: false` shall refuse every later CRO at the enabled gate, follow-ups
and teardown included, without aborting the CRO in flight or an active DAQ read; a pending teardown
waits until the hub is enabled again (CCP-TX-14). The hub is enabled at boot.
*Acceptance:* a disabled hub sends nothing for a direct command or a sequence; a memory sequence
reports `on_error(cmd, 0xFD)`, a `daq_read` only sets the warning; after `enabled: true` a pending
teardown is sent from `loop()` and the DAQ callback fires once.
*Source:* `set_enabled`, `send_`, `teardown_daq_read_`.
*Rationale:* disabling the hub does not stop an ECU that is already streaming.

## 4. Receive (CCP-RX)

**CCP-RX-1** The response ID, every `daq_ids` entry and every static `ccp.daq_read` `dto_id`
shall be registered in generated `main()` before gateway setup, one `register_receive_id` per
distinct ID and hub; the runtime shall subscribe each ID once per hub. A templated `dto_id`
shall not be registered.
*Acceptance:* repeated IDs generate one registration, whichever codegen job runs first; two hubs that
share an ID each register it once; registering an ID twice subscribes it once at runtime.
*Source:* `register_receive_id`, `_register_receive_id`, `to_code`, `ccp_daq_read`.
*Rationale:* the gateway freezes its receive filters during setup.

**CCP-RX-2** `on_frame` shall ignore extended and RTR frames and frames whose ID is neither the
response ID nor a registered ID.
*Acceptance:* such a frame changes no state, fires no trigger and sends nothing.
*Source:* `on_frame`.

**CCP-RX-3** `decode_dto` shall classify a frame by byte 0:

| Byte 0 | Minimum length | Kind |
|---|---|---|
| `0xFF` | 3 | CRM: return code byte 1, counter byte 2, data from byte 3 |
| `0xFE` | 2 | Event Message, payload from byte 1 |
| `0x00`–`0xFD` | 1 | DAQ DTO, data from byte 1 |

A shorter or empty frame is invalid and ignored.
*Acceptance:* `FF 00 42 01..05` decodes to CRM, rc 0, ctr `0x42`, 5 data bytes; `01 09 08 07` to
DAQ PID 1 with 3 bytes; `FF 00` and `FE` to invalid.
*Source:* `decode_dto`.

**CCP-RX-4** A CRM shall complete the CRO in flight only if it arrives on the response ID and its
counter equals the in-flight counter; return code 0 is success, any other code a failure carrying
that code. Any other CRM shall be ignored.
*Acceptance:* a CRM with the wrong counter, or a CRM on a DAQ ID, leaves the request in flight and
fires nothing; a CRM with rc `0x32` fires `on_error(cmd, 0x32)`.
*Source:* `on_frame`, `matches_response`.

**CCP-RX-5** Every DAQ DTO on any subscribed ID, the response ID included, shall fire `on_daq(pid,
data)`, whether or not a DAQ read is active. An Event Message on any of these IDs shall instead log a WARNING, set the warning
and fire `on_error(0xFE, data[0])`, without completing the CRO in flight or counting as a sample.
*Acceptance:* a `00 2A` frame on the response ID fires `on_daq` once; an Event Message fires
`on_error` once, no `on_daq`, and a later CRM still completes the CRO.
*Source:* `on_frame`.

**CCP-RX-6** While a DAQ read collects, only DAQ DTOs on its `dto_id` whose PID equals the first
PID (CCP-TX-13) shall count: each increments `frames_seen`. With an anchor required, a frame is valid
only if the anchor bytes match. A valid frame that holds the whole layout replaces the stored values;
a shorter one leaves them unchanged. The read completes when `frames_seen` reaches `samples`.
*Acceptance:* samples on other IDs are not counted; one `00 2A` frame on `dto_id` with `samples: 1`
and first PID 0 yields `ok`, `frames_seen == 1`, `values[0] == {0x2A}`; with first PID `0x30`, a
`00` frame is not counted and two `30` frames complete the read.
*Source:* `on_frame`, `handle_daq_frame_`, `daq_anchor_matches`.

**CCP-RX-7** A DAQ read's `failed_step` shall be the first of: the failed setup step
(`GET_DAQ_SIZE`, `SET_DAQ_PTR`, `WRITE_DAQ`, `SET_S_STATUS`, `START_STOP`), `collect_timeout` or
`port_down` (a down edge while collecting; during setup it is the step in flight); `anchor` if an
anchor was required and none matched; `sample` if no valid complete frame arrived; the failed teardown step,
`teardown START_STOP_ALL` or `teardown SET_S_STATUS`. `ok` is true only when it stays null.
*Acceptance:* a down edge during collection yields `port_down`; a collect timeout with no frames
yields `collect_timeout`.
*Source:* `complete_daq_read_`, `fail_daq_teardown_`, `loop`.

**CCP-RX-8** The local codes `0xFB`–`0xFE` shall be distinct from each other and from the CRM
marker; ECU return codes shall reach `on_error` unchanged.
*Acceptance:* static assertion on the constants; a CRM with rc `0x32` reaches `on_error` as `0x32`.
*Source:* `CCP_SHORT_UPLOAD`, `CCP_PORT_DOWN`, `CCP_SEND_REFUSED`, `CCP_TIMEOUT`, `CCP_RESPONSE_MARKER`.

**CCP-RX-9** The codec shall stay within the 8-byte frame: `dnload` copies data only for size ≤ 5,
the DAQ layout is at most 7 bytes after the PID, and `daq_anchor_matches` returns false when the
anchor would read past the frame.
*Acceptance:* a 4-byte anchor at offset 1 against a 4-byte frame does not match; a 4+4-byte layout
does not fit one ODT.
*Source:* `dnload`, `daq_total_size`, `daq_fits_one_odt`, `daq_field_offset`, `daq_anchor_matches`.

**CCP-RX-10** The hub shall mark itself connected on a positive `CONNECT` CRM, and not connected
on a failed `CONNECT` (before `on_error`), on a positive `DISCONNECT` CRM (after `on_response`), at a
down edge, and on the response timeout of any command.
*Acceptance:* `is_connected()` is true after a positive CONNECT reply; false after a positive
DISCONNECT reply, a down edge, or a timed-out command; a negative DISCONNECT reply leaves it true.
*Source:* `finish_`, `loop`.
*Rationale:* an ECU that stopped answering, or a bus the hub lost, ends the assumed session, so
`connect_and` reconnects instead of reporting a stale connection.

## 5. Port health and the gateway switch (CCP-HLT)

**CCP-HLT-1** When the port is not UP (bus-off, not running, or the gateway switch off), `send_`
shall refuse before the counter and inject, log the cause at DEBUG, and transmit nothing.
*Acceptance:* with the port bus-off or the switch off, `connect` returns false, inject is not
called and the counter stays 0.
*Source:* `send_`; `GatewayPort::tx_state`.

**CCP-HLT-2** A port-down refusal of a user-visible send shall queue its command byte (at most 8,
excess counted). The next `loop()` pass shall empty the queue first, then deliver each as
`on_error(cmd, 0xFC)`, and log the dropped count at DEBUG.
*Acceptance:* 10 refusals before one `loop()` deliver 8 `on_error` calls in order and one
"dropped 2" DEBUG line; a refusal issued from inside `on_error` arrives on the following pass.
*Source:* `send_`, `loop`, `pending_refusals_`.

**CCP-HLT-3** Only direct commands and the first CRO of a memory sequence (`SET_MTA`) or DAQ read
(`GET_DAQ_SIZE`) shall be user-visible; port-down refusals of follow-ups and teardown steps shall
queue nothing and fire no `on_error`.
*Acceptance:* a port going down between a CRM and the next follow-up yields no `on_error` and no
inject call while down; after recovery, only a pending teardown sends.
*Source:* `send_sequence_`, `send_daq_step_`, `teardown_daq_read_`.

**CCP-HLT-4** At a down edge the hub shall log the cause once at WARNING, set the warning, finish a
CRO in flight with `0xFC` (DEBUG log, `on_error` once, sequence released) and end a collecting DAQ
read with `port_down`. While down, `loop()` shall send nothing and run no timeout; a teardown waits (CCP-TX-14).
*Acceptance:* 20 `loop()` passes while down yield one port-health WARNING, one `on_error(cmd, 0xFC)`
for an in-flight command, and no frame.
*Source:* `loop`, `finish_`, `teardown_daq_read_`.

**CCP-HLT-5** At the up edge the hub shall log recovery once at INFO and replay no command, DAQ setup
step or memory follow-up. The sole exception is a pending teardown step, which includes a stop that was
in flight at the down edge (CCP-TX-14).
*Acceptance:* recovery without a pending teardown sends nothing; with one it sends only stop and
status step in order, using the next unused counters, and fires the DAQ result once.
*Source:* `loop`, `teardown_daq_read_`.
*Rationale:* the teardown stops ECU streaming that this hub requested; other work belongs to the user.

**CCP-HLT-6** A memory-sequence CRO refused inside `send_sequence_` shall set the warning, release the
sequence (`cb(false)` or `cb(false, {})`), and then, unless the reason is port down, fire
`on_error(cmd, 0xFD)` synchronously. A port-down refusal follows CCP-HLT-2/3.
*Acceptance:* a `read_memory` refused inside `send_sequence_` fires `on_error` once before it
returns; a refused follow-up fires once and nothing on the next pass; the hub accepts a new request
from inside that callback.
*Source:* `send_sequence_`, `fail_sequence_`.

**CCP-HLT-7** On a `listen_only` port, where `tx_state()` ignores the switch, a lambda-issued CRO
shall pass the health gate and be refused by inject ("cannot transmit"), sending nothing.
*Acceptance:* a hub on a listen-only stub port, `connect()` from C++, records no frame and logs
the inject refusal.
*Source:* `send_`; `GatewayPort::inject`.

## 6. Configuration rules (CCP-V)

**CCP-V-1** The hub shall validate only on ESP32 with ESP-IDF. The variant rules of the port apply
(CG-V27 for the ESP32-C5).
*Acceptance:* ESP8266 and ESP32-Arduino configs fail schema validation.
*Source:* `CONFIG_SCHEMA`.

**CCP-V-2** Hub keys shall validate as: `id`, `can_gateway_id` required; `command_id` (default
`0x700`) and `response_id` (default `0x701`) 11-bit; `station_address` 16-bit, default `0x0001`;
`byte_order` `little` (default) or `big`; `response_timeout` default 100 ms, at most
2147483647 ms (0 accepted).
*Acceptance:* defaults as listed; `0x800`, `-1`, an unknown byte order or `2147483648ms` fail.
*Source:* `CONFIG_SCHEMA`, `_can_id`, `_byte_order`, `_response_timeout`.
*Rationale:* the timeout limits here and in CCP-V-8 keep signed deadline comparisons valid across clock wrap.

**CCP-V-3** `allow_write` shall default to false, and codegen shall emit `USE_CCP_WRITE` only for a
hub with `allow_write: true`; `USE_CAN_GATEWAY_OBSERVE` always.
*Acceptance:* a default hub validates with `allow_write` false and generates no `USE_CCP_WRITE`.
*Source:* `CONFIG_SCHEMA`, `to_code`.
*Rationale:* a default must never widen TX (CLAUDE.md).

**CCP-V-4** At most one hub shall reference a given port.
*Acceptance:* two hubs on the same `can_gateway_id` fail final validation with "already used by
another CCP hub".
*Source:* `_final_validate`.

**CCP-V-5** On a `listen_only` port, every registered `ccp.*` action other than `ccp.set_enabled`
that targets this hub, including actions registered later, shall fail final validation; a hub
with no such action, with `daq_ids` or `on_daq`, shall validate. Lambdas are not seen (CCP-HLT-7).
*Acceptance:* each TX action fails with "transmits … could never send … meant to transmit";
`ccp.set_enabled`, a passive hub, and an action for another hub validate.
*Source:* `_final_validate`.

**CCP-V-6** `daq_ids` shall be a list of at most 2048 11-bit IDs, default empty.
*Acceptance:* `[0, 0x702, 0x7FF]` validates; `-1`, `0x800` or 2049 entries fail.
*Source:* `CONFIG_SCHEMA`.

**CCP-V-7** `daq_anchor` shall need `address` (32-bit) and `expect` (1–7 bytes); `ext` defaults to 0.
*Acceptance:* empty `expect`, more than 7 bytes, or a missing `address` fail.
*Source:* `DAQ_ANCHOR_SCHEMA`.

**CCP-V-8** Action keys shall validate as below; every key except `fields` accepts a lambda.

| Action | Keys |
|---|---|
| `disconnect` | `end` default false |
| `set_mta` | `mta` 0–255 default 0; `ext` 0–255 and `address` 32-bit required |
| `upload`, `short_upload` | `size` 1–5; `short_upload` also `ext`, `address` required |
| `download`, `raw` | `data` 1–5, 1–8 bytes |
| `read_memory` | `ext`, `address` required; `length` 1–65535 |
| `write_memory` | `ext`, `address` required; `data` per CCP-V-10 |
| `daq_read` | `fields` ≥ 1, each `address`, `size` 1–7, `ext` default 0, total ≤ 7 bytes; `dto_id` 11-bit default `0x702`; `list`, `event` 0–255 default 0; `prescaler` 0–65535 default 10; `samples` 1–65535 default 30; `collect_timeout` 1–2147483647 (ms, plain integer) default 5000; `require_anchor` default true |
| `set_enabled` | `enabled` required |

*Acceptance:* each bound passes at its edge and fails one past it.
*Source:* `_payload_bytes`, `DAQ_FIELD_SCHEMA`, `_daq_fields_fit`, `DAQ_READ_SCHEMA`, the `register_action` calls.

**CCP-V-9** Write actions (`ccp.download`, `ccp.write_memory`, `ccp.select_cal_page`, `ccp.daq_read`,
`ccp.raw` with a write command) shall validate and compile with `allow_write: false`; the refusal is
at runtime (CCP-TX-4).
*Acceptance:* the default compile fixture, `allow_write` unset, compiles with
`ccp.select_cal_page` and `ccp.daq_read`.
*Source:* the `register_action` calls.

**CCP-V-10** A static `ccp.write_memory` `data` list shall hold at least one byte; a templated
`data` is checked at runtime (CCP-TX-9).
*Acceptance:* `data: []` fails with "ccp.write_memory data must contain at least 1 byte" at path
`data`; `[1]` and a lambda validate.
*Source:* `_WRITE_BYTES`.

## 7. Triggers and status (CCP-STAT)

**CCP-STAT-1** The hub shall fire its triggers in these contexts:

| Trigger | Context |
|---|---|
| `on_response`, `on_connected`, `on_daq` | can_gateway drain |
| `on_error`: negative CRM, Event Message, `0xFB` | can_gateway drain |
| `on_error`: `0xFE` timeout, `0xFC` | `CcpHub::loop()` |
| `on_error`: `0xFD` | synchronously in the call that issued the refused CRO: the action, or the drain for a follow-up |
| `on_daq_read` | where the status step finishes: the drain for its CRM, `loop()` for its timeout or a down edge; if the write gate refuses it, where the stop finished |

*Acceptance:* an automation in any of them that issues a CCP action runs before the triggering call
returns; `on_daq_read` fires only after the teardown.
*Source:* `loop`, `finish_`, `on_frame`, `send_sequence_`, `fire_daq_read_`.

**CCP-STAT-2** On a CRM, the hub shall clear `in_flight_`, then fire `on_response` (success) or
`on_error` (failure), then `on_connected` for a positive CONNECT, then the internal callback that
sends the follow-up. A memory sequence stays reserved through the triggers. A CRO sent from a
trigger takes the free slot, so the follow-up is refused as busy and its sequence or DAQ read ends as failed.
*Acceptance:* an `on_response` automation that turns the port down makes the next follow-up of the
same sequence a refused, silent send; a memory request from it is refused (CCP-TX-10/11).
*Source:* `finish_`, `read_memory`, `write_memory`.

**CCP-STAT-3** The component warning shall be cleared only by a positive CRM and set by:
an Event Message; a CRO that ends with a negative CRM, a timeout or a down edge; a down edge itself; a short memory UPLOAD; a
refused memory sequence (CCP-TX-10/11, CCP-HLT-6) or `daq_read` (CCP-TX-12); an argument refusal
marked "yes" in CCP-TX-9; a `GET_DAQ_SIZE` reply without a valid first PID; a failed teardown step, and
again when that read completes. A refused `dnload` or `raw` argument, any other direct command refused inside
`send_`, a teardown deferral, and a collection that ends as `collect_timeout`, `anchor` or `sample` shall leave
the warning unchanged.
*Acceptance:* a negative reply sets the warning before `on_error` runs; the next positive reply
clears it; an early refusal sets it and the next positive reply clears it.
*Source:* `finish_`, `on_frame`, `refuse_`, `refuse_range_`, `send_sequence_`, `daq_read`,
`fail_daq_teardown_`, `fire_daq_read_`.

**CCP-STAT-4** Trigger arguments shall be: `on_response(command, return_code, data)`,
`on_error(command, return_code)`, `on_daq(pid, data)`, `on_daq_read(ok, anchor_ok, frames_seen,
values)`, `on_connected()`. The `data` vectors of `on_response` and `on_daq` shall be built only when
the trigger has a listener.
*Acceptance:* the compile fixture uses every argument; without listeners, frames allocate nothing.
*Source:* `to_code`, `finish_`, `on_frame`.

## 8. Traceability

| Key | File |
|---|---|
| P | `tests/host/test_ccp_proto.cpp`: the codec |
| R | `tests/host/test_glue_transport_runtime.cpp`: the production glue against `tests/host/transport_stubs.h`, with `USE_CCP_WRITE` |
| S | `tests/host/test_glue_ccp_spec.cpp`: same glue |
| N | `tests/host/test_glue_ccp_no_write.cpp`: same glue without `USE_CCP_WRITE` |
| V, G, E | `tests/ccp/`: `test_schema.py`, `test_codegen.py`, `test_spec.py` |
| L | `tests/test_platform_limits.py` |
| C | compile fixtures `tests/components/ccp/`: `test.esp32-c6-idf.yaml` (every action and trigger, default `allow_write`) and `test-write.esp32-c6-idf.yaml` (`allow_write: true`, `daq_ids`, templated values); they prove that code generates and compiles, nothing more |

A key applies to every name after it. Every row is **covered** (the tests assert the acceptance
criterion). No ccp gate runs on the bench; bench-pending checks are in
[#142](https://github.com/kipp-ing/ESPCars/issues/142).

| ID | Tests |
|---|---|
| CCP-TX-1 | E: `test_single_inject_choke_point` |
| CCP-TX-2 | R: `ccp_resumes_after_recovery`; S: `ccp_s3_idle_setup_and_recovery_send_nothing` |
| CCP-TX-3 | R: `ccp_port_down_refuses_before_counter_and_reports_fc`, `ccp_switch_off_refuses_before_counter`, `ccp_runtime_read_initial_refusal_releases_state`, `ccp_runtime_undeclared_daq_id_refuses_before_tx_and_write_gate_stays_closed`, `ccp_b2_connect_busy_preserves_first_callback`, `ccp_b2_connect_refusal_recovers_and_callback_can_reenter`; S: `ccp_s3_gate_order_and_inject_refusal_counter`, `ccp_s3_send_write_gate_precedes_busy_reason`, `ccp_typed_commands_cannot_bypass_write_or_busy_gate` |
| CCP-TX-4 | P: `ccp_proto_return_codes_and_write_classification`; R: `ccp_runtime_undeclared_daq_id_refuses_before_tx_and_write_gate_stays_closed`, `ccp_b2_payload_boundaries_preserve_write_gate_and_wire_bytes`; S: `ccp_s3_all_write_opcodes_refused_before_inject`, `ccp_typed_commands_cannot_bypass_write_or_busy_gate`; N: `ccp_s3_binary_without_write_support_refuses_all_write_opcodes` |
| CCP-TX-5 | P: `ccp_proto_return_codes_and_write_classification`; S: `ccp_s3_service_codes_need_allow_write` |
| CCP-TX-6 | R: `ccp_b2_connect_busy_preserves_first_callback`, `ccp_resumes_after_recovery`; S: `ccp_s3_raw_wire_envelope_and_counter_wrap` |
| CCP-TX-7 | P: `ccp_proto_connect_and_set_mta_are_little_endian`, `ccp_proto_transfer_encoders`, `ccp_proto_start_stop_prescaler_uses_requested_byte_order`, `ccp_s3_encoder_layouts_both_byte_orders`, `ccp_daq_invalid_offsets_and_size_byte_order`; R: `ccp_b2_payload_boundaries_preserve_write_gate_and_wire_bytes`; S: `ccp_s3_version_wire_layout` |
| CCP-TX-8 | R: `ccp_runtime_teardown_stop_refusal_and_timeouts_report_failure`; S: `ccp_s3_plain_timeout_warns_once_without_retry`, `ccp_s3_daq_setup_failures_keep_first_step` |
| CCP-TX-9 | R: `ccp_b2_payload_actions_reject_before_narrowing`, `ccp_b2_payload_boundaries_preserve_write_gate_and_wire_bytes`; S: `ccp_s3_invalid_runtime_arguments_send_nothing`, `ccp_s3_argument_refusals_warn_with_reason`, `ccp_daq_action_rejects_wide_arguments`; G: `test_templated_size_and_length_generate_wide_lambdas`, `test_daq_read_generates_wide_lambdas` |
| CCP-TX-10 | P: `ccp_proto_read_memory_chunks_twelve_bytes_as_five_five_two`; R: `ccp_runtime_read_continuation_refusal_completes_once_and_reenters`, `ccp_port_down_refused_followups_are_silent`; S: `ccp_s3_read_twelve_bytes_wire_and_callback`, `ccp_s3_read_negative_and_short_crm_release_request`, `ccp_read_heap_refusal_and_exact_fit`, `ccp_s3_read_during_write_is_refused`, `ccp_memory_sequences_refuse_overlap_during_read_response`, `ccp_read_refusal_releases_idle_storage`, `ccp_read_success_callback_starts_next_read` |
| CCP-TX-11 | R: `ccp_runtime_write_refusal_completes_once_and_recovers`, `ccp_port_down_refusal_code_survives_completion_callback`; S: `ccp_s3_write_seven_bytes_wire_and_callback`, `ccp_s3_write_memory_early_refusals_warn_with_reason`, `ccp_s3_reentrant_write_is_refused_first_callback_kept`, `ccp_memory_sequences_refuse_overlap_during_read_response`, `ccp_write_failure_stops_chunks_and_releases_sequence` |
| CCP-TX-12 | R: `ccp_b2_collect_timeout_rejected_before_tx`, `ccp_runtime_undeclared_daq_id_refuses_before_tx_and_write_gate_stays_closed`; S: `ccp_s3_daq_refusal_reasons_and_warning`, `ccp_s3_daq_collect_timeout_precedes_undeclared_id_warning`, `ccp_s3_daq_undeclared_id_precedes_no_fields_warning`, `ccp_s3_daq_remaining_refusal_order_pairs`, `ccp_s3_daq_write_gate_precedes_busy_reason`, `ccp_s3_daq_refusals_warn_without_sequence_errors`, `ccp_daq_action_rejects_wide_arguments` |
| CCP-TX-13 | R: `ccp_runtime_daq_routes_response_and_sample_ids_separately`, `ccp_port_down_daq_step_in_flight_reports_only_that_step`; S: `ccp_s3_daq_setup_wire_parameters`, `ccp_s3_daq_setup_failures_keep_first_step`, `ccp_s3_short_daq_size_reply_fails_step`, `ccp_s3_nonzero_first_pid_counts_samples`, `ccp_daq_read_refuses_non_daq_first_pid` |
| CCP-TX-14 | R: `ccp_runtime_teardown_negative_reply_reports_failure`, `ccp_runtime_teardown_refusal_defers_without_failure`, `ccp_runtime_teardown_stop_refusal_and_timeouts_report_failure`, `ccp_b2_collect_timeout_maximum_across_clock_wrap`; S: `ccp_s3_teardown_failure_matrix_resends_refused_only`, `ccp_s3_busy_collection_teardown_is_resent`, `ccp_s3_busy_collection_resent_teardown_failure_reports`, `ccp_s3_port_down_during_stop_resends_stop`, `ccp_s3_allow_write_off_mid_read_fails_status_once` |
| CCP-TX-15 | R: `ccp_b2_connect_busy_preserves_first_callback`, `ccp_b2_connect_refusal_recovers_and_callback_can_reenter`; S: `ccp_s3_connected_cleared_by_port_down_and_timeouts`, `ccp_negative_connect_clears_session` |
| CCP-TX-16 | S: `ccp_s3_daq_start_stop_actions_without_write_permission`; G: `test_start_stop_daq_generated_modes` |
| CCP-TX-17 | R: `ccp_runtime_read_initial_refusal_releases_state`; S: `ccp_s3_disable_during_daq_defers_teardown`, `ccp_s3_sequence_refusal_reports_reason_synchronously`, `ccp_s3_daq_refusals_warn_without_sequence_errors` |
| CCP-RX-1 | G: `test_response_subscription_emitted_before_setup`, `test_static_daq_action_subscribes_dto_id_before_setup`, `test_dynamic_daq_uses_only_predeclared_receive_ids`, `test_duplicate_receive_registrations_emitted_once`, `test_two_hubs_sharing_a_receive_id_each_register_it`; R: `ccp_runtime_pre_setup_registration_receives_response_and_daq_once` |
| CCP-RX-2 | R: `ccp_runtime_daq_routes_response_and_sample_ids_separately`; S: `ccp_s3_receive_filters_preserve_inflight_and_triggers` |
| CCP-RX-3 | P: `ccp_proto_decodes_response_matches_counter_and_routes_daq`, `ccp_s3_empty_dto_invalid_and_event_pid_decodes_event` |
| CCP-RX-4 | P: `ccp_proto_decodes_response_matches_counter_and_routes_daq`; R: `ccp_b2_negative_response_callback_observes_warning_once`, `ccp_runtime_daq_routes_response_and_sample_ids_separately`; S: `ccp_s3_receive_filters_preserve_inflight_and_triggers` |
| CCP-RX-5 | R: `ccp_runtime_pre_setup_registration_receives_response_and_daq_once`; S: `ccp_s3_event_message_on_all_subscribed_ids_fires_on_error` |
| CCP-RX-6 | R: `ccp_runtime_daq_routes_response_and_sample_ids_separately`; P: `ccp_proto_daq_layout_totals_fit_and_offsets`, `ccp_proto_daq_anchor_comparison`; S: `ccp_s3_anchor_collection_counts_and_last_valid_sample`, `ccp_s3_nonzero_first_pid_counts_samples`, `ccp_daq_reuses_complete_sample_without_listeners` |
| CCP-RX-7 | R: `ccp_port_down_aborts_daq_collect_teardown_after_recovery`, `ccp_switch_off_daq_teardown_after_on`; S: `ccp_s3_daq_collection_failure_reasons`, `ccp_s3_daq_setup_failures_keep_first_step`, `ccp_daq_timeout_broadcast_after_teardown` |
| CCP-RX-8 | P: `ccp_port_down_code_is_distinct`, `ccp_s3_empty_dto_invalid_and_event_pid_decodes_event`; R: `ccp_b2_negative_response_callback_observes_warning_once`; S: `ccp_negative_codes_reach_error_callback_unchanged` |
| CCP-RX-9 | P: `ccp_proto_daq_layout_totals_fit_and_offsets`, `ccp_proto_daq_anchor_comparison`, `ccp_s3_oversize_dnload_codec_copies_no_data`, `ccp_daq_invalid_offsets_and_size_byte_order` |
| CCP-RX-10 | R: `ccp_runtime_pre_setup_registration_receives_response_and_daq_once`; S: `ccp_s3_connected_cleared_by_port_down_and_timeouts`, `ccp_negative_connect_clears_session` |
| CCP-HLT-1 | R: `ccp_port_down_refuses_before_counter_and_reports_fc`, `ccp_switch_off_refuses_before_counter`, `ccp_port_down_direct_refusals_report_once_per_request`, `ccp_switch_off_cause_once_per_transition` |
| CCP-HLT-2 | R: `ccp_port_down_refusal_queue_is_bounded_and_preserves_commands`, `ccp_port_down_reentrant_refusal_is_deferred_and_recovers`, `ccp_switch_off_reentrant_refusal_is_deferred_and_recovers`, `ccp_port_down_refusal_code_survives_completion_callback` |
| CCP-HLT-3 | R: `ccp_port_down_refused_followups_are_silent`, `ccp_port_down_daq_step_in_flight_reports_only_that_step`, `ccp_port_down_daq_read_reports_one_deferred_error`, `ccp_port_down_refuses_before_counter_and_reports_fc` |
| CCP-HLT-4 | R: `ccp_port_down_fails_in_flight_once`, `ccp_switch_off_refuses_and_fails_in_flight_no_replay`, `ccp_port_down_aborts_daq_collect_teardown_after_recovery`, `ccp_switch_off_daq_teardown_after_on`, `ccp_cause_once_per_transition`, `ccp_switch_off_cause_once_per_transition`; S: `ccp_s3_port_down_during_stop_resends_stop` |
| CCP-HLT-5 | R: `ccp_resumes_after_recovery`, `ccp_switch_off_refuses_and_fails_in_flight_no_replay`, `ccp_port_down_aborts_daq_collect_teardown_after_recovery`, `ccp_switch_off_daq_teardown_after_on`, `ccp_cause_once_per_transition`, `ccp_healthy_no_health_lines`; S: `ccp_s3_health_recovery_preserves_next_unused_counter` |
| CCP-HLT-6 | R: `ccp_runtime_read_initial_refusal_releases_state`, `ccp_runtime_read_continuation_refusal_completes_once_and_reenters`, `ccp_runtime_write_refusal_completes_once_and_recovers`, `ccp_sequence_refusal_code_survives_health_flip_after_send_check`; S: `ccp_s3_sequence_refusal_reports_reason_synchronously`, `ccp_s3_daq_refusals_warn_without_sequence_errors`, `ccp_s3_busy_read_memory_refusal_warns_with_reason`, `ccp_s3_write_memory_early_refusals_warn_with_reason` |
| CCP-HLT-7 | S: `ccp_s3_listen_only_switch_off_reaches_inject` |
| CCP-V-1 | L: `test_platform_rejected` |
| CCP-V-2 | V: `test_defaults_are_observe_first_and_little_endian`, `test_required_keys_rejected`, `test_extended_or_bad_ids_rejected`, `test_invalid_byte_order_rejected`, `test_b2_response_timeout_rejects_signed_deadline_overflow`, `test_b2_response_timeout_supported_maximum`; E: `test_hub_validation_edges` |
| CCP-V-3 | V: `test_defaults_are_observe_first_and_little_endian`, `test_codegen_emits_observe_and_configured_write_defines`; E: `test_generated_write_define_requires_opt_in` |
| CCP-V-4 | E: `test_two_hubs_on_one_port_rejected_with_reason` |
| CCP-V-5 | V: `test_tx_action_on_listen_only_port_rejected`, `test_set_enabled_on_listen_only_port_accepted`, `test_passive_hub_on_listen_only_port_accepted`, `test_tx_action_on_transmitting_port_accepted`, `test_tx_action_for_other_hub_on_listen_only_port_accepted`, `test_new_registered_ccp_action_defaults_to_tx_check` |
| CCP-V-6 | V: `test_daq_receive_ids_accepted`, `test_daq_receive_ids_reject_invalid_or_unbounded_lists`; E: `test_hub_validation_edges` |
| CCP-V-7 | V: `test_daq_anchor_accepted`, `test_daq_anchor_rejections`; E: `test_anchor_expect_seven_accepted_eight_rejected` |
| CCP-V-8 | V: `test_actions_are_registered`, `test_b2_payload_length_rejected`, `test_b2_payload_length_boundaries_and_lambda_accepted`, `test_daq_read_action_accepted`, `test_daq_read_action_rejections`, `test_b2_collect_timeout_rejects_signed_deadline_overflow`, `test_b2_collect_timeout_supported_boundaries`; E: `test_action_numeric_boundaries`, `test_daq_action_defaults_and_layout_edges` |
| CCP-V-9 | V: `test_select_cal_page_action_validates_regardless_of_write_permission`, `test_tx_action_on_transmitting_port_accepted`; C |
| CCP-V-10 | E: `test_empty_static_write_memory_rejected` |
| CCP-STAT-1 | S: `ccp_s3_response_automation_executes_in_production_observe_drain`, `ccp_s3_plain_timeout_warns_once_without_retry`, `ccp_s3_sequence_refusal_reports_reason_synchronously`, `ccp_s3_event_message_on_all_subscribed_ids_fires_on_error`, `ccp_daq_timeout_broadcast_after_teardown` |
| CCP-STAT-2 | R: `ccp_port_down_refused_followups_are_silent`; S: `ccp_s3_connect_callback_order`, `ccp_s3_read_during_write_is_refused`, `ccp_s3_reentrant_write_is_refused_first_callback_kept` |
| CCP-STAT-3 | R: `ccp_b2_negative_response_warns_without_callback_and_recovers`, `ccp_b2_negative_response_callback_observes_warning_once`, `ccp_port_down_fails_in_flight_once`, `ccp_runtime_teardown_stop_refusal_and_timeouts_report_failure`; S: `ccp_s3_plain_timeout_warns_once_without_retry`, `ccp_s3_daq_refusal_reasons_and_warning`, `ccp_s3_daq_refusals_warn_without_sequence_errors`, `ccp_s3_busy_read_memory_refusal_warns_with_reason`, `ccp_s3_write_memory_early_refusals_warn_with_reason`, `ccp_s3_argument_refusals_warn_with_reason`, `ccp_s3_short_daq_size_reply_fails_step`, `ccp_daq_action_rejects_wide_arguments`, `ccp_s3_event_message_on_all_subscribed_ids_fires_on_error` |
| CCP-STAT-4 | S: `ccp_static_actions_and_unobserved_frames_avoid_payload_allocations`, `ccp_daq_action_allocates_only_result_storage`; C |

## 9. Known limits

| No. | Limit |
|---|---|
| D11 | TX safety: `ccp.start_daq` needs no `allow_write` and the stream runs until `ccp.stop_daq` or the teardown of a DAQ read (CCP-TX-16). |
| D12 | TX safety: a teardown stop that times out is not resent, although an accepted frame may never have reached the bus. The read reports the failure and logs that the ECU may still stream; `ccp.stop_daq` is the manual remedy (CCP-TX-14). |
| D13 | A teardown waits while another CRO holds the slot, for a memory sequence until that sequence ends; the ECU streams that long (CCP-TX-14). |
| D14 | The teardown is not limited to the read's own list: it stops every DAQ list and clears every session status bit (CCP-TX-14). |
| D15 | Station addresses follow `byte_order` (CCP-TX-7), while [scapy](https://github.com/secdev/scapy/blob/master/scapy/contrib/automotive/ccp.py) encodes them always little-endian. With `byte_order: big` an ECU can see a swapped station. Unverified against the standard. |
| D16 | Automations run inside the gateway's drain ([#124](https://github.com/kipp-ing/ESPCars/issues/124)). |

D1–D10 in tests and issues refer to closed divergences.

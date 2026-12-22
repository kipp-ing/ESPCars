# ccp — CCP measurement and calibration

Supported platform: **ESP32 with ESP-IDF only**. Arduino and non-ESP32
targets are rejected during config validation. Requires a can_gateway port; its TWAI variant limits apply,
including the default rejection of the ESP32-C5 (V27).

`allow_write` defaults to `false`. Every other command still transmits: connect and
disconnect, version, memory and status reads, and DAQ start and stop. Guarded
write commands, including `SELECT_CAL_PAGE` (`0x11`) and `SET_S_STATUS` (`0x0C`), are refused at runtime
with a warning and no command is sent. `ccp.select_cal_page` still validates
and compiles when writes are disabled. Selecting a calibration page writes no
memory, but switches the calibration data page the ECU runs on, with ECU-defined
effects, so it requires `allow_write: true`.

`SET_S_STATUS` can request STORE (bit 6, `0x40`), which saves calibration data
to non-volatile memory during shutdown, or RESUME (bit 2, `0x04`), which saves
DAQ setup during shutdown and restarts DAQ after power-up. These are write-class
effects, so the command requires `allow_write: true`, including through `ccp.raw`.
See the [NI session status reference](https://www.ni.com/docs/en-US/bundle/ecu-measurement-calibration-toolkit-labview-api-ref/page/mc-ccp-set-session-status-vi.html).

DAQ reads (`ccp.daq_read`) need `allow_write: true` because they configure DAQ
with `WRITE_DAQ`. `CcpHub::daq_read()` checks
that permission before `CcpHub::continue_daq_write_` sends `SET_S_STATUS(0x82)`
and then `START_STOP`, so gating `SET_S_STATUS` does not change measurement.
`ACTION_SERVICE`, `DIAG_SERVICE`, `UNLOCK`, `GET_SEED` and `TEST` also require
`allow_write: true`, including through `ccp.raw` and C++ methods. `START_STOP`,
`START_STOP_ALL` and `GET_DAQ_SIZE` are not gated, so that a DAQ can always be stopped.
`ccp.start_daq` therefore makes the ECU stream its already configured DAQ lists even with
`allow_write: false`, and the stream runs until `ccp.stop_daq` or the cleanup of a DAQ read.

Response IDs and static `ccp.daq_read` DTO IDs register before the gateway freezes
its receive filters. Only the response ID can complete a command; a DAQ read
collects samples only on its requested DTO ID, and only those whose PID equals the
first PID that the ECU's `GET_DAQ_SIZE` reply reports for the list. A positive reply
too short to carry that PID, or one reporting a PID above `0xFD` (`0xFE` is the
Event Message), ends the read at `GET_DAQ_SIZE`.
For a templated `dto_id`, predeclare its possible 11-bit values in the hub's
`daq_ids` list (at most 2048 entries). An undeclared runtime ID is refused with a
warning before any command is sent. Duplicate receive IDs register only once.

A refused memory-sequence send releases the sequence immediately and reports
`on_error` with local code `0xFD` (`CCP_SEND_REFUSED`); read and write callbacks
receive `false`. If the port or the transmit switch is down, the first step reports `0xFC`
from the next loop pass instead, and a later step fires no `on_error`.
A refusal before the first step (busy, empty data, a length
outside 1–65535, or the `allow_write` gate) fires no `on_error` and skips the
write callback; it logs the reason and sets the component warning. Every `ccp.daq_read`
refusal also logs its reason and sets the warning; only a port-down refusal reports
`on_error` (`0xFC`, from the next loop pass).

The C++ read callback takes `(bool ok, std::vector<uint8_t> data)`. It runs
once, even on immediate refusal, with empty data on failure. A short positive
UPLOAD still reaches `on_response`, then sets the warning and fires
`on_error(UPLOAD, 0xFB)`. If the read buffer needs to grow and the largest
block available to `malloc` is too small, the hub warns and reports
`on_error(SET_MTA, 0xFD)` without sending anything.
Refusals call the failure callback synchronously. Defer retries to a later loop pass to avoid recursion.

DAQ cleanup sends `START_STOP_ALL(0)` then `SET_S_STATUS(0)`. A submission refused
because the command slot is busy, the hub is disabled, the port or transmit switch
is down, or the port has no room for the frame is retained, logged once as deferred,
and retried from `loop()` once they
allow it. The DAQ request stays active and its result callback waits for cleanup; no
second DAQ read can replace it. The deferral alone does not fail the read: a deferred
step that is sent later and acknowledged leaves `ok` true. A timeout or negative reply
to a sent step makes the result unsuccessful (`ok` false), logs that the ECU may still
stream and keeps the first failed step; that step is not retried. A stop that was in
flight when the port went down is sent again after recovery, because it may never have
left the queue; a status step in flight at that moment fails and is not sent again.
Turning `allow_write` off during a read refuses the status step: the
read then completes with that failure. Other refused commands and memory follow-ups
are not replayed.

A new `read_memory` or `write_memory` is refused while either memory sequence is
active, including from `on_response` or `on_connected`. The refusal logs its reason,
sets the warning and preserves the original sequence and callback; the rejected
request fires no `on_error`. A rejected read still calls its own callback with `false`.

`ccp.download` accepts 1–5 bytes, `ccp.raw` 1–8 bytes and `ccp.write_memory` at
least one byte. Static payloads are validated during configuration; runtime payloads
(including lambdas) are checked at their full length before conversion or
transmission. Templated `size` and `length` values are range-checked before they
are narrowed, so a lambda returning 261 for `ccp.upload` is refused rather than
sent as `UPLOAD 5`. The `unlock`, `diag_service` and `action_service` methods
count a payload's full length, so a 262-byte vector is refused rather than sent
as 6 bytes. Nothing is sent on any of these refusals, and each logs its reason.
The templated DAQ `list` and `event` values must be 0–255, `prescaler` 0–65535,
and `samples` 1–65535. Their lambdas retain 32-bit values until the range check;
zero samples and values outside these ranges log the argument and range, set the
warning and send nothing, without firing `on_error`.
An out-of-range size or length, an empty runtime `write_memory` payload, or a
service or `unlock` payload over 6 bytes also sets the component warning. A
refused `ccp.download` or `ccp.raw` payload only logs; it leaves the warning
unchanged.

`connect_and()` reports success without sending only while the hub is connected. A
negative `CONNECT` reply, a port that goes down, or a command (including `CONNECT`)
that times out ends the
connected state, so the next `connect_and()` sends `CONNECT` again. A refused
`connect_and()` leaves the in-flight caller's callback intact.

`collect_timeout` is 1–2147483647 ms; `response_timeout` is at most 2147483647 ms.
These limits keep signed deadline comparisons valid across clock wrap. An invalid
runtime collection timeout is refused before DAQ configuration sends anything.

Event Messages (PID `0xFE`) on any subscribed receive ID fire
`on_error(command=0xFE, return_code=data[0])`, carrying the ECU error code from the
first byte after the PID. They log a warning, set the component warning, do not
complete a pending CRO and never reach `on_daq` or count as samples. An event
without an error-code byte is ignored. DAQ PIDs are `0x00`–`0xFD`; the PID comes
from the ECU, and there is no YAML PID setting to validate.

Negative command replies log the command and return code and set a component
warning even without `on_error`. The next positive response clears the command
warning, and also a warning set by a refused request. A failed DAQ cleanup still
leaves a warning when the collection finishes, even if its final cleanup command
succeeds.

Worked configurations are in `tests/components/ccp/common*.yaml`. Validate
or compile them with `script/test_build_components.py` and the corresponding
`test[-variant].<target>-idf.yaml` path.

# isotp — ISO-TP transport

Supported platform: **ESP32 with ESP-IDF only**. Arduino and non-ESP32
targets are rejected during config validation. Requires a can_gateway port; its TWAI variant limits apply.

With guaranteed `psram:` (`ignore_not_found: false`, with PSRAM enabled), each
ISO-TP instance allocates its transport buffers in PSRAM at setup. TX and RX
each use `max_message_size` bytes, and a configured `on_message` adds a third
buffer of the same size. The `Transport buffers` line in `dump_config` reports
placement and size, or reports an allocation failure if the instance could
not start. Such an instance refuses every send and counts `sends_refused`; the
first refusal also logs a warning.

Extended addressing requires both `target_address` (the peer's destination byte
on outgoing frames) and `source_address` (our local destination byte on received
frames). Existing extended configurations must add `source_address`; omission
is a validation error. Every SF, FF, CF and FC with another destination byte is
ignored before it can deliver data, change state or trigger flow control.

An incoming message larger than `max_message_size` sends the existing overflow
flow control and reports `OVERFLOW_LOCAL` once through `on_error`, registered
consumers and `transfers_failed`, even if the CAN port refuses the flow control.
The next valid transfer starts with a cleared receive error.

ISO-TP normally delivers YAML `on_message` and `on_error` from its own loop.
A configured `on_message` uses one extra buffer of `max_message_size` bytes.
Errors raised in the CAN gateway drain use a four-entry queue. Both hooks
share one event order per ISO-TP instance. When either storage limit is reached,
ISO-TP delivers events inline in that order until there is room for the new event.

Add `deliveries_inline` and `errors_inline` under `sensor: platform: isotp`
with the instance's `isotp_id` to monitor inline fallback. These totals count
message and error callbacks dispatched inline because delivery storage filled.
An increasing total means the gateway drain had to run that hook before the
ISO-TP loop could take over. Each hook logs its first fallback at DEBUG.

In an `on_message` automation, `x.data` is valid only until the automation
returns for the first time. Finish using `x` before any `delay:`, `wait_until:`
or other deferred action. To keep data for later, copy bytes to a global or pass
an owning value derived from `x` as a script parameter. `script.execute` evaluates
its parameters immediately, so the script can use those values after it yields.
Config validation warns about deferred actions, including in nested branches.

`isotp.send` accepts 1–4095 bytes, further bounded by the instance's
`max_message_size`. Static lists and UTF-8 strings are checked during configuration;
lambda payloads are checked at their full length at runtime before any transmission.

**Migration (breaking change).** A quoted string is always sent as its UTF-8 bytes. Earlier versions
sent a quoted number as one byte: `data: "0x22"` or `data: "22"` put `22` or `16` (hex) on the bus, and
now puts `30 78 32 32` or `32 32`. To keep the single byte, write a list or drop the quotes:
`data: [0x22]` or `data: 0x22`. This also applies to a quoted value that reaches `data` through a
substitution.

The C++ consumer's `on_sent()` and `messages_sent` are updated in the same loop
pass that accepts the final frame, including frame 8 of the pass. Acceptance by
`inject` does not mean the frame has been acknowledged on the wire. A send queued
from `on_sent()` starts transmitting on the next pass.

A C++ consumer can call `tx_started()` from the main loop to check whether the
port has accepted the first frame of the latest queued send. The query stays
false while the first frame is held by backpressure.

A port-down or transmit-switch-off edge clears the outgoing transfer, including
any DONE or FAILED outcome still awaiting delivery, and reports `PORT_DOWN` once
for that transfer. Recovery delivers no stale success or original failure and
allows a fresh send before the first recovered loop pass. A refused outgoing
frame's stall timer is cleared on abort and on a new send, so a recovery error
callback can send an SF or FF without inheriting that timer.

A refused flow-control frame is retried only while it belongs to the current
transfer. Completion, failure, timeout or a replacement SF/FF cancels it; receive
timeout is checked before retrying. Refused overflow notifications retain their
existing retry behavior but expire after `n_cr_timeout`, without another error event.

A Single Frame or a new First Frame that arrives during a reassembly ends it: the
Single Frame is delivered, a valid First Frame restarts reassembly, and the
interrupted reception fires `on_error(RX_SUPERSEDED)` (logged at DEBUG) and adds one to
`transfers_failed`. An oversized replacement First Frame also reports `OVERFLOW_LOCAL`,
so the two failed receptions count separately. UDS keeps waiting for a matching response
on `RX_SUPERSEDED`. An `on_error` handler that transmits, such as a retry via `isotp.send`,
should skip `RX_SUPERSEDED`: it names a lost reception, not a failed send.

On a transmit-capable port with the can_gateway transmit switch on, every First
Frame on `rx_id` is answered with flow control, and so is every `block_size`-th
Consecutive Frame after it, also when the transfer answers another tester's request
on the same identifiers. That response is also delivered to this instance as if it
were its own. The clear-to-send can drive the ECU's transfer with this instance's
`block_size` and `st_min`; an overflow answer can make the ECU, as sender, abort the
other tester's transfer
([ISO-TP flow control](https://uds.readthedocs.io/en/latest/pages/knowledge_base/can.html)).
Two testers on one identifier pair therefore conflict: give each its own pair, or
observe the other tester from a `listen_only` port, which sends no flow control.

Remote (RTR) frames on `rx_id` are ignored before decoding, whatever their DLC,
as can_gateway's decode entities do: an RTR never starts or feeds a reassembly,
releases a waiting sender or triggers flow control, and is not counted.

As sender, the instance spaces consecutive frames by at least the STmin the peer's
flow control requests. ISO 15765-2 measures STmin from the end of one frame to the
start of the next, and isotp learns no transmit-complete time, so it estimates the
end: the moment `inject` accepted the previous frame plus that frame's worst-case
time on the wire, with bit stuffing, at the port's `bit_rate` (132 bit times for a
full frame with an 11-bit ID, 157 with a 29-bit ID: 1056 µs at 125 kbit/s, 264 µs
at 500 kbit/s). It times this in microseconds, so the 100–900 µs encodings are
honored exactly rather than rounded to a millisecond tick. The first consecutive
frame after each flow control is not delayed. STmin 0 holds nothing, and at most
8 frames leave per loop pass. One case remains: if the previous frame waits in the
gateway's transmit queue behind other traffic, or for the bus, it ends later than
estimated, and the next frame can follow it by less than STmin, short by that wait.

`block_size` is a burst every instance on a port can receive in the same loop
pass, so the port's `observe_queue_depth` must be at least the sum of `block_size`
over all `isotp` instances on that port, plus 4. The depth tops out at 128; past
that, lower `block_size` or split the instances across ports. `n_bs_timeout`, `n_cr_timeout`
and `tx_stall_timeout` must each be at least `1ms`; 0 ms would expire in the pass
that arms the timer. Timers are checked once per loop pass, so with a real ECU a
`1ms` timeout expires on the next pass; set timeouts well above the loop period
plus the ECU's response time.

PCI-only consecutive frames are ignored and counted in `frames_ignored`; they do
not consume sequence numbers, grant another block or restart N_Cr. This follows
[ISO 15765-2:2016](https://studylib.net/doc/27665798/iso-15765-2-2016), §10.4.3
(ignore undersized protocol data units) and §9.6.4.1–2 (CF length, with a shortened
last CF carrying the remaining data). The original N_Cr deadline remains active.
This is a receive validation change; accepted frames retain their wire format.

Worked configurations are in `tests/components/isotp/common*.yaml`. Validate
or compile them with `script/test_build_components.py` and the corresponding
`test[-variant].<target>-idf.yaml` path. Schema reference expansion is P7.

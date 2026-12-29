# `can_gateway` — specification v1

## 1. Scope and form

This spec is the contract of `components/can_gateway/`: receive, ISR and transmit (§3), health and TX
gating (§4), configuration (§5), entities, decode, triggers, statistics and log tap (§6). isotp, uds, ccp and
sd_logger appear only where they consume it (CG-HLT-9, CG-V45). Usage, YAML and the safety model are in the
[user guide](can_gateway-user-guide.md).

A change to required behavior needs Jan's approval before the code changes; the same PR updates the
requirement and its §7 row.

Each requirement has an ID that never changes meaning, a *shall* rule and a *Source* (file and symbol).
*Acceptance* is the observable criterion where the rule does not already state it. *Rationale* says why a rule
must not be simplified away; *TX* marks what a config rule means for transmission. File names in *Source* are
relative to `components/can_gateway/`, with these short forms:

| Short | File |
|---|---|
| `cpp` | `can_gateway.cpp` |
| `h` | `can_gateway.h` |
| `core` | `gateway_core.h` |
| `py` | `__init__.py` |

## 2. Terms and contexts

| Term | Meaning |
|---|---|
| port | one `GatewayPort` = one on-chip TWAI controller (TWAI0, TWAI1) |
| route | `from` → `to` with a rule table; at most one outbound route per port |
| forwarding | the RX ISR of the route's source sends the received frame on the destination port (TX matrix row (c)) |
| inject | `GatewayPort::inject()`, the loop-side TX entry point (rows (d)–(l); cyclic sends, row (e), enter its body `inject_task_()`, CG-TX-1) |
| admission | a frame handed to `twai_node_transmit` and accepted; from then on the driver owns it until `on_tx_done` |
| shed | a frame rejected by an early forwarding gate: switch off, destination bus-off, or no route TX slot |
| switch | `CanGateway::enabled_`, written by `switch: platform: can_gateway` or `set_enabled()` |
| TX slot | a static `TxSlot` (driver frame + payload) held from admission to completion; route pool (forwarding) or port pool (inject) |
| outstanding | the per-port `OutstandingTracker` that mirrors the frames the driver holds (mounted + queued) |
| HAL v1 / v2 | ESP-IDF 5.5.6 and 6.1.1 TWAI HALs: v1 (C6, classic ESP32) mounts one frame; v2 (`CAN_GATEWAY_TWAI_FD`, C5) mounts a batch |

Contexts (ISR, loop, any-task, pre-setup) and their priorities are defined in
[ARCHITECTURE.md §Execution contexts](ARCHITECTURE.md#execution-contexts). Path names (a)–(n)
are the rows of [ARCHITECTURE.md §TX gate matrix](ARCHITECTURE.md#tx-gate-matrix), which lists every path
that can transmit with its gates and default.

## 3. Receive, ISR and transmit

### 3.1 ISR (CG-ISR)

**CG-ISR-1** The four TWAI event callbacks and their component callees on the ISR path shall be IRAM-resident,
and codegen shall set `CONFIG_TWAI_ISR_CACHE_SAFE=y`, `CONFIG_TWAI_IO_FUNC_IN_IRAM=y`,
`CONFIG_FREERTOS_PLACE_FUNCTIONS_INTO_FLASH=n` and `CONFIG_FREERTOS_IN_IRAM=y`, so that forwarding keeps running
while the flash cache is off. ISR paths shall use no `std::atomic<bool>`. `script/isr_flash_calls.py` rejects
any ISR callback in flash and any direct call from an ISR path into flash (such as an out-of-line
`std::atomic<bool>::load`) on the bench images. The guarantee holds at the `SIZE` (-Os, default) and `PERF`
(-O2) optimisation levels. At `compiler_optimization: NONE` (-O0) libstdc++'s out-of-line `std::atomic` helpers
and ESPHome core's own `wake_loop_isrsafe()` run from flash, so an -O0 build is a debug build outside this
requirement.
*Acceptance:* codegen requests all four options. The generated sdkconfig uses the FreeRTOS option supported by
its IDF version. Each component ISR body uses `IRAM_ATTR` or `CAN_GATEWAY_CORE_INLINE`. A route forwards during
an OTA write without a cache panic.
*Rationale:* a cache-off panic in the forwarding ISR resets the gateway mid-route.
*Source:* `cpp` `on_rx_done_cb`, `on_tx_done_cb`, `on_state_change_cb`, `on_error_cb`; `py` `to_code`;
`script/isr_flash_calls.py`

**CG-ISR-2** The component's own ISR code shall not log, allocate, block or take a lock, and shall gate TX
submission before the known bus-off and queue-full driver log paths (CG-ISR-7). The state-change and error
callbacks shall return `false`. The RX and TX-done callbacks shall return `true` only when their main-loop wake
(CG-RX-9, CG-TX-18) unblocked a higher-priority task.
*Acceptance:* no `ESP_LOG*`, `new`, `portENTER_CRITICAL` or blocking call in an ISR body; the shims return the
values above.
*Source:* `cpp` `on_rx_done_cb`, `on_tx_done_cb`, `on_state_change_cb`, `on_error_cb`, `wake_loop_from_isr_`;
`h` `take_rx_isr_yield`, `take_tx_isr_yield`

**CG-ISR-3** The state-change ISR shall only store the new controller state in the atomic `state_` and, on HAL v1,
mark an entry into bus-off (CG-TX-16), and on the classic ESP32 start a lost bus-off again (CG-HLT-12); every reaction (log, trigger, sensor, reclaim, recovery) shall run in loop
context.
*Acceptance:* the handler body holds these relaxed stores and nothing else. The loop compares the latest stored
state with the one it saw on the previous pass, so it can miss intermediate states between passes.
*Source:* `cpp` `handle_state_change_isr`, `loop_`

**CG-ISR-4** The RX ISR of a port without an outbound route shall retrieve the frame into the port's staging
frame and run the RX taps if any tap on the port has a consumer (`rx_taps_active_()`: statistics compiled in,
snapshot ring, observation ring, log tap ring, or ISR hook), and otherwise leave the frame to the driver. The
decision is taken per frame.
*Source:* `cpp` `handle_rx_isr`, `receive_into_staging_`; `h` `rx_taps_active_`

**CG-ISR-5** The RX taps shall run in this order: ISR hook (timestamp taken right before the call), bus-load
bits and per-ID timing, snapshot ring, observation ring, log tap ring. They shall run for every retrieved frame
(forwarded, filtered or shed) and before `process_frame`, so every tap sees the wire frame before patching.
*Acceptance:* the hook is called first; a patched forwarded frame appears unpatched in the observation and tap
records; frames rejected by the three early gates (switch off, destination bus-off, no route TX slot) carry
`TAP_FLAG_SHED`, which means "dropped before forwarding was attempted"; filtered, late `tx_full` and route-less
records carry no SHED.
*Source:* `h` `run_rx_taps_`; `cpp` `handle_rx_isr`, `tap_shed_frame_`

**CG-ISR-6** On a port with an outbound route the RX ISR shall evaluate, in this order and before retrieving the
frame: switch on, destination not bus-off, a free route TX slot. The first failing gate shall count exactly one
of `disabled`, `bus_off`, `tx_full` on the route, and the frame shall then still be retrieved and tapped if a
tap is active (shed path).
*Source:* `cpp` `handle_rx_isr`, `tap_shed_frame_`

**CG-ISR-7** After a frame is retrieved into a route slot, the RX ISR shall run the rule table; on
`DROP_FILTERED` release the slot and count `filtered`; on `FORWARD` clamp a data frame's DLC to 8 (an RTR keeps
its raw DLC), set `buffer_len` to agree, clear `trigger_time`, and admit the frame only while the destination's
driver-owned plus held frames are below `tx_queue_depth`. A frame accepted into either queue shall count as
`forwarded`; a frame refused at admission shall release its slot and count `tx_full`. A failed forward-path
retrieve counts nothing. Every driver refusal counts as `tx_full`, whatever its cause (full queue, node not
ready).
*Acceptance:* `forwarded + filtered + tx_full + bus_off + disabled` equals RX events on the source port minus
failed forward-path retrieves; with the destination at its shared TX depth, the driver is not called.
*Rationale:* a driver call that would be rejected logs from ISR context: a busy-wait UART write, fatal in a
cache-off window.
*Source:* `cpp` `handle_rx_isr`; `h` `tx_pending_`, `submit_or_hold_`

**CG-ISR-8** The TX-done ISR shall count `tx_fail` on a failed completion; push a TX tap record (only on
success, only with `log_tap_tx`, before the slot is released); capture the TX observation if eligible (CG-TX-17); complete the
frame in the tracker; and release
the slot only when the tracker's size changed, otherwise count `untracked_completions` and
`double_release_refusals` and release nothing.
*Acceptance:* an untracked completion leaves every pool bit as it was and increments both counters; a forwarded
completion frees only its own route slot.
*Source:* `cpp` `handle_tx_done_isr`; `h` `release_slot_`

**CG-ISR-9** Every ring fed from a TWAI ISR shall have exactly one producer, never block that producer, and
count its losses. The RX observation and RX log tap rings (RX ISR) and the TX observation and TX log tap rings
(TX-done ISR) keep producer order and drop the newest record when full (`observe_overflow`,
`observe_tx_overflow()`, `log_tap_dropped`). The snapshot ring
overwrites the oldest slot and counts skipped snapshots when the consumer reads the latest one. The single
consumer of a FIFO ring takes a record with `pop()`, or with `peek()` and a later `commit()`: `peek()` copies
the oldest record and leaves it queued, `commit()` frees its slot and is valid only after a successful `peek()`.
Until the commit the slot counts as occupied for the producer.
*Acceptance:* a full observation or log tap ring keeps its queued records and counts one drop. Repeated `peek()`
calls return the same record until `commit()`. A snapshot read returns the latest record and counts the skipped
ones. Real-thread SPSC tests show no torn record.
*Source:* `core` `SnapshotRing`, `ObserveRing`; `cpp` `observe_frame_`, `handle_tx_done_isr`; `h` `run_rx_taps_`

**CG-ISR-10** The optional ISR hook (`USE_CAN_GATEWAY_ISR_HOOK`, emitted only by an external consumer) shall be
registered before the port starts, receive every retrieved frame including route-rejected ones (it disables the
hardware filter offload), and be IRAM-resident, bounded and log-free. Calling `inject` from it shall be refused
and counted without logging. For an RTR frame the hook's `data` is undefined (the driver copies no bytes into
the receive buffer); a hook reads `dlc` only.
*Acceptance:* with a hook set, `try_hw_filter_offload_` programs no filter and the hook sees an ID the route's
single rule would reject; `__init__.py` never emits the define.
*Source:* `h` `set_isr_frame_hook`, `run_rx_taps_`; `cpp` `try_hw_filter_offload_`, `inject`

**CG-ISR-11** All TWAI ISRs of both ports shall run on the core of the task that ran `CanGateway::setup()` at
the one YAML `interrupt_priority`, so they never preempt each other; loop-side mutations of TX state shared with
them (tracker, orphan reclaim) shall run under `portENTER_CRITICAL(&mux_)`.
*Acceptance:* inject and the bus-off reclaim enter `mux_` before touching `outstanding_`; both ports' interrupts
are allocated from `setup()` with one priority.
*Source:* `cpp` `start_`, `inject_task_`, `loop_`; `h` `mux_`; `core` `OutstandingTracker`

**CG-ISR-12** On single-core TWAI-capable ESP32 variants with ESP-IDF 5.5 and 6.1, can_gateway shall suppress the
driver's deferred BIT0 set for its own node's TX-idle event group (TX drain or empty bus-off recovery). Capture
shall be scoped to the node creation task; a capture that cannot start shall fail the port start. After
successful node creation, ownership is published only if exactly one non-null group was captured. Otherwise the
port logs one warning with the capture count and IDF version and starts with stock IDF notifications. The IRAM
wrapper shall return `pdPASS` for an exact match, preserve the caller's yield flag, and pass all other pends
through to FreeRTOS. The configuration dump shall show the suppression status per port, with the skipped count
when on or the capture count when off; periodic statistics show the skipped count as `idle_skip`. Other variants
and IDF versions shall omit the wrapper, its linker flags and its diagnostics. Enabling the wrapper shall
require single-core FreeRTOS at compile time: on the dual-core ESP32 it lengthened the receive-to-echo path
(#243). Gateway nodes shall have no TX-idle waiter. Any future teardown shall clear the group from the ownership
table before deletion.
*Acceptance:* host tests cover exact matches, capture by task identity, and pass-through after ambiguous
capture. A port with an ambiguous capture continues startup, logs the count and IDF version once, and shows
`TX-idle suppression: off (captured N groups)` in its configuration dump. Codegen tests cover IDF versions and
single-core and dual-core variants. The bench ELF check covers the wrapper's IRAM call graph.
*Source:* `idle_notify.cpp` `idle_notify_begin`, `idle_notify_end`; `idle_notify_state.h`; `cpp` `start_`,
`log_statistics_`; `py` `idle_notify_build_flags`, `IDLE_NOTIFY_VARIANTS`

### 3.2 Receive and observation (CG-RX)

**CG-RX-1** `subscribe`, `subscribe_all` and `subscribe_consumer` shall be accepted only before the port's
`start_()`; a later call shall be refused with one `ESP_LOGE` naming the port and the CAN ID (or "all") and
shall change no state, not even the observed flags.
*Source:* `cpp` `subscribe`, `subscribe_all`, `start_`; `h` `subscribe_consumer`

**CG-RX-2** A port with no subscriber shall build no observation set and no ring; a port with one shall build
both once in `start_()` before the node is enabled and mark its outbound route observed, which keeps the
hardware filter offload off.
*Source:* `cpp` `build_observation_`, `start_`, `try_hw_filter_offload_`

**CG-RX-3** The RX ISR shall push a frame to the observation ring only if its `(can_id, extended)` key is in the
subscribed set or the port has a `subscribe_all` subscriber. Without `subscribe_all`, setup shall warn on each
failed insertion into the full set and the surplus keys shall never be observed (CG-DEC-2).
*Acceptance:* an 11-bit and a 29-bit frame with the same numeric ID are distinguished; an unsubscribed ID adds
no record.
*Source:* `cpp` `build_observation_`, `observe_frame_`; `core` `SubscribedSet`

**CG-RX-4** The observation record shall carry the wire frame before filtering and patching, with payload bytes
at or beyond DLC set to zero. An RTR frame keeps its DLC (clamped to 8, as every record's is), and all eight of
its payload bytes shall be zero, because its receive buffer holds an earlier frame's bytes.
*Acceptance:* a record round-trips ID, flags, DLC and payload; bytes past DLC read 0. An RTR frame with DLC 8
over a non-zero buffer yields DLC 8 and eight zero bytes.
*Source:* `cpp` `observe_frame_`; `core` `FrameRecord`

**CG-RX-5** The loop shall drain at most `max_frames_per_loop` records per port per pass, in arrival order, and
dispatch each to every matching subscriber in registration order with a `FrameView` that is valid only during
the callback. The bound is in frames, not time (#79).
*Acceptance:* with more records queued than the bound, one pass delivers exactly the bound and the rest arrive
on the next pass, in order.
*Source:* `cpp` `drain_observations_`, `loop_`; `core` `FrameView`, `dispatch_record`

**CG-RX-6** A full observation ring shall shed the newest record and count `observe_overflow`; the ISR never
waits for the loop. Each observing port's ring holds `CAN_GATEWAY_OBSERVE_QUEUE_DEPTH` records (CG-V47). It
bridges a loop pause of at most depth ÷ rate of subscribed frames on that port.
*Source:* `cpp` `observe_frame_`, `build_observation_`; `py` `to_code`

**CG-RX-7** Reception shall not depend on TX: a shed forward (switch off, destination bus-off, no slot) or a
later TX refusal shall leave observation, snapshot, statistics, the log tap and the ISR hook unaffected on the
source port.
*Acceptance:* with the switch off, the source port's `observed` and bus-load counters keep moving while its
route's `disabled` counter climbs.
*Source:* `cpp` `handle_rx_isr`, `tap_shed_frame_`

**CG-RX-8** The hardware mask filter shall be programmed only when no statistics are compiled in, no ISR hook
and no snapshot ring exist on the port, the route defaults to drop, has exactly one non-drop rule without an RTR
check, and the route is not observed or tapped.
*Source:* `cpp` `try_hw_filter_offload_`, `dump_config`

**CG-RX-9** The RX ISR shall request a main-loop wake after staging an observation, coalesced per port until the
next drain clears the pending flag, so the first frame staged after each drain wakes the loop again. If the
bounded drain leaves records queued, it shall request another pass unless a wake is already pending.
*Acceptance:* the first successful push requests a wake, subsequent pushes before the drain share it, and a
drain that reaches its bound with records queued re-arms the wake.
*Rationale:* waking again after each drain keeps the frame-to-callback latency low; it is the reason for the
high loop pass rate on a busy observed port, and is accepted.
*Source:* `cpp` `observe_frame_`, `wake_loop_from_isr_`, `drain_observations_`

**CG-RX-10** With `observe_timestamps: true`, `observe_frame_` shall stamp each RX observation in the ISR with
`esp_timer_get_time()` truncated to 32 bits (microseconds since boot, wrapping about every 71 minutes).
`FrameRecord` shall occupy 20 bytes and `FrameView` shall expose the stamp as `t_us`. If the RX log tap also
captures the frame, both records shall use one clock read. With the option off, `FrameRecord` shall occupy
16 bytes, `FrameView` shall omit `t_us`, and the observation path shall take no timestamp. The YAML `on_frame`
trigger signature stays the same in both builds.
*Acceptance:* with a matching subscriber and tap, one timer read produces identical stamps, including zero at
wrap. A tap-only match reads its own stamp, and an observation with no armed tap still gets stamped. Both
record sizes are asserted at compile time. Without the option, attempting to read `view.t_us` fails to compile.
*Source:* `cpp` `observe_frame_`; `h` `run_rx_taps_`; `core` `FrameRecord`, `FrameView`, `dispatch_record`

### 3.3 Transmit (CG-TX)

**CG-TX-1** Forwarding and injection shall share one admission path (`submit_or_hold_`), and immediate hand-offs
and priority-queue retries shall share one call site for `twai_node_transmit` (`submit_to_driver_`). The
send/inject actions, isotp, uds, ccp and lambdas shall enter through `inject`; cyclic sends enter through its
task-context body `inject_task_`, which applies every gate of CG-GATE-5 and CG-TX-6. Apart from these, only the
controller's ACK/error frames (row (a)) and the driver's retries and bus-off replay (row (n)) put bits on the
bus.
*Acceptance:* `grep twai_node_transmit components/` finds one call site; every registered action appears in the
TX gate matrix.
*Rationale:* one choke point is what makes the switch and the health gates complete.
*Source:* `h` `submit_to_driver_`, `submit_or_hold_`; `cpp` `inject`, `inject_task_`, `on_timer_`

**CG-TX-2** `CanGateway::setup()` shall start every port before it publishes any route or sets any port running,
and wire a route only when both of its ports run (a waiting port: CG-HLT-10);
on zero ports, a duplicate outbound route or any port start failure it shall disable the nodes already enabled,
wire no route, leave every port `NOT_RUNNING` and mark the component failed.
*Acceptance:* after a failed setup `route_out_ == nullptr` and `health() == NOT_RUNNING` on every port, nodes
already enabled are disabled, and inject refuses.
*Rationale:* a route must never forward to a destination whose node does not exist.
*Source:* `cpp` `setup`, `start_`

**CG-TX-3** Forwarding shall apply the route's rule table: first match wins, 11-bit and 29-bit spaces are
separate, a drop rule or a missed default-drop filters the frame, and an accept rule with `modify` patches in
place — ID and frame type, payload bytes only below DLC and only for data frames, then the E2E CRC fold —
without ever changing DLC.
*Acceptance:* the rule and patch host tests pass; a patched RTR frame keeps its payload; DLC is unchanged after
every patch.
*Source:* `core` `match_rule`, `apply_patch`, `process_frame`, `e2e_fix_crc`

**CG-TX-4** Runtime rewrite (`set_patch`, `set_signal`) shall stage into the inactive patch bank and publish
with one atomic commit, with all writers enforcing loop-task context (single writer, ISR's core) before staging
or committing, so a forwarded frame sees the whole old or the whole new patch; foreign-task calls shall be
refused with a WARN at most once per second per patch, and ISR calls shall be refused without logging. The
writers run from flash and are unsafe to call from an ISR while the cache is off. The `set_signal` action with
`enabled: false` or NaN shall restore pass-through. A value shall never touch bits outside the declared field.
*Acceptance:* before `commit()` the ISR reader sees the old patch; after it the new one; no torn mix; a real
foreign thread cannot stage bytes, IDs or signals, or publish a loop-staged patch.
*Source:* `h` `RulePatch`, `SetSignalAction`; `cpp` `writer_context_`; `core` `PatchBanks`

**CG-TX-5** `inject` shall build the frame with the ID masked to the 11- or 29-bit range, the payload clamped to
8 bytes, and an RTR frame sent with DLC 0 and no payload.
*Acceptance:* `inject(0x1FFF, false, …)` submits ID `0x7FF`; a 9-byte call submits DLC 8; an RTR call submits
DLC 0.
*Source:* `cpp` `inject_task_`

**CG-TX-6** `inject` shall, inside one `mux_` critical section, re-read bus-off and the switch, check the total
occupancy against `tx_queue_depth`, then admit the frame to the driver with timeout 0 and track it, or add it to
the priority queue (CG-TX-15). A refusal there shall release the slot and report, in this order,
`transmit switched off`, `bus off`, `tx queue full` (the occupancy check refused; no driver call) or
`driver refused: queue full or not ready` (the driver refused). An acceptance counts `injected` and returns
`true` from `inject()`. This reports admission only. A refusal is counted by CG-STAT-2.
*Acceptance:* a switch-off that lands between the early gate and the critical section is honored with no driver
call; a full queue returns `false` without a driver call and logs `tx queue full`; a driver refusal returns
`false` and logs `driver refused: queue full or not ready`.
*Rationale:* a driver call while bus-off or full logs with interrupts masked, which stalls both ports or aborts.
*Source:* `cpp` `inject_task_`; `h` `submit_or_hold_`

**CG-TX-7** Per port, the sum of forwarded and injected frames owned by the driver or held by the gateway shall
never exceed `tx_queue_depth`, on both HALs.
*Acceptance:* with one forwarded frame tracked and depth 3, two injects succeed and the third is refused.
*Source:* `h` `tx_pending_`; `cpp` `inject_task_`, `handle_rx_isr`

**CG-TX-8** Each route's TX slot pool and each port's inject pool shall have the size CG-V47 sets; an exhausted
pool shall refuse (inject: `no inject slot free`, forwarding: `tx_full`), never wait.
*Source:* `core` `SlotPool`; `cpp` `inject_task_`, `handle_rx_isr`

**CG-TX-9** A slot shall return to its pool only if it still belongs to the releasing port and its original pool
(route slot: `route->to_ == this`; inject slot: same port), and its pool bit is set; any other release shall be
refused and counted in `double_release_refusals`.
*Source:* `h` `owns_slot_`, `release_slot_`

**CG-TX-10** The driver shall retry driver-owned frames until ACKed or bus-off (`fail_retry_cnt = -1`). In FIFO
mode, frames queued in the driver at bus-off stay owned and replay after recovery. Switch-off leaves
driver-owned frames in place. Priority mode holds its waiting frames in the gateway and drops them at bus-off
(CG-TX-15).
*Acceptance:* the node config sets `fail_retry_cnt = -1`; after a bus-off and recovery the queued frames
complete with their original payload.
*Rationale:* a bus without an ACKing peer is outside the design envelope (#161). The number of admitted frames
is bounded (row (n)); the retry duration is not.
*Source:* `cpp` `start_`; `core` `OutstandingTracker`

**CG-TX-11** On HAL v1 the loop shall reclaim the frame mounted at bus-off once per entry into bus-off (CG-TX-16),
under `mux_`, only while the port is still bus-off, only if the driver has not completed that frame, and only if
the slot passes CG-TX-9, counting it `tx_fail`; later
completions shall reclaim older orphans in FIFO order. On HAL v2 there shall be no eager reclaim: each mounted
frame completes through `on_tx_done(false)` and only that frame leaves the tracker.
*Acceptance:* v1: one orphan freed per bus-off, the rest self-heal; with a completion for the mounted frame
(classic ESP32) nothing is reclaimed and every frame still queued in the driver keeps its slot and goes out once
with its own payload; v2: out-of-order batch completions leave other driver-owned slots in use.
*Rationale:* the C6 never completes the halted frame. The classic ESP32 completes it as failed in the bus-off
interrupt (`CONFIG_TWAI_ERRATA_FIX_TX_INTR_LOST` in 5.5.6, always on in 6.1.1), so the next tracked frame is one the driver still points to.
*Source:* `cpp` `loop_`, `reclaim_orphan_`, `handle_tx_done_isr`; `core` `OutstandingTracker`

**CG-TX-12** Each enabled cyclic sender shall arm one scheduler timeout after the gateway ports are running. Its
first tick is due one interval after startup or restart. The callback shall run on the ESPHome main-loop task,
with approximately 1 ms scheduler resolution on ESP32. Advance the phase by one interval per tick. When at least
one full interval late, resync to the current time without a catch-up burst. After a confirmed queue or inject
slot exhaustion refusal, retry at most once per millisecond until the next due tick. Other refusals consume the
period. Count each capacity refusal in `inject_refused`; admit at most one frame per period. Stopping cancels
the timeout. A failed gateway suppresses dispatch and re-arming.
*Acceptance:* at 4 ms and 10 ms, wake jitter below one interval preserves future deadlines. After a stall, the
next deadline is one interval after resync. A full queue can clear in time for one successful retry in the same
period. If it persists to the next tick, drop the previous period. With the transmit switch off or the port
down, make one attempt per due tick.
*Source:* `cpp` `arm_timer_`, `on_timer_`, `setup`; `h` `CyclicSend`

**CG-TX-13** `can_gateway.send` (and its alias `can_gateway.inject`) shall call `inject` once per action run and
discard its result; a task-context refusal is visible only in the log (CG-GATE-7), while ISR calls follow
CG-GATE-6.
*Acceptance:* a refused send does not stop the automation and fires no trigger.
*Source:* `h` `InjectAction`

**CG-TX-14** A `listen_only` port's controller shall start in listen-only mode (no ACK, no error frame, no TX),
and `inject` shall refuse it with `CANNOT_TRANSMIT`; `self_test` shall only set the controller's self-test flag
and generate no frame of its own.
*Acceptance:* the node config carries `enable_listen_only` / `enable_self_test` from YAML; inject on a
listen-only port never reaches the driver, switch on or off.
*Source:* `cpp` `start_`, `inject_task_`; `core` `inject_gate`

**CG-TX-15** The per-port `tx_order` option defaults to `fifo`. A `listen_only` port shall reject `priority`.
Only builds with a `priority` port shall include the priority scheduler. Priority shall admit forwarding and
injection against the combined depth limit, keep at most one frame in the driver, and submit the lowest CAN
arbitration rank next, preserving admission order at equal rank. The completion ISR and the loop may submit the
next held frame only with TX enabled, the port out of bus-off, and the tracker empty. A refused submission shall
keep the frame held for loop retry. The next loop pass that observes TX off shall release held slots, including
any late admissions, and count them as `tx_switch_drops`. When the loop observes bus-off it shall discard held
frames as `tx_fail` before recovery. The existing HAL-specific driver-owned completion and reclaim paths still
apply.
*Acceptance:* host tests cover standard, extended and remote arbitration, equal rank FIFO, mixed forward/inject
depth, switch-off and a late admission, retry after refusal, clean recovery and FIFO ports in priority builds,
on both HALs. Schema tests cover the default, invalid values, listen-only rejection and conditional codegen.
*Source:* `py` `_validate_port`, `PORT_SCHEMA`; `core` `tx_arbitration_rank`; `h` `submit_or_hold_`; `cpp`
`kick_held_`, `drop_held_`, `loop_`

**CG-TX-16** On HAL v1 the loop shall handle every entry into bus-off before it starts the next recovery, also when a
recovery and a further bus-off both fall between two of its passes. The ISR marks the entry; a completion of the
mounted frame clears the mark. The loop shall reclaim (CG-TX-11), clear the mark and call `twai_node_recover()`
inside one `mux_` critical section. On both HALs that section shall first drop the frames held by
`tx_order: priority`, counting them `tx_fail`.
*Acceptance:* after one and after three further bus-offs hidden between passes, in both `tx_order` modes, the
tracker holds exactly the frames the driver holds, a port with `tx_queue_depth: 1` sends again, and a frame
submitted after a recovery that was not followed by a bus-off is not reclaimed. No frame held from before a
bus-off is left when its recovery starts, also with the ISRs racing the loop.
*Rationale:* only the loop starts a recovery, so an entry cannot end unhandled. An orphan left in the tracker
blocks `tx_order: priority` for good and takes a place of `tx_queue_depth` in `fifo` (#298).
*Source:* `cpp` `loop_`, `handle_state_change_isr`, `handle_tx_done_isr`

**CG-TX-17** With `observe_tx: true`, the TX-done ISR shall capture only tracked frames the driver reports
with `is_tx_success`. It shall copy the frame and read its origin before tracker completion and slot release.
An untracked completion shall be skipped by TX observation since its origin is unknown. A callback receives a
flat `TxFrameView` with `can_id`, `data`, `dlc`, `extended`, `rtr`, `t_us` and `injected` (true for the
inject path, false for a route). The payload view is valid only during the call. Bytes past DLC and all RTR
payload bytes are zero. `t_us` uses the clock and wrap of CG-RX-10, read at completion and shared with a TX
log tap record for the same frame.
*Acceptance:* accepted frames produce no notification at admission. Successful forwarded and injected frames
are delivered in driver completion order in FIFO and priority modes. Failed completions, refused sends, held
frames discarded on switch-off or bus-off, and reclaimed or untracked completions produce no notification.
With TX logging armed, a success in both rings has the same timestamp and only one timer read.
*Source:* `cpp` `handle_tx_done_isr`, `observe_tx_frame_`; `h` `TxFrameView`; `core` `OutstandingTracker`

**CG-TX-18** `GatewayPort::subscribe_tx(fn, ctx)` shall accept registrations before `start_()` and log an
error on a later call. Setup shall allocate a TX observation ring in internal RAM only for ports with a TX
subscriber. Failure to allocate it shall fail port start. TX registration shall leave hardware filter
offload eligibility unchanged. The TX-done ISR is the only producer, including on bus-off. The ring holds
`CAN_GATEWAY_OBSERVE_QUEUE_DEPTH` records (CG-V47), drops the newest on overflow, and exposes the drop count via
`GatewayPort::observe_tx_overflow()`. The loop shall drain up to `max_frames_per_loop` records per port per pass,
independently of RX, delivering each to the TX subscribers in registration order. Wake coalescing and re-arming
follow CG-RX-9, including on a port with TX subscribers only. At the drain limit, the ISR and the loop
may both see the wake flag clear and request the same next pass. The duplicate wake is harmless.
*Acceptance:* TX-only subscription keeps eligible hardware offload and allocates no RX ring. Overflow preserves
queued records. A successful push wakes the idle main loop, and a bounded pass with records left has at least
one wake for another pass. A real ISR producer thread and loop consumer thread exchange intact records.
*Source:* `cpp` `subscribe_tx`, `start_`, `observe_tx_frame_`, `drain_tx_observations_`, `on_tx_done_cb`

## 4. Health and TX gating

### 4.1 Health (CG-HLT)

**CG-HLT-1** `health()` shall be `NOT_RUNNING` until `setup()` succeeded for every port and while the port waits
for its bus (CG-HLT-10), `BUS_OFF` while the
stored state is `TWAI_ERROR_BUS_OFF`, and `UP` otherwise (error-warning and error-passive are `UP`); it shall
ignore the switch and `listen_only`. It is loop-only.
*Acceptance:* before setup `NOT_RUNNING`; after setup `UP`; `BUS_OFF` with the state stored; the switch off or
`listen_only` leaves it `UP`.
*Source:* `core` `port_health`; `h` `health`; `cpp` `setup`

**CG-HLT-2** `tx_state()` shall return `health()` when that is not `UP`, else `TX_OFF` when the switch is off
(or the switch pointer is null), else `UP`; a `listen_only` port shall return `health()` whatever the switch.
`tx_ready()` is `tx_state() == UP`. Both are loop-only.
*Acceptance:* precedence `NOT_RUNNING`/`BUS_OFF` over `TX_OFF` holds in every combination.
*Source:* `core` `tx_state`, `port_tx_state`; `h` `tx_state`, `tx_ready`

**CG-HLT-3** `HealthWatch` shall start "up", report `WENT_DOWN` once on the first non-`UP` value, `CAME_UP` once
on the return to `UP`, and nothing between two non-`UP` causes.
*Acceptance:* `UP, TX_OFF, BUS_OFF, TX_OFF, UP` yields `NONE, WENT_DOWN, NONE, NONE, CAME_UP`.
*Source:* `core` `HealthWatch`

**CG-HLT-4** On the loop's first pass that sees `BUS_OFF`, the port shall log
`Port N: bus-off, starting recovery` at WARN, schedule recovery, fire `on_bus_off` and publish the bus-off
binary sensor `true` — once per transition. A recovery that ends in a further bus-off before the next loop pass is
not a transition: the outage continues with no log line, trigger, sensor sample or `recoveries` count, and the
backoff keeps its schedule. The lost frames count in `tx_fail`.
*Acceptance:* one outage with hidden bus-offs yields one log line, one `on_bus_off`, one `on_recovered`, one
`recoveries`, and the samples `true, false`.
*Source:* `cpp` `loop_`

**CG-HLT-5** The port shall treat any transition from `BUS_OFF` to a non-bus-off state, as seen by the loop, as
recovery once: log `Port N: recovered` at INFO, count `recoveries`, start the stable-period clock, fire
`on_recovered` and publish the sensor `false`.
*Acceptance:* `BUS_OFF` → `ACTIVE`, `BUS_OFF` → `WARNING` → `ACTIVE`, and `BUS_OFF` → `PASSIVE` → `ACTIVE` each
yield one of each; the sensor samples `false, true, false` from start to recovery; the backoff reset window
starts on leaving bus-off.
*Source:* `cpp` `loop_`

**CG-HLT-6** While `BUS_OFF`, the loop shall call `twai_node_recover()` when the backoff is due and re-arm it at
the doubled delay: 100 ms doubling to a 3.2 s cap, reset to 100 ms on the first ACTIVE loop pass ≥ 10 s after
the last recovery with no bus-off in between; due times are wrap-safe.
*Acceptance:* a dead bus settles at one attempt per 3.2 s; a bus-off inside the 10 s window voids the reset.
*Source:* `cpp` `loop_`; `core` `RecoveryBackoff`

**CG-HLT-7** `enable_()` shall publish the bus-off binary sensor once with the controller's state right after the
node is enabled (CG-ENT-4). While a port waits for its bus (CG-HLT-10) the sensor has no state.
*Source:* `cpp` `enable_`

**CG-HLT-8** `setup()` shall set `running_` on every started port only after all ports were brought up, together
with route publication, so `NOT_RUNNING` covers the whole bring-up and any failed setup.
*Acceptance:* inject before setup and after a failed setup is refused (`WRONG_TASK` if `start_()` never ran on
that port, else `NOT_RUNNING`) and never reaches the driver.
*Source:* `cpp` `setup`

**CG-HLT-9** Dependents shall read health in loop context and keep their own `HealthWatch`, reporting a cause
once per transition: isotp, ccp and uds (through `IsoTpProtocol::port_health()`) read `tx_state()`; the
sd_logger tap reads `health()`. So that a dependent may disable its loop, each port has a `PortHealthNotifier`:
after all ports' `loop_()` passes, the gateway loop feeds it `tx_state()` once per pass, and on an up/not-up
edge it calls `on_port_health_edge()` of every registered `PortHealthListener`, in the main loop. The call
carries no state; the listener reads it. No setter calls listeners, and a change that reverts between two
gateway passes is not reported. `reported_up()` returns the state the listeners were last told (initially up); a
listener whose own `HealthWatch` differs from it shall keep its loop enabled, because the switch is written from
any task and may change back before the gateway reports an edge. Listeners register with
`add_health_listener()`; the list is sized by codegen (`request_health_listener`, one call per listener), a
surplus listener is ignored, and without a request the notifier is compiled out.
*Acceptance:* each dependent logs one line per down/up transition and none while healthy; the sd tap ignores the
switch; isotp on a listen-only port is not paused by the switch; a switch write alone calls no listener, the
next gateway loop calls each once.
*Source:* `core` `PortHealthListener`, `PortHealthNotifier`; `h` `add_health_listener`, `reported_up`; `cpp`
`loop`; `py` `request_health_listener`

**CG-HLT-10** On the TWAI-FD HAL (v2, ESP32-C5) no level or traffic on RXD shall block the bring-up. Before
`twai_node_enable()` the port shall switch the controller on and wait at most 480 bit times for its
fault-confinement interrupt flag, which rises after 11 recessive bits in a row. Without it the port shall switch
the controller off again, log the cause once at ERROR and wait: `NOT_RUNNING`, no ACK, no frame received or
queued, no route from or to it wired, and the component's error status set. The other port, and the node, start
normally. The gateway loop shall try all waiting ports once per 1000 ms with the same limit; on success the port
is enabled, set running, its routes are wired when the other end runs, `Port N: bus idle seen, started` is
logged, and the error status is cleared when no port waits. If `twai_node_enable()` fails after the join, the port
shall switch the controller off again. On HAL v1 none of this is built.
*Acceptance:* RXD dominant at boot: setup returns within the limit, the second port transmits and receives, the
waiting port refuses injects and nothing it refused is sent later; released, it runs after at most one retry
period; both ports stuck, they start independently; a saturated bus with 11 recessive bits per frame starts at
setup from every phase at 10, 125 and 500 kbit/s; an RXD fault at any bit of the bring-up never blocks.
*Rationale:* the driver polls that flag without a limit (IDF 5.5.6 and 6.1.1 `twai_hal_v2.c` `twai_hal_start`,
`twaifd_ll.h` `twaifd_ll_waiting_state_change`), so a stuck RXD hung the loop until the watchdog reset the board
([#329](https://github.com/kipp-ing/ESPCars/issues/329)). A check of the RXD level would leave a fault after the
check, and traffic without a gap, blocking; the flag itself, once seen, makes the driver's poll return at once.
480 bits are three maximum classic frames; a back-to-back bus is idle for 11 bits once per frame.
*Source:* `cpp` `join_bus_`, `retry_start_`, `retry_waiting_ports_`, `publish_ports_`

**CG-HLT-11** On the classic ESP32, when a recovery attempt is due (CG-HLT-6) and the controller is bus-off with a
non-zero receive error counter (REC), the loop shall clear REC before it calls `twai_node_recover()`, in the
critical section of CG-TX-16. It shall reset the controller, restore its configuration, start the bus-off again
(TEC 255 in reset mode) and drop the interrupt this raises. With REC at 0, or the recovery complete, it shall
write no register. On every other chip none of this is built.
*Acceptance:* a REC that rose before the attempt does not block the recovery; a REC that rose during it is cleared
at the next attempt of the unchanged schedule; both leave the controller configured and clean, and take the full
128 sequences of 11 recessive bits; a running recovery with REC 0 is not restarted; the port leaves bus-off only
when the driver reports it; frames queued before go out once.
*Rationale:* the controller counts receive errors also in reset mode and during the recovery, and the recovery ends
only with TEC and REC at 0 ([errata TWAI-3.13.1](https://docs.espressif.com/projects/esp-chip-errata/en/latest/esp32/03-errata-description/index.html)).
The driver clears REC once, in the bus-off interrupt (`CONFIG_TWAI_ERRATA_FIX_BUS_OFF_REC`); noise in the 100 ms
or more until the attempt raises it again, and the port stayed bus-off for good
([#328](https://github.com/kipp-ing/ESPCars/issues/328)). A write to REC itself has no effect while bus-off.
Starting the bus-off again without the controller reset ended the outage, but TEC then rose by about 70 with every
frame sent, up to the next bus-off after three frames (Purple, 2026-12-22).
*Source:* `cpp` `restart_bus_off`, `loop_`

**CG-HLT-12** On the classic ESP32 a bus-off shall end only by a complete recovery, which leaves TEC at 0. When the
driver reports another end (a state other than `ACTIVE`, the controller still bus-off, or TEC not 0), the
state-change ISR shall keep `state_` at `BUS_OFF`, start the bus-off again (TEC 255 in reset mode), leave its
interrupt pending, and restore the acceptance filter at the bus-off report that follows. When nothing is reported,
the next due attempt (CG-HLT-6) finds the controller on the bus with TEC not 0 and starts the bus-off again as in
CG-HLT-11. The loop sees one outage and its schedule is unchanged. On every other chip none of this is built.
*Acceptance:* a bus-off that ends early in `PASSIVE`, in `ACTIVE` or without a report, before or during a recovery,
takes the full 128 sequences of 11 recessive bits from the next attempt on; the port then sends its queued frames
once, with one `recoveries`, an empty tracker and the configured filter. A frame the driver mounts on `ACTIVE`
before the bus-off starts again is lost and counts in `tx_fail`.
*Rationale:* the driver's workaround for an invalid receive frame
(`CONFIG_TWAI_ERRATA_FIX_RX_FRAME_INVALID` in 5.5.6) resets the controller. In the bus-off interrupt that ends the
bus-off at once. The driver restarts TX only on `BUS_OFF` to `ACTIVE`, sees `PASSIVE` first and never sends again;
not even disabling and enabling the node helped ([#331](https://github.com/kipp-ing/ESPCars/issues/331), Purple,
2026-12-23). In reset mode the TX buffer registers are the acceptance filter. ESP-IDF 5.5.6 and 6.1.1 behave the same.
*Source:* `cpp` `handle_state_change_isr`, `restart_bus_off`

**CG-HLT-13** The loop-only `GatewayPort::waiting_for_bus()` getter shall report whether TWAI-FD bring-up is
waiting for RXD to become idle (CG-HLT-10). It shall return false on HAL v1 and on every port if gateway
setup fails. On retry it shall be false when `enable_()` publishes the initial bus-off state. If enable
fails, it shall return true again so the port can retry.
*Acceptance:* false before setup, true while a TWAI-FD port waits, false inside the state callback when a
retry succeeds, and true after an enable failure during retry. If another port fails setup, all ports
report false.
*Source:* `h` `waiting_for_bus`; `cpp` `start_`, `retry_start_`, `enable_`, `CanGateway::setup`

### 4.2 TX gating (CG-GATE)

**CG-GATE-1** The switch state shall be one atomic `enabled_`, default `true`, written by `set_enabled()` from
any task; with no switch declared the gateway transmits from boot.
*Acceptance:* a fresh `CanGateway` admits an inject without any switch write.
*Rationale:* default-on is a TX-relevant default; it must not widen
([user guide §6](can_gateway-user-guide.md#6-safety-model)).
*Source:* `h` `enabled_`, `set_enabled`

**CG-GATE-2** The switch entity shall set up before `CanGateway` (`HARDWARE + 1`) and apply its restored state
before any controller starts; `RESTORE_DISABLED` shall write nothing and leave the default.
*Acceptance:* a persisted OFF is in `enabled_` before `twai_node_enable`; every restore mode matches stock
esphome semantics including `inverted`.
*Source:* `h` `CanGatewaySwitch`, `get_setup_priority`

**CG-GATE-3** With the switch off, no new frame shall be admitted on any port: forwarding sheds at the RX ISR's
first gate (CG-ISR-6) and `inject` refuses at its early gate and again at the hand-off (CG-TX-6). Reception,
decode, taps, statistics and bus-off recovery shall continue. Controller ACK/error frames and driver-owned
frames remain active (CG-TX-10). On dual-core ESP32, an RX ISR already past its switch gate can still admit one
final frame per route. In priority mode it can go directly to the driver if the destination has no pending
frames. If the frame is held, it follows CG-TX-15.
*Acceptance:* after switch-off, `forwarded` and `injected` stop rising (beyond the admitted residue), `disabled`
rises with traffic, and `observed` keeps moving.
*Source:* `cpp` `handle_rx_isr`, `inject_task_`, `kick_held_`, `loop_`

**CG-GATE-4** Each switch write shall call `set_enabled()`, log once at INFO (`Transmit switched on` or the off
message describing what may still transmit) and publish the state. Priority builds also describe the held-frame
drop and one-driver-frame limit.
*Acceptance:* three writes give three log lines and three publishes, each log before its publish.
*Source:* `cpp` `write_state`

**CG-GATE-5** `inject` shall evaluate its early gate before acquiring a slot, in this order: `WRONG_TASK` (not
the task that ran setup), `NOT_RUNNING`, `CANNOT_TRANSMIT` (no node or `listen_only`), `TX_OFF`, `BUS_OFF`; a
refusal shall touch no slot, tracker or driver. A null switch pointer counts as off.
*Acceptance:* all 32 input combinations map to the first failing gate; a refused call leaves pool, tracker and
submissions at zero.
*Source:* `core` `inject_gate`; `cpp` `inject_task_`

**CG-GATE-6** `inject` shall reject ISR context first (`xPortInIsrContext()`), counting `inject_isr_refusals`
and returning `false` without logging, task APIs or TX state access; otherwise the task gate shall compare the
current task handle with the one recorded in `start_()`.
*Acceptance:* a call from another thread is refused with `inject requires ESPHome main-loop task`; a hook
preempting the loop task submits no injected frame, increments only the ISR refusal counter and leaves the
inject pool and tracker unchanged; the statistics `TX ownership` line reports `inject_isr_refusals`.
*Rationale:* the task handle in an ISR identifies the interrupted task, so it cannot prove loop context (row
(m)).
*Source:* `cpp` `inject`, `inject_task_`, `log_statistics_`

**CG-GATE-7** A refused task-context `inject` shall return `false` and log at most once per second per port per
class (ISR refusals follow CG-GATE-6): `TX_OFF` at DEBUG, every other reason at WARN, with separate stamps so
neither class masks the other. Counting is independent of the log throttle (CG-STAT-2): every reason except
`TX_OFF` counts `inject_refused`. Both stamps start at zero, so the first second after boot is quiet. The reason
strings are fixed.
*Acceptance:* five switch-off refusals in one second give one DEBUG line; a WRONG_TASK or CANNOT_TRANSMIT
refusal in the same second still gives a WARN line.
*Source:* `cpp` `inject_task_`; `core` `inject_refusal_str`

## 5. Configuration rules

`CG-V<n>` is the rule that code comments and pytest names cite as `V<n>` (`test_v<nn>_…`, `cfg-v<nn>`
markers); the sd_logger `V` series is unrelated. CG-V13, CG-V14, CG-V30 and CG-V31 are unused. CG-V39 and up have
no citation in the code, except where a test name carries one. All rules are enforced at `esphome config` time
(`CONFIG_SCHEMA` or `FINAL_VALIDATE_SCHEMA`): a rejected config produces no firmware, so a rule has no
runtime fallback unless it says so.

**CG-V1** Each route shall name two declared ports of this gateway, `from` ≠ `to`, and a port shall be the
`from` of at most one route.
*Acceptance:* a route to an undeclared port, a self-route or a second route from one port fails validation. Two
opposite routes validate.
*Source:* `py` `_validate_gateway`

**CG-V2** A filter rule's `can_id` and `modify.can_id` shall fit the ID width of their own frame type. A rule
that changes the frame type from extended to standard, or that changes the frame type on a masked rule, shall
declare `modify.can_id`.
*Acceptance:* `can_id` 0x800 on a standard rule, a standard-output `modify.can_id` above 0x7FF,
`use_extended_id: false` on an extended rule without `modify.can_id`, and a type change on a masked rule without
one are all rejected; a promoted-to-extended 29-bit ID is accepted.
*Source:* `py` `_check_id_fits`, `_validate_rule`

**CG-V3** `can_id_mask` shall default to the full width of the rule's ID type and shall not exceed it.
*Source:* `py` `_validate_rule`

**CG-V4** A rule whose `can_id` has bits outside `can_id_mask` shall be rejected.
*Source:* `py` `_validate_rule`

**CG-V5** `modify` shall not be combined with `action: drop`.
*Source:* `py` `_validate_rule`

**CG-V6** Each `modify.data` byte index shall appear at most once, with `index` 0–7, `value` and `mask` 0–255
and `mask` defaulting to 0xFF.
*Source:* `py` `_validate_patch_bytes`, `PATCH_BYTE_SCHEMA`

**CG-V7** A route shall not target a `listen_only` port.
*Acceptance:* `to:` naming a listen-only port is rejected. A route *from* a listen-only port and `on_frame` on
one both validate.
*TX:* this keeps forwarding (TX gate matrix row (c)) off a port that must never transmit.
*Source:* `py` `_validate_gateway`

**CG-V8** A diagnostic `sensor` shall name exactly one of `route_id`/`port_id`, configure at least one counter,
and use only counters of that owner's kind. `tx_switch_drops` requires a port with `tx_order: priority`. A
config shall declare at most one `switch: platform: can_gateway`.
*Acceptance:* both ids, neither id, a port kind under `route_id` (or the reverse), no counter, `tx_switch_drops`
on a FIFO port, or a second can_gateway switch → error.
*Source:* `sensor.py` `_validate_kinds`; `py` `_final_validate`

**CG-V9** `bit_rate` shall be an integer Hz or a unit string (`125kbps`, `1Mbps`) in 10 000–1 000 000.
*Acceptance:* `10kbps`, `1Mbps`, `500000` validate. `9kbps`, `2000000`, `fast` and `125kHz` are rejected.
*Source:* `py` `validate_bit_rate`

**CG-V10** `can_gateway.set_patch` shall target a filter rule that has an `id` and a `modify` block. It shall
set `can_id` only if that rule's `modify` declares `can_id`, and data only at byte indices the rule's
`modify.data` declares. It shall carry at least one of `can_id`/`data`, with `data` holding 1–8 entries at
unique indices. A literal `can_id` shall fit the rule's output frame type.
*Acceptance:* an unknown rule, an undeclared byte, `can_id` on a rule without `modify.can_id`, 0x800 on a
standard-output rule, an empty action, 9 entries or a repeated index are rejected.
*Source:* `py` `SET_PATCH_ACTION_SCHEMA`, `_validate_set_patch_bytes`, `_declared_patch_shapes`,
`_final_validate`

**CG-V11** `can_gateway.send` (and its alias `can_gateway.inject`) shall carry a `can_id`. A literal ID shall
fit its frame type. A literal payload shall have at most 8 data bytes (a string payload at most 8 UTF-8 bytes)
and be empty on an RTR frame. Its port shall not be `listen_only`. A templated `can_id` or templated `data` is
not checked at config time.
*Acceptance:* 9 bytes, a 9-byte string, RTR with `[0x01]`, a standard `can_id` 0x800, or `port` naming a
listen-only port → error.
*TX:* closes TX gate matrix row (d) at config time for listen-only ports. A lambda `can_id` or payload passes
config unchecked (row (l) applies at runtime).
*Source:* `py` `SEND_ACTION_SCHEMA`, `_validate_tx_frame`, `_validate_send_data`, `_final_validate`

**CG-V12** `self_test` and `listen_only` shall be mutually exclusive on a port. No `loopback` key shall be
offered.
*TX:* `self_test` makes frames from rows (c)–(l) complete without an ACK. It generates no frames of its own and
loops nothing back (row (b)).
*Source:* `py` `_validate_port`; `cpp` `start_`

**CG-V15** A filter rule `id` shall be rejected unless the rule has a `modify` block.
*Source:* `py` `_validate_rule`

**CG-V16** A `cyclic_sends` entry shall have a `can_id` that fits its frame type, at most 8 data bytes, and no
data if `remote_transmission_request: true`.
*Source:* `py` `CYCLIC_SEND_SCHEMA`, `_validate_tx_frame`

**CG-V17** A gateway shall declare 1 or 2 ports, and no more than the target variant's on-chip TWAI controllers,
capped at 2.
*Acceptance:* 0 or 3 ports on a C6 → "1 or 2 ports". 2 ports on a single-controller variant → error naming the
variant and its controller count. The P4 caps at 2.
*Source:* `py` `TWAI_CONTROLLERS`, `MAX_PORTS`, `_validate_port_count_for_variant`, `_validate_gateway`

**CG-V18** `routes` shall be optional. If present, it shall hold at least one entry and the gateway shall have
two ports.
*Acceptance:* one port with a route → "routes require two ports". `routes: []` is rejected. Two ports without
`routes` validate with no `routes` key.
*Source:* `py` `CONFIG_SCHEMA`, `_validate_gateway`

**CG-V19** A decode entity's `can_id` shall fit its `use_extended_id` frame type.
*Source:* `py` `validate_decode_id`

**CG-V20** A decode signal shall use exactly one position form. The byte form takes `offset` + `length` with
offset+length ≤ 8 and length ≤ 4. The bit form takes `bit_offset` + `bit_length` ≤ 32. An Intel field shall stay
within bit 63, and a Motorola field (start = MSB, DBC sawtooth) shall not run past byte 7.
*Acceptance:* both forms, neither form, half of one form, offset 6 + length 4, length 5, Intel 60+8, or Motorola
past byte 7 → error. Motorola fields that fit, up to 32 bits, validate.
*Source:* `py` `validate_signal_position`, `_check_signal_fits`

**CG-V21** A can_gateway switch shall be rejected when every port is `listen_only`.
*Acceptance:* a switch with 1 or 2 ports, all listen-only → "listen-only gateway transmits nothing to gate". A
mix of listen-only and normal ports validates.
*Source:* `py` `_final_validate`

**CG-V22** `can_gateway.send`/`inject` may omit `port` only when exactly one port is declared. The port is then
resolved to that one.
*Source:* `py` `_final_validate`

**CG-V23** `max_frames_per_loop` shall default to the port's `observe_queue_depth` and shall not exceed it.
*Source:* `py` `_validate_port`

**CG-V24** A `bus_load` sensor shall be rejected on a port that is a route destination and no route's source.
The rule is kept by decision (#170): such a port does receive, because `bus_load` compiles statistics in and
`rx_taps_active_()` is then true.
*Acceptance:* `bus_load` on a pure destination → "route destination only". On a route source or on a route-less
port it validates.
*Source:* `py` `_final_validate`

**CG-V25** A decode text sensor's `map` shall be a non-empty mapping of unique raw integers (0–0xFFFFFFFF) to
strings.
*Source:* `text_sensor.py` `_validate_map`

**CG-V26** Using `can_gateway.inject` shall validate exactly like `can_gateway.send` and log one deprecation
warning per config run, however many call sites there are. `can_gateway.send` shall not warn.
*Acceptance:* two `inject` call sites → one warning. `send` → none. The alias generates the same code.
*Source:* `py` `_warn_inject_deprecated`, `INJECT_ACTION_SCHEMA`

**CG-V27** The component shall accept only the variants in `TWAI_CONTROLLERS`: ESP32, S2, S3, C3, H2, C5, C6 and
P4. A chip with the TWAI-FD HAL (v2) enters that table only after `script/hil/busoff_check.py` passed on it; today
that is the ESP32-C5 (#70). The removed option `allow_unverified_hal` shall be an error for any value.
*Acceptance:* the C5 validates with two ports and the same transmit defaults as the C6. Every other ESPHome variant
(C2, C61, H4, H21, S31) → "can_gateway is only available on ..." with the accepted list.
`allow_unverified_hal: true` or `false`, on any variant → "was removed ... Delete this line".
*TX:* on an untested v2 chip a wrong bus-off contract can transmit a stale frame after recovery.
*Source:* `py` `TWAI_CONTROLLERS`, `CONFIG_SCHEMA`

**CG-V28** `log_tap` shall default to `false`. The datalogger ring and its ISR push exist only on ports that set
it.
*Source:* `py` `PORT_SCHEMA`, `to_code`

**CG-V29** An explicit integer `sna` shall fit the signal's own width (`bit_length`, or 8 × `length`). `sna`
shall accept only `all_ones` (case-insensitive) or a non-negative integer, and a boolean shall be rejected.
*Acceptance:* `sna: 1024` on a 10-bit signal, 256 on an 8-bit one, `sna: true`, `sna: maybe` and `sna: -1` →
error. `all_ones` is never width-checked.
*Source:* `py` `validate_sna_value`, `validate_sna`, `signal_width_bits`

**CG-V32** A `modify.signals` field shall lie inside the 8-byte payload under its byte order. Its optional boot
`value` (a raw value) shall fit `bit_length`.
*Acceptance:* value 16 in a 4-bit field, an Intel field past bit 63, or a Motorola field past byte 7 → error.
`byte_order` defaults to `little`.
*Source:* `py` `_validate_signal_patch`, `SIGNAL_PATCH_SCHEMA`

**CG-V33** `modify.e2e` shall have `last_byte` defaulting to `crc_byte − 1` (crc_byte 0 then needs an explicit
range), `first_byte` ≤ `last_byte`, and `crc_byte` outside [`first_byte`, `last_byte`]. Defaults are
`first_byte: 0` and `polynomial: 0x1D`.
*Source:* `py` `_validate_e2e`

**CG-V34** No payload bit shall be claimed twice across one rule's `modify.data` masks and `modify.signals`
fields.
*Source:* `py` `_payload_cells`

**CG-V35** `modify.e2e` shall require at least one payload patch (`data` or `signals`). Its `crc_byte` shall not
itself be patched.
*Source:* `py` `_validate_modify`

**CG-V36** A `modify.signals` entry without `value` shall require the rule to have an `id`.
*Source:* `py` `_validate_rule`

**CG-V37** `can_gateway.set_signal`'s field shall lie inside the payload, and `factor` shall not be 0. Defaults
are `byte_order: little`, `signed: false`, `factor: 1.0`, `offset: 0.0`, `enabled: true`.
*Acceptance:* factor 0 → "factor". A Motorola field past byte 7 → error. The validated defaults match.
*Source:* `py` `SET_SIGNAL_ACTION_SCHEMA`, `_validate_set_signal`

**CG-V38** `can_gateway.set_signal` shall target a rule with an `id` whose `modify.signals` declares the exact
(`bit_offset`, `bit_length`, `byte_order`) triple.
*Acceptance:* an undeclared triple → "does not declare the signal". An unknown rule → "not an updatable".
*Source:* `py` `_declared_signals`, `_final_validate`

**CG-V39** `modify` shall declare at least one of `can_id`, `use_extended_id`, `data`, `signals`. Each
`data`/`signals` list given shall be non-empty.
*Source:* `py` `MODIFY_SCHEMA`

**CG-V40** A route's `filters` shall hold 1–255 rules.
*Acceptance:* 255 validates. 256 and `[]` are rejected.
*TX:* 256 would narrow to `uint8_t` 0 in `GatewayRoute`, which drops every rule and leaves the bare
`default_action`. With `accept`, an allow-list route would then forward everything onto the bus.
*Source:* `py` `MAX_ROUTE_FILTERS`, `ROUTE_SCHEMA`

**CG-V41** `log_tap_tx: true` shall require `log_tap: true` on the same port.
*Source:* `py` `_validate_port`

**CG-V42** Each `cyclic_sends` entry shall name a declared, non-`listen_only` port and an `interval` > 0. There
shall be at most 32 entries. `can_gateway.set_cyclic_data` literal data shall be at most 8 bytes. `enabled`
defaults to `true`. If the enabled and disabled entries of one port together could use more than 50 % of its bit
rate with worst-case stuffing, validation logs one warning for that port.
*Acceptance:* an undeclared port → "not a declared port". A listen-only port → "cyclic_send cannot target
listen-only port". Interval 0 and 33 entries are rejected, as is 9-byte `set_cyclic_data`.
*TX:* `enabled: true` by default means a declared cyclic send transmits from boot (TX gate matrix row (e)). The
listen-only check closes row (e) at config time.
*Source:* `py` `_validate_gateway`, `CYCLIC_SEND_SCHEMA`, `SET_CYCLIC_DATA_ACTION_SCHEMA`,
`_warn_cyclic_bus_load`

**CG-V43** The component shall validate only on ESP32 with `esp-idf` 5.5.x or 6.1.x, on a variant that has a TWAI
controller. On 5.5.x it shall build the `driver` component, whose Kconfig holds the HAL's errata fixes. It shall not coexist with `esp32_can`.
*Acceptance:* the ESP32-C2 (no TWAI) → error prefixed `can_gateway`. An Arduino framework, any other IDF version or an
`esp32_can:` block is rejected.
*Rationale:* without the fixes a listen-only port of the ESP32, S2, S3 and C3 can send dominant error frames.
*Source:* `py` `CONFIG_SCHEMA`, `CONFLICTS_WITH`

**CG-V44** `listen_only` shall default to `false`. When `true`, the port's node shall be created in listen-only
mode, and the config shall reject every can_gateway construct that transmits on that port (CG-V7, CG-V11,
CG-V42). If all ports are listen-only, it shall also reject the switch (CG-V21). Receive-side constructs stay
valid (decode, `on_frame`, `log_tap`, diagnostics).
*Acceptance:* a default port validates with `listen_only: false`. A listen-only port with decode sensors,
`on_frame` and `log_tap` validates.
*TX:* the default `false` means the controller ACKs and emits error frames from node start (TX gate matrix row
(a)). This default must not be widened (CONVENTIONS, PLAN D3). isotp, uds and ccp apply the same refusal through
CG-V45.
*Source:* `py` `PORT_SCHEMA`; `cpp` `start_`

**CG-V45** can_gateway shall export two helpers to the components layered on it:
`find_port_config(full_config, port_id)` returns the port block declared under that id (or `None`), whatever
shape the gateway config has, and `walk_actions(node, names)` yields every named action at any nesting depth.
isotp uses the path-aware form `walk_action_paths`. isotp, uds and ccp shall use these helpers to reject
transmitting constructs on a `listen_only` port.
*Acceptance:* `isotp.send`, polled uds bindings or uds request actions, and ccp TX actions that target a
listen-only port are rejected. Passive instances and actions for another instance are accepted.
*TX:* this is the config-time half of TX gate matrix rows (g)–(k) for `listen_only`. Automatic flow control in
row (f) has no config-time gate.
*Source:* `py` `find_port_config`, `walk_actions`, `walk_action_paths`

**CG-V46** Scalar options shall take these ranges and defaults. Gateway: `interrupt_priority` 1–3 (2),
`log_tap_queue_depth` 64–8192 (256 with guaranteed PSRAM, where the record ring rides out card stalls; otherwise
1024), `log_tap_tx_queue_depth` 16–8192 (128). Port: `tx_order` `fifo` or
`priority` (`fifo`), `tx_queue_depth` 1–64 (8), `observe_queue_depth` 4–128 (32), `max_frames_per_loop` 1–128
(CG-V23), `self_test`/`open_drain_tx`/`log_tap_tx` (`false`). Pins: `rx_pin` an internal input GPIO, `tx_pin` an
internal output GPIO.
*Source:* `py` `PORT_SCHEMA`, `CONFIG_SCHEMA`

**CG-V47** Codegen shall size the static pools from config: `CAN_GATEWAY_TX_SLOTS` = max `tx_queue_depth` + 2,
`CAN_GATEWAY_INJECT_SLOTS` = max(4, busiest port's cyclic count + 2, max `tx_queue_depth` + 2),
`CAN_GATEWAY_OBSERVE_QUEUE_DEPTH` = max `observe_queue_depth`, and `CAN_GATEWAY_MAX_OBSERVE_IDS` = 128.
*Acceptance:* default depth → 10 inject slots. Depth 1 → 4. Depth 64 → 66. Three cyclics on a depth-1 port → 5.
*TX:* the inject pool bounds how many injects can be in flight per port (row (d)).
*Source:* `py` `inject_slot_count`, `to_code`

**CG-V48** The keys codegen subscribes on one port shall be at most 128 (`OBSERVE_MAX_IDS`) distinct (`can_id`,
`use_extended_id`) keys, counted together across every owner: decode entities (`sensor`, `binary_sensor` and
`text_sensor` entries with a `can_id`), each isotp instance's `rx_id` (uds rides on isotp), and the ccp hub's
`response_id`, `daq_ids` and every literal `ccp.daq_read` `dto_id` (standard IDs; a templated `dto_id` registers
nothing at codegen). Owners that share a key share its slot, and each port has its own cap. A port with
`on_frame` is exempt, because its membership set does not filter (CG-DEC-2).
*Acceptance:* 128 distinct keys across the three platforms validate, and so do 200 entities on 128 keys; a key
shared by a decode entity and isotp, or across platforms, counts once. A 129th key from decode, isotp or ccp →
error at `ports[i]` naming the port, the count and a surplus of IDs with their owners (entity, isotp instance,
ccp hub). 128 keys on each of two ports validate. A port with `on_frame` validates past 128.
*Source:* `py` `OBSERVE_MAX_IDS`, `_subscribed_keys_by_port`, `_check_decode_id_capacity`; `cpp`
`subscribe_all`, `observe_frame_`

**CG-V49** `observe_timestamps` and `observe_tx` shall be gateway-level boolean options defaulting to false.
Codegen shall emit `USE_CAN_GATEWAY_OBSERVE_TIMESTAMPS` and `USE_CAN_GATEWAY_OBSERVE_TX` only when the
corresponding option is true.
*Acceptance:* both flags default off and can be enabled independently. Invalid boolean values and use under a
port are rejected. The compile fixtures enable observation on HAL v1 and TWAI-FD HAL v2.
*TX:* observation never admits a frame for transmission.
*Source:* `py` `CONFIG_SCHEMA`, `to_code`

## 6. Entities, decode, triggers, statistics, log tap

### Entities (CG-ENT)

**CG-ENT-1** Each can_gateway entity platform (`sensor`, `binary_sensor`, `text_sensor`) shall dispatch on
`can_id`: an entry with `can_id` is a decode entity, an entry without one is the platform's diagnostic shape.
*Acceptance:* `{port_id, can_id, offset, length}` validates as a decode sensor. `{route_id, forwarded}`
validates as a diagnostic hub. `{port_id, bus_off}` validates as a bus-off flag.
*Source:* `sensor.py` `CONFIG_SCHEMA`; `binary_sensor.py` `CONFIG_SCHEMA`; `text_sensor.py` `CONFIG_SCHEMA`

**CG-ENT-2** The diagnostic sensor hub shall be a `PollingComponent` (default `update_interval: 60s`). On each
update it shall publish the current value of every configured kind. The kind list (route:
`forwarded filtered tx_full bus_off disabled`; port:
`injected tx_fail bus_err recoveries tec rec bus_load observed observe_overflow inject_refused tx_switch_drops`)
maps positionally onto the C++ `KindIndex` and shall only be appended to.
*Acceptance:* the Python `ALL_KINDS` order equals the C++ enum order. A configured kind publishes its counter at
the next update.
*Source:* `sensor.py` `ALL_KINDS`, `DIAGNOSTIC_SCHEMA`; `h` `KindIndex`; `cpp` `update`

**CG-ENT-3** A hub with `route_id` shall mark its route observed, so the hardware filter offload stays off
(CG-RX-8) and hardware-rejected frames still count as `filtered`.
*Source:* `h` `set_route`; `cpp` `try_hw_filter_offload_`

**CG-ENT-4** The `bus_off` binary sensor shall publish the port's bus-off state once after a successful port
start. It shall publish `true` on each loop-observed entry into bus-off and `false` on any loop-observed exit
from bus-off (CG-HLT-5).
*Source:* `binary_sensor.py` `BUS_OFF_SCHEMA`; `cpp` `start_`, `loop_`

**CG-ENT-5** The `last_frame` text sensor (`throttle` default `1s`) shall publish the newest frame received on
its port, as seen on the wire before any patch and including filtered and shed frames. It publishes at most once
per `throttle`, and only when a frame arrived since the last read. The format is
`0x<ID>[ X] [<dlc>][ RTR][ <hex bytes>]` and carries no data bytes for RTR or DLC 0. Declaring it keeps the
hardware filter offload off for that port.
*Acceptance:* frames A then B within one throttle window → one publication showing B. With no new frame there is
no publication. An extended RTR frame renders as `0x18DAF110 X [0] RTR`.
*Source:* `text_sensor.py` `LAST_FRAME_SCHEMA`; `cpp` `loop_`, `set_last_frame_text_sensor`; `h` `run_rx_taps_`

**CG-ENT-6** The `switch` platform shall default to `restore_mode: RESTORE_DEFAULT_ON`,
`entity_category: config` and `icon: mdi:swap-horizontal`. Setup order and runtime semantics: CG-GATE-2 to
CG-GATE-4. Config limits: CG-V8, CG-V21.
*Acceptance:* the validated defaults match.
*Source:* `switch.py` `CONFIG_SCHEMA`; `h` `CanGatewaySwitch`

### Decode (CG-DEC)

**CG-DEC-1** A decode entity shall subscribe to (`port_id`, `can_id`, `use_extended_id`) at codegen, before
setup. It shall receive only frames with that exact ID and frame type, in the main loop, through the port's
bounded observation drain, in registration order among the port's subscribers.
*Acceptance:* a standard 0x100 subscriber never sees an extended 0x100 frame. Two subscribers to one ID are
called in declaration order.
*Source:* `sensor.py` `_decode_to_code`; `binary_sensor.py` `to_code`; `text_sensor.py` `_decode_to_code`; `cpp`
`subscribe`, `drain_observations_`; `core` `dispatch_record`

**CG-DEC-2** A port without `on_frame` shall observe at most 128 distinct (ID, type) keys across its
subscribers. Codegen keys past 128 are a config error (CG-V48). Keys beyond 128 that reach setup anyway (a
direct C++ `subscribe()`, not counted at config time) shall log a WARN for each failed insertion at setup and
never be observed. On a port with `on_frame` the set does not filter (`observe_all_`): there is no WARN, and
every subscriber, the surplus included, is dispatched.
*Acceptance:* 129 keys registered before setup → one WARN at boot, and the 129th key never dispatches on a port
without `on_frame`; with `on_frame`, no WARN and the 129th key dispatches. Duplicate keys do not consume
capacity.
*Source:* `cpp` `build_observation_`, `observe_frame_`; `core` `SubscribedSet`

**CG-DEC-3** A decode entity shall ignore RTR frames, and frames whose DLC does not cover every byte its signal
touches. Neither updates the entity's change or throttle state.
*Acceptance:* two data frames with different values and an RTR between them → 2 publications. A 16-bit signal at
offset 6 and a 7-byte frame → no publication.
*Source:* `cpp` `on_frame`

**CG-DEC-4** Extraction shall follow the signal geometry. Byte form: `length` bytes from `offset`, little-endian
(LSB first) or big-endian. Intel bit form: bits [`bit_offset`, `bit_offset+bit_length`) of the payload read as a
64-bit little-endian word. Motorola bit form: `bit_offset` is the MSB in DBC sawtooth numbering, walking down
within a byte and on at bit 7 of the next byte. All forms are ≤ 32 bits.
*Acceptance:* the published vectors in the host tests hold for each form. A byte-aligned Motorola bit-form field
equals the byte form.
*Source:* `core` `extract_bytes`, `extract_bits`, `extract_bits_be`; `cpp` `on_frame`

**CG-DEC-5** The numeric decode sensor shall publish the raw integer: sign-extended at the signal width when
`signed: true`, unsigned otherwise. Engineering scaling is left to ESPHome `filters:`.
*Acceptance:* an 8-bit signed raw 0xFF publishes -1. Unsigned, it publishes 255.
*Source:* `cpp` `on_frame`; `core` `sign_extend`

**CG-DEC-6** With `sna` set, a raw value equal to the marker (`all_ones` = all ones at the signal's width, or
the explicit raw value) shall publish NaN. The test runs on the raw value, before sign extension and before
filters. Without `sna`, every raw value is a reading.
*Acceptance:* a 10-bit field at 1023 with `all_ones` → NaN. 1022 → 1022. Signed 8-bit 0xFF with `all_ones` →
NaN, not -1.
*Source:* `cpp` `on_frame`; `core` `raw_is_sna`, `width_all_ones`

**CG-DEC-7** Without sensor filters, a decode entity shall publish only when its raw value (or bit state)
changes. With filters configured, it shall publish every accepted frame. A non-zero `throttle` (sensor, text
sensor) shall suppress any publication within `throttle` ms of the previous one.
*Acceptance:* 12 identical frames → 1 publication without filters and 12 with. A throttle of 100 ms at t =
0/50/100 → 2 publications.
*Source:* `cpp` `on_frame`

**CG-DEC-8** The decode binary sensor shall publish bit `bit % 8` of byte `bit / 8` (LSB = bit 0) as its state.
*Acceptance:* `bit: 13`, byte 1 = 0x20 → `true`. Byte 1 = 0xDF → `false`.
*Source:* `binary_sensor.py` `DECODE_SCHEMA`; `cpp` `on_frame`

**CG-DEC-9** The decode text sensor shall extract a byte-aligned field and publish the mapped string. An
unmapped raw value publishes as `0x<HEX>`. Map strings shall be emitted as escaped C++ literals.
*Acceptance:* raw 2 with map `{2: "ON"}` → `ON`. Raw 7, unmapped → `0x7`. A label holding a quote, backslash or
newline compiles and reads back unchanged.
*Source:* `text_sensor.py` `_decode_to_code`; `cpp` `on_frame`

**CG-DEC-10** On a forwarding port, decode shall see the frame as received, before any `modify` patch
(CG-ISR-5).
*Source:* `cpp` `handle_rx_isr`; `h` `run_rx_taps_`

**CG-DEC-11** DBC-derived config (`script/dbc2yaml.py`) shall emit only decode-sensor shapes the schema accepts.
Intel → bit form. Motorola non-aligned → bit form with `byte_order: big`. Motorola byte-aligned → byte form with
`byte_order: big`. Factor and offset become `multiply`/ `offset` filters. `sna` is emitted only for a DBC SNA
value that is not an enumerated non-SNA label. Signals > 32 bits or outside the frame are reported on stderr and
not emitted.
*Acceptance:* generated YAML carries the expected geometry, filters and `sna`, and a refused signal is absent
from stdout and named on stderr.
*Source:* `script/dbc2yaml.py`

### Triggers (CG-TRG)

**CG-TRG-1** A port's `on_frame:` shall subscribe to every frame on that port (`subscribe_all`), even with an
empty action list. This routes every received frame through the observation ring and keeps the hardware filter
offload off for the port.
*Acceptance:* a port with `on_frame: {}` builds a trigger. `observe_all_` is set, and a route from that port is
marked observed.
*Source:* `h` `CanGatewayFrameTrigger`; `cpp` `subscribe_all`; `py` `PORT_SCHEMA`

**CG-TRG-2** `on_frame` shall run in the ESPHome main loop, inside the port's observation drain (at most
`max_frames_per_loop` frames per port per loop pass). Its arguments are `can_id`, `data`, `dlc`, `extended` and
`rtr`. `data` is an owning 8-byte copy that stays valid across `delay:`. For an RTR frame `dlc` is the received
DLC (clamped to 8) and `data` is all zeros (CG-RX-4).
*Acceptance:* generated code for a delayed `on_frame` uses
`DelayAction<uint32_t, can_gateway::CanGatewayFrameData, uint8_t, bool, bool>`. A copied `CanGatewayFrameData`
outlives its source. An RTR frame with DLC 8 and stale buffer bytes fires with `dlc` 8, `rtr` true and eight
zero bytes.
*Source:* `h` `CanGatewayFrameData`, `CanGatewayFrameTrigger`; `cpp` `drain_observations_`, `observe_frame_`

**CG-TRG-3** `on_frame` shall be valid on any port: listen-only, single-port and both ports of a bridge. It
shall be rejected at component level and shall take no keys besides the automation's own.
*Acceptance:* the listen-only, single-port and two-port cases validate. Component-level `on_frame`, a `can_id`
key inside the block, or a scalar are rejected.
*Source:* `py` `PORT_SCHEMA`

**CG-TRG-4** `on_bus_off` and `on_recovered` shall be argument-less automations that run in the main loop on the
edges of CG-HLT-4 and CG-HLT-5.
*Source:* `py` `PORT_SCHEMA`; `cpp` `loop_`

### Statistics (CG-STAT)

**CG-STAT-1** The route counters shall count one outcome per RX event on the route's source port, by the rules
of CG-ISR-6 and CG-ISR-7: `disabled` (switch off), `bus_off` (destination bus-off), `tx_full` (no forward slot,
or the destination queue is at depth or refused), `filtered` (dropped by the rule table) and `forwarded`
(accepted by the driver or held in the priority queue). A failed retrieve after the early gates counts nothing.
They are wrapping `uint32_t` counters.
*Source:* `core` `RouteCounters`; `cpp` `handle_rx_isr`

**CG-STAT-2** The port counters shall count as follows:

- `injected`: inject admissions accepted by the driver or held in the priority queue.
- `inject_refused`: task-context inject calls refused for any reason except `transmit switched off`, counted on
  every call regardless of the log throttle; a caller that retries (ISO-TP backpressure) counts each attempt.
- `inject_isr_refusals`: inject calls rejected from ISR context (CG-GATE-6).
- `tx_fail`: unsuccessful TX completions, frames orphaned by bus-off, and held frames dropped at bus-off
  (CG-TX-15).
- `tx_switch_drops` (priority ports only): held frames dropped because the switch was off (CG-TX-15); they were
  already counted `forwarded` or `injected`.
- `recoveries`: exits from bus-off seen by the loop (CG-HLT-5).
- `bus_err`: the summed upward movement of TEC and REC, polled from the loop every 500 ms after seeding on the
  first successful read.
- `err_events`: ISR callbacks that report a bit, form, stuff or ACK error.

`inject_refused` and `tx_switch_drops` have optional port sensors (CG-ENT-2, CG-V8).

*Acceptance:* TEC 0→16 and REC 0→3 across two polls → `bus_err` += 19. TEC falling → no change.
*Source:* `core` `PortCounters`; `cpp` `inject_task_`, `loop_`, `handle_error_isr`, `drop_held_`; `h`
`tx_switch_drops`

**CG-STAT-3** The `tec`/`rec` gauges shall publish the controller's current counters at each hub update. They
publish nothing when the read fails.
*Source:* `cpp` `update`, `read_error_counters`

**CG-STAT-4** `bus_load` shall publish 100 × (Δrx_bits + Δtx_bits) / (bit_rate × Δt) over the hub interval. The
first update only seeds. Bits are estimated per frame from type, RTR and DLC. RX bits come from every frame the
port retrieves, TX bits from every TX completion. Declaring it compiles in `USE_CAN_GATEWAY_STATS`.
*Acceptance:* first update → no publication. At 125 kbit/s, 1 s and 62 500 counted bits → 50.0.
*Source:* `cpp` `update`, `handle_tx_done_isr`; `h` `run_rx_taps_`; `core` `estimate_frame_bits`

**CG-STAT-5** `observed` shall count frames pushed to the port's observation ring, and `observe_overflow` frames
shed because it was full (CG-RX-6). Both stay 0 on a port with no observer.
*Source:* `cpp` `observe_frame_`

**CG-STAT-6** With a `statistics:` block, every `log_interval` (default 60 s; 0 disables periodic logging) shall
arm a set of INFO lines. Over successive loop passes the set shall emit at most one line per pass, ports first
and routes second. Each port line shall include bus load (total/rx/tx %), `bus_err`, `err_events`, `tx_fail`,
TEC/REC and `TX ownership` (untracked completions, double-release refusals, outstanding frames, inject pool
usage and ISR inject refusals). Priority builds also include `tx_switch_drops` on each port line. The load
window is sampled at emission. A port's first line seeds that window and reports ownership only. Each route line
reports its forward pool usage. If an interval begins with lines still pending, log a WARN and restart the set.
ID-timing lines (CG-STAT-7) are paced separately, at most one per port per pass, so a pass with
`id_timings: true` can carry one statistics line plus one ID line per port.
*Acceptance:* two ports and one route emit three lines over three passes. The first interval has no load values.
One merged port message fits within 400 bytes at maximum counter widths.
*Source:* `py` `STATISTICS_SCHEMA`; `cpp` `loop`, `log_statistics_`

**CG-STAT-7** With `id_timings: true`, each port shall track up to `id_timings_max` (1–128, default 32) distinct
(ID, frame type) keys. A key gets a count and, after its second frame, a mean period. Each `log_interval` arms a
dump with at most one entry line per port per loop pass. An unfinished dump logs a WARN when the next interval
starts. A completed dump logs a WARN if the cumulative untracked frame count is nonzero.
*Acceptance:* 16 tracked IDs → 16 lines spread over ≥16 loop passes. A dump overrun → "cut short after i of n".
*Source:* `cpp` `arm_id_timings_log_`, `log_id_timings_step_`; `core` `IdTimingTable`

**CG-STAT-8** `dump_config` shall report whether the hardware filter offload of CG-RX-8 is engaged. Route
counter sensors (CG-ENT-3), `last_frame`, `on_frame`, decode subscriptions, `log_tap` and statistics each keep
it off.
*Source:* `cpp` `try_hw_filter_offload_`, `dump_config`

### Log tap (CG-LOG)

A tap ring bridges the time its consumer does not drain it:

- RX ring: time covered = `log_tap_queue_depth` ÷ RX frame rate of that one port.
- TX ring: time covered = `log_tap_tx_queue_depth` ÷ successful TX rate of that one port.

Size each depth for the longest consumer pause at the port's peak rate. Other ports do not count, because each port
has its own rings. The record ring behind them takes all ports together and is sized in
[sd_logger-spec.md](sd_logger-spec.md).

**CG-LOG-1** A port with `log_tap: true` shall allocate its RX tap ring before its node is enabled. It shall
expose the ring through `log_tap_ring()` (null on an untapped port) and mark its outbound route observed. Each
tapped port has its own ring; `log_tap_queue_depth` is one depth for all of them.
*Source:* `cpp` `start_`; `h` `log_tap_ring`

**CG-LOG-2** Every frame a tapped port retrieves shall be pushed as a 20-byte `TapRecord`: an ISR timestamp
(`esp_timer` µs, truncated to 32 bits), `can_id`, DLC, data, flags (extended, RTR, `SHED` only on the three
early gates: switch off, destination bus-off, no route TX slot) and `source` = port index. This covers
forwarded, filtered and shed frames, and frames on a route-less port even with no other consumer. An RTR record
carries the received DLC (clamped to 8) and zero data bytes.
*Acceptance:* a route-less port with only `log_tap` receives and records the frame. A frame shed with the switch
off is recorded with `SHED`. An RTR frame over stale buffer bytes is recorded with its DLC and eight zero bytes,
on the forward, shed and route-less paths.
*Source:* `core` `TapRecord`; `h` `run_rx_taps_`, `rx_taps_active_`; `cpp` `receive_into_staging_`

**CG-LOG-3** With `log_tap_tx: true`, each *successful* TX completion on the port shall be pushed to a separate
SPSC ring (depth `log_tap_tx_queue_depth`) with the `TX` flag. RTR records carry no data. A failed completion
shall not be tapped.
*Acceptance:* a failed TX → no tap record, `tx_fail` += 1. A successful TX → one `TX` record.
*Source:* `cpp` `handle_tx_done_isr`; `h` `log_tap_tx_ring`

**CG-LOG-4** A full tap ring shall drop the new record, never block the ISR, and count the drop in
`log_tap_dropped()` (RX and TX summed). Accepted records shall be counted per ring (`log_tap_rx_accepted()`,
`log_tap_tx_accepted()`). `log_tap_high_water()` is the largest RX + TX fill since boot that the consumer
sampled with `sample_log_tap_fill()` before draining. Each ring has one consumer task. That consumer shall
`commit()` a record only after it has stored it elsewhere (CG-ISR-9), so its own back-pressure leaves records in
the tap ring and loss shows only as `log_tap_dropped()`.
*Acceptance:* a ring of depth N with N+k pushes and no drain → accepted N, dropped k, and the first N records in
order.
*Source:* `core` `ObserveRing`; `h` `run_rx_taps_`, `log_tap_dropped`, `sample_log_tap_fill`,
`log_tap_high_water`; `cpp` `handle_tx_done_isr`

## 7. Traceability

Python tests are relative to `tests/can_gateway/`, host tests to `tests/host/`; other paths are
repo-relative. Host tests are named as the harness prints them; `.inc` cases run in the glue binary named in
brackets. An empty *Gap* means the tests assert the whole rule or its acceptance criterion.

| ID | Tests | Gap |
|---|---|---|
| CG-ISR-1 | `test_runtime_contracts.py::test_runtime_codegen_emits_cache_safety_and_route_pool_size`, `::test_isr_entrypoints_and_reachable_helpers_have_iram_annotations`; `tests/isr_flash_calls/test_isr_flash_calls.py::test_flash_call_graph`; `.github/workflows/ci.yml` (Compile bench image → Check bench ELF for ISR flash calls) | **bench**: forwarding through an OTA write without a cache panic |
| CG-ISR-2 | `test_runtime_contracts.py::test_isr_bodies_do_not_log_allocate_block_or_lock_and_shims_return_yield` |  |
| CG-ISR-3 | `test_glue_gateway_port.cpp: gateway_state_isr_defers_bus_off_and_recovery_effects_to_loop`; `test_runtime_contracts.py::test_isr_bodies_do_not_log_allocate_block_or_lock_and_shims_return_yield` |  |
| CG-ISR-4 | `test_glue_gateway_rx.cpp: gateway_route_less_statistics_only_receives`, `gateway_route_less_snapshot_only_receives`, `gateway_route_less_observe_only_receives`, `gateway_route_less_log_tap_only_receives`, `gateway_route_less_hook_only_receives`, `gateway_route_less_without_consumers_discards`; `test_log_tap.py::test_rx_isr_no_route_branch_consults_the_tap_ring`; `test_isr_hook.py::test_hook_arms_a_route_less_port` |  |
| CG-ISR-5 | `test_isr_hook.py::test_isr_hook_is_fully_conditional_and_first_rx_tap`; `test_glue_gateway_forward.cpp: gateway_forward_taps_see_wire_before_patch_and_filter`, `gateway_forward_shed_gates_are_ordered_and_keep_all_rx_taps`; the six `gateway_route_less_*` cases above | **host**: no SHED on filtered, late `tx_full` and route-less records |
| CG-ISR-6 | `test_glue_gateway_forward.cpp: gateway_forward_shed_gates_are_ordered_and_keep_all_rx_taps` |  |
| CG-ISR-7 | `test_rules.cpp: patch_process_frame_leaves_dlc_out_of_scope`; `test_glue_gateway_forward.cpp: gateway_forward_normalizes_data_dlc_but_preserves_rtr_dlc`, `gateway_forward_shed_gates_are_ordered_and_keep_all_rx_taps`, `gateway_forward_refusal_filter_and_failed_retrieve_release_slot`, `gateway_forward_taps_see_wire_before_patch_and_filter`, `gateway_forward_and_inject_share_destination_admission_limit`, `gateway_forward_full_destination_keeps_rx_consumers` |  |
| CG-ISR-8 | `gateway_hal_test.inc: v2_untracked_completion_refuses_release_and_counts` [glue_gateway_hal_v2], `hal_forward_completion_returns_only_its_original_route_slot`, `hal_completion_checks_original_owner_before_pool_release` [both glue_gateway_hal_v1/v2]; `test_tap.cpp: tap_rx_and_tx_producers_keep_records_intact_in_their_own_spsc_rings`; `test_glue_gateway_forward.cpp: gateway_tx_done_taps_success_only` |  |
| CG-ISR-9 | `test_observe.cpp: observe_ring_overflow_sheds_the_newest_and_keeps_content`, `observe_ring_peek_leaves_the_record_until_commit`, `observe_ring_preserves_arrival_order`; `test_tap.cpp: tap_ring_sheds_newest_when_full`, `tap_ring_spsc_survives_a_real_thread`; `test_ring_wrap.cpp: observe_ring_depth48_threaded_rollover`; `test_snapshot.cpp: snapshot_ring_overwrites_the_oldest_and_counts_the_misses`; `test_glue_gateway_forward.cpp: gateway_observe_membership_padding_and_overflow_are_applied_in_isr` |  |
| CG-ISR-10 | `test_isr_hook.py::test_isr_hook_is_fully_conditional_and_first_rx_tap`, `::test_hook_arms_a_route_less_port`; `test_glue_gateway_port.cpp: gateway_hook_disables_offload_for_route_rejected_id`; `test_glue_gateway_rx.cpp: gateway_route_less_hook_only_receives`; `test_glue_gateway_forward.cpp: gateway_hook_inject_is_refused_with_loop_task_handle` |  |
| CG-ISR-11 | `gateway_hal_test.inc: v2_loop_and_batch_callbacks_overlap_on_real_threads` [glue_gateway_hal_v2] (exclusion modeled by a mutex) | **bench**: both ports' interrupts on the loop task's core at one priority (the host test models the exclusion with a mutex) |
| CG-ISR-12 | `test_idle_notify.cpp`, `test_idle_notify.py`, bench ELF ISR call graph | **bench**: suppression on hardware |
| CG-RX-1 | `test_glue_gateway_rx.cpp: gateway_subscribe_after_start_is_refused` |  |
| CG-RX-2 | `test_glue_gateway_rx.cpp: gateway_subscribe_after_start_is_refused`, `gateway_observed_forwarding_start_marks_route_and_disables_offload` |  |
| CG-RX-3 | `test_observe.cpp: subscribed_set_keys_separate_standard_and_extended`, `subscribed_set_deduplicates_and_stays_searchable`, `subscribed_set_reports_full_only_for_new_keys`, `subscribed_set_handles_the_extreme_ids`, `subscribed_set_empty_contains_nothing`, `subscriber_matches_respects_frame_type`; `test_glue_gateway_forward.cpp: gateway_observe_membership_padding_and_overflow_are_applied_in_isr`, `gateway_observe_setup_warns_for_surplus_and_never_dispatches_it` |  |
| CG-RX-4 | `test_observe.cpp: observe_ring_round_trips_every_field`; `test_glue_gateway_forward.cpp: gateway_observe_membership_padding_and_overflow_are_applied_in_isr`, `gateway_rtr_observation_and_log_tap_carry_no_stale_bytes` |  |
| CG-RX-5 | `test_observe.cpp: dispatch_delivers_in_registration_order_to_matching_subscribers`, `dispatch_to_no_subscribers_is_a_no_op`, `observe_ring_preserves_arrival_order`; `test_glue_gateway_rx.cpp: gateway_subscribe_after_start_is_refused` (drain delivers); `test_glue_gateway_forward.cpp: gateway_observe_drain_is_bounded_in_frames_and_preserves_order` |  |
| CG-RX-6 | `test_observe.cpp: observe_ring_overflow_sheds_the_newest_and_keeps_content`; `test_single_bus.py::test_v23_max_frames_per_loop_defaults_to_depth`; `test_glue_gateway_forward.cpp: gateway_observe_membership_padding_and_overflow_are_applied_in_isr` |  |
| CG-RX-7 | `test_glue_gateway_forward.cpp: gateway_forward_shed_gates_are_ordered_and_keep_all_rx_taps`, `gateway_forward_full_destination_keeps_rx_consumers` |  |
| CG-RX-8 | `test_glue_gateway_port.cpp: gateway_hook_disables_offload_for_route_rejected_id`; `test_glue_gateway_port.cpp: gateway_offload_each_runtime_disqualifier_blocks_filter`; `test_glue_gateway_forward.cpp: gateway_statistics_build_never_offloads_a_filter`; `test_glue_gateway_rx.cpp: gateway_observed_forwarding_start_marks_route_and_disables_offload` |  |
| CG-RX-9 | `test_glue_gateway_forward.cpp: gateway_observe_wakes_the_loop_once_per_drain_and_rearms_a_bounded_drain` |  |
| CG-RX-10 | `gateway_observe_test.inc: gateway_observe_timestamps_shares_rx_time_with_tap_and_stamps_only_consumed_frames` [glue_gateway_priority_v1/v2]; `test_observe.cpp` (compile-time absence and size); `test_on_frame.py` | **bench**: ISR timestamps and tap agreement on the wire |
| CG-TX-1 | `tests/docs/test_architecture.py::test_tx_matrix_covers_every_action`; `test_runtime_contracts.py::test_transmit_has_one_gateway_choke_point` | The cyclic entry through `inject_task_` is checked by reading only. |
| CG-TX-2 | `test_glue_gateway_port.cpp: gateway_start_failure_persists_reason_and_never_wires_routes`, `gateway_inject_refused_before_running`; `test_glue_gateway_port_v2.cpp: gateway_v2_later_port_failure_leaves_a_waiting_port_untouched` |  |
| CG-TX-3 | `test_rules.cpp: rules_first_match_wins_accept_before_drop`, `rules_first_match_wins_drop_before_accept`, `rules_standard_rule_never_matches_extended_frame`, `rules_extended_rule_never_matches_standard_frame`, `rules_no_match_honours_default_action`, `rules_drop_rule_skips_its_patch`, `patch_and_or_applied_below_dlc_only`, `patch_rtr_frame_gets_new_id_but_keeps_payload`, `patch_process_frame_leaves_dlc_out_of_scope`; `test_e2e.cpp: e2e_process_frame_patches_and_repairs`, `e2e_short_frame_is_left_alone` |  |
| CG-TX-4 | `test_patch.cpp: banks_flip_is_atomic_old_visible_until_commit`, `banks_reader_never_aliases_the_staging_bank`; `test_glue_gateway_patch.cpp: rule_patch_changes_are_invisible_until_commit`, `rule_patch_drives_a_live_rule_through_process_frame`, `rule_patch_set_signal_disable_restores_pass_through`, `rule_patch_set_signal_cannot_leave_the_declared_bits`, `rule_patch_foreign_writer_is_refused_while_loop_reads`, `rule_patch_foreign_commit_cannot_publish_loop_stage`, `rule_patch_isr_with_loop_handle_cannot_stage_or_commit` | **bench**: writer refusal on hardware |
| CG-TX-5 | `test_glue_gateway_port.cpp: gateway_inject_header_masks_clamps_and_zeroes_rtr_payload` |  |
| CG-TX-6 | `test_glue_gateway_port.cpp: gateway_inject_switch_rechecked_in_critical_section`, `gateway_admission_counts_mounted_and_queued_together`, `gateway_inject_driver_refusal_logs_driver_not_queue`; `test_glue_gateway_port.cpp: gateway_inject_bus_off_rechecked_inside_critical_section` |  |
| CG-TX-7 | `test_glue_gateway_port.cpp: gateway_admission_counts_mounted_and_queued_together`; `test_variants.py::test_c5_batch_does_not_inflate_total_admission_or_pool_sizing`; `test_glue_gateway_forward.cpp: gateway_forward_and_inject_share_destination_admission_limit` |  |
| CG-TX-8 | `test_slot_sizing.py::test_default_queue_keeps_the_historic_floor`, `::test_tiny_queue_falls_back_to_the_minimum`, `::test_pool_follows_the_deepest_tx_queue`, `::test_cyclic_sends_still_raise_the_floor`, `::test_deepest_queue_wins_over_cyclic_count`; `test_slots.cpp: slot_pool_acquires_every_slot_then_reports_exhaustion`; `test_runtime_contracts.py::test_runtime_codegen_emits_cache_safety_and_route_pool_size` |  |
| CG-TX-9 | `gateway_hal_test.inc: hal_forward_completion_returns_only_its_original_route_slot`, `hal_completion_checks_original_owner_before_pool_release`, `hal_completion_refuses_foreign_route_destination` [glue_gateway_hal_v1/v2]; `test_slots.cpp: slot_pool_double_release_frees_a_slot_only_once` |  |
| CG-TX-10 | `gateway_hal_test.inc: v2_recovery_replay_keeps_payload_and_drains_pool` [glue_gateway_hal_v2], `v1_bus_off_reclaims_one_and_lazy_completion_self_heals` [glue_gateway_hal_v1]; `test_glue_gateway_port.cpp: gateway_start_config_preserves_retry_and_controller_modes` |  |
| CG-TX-11 | `gateway_hal_test.inc: v1_bus_off_reclaims_one_and_lazy_completion_self_heals`, `v1_eager_reclaim_checks_pool_owner_before_pop` [glue_gateway_hal_v1], `v2_bus_off_mounted_batch_and_queued`, `v2_completion_before_loop_reclaim_thread`, `v2_completion_after_loop_reclaim_thread`, `v2_out_of_order_batch_preserves_other_driver_owners` [glue_gateway_hal_v2]; `test_slots.cpp: tracker_reclaims_each_orphan_exactly_once`, `tracker_reclaim_head_then_complete_never_double_releases`; `test_slots_v2.cpp: v2_tracker_all_batch_orders_keep_other_owners`; `gateway_priority_test.inc: gateway_bus_off_reported_head_keeps_queued_slots_owned` | **bench**: `busoff-vic-purple` |
| CG-TX-12 | `test_glue_gateway_senders.cpp: gateway_cyclic_cadence_tracks_phase_with_jitter`, `gateway_cyclic_refused_ticks_and_stall_do_not_burst_or_retry`, `gateway_cyclic_disabled_setup_and_stop_leave_no_timer`, `gateway_cyclic_retries_backpressure_once_then_keeps_phase`, `gateway_cyclic_retries_at_most_once_per_ms_until_next_period`, `gateway_cyclic_stop_inside_inject_cancels_the_executing_timeout`, `gateway_cyclic_restart_inside_inject_leaves_only_the_restart_timer`, `gateway_cyclic_failed_gateway_does_not_send_or_rearm` |  |
| CG-TX-13 | `test_glue_gateway_senders.cpp: gateway_send_action_calls_inject_once_with_id_and_data` (continuation is structural: void `play`; synchronous automation adapter) |  |
| CG-TX-14 | `test_glue_gateway_port.cpp: gateway_tx_state_listen_only_ignores_switch` (inject refused both ways); `test_glue_gateway_port.cpp: gateway_start_config_preserves_retry_and_controller_modes` |  |
| CG-TX-15 | `gateway_priority_test.inc` (both HAL builds); `test_runtime_contracts.py`; `tests/hil/test_rig_v2.py::test_ring_uses_priority_on_every_transmitting_port` | **bench**: priority order on the wire |
| CG-TX-16 | `gateway_priority_test.inc: gateway_bus_off_hidden_second_priority`, `gateway_bus_off_hidden_second_fifo`, `gateway_bus_off_hidden_three_in_a_row`, `gateway_bus_off_hidden_does_not_mute_a_one_deep_fifo`, `gateway_bus_off_recovery_between_two_passes_keeps_the_new_frame`, `gateway_bus_off_interrupts_race_the_loop_thread` [glue_gateway_priority_v1/v2]; `test_runtime_contracts.py::test_v1_recovery_starts_only_past_the_orphan_reclaim` | **bench**: `busoff-rx-cyan` |
| CG-TX-17 | `gateway_observe_test.inc: gateway_observe_tx_delivers_priority_completions_in_loop_with_shared_time`, `gateway_observe_tx_skips_failed_flushed_and_untracked_completions`, `gateway_observe_tx_reports_fifo_driver_completion_order` [glue_gateway_priority_v1/v2] | **bench**: successful TX timestamps and provenance during recovery |
| CG-TX-18 | `gateway_observe_test.inc: gateway_observe_tx_is_pre_setup_only_and_keeps_offload`, `gateway_observe_tx_setup_reports_internal_allocation_failure`, `gateway_observe_tx_drops_newest_and_rearms_a_bounded_drain`, `gateway_observe_tx_spsc_delivers_intact_records_from_a_thread` [glue_gateway_priority_v1/v2] | **bench**: cache-off TX completion and loop wake |
| CG-HLT-1 | `test_port_health.cpp: port_health_mapping`; `test_glue_gateway_port.cpp: gateway_health_follows_setup_and_bus_off`, `gateway_start_failure_persists_reason_and_never_wires_routes` |  |
| CG-HLT-2 | `test_tx_gate.cpp: tx_state_mapping`, `port_tx_state_listen_only_ignores_switch`; `test_glue_gateway_port.cpp: gateway_tx_state_follows_switch_health_unchanged`, `gateway_tx_state_listen_only_ignores_switch`, `gateway_inject_null_switch_is_off` |  |
| CG-HLT-3 | `test_port_health.cpp: health_watch_initial_up_no_edge`, `health_watch_one_edge_per_transition`, `health_watch_down_to_down_no_edge`; `test_tx_gate.cpp: health_watch_tx_off_edges` |  |
| CG-HLT-4 | `test_glue_gateway_port.cpp: gateway_bus_off_initial_state_and_recovery_are_published`; `test_glue_gateway_port.cpp: gateway_state_isr_defers_bus_off_and_recovery_effects_to_loop`; `gateway_priority_test.inc: gateway_bus_off_hidden_second_priority`, `gateway_bus_off_hidden_three_in_a_row` |  |
| CG-HLT-5 | `test_glue_gateway_port.cpp: gateway_bus_off_initial_state_and_recovery_are_published`, `gateway_state_isr_defers_bus_off_and_recovery_effects_to_loop`, `gateway_recovers_once_via_warning_or_passive` | **bench**: recovery through WARNING/PASSIVE |
| CG-HLT-6 | `test_backoff.cpp: backoff_constants_match_the_documented_schedule`, `backoff_doubles_then_saturates_at_the_cap`, `backoff_should_attempt_fires_exactly_once`, `backoff_stable_tick_resets_only_after_the_full_window`, `backoff_bus_off_inside_the_window_voids_the_measurement`, `backoff_full_dead_bus_settles_at_the_cap`, `backoff_due_time_is_millis_wrap_safe`, `backoff_stable_window_is_millis_wrap_safe`; `test_glue_gateway_port.cpp: gateway_loop_attempts_recovery_only_when_bus_off_and_due` |  |
| CG-HLT-7 | `test_glue_gateway_port.cpp: gateway_bus_off_initial_state_and_recovery_are_published` |  |
| CG-HLT-8 | `test_glue_gateway_port.cpp: gateway_inject_refused_before_running`, `gateway_health_follows_setup_and_bus_off`, `gateway_inject_before_start_reports_wrong_task_after_start_not_running` |  |
| CG-HLT-9 | `test_glue_transport_runtime.cpp: isotp_port_down_aborts_tx_once_and_refuses_send`, `isotp_switch_off_cause_once_per_transition`, `isotp_listen_only_port_unaffected_by_switch_as_is`, `isotp_healthy_no_health_lines`, `ccp_port_down_fails_in_flight_once`, `ccp_switch_off_cause_once_per_transition`, `ccp_healthy_no_health_lines`; `test_glue_uds_hub.cpp: uds_hub_port_down_refuses_actions_and_drops_queue_no_replay`, `uds_hub_switch_off_cause_once_per_transition`; `test_glue_sd_logger.cpp: sd_tap_port_down_logged_once_per_transition`, `sd_tap_ignores_switch`, `sd_tap_healthy_no_health_lines`; `test_port_health.cpp: port_health_notifier_tells_listeners_edges_only_and_ignores_overflow`; `test_glue_gateway_statistics.cpp: gateway_loop_reports_port_health_edges_to_listeners` |  |
| CG-HLT-10 | `test_glue_gateway_port_v2.cpp: gateway_v2_stuck_rxd_at_boot_waits_and_leaves_the_other_port_running`, `gateway_v2_released_rxd_starts_the_port_from_the_loop`, `gateway_v2_all_ports_stuck_then_released_one_by_one`, `gateway_v2_saturated_healthy_bus_is_never_taken_for_stuck`, `gateway_v2_rxd_fault_during_the_enable_cannot_block`, `gateway_v2_later_port_failure_leaves_a_waiting_port_untouched` | **bench**: `rxd-boot-yellow.yaml`, RXD dominant at boot |
| CG-HLT-11 | `test_glue_gateway_esp32_recovery.cpp: esp32_rec_risen_before_the_recovery_does_not_block_it`, `esp32_rec_risen_during_the_recovery_restarts_it_in_full`, `esp32_running_recovery_is_not_restarted`, `esp32_finished_recovery_keeps_its_interrupt`; `test_runtime_contracts.py::test_rec_clear_is_esp32_only_and_inside_the_recovery_step` | **bench**: `busoff-rx-purple`, mode Q |
| CG-HLT-12 | `test_glue_gateway_esp32_recovery.cpp: esp32_bus_off_lost_to_passive_takes_the_full_recovery`, `esp32_bus_off_lost_to_active_takes_the_full_recovery`, `esp32_bus_off_lost_during_the_recovery_waits_for_the_next_attempt`, `esp32_bus_off_lost_to_active_during_the_recovery_is_restarted`, `esp32_bus_off_lost_without_a_report_is_restarted_by_the_next_attempt`; `test_runtime_contracts.py::test_isr_bodies_do_not_log_allocate_block_or_lock_and_shims_return_yield` | **bench**: `busoff_check.py` `errata-purple` |
| CG-HLT-13 | `test_glue_gateway_port.cpp: gateway_bus_off_initial_state_and_recovery_are_published`; `test_glue_gateway_port_v2.cpp: gateway_v2_stuck_rxd_at_boot_waits_and_leaves_the_other_port_running`, `gateway_v2_released_rxd_starts_the_port_from_the_loop`, `gateway_v2_later_port_failure_leaves_a_waiting_port_untouched`, `gateway_v2_enable_failure_switches_the_controller_off_and_is_retried` |  |
| CG-GATE-1 | `test_glue_gateway_port.cpp: gateway_inject_rejects_other_task_before_touching_tracker` (inject admitted with no switch write); `test_glue_gateway_diagnostics.cpp: gateway_diagnostics_real_gateway_default_is_enabled` |  |
| CG-GATE-2 | `test_glue_gateway_switch.cpp: gateway_switch_restore_preserves_physical_forwarding`, `gateway_switch_restore_modes_follow_stock_semantics`, `gateway_switch_setup_priority_precedes_gateway` |  |
| CG-GATE-3 | `test_glue_gateway_port.cpp: gateway_inject_refused_while_switch_off`, `gateway_inject_switch_rechecked_in_critical_section`, `gateway_inject_switch_off_refused_before_slot_acquisition`; `test_glue_gateway_forward.cpp: gateway_forward_shed_gates_are_ordered_and_keep_all_rx_taps` | **bench**: no frame on the wire beyond the admitted residue after switch-off, under traffic |
| CG-GATE-4 | `test_glue_gateway_switch.cpp: gateway_switch_logs_once_per_write` |  |
| CG-GATE-5 | `test_tx_gate.cpp: inject_gate_order`; `test_glue_gateway_port.cpp: gateway_inject_rejects_other_task_before_touching_tracker`, `gateway_inject_refused_before_running`, `gateway_inject_switch_off_refused_before_slot_acquisition`, `gateway_inject_null_switch_is_off`, `gateway_tx_state_listen_only_ignores_switch` |  |
| CG-GATE-6 | `test_glue_gateway_port.cpp: gateway_inject_rejects_other_task_before_touching_tracker`; `test_glue_gateway_forward.cpp: gateway_hook_inject_is_refused_with_loop_task_handle`; `test_glue_gateway_statistics.cpp: gateway_statistics_periodic_lines_seed_and_interval` | **bench**: ISR refusal on hardware |
| CG-GATE-7 | `test_tx_gate.cpp: inject_refusal_strings_stable`; `test_glue_gateway_port.cpp: gateway_inject_refused_while_switch_off`, `gateway_inject_switch_off_debug_does_not_mask_warn`, `gateway_inject_warn_does_not_mask_switch_off_debug`, `gateway_inject_switch_off_debug_does_not_mask_cannot_transmit`; `test_glue_gateway_forward.cpp: gateway_hook_inject_is_refused_with_loop_task_handle` |  |
| CG-V1 | `test_gateway_schema.py::test_v01_route_from_equals_to_rejected`, `::test_v01_route_to_undeclared_port_rejected`, `::test_v01_duplicate_direction_rejected`, `::test_v01_bidirectional_routes_accepted` |  |
| CG-V2 | `test_gateway_schema.py::test_v02_standard_id_bounds`, `::test_v02_extended_id_bounds`, `::test_v02_modify_id_checked_against_output_type`, `::test_v02_demotion_to_standard_requires_explicit_id`, `::test_v02_type_change_on_masked_rule_requires_explicit_id` |  |
| CG-V3 | `test_gateway_schema.py::test_v03_mask_defaults_and_bounds` |  |
| CG-V4 | `test_gateway_schema.py::test_v04_id_bits_outside_mask_rejected` |  |
| CG-V5 | `test_gateway_schema.py::test_v05_modify_with_drop_rejected` |  |
| CG-V6 | `test_gateway_schema.py::test_v06_patch_bytes_accepted`, `::test_v06_patch_byte_bounds_rejected`, `::test_v06_duplicate_patch_index_rejected` |  |
| CG-V7 | `test_gateway_schema.py::test_v07_route_to_listen_only_rejected`; `test_on_frame.py::test_on_frame_on_a_listen_only_port_accepted` |  |
| CG-V8 | `test_entities.py::test_v08_route_and_port_id_together_rejected`, `::test_v08_neither_route_nor_port_id_rejected`, `::test_v08_kind_mismatch_rejected`, `::test_v08_no_subsensor_rejected`, `::test_v08_second_switch_instance_rejected`; `test_single_bus.py::test_tx_switch_drops_on_fifo_port_rejected`, `::test_tx_switch_drops_on_priority_port_accepted` |  |
| CG-V9 | `test_gateway_schema.py::test_v09_bit_rate_accepted`, `::test_v09_bit_rate_rejected` |  |
| CG-V10 | `test_actions.py::test_v10_declared_byte_accepted`, `::test_v10_undeclared_byte_rejected`, `::test_v10_can_id_only_when_declared`, `::test_v10_can_id_outside_output_frame_type_rejected`, `::test_v10_unknown_rule_rejected`, `::test_v10_empty_action_rejected`, `::test_set_patch_rejects_more_than_eight_entries`, `::test_set_patch_rejects_duplicate_indices` |  |
| CG-V11 | `test_actions.py::test_v11_nine_bytes_rejected`, `::test_v11_rtr_with_data_rejected`, `::test_v11_standard_id_bound_rejected`, `::test_v11_inject_on_listen_only_rejected`; `test_send.py::test_send_string_payload_too_long_rejected`, `::test_v22_send_on_listen_only_rejected` |  |
| CG-V12 | `test_gateway_schema.py::test_v12_self_test_and_listen_only_exclusive`, `::test_v12_loopback_not_offered` |  |
| CG-V15 | `test_gateway_schema.py::test_v15_rule_id_requires_modify` |  |
| CG-V16 | `test_cyclic.py::test_cyclic_rtr_with_data_rejected`, `::test_cyclic_standard_id_bound_rejected`, `::test_cyclic_nine_bytes_rejected` |  |
| CG-V17 | `test_single_bus.py::test_v17_zero_ports_rejected`, `::test_v17_three_ports_rejected`; `test_gateway_schema.py::test_v01_three_ports_rejected` (the same case under a historical name); `test_variants.py::test_two_ports_rejected_on_single_controller_chips`, `::test_rejection_names_the_variant_not_a_generic_error`, `::test_p4_is_capped_by_the_component_not_the_silicon` |  |
| CG-V18 | `test_single_bus.py::test_v18_single_port_with_route_rejected`, `::test_v18_two_ports_no_routes_accepted`; `test_gateway_schema.py::test_v18_explicit_empty_routes_rejected` |  |
| CG-V19 | `test_decode.py::test_v19_can_id_fits_frame_type` |  |
| CG-V20 | `test_decode.py::test_v20_byte_signal_past_frame_rejected`, `::test_v20_byte_signal_over_32_bits_rejected`, `::test_v20_bit_signal_past_frame_rejected`, `::test_v20_both_forms_rejected`, `::test_v20_no_position_rejected`, `::test_v20_partial_byte_form_rejected`, `::test_v20_motorola_past_byte_7_rejected`, `::test_v20_motorola_32_bits_accepted` |  |
| CG-V21 | `test_single_bus.py::test_v21_switch_on_all_listen_only_rejected`, `::test_v21_switch_on_mixed_ports_without_routes_accepted` |  |
| CG-V22 | `test_send.py::test_v22_omitted_port_resolves_on_single_bus`, `::test_v22_omitted_port_two_ports_rejected` |  |
| CG-V23 | `test_single_bus.py::test_v23_max_frames_per_loop_defaults_to_depth`, `::test_v23_max_frames_per_loop_over_depth_rejected` |  |
| CG-V24 | `test_single_bus.py::test_v24_bus_load_on_pure_destination_rejected`, `::test_v24_bus_load_on_single_bus_port_accepted`, `::test_v24_bus_load_on_route_source_accepted`; `test_statistics.py::test_bus_load_requires_route_source_port` |  |
| CG-V25 | `test_decode.py::test_v25_text_map_duplicate_keys_rejected`, `::test_v25_text_map_normalized_duplicate_keys_rejected`; `test_spec_gaps.py::test_v25_text_map_requires_nonempty_mapping` |  |
| CG-V26 | `test_actions.py::test_v26_inject_alias_warns_deprecated`, `::test_v26_send_does_not_warn`, `::test_v26_inject_alias_warning_is_deduped`, `::test_v26_inject_alias_still_validates`, `::test_v26_inject_alias_still_generates_code` |  |
| CG-V27 | `test_variants.py::test_v27_c5_accepted_by_default_with_two_ports`, `::test_v27_accepting_the_c5_changes_no_transmit_default`, `::test_v27_variant_without_bench_evidence_rejected`, `::test_v27_table_is_exactly_the_accepted_variants`, `::test_v27_removed_option_says_delete_the_line`; `tests/components/can_gateway/test.esp32-c5-idf.yaml` (compile); `busoff_check.py` rows `c5-can1`, `c5-can2` (HIL) |  |
| CG-V28 | `test_log_tap.py::test_log_tap_defaults_off`, `::test_define_emitted_exactly_when_a_port_taps` |  |
| CG-V29 | `test_decode.py::test_v29_sna_wider_than_a_bit_signal_rejected`, `::test_v29_sna_wider_than_a_byte_signal_rejected`, `::test_v29_sna_all_ones_never_needs_a_width_check`, `::test_v29_sna_bad_literal_rejected`, `::test_v29_sna_negative_rejected`, `::test_v29_sna_boolean_rejected` |  |
| CG-V32 | `test_signal_patch.py::test_v32_value_wider_than_field_rejected`, `::test_v32_motorola_past_byte_7_rejected`, `::test_v32_intel_past_bit_63_rejected`, `::test_v32_signal_defaults_to_intel` |  |
| CG-V33 | `test_signal_patch.py::test_v33_e2e_defaults`, `::test_v33_crc_inside_range_rejected`, `::test_v33_crc_byte_0_needs_range`, `::test_v33_crc_first_byte_explicit_accepted`; `test_spec_gaps.py::test_v33_reversed_crc_range_rejected` |  |
| CG-V34 | `test_signal_patch.py::test_v34_signal_overlapping_data_rejected`, `::test_v34_signals_overlapping_each_other_rejected`, `::test_v34_adjacent_signals_accepted` |  |
| CG-V35 | `test_signal_patch.py::test_v35_patched_crc_byte_rejected`, `::test_v35_e2e_without_payload_patch_rejected` |  |
| CG-V36 | `test_signal_patch.py::test_v36_valueless_signal_needs_rule_id`, `::test_v36_valueless_signal_with_id_accepted` |  |
| CG-V37 | `test_signal_patch.py::test_v37_set_signal_defaults`, `::test_v37_zero_factor_rejected`, `::test_v37_field_outside_frame_rejected` |  |
| CG-V38 | `test_signal_patch.py::test_v38_declared_field_accepted`, `::test_v38_undeclared_field_rejected`, `::test_v38_unknown_rule_rejected` |  |
| CG-V39 | `test_spec_gaps.py::test_v39_modify_requires_payload_or_id` |  |
| CG-V40 | `test_gateway_schema.py::test_route_filters_max_accepted`, `::test_route_filters_over_max_rejected`, `::test_route_filters_empty_rejected` |  |
| CG-V41 | `test_log_tap.py::test_log_tap_tx_rejected_without_log_tap`, `::test_log_tap_tx_accepted_with_log_tap` |  |
| CG-V42 | `test_cyclic.py::test_cyclic_undeclared_port_rejected`, `::test_cyclic_listen_only_port_rejected`, `::test_cyclic_interval_zero_rejected`, `::test_cyclic_count_capped`, `::test_set_cyclic_data_nine_bytes_rejected`; `test_spec_gaps.py::test_v42_cyclic_enabled_by_default`; `test_cyclic.py::test_cyclic_bus_load_warning_is_per_port` |  |
| CG-V43 | `test_variants.py::test_variant_without_twai_rejected`; `test_spec_gaps.py::test_v43_framework_rejected`, `test_spec_gaps.py::test_v43_esp32_can_conflict` |  |
| CG-V44 | `test_on_frame.py::test_on_frame_on_a_listen_only_port_accepted`; `test_spec_gaps.py::test_v44_listen_only_default` | **bench**: a listen-only port never ACKs (a lone sender gets no ACK) |
| CG-V45 | `tests/isotp/test_schema.py::test_send_on_listen_only_port_rejected`, `::test_passive_instance_on_listen_only_port_accepted`; `tests/uds/test_tx_gates.py::test_polled_binding_on_listen_only_transport_rejected`, `::test_request_actions_on_listen_only_transport_rejected`; `tests/ccp/test_schema.py::test_tx_action_on_listen_only_port_rejected`, `::test_passive_hub_on_listen_only_port_accepted` |  |
| CG-V46 | `test_log_tap.py::test_log_tap_tx_queue_depth_defaults_and_accepts_a_small_ring`, `::test_log_tap_tx_queue_depth_rejects_an_unsafe_or_unbounded_size`; `test_variants.py::test_temporary_bench_hal_opt_in_accepts_without_changing_defaults` (tx_queue_depth 8); `test_spec_gaps.py::test_v46_scalar_defaults_and_bounds`, `test_spec_gaps.py::test_v46_log_tap_depth_default_follows_psram`, `test_spec_gaps.py::test_v46_port_flag_defaults` |  |
| CG-V47 | `test_slot_sizing.py::test_default_queue_keeps_the_historic_floor`, `::test_tiny_queue_falls_back_to_the_minimum`, `::test_pool_follows_the_deepest_tx_queue`, `::test_cyclic_sends_still_raise_the_floor`, `::test_deepest_queue_wins_over_cyclic_count`; `test_spec_gaps.py::test_v47_codegen_pool_defines` |  |
| CG-V48 | `test_decode.py::test_v48_128_distinct_ids_across_platforms_accepted`, `::test_v48_129th_distinct_id_rejected_naming_port_and_entity`, `::test_v48_shared_ids_do_not_consume_capacity`, `::test_v48_cap_is_per_port`, `::test_v48_long_surplus_list_is_truncated`, `::test_v48_decode_isotp_and_ccp_keys_share_the_cap`, `::test_v48_counts_a_literal_ccp_daq_read_dto_id_not_a_template`, `::test_v48_on_frame_port_is_exempt`, `::test_v48_key_shared_by_decode_and_isotp_counts_once`, `::test_v48_key_shared_across_platforms_counts_once` |  |
| CG-V49 | `test_observation.py::test_observation_options_are_gateway_booleans`, `::test_observation_codegen_gates_each_option`; `tests/components/can_gateway/test.esp32-c6-idf.yaml` (with `common.yaml`), `test.esp32-c5-idf.yaml` |  |
| CG-ENT-1 | `test_decode.py::test_byte_aligned_accepted`, `::test_binary_sensor_bit_accepted`, `::test_text_sensor_map_accepted`; `test_entities.py::test_v08_route_counters_accepted`, `::test_v08_bus_off_binary_sensor_accepted`, `::test_v08_last_frame_text_sensor_accepted` |  |
| CG-ENT-2 | `test_entities.py::test_sensor_kind_order_locked`, `::test_sensor_kind_order_matches_cpp_enum`; `test_glue_gateway_diagnostics.cpp: gateway_diagnostics_hub_publishes_matching_counters` |  |
| CG-ENT-3 | `test_glue_gateway_diagnostics.cpp: gateway_diagnostics_observed_route_and_snapshot_disable_offload` |  |
| CG-ENT-4 | `test_glue_gateway_port.cpp: gateway_bus_off_initial_state_and_recovery_are_published` |  |
| CG-ENT-5 | `test_snapshot.cpp: snapshot_ring_returns_the_newest_not_the_oldest`, `snapshot_ring_second_read_without_a_push_is_false`; `test_entities.py::test_v08_last_frame_text_sensor_accepted`; `test_glue_gateway_diagnostics.cpp: gateway_diagnostics_last_frame_throttle_and_format` |  |
| CG-ENT-6 | `test_entities.py::test_switch_defaults_unchanged`; `test_glue_gateway_switch.cpp: gateway_switch_setup_priority_precedes_gateway` |  |
| CG-DEC-1 | `test_observe.cpp: subscriber_matches_respects_frame_type`, `subscribed_set_keys_separate_standard_and_extended`, `dispatch_delivers_in_registration_order_to_matching_subscribers`; `test_glue_gateway_rx.cpp: gateway_subscribe_after_start_is_refused` |  |
| CG-DEC-2 | `test_observe.cpp: subscribed_set_reports_full_only_for_new_keys`, `subscribed_set_deduplicates_and_stays_searchable`; `test_glue_gateway_diagnostics.cpp: gateway_diagnostics_subscription_overflow_warns_and_never_dispatches`, `gateway_diagnostics_subscription_overflow_on_frame_port_is_silent_and_dispatches`; `test_decode.py::test_v48_129th_distinct_id_rejected_naming_port_and_entity`, `::test_v48_decode_isotp_and_ccp_keys_share_the_cap`, `::test_v48_on_frame_port_is_exempt` |  |
| CG-DEC-3 | `test_glue_gateway_decode.cpp: gateway_decode_rtr_after_data_never_publishes`; `test_glue_gateway_decode.cpp: gateway_decode_short_frames_never_publish` |  |
| CG-DEC-4 | `test_decode.cpp: decode_bytes_little_endian_vectors`, `decode_bytes_big_endian_vectors`, `decode_bits_vectors`, `decode_bits_motorola_vectors`, `decode_bits_motorola_byte_aligned_matches_extract_bytes`, `decode_byte_aligned_and_bit_forms_agree_where_they_overlap` |  |
| CG-DEC-5 | `test_decode.cpp: decode_sign_extend_vectors`, `decode_sign_extend_composes_with_extraction` |  |
| CG-DEC-6 | `test_decode.cpp: decode_sna_all_ones_per_width`, `decode_sna_is_tested_before_sign_extension`, `decode_sna_explicit_matches_only_that_value`, `decode_sna_disabled_never_matches`; `test_glue_gateway_decode.cpp: gateway_decode_explicit_throttle_and_sna_preserved` |  |
| CG-DEC-7 | `test_glue_gateway_decode.cpp: gateway_decode_no_filters_remains_change_only`, `gateway_decode_filters_receive_steady_samples`, `gateway_decode_explicit_throttle_and_sna_preserved` |  |
| CG-DEC-8 | `test_glue_gateway_decode.cpp: gateway_decode_binary_bit_13_uses_byte_1_bit_5` |  |
| CG-DEC-9 | `test_decode.py::test_enum_map_escapes_cpp_control_characters`; `test_glue_gateway_decode.cpp: gateway_decode_text_map_and_unmapped_hex` |  |
| CG-DEC-10 | `test_glue_gateway_diagnostics.cpp: gateway_diagnostics_decode_sees_pre_patch_bytes` |  |
| CG-DEC-11 | `test_dbc2yaml.py::test_intel_signal_maps_straight_to_bit_offsets`, `::test_motorola_non_byte_aligned_uses_the_bit_level_big_form`, `::test_motorola_byte_aligned_uses_the_byte_form`, `::test_motorola_leaving_the_frame_is_refused`, `::test_sna_is_omitted_when_all_ones_is_a_real_enum_value`, `::test_generated_yaml_is_parseable_and_carries_the_geometry`, `::test_undecodable_signals_are_absent_from_the_output_not_silently_wrong`; `test_dbc2yaml.py::test_generated_yaml_passes_sensor_schema` |  |
| CG-TRG-1 | `test_on_frame.py::test_empty_on_frame_block_still_costs_observe_all`; `tests/components/can_gateway/test-sniffer.esp32-c6-idf.yaml` (compile); `test_glue_gateway_diagnostics.cpp: gateway_diagnostics_trigger_observes_route_and_drain_is_bounded` |  |
| CG-TRG-2 | `test_on_frame.py::test_on_frame_delayed_codegen_uses_owning_argument`; `test_glue_gateway_frame_data.cpp: gateway_frame_data_copy_outlives_source_and_preserves_pointer_conversion`; `test_glue_gateway_diagnostics.cpp: gateway_diagnostics_trigger_observes_route_and_drain_is_bounded`, `gateway_diagnostics_on_frame_rtr_gets_zero_data_and_keeps_dlc` |  |
| CG-TRG-3 | `test_on_frame.py::test_on_frame_on_a_listen_only_port_accepted`, `::test_on_frame_on_a_single_port_monitor_accepted`, `::test_on_frame_on_both_ports_accepted`, `::test_on_frame_at_the_component_level_rejected`, `::test_unknown_key_in_on_frame_block_rejected`, `::test_on_frame_scalar_rejected` |  |
| CG-TRG-4 | `tests/components/can_gateway/common.yaml` (`on_bus_off`, compiled via `tests/components/can_gateway/test.esp32-c6-idf.yaml`); `test_glue_gateway_diagnostics.cpp: gateway_diagnostics_bus_off_callbacks_once_per_edge` |  |
| CG-STAT-1 | `test_glue_gateway_diagnostics.cpp: gateway_diagnostics_rx_counts_each_outcome_once` |  |
| CG-STAT-2 | `test_glue_gateway_diagnostics.cpp: gateway_diagnostics_error_deltas_ignore_falls_and_count_failures`, `gateway_fifo_loss_sensors_without_statistics`; `test_glue_gateway_port.cpp: gateway_inject_driver_refusal_logs_driver_not_queue`, `gateway_inject_switch_off_debug_does_not_mask_warn`; `test_glue_gateway_statistics.cpp: gateway_switch_drop_sensor_publishes_held_losses`; `test_single_bus.py::test_tx_switch_drops_on_fifo_port_rejected` |  |
| CG-STAT-3 | `test_glue_gateway_diagnostics.cpp: gateway_diagnostics_failed_error_read_publishes_neither_gauge` |  |
| CG-STAT-4 | `test_decode.cpp: decode_frame_bit_estimate`; `test_statistics.py::test_bus_load_sensor_accepted`; `test_glue_gateway_statistics.cpp: gateway_statistics_bus_load_seeds_then_combines_rx_tx` |  |
| CG-STAT-5 | `test_observe.cpp: observe_ring_overflow_sheds_the_newest_and_keeps_content`, `observe_ring_preserves_arrival_order`; `test_glue_gateway_diagnostics.cpp: gateway_diagnostics_observation_counts_overflow_and_keeps_order` |  |
| CG-STAT-6 | `test_statistics.py::test_statistics_defaults`, `::test_statistics_log_disabled_accepted`; `test_glue_gateway_statistics.cpp: gateway_statistics_periodic_lines_seed_and_interval`, `gateway_statistics_pending_set_warns_and_restarts_at_first_port`, `gateway_statistics_merged_port_line_fits_budget_at_max_counters` |  |
| CG-STAT-7 | `test_statistics.py::test_statistics_id_timings`, `::test_statistics_id_timings_max_bounds_rejected`; `test_glue_gateway_statistics.cpp: gateway_statistics_id_mean_overflow_and_one_line_per_pass` |  |
| CG-STAT-8 | `test_glue_gateway_port.cpp: gateway_hook_disables_offload_for_route_rejected_id`; `tests/components/can_gateway/test-bridge.esp32-c6-idf.yaml` (compile, offload body); `test_glue_gateway_diagnostics.cpp: gateway_diagnostics_observed_route_and_snapshot_disable_offload`, `test_glue_gateway_statistics.cpp: gateway_statistics_build_disables_offload` |  |
| CG-LOG-1 | `test_log_tap.py::test_tap_only_port_accepted`, `::test_tap_only_single_port_accepted`, `::test_define_emitted_exactly_when_a_port_taps`; `test_glue_gateway_diagnostics.cpp: gateway_diagnostics_tap_exists_at_enable_and_observes_route` |  |
| CG-LOG-2 | `test_glue_gateway_rx.cpp: gateway_route_less_log_tap_only_receives`; `test_log_tap.py::test_rx_isr_no_route_branch_consults_the_tap_ring`; `test_tap.cpp: tap_record_is_twenty_bytes`, `tap_flags_are_distinct_bits`; `test_glue_gateway_diagnostics.cpp: gateway_diagnostics_shed_tap_flags_source_and_rx_overflow`; `test_glue_gateway_forward.cpp: gateway_rtr_observation_and_log_tap_carry_no_stale_bytes` | **host**: as CG-ISR-5 |
| CG-LOG-3 | `test_tap.cpp: tap_rx_and_tx_producers_keep_records_intact_in_their_own_spsc_rings`; `test_glue_gateway_diagnostics.cpp: gateway_diagnostics_tx_tap_success_failure_rtr_and_overflow` |  |
| CG-LOG-4 | `test_tap.cpp: tap_ring_sheds_newest_when_full`, `tap_ring_preserves_order`, `tap_ring_refills_after_drain`; `test_glue_gateway_diagnostics.cpp: gateway_diagnostics_shed_tap_flags_source_and_rx_overflow`, `test_glue_gateway_diagnostics.cpp: gateway_diagnostics_tx_tap_success_failure_rtr_and_overflow`; commit after store: `test_glue_sd_logger.cpp: sdl_tap_full_record_ring_keeps_records_until_the_writer_resumes`, `sdl_tap_both_rings_full_only_the_tap_ring_drops` |  |

## 8. Open questions

- [#79](https://github.com/kipp-ing/ESPCars/issues/79): the observation drain is bounded in frames, not in time (CG-RX-5).
- [#124](https://github.com/kipp-ing/ESPCars/issues/124): user automations run inside the drain (CG-TRG-2).

# `can_gateway` — specification v1

## 1. Status, scope, owner, change process

- **Status:** v1, pinned to the code at
  `81258f2`. Section 8 records the approved decisions.
- **Scope:** the runtime half (§3 receive, ISR and transmit; §4 health and TX gating) and the
  configuration and surface half (§5, §6) of `components/can_gateway/`. isotp, uds, ccp and
  sd_logger appear only where they consume the gateway's contract (CG-HLT-9).
- **Owner:** the spec owner role ([PLAN-robustness.md §Roles](PLAN-robustness.md#roles-espcars-session)).
- **Change process:** changes go through a PR and a review round ([PLAN §The loop](PLAN-robustness.md#the-loop-per-work-package)).
  A change to required behavior needs Jan's approval at spec time, before the engineer starts.
  A PR that changes cited code updates the cite and the §7 row in the same PR.
- **Form:** each requirement is `**CG-<AREA>-<n>**` and one normative *shall* sentence, then
  *Acceptance* (one observable criterion) and *Source*. `file:line` is relative to
  `components/` unless it names another root (the [ARCHITECTURE.md](ARCHITECTURE.md) convention).
  Usage, YAML and the safety model are in the [user guide](can_gateway-user-guide.md); this spec
  does not repeat them.

## 2. Terms and contexts

| Term | Meaning |
|---|---|
| port | one `GatewayPort` = one on-chip TWAI controller (TWAI0, TWAI1) |
| route | `from` → `to` with a rule table; at most one outbound route per port |
| forwarding | the RX ISR of the route's source sends the received frame on the destination port (TX matrix row (c)) |
| inject | `GatewayPort::inject()`, the loop-side TX entry point (rows (d)–(l)) |
| admission | a frame handed to `twai_node_transmit` and accepted; from then on the driver owns it until `on_tx_done` |
| shed | a frame rejected by an early forwarding gate: switch off, destination bus-off, or no route TX slot |
| switch | `CanGateway::enabled_`, written by `switch: platform: can_gateway` or `set_enabled()` |
| TX slot | a static `TxSlot` (driver frame + payload) held from admission to completion; route pool (forwarding) or port pool (inject) |
| outstanding | the per-port `OutstandingTracker` that mirrors the frames the driver holds (mounted + queued) |
| HAL v1 / v2 | ESP-IDF 5.5.6 TWAI HALs: v1 (C6, classic ESP32) mounts one frame; v2 (`SOC_TWAI_SUPPORT_FD`, C5) mounts a batch |

Contexts (ISR, loop, any-task, pre-setup) and their priorities are defined in
[ARCHITECTURE.md §Execution contexts](ARCHITECTURE.md#execution-contexts). Path names (a)–(n)
are the rows of [ARCHITECTURE.md §TX gate matrix](ARCHITECTURE.md#tx-gate-matrix).

## 3. Receive, ISR and transmit

### 3.1 ISR (CG-ISR)

**CG-ISR-1** The four TWAI event callbacks and their component callees on the ISR path
shall be IRAM-resident, and codegen shall set `CONFIG_TWAI_ISR_CACHE_SAFE=y`,
`CONFIG_TWAI_IO_FUNC_IN_IRAM=y`, `CONFIG_FREERTOS_PLACE_FUNCTIONS_INTO_FLASH=n` and
`CONFIG_FREERTOS_IN_IRAM=y`, so that forwarding keeps running while the flash cache is off. ISR paths shall use no
`std::atomic<bool>`. `script/isr_flash_calls.py` rejects any ISR callback in flash and any direct call from an ISR path
into flash (such as an out-of-line `std::atomic<bool>::load`) on the bench images. The guarantee holds at the
`SIZE` (-Os, default) and `PERF` (-O2) optimisation levels. At `compiler_optimization: NONE` (-O0)
libstdc++'s out-of-line `std::atomic` helpers and ESPHome core's own `wake_loop_isrsafe()` run from flash, so
an -O0 build is a debug build outside this requirement.
*Acceptance:* codegen requests all four options. The generated sdkconfig uses the FreeRTOS
option supported by its IDF version. Each component ISR body uses `IRAM_ATTR` or
`CAN_GATEWAY_CORE_INLINE`. A route forwards during an OTA write without a cache panic.
*Source:* `can_gateway/can_gateway.cpp:78-99`, `:324`, `:736`, `:855`, `:862`, `:897`, `:918`, `:931`, `:985`,
`:992`, `:997`; `can_gateway/__init__.py:1474-1495`.
*Rationale:* a cache-off panic in the forwarding ISR resets the gateway mid-route (observed on hardware, comment `:1476-1489`).

**CG-ISR-2** The component's own ISR code shall not log, allocate, block or take a lock, shall
gate TX submission before the known bus-off and queue-full driver log paths (CG-ISR-7),
and every callback shall return `false`.
*Acceptance:* no `ESP_LOG*`, `new`, `portENTER_CRITICAL` or blocking call in an ISR body; the
shims return `false`.
*Source:* `can_gateway/can_gateway.cpp:78-99`, `:736-850`, `:931-1015`.

**CG-ISR-3** The state-change ISR shall only store the new controller state in the atomic
`state_`; every reaction (log, trigger, sensor, recovery) shall run in loop context.
*Acceptance:* the handler body is one relaxed store. The loop compares the latest stored state with
the one it saw on the previous pass. It can miss intermediate states between passes.
*Source:* `can_gateway/can_gateway.cpp:992-995`, `:439-501`.

**CG-ISR-4** The RX ISR of a port without an outbound route shall retrieve the frame into the
port's staging frame and run the RX taps if any tap on the port has a consumer
(`rx_taps_active_()`: statistics compiled in, snapshot ring, observation ring, log tap ring, or
ISR hook), and otherwise leave the frame to the driver. The decision is taken per frame.
*Acceptance:* a route-less port with exactly one armed consumer retrieves and taps one frame; an
unarmed one retrieves nothing (unless statistics are compiled in).
*Source:* `can_gateway/can_gateway.cpp:737-752`, `:897-916`; `can_gateway/can_gateway.h:483-504`.

**CG-ISR-5** The RX taps shall run in this order: ISR hook (timestamp taken right before the
call), bus-load bits and per-ID timing, snapshot ring, observation ring, log tap ring. They
shall run for every retrieved frame (forwarded, filtered or shed) and before `process_frame`,
so every tap sees the wire frame before patching.
*Acceptance:* the hook is called first; a patched forwarded frame appears unpatched in the
observation and tap records; frames rejected by the three early gates (switch off, destination
bus-off, no route TX slot) carry `TAP_FLAG_SHED`, which means "dropped before forwarding was
attempted"; filtered, late `tx_full` and route-less records carry no SHED.
*Source:* `can_gateway/can_gateway.h:425-480`; `can_gateway/can_gateway.cpp:801-805`, `:918-929`.

**CG-ISR-6** On a port with an outbound route the RX ISR shall evaluate, in this order and
before retrieving the frame: switch on, destination not bus-off, a free route TX slot. The first
failing gate shall count exactly one of `disabled`, `bus_off`, `tx_full` on the route, and the
frame shall then still be retrieved and tapped if a tap is active (shed path).
*Acceptance:* with the switch off a received frame increments `disabled` only, and its
observation/tap/statistics records still appear; likewise for destination bus-off (`bus_off`)
and an exhausted pool (`tx_full`).
*Source:* `can_gateway/can_gateway.cpp:754-778`, `:918-929`.

**CG-ISR-7** After a frame is retrieved into a route slot, the RX ISR shall run the rule table;
on `DROP_FILTERED` release the slot and count `filtered`; on `FORWARD` clamp a data frame's DLC
to 8 (an RTR keeps its raw DLC), set `buffer_len` to agree, clear `trigger_time`, and admit
the frame only while the destination's driver-owned plus held frames are below
`tx_queue_depth`. A frame accepted into either queue shall count as `forwarded`; a frame
refused at admission shall release its slot and count
`tx_full`. A failed forward-path retrieve counts nothing. Every driver refusal counts as `tx_full`, whatever
its cause (full queue, node not ready); #171 kept this by decision.
*Acceptance:* `forwarded + filtered + tx_full + bus_off + disabled` equals RX events on the
source port minus failed forward-path retrieves; with the destination at its shared TX depth, the
driver is not called.
*Source:* `can_gateway/can_gateway.cpp:790-866`; `can_gateway/can_gateway.h:603-635`.
*Rationale:* a driver call that would reject logs from ISR context (busy-wait UART write, fatal in a cache-off window) — comment `can_gateway/can_gateway.cpp:825-832`.

**CG-ISR-8** The TX-done ISR shall count `tx_fail` on a failed completion; push a TX tap record
(only on success, only with `log_tap_tx`, before the slot is released); complete the frame in
the tracker; and release the slot only when the tracker's size changed, otherwise count
`untracked_completions` and `double_release_refusals` and release nothing.
*Acceptance:* an untracked completion leaves every pool bit as it was and increments both
counters; a forwarded completion frees only its own route slot.
*Source:* `can_gateway/can_gateway.cpp:931-983`; `can_gateway/can_gateway.h:579-598`.

**CG-ISR-9** Every ring fed from a TWAI ISR shall have exactly one producer, never block that
producer, and count its losses. The observation and RX log tap rings (RX ISR) and TX log tap ring
(TX-done ISR) keep arrival order and drop the newest record when full (`observe_overflow`,
`log_tap_dropped`). The snapshot ring overwrites the oldest slot and counts skipped snapshots
when the consumer reads the latest one. The consumer of a FIFO ring may `peek` the oldest record
and `commit` it later; the slot stays occupied until the commit.
*Acceptance:* a full observation or log tap ring keeps its queued records and counts one drop.
A snapshot read returns the latest record and counts the skipped ones. Real-thread SPSC tests
show no torn record.
*Source:* `can_gateway/gateway_core.h:573-647`, `:850-924`; `can_gateway/can_gateway.cpp:939-954`;
`can_gateway/can_gateway.cpp:862-894`; `can_gateway/can_gateway.h:462-476`.

**CG-ISR-10** The optional ISR hook (`USE_CAN_GATEWAY_ISR_HOOK`, emitted only by an external
consumer) shall be registered before the port starts, receive every retrieved frame including
route-rejected ones (it disables the hardware filter offload), and be IRAM-resident, bounded and
log-free. Calling `inject` from it shall be refused and counted without logging. For an RTR
frame the hook's `data` is undefined (the driver copies no bytes into the receive buffer); a hook
reads `dlc` only.
*Acceptance:* with a hook set, `try_hw_filter_offload_` programs no filter and the hook sees an
ID the route's single rule would reject; `__init__.py` never emits the define.
*Source:* `can_gateway/can_gateway.h:62-68`, `:271-278`, `:427-435`; `can_gateway/can_gateway.cpp:287-290`.
*Implementation:* `can_gateway/can_gateway.cpp:324-333` (IRAM guard; the task-context body `inject_task_` is flash-resident, `:335`); `can_gateway/can_gateway.h:268`, `:388-389`.

**CG-ISR-11** All TWAI ISRs of both ports shall run on the core of the task that ran
`CanGateway::setup()` at the one YAML `interrupt_priority`, so they never preempt each other;
loop-side mutations of TX state shared with them (tracker, orphan reclaim) shall run under
`portENTER_CRITICAL(&mux_)`.
*Acceptance:* inject and the bus-off reclaim enter `mux_` before touching `outstanding_`; both
ports' interrupts are allocated from `setup()` with one priority.
*Source:* `can_gateway/can_gateway.cpp:177-184`, `:229-235`, `:476-489`, `:398-408`; `can_gateway/gateway_core.h:365-368`, `:432-433`.

**CG-ISR-12** On single-core TWAI-capable ESP32 variants with ESP-IDF 5.5.x, can_gateway shall suppress the
driver's deferred BIT0 set for its own node's TX-idle event group (TX drain or empty bus-off
recovery). Capture shall be scoped to the node creation task. After successful node creation,
publish ownership only if exactly one non-null group was captured. Otherwise, log one warning
with the capture count and IDF version and continue starting the port with stock IDF notifications.
The IRAM wrapper shall return `pdPASS` for an exact match, preserve the caller's yield flag,
and pass all other pends through to FreeRTOS. The configuration dump shall show per-port
suppression status with the skipped count when on or the capture count when off. Periodic
statistics shall show the skipped count as `idle_skip`. Other variants and IDF versions shall
omit the wrapper, its linker flags and its diagnostics. Enabling the wrapper shall require
single-core FreeRTOS at compile time. On the dual-core ESP32 it added ~180 µs to the
receive-to-echo path on the bench (mechanism not identified, #243).
Gateway nodes shall have no TX-idle waiter. Any future teardown shall clear the group from the
ownership table before deletion.
*Acceptance:* host tests cover exact matches, capture by task identity, and pass-through
after ambiguous capture. A port with an ambiguous capture continues startup, logs the count
and IDF version once, and shows `TX-idle suppression: off (captured N groups)` in its
configuration dump. Codegen tests cover IDF versions and single-core and dual-core variants.
The bench ELF check covers the wrapper's IRAM call graph.
*Source:* `components/can_gateway/idle_notify.cpp`, `idle_notify_state.h`, `can_gateway.cpp`, `__init__.py`.

### 3.2 Receive and observation (CG-RX)

**CG-RX-1** `subscribe`, `subscribe_all` and `subscribe_consumer` shall be accepted only before
the port's `start_()`; a later call shall be refused with one `ESP_LOGE` naming the port and the
CAN ID (or "all") and shall change no state, not even the observed flags.
*Acceptance:* after start a late subscriber is never called, the subscriber list is unchanged,
and an unobserved port stays without ring and set.
*Source:* `can_gateway/can_gateway.cpp:180`, `:558-576`.

**CG-RX-2** A port with no subscriber shall build no observation set and no ring; a port with
one shall build both once in `start_()` before the node is enabled and mark its outbound route
observed, which keeps the hardware filter offload off.
*Acceptance:* `observe_ring_ == nullptr` on an unsubscribed port; an observed forwarding port
never programs a hardware mask filter.
*Source:* `can_gateway/can_gateway.cpp:189-194`, `:578-597`, `:279-311`.

**CG-RX-3** The RX ISR shall push a frame to the observation ring only if its `(can_id, extended)`
key is in the subscribed set or the port has a `subscribe_all` subscriber. Without
`subscribe_all`, setup shall warn on each failed insertion into the full set and the surplus
keys shall never be observed (CG-DEC-2).
*Acceptance:* an 11-bit and a 29-bit frame with the same numeric ID are distinguished; an
unsubscribed ID adds no record.
*Source:* `can_gateway/can_gateway.cpp:582-589`, `:862-868`; `can_gateway/gateway_core.h:926-991`.

**CG-RX-4** The observation record shall carry the wire frame before filtering and patching,
with payload bytes at or beyond DLC set to zero. An RTR frame keeps its DLC (clamped to 8, as
every record's is), and all eight of its payload bytes shall be zero, because its receive
buffer holds an earlier frame's bytes.
*Acceptance:* a record round-trips ID, flags, DLC and payload; bytes past DLC read 0. An RTR
frame with DLC 8 over a non-zero buffer yields DLC 8 and eight zero bytes.
*Source:* `can_gateway/can_gateway.cpp:872-894`; `can_gateway/gateway_core.h:811-821`.

**CG-RX-5** The loop shall drain at most `max_frames_per_loop` records per port per pass, in
arrival order, and dispatch each to every matching subscriber in registration order with a
`FrameView` that is valid only during the callback. The bound is in frames, not time (#79).
*Acceptance:* with more records queued than the bound, one pass delivers exactly the bound and
the rest arrive on the next pass, in order.
*Source:* `can_gateway/can_gateway.cpp:599-621`, `:1080-1084`; `can_gateway/gateway_core.h:800-809`, `:1011-1021`.

**CG-RX-6** A full observation ring shall shed the newest record and count `observe_overflow`;
the ISR never waits for the loop. Each observing port's ring holds `CAN_GATEWAY_OBSERVE_QUEUE_DEPTH`
records, the largest `observe_queue_depth` of all ports.
*Acceptance:* with a stalled loop the ring holds the oldest `depth` records and the counter
rises by the excess.
*Source:* `can_gateway/can_gateway.cpp:590-591`, `:880-892`; `can_gateway/__init__.py:1503-1510`.

**CG-RX-7** Reception shall not depend on TX: a shed forward (switch off, destination bus-off,
no slot) or a later TX refusal shall leave observation, snapshot, statistics, the log tap and
the ISR hook unaffected on the source port.
*Acceptance:* with the switch off, the source port's `observed` and bus-load counters keep
moving while its route's `disabled` counter climbs.
*Source:* `can_gateway/can_gateway.cpp:754-778`, `:795-805`, `:825-849`, `:918-929`.

**CG-RX-8** The hardware mask filter shall be programmed only when no statistics are compiled
in, no ISR hook and no snapshot ring exist on the port, the route defaults to drop, has exactly
one non-drop rule without an RTR check, and the route is not observed or tapped.
*Acceptance:* each disqualifier alone keeps `hw_filter_engaged_` false.
*Source:* `can_gateway/can_gateway.cpp:279-311`.

**CG-RX-9** The RX ISR shall request a main-loop wake after staging an observation,
coalesced per port until the drain clears the pending flag. If the bounded drain leaves
records queued, it shall request another pass unless a wake is already pending.
*Acceptance:* the first successful push requests a wake, subsequent pushes before the
drain share it, and a drain that reaches its bound with records queued re-arms the wake.
*Source:* `can_gateway/can_gateway.cpp:599-620`, `:855-890`.

### 3.3 Transmit (CG-TX)

**CG-TX-1** Forwarding and injection shall share one admission path, and their immediate
hand-offs and priority queue retries shall share one call site for `twai_node_transmit`.
The send/inject
actions, cyclic sends, isotp, uds, ccp and lambdas shall enter through `inject`. Apart from these, only the controller's ACK/error frames (row (a)) and the driver's
retries and bus-off replay (row (n)) put bits on the bus.
*Acceptance:* `grep twai_node_transmit components/` finds one call site; every registered
action appears in the TX gate matrix.
*Source:* `can_gateway/can_gateway.h:603-635`; [ARCHITECTURE.md §TX gate matrix](ARCHITECTURE.md#tx-gate-matrix).
*Rationale:* one choke point is what makes the switch and the health gates complete.

**CG-TX-2** `CanGateway::setup()` shall start every port before it publishes any route or sets
any port running; on zero ports, a duplicate outbound route or any port start failure it shall
disable the nodes already enabled, wire no route, leave every port `NOT_RUNNING` and mark the
component failed.
*Acceptance:* after a failed setup `route_out_ == nullptr` and `health() == NOT_RUNNING` on
every port, nodes already enabled are disabled, and inject refuses.
*Source:* `can_gateway/can_gateway.cpp:1018-1074`.
*Rationale:* a route must never forward to a destination whose node does not exist.

**CG-TX-3** Forwarding shall apply the route's rule table: first match wins, 11-bit and 29-bit
spaces are separate, a drop rule or a missed default-drop filters the frame, and an accept rule
with `modify` patches in place — ID and frame type, payload bytes only below DLC and only for
data frames, then the E2E CRC fold — without ever changing DLC.
*Acceptance:* the rule and patch host tests pass; a patched RTR frame keeps its payload; DLC is
unchanged after every patch.
*Source:* `can_gateway/gateway_core.h:306-358`, `:231-250`.

**CG-TX-4** Runtime rewrite (`set_patch`, `set_signal`) shall stage into the inactive patch bank
and publish with one atomic commit, with all writers enforcing loop-task context (single writer,
ISR's core) before staging or committing, so a forwarded frame sees the whole old or the whole
new patch; foreign-task calls shall be refused with a WARN at most once per second per patch,
and ISR calls shall be refused without logging. The writers run from flash and are unsafe
to call from an ISR while the cache is off.
The `set_signal` action with `enabled: false` or NaN shall restore pass-through. A value shall
never touch bits outside the declared field.
*Acceptance:* before `commit()` the ISR reader sees the old patch; after it the new one; no torn mix;
a real foreign thread cannot stage bytes, IDs or signals, or publish a loop-staged patch.
*Source:* `can_gateway/gateway_core.h:138-205`; `can_gateway/can_gateway.h:106-149`, `:1095-1157`.
*Implementation:* `can_gateway/can_gateway.h:106-181`; `can_gateway/can_gateway.cpp:104-117`.

**CG-TX-5** `inject` shall build the frame with the ID masked to the 11- or 29-bit range, the
payload clamped to 8 bytes, and an RTR frame sent with DLC 0 and no payload.
*Acceptance:* `inject(0x1FFF, false, …)` submits ID `0x7FF`; a 9-byte call submits DLC 8; an
RTR call submits DLC 0.
*Source:* `can_gateway/can_gateway.cpp:347-361`.

**CG-TX-6** `inject` shall, inside one `mux_` critical section, re-read bus-off and the switch,
check the total occupancy against `tx_queue_depth`, then admit the frame to the driver
with timeout 0 and track it, or add it to the priority queue (CG-TX-15).
A refusal there shall release the slot and report
`transmit switched off`, `bus off`, `tx queue full` (the occupancy check refused; no driver
call) or `driver refused: queue full or not ready` (the driver refused); an acceptance counts
`injected`, and a refusal counts `inject_refused` (CG-STAT-2).
*Acceptance:* a switch-off that lands between the early gate and the critical section is
honored with no driver call; a full queue returns `false` without a driver call and logs
`tx queue full`; a driver refusal returns `false` and logs `driver refused: queue full or not ready`.
*Source:* `can_gateway/can_gateway.cpp:398-417`.
*Rationale:* reaching the driver while bus-off or full logs with interrupts masked (stall or abort), comment `:365-397`.

**CG-TX-7** Per port, the sum of forwarded and injected frames owned by the driver or
held by the gateway shall
never exceed `tx_queue_depth`, on both HALs.
*Acceptance:* with one forwarded frame tracked and depth 3, two injects succeed and the third is refused.
*Source:* `can_gateway/can_gateway.cpp:402`, `:860`; `can_gateway/can_gateway.h:603-609`.

**CG-TX-8** Codegen shall size each route's TX slot pool to the largest `tx_queue_depth` + 2 and
each port's inject pool to `max(4, largest per-port cyclic count + 2, largest tx_queue_depth + 2)`;
an exhausted pool shall refuse (inject: `no inject slot free`, forwarding: `tx_full`), never wait.
*Acceptance:* the sizing tests pass; a pool returns `SLOT_NONE` when every slot is in use.
*Source:* `can_gateway/__init__.py:1368-1392`, `:1497-1502`; `can_gateway/gateway_core.h:369-410`.

**CG-TX-9** A slot shall return to its pool only if it still belongs to the releasing port and
its original pool (route slot: `route->to_ == this`; inject slot: same port), and its pool bit is
set; any other release shall be refused and counted in `double_release_refusals`.
*Acceptance:* a forward completion frees only its route slot; a release of a free or foreign
slot changes no pool bit.
*Source:* `can_gateway/can_gateway.h:579-598`.

**CG-TX-10** The driver shall retry driver-owned frames until ACKed or bus-off
(`fail_retry_cnt = -1`). In FIFO mode, frames queued in the driver at bus-off stay
owned and replay after recovery. Switch-off leaves driver-owned frames in place.
Priority mode holds its waiting frames in the gateway and drops them at bus-off
(CG-TX-15).
*Acceptance:* the node config sets `fail_retry_cnt = -1`; after a bus-off and recovery the
queued frames complete with their original payload.
*Source:* `can_gateway/can_gateway.cpp:225-227`; `can_gateway/gateway_core.h:412-423`.
*Rationale:* retain unlimited retries (#161, Jan 2026-12-08): a bus without an ACKing peer is
outside the design envelope (F-069). The admitted frame count is bounded (row (n)); the retry
duration is unbounded without an ACKing peer.
See ARCHITECTURE row (n).

**CG-TX-11** On HAL v1 the loop shall reclaim the frame mounted at bus-off once per bus-off event,
under `mux_`, only while the port is still bus-off and only if the slot passes CG-TX-9, counting
it `tx_fail`; later completions shall reclaim older orphans in FIFO order. On HAL v2 there shall
be no eager reclaim: each mounted frame completes through `on_tx_done(false)` and only that
frame leaves the tracker.
*Acceptance:* v1: one orphan freed per bus-off, the rest self-heal; v2: out-of-order batch
completions leave other driver-owned slots in use.
*Source:* `can_gateway/can_gateway.cpp:464-490`, `:968-983`, `:985-990`; `can_gateway/gateway_core.h:437-509`.

**CG-TX-12** Each enabled cyclic sender shall arm one scheduler timeout after the gateway ports
are running. Its first tick is due one interval after startup or restart. The callback shall run
on the ESPHome main-loop task, with approximately 1 ms scheduler resolution on ESP32. Advance
the phase by one interval per tick. When at least one full interval late, resync to the current
time without a catch-up burst. After a confirmed queue or inject slot exhaustion refusal, retry
at most once per millisecond until the next due tick. Other refusals consume the period. Count
each capacity refusal in `inject_refused`; admit at most one frame per period. Stopping cancels
the timeout. A failed gateway suppresses dispatch and re-arming.
*Acceptance:* at 4 ms and 10 ms, wake jitter below one interval preserves future deadlines.
After a stall, the next deadline is one interval after resync. A full queue can clear in time
for one successful retry in the same period. If it persists to the next tick, drop the previous
period. With the transmit switch off or the port down, make one attempt per due tick.
*Source:* `can_gateway/can_gateway.cpp:336-446`, `:1075-1137`, `:1193-1203`;
ESPHome 2026.11.0 `esphome/core/application.h:735` (scheduler runs on every wake),
`:839-852` (sleep bound); `esphome/core/scheduler.cpp:279-292` (self-keyed timers);
`esphome/components/esp32/hal.cpp:21-34` (millisecond clock).

**CG-TX-13** `can_gateway.send` (and its alias `can_gateway.inject`) shall call `inject` once per
action run and discard its result; a task-context refusal is visible only in the log
(CG-GATE-7), while ISR calls follow CG-GATE-6.
*Acceptance:* a refused send does not stop the automation and fires no trigger.
*Source:* `can_gateway/can_gateway.h:1168-1192`.

**CG-TX-14** A `listen_only` port's controller shall start in listen-only mode (no ACK, no error
frame, no TX), and `inject` shall refuse it with `CANNOT_TRANSMIT`; `self_test` shall only set the
controller's self-test flag and generate no frame of its own.
*Acceptance:* the node config carries `enable_listen_only` / `enable_self_test` from YAML; inject
on a listen-only port never reaches the driver, switch on or off.
*Source:* `can_gateway/can_gateway.cpp:230-231`, `:338`.

**CG-TX-15** The per-port `tx_order` option defaults to `fifo`. A `listen_only` port
shall reject `priority`. Only builds with a
`priority` port shall include the priority scheduler. Priority shall admit forwarding
and injection against the combined depth limit, keep at most one frame in the driver,
and submit the lowest CAN arbitration rank next, preserving admission order at equal rank.
The completion ISR and the loop may submit the next held frame only with TX enabled,
the port out of bus-off, and the tracker empty. A refused submission shall keep the frame
held for loop retry. The next loop pass that observes TX off shall release held slots,
including any late admissions, and count them as `tx_switch_drops`. When the loop
observes bus-off it shall discard held frames as `tx_fail` before recovery.
The existing HAL-specific driver-owned completion and reclaim paths still apply.
*Acceptance:* host tests cover standard, extended and remote arbitration, equal rank
FIFO, mixed forward/inject depth, switch-off and a late admission, retry after
refusal, clean recovery and FIFO ports in priority builds, on both HALs.
Schema tests cover the default, invalid values, listen-only rejection and conditional codegen. The rig v2 images select priority on all TX ports.
*Source:* `can_gateway/__init__.py:348-356`, `:694`, `:1545-1547`; `can_gateway/gateway_core.h:65-71`;
`can_gateway/can_gateway.h:603-642`; `can_gateway/can_gateway.cpp:437-452`,
`:991-1028`, `:1438-1454`.

## 4. Health and TX gating

### 4.1 Health (CG-HLT)

**CG-HLT-1** `health()` shall be `NOT_RUNNING` until `setup()` succeeded for every port,
`BUS_OFF` while the stored state is `TWAI_ERROR_BUS_OFF`, and `UP` otherwise (error-warning and
error-passive are `UP`); it shall ignore the switch and `listen_only`. It is loop-only.
*Acceptance:* before setup `NOT_RUNNING`; after setup `UP`; `BUS_OFF` with the state stored; the
switch off or `listen_only` leaves it `UP`.
*Source:* `can_gateway/gateway_core.h:31-36`; `can_gateway/can_gateway.h:310-314`; `can_gateway/can_gateway.cpp:1071-1072`.

**CG-HLT-2** `tx_state()` shall return `health()` when that is not `UP`, else `TX_OFF` when the
switch is off (or the switch pointer is null), else `UP`; a `listen_only` port shall return
`health()` whatever the switch. `tx_ready()` is `tx_state() == UP`. Both are loop-only.
*Acceptance:* precedence `NOT_RUNNING`/`BUS_OFF` over `TX_OFF` holds in every combination.
*Source:* `can_gateway/gateway_core.h:52-60`; `can_gateway/can_gateway.h:315-322`.

**CG-HLT-3** `HealthWatch` shall start "up", report `WENT_DOWN` once on the first non-`UP` value,
`CAME_UP` once on the return to `UP`, and nothing between two non-`UP` causes.
*Acceptance:* `UP, TX_OFF, BUS_OFF, TX_OFF, UP` yields `NONE, WENT_DOWN, NONE, NONE, CAME_UP`.
*Source:* `can_gateway/gateway_core.h:95-107`.

**CG-HLT-4** On the loop's first pass that sees `BUS_OFF`, the port shall log
`Port N: bus-off, starting recovery` at WARN, schedule recovery, fire `on_bus_off` and publish
the bus-off binary sensor `true` — once per transition.
*Acceptance:* one log line, one trigger call and one `true` sample per bus-off event.
*Source:* `can_gateway/can_gateway.cpp:440-454`.

**CG-HLT-5** The port shall treat any transition from `BUS_OFF` to a non-bus-off state, as
seen by the loop, as recovery once: log `Port N: recovered` at INFO, count `recoveries`, start the
stable-period clock, fire `on_recovered` and publish the sensor `false`.
*Acceptance:* `BUS_OFF` → `ACTIVE`, `BUS_OFF` → `WARNING` → `ACTIVE`, and
`BUS_OFF` → `PASSIVE` → `ACTIVE` each yield one of each; the sensor samples
`false, true, false` from start to recovery; the backoff reset window starts on leaving bus-off.
*Source:* `can_gateway/can_gateway.cpp:455-463`.

**CG-HLT-6** While `BUS_OFF`, the loop shall call `twai_node_recover()` when the backoff is due
and re-arm it at the doubled delay: 100 ms doubling to a 3.2 s cap, reset to 100 ms on
the first ACTIVE loop pass ≥ 10 s after the last recovery with no bus-off in between; due times
are wrap-safe.
*Acceptance:* a dead bus settles at one attempt per 3.2 s; a bus-off inside the 10 s window
voids the reset.
*Source:* `can_gateway/can_gateway.cpp:492-501`; `can_gateway/gateway_core.h:731-793`.

**CG-HLT-7** `start_()` shall publish the bus-off binary sensor once with the controller's state
right after the node is enabled.
*Acceptance:* the first sensor sample after start is `false` on a healthy bus.
*Source:* `can_gateway/can_gateway.cpp:264-269`.

**CG-HLT-8** `setup()` shall set `running_` on every port only after all nodes are up, together
with route publication, so `NOT_RUNNING` covers the whole bring-up and any failed setup.
*Acceptance:* inject before setup and after a failed setup is refused (`WRONG_TASK` if
`start_()` never ran on that port, else `NOT_RUNNING`) and never reaches the driver.
*Source:* `can_gateway/can_gateway.cpp:1067-1074`.

**CG-HLT-9** Dependents shall read health in loop context and keep their own `HealthWatch`, reporting a
cause once per transition: isotp, ccp and uds (through `IsoTpProtocol::port_health()`) read `tx_state()`;
the sd_logger tap reads `health()`. So that a dependent may disable its loop, the gateway loop shall
compare each port's `tx_state()` up/not-up once per pass and call the port's `PortHealthListener`s on an
edge; no setter calls them. The listener list is sized by codegen (`request_health_listener`) and compiled
out without a request.
*Acceptance:* each dependent logs one line per down/up transition and none while healthy; the sd
tap ignores the switch; isotp on a listen-only port is not paused by the switch; a switch write alone
calls no listener, the next gateway loop calls each once.
*Source:* `can_gateway/gateway_core.h` `PortHealthNotifier`; `can_gateway/can_gateway.cpp`
`CanGateway::loop`.

### 4.2 TX gating (CG-GATE)

**CG-GATE-1** The switch state shall be one atomic `enabled_`, default `true`, written by
`set_enabled()` from any task; with no switch declared the gateway transmits from boot.
*Acceptance:* a fresh `CanGateway` admits an inject without any switch write.
*Source:* `can_gateway/can_gateway.h:848-852`, `:865`.
*Rationale:* default-on is a TX-relevant default; it must not widen ([user guide §6](can_gateway-user-guide.md#6-safety-model)).

**CG-GATE-2** The switch entity shall set up before `CanGateway` (`HARDWARE + 1`) and apply its
restored state before any controller starts; `RESTORE_DISABLED` shall write nothing and leave
the default.
*Acceptance:* a persisted OFF is in `enabled_` before `twai_node_enable`; every restore mode
matches stock esphome semantics including `inverted`.
*Source:* `can_gateway/can_gateway.h:890-907`.

**CG-GATE-3** With the switch off, no new frame shall be admitted on any port: forwarding sheds
at the RX ISR's first gate (CG-ISR-6) and `inject` refuses at its early gate and again at the
hand-off (CG-TX-6). Reception, decode, taps, statistics and bus-off recovery shall continue.
Controller ACK/error frames and driver-owned frames remain active (CG-TX-10).
On dual-core ESP32, an RX ISR already past its switch gate can still admit one
final frame per route. In priority mode it can go directly to the driver if the
destination has no pending frames. If the frame is held, it follows CG-TX-15.
*Acceptance:* after switch-off, `forwarded` and `injected` stop rising (beyond the admitted
residue), `disabled` rises with traffic, and `observed` keeps moving.
*Source:* `can_gateway/can_gateway.cpp:337-342`, `:398-406`, `:437-452`, `:784-789`,
`:860-865`, `:1007-1013`; `can_gateway/can_gateway.h:616-635`.

**CG-GATE-4** Each switch write shall call `set_enabled()`, log once at INFO (`Transmit switched on`
or the off message describing what may still transmit) and publish the state.
Priority builds also describe the held-frame drop and one-driver-frame limit.
*Acceptance:* three writes give three log lines and three publishes, each log before its publish.
*Source:* `can_gateway/can_gateway.cpp:1438-1454`.

**CG-GATE-5** `inject` shall evaluate its early gate before acquiring a slot, in this order:
`WRONG_TASK` (not the task that ran setup), `NOT_RUNNING`, `CANNOT_TRANSMIT` (no node or
`listen_only`), `TX_OFF`, `BUS_OFF`; a refusal shall touch no slot, tracker or driver. A null
switch pointer counts as off.
*Acceptance:* all 32 input combinations map to the first failing gate; a refused call leaves
pool, tracker and submissions at zero.
*Source:* `can_gateway/gateway_core.h:62-75`; `can_gateway/can_gateway.cpp:324-344`.

**CG-GATE-6** `inject` shall reject ISR context first (`xPortInIsrContext()`), counting
`inject_isr_refusals` and returning `false` without logging, task APIs or TX state access;
otherwise the task gate shall compare the current task handle with the one recorded in `start_()`.
*Acceptance:* a call from another thread is refused with `inject requires ESPHome main-loop task`;
a hook preempting the loop task submits no injected frame, increments only the ISR refusal
counter and leaves the inject pool and tracker unchanged; the statistics `TX ownership` line
reports `inject_isr_refusals`.
*Source:* `can_gateway/can_gateway.cpp:182`, `:337-338`.
*Rationale:* the task handle in an ISR identifies the interrupted task, so it cannot prove loop context (row (m)).
*Implementation:* `can_gateway/can_gateway.cpp:324-340`; `can_gateway/gateway_core.h:535-539`; `can_gateway/can_gateway.cpp:659-665`.

**CG-GATE-7** A refused task-context `inject` shall return `false`, count nothing and log at most
once per second per port per class (ISR refusals follow CG-GATE-6): `TX_OFF` at DEBUG, every
other reason at WARN, with separate stamps so neither class masks the other. Both stamps start
at zero, so the first second after boot is quiet. The reason strings are fixed.
*Acceptance:* five switch-off refusals in one second give one DEBUG line; a WRONG_TASK or
CANNOT_TRANSMIT refusal in the same second still gives a WARN line.
*Source:* `can_gateway/can_gateway.cpp:421-437`; `can_gateway/gateway_core.h:77-93`.
*ISR exception:* `can_gateway/can_gateway.cpp:324-333`.

## 5. Configuration rules

**ID convention.** Spec ID `CG-V<n>` is the rule the code comments and pytest names cite as bare
`V<n>` (`test_v<nn>_…`, `cfg-v<nn>` markers) in `components/can_gateway/` and `tests/can_gateway/`.
The sd_logger `V` series is unrelated. Config-time rules that carry no number in the code get
the next free number, marked *(new ID, uncited in code)*. All paths are repo-relative. All rules
are enforced at `esphome config` time (`CONFIG_SCHEMA` or `FINAL_VALIDATE_SCHEMA`). A rejected
config produces no firmware, so no rule here has a runtime fallback unless it says so.

**CG-V1** — Each route shall name two declared ports of this gateway, `from` ≠ `to`, and a port
shall be the `from` of at most one route.
*Acceptance:* a route to an undeclared port, a self-route or a second route from one port fails
validation. Two opposite routes validate.
*Source:* `components/can_gateway/__init__.py:485-508`

**CG-V2** — A filter rule's `can_id` and `modify.can_id` shall fit the ID width of their own frame
type. A rule that changes the frame type from extended to standard, or that changes the frame
type on a masked rule, shall declare `modify.can_id`.
*Acceptance:* `can_id` 0x800 on a standard rule, a standard-output `modify.can_id` above 0x7FF,
`use_extended_id: false` on an extended rule without `modify.can_id`, and a type change on a
masked rule without one are all rejected; a promoted-to-extended 29-bit ID is accepted.
*Source:* `components/can_gateway/__init__.py:268-271`, `:316-332`

**CG-V3** — `can_id_mask` shall default to the full width of the rule's ID type and shall not
exceed it.
*Acceptance:* an omitted mask becomes 0x7FF (standard) or 0x1FFFFFFF (extended). 0x800 on a
standard rule is rejected.
*Source:* `components/can_gateway/__init__.py:273-282`

**CG-V4** — A rule whose `can_id` has bits outside `can_id_mask` shall be rejected.
*Acceptance:* `can_id` 0x101, mask 0x700 → error "could never match".
*Source:* `components/can_gateway/__init__.py:284-289`

**CG-V5** — `modify` shall not be combined with `action: drop`.
*Acceptance:* a drop rule with a `modify` block is rejected.
*Source:* `components/can_gateway/__init__.py:302-304`

**CG-V6** — Each `modify.data` byte index shall appear at most once, with `index` 0–7, `value`
and `mask` 0–255 and `mask` defaulting to 0xFF.
*Acceptance:* a duplicate index, index 8, value 0x100 or mask 0x100 is rejected, and an omitted
mask reads back as 0xFF.
*Source:* `components/can_gateway/__init__.py:336-344`, `:531-537`

**CG-V7** — A route shall not target a `listen_only` port.
*Acceptance:* `to:` naming a listen-only port is rejected. A route *from* a listen-only port and
`on_frame` on one both validate.
*TX:* this keeps forwarding (TX gate matrix row (c)) off a port that must never transmit.
*Source:* `components/can_gateway/__init__.py:486`, `:509-513`

**CG-V8** — A diagnostic `sensor` shall name exactly one of `route_id`/`port_id`, configure at
least one counter, and use only counters of that owner's kind. A config shall declare at most
one `switch: platform: can_gateway`. The code labels both halves V8: the sensor half in
`sensor.py`, the switch half in `__init__.py`.
*Acceptance:* both ids, neither id, a port kind under `route_id` (or the reverse), no counter, or
a second can_gateway switch → error.
*Source:* `components/can_gateway/sensor.py:91-126`; `components/can_gateway/__init__.py:1169-1177`

**CG-V9** — `bit_rate` shall be an integer Hz or a unit string (`125kbps`, `1Mbps`) in
10 000–1 000 000.
*Acceptance:* `10kbps`, `1Mbps`, `500000` validate. `9kbps`, `2000000`, `fast` and `125kHz` are
rejected.
*Source:* `components/can_gateway/__init__.py:250-252`, `:686`

**CG-V10** — `can_gateway.set_patch` shall target a filter rule that has an `id` and a `modify`
block. It shall set `can_id` only if that rule's `modify` declares `can_id`, and data only at
byte indices the rule's `modify.data` declares. It shall carry at least one of `can_id`/`data`,
with `data` holding 1–8 entries at unique indices. A literal `can_id` shall fit the rule's
output frame type.
*Acceptance:* an unknown rule, an undeclared byte, `can_id` on a rule without `modify.can_id`,
0x800 on a standard-output rule, an empty action, 9 entries or a repeated index are rejected.
*Source:* `components/can_gateway/__init__.py:1010-1047` (shape, uncited), `:1135-1149`,
`:1191-1215`

**CG-V11** — `can_gateway.send` (and its alias `can_gateway.inject`) shall carry a `can_id`. A literal ID shall fit its frame type. A literal payload shall have at
most 8 data bytes (a string payload at most 8 UTF-8 bytes) and be empty on an RTR frame. Its port shall not be `listen_only`. A templated `can_id`
or templated `data` is not checked at config time. The listen-only refusal is labelled V11 in
the code; `test_send.py::test_v22_send_on_listen_only_rejected` keeps a historical name.
*Acceptance:* 9 bytes, a 9-byte string, RTR with `[0x01]`, a standard `can_id` 0x800, or `port`
naming a listen-only port → error.
*TX:* closes TX gate matrix row (d) at config time for listen-only ports. A lambda `can_id` or
payload passes config unchecked (row (l) applies at runtime).
*Source:* `components/can_gateway/__init__.py:373-385`, `:1050-1087`, `:1246-1249`

**CG-V12** — `self_test` and `listen_only` shall be mutually exclusive on a port. No `loopback`
key shall be offered.
*Acceptance:* both `true` → "mutually exclusive". `loopback: true` → unknown-key error.
*TX:* `self_test` makes frames from rows (c)–(l) complete without an ACK. It generates no
frames of its own and loops nothing back (ARCHITECTURE row (b)).
*Source:* `components/can_gateway/__init__.py:347-350`; `components/can_gateway/can_gateway.cpp:231-233`

**CG-V13** — unused (no citation in code or tests).

**CG-V14** — unused (no citation in code or tests).

**CG-V15** — A filter rule `id` shall be rejected unless the rule has a `modify` block.
*Acceptance:* `id` without `modify` → "without a modify block".
*Source:* `components/can_gateway/__init__.py:291-300`

**CG-V16** — A `cyclic_sends` entry shall have a `can_id` that fits its frame type, at most 8
data bytes, and no data if `remote_transmission_request: true`.
*Acceptance:* standard `can_id` 0x800, 9 data bytes, or RTR with data → error.
*Source:* `components/can_gateway/__init__.py:373-385`, `:736-751`

**CG-V17** — A gateway shall declare 1 or 2 ports, and no more than the target variant's
on-chip TWAI controllers, capped at 2.
*Acceptance:* 0 or 3 ports on a C6 → "1 or 2 ports". 2 ports on a single-controller variant →
error naming the variant and its controller count. The P4 caps at 2.
*Source:* `components/can_gateway/__init__.py:395-421`, `:436-462`, `:467-475`

**CG-V18** — `routes` shall be optional. If present, it shall hold at least one entry and the
gateway shall have two ports.
*Acceptance:* one port with a route → "routes require two ports". `routes: []` is rejected. Two
ports without `routes` validate with no `routes` key.
*Source:* `components/can_gateway/__init__.py:940-944`, `:476-484`

**CG-V19** — A decode entity's `can_id` shall fit its `use_extended_id` frame type.
*Acceptance:* standard `can_id` 0x800 on a decode sensor → error containing `0x7FF`.
*Source:* `components/can_gateway/__init__.py:794-797`

**CG-V20** — A decode signal shall use exactly one position form. The byte form takes
`offset` + `length` with offset+length ≤ 8 and length ≤ 4. The bit form takes `bit_offset` +
`bit_length` ≤ 32. An Intel field shall stay within bit 63, and a Motorola field (start = MSB,
DBC sawtooth) shall not run past byte 7.
*Acceptance:* both forms, neither form, half of one form, offset 6 + length 4, length 5, Intel
60+8, or Motorola past byte 7 → error. Motorola fields that fit, up to 32 bits, validate.
*Source:* `components/can_gateway/__init__.py:800-835`, `:838-878`

**CG-V21** — A can_gateway switch shall be rejected when every port is `listen_only`.
*Acceptance:* a switch with 1 or 2 ports, all listen-only → "listen-only gateway transmits nothing
to gate". A mix of listen-only and normal ports validates.
*Source:* `components/can_gateway/__init__.py:1178-1183`

**CG-V22** — `can_gateway.send`/`inject` may omit `port` only when exactly one port is declared.
The port is then resolved to that one.
*Acceptance:* with one port, the validated action's `port` equals that port id. With two ports
an omitted `port` → "needs a 'port'".
*Source:* `components/can_gateway/__init__.py:1235-1244`

**CG-V23** — `max_frames_per_loop` shall default to the port's `observe_queue_depth` and shall
not exceed it.
*Acceptance:* omitted → equals the depth. 32 with depth 16 → "cannot exceed".
*Source:* `components/can_gateway/__init__.py:354-366`, `:698`

**CG-V24** — A `bus_load` sensor shall be rejected on a port that is a route destination and no
route's source. The rule is kept by decision (#170): such a port does receive, because
`bus_load` compiles statistics in and `rx_taps_active_()` is then true.
*Acceptance:* `bus_load` on a pure destination → "route destination only". On a route source
or on a route-less port it validates.
*Source:* `components/can_gateway/__init__.py:1251-1272`

**CG-V25** — A decode text sensor's `map` shall be a non-empty mapping of unique raw integers
(0–0xFFFFFFFF) to strings.
*Acceptance:* an empty map, a non-mapping, or two keys that normalize to the same integer →
error.
*Source:* `components/can_gateway/text_sensor.py:46-56`

**CG-V26** — Using `can_gateway.inject` shall validate exactly like `can_gateway.send` and log
one deprecation warning per config run, however many call sites there are.
`can_gateway.send` shall not warn.
*Acceptance:* two `inject` call sites → one warning. `send` → none. The alias generates the same
code.
*Source:* `components/can_gateway/__init__.py:1092-1115`, `:1765-1774`

**CG-V27** — On a variant listed as an unverified HAL (today the ESP32-C5), the config shall be
rejected unless `allow_unverified_hal: true` (default `false`) is set. That flag emits
`USE_CAN_GATEWAY_ALLOW_UNVERIFIED_HAL`.
*Acceptance:* on the C5, a default or explicit `false` config → error naming the TWAI-FD HAL and
`CONVENTIONS.md, Known sharp edges`. With `true` it validates. Other variants are not affected.
*TX:* the code's own reason is a risk of transmitting a stale frame after bus-off recovery.
The flag is a bench-only bypass.
*Source:* `components/can_gateway/__init__.py:407-433`, `:939`, `:1468-1469`

**CG-V28** — `log_tap` shall default to `false`. The datalogger ring and its ISR push exist
only on ports that set it.
*Acceptance:* a validated default port has `log_tap: false`. `USE_CAN_GATEWAY_LOG_TAP` is emitted
only from a guard on the ports' `log_tap` flags.
*Source:* `components/can_gateway/__init__.py:693-695`, `:1515-1516`

**CG-V29** — An explicit integer `sna` shall fit the signal's own width (`bit_length`, or 8 ×
`length`). `sna` shall accept only `all_ones` (case-insensitive) or a non-negative integer, and
a boolean shall be rejected.
*Acceptance:* `sna: 1024` on a 10-bit signal, 256 on an 8-bit one, `sna: true`, `sna: maybe`
and `sna: -1` → error. `all_ones` is never width-checked.
*Source:* `components/can_gateway/__init__.py:881-929`

**CG-V30** — unused (no citation in code or tests).

**CG-V31** — unused (no citation in code or tests).

**CG-V32** — A `modify.signals` field shall lie inside the 8-byte payload under its byte order.
Its optional boot `value` (a raw value) shall fit `bit_length`.
*Acceptance:* value 16 in a 4-bit field, an Intel field past bit 63, or a Motorola field past byte
7 → error. `byte_order` defaults to `little`.
*Source:* `components/can_gateway/__init__.py:540-568`

**CG-V33** — `modify.e2e` shall have `last_byte` defaulting to `crc_byte − 1` (crc_byte 0 then
needs an explicit range), `first_byte` ≤ `last_byte`, and `crc_byte` outside
[`first_byte`, `last_byte`]. Defaults are `first_byte: 0` and `polynomial: 0x1D`.
*Acceptance:* crc 3 with range 0..5 → "inside the covered range". crc 0 without a range →
"explicit".
*Source:* `components/can_gateway/__init__.py:571-600`

**CG-V34** — No payload bit shall be claimed twice across one rule's `modify.data` masks and
`modify.signals` fields.
*Acceptance:* a signal overlapping a data mask, or two overlapping signals → "patched by both".
Adjacent fields validate.
*Source:* `components/can_gateway/__init__.py:603-622`

**CG-V35** — `modify.e2e` shall require at least one payload patch (`data` or `signals`). Its
`crc_byte` shall not itself be patched.
*Acceptance:* e2e with only `can_id` → "add data or signals". A data patch on the CRC byte →
"also patched".
*Source:* `components/can_gateway/__init__.py:625-640`

**CG-V36** — A `modify.signals` entry without `value` shall require the rule to have an `id`.
*Acceptance:* a valueless signal on a rule without `id` → "needs the rule's id".
*Source:* `components/can_gateway/__init__.py:306-315`

**CG-V37** — `can_gateway.set_signal`'s field shall lie inside the payload, and `factor` shall
not be 0. Defaults are `byte_order: little`, `signed: false`, `factor: 1.0`, `offset: 0.0`,
`enabled: true`.
*Acceptance:* factor 0 → "factor". A Motorola field past byte 7 → error. The validated defaults
match.
*Source:* `components/can_gateway/__init__.py:979-1007`

**CG-V38** — `can_gateway.set_signal` shall target a rule with an `id` whose `modify.signals`
declares the exact (`bit_offset`, `bit_length`, `byte_order`) triple.
*Acceptance:* an undeclared triple → "does not declare the signal". An unknown rule → "not an
updatable".
*Source:* `components/can_gateway/__init__.py:1152-1163`, `:1216-1234`

**CG-V39** *(new ID, uncited in code)* — `modify` shall declare at least one of `can_id`,
`use_extended_id`, `data`, `signals`. Each `data`/`signals` list given shall be non-empty.
*Acceptance:* `modify: {e2e: …}` alone or `modify: {data: []}` → error.
*Source:* `components/can_gateway/__init__.py:643-660`

**CG-V40** *(new ID, uncited in code)* — A route's `filters` shall hold 1–255 rules.
*Acceptance:* 255 validates. 256 and `[]` are rejected.
*TX:* 256 would narrow to `uint8_t` 0 in `GatewayRoute`, which drops every rule and leaves the
bare `default_action`. With `accept`, an allow-list route would then forward everything onto
the bus.
*Source:* `components/can_gateway/__init__.py:230-234`, `:720-729`

**CG-V41** *(new ID, uncited in code)* — `log_tap_tx: true` shall require `log_tap: true` on the
same port.
*Acceptance:* `log_tap_tx` alone → error matching `log_tap_tx.*log_tap`.
*Source:* `components/can_gateway/__init__.py:351-355`

**CG-V42** *(new ID, uncited in code)* — Each `cyclic_sends` entry shall name a declared,
non-`listen_only` port and an `interval` > 0. There shall be at most 32 entries.
`can_gateway.set_cyclic_data` literal data shall be at most 8 bytes. `enabled` defaults to
`true`.
*Acceptance:* an undeclared port → "not a declared port". A listen-only port → "cyclic_send cannot
target listen-only port". Interval 0 and 33 entries are rejected, as is 9-byte
`set_cyclic_data`.
*TX:* `enabled: true` by default means a declared cyclic send transmits from boot (TX gate matrix
row (e)). The listen-only check closes row (e) at config time.
*Source:* `components/can_gateway/__init__.py:515-528`, `:736-751`, `:948-950`, `:1782-1786`

**CG-V43** *(new ID, uncited in code)* — The component shall validate only on ESP32 with
`esp-idf` ≥ 5.5.0, on a variant that has a TWAI controller. It shall not coexist with
`esp32_can`.
*Acceptance:* the ESP32-C2 (no TWAI) → error prefixed `can_gateway`. An Arduino framework, IDF <
5.5.0 or an `esp32_can:` block is rejected.
*Source:* `components/can_gateway/__init__.py:61-66`, `:932-934`, `:965`, `:970`

**CG-V44** *(new ID, uncited in code)* — `listen_only` shall default to `false`. When `true`, the
port's node shall be created in listen-only mode, and the config shall reject every can_gateway
construct that transmits on that port (CG-V7, CG-V11, CG-V42). If all ports are listen-only, it
shall also reject the switch (CG-V21). Receive-side constructs stay valid (decode, `on_frame`,
`log_tap`, diagnostics).
*Acceptance:* a default port validates with `listen_only: false`. A listen-only port with decode
sensors, `on_frame` and `log_tap` validates.
*TX:* the default `false` means the controller ACKs and emits error frames from node start
(TX gate matrix row (a)). This default must not be widened (CONVENTIONS, PLAN D3). isotp, uds and
ccp apply the same refusal (A3) through CG-V45.
*Source:* `components/can_gateway/__init__.py:687`, `:1531-1532`; `components/can_gateway/can_gateway.cpp:230`

**CG-V45** *(new ID, uncited in code)* — can_gateway shall export two helpers to the components
layered on it: `find_port_config(full_config, port_id)` returns the port block declared under that
id (or `None`), whatever shape the gateway config has, and `walk_actions(node, names)` yields
every named action at any nesting depth. isotp uses the path-aware form of the same walker.
isotp, uds and ccp shall use these helpers to reject transmitting constructs on a `listen_only`
port (A3).
*Acceptance:* `isotp.send`, polled uds bindings or uds request actions, and ccp TX actions that
target a listen-only port are rejected. Passive instances and actions for another instance are
accepted.
*TX:* this is the config-time half of TX gate matrix rows (g)–(k) for `listen_only`.
Automatic flow control in row (f) has no config-time gate.
*Source:* `components/can_gateway/__init__.py:1929-1969`; users `components/isotp/__init__.py:264-289`, `:299-306`,
`components/uds/__init__.py:570-610`, `components/ccp/__init__.py:152-166`

**CG-V46** *(new ID, uncited in code)* — Scalar options shall take these ranges and defaults.
Gateway: `interrupt_priority` 1–3 (2), `log_tap_queue_depth` 64–8192 (1024),
`log_tap_tx_queue_depth` 16–8192 (128). Port: `tx_queue_depth` 1–64 (8), `observe_queue_depth`
4–128 (32), `self_test`/`open_drain_tx`/`log_tap_tx` (`false`). Pins: `rx_pin` an internal
input GPIO, `tx_pin` an internal output GPIO.
*Acceptance:* the validated defaults match. Out-of-range values (e.g. `log_tap_tx_queue_depth` 0,
15, 8193) are rejected.
*Source:* `components/can_gateway/__init__.py:684-700`, `:945`, `:951-956`

**CG-V47** *(new ID, uncited in code)* — Codegen shall size the static pools from config:
`CAN_GATEWAY_TX_SLOTS` = max `tx_queue_depth` + 2, `CAN_GATEWAY_INJECT_SLOTS` =
max(4, busiest port's cyclic count + 2, max `tx_queue_depth` + 2),
`CAN_GATEWAY_OBSERVE_QUEUE_DEPTH` = max `observe_queue_depth`, and
`CAN_GATEWAY_MAX_OBSERVE_IDS` = 128.
*Acceptance:* default depth → 10 inject slots. Depth 1 → 4. Depth 64 → 66. Three cyclics on a
depth-1 port → 5.
*TX:* the inject pool bounds how many injects can be in flight per port (row (d)).
*Source:* `components/can_gateway/__init__.py:1370-1394`, `:1495-1511`

**CG-V48** — The keys codegen subscribes on one port shall be at most 128 (`OBSERVE_MAX_IDS`)
distinct (`can_id`, `use_extended_id`) keys, counted together across every owner: decode
entities (`sensor`, `binary_sensor` and `text_sensor` entries with a `can_id`), each isotp
instance's `rx_id` (uds rides on isotp), and the ccp hub's `response_id`, `daq_ids` and every
literal `ccp.daq_read` `dto_id` (standard IDs; a templated `dto_id` registers nothing at codegen).
Owners that share a key share its slot, and each port has its own cap. A port with `on_frame` is
exempt: `subscribe_all()` sets `observe_all_`, the RX ISR then skips the membership set, and
dispatch matches every subscriber by its ID, so keys past the cap still reach their consumers.
*Acceptance:* 128 distinct keys across the three platforms validate, and so do 200 entities on
128 keys; a key shared by a decode entity and isotp, or across platforms, counts once. A 129th
key from decode, isotp or ccp → error at `ports[i]` naming the port, the count and a surplus of
IDs with their owners (entity, isotp instance, ccp hub). 128 keys on each of two ports validate.
A port with `on_frame` validates past 128.
*Source:* `components/can_gateway/__init__.py:221`, `:1272`, `:1278-1359`;
`components/can_gateway/can_gateway.cpp:568-576`, `:866`; `components/isotp/__init__.py:395-399`;
`components/ccp/__init__.py:183-185`, `:498-500`

## 6. Entities, decode, triggers, statistics

Out of scope here and covered in §1–§4: the RX ISR data plane, rule engine and patch application,
`set_patch`/`set_signal`/cyclic runtime, the transmit path, health and the gateway switch's
runtime semantics (CG-GATE). Contexts follow ARCHITECTURE.md "Execution contexts".

### Entities (CG-ENT)

**CG-ENT-1** — Each can_gateway entity platform (`sensor`, `binary_sensor`, `text_sensor`) shall
dispatch on `can_id`: an entry with `can_id` is a decode entity, an entry without one is the
platform's diagnostic shape.
*Acceptance:* `{port_id, can_id, offset, length}` validates as a decode sensor.
`{route_id, forwarded}` validates as a diagnostic hub. `{port_id, bus_off}` validates as a
bus-off flag.
*Source:* `components/can_gateway/sensor.py:155-160`; `binary_sensor.py:54-57`; `text_sensor.py:89-92`

**CG-ENT-2** — The diagnostic sensor hub shall be a `PollingComponent` (default
`update_interval: 60s`). On each update it shall publish the current value of every configured
kind. The kind list (route: `forwarded filtered tx_full bus_off disabled`; port: `injected
tx_fail bus_err recoveries tec rec bus_load observed observe_overflow`) maps positionally onto
the C++ `KindIndex` and shall only be appended to.
*Acceptance:* the Python `ALL_KINDS` order equals the C++ enum order. A configured kind publishes
its counter at the next update.
*Source:* `components/can_gateway/sensor.py:48-60`, `:111-126`, `:191-205`;
`components/can_gateway/can_gateway.h:868-913`; `components/can_gateway/can_gateway.cpp:1192-1245`

**CG-ENT-3** — A hub with `route_id` shall mark its route observed, so the hardware filter offload
stays off and hardware-rejected frames still count as `filtered`.
*Acceptance:* a route with a single accept rule, default drop and a route counter sensor
reports `hw_filter_engaged_ == false`.
*Source:* `components/can_gateway/can_gateway.h:890-895`; `components/can_gateway/can_gateway.cpp:279-311`

**CG-ENT-4** — The `bus_off` binary sensor shall publish the port's bus-off state once after a
successful port start. It shall publish `true` on each loop-observed entry into bus-off and
`false` on any loop-observed exit from bus-off (CG-HLT-5).
*Acceptance:* start → `[false]`. Bus-off then active across two loop passes → `[false, true,
false]`.
*Source:* `components/can_gateway/binary_sensor.py:31-40`, `:72-75`;
`components/can_gateway/can_gateway.cpp:266-269`, `:439-465`

**CG-ENT-5** — The `last_frame` text sensor (`throttle` default `1s`) shall publish the newest
frame received on its port, as seen on the wire before any patch and including filtered and shed
frames. It publishes at most once per `throttle`, and only when a frame arrived since the last
read. The format is `0x<ID>[ X] [<dlc>][ RTR][ <hex bytes>]` and carries no data bytes for RTR
or DLC 0. Declaring it keeps the hardware filter offload off for that port.
*Acceptance:* frames A then B within one throttle window → one publication showing B. With no
new frame there is no publication. An extended RTR frame renders as `0x18DAF110 X [0] RTR`.
*Source:* `components/can_gateway/text_sensor.py:59-68`, `:123-133`;
`components/can_gateway/can_gateway.cpp:503-520`, `:1119-1128`, `:293-295`;
`components/can_gateway/can_gateway.h:443-456`

**CG-ENT-6** — The `switch` platform shall default to `restore_mode: RESTORE_DEFAULT_ON`,
`entity_category: config` and `icon: mdi:swap-horizontal`. It shall register with setup priority
`HARDWARE + 1`, so a restored state is applied before `CanGateway::setup()`. Runtime semantics:
CG-GATE (§4). Config limits: CG-V8, CG-V21.
*Acceptance:* the validated defaults match. The switch's `setup()` runs before the gateway's.
*Source:* `components/can_gateway/switch.py:17-32`; `components/can_gateway/can_gateway.h:847-865`

### Decode (CG-DEC)

**CG-DEC-1** — A decode entity shall subscribe to (`port_id`, `can_id`, `use_extended_id`) at
codegen, before setup. It shall receive only frames with that exact ID and frame type, in the
main loop, through the port's bounded observation drain, in registration order among the port's
subscribers.
*Acceptance:* a standard 0x100 subscriber never sees an extended 0x100 frame. Two subscribers to
one ID are called in declaration order.
*Source:* `components/can_gateway/sensor.py:186-188`; `binary_sensor.py:66-70`; `text_sensor.py:114-116`;
`components/can_gateway/gateway_core.h:932-1021`; `components/can_gateway/can_gateway.cpp:558-619`

**CG-DEC-2** — A port without `on_frame` shall observe at most 128 distinct (ID, type) keys
across its subscribers. Keys that codegen subscribes (decode entities, isotp, ccp) past 128 on
such a port shall be a config error (CG-V48). Keys beyond 128 that reach setup anyway (a direct
C++ `subscribe()`, not counted at config time) shall log a WARN for each failed insertion
at setup and never be observed.
On a port with `on_frame` the set does not filter (`observe_all_`): there is no WARN, and every
subscriber, the surplus included, is dispatched.
*Acceptance:* 129 distinct decode, isotp or ccp keys on a port without `on_frame` → config error.
129 keys registered before setup → one WARN at boot, and the 129th key never dispatches on a port
without `on_frame`; with `on_frame`, no WARN and the 129th key dispatches. Duplicate keys do not
consume capacity.
*Source:* `components/can_gateway/__init__.py:221`, `:1272`, `:1278-1359`;
`components/can_gateway/can_gateway.cpp:578-589`, `:862-868`;
`components/can_gateway/gateway_core.h:942-962`

**CG-DEC-3** — A decode entity shall ignore RTR frames, and frames whose DLC does not cover
every byte its signal touches. Neither updates the entity's change or throttle state.
*Acceptance:* two data frames with different values and an RTR between them → 2 publications.
A 16-bit signal at offset 6 and a
7-byte frame → no publication.
*Source:* `components/can_gateway/can_gateway.cpp:1263-1280`, `:1317-1322`, `:1338-1343`

**CG-DEC-4** — Extraction shall follow the signal geometry. Byte form: `length` bytes from
`offset`, little-endian (LSB first) or big-endian. Intel bit form: bits [`bit_offset`,
`bit_offset+bit_length`) of the payload read as a 64-bit little-endian word. Motorola bit form:
`bit_offset` is the MSB in DBC sawtooth numbering, walking down within a byte and on at bit 7
of the next byte. All forms are ≤ 32 bits.
*Acceptance:* the published vectors in the host tests hold for each form. A byte-aligned Motorola
bit-form field equals the byte form.
*Source:* `components/can_gateway/gateway_core.h:1028-1060`, `:1079-1124`;
`components/can_gateway/can_gateway.cpp:1281-1287`

**CG-DEC-5** — The numeric decode sensor shall publish the raw integer: sign-extended at the
signal width when `signed: true`, unsigned otherwise. Engineering scaling is left to ESPHome
`filters:`.
*Acceptance:* an 8-bit signed raw 0xFF publishes -1. Unsigned, it publishes 255.
*Source:* `components/can_gateway/can_gateway.cpp:1309-1311`; `components/can_gateway/gateway_core.h:1172-1181`

**CG-DEC-6** — With `sna` set, a raw value equal to the marker (`all_ones` = all ones at the
signal's width, or the explicit raw value) shall publish NaN. The test runs on the raw value,
before sign extension and before filters. Without `sna`, every raw value is a reading.
*Acceptance:* a 10-bit field at 1023 with `all_ones` → NaN. 1022 → 1022. Signed 8-bit 0xFF with
`all_ones` → NaN, not -1.
*Source:* `components/can_gateway/can_gateway.cpp:1301-1308`; `components/can_gateway/gateway_core.h:1186-1217`

**CG-DEC-7** — Without sensor filters, a decode entity shall publish only when its raw value (or
bit state) changes. With filters configured, it shall publish every accepted frame. A non-zero
`throttle` (sensor, text sensor) shall suppress any publication within `throttle` ms of the
previous one.
*Acceptance:* 12 identical frames → 1 publication without filters and 12 with. A throttle of
100 ms at t = 0/50/100 → 2 publications.
*Source:* `components/can_gateway/can_gateway.cpp:1288-1300`, `:1324-1333`, `:1345-1356`

**CG-DEC-8** — The decode binary sensor shall publish bit `bit % 8` of byte `bit / 8` (LSB = bit
0) as its state.
*Acceptance:* `bit: 13`, byte 1 = 0x20 → `true`. Byte 1 = 0xDF → `false`.
*Source:* `components/can_gateway/binary_sensor.py:43-51`, `:60-71`; `components/can_gateway/can_gateway.cpp:1317-1334`

**CG-DEC-9** — The decode text sensor shall extract a byte-aligned field and publish the mapped
string. An unmapped raw value publishes as `0x<HEX>`. Map strings shall be emitted as escaped C++
literals.
*Acceptance:* raw 2 with map `{2: "ON"}` → `ON`. Raw 7, unmapped → `0x7`. A label holding a quote,
backslash or newline compiles and reads back unchanged.
*Source:* `components/can_gateway/text_sensor.py:70-116`; `components/can_gateway/can_gateway.cpp:1357-1368`

**CG-DEC-10** — On a forwarding port, decode shall see the frame as received, before any
`modify` patch.
*Acceptance:* a rule that patches byte 0 of ID 0x100, with a decode sensor on byte 0 of the
source port → the sensor publishes the unpatched value.
*Source:* `components/can_gateway/can_gateway.cpp:793-805`; `components/can_gateway/can_gateway.h:425-483`

**CG-DEC-11** — DBC-derived config (`script/dbc2yaml.py`) shall emit only decode-sensor shapes
the schema accepts. Intel → bit form. Motorola non-aligned → bit form with `byte_order: big`.
Motorola byte-aligned → byte form with `byte_order: big`. Factor and offset become `multiply`/
`offset` filters. `sna` is emitted only for a DBC SNA value that is not an enumerated non-SNA
label. Signals > 32 bits or outside the frame are reported on stderr and not emitted.
*Acceptance:* generated YAML carries the expected geometry, filters and `sna`, and a refused
signal is absent from stdout and named on stderr.
*Source:* `script/dbc2yaml.py:115-245`

### Triggers (CG-TRG)

**CG-TRG-1** — A port's `on_frame:` shall subscribe to every frame on that port
(`subscribe_all`), even with an empty action list. This routes every received frame through the
observation ring and keeps the hardware filter offload off for the port.
*Acceptance:* a port with `on_frame: {}` builds a trigger. `observe_all_` is set, and a route
from that port is marked observed.
*Source:* `components/can_gateway/__init__.py:703-710`, `:1552-1568`;
`components/can_gateway/can_gateway.h:952-966`; `components/can_gateway/can_gateway.cpp:568-576`, `:594-596`

**CG-TRG-2** — `on_frame` shall run in the ESPHome main loop, inside the port's observation drain
(at most `max_frames_per_loop` frames per port per loop pass). Its arguments are `can_id`, `data`,
`dlc`, `extended` and `rtr`. `data` is an owning 8-byte copy that stays valid across `delay:`.
For an RTR frame `dlc` is the received DLC (clamped to 8) and `data` is all zeros (CG-RX-4).
*Acceptance:* generated code for a delayed `on_frame` uses
`DelayAction<uint32_t, can_gateway::CanGatewayFrameData, uint8_t, bool, bool>`. A copied
`CanGatewayFrameData` outlives its source. An RTR frame with DLC 8 and stale buffer bytes fires
with `dlc` 8, `rtr` true and eight zero bytes.
*Source:* `components/can_gateway/can_gateway.h:934-966`; `components/can_gateway/can_gateway.cpp:599-619`;
`components/can_gateway/can_gateway.cpp:873-875`

**CG-TRG-3** — `on_frame` shall be valid on any port: listen-only, single-port and both ports of
a bridge. It shall be rejected at component level and shall take no keys besides the
automation's own.
*Acceptance:* the listen-only, single-port and two-port cases validate. Component-level
`on_frame`, a `can_id` key inside the block, or a scalar are rejected.
*Source:* `components/can_gateway/__init__.py:701-710`

**CG-TRG-4** — `on_bus_off` and `on_recovered` shall be argument-less automations. They run in
the main loop when `loop_()` sees the port enter bus-off, and when it sees the return from
bus-off to any other state, respectively (CG-HLT-4, CG-HLT-5).
*Acceptance:* bus-off then active across two loop passes → `on_bus_off` once, then
`on_recovered` once.
*Source:* `components/can_gateway/__init__.py:701-702`, `:1544-1551`; `components/can_gateway/can_gateway.cpp:439-465`

### Statistics (CG-STAT)

**CG-STAT-1** — The route counters shall count one outcome per RX event on the route's source port. A failed retrieve
after the early gates counts nothing (CG-ISR-7). Outcomes: `disabled` (switch off), `bus_off` (destination bus-off), `tx_full` (no forward slot, or
the destination queue is at depth or refused), `filtered` (dropped by the rule table) and
`forwarded` (accepted by the driver). They are wrapping `uint32_t` counters.
*Acceptance:* with the switch off, N frames → `disabled` += N and every other counter
unchanged.
*Source:* `components/can_gateway/can_gateway.cpp:761-851`

**CG-STAT-2** — The port counters shall count as follows. `injected`: inject admissions accepted
by the driver. `tx_fail`: unsuccessful TX completions and frames orphaned by bus-off.
`recoveries`: exits from bus-off seen by the loop (CG-HLT-5). `bus_err`: the summed upward
movement of TEC and REC, polled from the loop every 500 ms after seeding on the first successful
read. `err_events`: ISR callbacks that report a bit, form, stuff or ACK error.
`inject_isr_refusals`: inject calls rejected from ISR context (CG-GATE-6).
`inject_refused`: task-context inject calls refused for any reason except `transmit switched off`,
counted on every call regardless of the once-per-second log throttle; a caller that retries
(ISO-TP backpressure) counts each attempt. `tx_switch_drops` (priority ports only): held frames
dropped because the switch was off (CG-TX-15); they were already counted `forwarded` or `injected`.
Both have optional port sensors; `tx_switch_drops` requires `tx_order: priority`.
*Acceptance:* TEC 0→16 and REC 0→3 across two polls → `bus_err` += 19. TEC falling → no change.
*Source:* `components/can_gateway/can_gateway.cpp:417`, `:931-933`, `:984-989`, `:457`, `:522-548`;
`components/can_gateway/can_gateway.h:557`; `components/can_gateway/can_gateway.cpp:328-331`, `:997-1012`

**CG-STAT-3** — The `tec`/`rec` gauges shall publish the controller's current counters at each
hub update. They publish nothing when the read fails.
*Acceptance:* a failed `read_error_counters` → no publication on either gauge.
*Source:* `components/can_gateway/can_gateway.cpp:1210-1218`

**CG-STAT-4** — `bus_load` shall publish 100 × (Δrx_bits + Δtx_bits) / (bit_rate × Δt) over the
hub interval. The first update only seeds. Bits are estimated per frame from type, RTR and DLC.
RX bits come from every frame the port retrieves, TX bits from every TX completion. Declaring
it compiles in `USE_CAN_GATEWAY_STATS`.
*Acceptance:* first update → no publication. At 125 kbit/s, 1 s and 62 500 counted bits →
50.0.
*Source:* `components/can_gateway/sensor.py:198-205`; `components/can_gateway/can_gateway.cpp:1219-1236`, `:961-965`;
`components/can_gateway/can_gateway.h:437`; `components/can_gateway/gateway_core.h:654`

**CG-STAT-5** — `observed` shall count frames pushed to the port's observation ring, and
`observe_overflow` frames shed because it was full. A full ring sheds the newest frame and
keeps the queued content. Both stay 0 on a port with no observer.
*Acceptance:* a ring of depth N with N+k pushes and no drain → `observed` N, `observe_overflow` k,
and the first N records are delivered in order.
*Source:* `components/can_gateway/can_gateway.cpp:862-894`; `components/can_gateway/gateway_core.h:547-551`, `:865`

**CG-STAT-6** — With a `statistics:` block, every `log_interval` (default 60 s; 0 disables
periodic logging) shall arm a set of INFO lines. Over successive loop passes the set shall emit at
most one line per pass, ports first and routes second. Each port line shall include bus load
(total/rx/tx %), `bus_err`, `err_events`, `tx_fail`, TEC/REC and `TX ownership` (untracked
completions, double-release refusals, outstanding frames, inject pool usage and ISR inject
refusals). Priority builds also include `tx_switch_drops` on each port line.
The load window is sampled at emission. A port's first line seeds that window and
reports ownership only. Each route line reports its forward pool usage. If an interval begins
with lines still pending, log a WARN and restart the set. ID-timing lines (CG-STAT-7) are paced
separately, at most one per port per pass, so a pass with `id_timings: true` can carry one statistics line
plus one ID line per port.
*Acceptance:* two ports and one route emit three lines over three passes. The first interval has
no load values. One merged port message fits within 400 bytes at maximum counter widths.
*Source:* `components/can_gateway/__init__.py:760-769`, `:1650-1658`.
`components/can_gateway/can_gateway.cpp:637-690`, `:1134-1163`.

**CG-STAT-7** — With `id_timings: true`, each port shall track up to `id_timings_max` (1–128,
default 32) distinct (ID, frame type) keys. A key gets a count and, after its second frame,
a mean period. Each `log_interval` arms a dump with at most one entry line per port per loop
pass. An unfinished dump logs a WARN when the next interval starts. A completed dump logs a
WARN if the cumulative untracked frame count is nonzero.
*Acceptance:* 16 tracked IDs → 16 lines spread over ≥16 loop passes. A dump overrun → "cut short
after i of n".
*Source:* `components/can_gateway/__init__.py:1645-1649`; `components/can_gateway/can_gateway.cpp:670-727`,
`:1043-1047`, `:1098-1101`, `:1117-1123`; `components/can_gateway/can_gateway.h:634`;
`components/can_gateway/gateway_core.h:681-725`

**CG-STAT-8** — The hardware filter offload shall engage only when the build has no
`USE_CAN_GATEWAY_STATS`, the port has no `last_frame` sensor and no ISR hook, and the route
has exactly one accept rule without an RTR check, `default_action: drop`, and is not marked
observed (CG-ENT-3, CG-TRG-1, CG-LOG-1, decode subscription).
*Acceptance:* `dump_config` shows "Hardware filter offload: YES" only for that shape. Any listed diagnostic
turns it to NO.
*Source:* `components/can_gateway/can_gateway.cpp:279-311`, `:1137-1145`

### Log tap (CG-LOG)

**CG-LOG-1** — A port with `log_tap: true` shall allocate its RX tap ring (depth
`log_tap_queue_depth`, shared by all tapped ports) before its node is enabled. It shall expose
the ring through `log_tap_ring()` (null on an untapped port) and mark its outbound route
observed.
*Acceptance:* a tapped port has a non-null ring at the first RX ISR. An untapped one returns
null.
*Source:* `components/can_gateway/can_gateway.cpp:196-213`; `components/can_gateway/can_gateway.h:337-347`

**CG-LOG-2** — Every frame a tapped port retrieves shall be pushed as a 20-byte `TapRecord`: an
ISR timestamp (`esp_timer` µs, truncated to 32 bits), `can_id`, DLC, data, flags (extended,
RTR, `SHED` only on the three early gates: switch off, destination bus-off, no route TX slot)
and `source` = port index. This covers forwarded, filtered and shed frames, and frames on a
route-less port even with no other consumer. An RTR record carries the received DLC (clamped
to 8) and zero data bytes.
*Acceptance:* a route-less port with only `log_tap` receives and records the frame. A frame shed
with the switch off is recorded with `SHED`. An RTR frame over stale buffer bytes is recorded
with its DLC and eight zero bytes, on the forward, shed and route-less paths.
*Source:* `components/can_gateway/can_gateway.h:460-484`; `components/can_gateway/can_gateway.h:483-506`;
`components/can_gateway/can_gateway.cpp:735-751`, `:761-778`, `:912-929`;
`components/can_gateway/gateway_core.h:830-848`

**CG-LOG-3** — With `log_tap_tx: true`, each *successful* TX completion on the port shall be
pushed to a separate SPSC ring (depth `log_tap_tx_queue_depth`) with the `TX` flag. RTR records
carry no data. A failed completion shall not be tapped.
*Acceptance:* a failed TX → no tap record, `tx_fail` += 1. A successful TX → one `TX` record.
*Source:* `components/can_gateway/can_gateway.cpp:934-959`; `components/can_gateway/can_gateway.h:344-353`

**CG-LOG-4** — A full tap ring shall drop the new record, never block the ISR, and count the
drop in `log_tap_dropped()` (RX and TX summed). Accepted records shall be counted per ring
(`log_tap_rx_accepted()`, `log_tap_tx_accepted()`).
*Acceptance:* a ring of depth N with N+k pushes and no drain → accepted N, dropped k, and the
first N records in order.
*Source:* `components/can_gateway/can_gateway.h:351-359`, `:472-475`; `components/can_gateway/can_gateway.cpp:952-956`

## 7. Traceability

Host tests are named as the harness prints them; `.inc` cases run in the glue binary named in
brackets. Status: **covered** (the tests assert the acceptance criterion), **partial** (they assert
part of it; the GAP line names the rest), **GAP (host|compile|bench)**.

| ID | Test(s) | Status |
|---|---|---|
| CG-ISR-1 | `tests/can_gateway/test_runtime_contracts.py::test_runtime_codegen_emits_cache_safety_and_route_pool_size`, `::test_isr_entrypoints_and_reachable_helpers_have_iram_annotations`; `tests/isr_flash_calls/test_isr_flash_calls.py::test_flash_call_graph`; `.github/workflows/ci.yml` (Compile bench image → Check bench ELF for ISR flash calls) | partial: host configuration, annotations and direct call paths in the bench ELFs. **GAP (bench)**: forwarding through an OTA write without a cache panic. |
| CG-ISR-2 | `tests/can_gateway/test_runtime_contracts.py::test_isr_bodies_do_not_log_allocate_block_or_lock_and_shims_return_false` | covered |
| CG-ISR-3 | `tests/host/test_glue_gateway_port.cpp: gateway_state_isr_defers_bus_off_and_recovery_effects_to_loop`; `tests/can_gateway/test_runtime_contracts.py::test_isr_bodies_do_not_log_allocate_block_or_lock_and_shims_return_false` | covered |
| CG-ISR-4 | `tests/host/test_glue_gateway_rx.cpp: gateway_route_less_statistics_only_receives`, `gateway_route_less_snapshot_only_receives`, `gateway_route_less_observe_only_receives`, `gateway_route_less_log_tap_only_receives`, `gateway_route_less_hook_only_receives`, `gateway_route_less_without_consumers_discards`; `tests/can_gateway/test_log_tap.py::test_rx_isr_no_route_branch_consults_the_tap_ring`; `tests/can_gateway/test_isr_hook.py::test_hook_arms_a_route_less_port` | covered |
| CG-ISR-5 | `tests/can_gateway/test_isr_hook.py::test_isr_hook_is_fully_conditional_and_first_rx_tap`; `tests/host/test_glue_gateway_forward.cpp: gateway_forward_taps_see_wire_before_patch_and_filter`, `gateway_forward_shed_gates_are_ordered_and_keep_all_rx_taps`; the six `gateway_route_less_*` cases above | partial: hook order, pre-patch taps and early-gate SHED flags. **GAP (host)**: the absence of SHED on filtered, late tx_full and route-less records; see CG-LOG-2's GAP. |
| CG-ISR-6 | `tests/host/test_glue_gateway_forward.cpp: gateway_forward_shed_gates_are_ordered_and_keep_all_rx_taps` | covered |
| CG-ISR-7 | `tests/host/test_rules.cpp: patch_process_frame_leaves_dlc_out_of_scope`; `tests/host/test_glue_gateway_forward.cpp: gateway_forward_normalizes_data_dlc_but_preserves_rtr_dlc`, `gateway_forward_shed_gates_are_ordered_and_keep_all_rx_taps`, `gateway_forward_refusal_filter_and_failed_retrieve_release_slot`, `gateway_forward_taps_see_wire_before_patch_and_filter`, `gateway_forward_and_inject_share_destination_admission_limit`, `gateway_forward_full_destination_keeps_rx_consumers` | covered |
| CG-ISR-8 | `tests/host/gateway_hal_test.inc: v2_untracked_completion_refuses_release_and_counts` [glue_gateway_hal_v2], `hal_forward_completion_returns_only_its_original_route_slot`, `hal_completion_checks_original_owner_before_pool_release` [both glue_gateway_hal_v1/v2]; `tests/host/test_tap.cpp: tap_rx_and_tx_producers_keep_records_intact_in_their_own_spsc_rings`; `tests/host/test_glue_gateway_forward.cpp: gateway_tx_done_taps_success_only` | covered |
| CG-ISR-9 | `tests/host/test_observe.cpp: observe_ring_overflow_sheds_the_newest_and_keeps_content`, `observe_ring_peek_leaves_the_record_until_commit`, `observe_ring_preserves_arrival_order`; `tests/host/test_tap.cpp: tap_ring_sheds_newest_when_full`, `tap_ring_spsc_survives_a_real_thread`; `tests/host/test_ring_wrap.cpp: observe_ring_depth48_threaded_rollover`; `tests/host/test_snapshot.cpp: snapshot_ring_overwrites_the_oldest_and_counts_the_misses`; `tests/host/test_glue_gateway_forward.cpp: gateway_observe_membership_padding_and_overflow_are_applied_in_isr` | covered |
| CG-ISR-10 | `tests/can_gateway/test_isr_hook.py::test_isr_hook_is_fully_conditional_and_first_rx_tap`, `::test_hook_arms_a_route_less_port`; `tests/host/test_glue_gateway_port.cpp: gateway_hook_disables_offload_for_route_rejected_id`; `tests/host/test_glue_gateway_rx.cpp: gateway_route_less_hook_only_receives`; `tests/host/test_glue_gateway_forward.cpp: gateway_hook_inject_is_refused_with_loop_task_handle` | covered |
| CG-ISR-11 | `tests/host/gateway_hal_test.inc: v2_loop_and_batch_callbacks_overlap_on_real_threads` [glue_gateway_hal_v2] (exclusion modeled by a mutex) | partial. **GAP (bench)**: both ports' interrupts on the loop task's core at one priority. |
| CG-ISR-12 | `tests/host/test_idle_notify.cpp`, `tests/can_gateway/test_idle_notify.py`, bench ELF ISR call graph | host and codegen covered, bench pending |
| CG-RX-1 | `tests/host/test_glue_gateway_rx.cpp: gateway_subscribe_after_start_is_refused` | covered |
| CG-RX-2 | `tests/host/test_glue_gateway_rx.cpp: gateway_subscribe_after_start_is_refused`, `gateway_observed_forwarding_start_marks_route_and_disables_offload` | covered |
| CG-RX-3 | `tests/host/test_observe.cpp: subscribed_set_keys_separate_standard_and_extended`, `subscribed_set_deduplicates_and_stays_searchable`, `subscribed_set_reports_full_only_for_new_keys`, `subscribed_set_handles_the_extreme_ids`, `subscribed_set_empty_contains_nothing`, `subscriber_matches_respects_frame_type`; `tests/host/test_glue_gateway_forward.cpp: gateway_observe_membership_padding_and_overflow_are_applied_in_isr`, `gateway_observe_setup_warns_for_surplus_and_never_dispatches_it` | covered |
| CG-RX-4 | `tests/host/test_observe.cpp: observe_ring_round_trips_every_field`; `tests/host/test_glue_gateway_forward.cpp: gateway_observe_membership_padding_and_overflow_are_applied_in_isr`, `gateway_rtr_observation_and_log_tap_carry_no_stale_bytes` | covered |
| CG-RX-5 | `tests/host/test_observe.cpp: dispatch_delivers_in_registration_order_to_matching_subscribers`, `dispatch_to_no_subscribers_is_a_no_op`, `observe_ring_preserves_arrival_order`; `tests/host/test_glue_gateway_rx.cpp: gateway_subscribe_after_start_is_refused` (drain delivers); `tests/host/test_glue_gateway_forward.cpp: gateway_observe_drain_is_bounded_in_frames_and_preserves_order` | covered |
| CG-RX-6 | `tests/host/test_observe.cpp: observe_ring_overflow_sheds_the_newest_and_keeps_content`; `tests/can_gateway/test_single_bus.py::test_v23_max_frames_per_loop_defaults_to_depth`; `tests/host/test_glue_gateway_forward.cpp: gateway_observe_membership_padding_and_overflow_are_applied_in_isr` | covered |
| CG-RX-7 | `tests/host/test_glue_gateway_forward.cpp: gateway_forward_shed_gates_are_ordered_and_keep_all_rx_taps`, `gateway_forward_full_destination_keeps_rx_consumers` | covered |
| CG-RX-8 | `tests/host/test_glue_gateway_port.cpp: gateway_hook_disables_offload_for_route_rejected_id`; `tests/host/test_glue_gateway_port.cpp: gateway_offload_each_runtime_disqualifier_blocks_filter`; `tests/host/test_glue_gateway_forward.cpp: gateway_statistics_build_never_offloads_a_filter`; `tests/host/test_glue_gateway_rx.cpp: gateway_observed_forwarding_start_marks_route_and_disables_offload` | covered |
| CG-RX-9 | `tests/host/test_glue_gateway_forward.cpp: gateway_observe_wakes_the_loop_once_per_drain_and_rearms_a_bounded_drain` | covered |
| CG-TX-1 | `tests/docs/test_architecture.py::test_tx_matrix_covers_every_action`; `tests/can_gateway/test_runtime_contracts.py::test_transmit_has_one_gateway_choke_point` | covered |
| CG-TX-2 | `tests/host/test_glue_gateway_port.cpp: gateway_start_failure_persists_reason_and_never_wires_routes`, `gateway_inject_refused_before_running` | covered |
| CG-TX-3 | `tests/host/test_rules.cpp: rules_first_match_wins_accept_before_drop`, `rules_first_match_wins_drop_before_accept`, `rules_standard_rule_never_matches_extended_frame`, `rules_extended_rule_never_matches_standard_frame`, `rules_no_match_honours_default_action`, `rules_drop_rule_skips_its_patch`, `patch_and_or_applied_below_dlc_only`, `patch_rtr_frame_gets_new_id_but_keeps_payload`, `patch_process_frame_leaves_dlc_out_of_scope`; `tests/host/test_e2e.cpp: e2e_process_frame_patches_and_repairs`, `e2e_short_frame_is_left_alone` | covered |
| CG-TX-4 | `tests/host/test_patch.cpp: banks_flip_is_atomic_old_visible_until_commit`, `banks_reader_never_aliases_the_staging_bank`; `tests/host/test_glue_gateway_patch.cpp: rule_patch_changes_are_invisible_until_commit`, `rule_patch_drives_a_live_rule_through_process_frame`, `rule_patch_set_signal_disable_restores_pass_through`, `rule_patch_set_signal_cannot_leave_the_declared_bits`, `rule_patch_foreign_writer_is_refused_while_loop_reads`, `rule_patch_foreign_commit_cannot_publish_loop_stage`, `rule_patch_isr_with_loop_handle_cannot_stage_or_commit` | covered |
| CG-TX-5 | `tests/host/test_glue_gateway_port.cpp: gateway_inject_header_masks_clamps_and_zeroes_rtr_payload` | covered |
| CG-TX-6 | `tests/host/test_glue_gateway_port.cpp: gateway_inject_switch_rechecked_in_critical_section`, `gateway_admission_counts_mounted_and_queued_together`, `gateway_inject_driver_refusal_logs_driver_not_queue`; `tests/host/test_glue_gateway_port.cpp: gateway_inject_bus_off_rechecked_inside_critical_section` | covered |
| CG-TX-7 | `tests/host/test_glue_gateway_port.cpp: gateway_admission_counts_mounted_and_queued_together`; `tests/can_gateway/test_variants.py::test_c5_batch_does_not_inflate_total_admission_or_pool_sizing`; `tests/host/test_glue_gateway_forward.cpp: gateway_forward_and_inject_share_destination_admission_limit` | covered |
| CG-TX-8 | `tests/can_gateway/test_slot_sizing.py::test_default_queue_keeps_the_historic_floor`, `::test_tiny_queue_falls_back_to_the_minimum`, `::test_pool_follows_the_deepest_tx_queue`, `::test_cyclic_sends_still_raise_the_floor`, `::test_deepest_queue_wins_over_cyclic_count`; `tests/host/test_slots.cpp: slot_pool_acquires_every_slot_then_reports_exhaustion`; `tests/can_gateway/test_runtime_contracts.py::test_runtime_codegen_emits_cache_safety_and_route_pool_size` | covered |
| CG-TX-9 | `tests/host/gateway_hal_test.inc: hal_forward_completion_returns_only_its_original_route_slot`, `hal_completion_checks_original_owner_before_pool_release`, `hal_completion_refuses_foreign_route_destination` [glue_gateway_hal_v1/v2]; `tests/host/test_slots.cpp: slot_pool_double_release_frees_a_slot_only_once` | covered |
| CG-TX-10 | `tests/host/gateway_hal_test.inc: v2_recovery_replay_keeps_payload_and_drains_pool` [glue_gateway_hal_v2], `v1_bus_off_reclaims_one_and_lazy_completion_self_heals` [glue_gateway_hal_v1]; `tests/host/test_glue_gateway_port.cpp: gateway_start_config_preserves_retry_and_controller_modes` | covered |
| CG-TX-11 | `tests/host/gateway_hal_test.inc: v1_bus_off_reclaims_one_and_lazy_completion_self_heals`, `v1_eager_reclaim_checks_pool_owner_before_pop` [glue_gateway_hal_v1], `v2_bus_off_mounted_batch_and_queued`, `v2_completion_before_loop_reclaim_thread`, `v2_completion_after_loop_reclaim_thread`, `v2_out_of_order_batch_preserves_other_driver_owners` [glue_gateway_hal_v2]; `tests/host/test_slots.cpp: tracker_reclaims_each_orphan_exactly_once`, `tracker_reclaim_head_then_complete_never_double_releases`; `tests/host/test_slots_v2.cpp: v2_tracker_all_batch_orders_keep_other_owners` | covered |
| CG-TX-12 | `tests/host/test_glue_gateway_senders.cpp: gateway_cyclic_cadence_tracks_phase_with_jitter`, `gateway_cyclic_refused_ticks_and_stall_do_not_burst_or_retry`, `gateway_cyclic_disabled_setup_and_stop_leave_no_timer`, `gateway_cyclic_retries_backpressure_once_then_keeps_phase`, `gateway_cyclic_retries_at_most_once_per_ms_until_next_period`, `gateway_cyclic_stop_inside_inject_cancels_the_executing_timeout`, `gateway_cyclic_restart_inside_inject_leaves_only_the_restart_timer`, `gateway_cyclic_failed_gateway_does_not_send_or_rearm` | covered |
| CG-TX-13 | `tests/host/test_glue_gateway_senders.cpp: gateway_send_action_calls_inject_once_with_id_and_data` (continuation is structural: void `play`; synchronous automation adapter) | covered |
| CG-TX-14 | `tests/host/test_glue_gateway_port.cpp: gateway_tx_state_listen_only_ignores_switch` (inject refused both ways); `tests/host/test_glue_gateway_port.cpp: gateway_start_config_preserves_retry_and_controller_modes` | covered |
| CG-TX-15 | `tests/host/gateway_priority_test.inc` (both HAL builds); `tests/can_gateway/test_runtime_contracts.py`; `tests/hil/test_rig_v2.py::test_ring_uses_priority_on_every_transmitting_port` | host covered, bench pending |
| CG-HLT-1 | `tests/host/test_port_health.cpp: port_health_mapping`; `tests/host/test_glue_gateway_port.cpp: gateway_health_follows_setup_and_bus_off`, `gateway_start_failure_persists_reason_and_never_wires_routes` | covered |
| CG-HLT-2 | `tests/host/test_tx_gate.cpp: tx_state_mapping`, `port_tx_state_listen_only_ignores_switch`; `tests/host/test_glue_gateway_port.cpp: gateway_tx_state_follows_switch_health_unchanged`, `gateway_tx_state_listen_only_ignores_switch`, `gateway_inject_null_switch_is_off` | covered |
| CG-HLT-3 | `tests/host/test_port_health.cpp: health_watch_initial_up_no_edge`, `health_watch_one_edge_per_transition`, `health_watch_down_to_down_no_edge`; `tests/host/test_tx_gate.cpp: health_watch_tx_off_edges` | covered |
| CG-HLT-4 | `tests/host/test_glue_gateway_port.cpp: gateway_bus_off_initial_state_and_recovery_are_published`; `tests/host/test_glue_gateway_port.cpp: gateway_state_isr_defers_bus_off_and_recovery_effects_to_loop` | covered |
| CG-HLT-5 | `tests/host/test_glue_gateway_port.cpp: gateway_bus_off_initial_state_and_recovery_are_published`, `gateway_state_isr_defers_bus_off_and_recovery_effects_to_loop`, `gateway_recovers_once_via_warning_or_passive` | covered |
| CG-HLT-6 | `tests/host/test_backoff.cpp: backoff_constants_match_the_documented_schedule`, `backoff_doubles_then_saturates_at_the_cap`, `backoff_should_attempt_fires_exactly_once`, `backoff_stable_tick_resets_only_after_the_full_window`, `backoff_bus_off_inside_the_window_voids_the_measurement`, `backoff_full_dead_bus_settles_at_the_cap`, `backoff_due_time_is_millis_wrap_safe`, `backoff_stable_window_is_millis_wrap_safe`; `tests/host/test_glue_gateway_port.cpp: gateway_loop_attempts_recovery_only_when_bus_off_and_due` | covered |
| CG-HLT-7 | `tests/host/test_glue_gateway_port.cpp: gateway_bus_off_initial_state_and_recovery_are_published` | covered |
| CG-HLT-8 | `tests/host/test_glue_gateway_port.cpp: gateway_inject_refused_before_running`, `gateway_health_follows_setup_and_bus_off`, `gateway_inject_before_start_reports_wrong_task_after_start_not_running` | covered |
| CG-HLT-9 | `tests/host/test_glue_transport_runtime.cpp: isotp_port_down_aborts_tx_once_and_refuses_send`, `isotp_switch_off_cause_once_per_transition`, `isotp_listen_only_port_unaffected_by_switch_as_is`, `isotp_healthy_no_health_lines`, `ccp_port_down_fails_in_flight_once`, `ccp_switch_off_cause_once_per_transition`, `ccp_healthy_no_health_lines`; `tests/host/test_glue_uds_hub.cpp: uds_hub_port_down_refuses_actions_and_drops_queue_no_replay`, `uds_hub_switch_off_cause_once_per_transition`; `tests/host/test_glue_sd_logger.cpp: sd_tap_port_down_logged_once_per_transition`, `sd_tap_ignores_switch`, `sd_tap_healthy_no_health_lines`; `tests/host/test_port_health.cpp: port_health_notifier_tells_listeners_edges_only_and_ignores_overflow`; `tests/host/test_glue_gateway_statistics.cpp: gateway_loop_reports_port_health_edges_to_listeners` | covered (against a stub port; CG-HLT-2 covers the real accessor) |
| CG-GATE-1 | `tests/host/test_glue_gateway_port.cpp: gateway_inject_rejects_other_task_before_touching_tracker` (inject admitted with no switch write); `tests/host/test_glue_gateway_diagnostics.cpp: gateway_diagnostics_real_gateway_default_is_enabled` | covered |
| CG-GATE-2 | `tests/host/test_glue_gateway_switch.cpp: gateway_switch_restore_preserves_physical_forwarding`, `gateway_switch_restore_modes_follow_stock_semantics`, `gateway_switch_setup_priority_precedes_gateway` | covered |
| CG-GATE-3 | `tests/host/test_glue_gateway_port.cpp: gateway_inject_refused_while_switch_off`, `gateway_inject_switch_rechecked_in_critical_section`, `gateway_inject_switch_off_refused_before_slot_acquisition`; `tests/host/test_glue_gateway_forward.cpp: gateway_forward_shed_gates_are_ordered_and_keep_all_rx_taps` | partial: inject and forwarding host gates and RX taps. **GAP (bench)**: no frame on the wire beyond the admitted residue after switch-off, under traffic. |
| CG-GATE-4 | `tests/host/test_glue_gateway_switch.cpp: gateway_switch_logs_once_per_write` | covered |
| CG-GATE-5 | `tests/host/test_tx_gate.cpp: inject_gate_order`; `tests/host/test_glue_gateway_port.cpp: gateway_inject_rejects_other_task_before_touching_tracker`, `gateway_inject_refused_before_running`, `gateway_inject_switch_off_refused_before_slot_acquisition`, `gateway_inject_null_switch_is_off`, `gateway_tx_state_listen_only_ignores_switch` | covered |
| CG-GATE-6 | `tests/host/test_glue_gateway_port.cpp: gateway_inject_rejects_other_task_before_touching_tracker`; `tests/host/test_glue_gateway_forward.cpp: gateway_hook_inject_is_refused_with_loop_task_handle`; `tests/host/test_glue_gateway_statistics.cpp: gateway_statistics_periodic_lines_seed_and_interval` | covered |
| CG-GATE-7 | `tests/host/test_tx_gate.cpp: inject_refusal_strings_stable`; `tests/host/test_glue_gateway_port.cpp: gateway_inject_refused_while_switch_off`, `gateway_inject_switch_off_debug_does_not_mask_warn`, `gateway_inject_warn_does_not_mask_switch_off_debug`, `gateway_inject_switch_off_debug_does_not_mask_cannot_transmit`; `tests/host/test_glue_gateway_forward.cpp: gateway_hook_inject_is_refused_with_loop_task_handle` | covered |
| CG-V1 | `tests/can_gateway/test_gateway_schema.py::test_v01_route_from_equals_to_rejected`, `::test_v01_route_to_undeclared_port_rejected`, `::test_v01_duplicate_direction_rejected`, `::test_v01_bidirectional_routes_accepted` | covered |
| CG-V2 | `tests/can_gateway/test_gateway_schema.py::test_v02_standard_id_bounds`, `::test_v02_extended_id_bounds`, `::test_v02_modify_id_checked_against_output_type`, `::test_v02_demotion_to_standard_requires_explicit_id`, `::test_v02_type_change_on_masked_rule_requires_explicit_id` | covered |
| CG-V3 | `tests/can_gateway/test_gateway_schema.py::test_v03_mask_defaults_and_bounds` | covered |
| CG-V4 | `tests/can_gateway/test_gateway_schema.py::test_v04_id_bits_outside_mask_rejected` | covered |
| CG-V5 | `tests/can_gateway/test_gateway_schema.py::test_v05_modify_with_drop_rejected` | covered |
| CG-V6 | `tests/can_gateway/test_gateway_schema.py::test_v06_patch_bytes_accepted`, `::test_v06_patch_byte_bounds_rejected`, `::test_v06_duplicate_patch_index_rejected` | covered |
| CG-V7 | `tests/can_gateway/test_gateway_schema.py::test_v07_route_to_listen_only_rejected`; `tests/can_gateway/test_on_frame.py::test_on_frame_on_a_listen_only_port_accepted` | covered |
| CG-V8 | `tests/can_gateway/test_entities.py::test_v08_route_and_port_id_together_rejected`, `::test_v08_neither_route_nor_port_id_rejected`, `::test_v08_kind_mismatch_rejected`, `::test_v08_no_subsensor_rejected`, `::test_v08_second_switch_instance_rejected` | covered |
| CG-V9 | `tests/can_gateway/test_gateway_schema.py::test_v09_bit_rate_accepted`, `::test_v09_bit_rate_rejected` | covered |
| CG-V10 | `tests/can_gateway/test_actions.py::test_v10_declared_byte_accepted`, `::test_v10_undeclared_byte_rejected`, `::test_v10_can_id_only_when_declared`, `::test_v10_can_id_outside_output_frame_type_rejected`, `::test_v10_unknown_rule_rejected`, `::test_v10_empty_action_rejected`, `::test_set_patch_rejects_more_than_eight_entries`, `::test_set_patch_rejects_duplicate_indices` | covered |
| CG-V11 | `tests/can_gateway/test_actions.py::test_v11_nine_bytes_rejected`, `::test_v11_rtr_with_data_rejected`, `::test_v11_standard_id_bound_rejected`, `::test_v11_inject_on_listen_only_rejected`; `tests/can_gateway/test_send.py::test_send_string_payload_too_long_rejected`, `::test_v22_send_on_listen_only_rejected` | covered |
| CG-V12 | `tests/can_gateway/test_gateway_schema.py::test_v12_self_test_and_listen_only_exclusive`, `::test_v12_loopback_not_offered` | covered |
| CG-V13 | — | unused |
| CG-V14 | — | unused |
| CG-V15 | `tests/can_gateway/test_gateway_schema.py::test_v15_rule_id_requires_modify` | covered |
| CG-V16 | `tests/can_gateway/test_cyclic.py::test_cyclic_rtr_with_data_rejected`, `::test_cyclic_standard_id_bound_rejected`, `::test_cyclic_nine_bytes_rejected` | covered |
| CG-V17 | `tests/can_gateway/test_single_bus.py::test_v17_zero_ports_rejected`, `::test_v17_three_ports_rejected`; `tests/can_gateway/test_gateway_schema.py::test_v01_three_ports_rejected` (the same case under a historical name); `tests/can_gateway/test_variants.py::test_two_ports_rejected_on_single_controller_chips`, `::test_rejection_names_the_variant_not_a_generic_error`, `::test_p4_is_capped_by_the_component_not_the_silicon` | covered |
| CG-V18 | `tests/can_gateway/test_single_bus.py::test_v18_single_port_with_route_rejected`, `::test_v18_two_ports_no_routes_accepted`; `tests/can_gateway/test_gateway_schema.py::test_v18_explicit_empty_routes_rejected` | covered |
| CG-V19 | `tests/can_gateway/test_decode.py::test_v19_can_id_fits_frame_type` | covered |
| CG-V20 | `tests/can_gateway/test_decode.py::test_v20_byte_signal_past_frame_rejected`, `::test_v20_byte_signal_over_32_bits_rejected`, `::test_v20_bit_signal_past_frame_rejected`, `::test_v20_both_forms_rejected`, `::test_v20_no_position_rejected`, `::test_v20_partial_byte_form_rejected`, `::test_v20_motorola_past_byte_7_rejected`, `::test_v20_motorola_32_bits_accepted` | covered |
| CG-V21 | `tests/can_gateway/test_single_bus.py::test_v21_switch_on_all_listen_only_rejected`, `::test_v21_switch_on_mixed_ports_without_routes_accepted` | covered |
| CG-V22 | `tests/can_gateway/test_send.py::test_v22_omitted_port_resolves_on_single_bus`, `::test_v22_omitted_port_two_ports_rejected` | covered |
| CG-V23 | `tests/can_gateway/test_single_bus.py::test_v23_max_frames_per_loop_defaults_to_depth`, `::test_v23_max_frames_per_loop_over_depth_rejected` | covered |
| CG-V24 | `tests/can_gateway/test_single_bus.py::test_v24_bus_load_on_pure_destination_rejected`, `::test_v24_bus_load_on_single_bus_port_accepted`, `::test_v24_bus_load_on_route_source_accepted`; `tests/can_gateway/test_statistics.py::test_bus_load_requires_route_source_port` | covered |
| CG-V25 | `tests/can_gateway/test_decode.py::test_v25_text_map_duplicate_keys_rejected`, `::test_v25_text_map_normalized_duplicate_keys_rejected`; `tests/can_gateway/test_spec_gaps.py::test_v25_text_map_requires_nonempty_mapping` | covered |
| CG-V26 | `tests/can_gateway/test_actions.py::test_v26_inject_alias_warns_deprecated`, `::test_v26_send_does_not_warn`, `::test_v26_inject_alias_warning_is_deduped`, `::test_v26_inject_alias_still_validates`, `::test_v26_inject_alias_still_generates_code` | covered |
| CG-V27 | `tests/can_gateway/test_variants.py::test_v27_c5_rejected_for_unverified_hal`, `::test_v27_rejection_names_the_reason_and_the_pointer`, `::test_v27_does_not_reject_verified_two_controller_variants`, `::test_temporary_bench_hal_opt_in_accepts_without_changing_defaults`, `::test_c5_explicit_false_is_still_rejected`; `tests/components/can_gateway/test.esp32-c5-idf.yaml` (compile) | covered |
| CG-V28 | `tests/can_gateway/test_log_tap.py::test_log_tap_defaults_off`, `::test_define_emitted_exactly_when_a_port_taps` | covered |
| CG-V29 | `tests/can_gateway/test_decode.py::test_v29_sna_wider_than_a_bit_signal_rejected`, `::test_v29_sna_wider_than_a_byte_signal_rejected`, `::test_v29_sna_all_ones_never_needs_a_width_check`, `::test_v29_sna_bad_literal_rejected`, `::test_v29_sna_negative_rejected`, `::test_v29_sna_boolean_rejected` | covered |
| CG-V30 | — | unused |
| CG-V31 | — | unused |
| CG-V32 | `tests/can_gateway/test_signal_patch.py::test_v32_value_wider_than_field_rejected`, `::test_v32_motorola_past_byte_7_rejected`, `::test_v32_intel_past_bit_63_rejected`, `::test_v32_signal_defaults_to_intel` | covered |
| CG-V33 | `tests/can_gateway/test_signal_patch.py::test_v33_e2e_defaults`, `::test_v33_crc_inside_range_rejected`, `::test_v33_crc_byte_0_needs_range`, `::test_v33_crc_first_byte_explicit_accepted`; `tests/can_gateway/test_spec_gaps.py::test_v33_reversed_crc_range_rejected` | covered |
| CG-V34 | `tests/can_gateway/test_signal_patch.py::test_v34_signal_overlapping_data_rejected`, `::test_v34_signals_overlapping_each_other_rejected`, `::test_v34_adjacent_signals_accepted` | covered |
| CG-V35 | `tests/can_gateway/test_signal_patch.py::test_v35_patched_crc_byte_rejected`, `::test_v35_e2e_without_payload_patch_rejected` | covered |
| CG-V36 | `tests/can_gateway/test_signal_patch.py::test_v36_valueless_signal_needs_rule_id`, `::test_v36_valueless_signal_with_id_accepted` | covered |
| CG-V37 | `tests/can_gateway/test_signal_patch.py::test_v37_set_signal_defaults`, `::test_v37_zero_factor_rejected`, `::test_v37_field_outside_frame_rejected` | covered |
| CG-V38 | `tests/can_gateway/test_signal_patch.py::test_v38_declared_field_accepted`, `::test_v38_undeclared_field_rejected`, `::test_v38_unknown_rule_rejected` | covered |
| CG-V39 | `tests/can_gateway/test_spec_gaps.py::test_v39_modify_requires_payload_or_id` | covered |
| CG-V40 | `tests/can_gateway/test_gateway_schema.py::test_route_filters_max_accepted`, `::test_route_filters_over_max_rejected`, `::test_route_filters_empty_rejected` | covered |
| CG-V41 | `tests/can_gateway/test_log_tap.py::test_log_tap_tx_rejected_without_log_tap`, `::test_log_tap_tx_accepted_with_log_tap` | covered |
| CG-V42 | `tests/can_gateway/test_cyclic.py::test_cyclic_undeclared_port_rejected`, `::test_cyclic_listen_only_port_rejected`, `::test_cyclic_interval_zero_rejected`, `::test_cyclic_count_capped`, `::test_set_cyclic_data_nine_bytes_rejected`; `tests/can_gateway/test_spec_gaps.py::test_v42_cyclic_enabled_by_default` | covered |
| CG-V43 | `tests/can_gateway/test_variants.py::test_variant_without_twai_rejected`; `tests/can_gateway/test_spec_gaps.py::test_v43_framework_rejected`, `tests/can_gateway/test_spec_gaps.py::test_v43_esp32_can_conflict` | covered |
| CG-V44 | `tests/can_gateway/test_on_frame.py::test_on_frame_on_a_listen_only_port_accepted`; `tests/can_gateway/test_spec_gaps.py::test_v44_listen_only_default` | partial: GAP (bench) — a listen-only port never ACKs (a lone sender gets no ACK) |
| CG-V45 | `tests/isotp/test_schema.py::test_send_on_listen_only_port_rejected`, `::test_passive_instance_on_listen_only_port_accepted`; `tests/uds/test_tx_gates.py::test_polled_binding_on_listen_only_transport_rejected`, `::test_request_actions_on_listen_only_transport_rejected`; `tests/ccp/test_schema.py::test_tx_action_on_listen_only_port_rejected`, `::test_passive_hub_on_listen_only_port_accepted` | covered |
| CG-V46 | `tests/can_gateway/test_log_tap.py::test_log_tap_tx_queue_depth_defaults_and_accepts_a_small_ring`, `::test_log_tap_tx_queue_depth_rejects_an_unsafe_or_unbounded_size`; `tests/can_gateway/test_variants.py::test_temporary_bench_hal_opt_in_accepts_without_changing_defaults` (tx_queue_depth 8); `tests/can_gateway/test_spec_gaps.py::test_v46_scalar_defaults_and_bounds`, `tests/can_gateway/test_spec_gaps.py::test_v46_port_flag_defaults` | covered |
| CG-V47 | `tests/can_gateway/test_slot_sizing.py::test_default_queue_keeps_the_historic_floor`, `::test_tiny_queue_falls_back_to_the_minimum`, `::test_pool_follows_the_deepest_tx_queue`, `::test_cyclic_sends_still_raise_the_floor`, `::test_deepest_queue_wins_over_cyclic_count`; `tests/can_gateway/test_spec_gaps.py::test_v47_codegen_pool_defines` | covered |
| CG-V48 | `tests/can_gateway/test_decode.py::test_v48_128_distinct_ids_across_platforms_accepted`, `::test_v48_129th_distinct_id_rejected_naming_port_and_entity`, `::test_v48_shared_ids_do_not_consume_capacity`, `::test_v48_cap_is_per_port`, `::test_v48_long_surplus_list_is_truncated`, `::test_v48_decode_isotp_and_ccp_keys_share_the_cap`, `::test_v48_counts_a_literal_ccp_daq_read_dto_id_not_a_template`, `::test_v48_on_frame_port_is_exempt`, `::test_v48_key_shared_by_decode_and_isotp_counts_once`, `::test_v48_key_shared_across_platforms_counts_once` | covered |
| CG-ENT-1 | `tests/can_gateway/test_decode.py::test_byte_aligned_accepted`, `::test_binary_sensor_bit_accepted`, `::test_text_sensor_map_accepted`; `tests/can_gateway/test_entities.py::test_v08_route_counters_accepted`, `::test_v08_bus_off_binary_sensor_accepted`, `::test_v08_last_frame_text_sensor_accepted` | covered |
| CG-ENT-2 | `tests/can_gateway/test_entities.py::test_sensor_kind_order_locked`, `::test_sensor_kind_order_matches_cpp_enum`; `tests/host/test_glue_gateway_diagnostics.cpp: gateway_diagnostics_hub_publishes_matching_counters` | covered |
| CG-ENT-3 | `tests/host/test_glue_gateway_diagnostics.cpp: gateway_diagnostics_observed_route_and_snapshot_disable_offload` | covered |
| CG-ENT-4 | `tests/host/test_glue_gateway_port.cpp: gateway_bus_off_initial_state_and_recovery_are_published` | covered |
| CG-ENT-5 | `tests/host/test_snapshot.cpp: snapshot_ring_returns_the_newest_not_the_oldest`, `snapshot_ring_second_read_without_a_push_is_false`; `tests/can_gateway/test_entities.py::test_v08_last_frame_text_sensor_accepted`; `tests/host/test_glue_gateway_diagnostics.cpp: gateway_diagnostics_last_frame_throttle_and_format` | covered |
| CG-ENT-6 | `tests/can_gateway/test_entities.py::test_switch_defaults_unchanged`; `tests/host/test_glue_gateway_switch.cpp: gateway_switch_setup_priority_precedes_gateway` | covered |
| CG-DEC-1 | `tests/host/test_observe.cpp: subscriber_matches_respects_frame_type`, `subscribed_set_keys_separate_standard_and_extended`, `dispatch_delivers_in_registration_order_to_matching_subscribers`; `tests/host/test_glue_gateway_rx.cpp: gateway_subscribe_after_start_is_refused` | covered |
| CG-DEC-2 | `tests/host/test_observe.cpp: subscribed_set_reports_full_only_for_new_keys`, `subscribed_set_deduplicates_and_stays_searchable`; `tests/host/test_glue_gateway_diagnostics.cpp: gateway_diagnostics_subscription_overflow_warns_and_never_dispatches`, `gateway_diagnostics_subscription_overflow_on_frame_port_is_silent_and_dispatches`; `tests/can_gateway/test_decode.py::test_v48_129th_distinct_id_rejected_naming_port_and_entity`, `::test_v48_decode_isotp_and_ccp_keys_share_the_cap`, `::test_v48_on_frame_port_is_exempt` | covered |
| CG-DEC-3 | `tests/host/test_glue_gateway_decode.cpp: gateway_decode_rtr_after_data_never_publishes`; `tests/host/test_glue_gateway_decode.cpp: gateway_decode_short_frames_never_publish` | covered |
| CG-DEC-4 | `tests/host/test_decode.cpp: decode_bytes_little_endian_vectors`, `decode_bytes_big_endian_vectors`, `decode_bits_vectors`, `decode_bits_motorola_vectors`, `decode_bits_motorola_byte_aligned_matches_extract_bytes`, `decode_byte_aligned_and_bit_forms_agree_where_they_overlap` | covered |
| CG-DEC-5 | `tests/host/test_decode.cpp: decode_sign_extend_vectors`, `decode_sign_extend_composes_with_extraction` | covered |
| CG-DEC-6 | `tests/host/test_decode.cpp: decode_sna_all_ones_per_width`, `decode_sna_is_tested_before_sign_extension`, `decode_sna_explicit_matches_only_that_value`, `decode_sna_disabled_never_matches`; `tests/host/test_glue_gateway_decode.cpp: gateway_decode_explicit_throttle_and_sna_preserved` | covered |
| CG-DEC-7 | `tests/host/test_glue_gateway_decode.cpp: gateway_decode_no_filters_remains_change_only`, `gateway_decode_filters_receive_steady_samples`, `gateway_decode_explicit_throttle_and_sna_preserved` | covered |
| CG-DEC-8 | `tests/host/test_glue_gateway_decode.cpp: gateway_decode_binary_bit_13_uses_byte_1_bit_5` | covered |
| CG-DEC-9 | `tests/can_gateway/test_decode.py::test_enum_map_escapes_cpp_control_characters`; `tests/host/test_glue_gateway_decode.cpp: gateway_decode_text_map_and_unmapped_hex` | covered |
| CG-DEC-10 | `tests/host/test_glue_gateway_diagnostics.cpp: gateway_diagnostics_decode_sees_pre_patch_bytes` | covered |
| CG-DEC-11 | `tests/can_gateway/test_dbc2yaml.py::test_intel_signal_maps_straight_to_bit_offsets`, `::test_motorola_non_byte_aligned_uses_the_bit_level_big_form`, `::test_motorola_byte_aligned_uses_the_byte_form`, `::test_motorola_leaving_the_frame_is_refused`, `::test_sna_is_omitted_when_all_ones_is_a_real_enum_value`, `::test_generated_yaml_is_parseable_and_carries_the_geometry`, `::test_undecodable_signals_are_absent_from_the_output_not_silently_wrong`; `tests/can_gateway/test_dbc2yaml.py::test_generated_yaml_passes_sensor_schema` | covered |
| CG-TRG-1 | `tests/can_gateway/test_on_frame.py::test_empty_on_frame_block_still_costs_observe_all`; `tests/components/can_gateway/test-sniffer.esp32-c6-idf.yaml` (compile); `tests/host/test_glue_gateway_diagnostics.cpp: gateway_diagnostics_trigger_observes_route_and_drain_is_bounded` | covered |
| CG-TRG-2 | `tests/can_gateway/test_on_frame.py::test_on_frame_delayed_codegen_uses_owning_argument`; `tests/host/test_glue_gateway_frame_data.cpp: gateway_frame_data_copy_outlives_source_and_preserves_pointer_conversion`; `tests/host/test_glue_gateway_diagnostics.cpp: gateway_diagnostics_trigger_observes_route_and_drain_is_bounded`, `gateway_diagnostics_on_frame_rtr_gets_zero_data_and_keeps_dlc` | covered |
| CG-TRG-3 | `tests/can_gateway/test_on_frame.py::test_on_frame_on_a_listen_only_port_accepted`, `::test_on_frame_on_a_single_port_monitor_accepted`, `::test_on_frame_on_both_ports_accepted`, `::test_on_frame_at_the_component_level_rejected`, `::test_unknown_key_in_on_frame_block_rejected`, `::test_on_frame_scalar_rejected` | covered |
| CG-TRG-4 | `tests/components/can_gateway/common.yaml` (`on_bus_off`, compiled via `tests/components/can_gateway/test.esp32-c6-idf.yaml`); `tests/host/test_glue_gateway_diagnostics.cpp: gateway_diagnostics_bus_off_callbacks_once_per_edge` | covered |
| CG-STAT-1 | `tests/host/test_glue_gateway_diagnostics.cpp: gateway_diagnostics_rx_counts_each_outcome_once` | covered |
| CG-STAT-2 | `tests/host/test_glue_gateway_diagnostics.cpp: gateway_diagnostics_error_deltas_ignore_falls_and_count_failures`, `gateway_fifo_loss_sensors_without_statistics`; `tests/host/test_glue_gateway_port.cpp: gateway_inject_driver_refusal_logs_driver_not_queue`, `gateway_inject_switch_off_debug_does_not_mask_warn`; `tests/host/test_glue_gateway_statistics.cpp: gateway_switch_drop_sensor_publishes_held_losses`; `tests/can_gateway/test_single_bus.py::test_tx_switch_drops_on_fifo_port_rejected` | covered |
| CG-STAT-3 | `tests/host/test_glue_gateway_diagnostics.cpp: gateway_diagnostics_failed_error_read_publishes_neither_gauge` | covered |
| CG-STAT-4 | `tests/host/test_decode.cpp: decode_frame_bit_estimate`; `tests/can_gateway/test_statistics.py::test_bus_load_sensor_accepted`; `tests/host/test_glue_gateway_statistics.cpp: gateway_statistics_bus_load_seeds_then_combines_rx_tx` | covered |
| CG-STAT-5 | `tests/host/test_observe.cpp: observe_ring_overflow_sheds_the_newest_and_keeps_content`, `observe_ring_preserves_arrival_order`; `tests/host/test_glue_gateway_diagnostics.cpp: gateway_diagnostics_observation_counts_overflow_and_keeps_order` | covered |
| CG-STAT-6 | `tests/can_gateway/test_statistics.py::test_statistics_defaults`, `::test_statistics_log_disabled_accepted`; `tests/host/test_glue_gateway_statistics.cpp: gateway_statistics_periodic_lines_seed_and_interval`, `gateway_statistics_pending_set_warns_and_restarts_at_first_port`, `gateway_statistics_merged_port_line_fits_budget_at_max_counters` | covered |
| CG-STAT-7 | `tests/can_gateway/test_statistics.py::test_statistics_id_timings`, `::test_statistics_id_timings_max_bounds_rejected`; `tests/host/test_glue_gateway_statistics.cpp: gateway_statistics_id_mean_overflow_and_one_line_per_pass` | covered |
| CG-STAT-8 | `tests/host/test_glue_gateway_port.cpp: gateway_hook_disables_offload_for_route_rejected_id`; `tests/components/can_gateway/test-bridge.esp32-c6-idf.yaml` (compile, offload body); `tests/host/test_glue_gateway_diagnostics.cpp: gateway_diagnostics_observed_route_and_snapshot_disable_offload`, `tests/host/test_glue_gateway_statistics.cpp: gateway_statistics_build_disables_offload` | covered |
| CG-LOG-1 | `tests/can_gateway/test_log_tap.py::test_tap_only_port_accepted`, `::test_tap_only_single_port_accepted`, `::test_define_emitted_exactly_when_a_port_taps`; `tests/host/test_glue_gateway_diagnostics.cpp: gateway_diagnostics_tap_exists_at_enable_and_observes_route` | covered |
| CG-LOG-2 | `tests/host/test_glue_gateway_rx.cpp: gateway_route_less_log_tap_only_receives`; `tests/can_gateway/test_log_tap.py::test_rx_isr_no_route_branch_consults_the_tap_ring`; `tests/host/test_tap.cpp: tap_record_is_twenty_bytes`, `tap_flags_are_distinct_bits`; `tests/host/test_glue_gateway_diagnostics.cpp: gateway_diagnostics_shed_tap_flags_source_and_rx_overflow`; `tests/host/test_glue_gateway_forward.cpp: gateway_rtr_observation_and_log_tap_carry_no_stale_bytes` | partial: early-gate SHED, route-less receipt and RTR data. **GAP (host)**: characterize the absence of SHED on filtered, late tx_full and route-less records. |
| CG-LOG-3 | `tests/host/test_tap.cpp: tap_rx_and_tx_producers_keep_records_intact_in_their_own_spsc_rings`; `tests/host/test_glue_gateway_diagnostics.cpp: gateway_diagnostics_tx_tap_success_failure_rtr_and_overflow` | covered |
| CG-LOG-4 | `tests/host/test_tap.cpp: tap_ring_sheds_newest_when_full`, `tap_ring_preserves_order`, `tap_ring_refills_after_drain`; `tests/host/test_glue_gateway_diagnostics.cpp: gateway_diagnostics_shed_tap_flags_source_and_rx_overflow`, `tests/host/test_glue_gateway_diagnostics.cpp: gateway_diagnostics_tx_tap_success_failure_rtr_and_overflow` | covered |

## 8. Divergences and open questions

Related open issues, referenced and not re-filed: [#162](https://github.com/kipp-ing/ESPCars/issues/162)
(uds: a synchronous `on_error` on a catalog-not-ready refusal; outside can_gateway, it bears on
the dependents of CG-HLT-9), #79 (drain bounded in frames), #124 (automations inside a drain).

| Item | Decision / implementation | Requirements |
|---|---|---|
| D1 (#157) | Resolved in code: reject ISR context before task APIs or TX state access, count `inject_isr_refusals`, return without logging. The hook regression is inverted. Hardware validation remains bench-pending. | CG-GATE-6, CG-GATE-7, CG-ISR-10 |
| D2 (#161) | Resolved, Jan 2026-12-08: keep `fail_retry_cnt = -1`. A bus without an ACKing peer is outside the design envelope (F-069); retries of the bounded admitted residue have no duration bound there. ARCHITECTURE row (n), the code comment and user docs record this. No runtime change. | CG-TX-10 |
| D3 (#167) | Resolved in code: every loop-observed BUS_OFF → non-bus-off edge counts as recovery once, including WARNING/PASSIVE, with callback, sensor and backoff effects. Host covers both intermediates. The IDF restarts queued TX only on a BUS_OFF → ACTIVE edge; no HAL path we know produces a direct BUS_OFF → WARNING edge (`esp_twai_onchip.c:281`, pinned IDF 5.5.6). Hardware validation remains bench-pending. | CG-HLT-5 |
| D10 (#169) | Resolved, option 1 (Jan 2026-12-08): every RulePatch writer checks the task captured during codegen initialization on the main-loop task before staging/commit. Foreign tasks are refused with rate-limited WARN; ISR calls are refused without logging. ARCHITECTURE tags the writers loop-only; real-thread host cases prove refusal. Hardware validation remains bench-pending. | CG-TX-4 |

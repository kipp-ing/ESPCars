# ESPCars architecture

This doc describes the as-is state at commit `e7629f9` (esphome 2026.11.0). It covers what no single component owns:
the graph, the execution contexts, the path of a frame across components, shared resources and every path that can
transmit. What one component does inside is in its spec and only linked here. A **rule (target)** is where the code
should go; where the code breaks one, a line says so and links the issue.

Sources are named as file + symbol, relative to `components/` unless they name another root. A PR that changes a row
updates the row in the same PR. `tests/docs/test_architecture.py` enforces the action list.

Specs: [can_gateway](can_gateway-spec.md), [isotp](isotp-spec.md), [uds](uds-spec.md), [ccp](ccp-spec.md),
[sd_logger](sd_logger-spec.md), [linbus](linbus-spec.md), [portal](portal-spec.md). Layout, commands and hard rules:
[CONVENTIONS.md](CONVENTIONS.md). Bench: [HIL.md](../tests/hil/HIL.md).

## Component graph

| Component | Depends on | Kind |
|---|---|---|
| can_gateway | `esp32` | — |
| isotp | can_gateway | hard (`isotp/__init__.py` `DEPENDENCIES`) |
| uds | isotp | hard (`uds/__init__.py` `DEPENDENCIES`) |
| ccp | can_gateway | hard (`ccp/__init__.py` `DEPENDENCIES`) |
| sd_logger | can_gateway, logger | **optional**: the CAN tap is a soft import, compiled under `USE_SD_LOGGER_CAN_TAP`. Hard is only `esp32` |
| portal | ESPHome entities, `network`, `web_server_base` | no ESPCars component |
| linbus | `esp32` | no ESPCars component |

There are no cycles. Every edge points down: protocol → transport → bus adapter.

### Interfaces between components

| From → to | Interface | Runs in |
|---|---|---|
| TWAI driver → `GatewayPort` | four C callbacks registered in `start_`, `user_ctx` = the port | TWAI ISR |
| `GatewayPort` → decode sensors, isotp, ccp | `subscribe`, `subscribe_all`, `subscribe_consumer`; `CanGatewayFrameConsumer::on_frame` called by `drain_observations_` | loop |
| isotp, uds, ccp → `GatewayPort` | `inject`, `tx_state`, `tx_ready`, `is_listen_only` on the concrete class; uds goes through `IsoTpProtocol` | loop |
| `GatewayPort` → isotp | `PortHealthListener::on_port_health_edge`, called by `PortHealthNotifier` once per up/not-up edge; isotp passes it on to uds through its own edge listener | loop |
| isotp → uds | `IsoTpConsumer`: `on_message`, `on_sent`, `on_error` | loop, inline from the drain or from the isotp loop |
| sd_logger → `GatewayPort` | consumes `log_tap_ring`, `log_tap_tx_ring` with `peek` and `commit`; reads `health` | `sdlog_tap`; `health` in the loop |
| collection server ↔ `SdLogger` | parent pointer: `collection_*` methods, ring fill, confirm queue | collection httpd |
| portal → entities | entity pointers and state callbacks; httpd ↔ loop by generation and semaphore | httpd and loop |

**The `external_components` constraint.** A config that lists `components:` can load only the components it names;
esphome's loader returns nothing for any other. A new shared component would break every
`components: [can_gateway]`-style config, like the README quick start. That is why there is no shared primitives
component (→ #125) and why `espcars_task_priorities.h` exists twice.

## Layers

| Layer | What it is | Where |
|---|---|---|
| L0 Platform | ESP-IDF drivers: TWAI, UART, SPI, ADC, httpd, FreeRTOS | — |
| L1 Cores | freestanding headers: no ESPHome, no IDF, host-testable | `gateway_core.h`, `isotp_core.h`, `uds_{catalog,decode,proto,sched}.h`, `ccp_proto.h`, `portal_core.h`, the sd_logger headers except `sd_logger.h` and `collection_server.h` |
| L2 Bus adapters | ISR and task code that owns a bus or a device | `can_gateway.{h,cpp}`, `idle_notify.cpp`, `lin_*.{h,cpp}`, `sd_logger.{h,cpp}`, `collection_server.{h,cpp}` |
| L3 Protocols | protocol state in loop context | `isotp.{h,cpp}`, `uds.{h,cpp}`, `ccp.{h,cpp}` |
| L4 ESPHome glue | entities, actions, triggers, codegen, final validation | the `.py` files, `linbus.{h,cpp}`, `portal.{h,cpp}`, and the entity classes inside L2 and L3 files |

As-is violations:

- L3 binds to the concrete `GatewayPort`, not to an interface → #152.
- Each component has its own rings → #125.
- linbus has no L1 core: `lin_protocol_handler.cpp` calls UART, timer and mutex directly.
- Some glue is tested by extracting source text instead of through a core → #148.

## Execution contexts

| Context | Stack | Who runs there | Shares data through |
|---|---|---|---|
| TWAI ISRs (YAML `interrupt_priority`, 1–3) | ISR | `handle_rx_isr` (forwarding, taps, observation), `handle_tx_done_isr`, `handle_state_change_isr`, `handle_error_isr`. The RX ISR wakes the loop once per batch of observations. On single-core variants with IDF 5.5 and 6.1 a pend wrapper (`idle_notify.cpp`) drops the driver's unused TX-idle notifications | SPSC rings, atomics; loop code masks the ISR with the port's `mux_` |
| `lin_uart_evt`, one per `linbus` | 4096 B, internal heap | LIN receive, commander headers, responses | `data_mutex_`, atomics |
| `sdlog_vcc` (optional) | 3072 B, internal heap | supply sag monitor | atomics |
| `sdlog_tap` | 3072 B, static internal | moves tap records into the record ring, polls every 5 ms, never touches the card | SPSC rings, `ring_mux_` |
| `sdlog_wr` | 8192 B, static internal | formats, writes and syncs the card; index, retention, confirms | `ring_mux_`, `index_mux_`, FATFS lock |
| portal httpd (`web_server_base`) | 4512 B, internal heap | origin and login checks, evaluation, JSON rendering ([runtime model](portal-spec.md#2-runtime-model)) | generation and semaphore for the sample, `mutex_` for actions |
| collection httpd | 8192 B, internal heap | serves log chunks from the card | FATFS lock, `backpressure_` |
| ESP Timer task | IDF | isotp STmin callback: wakes the loop. uds poll/P2 callback: enables the hub's loop | the two wake calls below |
| ESPHome main loop (`loopTask`) | 8192 B, ESPHome | every `loop()`, scheduler timeouts (cyclic sends), the observation drain, isotp/uds/ccp callbacks, all automations | — |

Priorities are in [Task priorities](#task-priorities).

### Context tags

| Tag | Meaning |
|---|---|
| **ISR** | may run in a TWAI ISR |
| **any-task** | safe from any task |
| **loop-only** | only from the ESPHome main-loop task |
| **pre-setup** | registration; only before the owner's `setup()` |

Cross-component entry points:

| Entry point | Tag | Enforced? |
|---|---|---|
| `GatewayPort::inject` | loop-only | yes: ISR context refused first and only counted, then the task handle recorded in `start_` is compared |
| `CyclicSend` timer callback → `GatewayPort::inject_task_` | loop-only | yes: the same task check |
| `RulePatch` writers (behind `can_gateway.set_patch`, `can_gateway.set_signal`) | loop-only, on the forwarding ISR's core | yes: `writer_context_` before every stage and commit |
| `GatewayPort::health`, `tx_state`, `tx_ready`, `reported_up` | loop-only | no |
| `GatewayPort::subscribe`, `subscribe_all`, `subscribe_consumer` | pre-setup | yes: refused and logged after start |
| `GatewayPort::add_health_listener` | setup | capacity only: codegen sizes the list, a surplus listener is ignored |
| `CanGateway::set_enabled` | any-task | atomic; it calls no listener, the gateway loop finds the edge |
| `GatewayPort::log_tap_ring`, `log_tap_tx_ring` | one consumer, `sdlog_tap` | by design |
| `CanGatewayFrameConsumer::on_frame`, `PortHealthListener::on_port_health_edge` | loop | by construction |
| `IsoTpProtocol::send`, `IsoTpConsumer` callbacks, `UdsHub` and `CcpHub` requests | loop-only | not at their own entry; a frame still has to pass inject's task check |
| `SdLogger` log callback | loop-only | by ESPHome: other tasks' messages are replayed on the main task |
| `LinBusComponent::update_response` | loop | bounded wait on `data_mutex_`; a timeout keeps the old response and sets the warning |

A tag on every public method is the rule (target), not today's state.

### Idle loops and what wakes them

Under bus load the main loop runs thousands of passes per second, because received frames wake it. Every component
that stays in the loop pays per pass, so an idle one takes itself out with `disable_loop()`.

| Component | Loop when idle | Stays enabled while | Enabled again by |
|---|---|---|---|
| can_gateway | runs | always: health edges, recovery, drain, statistics | — |
| isotp | **sleeps** | `has_work_`: transfer in either direction, pending flow control, parked message, error or refusal, or its view of the port differs from `reported_up` | a frame that leaves work, `send` accepted or refused for the port, port-health edge |
| uds | **sleeps** | `has_work_`: request in flight or queued, pending refusal, dirty entity, or its view or the live port state differs from the reported one; also while a due time has no armed timer | actions, `set_enabled`, isotp callbacks, port-health edge, its one-shot timer |
| portal | **sleeps** | a sample generation is owed or an action is pending | a state request or an action POST on the httpd task |
| ccp | runs | always: health edge, response timeout, DAQ teardown | — |
| sd_logger | runs | always: tap health, collection server start and retry, component warning | — |
| linbus | runs | always | an accepted subscribed frame ends the loop's wait early |

- **Port health is pushed so that a sleeper cannot miss it.** After all ports' `loop_()` the gateway feeds `tx_state()`
  to each port's `PortHealthNotifier`. The switch can be written from any task and can change back before that pass;
  therefore a listener that saw something else than `reported_up` keeps its loop enabled (CG-HLT-9).
- **Three different wakes.** `enable_loop()` is for the loop task. Any other task uses
  `enable_loop_soon_any_context()`. `wake_loop_threadsafe()` only ends the loop's wait and does **not** enable a
  sleeping component: the isotp pacing timer may use it only because an active transfer keeps that loop enabled.
- An instance that failed its PSRAM allocation stays failed; its `loop()` returns without calling `disable_loop()`,
  which would replace the failed state.

### Cross-context mechanisms

| Mechanism | Between |
|---|---|
| `ObserveRing` (SPSC). Consumer `pop`, or `peek` then `commit` once the record is stored elsewhere | ISR → loop, ISR → `sdlog_tap` |
| `SnapshotRing` (seqlock) | ISR → loop |
| `PatchBanks` (two banks, one atomic commit) | loop → forwarding ISR |
| port `mux_` around admission, tracker and held frames | loop ↔ TWAI ISR |
| record ring and text ring, short critical section (`ring_mux_`) | several tasks → `sdlog_wr` → #125 |
| linbus `data_mutex_`, waits bounded per context ([linbus spec §6](linbus-spec.md)) | `lin_uart_evt` ↔ loop |
| portal generation and semaphore (sample), `mutex_` (action results and pending slots) | httpd ↔ loop |

Rule breaks:

- User automations can run inside another component's drain: isotp when its YAML delivery storage is full, ccp in
  `finish_` → #124.
- The drain is bounded in frames, not in time → #79.

## Buffers: from the ISR to card and HTTP

```
            ┌▶ observation ring (per port) ──▶ loop: decode, isotp, ccp, triggers
 TWAI ISR ──┤
            └▶ tap rings (per port, RX and TX) ──▶ sdlog_tap ──▶ record ring ──▶ sdlog_wr ──▶ block ──▶ card
                                          log action, lambdas ──────┘                                   │
                                          ESPHome log ──▶ text ring ─────▶ sdlog_wr                     ▼
                                                          HTTP client ◀── lwIP ◀── serve block ◀── collection httpd
```

| Stage | Bytes | Memory | When full: what is lost | Counted in |
|---|---|---|---|---|
| RX observation ring, per RX-subscribed port | 16 × D, or 20 × D with `observe_timestamps`; D is the largest `observe_queue_depth` | internal heap | the new RX observation | `observe_overflow` |
| TX observation ring, per TX-subscribed port | 20 × D | internal heap | the new TX observation | `observe_tx_overflow()` |
| tap ring RX, per tapped port | 20 × `log_tap_queue_depth` | internal heap | the new frame, for the log only | `tap_dropped` |
| tap ring TX, per port with `log_tap_tx` | 20 × `log_tap_tx_queue_depth` | internal heap | the new frame, for the log only | `tap_dropped` |
| record ring, one for all sources; one slot stays free | 20 × `buffer_depth` | PSRAM when guaranteed, else static internal | **nothing from the tap**: the record waits in its tap ring. Other producers lose the new record | `dropped` (other producers) |
| text ring | 192 × `esphome_logs.buffer_depth` | static internal | the new log line | `text_dropped` |
| writer block | 4096 + one line | static internal | nothing: the writer waits for the card. A failed file loses the unwritten records in it | `write_lost` |
| isotp buffers, per instance | 2 × `max_message_size`, 3 × with a YAML `on_message` | PSRAM when guaranteed, else internal heap | a longer message is refused with an overflow flow control | `transfers_failed` |
| collection serve block | 4096 | static internal | nothing: the file is on the card, a slow client only delays the transfer | — |
| portal chunk buffer | 4096 | static internal | nothing: the httpd task waits in the send | — |

*Memory.* An ISR producer needs internal RAM: PSRAM is not reachable while the flash cache is off. Hence the rings an
ISR fills are always internal, and only task-to-task buffers move to PSRAM. "Guaranteed" means `psram:` with
`ignore_not_found: false`; a failed PSRAM allocation fails the component, there is no silent fallback to internal RAM.

*Sizing.* A ring covers `depth ÷ rate into this ring`.

- Observation: longest loop pass, at the port's rate of subscribed IDs.
- Tap: drain latency (5 ms poll plus preemption), at the port's frame rate. Card stalls are the record ring's job.
- Record ring: longest card stall at the rate of all sources together, and twice that when a transfer runs, because
  `backpressure_` throttles the transfer only from 50 % fill ([sd_logger spec §5](sd_logger-spec.md), D3).
- Behind a full record ring the tap rings add their own time before the first loss.

Loss without a full buffer: a tap record is also discarded, and counted in `card_dropped`, when its ring made no
progress for 10 min. While there is no writable file, tap records stay in their tap rings; an overflow there counts
in `tap_dropped`.

## Dependency rules

Each is a rule (target) with its as-is state.

| # | Rule | State |
|---|---|---|
| 1 | Dependencies point down; a component includes another component's interface header only, never its implementation header | *broken* → #152 |
| 2 | Every public method is tagged `ISR`, `any-task` or `loop-only` ([Context tags](#context-tags)), enforced where cheap (`inject`'s task check is the model) | *partly*: entry points above |
| 3 | Cross-context data moves only through shared primitives (SPSC ring, seqlock, relaxed atomic counters); anything else needs a written justification and a real-thread host test | *broken* → #125 |
| 4 | Callbacks into another component run in loop context, are bounded and never run user automations: they buffer, and publish from the receiver's own `loop()` | *partly*: isotp defers YAML delivery to its own loop, with an ordered inline fallback at capacity → #124 |
| 5 | One task priority table, with `static_assert`s for the relations ([Task priorities](#task-priorities)) | *holds* |
| 6 | Hardware ownership is validated at config time; a component that bypasses an ESPHome bus component registers its claim | *holds* for SPI2 and ADC1; UART allocator mirror and the httpd port-only check stay as decided in #111 |
| 7 | Every TX path names its gates; a TX action or polled binding on a `listen_only` port is a config error | *holds* for declared constructs; passive hubs stay valid |
| 8 | Port health reaches every dependent, which reports the transport as the cause, once, not per timeout | *holds*: isotp, uds and ccp read `tx_state`, the sd tap reads the switch-free `health`; one report per transition |
| 9 | No main-loop wait over 50 ms (`WARN_IF_BLOCKING_OVER_MS`): blocking card and flash work runs on the owning task, `setup()` only starts things | *broken* → #126, #147 |
| 10 | No source-extraction tests: logic a test needs moves into a freestanding core | *broken* → #148 |

## Resource ownership

| Resource | Owner | Claimed in | Conflict check |
|---|---|---|---|
| TWAI0/1 | `CanGateway`, at most 2 ports | `GatewayPort::start_` | `CONFLICTS_WITH` `esp32_can` |
| TWAI TX-idle event group | IDF node; the gateway records the handle per port to drop its notifications | `idle_notify_begin`, `idle_notify_end` around the node creation | published only if exactly one group was seen; otherwise a warning and stock IDF behavior. Unpublish before any future node deletion |
| UARTn | each `linbus` | `lin_serial.cpp` | Python mirror of ESPHome's UART allocator; fragile, guarded by the esphome-bump compile matrix (#111) |
| SPI2 | `sd_logger` | raw `spi_bus_initialize` | config check rejects hardware `spi:` buses; `interface: software` stays valid |
| ADC1 | sd_logger supply monitor | `adc_oneshot_new_unit` | config check rejects an `adc` sensor together with `vcc_monitor` |
| HTTP | portal on `web_server_base`; sd_logger starts its own httpd | `CollectionServer::start` | port only |
| ESP timers | one per isotp instance (STmin); one per uds hub with scheduled bindings (poll and P2) | `setup`, firmware lifetime | — |
| Logger callback | sd_logger | `add_log_callback` | — |

If an ESP timer cannot be created or armed, the component falls back to polling in its loop. isotp uses `esp_timer`
and not the ESPHome scheduler, because the scheduler rounds STmin up to the tick and makes transfers a third slower.

## TX gate matrix

TX on a vehicle bus is safety-relevant (CLAUDE.md), so this table must be complete. Every registered action of an
ESPCars component appears here, in a TX row or under *Actions that do not transmit*;
`tests/docs/test_architecture.py` checks both directions. Specs and tests cite the row letters: never reuse or reorder them.

### CAN

The gateway switch (`CanGateway::set_enabled`, `switch.py`) sets `enabled_` (default **on**) and gates every new CAN TX
admission. All admissions end in one call site of `twai_node_transmit` (`submit_to_driver_`).

**Inject gates**, in this order, for every row that says "inject": not in an ISR (only counted); on the loop task; port
running; node present and not `listen_only`; switch on; not bus-off; an inject slot free. Then, in one critical section
with the ISRs: bus-off and switch read again, driver-owned plus held frames below `tx_queue_depth`, driver accepts
(CG-GATE-5, CG-TX-6).

| Row | Path | Trigger | Config gates | Runtime gates | Default | Switch gates it? |
|---|---|---|---|---|---|---|
| (a) | Controller ACK and error frames | automatic from node start | `listen_only` | none. After bus-off the loop recovers the node with backoff | **on**: `listen_only: false` | no, by design (use `listen_only`) |
| (b) | `self_test: true`: a **modifier, not a source**. Frames of (c)–(l) complete without an ACK; it generates none of its own | — | exclusive with `listen_only` | none | off | n/a |
| (c) | Forwarding on a route, in the RX ISR | automatic | the route exists; target not `listen_only` | switch; destination not bus-off; route TX slot; rule filter; destination's driver-owned plus held frames below its `tx_queue_depth`; driver accepts | **on** when a route exists | yes. On dual-core ESP32 an RX ISR already past the switch check can still admit one frame per route, which then follows (n) |
| (d) | `can_gateway.send`, deprecated alias `can_gateway.inject` → `GatewayPort::inject` | action | port not `listen_only` | inject | — | yes, via inject |
| (e) | `cyclic_sends`; `can_gateway.start_cyclic` | automatic from boot; action | `enabled`, default **true**; port not `listen_only` | armed only after all ports run and while the gateway has not failed; then the inject gates through `inject_task_` (it runs on the loop task, so there is no ISR check). Only a full queue or slot pool is retried, within the period; at most one frame per period | **on** | yes, via inject |
| (f) | isotp automatic flow control: CONTINUE on each accepted First Frame on `rx_id` and after every `block_size` Consecutive Frames of an unfinished message; OVERFLOW on a First Frame larger than the buffer. **Any** First Frame on `rx_id` triggers it, also one that answers another tester on the same ID pair. A remote frame never does | automatic: no action, no enable | none: passive isotp instances stay valid | transport buffers allocated; port state in `handle_frame_`: down ignores every frame, switch off accepts Single Frames only, so no flow control arises; `tx_ready` and inject. A refused one is retried from `loop()` until N_Cr, and dropped on a port-down edge. On a `listen_only` port inject refuses each | **on** | yes: at reception and via inject |
| (g) | `isotp.send` / `IsoTpProtocol::send` | action | port not `listen_only` | transport buffers allocated; `tx_state` up; not `listen_only`; size; no transfer in flight. Frames leave from `loop()` through `tx_ready` and inject. A port-down edge aborts the transfer without replay | — | yes: at `send` and via inject |
| (h) | uds polled bindings (`update_interval` ≠ `never`) | automatic from boot | SAFE_READ groups only; no polling on a `listen_only` port | `tx_state` up; hub enabled (default true); catalog ready, which refuses SAFE_READ on a non-read service; in `send_request_` SAFE_READ again, no session or security requirement, size; then (g) | **on** | yes, via (g) |
| (i) | `uds.read` | action | SAFE_READ groups only; port not `listen_only` | `tx_state` up; not `listen_only`; hub enabled; catalog ready; no session or security requirement; SAFE_READ whatever `allow_active_services` says; queue not full. Port down and disabling the hub drop queued requests. Sent as (h) | — | yes, via (g) |
| (j) | `uds.execute`, `uds.raw` | action | `allow_active_services`, default **false**; port not `listen_only` | as (i) but `allow_active_services` instead of SAFE_READ, checked again at the send. `uds.raw` carries free bytes: no group, session or security check | off | yes, via (g) |
| (k) | ccp: `ccp.connect`, `ccp.disconnect`, `ccp.get_version`, `ccp.exchange_id`, `ccp.set_mta`, `ccp.upload`, `ccp.short_upload`, `ccp.download`, `ccp.select_cal_page`, `ccp.read_memory`, `ccp.write_memory`, `ccp.start_daq`, `ccp.stop_daq`, `ccp.daq_read`, `ccp.raw` → `CcpHub::send_` | action. Multi-step actions send follow-ups from response callbacks; the teardown of a DAQ read is retried from `loop()` until it is sent; a status step the write gate refuses fails once instead | write commands (`is_write_command`) need `allow_write`, default **false**; port not `listen_only`. `START_STOP`, `START_STOP_ALL` and `GET_DAQ_SIZE` are **not** write-gated, so `ccp.start_daq` needs no `allow_write` | `tx_state` up; hub enabled; write gate; one command in flight; inject. A port-down edge finishes the command in flight with `0xFC`; a refused memory follow-up reports a synchronous `0xFD`, except on a down port, where it only ends the sequence ([ccp spec §3](ccp-spec.md)) | — | yes: at `send_` and via inject |
| (l) | C++ lambdas | user code | **none**: lambdas skip every config check | those of the row they enter: (d), (e), (g), (i)–(k). inject's gates always apply | — | yes, via inject |
| (m) | ISR hook (`USE_CAN_GATEWAY_ISR_HOOK`) | — | — | inject refuses ISR context before any task API or TX state, counts `inject_isr_refusals`, logs nothing | **off** | always refused: a hook cannot transmit (#157) |
| (n) | Held frames, hardware retries and bus-off replay | completion ISR and loop for held frames; the driver for the rest | `tx_order`: `fifo` (default) or `priority`. Retries are unlimited (`fail_retry_cnt = -1`) | held frames (`priority` only): `kick_held_` submits one when the driver holds none, the switch is on and the port is not bus-off. The next loop pass drops them on switch-off (`tx_switch_drops`) or bus-off (`tx_fail`). FIFO keeps the frames queued in the driver at bus-off and replays them | **on** for driver retries and FIFO replay | held frames: yes. Driver-owned frames: **no**, up to one per `priority` port or `tx_queue_depth` per FIFO port still go out. Without an ACKing peer the retry duration is unbounded (F-069, [#161](https://github.com/kipp-ing/ESPCars/issues/161)) |

A ccp hub sends nothing until an action starts a command.

Three facts follow from the table:

- **Forwarding and inject share one CAN TX admission path.** Only the controller's ACK and error frames (a) and the
  driver's own retries and replays (n) reach the wire without passing it.
- **The switch gates every new CAN TX admission**: (c) to (l), with (m) always refused. isotp, uds and ccp drop work in
  flight and queued work without replay. The one exception is ccp: a DAQ stop that could not be sent, and
  the status step after it, stay pending and go out when TX is available again, because the ECU would otherwise keep
  streaming. Reception continues: isotp still
  delivers Single Frames, and passive consumers of a `listen_only` port are not affected by the switch. After switch-off
  only (a) and the bounded driver-owned set of (n) can still transmit; there is no driver flush.
- **Lower-layer actions bypass upper gates.** `isotp.send` and `can_gateway.send` can emit any UDS service that a hub
  with `allow_active_services: false` forbids, and any CCP command that `allow_write: false` forbids.

### LIN

| Row | Path | Trigger | Gates | Default |
|---|---|---|---|---|
| (a) | Commander schedule headers (break, sync, PID) | automatic, in `lin_uart_evt` | `mode: commander`; schedule entry due; bus idle; no pending echo; table lock free at once; no pending self-test stop. Sync and PID need a successful break and baud restore | **on** with a schedule. Commander is the default mode |
| (b) | Response publishing on a matching header | automatic, commander and responder; a commander also answers a header that another node sent (`LinProtocolHandler::on_id`) | not `mode: listener`; configured response; one-tick wait for the table lock; enough of the response budget left and no later byte already received; no pending self-test stop; baud restored | on when `responses:` is set |
| (c) | `linbus.update_response` | action | only IDs declared under `responses:` (also with empty `data`); a constant other ID is a config error (#155). Sends nothing itself: it changes, clears or re-enables what (b) sends. A refused ID, more than 8 bytes, a length conflict, a full table or a busy lock keeps the old response and sets the loop warning | configured IDs only |
| (d) | Self-test: `self_test: true` or `linbus.run_self_test` | config and action | commander only: a config error elsewhere, a no-op at runtime. Adds headers and responses for nine fixed IDs, `0x3C`/`0x3D` included, over the user's entries; other user traffic keeps running. All nine fit or nothing is installed. Then the gates of (a) and (b). Continues after PASS until stopped; stopping pauses all TX until the saved tables are restored, then user traffic resumes | off |

`mode: listener` transmits nothing. There is no switch for LIN.

### Actions that do not transmit

- `can_gateway.set_patch`, `can_gateway.set_signal`: change forwarded payloads, under the gates of CAN row (c).
- `can_gateway.set_cyclic_data`: changes the payload of CAN row (e).
- `can_gateway.stop_cyclic`: stops CAN row (e).
- `uds.set_enabled`: the hub gate of CAN rows (h)–(j).
- `ccp.set_enabled`: the hub gate of CAN row (k).
- `sd_logger.log`, `sd_logger.confine_format`: write to the card only.
- portal registers no actions.

### Indirect TX paths

The portal's action entities (switch, button, select, number), the Home Assistant API and on-device automations only
reach the action rows above and carry exactly those rows' gates. The portal calls the entity's normal control path, so a
`set_action`, `on_value` or similar automation of a template entity runs and can reach the same rows as a button. The
portal can flip the gateway switch, which gates every CAN TX row except (a) and the driver-owned frames of (n).
sd_logger never transmits on a bus.

## Task priorities

| Task | Priority | Set by |
|---|---|---|
| `lin_uart_evt` | `LIN_UART_EVT_PRIORITY` = 18, or `configMAX_PRIORITIES - 2` where 18 does not fit | us |
| `sdlog_vcc` | `SD_VCC_MONITOR_PRIORITY` = 17 | us |
| `sdlog_tap` | `SD_TAP_DRAIN_PRIORITY` = 7 | us |
| portal httpd (`web_server_base`) | 5: ESPHome leaves the IDF default (`HTTPD_DEFAULT_CONFIG`, `tskIDLE_PRIORITY + 5`) | **not us** |
| `loopTask` | 1 (`ESPHOME_LOOP_TASK_PRIORITY` mirrors it) | ESPHome |
| `sdlog_wr` | `SD_WRITER_PRIORITY` = 1 | us |
| collection httpd | `SD_COLLECTION_HTTPD_PRIORITY` = 1 | us, overriding the IDF default |

- LIN > VCC > tap > writer = loop, and collection httpd ≤ writer, are held by `static_assert`s in
  `espcars_task_priorities.h`. The two copies (`linbus/`, `sd_logger/`) are identical except for the namespace;
  `tests/ci_custom/test_task_priorities.py` guards them.
- **The two HTTP servers differ.** The collection httpd shares priority 1 with writer and loop: on a single core they
  time-slice, so every busy percent of the loop is taken from card writing and from the transfer. The portal httpd
  outranks all three: rendering a page preempts them, but not the tap drain, so frames keep reaching the record ring.

**Setup order.** sd_logger (`setup_priority::DATA`) must set up after can_gateway (`HARDWARE`), which allocates the tap
rings. A `static_assert` in `sd_logger.h` holds the defaults; a YAML `setup_priority:` override is not checked. Frames
that arrive between the two are buffered in the tap rings only.

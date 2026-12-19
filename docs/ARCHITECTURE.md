# ESPCars architecture

This doc describes the as-is state (esphome 2026.11.0); line cites refer to the tree at the merge
of A5 (#113) and are refreshed whenever a PR edits a cited region. ISO-TP and UDS cites follow HEAD. It describes the code, it does
not prescribe. Where the code breaks a rule, one line says so and links the issue
that fixes it. A **rule (target)** is where the code should go; it is never the current state.

All `file:line` references are relative to `components/` unless they name another root. A PR that
changes a row here updates the row in the same PR. The can_gateway cites are pinned to
`81258f2`. `tests/docs/test_architecture.py` enforces the action list.

Other docs: layout, commands and hard rules are in [CONVENTIONS.md](CONVENTIONS.md). The bench is
in [HIL.md](../tests/hil/HIL.md). The assessment behind this doc is
[gap-architecture.md](robustness/gap-architecture.md).

## Component graph

Each edge is a hard dependency unless it says otherwise.

| From | To | Evidence |
|---|---|---|
| uds | isotp | `uds/__init__.py` (`DEPENDENCIES`), `uds/uds.h` (includes `isotp.h`) |
| isotp | can_gateway | `isotp/__init__.py:42` `DEPENDENCIES`, `isotp/isotp.h:6` include |
| ccp | can_gateway | `ccp/__init__.py:33` `DEPENDENCIES`, `ccp/ccp.h:12` include — a **relative** `../can_gateway/` path, unlike isotp and uds |
| sd_logger | can_gateway | **optional**: soft import `sd_logger/__init__.py:77-89`; includes under `USE_SD_LOGGER_CAN_TAP` (`sd_logger/sd_logger.h:27-30`, `sd_logger/tap_translate.h:32`). Hard dependency is only `esp32` (`sd_logger/__init__.py:72`). |
| sd_logger | logger | `logger::global_logger->add_log_callback` (`sd_logger/sd_logger.cpp:697`) |
| portal | ESPHome entities only | `portal/__init__.py:54-56` (`network`, `web_server_base`, entity platforms) |
| linbus | — | standalone: `DEPENDENCIES = ["esp32"]` (`linbus/__init__.py:41`) |

There are no cycles. Every edge points down: protocol → transport → bus adapter.

**The `external_components` constraint.** A config that lists `components:` can load only the
components it names. esphome's loader returns nothing for any other component
(esphome 2026.11 `loader.py:250-251`). So a new shared component would break every
`components: [can_gateway]`-style config, like the one in the README quick start
(`README.md:130-132`). That is why there is no shared primitives component today (→ #125).

## Layers

| Layer | What it is |
|---|---|
| L0 Platform | ESP-IDF drivers: TWAI, UART, SPI, ADC, httpd, FreeRTOS |
| L1 Cores | Freestanding headers: no ESPHome, no IDF; host-testable |
| L2 Bus adapters | ISR and task code that owns a bus or a device |
| L3 Protocols | isotp, uds, ccp: protocol state in loop context. The ISO-TP pacing timer and UDS deadline timer can request a loop wake from the ESP Timer task. |
| L4 ESPHome glue | Entities, actions, triggers, codegen, final validation |

Which files sit where today (line counts at `7dddd9b`, can_gateway at `81258f2`, isotp and uds at HEAD):

| Component | L1 core | L2 + L4 |
|---|---|---|
| can_gateway | `gateway_core.h` (1219) | `can_gateway.h` (1191), `can_gateway.cpp` (1300), `__init__.py` (1871) |
| isotp | `isotp_core.h` (671) | `isotp.h` (248), `isotp.cpp` (359) — L3 |
| uds | `uds_catalog.h` (467), `uds_decode.h` (240), `uds_proto.h` (198), `uds_sched.h` (287) | `uds.h` (535), `uds.cpp` (1188) — L3 |
| ccp | `ccp_proto.h` (273) | `ccp.h` (302), `ccp.cpp` (560) — L3 |
| sd_logger | `log_format.h` (1155), `clock_basis.h` (488), `recovery_policy.h` (159), `collection_policy.h` (683), `card_reset.h` (443), `torn_seal.h` (235), `file_ident.h`, `sd_confine_policy.h`, `sd_diagnostics.h`, `status_json.h`, `utc_anchor.h`, `log_record.h`, `tap_translate.h` | `sd_logger.cpp` (4630), `sd_logger.h` (1067), `collection_server.cpp` (979) |
| linbus | **none** | `lin_protocol_handler.cpp` calls UART, timer and mutex directly. `lin_communication.cpp` owns the driver, tables and task, and `linbus.cpp` owns setup, actions and loop status. |
| portal | `portal_core.h` (2363) | `portal.h` (259), `portal.cpp` (826) |

As-is violations, one line each:

- L3 binds to the concrete `GatewayPort`, not to an interface (`isotp/isotp.h:66`, `:142`;
  `ccp/ccp.h:38`, `:128`) → #152.
- There is no shared primitives component; each component rolls its own rings → #125.
- Some glue is tested by extracting source text instead of through a core → #148.

## Execution contexts

| Context | Priority (FreeRTOS; TWAI row: interrupt level) | Who runs there | Evidence |
|---|---|---|---|
| TWAI ISRs | YAML `interrupt_priority` (1–3, default 2) | `handle_rx_isr`, `handle_tx_done_isr`, `handle_state_change_isr`, `handle_error_isr`: forwarding, taps, TX completion. The RX ISR wakes `loopTask` after staging an observation, coalesced per port | `can_gateway/can_gateway.h:365-375`; `can_gateway/can_gateway.cpp:855-890` |
| TWAI TX-idle pend wrapper (single-core variants, ESP-IDF 5.5.x) | TWAI ISR | Drops BIT0 set callbacks for gateway-owned groups and increments the port’s counter in internal DRAM. Other pends go to FreeRTOS with the original arguments. On the dual-core ESP32 it added ~180 µs to the receive-to-echo path on the bench (mechanism not identified, #243). | `can_gateway/idle_notify.cpp`, `can_gateway/idle_notify_state.h` |
| ESP Timer task | ESP-IDF timer task priority | The ISO-TP STmin and UDS poll/P2 one-shot callbacks only call `wake_loop_threadsafe()`. | `isotp/isotp.cpp` (`IsoTpProtocol::setup`), `uds/uds.cpp` (`UdsHub::setup`), [ESPHome 2026.11.0 FreeRTOS wake implementation](https://github.com/esphome/esphome/blob/2026.11.0/esphome/core/wake/wake_freertos.h#L37-L42) |
| `lin_uart_evt` | 18 | LIN RX decode, commander headers, responses. Data events drain the buffered RX snapshot. After a full unknown-length slot, a following in-band break can start the next header. UART queue wait is short during DATA or pending echo, set by the earliest deadline for an idle commander, and event-only for an idle responder or listener. Schedule changes post a queue wake. | `linbus/lin_communication.cpp:164-227`, `:259-265`; `linbus/lin_protocol_handler.cpp:209-233` |
| `sdlog_vcc` | 17 | VCC sag monitor | `sd_logger/sd_logger.cpp:674` |
| `sdlog_tap` | 7 | CAN tap ring drain | `sd_logger/sd_logger.cpp:642-643` |
| `sdlog_wr` | 1 | card writer | `sd_logger/sd_logger.cpp` (`start_writer_`) |
| collection httpd | 1 | sd_logger chunk server | `sd_logger/collection_server.cpp` |
| portal httpd | IDF default | portal handler on `web_server_base`; validates and enqueues | `portal/portal.h:41-43` |
| ESPHome main loop | 1 | scheduler timeouts, every `loop()`, the bounded observe drain, all automations. The drain requests another pass if records remain and no wake is pending | ESPHome `core/application.h:735`, `components/esp32/core.cpp:24-45`; `can_gateway/can_gateway.cpp:599-620` |
| ISO-TP consumer callbacks (ESPHome main loop) | 1 | ISO-TP delivers UDS responses inline from the gateway drain and delivers send completion and transport errors. An enabled UDS hub requests one main-loop wake per callback that changes its scheduling or leaves work for its loop, including a port-down abort. Component loop order can change when ESPHome swaps a disabled component with the last active one. | `uds/uds.cpp` (`UdsHub::on_message`, `UdsHub::on_sent`, `UdsHub::on_error`), ESPHome 2026.11.0 `esphome/core/application.cpp:433–443` |

### Context tags

| Tag | Meaning |
|---|---|
| **ISR** | may run in a TWAI ISR |
| **any-task** | safe from any task |
| **loop-only** | only from the ESPHome main-loop task |
| **pre-setup** | registration; only before the owner's `setup()` |

Tags of the cross-component entry points. A per-method tag on every public method is the rule
(target), not today's state.

| Entry point | Tag | Enforced? | Evidence |
|---|---|---|---|
| `GatewayPort::inject` | loop-only | yes: reject ISR context first and count `inject_isr_refusals` without logging; otherwise compare the task handle captured at port start before touching TX state | `can_gateway/can_gateway.cpp:324-340`, `:182`; `can_gateway/can_gateway.h:268`, `:388-389`; only the ISR guard is IRAM, the task body `inject_task_` is in flash |
| `CyclicSend::on_timer_()` | loop-only | yes (inject task check) | `can_gateway/can_gateway.cpp:1112-1137`; ESPHome 2026.11.0 `esphome/core/application.h:735` |
| `RulePatch::set_byte`, `set_can_id`, `set_signal`, `commit` (`set_patch` / `set_signal`) | loop-only, on the forwarding ISR's core | yes: compare the task captured during codegen initialization before every stage/commit; refuse foreign tasks with rate-limited WARN, refuse ISR calls without logging | `can_gateway/can_gateway.h:106-181`; `can_gateway/can_gateway.cpp:104-117` |
| `GatewayPort::health()`, `operational()` | **loop-only** | by design: atomic `state_` written by the ISR plus atomic `running_` written once in setup | `can_gateway/can_gateway.h:310-314`, `:536-541`; `can_gateway/can_gateway.cpp:992-995`, `:1067-1073` |
| `GatewayPort::subscribe`, `subscribe_all`, `subscribe_consumer` | pre-setup | yes: refused and logged after start (`can_gateway/can_gateway.cpp:558-572`) | `can_gateway/can_gateway.h:282-304` |
| `CanGatewayFrameConsumer::on_frame` | loop, inside the bounded drain | by construction | `can_gateway/can_gateway.cpp:599-619`, `can_gateway/can_gateway.h:297-304` |
| `IsoTpProtocol::send` | loop-only, requests a main-loop wake on acceptance | no | `isotp/isotp.cpp:255-282` |
| `IsoTpProtocol::on_frame` | loop, inside the drain, requests a main-loop wake when CTS releases the TX machine | no | `isotp/isotp.cpp:69-95` |
| `IsoTpConsumer::on_message` | main loop, inside the drain | by construction | `IsoTpProtocol::deliver_message_()`; consumer contract in `isotp/isotp.h` (`IsoTpConsumer`) and `uds/uds.h` (`UdsHub`) |
| `IsoTpConsumer::on_sent`, `on_error` | main loop. `on_sent` runs in the pass accepting the final frame, including frame 8. Errors run inline at the source, including inside the drain. A down edge supersedes unreported TX outcomes with `PORT_DOWN`; refused sends are reported on the next ISO-TP loop pass | by construction | `IsoTpProtocol::on_frame()`, `report_error_()`, `loop()` |
| ISO-TP YAML `on_message`, `on_error` | normally `IsoTpProtocol::loop()`. A full delivery slot or error FIFO dispatches its oldest event inline in the gateway drain | per instance, one parked message and four queued errors. Both paths request a main-loop wake from the drain | `IsoTpProtocol::deliver_message_()`, `report_error_()`, `loop()` |
| `IsoTpProtocol::set_consumer` | setup | no | called from `UdsHub::setup` in `uds/uds.cpp` |
| `GatewayPort::tx_state()`, `tx_ready()` | **loop-only** | by design: controller health plus the atomic gateway switch; a `listen_only` port reports `health()` (`can_gateway/gateway_core.h:57-60`) | `can_gateway/can_gateway.h:315-322` |
| `CanGateway::set_enabled` | any-task | yes: atomic | `can_gateway/can_gateway.h:808` |
| `GatewayPort::log_tap_ring()` | SPSC consumer on `sdlog_tap` | by design | `can_gateway/can_gateway.h:343`, `sd_logger/sd_logger.cpp:3215` |
| `SdLogger::on_log_message` | loop-only | by design: esphome calls log listeners on the main task only and replays other tasks' messages there from its task log buffer (esphome `components/logger/logger.cpp:101-110`) | `sd_logger/sd_logger.cpp:2666` |
| `LinBusComponent::update_response` | loop, under `data_mutex_` against the LIN task | bounded mutex wait. A timeout preserves the existing publication and sets the loop warning. | `linbus/linbus.cpp` (`update_response`), `linbus/lin_communication.cpp` (`set_response_data`) |

Rule breaks, one line each:

- User automations can run inside another component's drain. ISO-TP does this when its YAML
  delivery storage fills; CCP `finish_` also runs callbacks from the drain → #124.
- The drain is bounded in frames, not in time (`can_gateway/can_gateway.cpp:604-619`) → #79.

### Cross-context mechanisms

| Mechanism | Where |
|---|---|
| `ObserveRing` SPSC ring (ISR → loop, ISR → `sdlog_tap`). Staging an observation wakes `loopTask` to drain its ring | `can_gateway/gateway_core.h:865`; `can_gateway/can_gateway.cpp:880-888` |
| `SnapshotRing` seqlock (ISR → readers) | `can_gateway/gateway_core.h:580` |
| `portMUX` sections around the TX tracker | `can_gateway/can_gateway.cpp:398-408`, `:476-489` |
| sd_logger's own record and text rings (hand-rolled) | `sd_logger/sd_logger.cpp` → #125 |
| linbus `data_mutex_` protects TX tables, RX data and statistics. The UART task waits one tick for response TX and about 5 ms for RX storage. Setup and loop waits allow at least 25 ms. Atomic deltas record lock timeouts, RX overflows and listener/responder slots finalized with 0–1 response bytes for the statistics window and lifetime. | `linbus/lin_protocol_handler.h` (`LIN_LOOP_LOCK_TICKS`), `linbus/lin_protocol_handler.cpp` (`on_id`, `on_data`), `linbus/lin_communication.cpp` (`lock_loop_data_`) |
| portal `mutex_` and one pending slot per action (httpd → loop) | `portal/portal.h:41-43`, `:156`, `:247` |

## Dependency rules

The ten rules are from [gap-architecture §4.2](robustness/gap-architecture.md). Each is a
rule (target); the line below it is the as-is state.

1. **Interface headers only.** A component includes another's interface, never its
   implementation header. — *broken* → #152.
2. **Context tags.** Every public method is tagged, and enforced where cheap. — *partly*: the
   entry points are tagged above; subscribe refuses late registration; inject and rewrite writers enforce their loop-only tags, including ISR refusal (#157, #169).
3. **Shared primitives** for cross-context data. — *broken* → #125.
4. **No user automations in a drain.** — *partly*: ISO-TP F8 defers YAML message and error delivery to its own loop in the normal case, with ordered inline fallback at capacity. The broader rule remains open (#124).
5. **One priority table** with `static_assert`s. — *holds*: `espcars_task_priorities.h`, one copy each in linbus/ and sd_logger/ (see Task priorities).
6. **Hardware ownership validated at config time.** — *holds* for SPI2 and ADC1; UART allocator
   mirroring and httpd's port-only check remain as decided in #111.
7. **TX matrix and listen-only.** Every TX path names its gates; a TX action or polled binding
   on a `listen_only` port is a config error. — *matrix: holds* (this doc; its open gap is [#157](https://github.com/kipp-ing/ESPCars/issues/157)); *listen-only: holds* for declared TX constructs; passive hubs remain valid.
8. **Health propagates** from the port to isotp/ccp/uds/sd-tap. — *holds*: isotp/uds/ccp read `GatewayPort::tx_state()` (health plus the transmit switch; a `listen_only` port ignores the switch), suppress requests and report the cause once per transition; the sd tap reads `GatewayPort::health()`, the switch-free view, and logs per transition (no status JSON change).
9. **No main-loop wait over 50 ms.** — *broken* → #126, #147.
10. **No source-extraction tests.** — *broken* → #148.

## Resource ownership

| Resource | Owner | Claimed at | Conflict check |
|---|---|---|---|
| TWAI0/1 | `CanGateway`, at most 2 ports | `twai_new_node_onchip` (`can_gateway/can_gateway.cpp:245`) | `CONFLICTS_WITH = ["esp32_can"]` (`can_gateway/__init__.py:66`) |
| TWAI TX-idle event groups | IDF node (firmware lifetime). Gateway records its handle in a fixed per-port table in internal DRAM | During `twai_new_node_onchip` (`can_gateway/can_gateway.cpp:245`), capture on the setup task and publish only after successful creation with exactly one non-null group. Otherwise the port starts with stock IDF notifications and logs one warning with the count and IDF version | The ISR reads published handles atomically. The configuration dump shows `TX-idle suppression: on, N skipped` or `off (captured N groups)`. Clear ownership before any future node deletion |
| TWAI interrupt priority | `CanGateway` | YAML `interrupt_priority`, default 2, range 1–3 (`can_gateway/__init__.py:945`); used `can_gateway/can_gateway.cpp:229` | range only |
| UARTn | each `linbus` | `uart_driver_install` (`linbus/lin_serial.cpp:50`) | a Python mirror of ESPHome's UART allocator (`linbus/__init__.py:455-467`); fragile; guarded by the esphome-bump compile matrix (decided in #111) |
| SPI2_HOST | `sd_logger` | raw `spi_bus_initialize(SDSPI_DEFAULT_HOST)` (`sd_logger/sd_logger.cpp:1032`, `:1329`, `:2438`) | config check: rejects hardware `spi:` buses (`sd_logger/__init__.py:1128-1139`); `interface: software` stays valid |
| ADC_UNIT_1 | sd_logger VCC monitor | `adc_oneshot_io_to_channel` then `adc_oneshot_new_unit` (`sd_logger/sd_logger.cpp:653-657`) | config check: rejects `adc` sensor with `vcc_monitor` (`sd_logger/__init__.py:1140-1153`) |
| HTTP | portal on `web_server_base`; sd_logger runs its own `httpd_start` | `sd_logger/collection_server.cpp:323` | port only (final validation against `web_server`'s port) |
| STmin one-shot ESP Timer | One per `IsoTpProtocol`, firmware lifetime | `esp_timer_create` in `IsoTpProtocol::setup` | The loop arms it only for CF pacing and stops it on a port-down abort. The callback holds no reference to the instance. Cost: in an image that uses no other `esp_timer` API (no Wi-Fi, which arms its timers through `esp_timer`), the first `esp_timer_create` links ESP-IDF's esp_timer task and ISR (`components/esp_timer/src/esp_timer.c`, `esp_timer_init_os`): measured 5.2 kB heap and 0.7 kB static on C6 and C5 (2026-12-18). The ESPHome scheduler as the wake source avoided that but rounds to the tick: 180 B at STmin 1 ms took 73.2 ms instead of 54.5 ms, so the timer stays. |
| UDS poll/P2 one-shot ESP Timer | One per `UdsHub` with resolved scheduled bindings, firmware lifetime | `esp_timer_create` in `UdsHub::setup`, after catalog validation and poll-table construction | The loop arms the next eligible poll or active P2/P2* deadline. The callback only wakes the loop. Port down and disable stop the timer. A create or arm failure leaves the hub on periodic loop polling. |
| Logger callback | sd_logger | `sd_logger/sd_logger.cpp:697` | — |

## TX gate matrix

TX on a vehicle bus is safety-relevant (CLAUDE.md), so this table must be complete.
Every registered action of an ESPCars component appears here, either in a TX row or under
*Actions that do not transmit*. `tests/docs/test_architecture.py` checks both directions.

### CAN

The gateway switch (`CanGateway::set_enabled`, `switch.py`) sets `enabled_` and gates every new CAN TX admission.

| Row | Path | Trigger | Config gates | Runtime gates | Default | Switch gates it? |
|---|---|---|---|---|---|---|
| (a) | Controller ACK and error frames | automatic, from node start | `listen_only` (`can_gateway/__init__.py:687`, applied `can_gateway/can_gateway.cpp:230`) | none. After bus-off the loop recovers the node with backoff (`can_gateway/can_gateway.cpp:494-498`) | **on**: `listen_only: false` | no, by design (use `listen_only`) |
| (b) | `self_test: true` bench aid: a **modifier, not a source**. Frames from (c)–(l) complete without an ACK instead of retrying (`can_gateway/can_gateway.cpp:231`); it generates no frames of its own | — | `can_gateway/__init__.py:699`; exclusive with `listen_only` (`:349`) | none | off | n/a |
| (c) | Forwarding on a route, in the RX ISR | automatic | the route exists; target not listen-only (`can_gateway/__init__.py:509-513`) | switch `enabled_` (`can_gateway/can_gateway.cpp:762`, default on `can_gateway/can_gateway.h:822`); destination bus-off (`can_gateway/can_gateway.cpp:768`); TX slot; rule filter `process_frame` (`can_gateway/can_gateway.cpp:805`); combined driver-owned and held occupancy < depth through shared admission (`GatewayPort::submit_or_hold_`) | **on** when a route exists | yes; on a dual-core ESP32 an RX ISR already past the switch check at switch-off can still admit one frame per route, subject to the residue rules in (n) |
| (d) | `can_gateway.send`, deprecated `can_gateway.inject` → `GatewayPort::inject` (`can_gateway/can_gateway.cpp:324`) | action | port not listen-only (`can_gateway/__init__.py:1245-1249`) | ISR context refused and counted without logging first (`can_gateway/can_gateway.cpp:328-331`); then `inject_task_` → `inject_gate`: loop task, port running, node present and not listen-only, switch on, port not bus-off (`:337-340`, `can_gateway/gateway_core.h:64-74`); inject slot (`can_gateway/can_gateway.cpp:344-348`); switch and bus-off re-read and combined driver-owned and held occupancy checked under `portMUX`, then shared admission (`GatewayPort::inject_task_`, `GatewayPort::submit_or_hold_`) | — | yes, via inject (A5): `can_gateway/can_gateway.cpp:324`, `can_gateway/can_gateway.h:257-268` |
| (e) | `cyclic_sends`; `can_gateway.start_cyclic` | automatic from boot; action | `enabled` default **true** (`can_gateway/__init__.py:748`); not on a listen-only port (`:523`) | enabled sender arms after port startup or when started by an action. Scheduler timeout → `CyclicSend::on_timer_()` → inject (d), including its port-running check. Queue or slot exhaustion can trigger retries within the period | **on** | yes, via inject (A5): `can_gateway/can_gateway.cpp:324-340`, `can_gateway/can_gateway.h:257-268` |
| (f) | isotp automatic flow control: CONTINUE on each First Frame for `rx_id` (`isotp/isotp_core.h:594`) and after every `block_size` Consecutive Frames that leave reassembly in progress (`:616-627`, default 8, min 1); BUFFER_OVERFLOW on a First Frame larger than the buffer (`:579-584`); any data First Frame on `rx_id` triggers this FC (a remote frame never does: `on_frame` drops RTR frames, `isotp/isotp.cpp:69-73`), also one answering another tester on the same ID pair, so two testers on one ID pair conflict | automatic, no action, no enable | none: passive isotp instances stay valid | port `tx_state()` at `on_frame` (`isotp/isotp.cpp:69-80`): down drops every frame, switch off passes Single Frames only, so no FC is triggered; `tx_ready()` at `inject_frame_` (`:284-286`); transfer aborted and pending FC dropped on port down (`isotp/isotp.cpp:166-190`); inject's runtime gates (`isotp/isotp.cpp:116-138`; retry via `pending_fc_` `:200-219`); on a `listen_only` port `tx_state()` ignores the switch, so FCs reach inject, which refuses each (`can_gateway/gateway_core.h:73-83`) with a WARN at most once per second (`can_gateway/can_gateway.cpp:448-463`) and sends nothing | **on** | yes, via inject (A5): `can_gateway/can_gateway.cpp:346-364`, `can_gateway/can_gateway.h:259-272` |
| (g) | `isotp.send` / `IsoTpProtocol::send` | action | rejects TX actions on a `listen_only` port (`isotp/__init__.py:264-289`) | port `tx_state()` (`isotp/isotp.cpp:255-263`); listen-only refused at `send()`; transfer aborted (including unreported DONE/FAILED outcomes) and pending FC dropped on port down (`isotp/isotp.cpp:168-180`; `isotp/isotp_core.h:328-335`); refusals reported from the next loop pass (`isotp/isotp.cpp:184-188`); size and busy (`isotp/isotp.cpp:264-274`); accepted sends and CTS that release the TX machine request a main-loop wake (`isotp/isotp.cpp:275-282`, `isotp/isotp.cpp:82-95`); frames leave from `loop()` (`:222-251`) through `inject_frame_` (`:284-286`) and inject's gates | — | yes, via inject (A5): `can_gateway/can_gateway.cpp:346-364`, `can_gateway/can_gateway.h:259-272` |
| (h) | uds polled bindings (`update_interval` ≠ `never`) | automatic from boot | SAFE_READ only and no polling on a `listen_only` port (`uds/__init__.py`, `_check_polled_group` and `_final_validate`) | port TX availability, queue dropped on port down, hub enabled (default true), catalog ready (`UdsHub::loop`). The catalog rejects a stored SAFE_READ bit on a non-read SID (`open_catalog_`). `send_request_` checks SAFE_READ and capacity before `isotp_->send()`, and `check_group_access_` refuses session/security requirements | **on** | yes, via `GatewayPort::inject` |
| (i) | `uds.read` | action | SAFE_READ only and no request actions on a `listen_only` port (`uds/__init__.py`, `_final_validate`) | `UdsHub::request_read` checks port TX availability, enabled hub, ready catalog, group access and SAFE_READ. `loop` reports a deferred error for a catalog that is unavailable. `set_enabled` drops queued work at disable. Send as in (h) | — | yes, via `GatewayPort::inject` |
| (j) | `uds.execute`, `uds.raw` | action | `allow_active_services`, default **false**, and no request actions on a `listen_only` port (`uds/__init__.py`, `_final_validate`) | `UdsHub::request_execute` and `send_raw` require port TX availability, enabled hub, ready catalog and active services enabled. Execute checks session/security access. `loop` reports deferred errors for oversized raw requests and unavailable catalogs. `set_enabled` drops queued work at disable. Send as in (h), with the active-service gate checked again at send | off | yes, via `GatewayPort::inject` |
| (k) | ccp: `ccp.connect`, `ccp.disconnect`, `ccp.get_version`, `ccp.exchange_id`, `ccp.set_mta`, `ccp.upload`, `ccp.short_upload`, `ccp.download`, `ccp.select_cal_page`, `ccp.read_memory`, `ccp.write_memory`, `ccp.start_daq`, `ccp.stop_daq`, `ccp.daq_read`, `ccp.raw` (`ccp/__init__.py:332-652`) → `CcpHub::send_` (`ccp/ccp.cpp:98-139`) | action; multi-step actions send follow-up CROs from response callbacks; teardown begins after sample completion, a collect timeout or a failed setup step, and refused teardown submissions retry from `loop()` once gates and the slot permit them (`ccp/ccp.cpp:23-61`, `:628-710`) | write commands, including `ACTION_SERVICE`, `DIAG_SERVICE`, `UNLOCK`, `GET_SEED` and `TEST` (`ccp/ccp_proto.h:219-223`), need `allow_write`, default **false** (`ccp/__init__.py:135`, define `:192-193`); `START_STOP`, `START_STOP_ALL` and `GET_DAQ_SIZE` stay ungated for DAQ reads; rejects TX actions on a `listen_only` port (`ccp/__init__.py:157-170`) | port `tx_state()`; in-flight CRO finishes with `0xFC` and collection ends with `port_down` (`ccp/ccp.cpp:23-61`); only user commands and first sequence steps queue deferred `on_error(cmd, 0xFC)`, fixed capacity eight, overflow counted at DEBUG (`:98-116`); refused memory follow-ups report synchronous `0xFD` except when port down (`:432-444`); read buffer growth is checked before TX and every supplied read callback receives a success flag; new memory sequences are refused while either sequence is active (`:321-410`); refused DAQ steps and cleanup submissions fire no synchronous `on_error`; a transiently refused cleanup step warns once as deferred, records no failure and remains pending, delaying the DAQ result until cleanup finishes; a stop finished with `0xFC` stays pending, and a write-gate refusal of the status step fails the read once (`:559-564`, `:628-735`); enabled gate; write gate; one CRO in flight; inject | — | yes, via inject (A5): `can_gateway/can_gateway.cpp:324-340`, `can_gateway/can_gateway.h:257-268` |
| (l) | C++ lambdas | user code | **none**: lambdas skip every config check | reach (d), (g), (i)–(k) with those rows' runtime gates; inject's gates always apply; inherits (d), including port running | — | yes, via inject (A5): `can_gateway/can_gateway.cpp:324-340`, `can_gateway/can_gateway.h:257-268` |
| (m) | ISR hook (`USE_CAN_GATEWAY_ISR_HOOK`, `can_gateway/can_gateway.h:62-68`) | — | — | calling inject is refused before task APIs or TX state access; increments `inject_isr_refusals`, returns `false` without logging (`can_gateway/can_gateway.cpp:324-333`) | **off** | always refused; hook-driven injection cannot transmit (#157) |
| (n) | Dispatch of held frames, hardware retries and bus-off replay | completion ISR and loop for held frames, automatic in the driver | `tx_order` selects FIFO or priority queueing. Hardware retries remain unlimited (`fail_retry_cnt = -1`) | `GatewayPort::kick_held_` submits held frames only with the switch on and the port out of bus-off. The next `GatewayPort::loop_` pass that sees TX off drops held frames as `tx_switch_drops`, including late admissions. The loop drops held frames as `tx_fail` at bus-off before recovery. FIFO retains and replays frames queued in the driver at bus-off | **on** for driver retries and FIFO replay | Held frames are gated in priority mode. Driver-owned frames remain under the [IDF driver contract](https://github.com/espressif/esp-idf/blob/v5.5.6/components/esp_driver_twai/esp_twai_onchip.c): up to one per priority port or `tx_queue_depth` per FIFO port, including an RX ISR already past the switch gate. Without an ACKing peer the retry duration is unbounded (F-069, [#161](https://github.com/kipp-ing/ESPCars/issues/161)) |

A ccp hub alone sends nothing until an action starts a command; its `loop()` then handles port-health edges, times out commands or tears down a DAQ read it started, retrying refused cleanup submissions (`ccp/ccp.cpp:22-60`, `:624-690`).

Three facts follow from the table:

- **Forwarding and inject share one CAN TX admission path.** The controller handles ACK/error frames (a) and retries and replays driver-owned frames (n). `self_test` (b) adds no frames.
- **The switch gates every new CAN TX admission**: forwarding (c) and inject (d)–(l), with (m) always refused before TX state access. isotp/uds/ccp use TX availability and drop in-flight and queued work without replay, except that ccp retains refused DAQ stop/status submissions to stop ECU streaming when TX becomes available (`ccp/ccp.cpp:624-690`); isotp still delivers Single Frames, and a `listen_only` port's passive consumers are not paused. Controller ACK/error frames (a) continue. Only the bounded set admitted before switch-off (n) can still transmit, retry and replay; there is no driver flush.
- **Lower-layer actions bypass upper gates.** `isotp.send` and `can_gateway.send` can emit any
  UDS service that a hub with `allow_active_services: false` forbids.

### LIN

| Row | Path | Trigger | Gates | Default |
|---|---|---|---|---|
| (a) | Commander schedule headers (break + sync + PID) | automatic, in `lin_uart_evt` | `mode: commander`, schedule entry due, bus idle, no pending echo, table lock immediately available and no pending self-test stop. Sync and PID require a successful break and baud restore. | **on** with a schedule. Commander is the default. |
| (b) | Response publishing on a matching header | automatic, commander and responder (`linbus/lin_protocol_handler.cpp`, `on_id`) | matching response, one-tick mutex bound and enough time left in the response budget. A pending self-test stop or failed baud restore prevents TX. | on when `responses:` is set |
| (c) | `linbus.update_response` | action | updates or re-enables only IDs declared under the target's `responses:`. A constant absent ID is a config error. At runtime a refused ID, conflicting length, full table or busy lock preserves the existing publication. The loop warning tracks the last result. | configured IDs only (#155) |
| (d) | Self-test: `self_test: true` or `linbus.run_self_test` | config and action | commander only. Installs its own schedule, responses and temporary framing lengths. Stop pauses new headers and responses, retries a contended restore on each loop pass, and then resumes using the saved tables and lengths. | off |

`mode: listener` transmits nothing.

### Actions that do not transmit

- `can_gateway.set_patch`, `can_gateway.set_signal`: change forwarded payloads, under the gates
  of CAN row (c).
- `can_gateway.set_cyclic_data`: changes the payload of CAN row (e).
- `can_gateway.stop_cyclic`: stops CAN row (e).
- `uds.set_enabled`: the hub gate of CAN rows (h)–(j).
- `ccp.set_enabled`: the hub gate of CAN row (k).
- `sd_logger.log`, `sd_logger.confine_format`: write to the card only.
- portal registers no actions.

### Indirect TX paths

The portal's action switches, buttons, selects and numbers (`portal/portal.h:96-106`), the Home
Assistant API and on-device automations only reach the action rows above. They carry exactly those
rows' gates. A select or number action calls `make_call().set_option(…).perform()` or
`make_call().set_value(…).perform()` (`portal/portal.cpp:444-455`); `perform()` validates the value
(an unknown option or a number out of range is refused with no call) and then calls the entity's
`control()`. A template select or number runs its `set_action` there and, when it publishes the new
state, its `on_value` automations (for a number also its `on_value_range` triggers), so a select or
number action can reach the same rows as a switch or button action.
The portal can flip the gateway switch, which gates every CAN TX row except (a) and (n). sd_logger never transmits on a
bus.

## Task priorities

| Task | Priority | Evidence |
|---|---|---|
| `lin_uart_evt` | `LIN_UART_EVT_PRIORITY` = 18; `configMAX_PRIORITIES - 2` if `configMAX_PRIORITIES <= LIN_UART_EVT_PRIORITY + 1` | `linbus/lin_communication.cpp:100-103`; `configMAX_PRIORITIES` is 25 on ESP-IDF ([FreeRTOSConfig.h](https://github.com/espressif/esp-idf/blob/v5.5/components/freertos/config/include/freertos/FreeRTOSConfig.h)) |
| `sdlog_vcc` | `SD_VCC_MONITOR_PRIORITY` = 17 | `sd_logger/sd_logger.cpp:674` |
| `sdlog_tap` | `SD_TAP_DRAIN_PRIORITY` = 7 | `sd_logger/sd_logger.cpp` (`setup`) |
| `sdlog_wr` | `SD_WRITER_PRIORITY` = 1 (same as `loopTask`) | `sd_logger/sd_logger.cpp` (`start_writer_`) |
| collection httpd | `SD_COLLECTION_HTTPD_PRIORITY` = 1 (explicit IDF default override) | `sd_logger/collection_server.cpp` |
| portal / `web_server_base` httpd | IDF default, not set by us | — |
| ESPHome `loopTask` | `ESPHOME_LOOP_TASK_PRIORITY` = 1 (mirrors esphome, not set by us) | esphome `components/esp32/core.cpp:42` |

The relation LIN > VCC > tap > writer = loop, with httpd ≤ writer, is held by `static_assert`s in
`linbus/espcars_task_priorities.h` and `sd_logger/espcars_task_priorities.h`. The two copies are identical except
for the namespace, so either component works alone in an explicit `external_components` list;
`tests/ci_custom/test_task_priorities.py` guards the copies and that every task creation uses a constant.

**Setup order.** sd_logger (`SdLogger::SETUP_PRIORITY` = `setup_priority::DATA`, `sd_logger/sd_logger.h:145`)
must set up after can_gateway (`CanGateway::SETUP_PRIORITY` = `HARDWARE`, `can_gateway/can_gateway.h:829`), because
can_gateway allocates the tap rings (`can_gateway/can_gateway.cpp:196-213`). `sd_logger/sd_logger.h:998` asserts this for
the defaults; a YAML `setup_priority:` override is not checked. On Yellow the
`on_boot` action at priority 900 enables the shared AWAKE rail and waits 10 ms
before the logger starts at priority 600 (`tests/hil/yellow_common.yaml:4-13`).

**SD profiling.** With both `ESPCARS_SD_LATENCY` and `ESPT_LATENCY`, esp_timing
slot 2 (`sd_rec`) spans queue acceptance through the write that completes the
frame's line (`sd_logger/sd_logger.cpp:2612-2637`, `:2824-2836`).
Slot 3 (`sd_wr`) measures individual block writes on the writer task
(`sd_logger/sd_logger.cpp:2819-2828`). The configuration validator checks for
LIN, UDS and ISO-TP endpoint conflicts (`sd_logger/__init__.py:1074-1096`).

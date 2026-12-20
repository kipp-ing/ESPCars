# ESPCars — architecture assessment (2026-12-06, read-only, branch `codex/rig-v2` @ 2d48162)

> **Frozen snapshot (2026-12-06).** Do not update this file; its items are tracked in GitHub issues.
> §1 and §4 are the input to A1 ([#109](https://github.com/kipp-ing/ESPCars/issues/109)),
> which writes `docs/ARCHITECTURE.md` and deletes this file.

Scope: component boundaries, dependencies, layering, threading, resource ownership, TX safety,
robustness. Style and convention items are already in [the 2026-11 review ledger](https://github.com/kipp-ing/ESPCars/blob/d32cd38600b4614fb22c2b0dfa08fa229fe3d5a8/docs/REVIEW-esphome-2026-11.md) and are
not repeated here; where a finding there matters architecturally it is cited by its ID.
ESPHome reference: https://developers.esphome.io/architecture/components/ and
https://developers.esphome.io/architecture/components/advanced/ (loop must not block; 50 ms
`WARN_IF_BLOCKING_OVER_MS`; `setup()` is not measured; ≥500 ms periodic work → `set_interval`;
cross-thread wake via `enable_loop_soon_any_context()` / `App.wake_loop_threadsafe()`;
components touch only their own loop control).

**Short verdict.** The *intended* architecture is good and mostly visible in the code: a
freestanding core per component (host-tested), thin ESPHome glue, an ISR data plane in
`can_gateway` separated from a loop-context control plane, and bounded, counted drop
everywhere data crosses a context. What is missing is a **written contract** that holds
across components: the rules exist per component, in comments, and they disagree. The
largest structural debts are `sd_logger` (a 4.4 kLOC god file with 5 contexts and 8 locks),
the transport stack being bound to the concrete TWAI class, and cross-component invariants
(task priorities, hardware ownership, TX capability, failure state) that no one owns.

---

## 1. The architecture as it is

### 1.1 Components and dependency graph

```
                 portal ──(generic ESPHome entities only)──> sensor/text/binary/switch/button/select/number
                                                             web_server_base (shared httpd)
  uds ──> isotp ──> can_gateway <── ccp
                        ^
  sd_logger ─(optional, #ifdef USE_SD_LOGGER_CAN_TAP)─┘      sd_logger ──> logger (global log callback)
  linbus  (standalone; raw IDF UART)
```

| Edge | C++ evidence | Python evidence |
|---|---|---|
| isotp → can_gateway | `isotp/isotp.h:6` includes `can_gateway.h`; `IsoTpProtocol : CanGatewayFrameConsumer` (`isotp.h:~49`) | `isotp/__init__.py:19` `DEPENDENCIES=["can_gateway"]`; `:159` `use_id(GatewayPort)`; subscribes at codegen `:307` |
| uds → isotp | `uds/uds.h:24`; `UdsHub : isotp::IsoTpConsumer` (`uds.h:137`); `set_consumer` at runtime `uds.cpp:117` | `uds/__init__.py:69`; U13 one hub per isotp `:546-556` |
| ccp → can_gateway | `ccp/ccp.h:10` (`"../can_gateway/can_gateway.h"` — relative, unlike isotp/uds); `CcpHub : CanGatewayFrameConsumer` `ccp.h:34` | `ccp/__init__.py:14,116` |
| sd_logger → can_gateway | `sd_logger.h:25-28` guarded by `USE_SD_LOGGER_CAN_TAP`; `tap_translate.h:27-33` | soft import `sd_logger/__init__.py:60-75`; `DEPENDENCIES=["esp32"]` only (`:56`); V7 `:333-343`; V12 `:1059-1113` |
| sd_logger → logger | `sd_logger.cpp:24`, `:672` `global_logger->add_log_callback` | V15/V17 `__init__.py:918-954` |
| portal → entities | `portal.h:1-37`; provider registry `portal/__init__.py:230-260` | `AUTO_LOAD` `:56` — no ESPCars component dependency at all |
| linbus → (none) | `lin_communication.h:8-15` IDF only | mirrors ESPHome's UART allocator `linbus/__init__.py:384-396` |

No cycles. Dependencies point downward. `portal` is the cleanest boundary in the repo (generic
over entity types, extension via `register_absent_provider`). `sd_logger`'s optional dependency
on `can_gateway` is handled carefully (soft import + define guard).

### 1.2 Layering inside components

| Component | Pure core (no ESPHome/IDF, host-tested) | ESPHome glue | Driver/RTOS |
|---|---|---|---|
| can_gateway | `gateway_core.h` (1129): rules, `SlotPool`, `OutstandingTracker`, `ObserveRing`, `SnapshotRing`, `RecoveryBackoff`, `SubscribedSet` | `can_gateway.h` (1122) + `.cpp` (1200): `GatewayPort`, `CanGateway`, entities, actions | TWAI onchip driver, ISRs in `can_gateway.cpp` |
| isotp | `isotp_core.h` (623) | `isotp.h/.cpp` (236/216) | none (via `GatewayPort::inject`) |
| uds | `uds_catalog.h`, `uds_decode.h`, `uds_proto.h`, `uds_sched.h` | `uds.h/.cpp` (482/913) | `esp_partition_mmap` |
| ccp | `ccp_proto.h` (273) | `ccp.h/.cpp` (302/560) | none |
| sd_logger | `log_format.h`, `clock_basis.h`, `recovery_policy.h`, `collection_policy.h`, `card_reset.h`, `torn_seal.h`, … (~3.5 kLOC) | `sd_logger.h/.cpp` (1012/**4414**), `collection_server.cpp` (966) | SPI2/SDSPI/FATFS, ADC1, httpd, 3 own tasks |
| linbus | none freestanding (`lin_protocol_handler.cpp` makes ~22 UART/timer/mutex calls) | `linbus.h/.cpp` | UART driver, `lin_uart_evt` task |
| portal | `portal_core.h` (2363) | `portal.h/.cpp` | web_server_base httpd |

### 1.3 Execution contexts and what crosses them

| Context | Prio | Who | Evidence |
|---|---|---|---|
| TWAI RX / TX-done / state / error ISRs | ISR | can_gateway data plane: forward, taps, observe push, log-tap push, optional ISR hook | `can_gateway.h:322-325`, `run_rx_taps_` `:372-432` |
| `lin_uart_evt` | 18 | LIN state machine + commander schedule tick | `lin_communication.cpp:99-100`, `:206` |
| `sdlog_vcc` | 17 | ADC sampling, emergency close request | `sd_logger.cpp:649` |
| `sdlog_tap` | 7 | drains can_gateway log-tap rings into the record ring | `sd_logger.cpp:621` |
| `sdlog_wr` | 1 | all card/file work, rotation, retention, recovery | `sd_logger.cpp` (`start_writer_`) |
| httpd (collection) | 5 | reads the card for collection | `collection_server.cpp:315` |
| httpd (web_server_base) | IDF default | portal request validation + enqueue | `portal.h:41-44` |
| ESPHome main loop | 1 | scheduler timeouts (including CAN cyclic sends), CAN bus-off recovery and observation drain → isotp → uds/ccp, LIN trigger dispatch, entity publishing, sd_logger log listener | ESPHome `core/application.h:735`, `can_gateway.cpp:1206`, `linbus.cpp:86-225`, `sd_logger.cpp:2594` |

Crossing mechanisms in use:
- `ObserveRing` lock-free SPSC (ISR → loop / ISR → `sdlog_tap`) — `gateway_core.h:759`.
- `SnapshotRing` seqlock (ISR → loop) — `gateway_core.h:475`.
- Interrupt-masking `portMUX` critical sections (loop ↔ TWAI ISRs for the tracker) — `can_gateway.h` field `mux_`; the inject path `can_gateway.cpp:277-330`.
- `sd_logger` record ring: hand-rolled, `taskENTER_CRITICAL` around head/tail (`sd_logger.cpp:2546-2591`); text ring: another hand-rolled one with `volatile` indices + critical section (`sd_logger.h:672-674`, `sd_logger.cpp:2594-2646`); a FreeRTOS queue for confirms and a mutex for the index (`sd_logger.h:793,826`); `writer_mux_`, `utc_mux_`, `status_mux_` (`sd_logger.h:707,771,878`). 38 `std::atomic` in `sd_logger.h` alone.
- linbus: a mutex shared between task and loop, atomic fault deltas merged under it (`lin_protocol_handler.h:173,237-247`); frames delivered as a **last-value table** polled per loop (`linbus.cpp:189-224`), not a queue.
- portal: mutex, httpd validates and enqueues, `loop()` executes (`portal.h:41-44`).

### 1.4 Hardware resource ownership

| Resource | Owner | Claimed how | Conflict check |
|---|---|---|---|
| TWAI0/1 | `CanGateway` (one instance, max 2 ports, `can_gateway.h:726`) | `twai_new_node_onchip` `can_gateway.cpp:195` | `CONFLICTS_WITH=["esp32_can"]` `__init__.py:62` |
| UARTn | each `linbus` | `uart_driver_install` `lin_serial.cpp:50` | re-implements ESPHome 2026.11's UART port allocator in Python (`linbus/__init__.py:384-396`) |
| SPI2_HOST | `sd_logger` | `spi_bus_initialize(SDSPI_DEFAULT_HOST)` `sd_logger.cpp:983-998`, again at `:1281`, `:2363` | **none** against an ESPHome `spi:` block |
| ADC_UNIT_1 | `sd_logger` VCC monitor | `adc_oneshot_new_unit` `sd_logger.cpp:628-632`; channel = GPIO number cast (`:631`, valid on C6 only) | **none** against an ESPHome `adc:` sensor; failure is a runtime warning only |
| HTTP | portal on `web_server_base`; sd_logger runs its **own** `httpd_start` | `collection_server.cpp:319` | port-only check (V25); control-socket workaround `:250-276` |
| Logger | sd_logger installs a global log callback | `sd_logger.cpp:672` | V15/V17 |

### 1.5 TX-safety model — where transmission is gated

| TX path | Gate(s) | Evidence |
|---|---|---|
| Forwarding (routes) | gateway `enabled_` atomic (switch); route rules; target `listen_only` validated | `can_gateway.h:707-712`; `__init__.py:493-530` |
| `can_gateway.send` / `inject()` | main-loop task only; runtime `listen_only`/bus-off/slot checks; config check vs listen-only ports | `can_gateway.cpp:277-290`; `__init__.py:1251-1253` |
| `cyclic_sends` | scheduler timeouts on the main-loop task; config and start/stop actions; same admission checks as inject | `can_gateway.cpp:1075-1137` |
| isotp (incl. **automatic flow-control on a received First Frame**) and `isotp.send` | isotp busy check only; inject's runtime checks | `isotp.h` `send`, `pending_fc_` retry `isotp.cpp:56-69` |
| uds | `allow_active_services` (default false) for execute/raw; read = SAFE_READ only; `set_enabled` | `uds.cpp:400-404,752-795`; `uds/__init__.py:24-25` |
| ccp | `enabled_`, `allow_write` (default false), one CRO in flight | `ccp.cpp:55-68` |
| LIN | mode (`commander` is the **default**), schedule, responses | `linbus/__init__.py:279` |

Not modeled: the gateway switch "gates forwarding only" — inject, cyclic, isotp, uds and ccp
all transmit with the gateway disabled (`can_gateway.h:707`). There is no config-time check that
an `isotp`/`ccp`/`uds` instance sits on a `listen_only` port (grep for `listen` in
`components/{isotp,ccp,uds}` is empty); it only fails at runtime per frame. Raw lower-layer
actions bypass upper-layer gates: `isotp.send` (`isotp/__init__.py:328`) and `can_gateway.send`
can emit any UDS service to the same ECU that a `uds` hub with `allow_active_services: false`
protects. Bus-layer defaults are permissive (`listen_only: false` `can_gateway/__init__.py:694`,
LIN `mode: commander`); the observe-first defaults live one layer up.

---

## 2. Where it is not clean

### 2.1 God files (line counts)
| File | Lines | Mix |
|---|---|---|
| `sd_logger/sd_logger.cpp` | 4414 | 92 `SdLogger::` methods: SPI/SDSPI bring-up, raw SPI card reset, FAT BPB parsing, mount/recovery, file format + rotation, record/text rings, tap drain task, writer task, VCC/ADC task + calibration, retention, collection API, confine-format (`f_fdisk/f_mkfs`), debug-freeze test hook, clock/UTC |
| `portal/portal_core.h` | 2363 | pure, tested — large but cohesive |
| `can_gateway/__init__.py` | 1711 | schema + 15 validators + codegen + final-validate |
| `portal/__init__.py` | 1629 | schema + provider registry + codegen |
| `sd_logger/__init__.py` | 1376 | |
| `can_gateway/can_gateway.cpp` / `.h` / `gateway_core.h` | 1200 / 1122 / 1129 | 7 feature defines (`USE_CAN_GATEWAY_{CYCLIC,ID_STATS,ISR_HOOK,LOG_TAP,OBSERVE,SNAPSHOT,STATS}`), 49 `#if` in the header → 128 build shapes; `CONVENTIONS.md` notes one fixture is the only cover for the no-tap branch |
| `uds/catalog.py` + `uds/__init__.py` | 1105 + 953 | |

### 2.2 Glue logic that belongs in a testable core — the tests prove it
The host tests extract production code **by brace-counting the .cpp text**:
`tests/host/extract_sd_logger_runtime.py` (pulls `read_le16`, `fat_bpb_cluster_bytes`,
`mounted_volume_bounds`, `raw_read_sector`, … out of `sd_logger.cpp`),
`extract_gateway_runtime.py` (`CanGatewaySwitch`, `CanGatewayFrameData`),
`generate_transport_runtime.py` (isotp/ccp headers with `#ifdef` blocks string-split away).
That is a reliable marker of logic living in the wrong layer: FAT parsing, the sd record/text
rings, ring-expiry rules, the CCP hub state machine (`ccp.cpp` in-flight/deadline/DAQ),
LIN's protocol state machine (`lin_protocol_handler.cpp` is not IDF-free; tested through
`tests/host/linbus_stubs`).

### 2.3 Duplicated mechanisms
- **Five SPSC/queue implementations**: `ObserveRing` (lock-free, thread-tested), `SnapshotRing`
  (seqlock), sd record ring (critical section, `sd_logger.cpp:2546`), sd text ring (`volatile`
  + critical section, `sd_logger.h:672`), `SdSpiTraceRing` (`sd_diagnostics.h:278`), plus the
  uds on-demand array (`uds.h:344-346`) and LIN's last-value table. Only `ObserveRing` has the
  real-thread host test CONVENTIONS §DoD-5 demands.
- **Two backoffs with opposite flapping policy**: `RecoveryBackoff` keeps the escalated delay
  until 10 s stable (`gateway_core.h:625-640`); `recovery_policy.h:15-20` resets on every
  success ("a flapping card retries at initial_delay forever"). Both pure and tested; the
  difference is undocumented as a project rule.
- **Statistics publishing, four ways**: can_gateway `CanGatewaySensorHub : PollingComponent`
  (`can_gateway.h:769`); isotp/uds `*Diagnostics : PollingComponent` with publish-on-change;
  linbus hard-coded 10 s block in `loop()` with windowed counters (`linbus.cpp:127-172`);
  sd_logger `stats_log_interval` log line in `loop()` (`sd_logger.cpp:4160-4262`).
- **Error triggers, five signatures**: `LinErrorTrigger(std::string)` (`linbus.h:37`),
  `IsoTpError` enum, uds error struct with static string (`uds.h:95`), ccp `(command, code)`,
  can_gateway `on_bus_off/on_recovered` without argument.
- **"Enabled" flags**: atomic on can_gateway, plain bool on uds/ccp, none on isotp/linbus.
- **Cross-component config lookup in Python**, hand-written each time: `isotp._find_port_config`
  (`isotp/__init__.py:195-205`), `uds._find_isotp_config` (`:454`), `uds.hub_config_of` (`:270`)
  and `_hub_config_from_core` via `CORE.config` (`:876`), linbus' allocator mirror, sd_logger V12.

### 2.4 Inconsistent concurrency / callback-context contracts
- **What may run inside another component's drain.** `uds.h:11-21` states the rule clearly
  (decode in `on_message`, publish in `loop()`, because it runs inside can_gateway's drain).
  But `IsoTpProtocol::deliver_message_` fires user `on_message` automations in the drain
  (`isotp.cpp:158`), `CcpHub::finish_` fires `on_response`,
  `on_connected` and the per-command `std::function` in the drain, and can_gateway decode
  entities publish from the drain. The drain is bounded in *frames* (`max_frames_per_loop`,
  `can_gateway.cpp:496-505`), not in *time*.
- **Registration phases differ.** Frame subscriptions must happen at codegen before
  `App.setup()` (`isotp/__init__.py:305-307`, `can_gateway.h:247`); a later `subscribe()` is
  accepted into a `std::vector` and silently never matches (no runtime freeze check).
  `uds→isotp` binding happens in `UdsHub::setup()` (`uds.cpp:117`). The tap is declared twice
  (`log_tap: true` on the port **and** `can_ports:` on the logger; V12 keeps them in sync).
- **Ordering between components rests on setup priorities nobody owns**: sd_logger (DATA 600)
  must start its tap drain after can_gateway (HARDWARE 800) allocated the rings
  (`can_gateway.cpp:160-175`); correct today, implicit.
- **Task priorities are a cross-component contract kept in comments**: "below LIN (18)"
  (`sd_logger.cpp:590,617`), "far below `lin_uart_evt` (18)" (`collection_server.cpp:308-315`),
  LIN's own choice (`lin_communication.cpp:96-99`). One component changing its number silently
  breaks another's reasoning.
- **Data-plane timing split**: LIN commander cadence runs off-loop in its task
  (`lin_communication.cpp:206-225`). CAN `cyclic_sends` run as scheduler timeouts on the
  main-loop task and can wake between component loop passes (#247).
- **Core comments assume single core** ("On the single-core C6 that holds…",
  `gateway_core.h:352-354`) while the glue argues per pinned core (`can_gateway.h:226-232`).

### 2.5 Leaky abstractions
- **Transport is bound to the concrete TWAI class.** isotp/ccp/sd_logger take
  `can_gateway::GatewayPort *` and inherit `CanGatewayFrameConsumer`. No frame-port interface
  exists, so isotp/uds/ccp cannot run on ESPHome's `canbus` (the rig's own MCP2515 board uses
  stock `canbus:` — `tests/hil/purple_common.yaml:19`), and every consumer recompiles
  against the 1122-line gateway header with its 7 feature defines.
- **The gateway core mirrors driver internals.** `OutstandingTracker` mirrors the TWAI driver
  FIFO and its bus-off semantics (`gateway_core.h:335-354`); an IDF/HAL variant change is an
  `#error` (`can_gateway.cpp:27,49-51`) and a multi-PR plan (C1–C3, issue #70). That is a
  conscious choice, but it should be a named, isolated "driver contract" module, not spread
  over the core and the glue.
- **Public extension points without an in-repo consumer**: the RX-ISR hook
  (`can_gateway.h:236-243`, `USE_CAN_GATEWAY_ISR_HOOK`) is used only by a test fixture
  (`tests/components/can_gateway/fixtures/isr_hook_compile/`); a consumer must emit another
  component's define itself.
- **Python mirrors ESPHome internals**: linbus re-implements the core UART port allocator
  "(ESPHome 2026.11)" (`linbus/__init__.py:384-396`); breaks silently on an ESPHome change.
- **Test seams in product code**: `DebugWriterFreezeSwitch` (`sd_logger/switch.py:22-63`,
  `sd_logger.cpp:1880-1892`).

### 2.6 ESPHome component-architecture conventions violated
- **Main loop blocks**: `SdLogger::setup()` mounts, scans and seals the card synchronously
  (`sd_logger.cpp:566-567`, `learn_clock_` `:2149`) — not measured by ESPHome but delays every
  later component and the first `loop()` that services CAN recovery and the observation ring.
  `confine_format` (an action → main loop) polls up to 8 s for the writer
  (`sd_logger.cpp:179,1266-1268`) and then runs `f_fdisk/f_mkfs` with the main task
  **removed from the task watchdog** (`ScopedTaskWatchdogPause` `:182-199`, used `:1387,:1428`).
  (Rare maintenance op; see F-069 — note, don't necessarily fix.)
- **No loop control**: no component calls `disable_loop()` (grep: only one
  `enable_loop_soon_any_context` in the repo, `sd_logger.cpp:1889`); idle isotp/uds/ccp/portal
  loops run every pass.
- **Periodic ≥500 ms work in `loop()`** rather than `set_interval` (linbus 10 s, sd_logger
  stats) — already REVIEW lin#25; listed here because it is also a pattern in sd_logger.
- **Bypassing ESPHome bus components** (raw `spi_bus_initialize`, `uart_driver_install`,
  `adc_oneshot_new_unit`, own `httpd_start`) without declaring the claim to ESPHome's config
  layer — legitimate for timing, but then ownership must be validated (see §1.4).

---

## 3. Robustness risks that come from the architecture

1. **Failure does not propagate.** If can_gateway `mark_failed`s (`can_gateway.cpp:871,884,910`)
   or a port is bus-off, isotp/uds/ccp keep running and report *symptoms* (N_Bs/P2 timeouts,
   "CAN port cannot transmit"), and sd_logger's tap drain silently sees empty rings. No
   dependent checks `is_failed()`/port health (grep across isotp/uds/ccp/sd_logger/portal/linbus
   is empty). This is exactly the "looks like broken wiring" trap CLAUDE.md warns about, at the
   software layer.
2. **The main loop is the CAN control plane.** Cyclic TX uses scheduler timeouts on the
   main-loop task. Bus-off recovery backoff, observation drain, isotp timers
   (N_Bs/N_Cr/STmin), uds P2, and ccp deadlines run in component loop passes. Any
   blocking component (sd setup mount, confine_format, a slow automation fired from a drain,
   heavy API/MQTT publishing) stretches recovery and protocol timers for every bus. LIN is
   immune (own task); CAN is not.
3. **Terminal latches without re-arm.** The VCC monitor deletes itself after one trip
   (`sd_logger.cpp` `monitor_loop_`, `vTaskDelete`), and `dying_` is only ever set
   (`sd_logger.h:285`): a brown-out that recovers leaves logging off until reboot (memory:
   "solo-reset the DUT after one"). Recovery `exhausted` and `stopped_no_bus_traffic` are also
   terminal (`sd_logger.cpp:1216`, `:4256-4260`). Terminal-by-design is defensible; it should be a
   documented state machine with an explicit operator re-arm.
4. **Hidden hardware conflicts surface as runtime degradation, not config errors**: SPI2 vs an
   ESPHome `spi:` (e.g. a display), ADC1 vs `adc:` (`sd_logger.cpp:632-636` only warns "VCC
   emergency-close disabled" — a safety feature silently off), two httpd instances.
5. **Resource exhaustion is mostly well handled** — positive: all ISR→consumer rings are
   fixed-size, drop-newest with counters (`can_gateway.h:291-301`); sd rings count
   `dropped/card_dropped/text_dropped` and expire stale entries; uds/ccp/isotp allocate once in
   setup. Remaining per-event heap use is in the review ledger (lin#6, ci#6, cg#13). No
   unbounded queue found.
6. **Priority inversion surface**: five tasks across three components whose relative priorities
   are hard-coded independently (§2.4); the httpd collection task holds a card fd that bounds
   `unmount_card_()` (`collection_server.cpp:283-287`), coupling serving latency to card
   teardown and shutdown.
7. **Single point of stall in the drain**: one consumer that is slow inside `on_frame` (CCP
   automation, isotp `on_message` lambda) stalls every other subscriber of that port and the
   bus-off handling that follows it in `GatewayPort::loop_`.

---

## 4. Target architecture (what `docs/ARCHITECTURE.md` should say)

### 4.1 Layers
- **L0 Platform** — IDF drivers. Each hardware resource has exactly one owner class, declared
  in a table (TWAI n, UART n, SPI host, ADC unit, httpd port, logger callback).
- **L1 Cores** — freestanding headers: no ESPHome, no IDF, no `#ifdef USE_*` except sizing.
  Everything with a branch worth a test lives here. Shared primitives (SPSC ring, seqlock,
  backoff, counters) live in **one** header-only component (e.g. `espcars_core`, pulled by
  `AUTO_LOAD` — stays external-component-safe).
- **L2 Bus adapters (data plane)** — ISR/task code: `GatewayPort`, LIN task, sd writer/tap.
  They expose a narrow **port interface** upward: `subscribe()` (pre-setup), `send()`
  (loop-only), `health()`, counters.
- **L3 Protocols** — isotp, uds, ccp: loop context only, depend on the port *interface*, never
  on `CanGateway`/`GatewayPort` concretely.
- **L4 ESPHome glue** — entities, actions, triggers, codegen, final validation.

### 4.2 Rules
1. Dependencies point down; a component includes another component's **interface header**
   only (`frame_port.h`), never its implementation header.
2. Every public method is tagged `ISR | any-task | loop-only`; the tag is enforced where cheap
   (inject's task check is the model).
3. Cross-context data moves only through the shared primitives (SPSC ring, seqlock, relaxed
   atomic counters). Anything else needs a written justification and a real-thread host test.
4. Callbacks into another component run in loop context, are bounded, and **never run user
   automations** — they buffer and publish from the receiver's own `loop()` (the uds rule,
   made global).
5. One task/ISR priority table (`espcars_core/priorities.h`) with `static_assert`s for the
   relations (LIN > VCC > tap > writer = loop, with httpd ≤ writer).
6. Hardware ownership is validated at config time by one shared helper; components that bypass
   ESPHome bus components must register their claim.
7. TX matrix: every TX path names its gates; a transport/protocol instance on a `listen_only`
   port is a config error; raw lower-layer actions are documented as bypassing upper gates.
8. Health propagates: `port.health()` → isotp/ccp/uds/sd-tap report "transport down" as the
   cause, and set `status_warning` once, not per timeout.
9. No main-loop wait > 50 ms (`WARN_IF_BLOCKING_OVER_MS`); blocking card/flash work happens on
   the owning task; `setup()` only starts things.
10. No source-extraction tests: if a test needs it, it moves to a core.

### 4.3 Refactorings, ranked by value/risk

| # | Refactoring | Size | On-wire change? | Value / risk note |
|---|---|---|---|---|
| 1 | Write `docs/ARCHITECTURE.md` (graph, contexts table, ownership table, TX matrix, rules above) | S | No | Highest value per hour; makes every later review checkable |
| 2 | Central priority header + `static_assert`s; replace hard-coded `18/17/7/6/5` | S | No (same numbers) | Mechanical; removes comment-only contract |
| 3 | Config-time validation: isotp/ccp/uds on `listen_only` port → error; sd_logger SPI2/ADC1 vs `spi:`/`adc:`; shared cross-component config-lookup helper | S–M | No (rejects configs that cannot work) | Safety-relevant, cheap; pytest-only gate |
| 4 | Health propagation: `GatewayPort::operational()` + gateway failed flag; isotp/ccp/uds/sd-tap report cause, no request issued while down | S–M | Marginal (requests suppressed while port down) | Kills a recurring misdiagnosis class; bench-gated lightly |
| 5 | Global callback-context rule: isotp `on_message` automations and ccp response/connected automations deferred to own `loop()` | M | Yes, timing (CCP command chaining shifts by ≤1 loop) | Bounds the drain in time; bench-gated (`verify.py` + uds/ccp gates) |
| 6 | Extract `espcars_core` with one SPSC ring + backoff; port sd record/text rings onto it | M | No by intent, but writer/tap timing → bench-gated | Removes 2 untested ring impls; touches the tap-loss-sensitive path (memory: M6) |
| 7 | Introduce `frame_port.h` interface; `GatewayPort` implements it; isotp/ccp/sd-tap depend on it; optional ESPHome-`canbus` adapter later | M–L | No for TWAI if pure extraction; bench-gated because the gateway header moves | Do **after** C1–C3 land (they edit the same files); unlocks isotp/uds on MCP2515/C5 |
| 8 | Split `sd_logger.cpp` into card_io / writer / sources / collection / vcc_monitor; move FAT parse into a core; delete `extract_sd_logger_runtime.py` | L | No by intent; bench-gated (SD gates, `verify.py`) | Biggest maintainability win, highest regression surface; do in mechanical slices |
| 9 | Schedule CAN `cyclic_sends` between component loop passes | M | **Yes** — TX timing; bench pending | Implemented by [#247](https://github.com/kipp-ing/ESPCars/issues/247) with scheduler timeouts on the main-loop task |
| 10 | Move initial mount/scan/seal from `setup()` to the writer task; document terminal latches as a state machine with explicit re-arm | M | Boot timing only | Decouples boot of CAN/LIN from card health; confine_format left as-is per F-069 |

Not recommended: merging LIN into a generic frame-port now (different delivery semantics —
last-value vs queue — would need a product decision first), or splitting `portal_core.h`
(cohesive and tested).

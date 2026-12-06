# Handover — what is open, and the `can_gateway` findings ledger

Two things live here: **§1, the work queue** — everything genuinely open, in the
order a fresh session should pick it up — and **§3, the ledger** of the eight
`can_gateway` findings from the 2026-07-20 bench session and the 2026-07-25 code
review, compressed to what shipped, what is still owed, and the repro that is
the regression test.

Per-milestone detail lives in the documents §2 points at. Sessions whose
milestone closed are not kept as files; their durable findings were folded into
the specs, `tests/hil/HIL.md` and this ledger when they closed. `git log` has
the originals if a claim ever needs its provenance.

## 1. Open, in the order to pick it up

**1.0 PR #4 (Motorola bit-level decode, `modify.signals` / `set_signal`,
`modify.e2e`) was merged without the ring gate** — at the owner's request, with
the bench not attached to the build machine, after merging main (a6d1bd6) into the branch. Host (504 cases), pytest, `check.sh`
and `esphome compile` of the can_gateway test, bridge and isr_hook configs were
green. Owed, in this order: `verify.py` baseline (unchanged forwarding path must
still hit 19.4 laps/s), then a bench case for the new path — a rule with
`signals` + `e2e` on Orange, a peer checking the forwarded CRC against a full
recompute, and `set_signal` toggling pass-through. The ISR change is confined to
rules that declare `e2e` (8-byte copy + ≤8-byte bitwise CRC-8).

**1.0a PR #8 (`sd_logger` `#clock` time basis, with PR #9's `#ident` merged
into it) goes to main without any hardware run** — main (27abe14, new
since the branch point: #10 sdlog_decode) merged into the branch, `StreamReader` now
carries the opt-in `--estimates` clock and `sdlog_decode` was shown to read
`#clock`/`#ident` files unchanged (`test_ident_and_clock_lines_change_no_frame`).
`check.sh` (1108 pytest, 542 host cases, clang-format, config) and `esphome
compile` of `tests/build/sd_logger/test.esp32-c6-idf.yaml` were green; nothing
ran on a board. Owed, on Orange with `tests/hil/clock-orange.yaml`: the clock
spec's H1–H8 (`docs/sd_logger-clock-spec.md` §7 — boot basis, SNTP, warm reset,
deep sleep drift, card floor, resync correction, reset matrix, then `verify.py`
exit 0), and #9's I1 riding along — `sdlog.py check` after a boot, a rotation
and a deep-sleep wake shows an `ident` line for every file, its `mac`/`elf`
matching `dump_config`'s `ident:` line, and that `mac` equal to the WiFi `Local
MAC`. A field test on a car device started 2026-10-11; it is evidence, not the
bench run. Its first finding is fixed on the branch: on the C6 `#ident` named the
802.15.4 EUI-64's first six bytes as `mac` (`…:ff:fe:…`) and only 9 `elf`
digits (spec F1j I2); re-check both on the next flash. Its second finding is
fixed too: ESPHome's sntp fires `on_time_sync` from its first `loop()` whenever
the clock is already valid, so every warm reset and every wake was relabelled
`utc/sync` 0.37 s after boot (clock spec C12 now requires the clock to have
moved); on the next flash a warm restart must stay `utc/warm` and a wake
`drift/sleep` until SNTP really syncs. Unconfirmed, one run: that C6's RC sleep
clock was ~12.8 s off after ~15 min of deep sleep (~1 %); the fixed image
measures it as `drift` + correction.

**1.0b F2c (the next boot seals a torn file, `#close,…,recovered`) has no hardware
run.** Branch `feat/sdlog-torn-recover`: `torn_seal.h` (host: 17 cases incl. fault
injection on every step), `read_card_tails_()` seals inside the C5 boot read,
`torn_unsealed` in the stats lines and `/sdlog/status`, readers accept `recovered`.
`check.sh` and `esphome compile` of the sd_logger test were green. Owed: the spec's
HIL row — power-cut a board while logging, reboot, `sdlog.py check` on the fetched
chunk shows `close recovered (power cut)`, the fleet pass is `ok`, a second reboot
leaves the file byte-identical (R2), and H5 `dropped=0` across that boot (R4), then
`verify.py` exit 0. Found on a car device on 2026-10-11: a torn chunk with no
`#close` made every fleet pass report an error. A torn file older than the three
newest, like that one, is not reached (R4). Clear it by hand: fetch
`GET /sdlog/f/<name>`, archive the copy, then `POST /sdlog/done/<name>`. Do not
loosen the collector's "no `#close` = short transfer" rule.

**1.0c `on_shutdown()` could lose `#close` on an OTA reboot — fixed, bench pending.**
The sdlog-core-b2 review fix requests close and immediately notifies the writer
from `on_shutdown()`; it no longer blocks the main loop for 20 × 10 ms. A new
`teardown()` returns false until a release/acquire completion acknowledgement
states that the writer finished file/card/server cleanup. Notification and task
retirement share a lock so a notification cannot target a deleted task. Frozen
writers also wake on emergency close and leave their wait for format stop.

Verified against the **installed ESPHome 2026.11.0** package, not just the proposed
fix: `core/application.cpp` calls `run_safe_shutdown_hooks()` (including
`on_shutdown()`) before `teardown_components()`, which repeatedly polls components
returning false; `core/component.h` defines true as complete. The application
still caps safe reboot teardown at **1000 ms** (`core/application.h`), so a card
operation exceeding that shared deadline can still be cut by restart. Forced
reboot skips teardown. Host cases reproduce the former premature completion and
missing wakeup; hardware is still owed: OTA under ring load, freeze plus shutdown,
and a delayed card operation, then inspect `#close`/tail and timeout diagnostics.
F2c remains the fallback for a restart that outlasts the framework budget.

**1.1 The ring gate has not run since the beacon move.** `verify.py --seconds 45
--min-laps 75`, baseline 875 laps / 45 s = 19.4 laps/s, zero errors. A real
device attached to the bench for testing transmits in the same range at
50 Hz, which under the old `0x0F0 + node*2 + bus` scheme was exactly Blue's
bus0 beacon slot, so Blue could not join the ring while it was cabled. The
block moved to base `0x0C0` (`dbcfa30`), which clears the collision — but
**"unblocked" is not "passing"**, and nothing has re-run it. This is the gate
every component-behavior change is measured against.

**1.2 Green's CAN front end is mute, and it blocks 1.1.** Untouched — Green was
deliberately offline through the `uds` sessions. Note the diagnosis rule before
starting: never infer a wiring fault from symptoms, because an unpowered
transceiver reproduces every one of them. Run `script/hil/selftest.py` and read
its report, which refuses a wiring verdict for a port whose transceiver gate
failed.

**1.3 The soak card outgrew the collection index.** The card carries 700+ sealed
chunks from months of bench history against `collection.max_chunks: 256`, so
every chunk a new run seals is refused from the index and is neither servable
nor reclaimable: `chunk index full (256 of 256 entries): L0000768 is untracked,
so retention cannot reclaim it (raise collection.max_chunks; 513 refused so
far)` — the component names its own fix. Clear the card or raise `max_chunks`
before the next soak. Open design question worth deciding at the same time:
whether refused-at-seal chunks should be adopted into freed slots. Today they
are orphans forever. This also blocks the `check --strict` half of the recorder
soak (the counters half is done: 238 records/s, all drop counters 0 across
170 s).

**1.4 Todo 2 — `cyclic_sends` interval floored by the main loop.** The only
bench-reproduced bug still fully open, and the one Phase 1 item in
[`ROADMAP.md`](ROADMAP.md) nothing has moved. Detail in §3.2.

**1.5 One jumper unblocks two ledger items: open JP20 on Green**
(`GPIO11→CAN2_RX`). Green's CAN2 is a lone node on a terminated stub with JP20
closed. Alone on a bus it gets no ACK, TEC climbs to 128, and ISO 11898's
ACK-error exception then freezes TEC — so it parks at error-passive and
**bus-off is unreachable by the standard**, which is why the repro cannot arm.
Opening JP20 floats GPIO11 (held recessive by `mr-green-issue1-pullup.yaml`), so
the controller reads recessive while transmitting dominant → *bit* error, which
has no exception → TEC to 256 → bus-off → recovery → flap ~1/s. Unblocks Todo
1's entry path (§3.1) and Todo 3's race (§3.3).

**1.6 M6 collection, three questions the load runs left open.**

- `/sdlog/status` times out during a transfer (curl exit 28 at 20 s), reproduced
  with CAN load underneath: the httpd is single-threaded, so a fleet poller
  cannot get status while a pull runs.
- Radio cost and server cost are still confounded — the `ring-wifi` / `soak-wifi`
  rigs never ran, and the load run took its baseline from the same boot instead,
  which answers "does it drop records" but not the attribution question.
- `#gap` reconciliation is not closed: `discarded_chunks=0` all run, retention
  never fired at `retention_percent: 90` on a 3 %-full card.

**1.7 Smaller, unowned.**

- The route-less `bus_load` silent-zero shape: build the repro, or reject the
  shape at config time.
- `uds.raw` logs neither its request bytes nor a tie from response back to
  request, so two queued probes are attributable only by order; and a raw
  request drawing NRC 0x31 goes through the suspend path and logs `group '?'` —
  truthful, but "raw request" would read better.
- `uds.execute` is the one action never fired on hardware: the curated catalog
  contains no executable group, so firing it needs a catalog with one. A
  deliberate gap, not an oversight.
- Ledger leftovers: Todo 7b (§3.7), Todo 4's counter and `reclaim_head` check
  (§3.4), Todo 8's two never-compiled config shapes (§3.8).

**1.8 `portal` spec v1.5 ("Daumen", branch `feat/portal-daumen`): no board run yet.**
Backend is in (UI hints injected into the page at codegen, value limits / `level`, `limit`
why, `on_demand` / `not_requested`, built-in `switch_off` provider, `borrow`; spec
[`portal-spec.md`](portal-spec.md) §4.9, §5.3, PS-M6). Host, pytest, `check.sh` and `esphome
compile` of `tests/build/portal/test.esp32-c6-idf.yaml` green. Static RAM of that build: 151316 B
before, 151324 B with the new code on the unchanged config (+8: the limits table pointer), 152324 B
with the extended config (its 3 extra template sensors and 4 nodes, not the feature). Owed on a
board: a limit crossing advances `seq` and shows `limit` evidence; `switch_off` node goes absent
when its switch is turned off over the portal; heap with the new page open (largest block ± 1 KB).

**1.9 ESPHome upstream quality — long-running, not urgent.** The plan
[`PLAN-esphome-quality.md`](PLAN-esphome-quality.md) (decided 2026-11-22) is
mostly for Codex, one phase per PR. A PR titled `[bench-pending]` waits for
`verify.py` exit 0. P0 (esphome 2026.11.0, `AGENTS.md`) is in.

  An ESPHome-style review (2026-11-23, upstream's own review prompts) is the
  queue for the rest: [`REVIEW-esphome-2026-11.md`](REVIEW-esphome-2026-11.md),
  one row per finding with an ID and a status. Batch 1 (#49–#53) fixed the
  TX-safety findings and the worst glue bugs; #53 makes `source_address`
  mandatory for isotp extended addressing. Batch 2 (#55–#61, 2026-11-24) fixed
  the functional bugs of every component (uds#5/6/8/9/11, ci#4/7/10–13,
  lin#2–5/7/8/10/19–22, cg#3/5/7/9/11/12/14–16/25, po#3/5–8/10–13/22,
  sdc#1–7/10–14, sdr#1–4/7–9). All twelve PRs are bench-pending in the P9 ledger.

  **Next is the P9 bench run, not batch 3** (decided with Jan 2026-11-24):
  [`../tests/hil/P9-RUNBOOK.md`](../tests/hil/P9-RUNBOOK.md) against `cb0db60`.
  The batches touch hot paths — LIN RX decode, the gateway ring push (depth 48
  gained five instructions per push), the sd_logger writer and tap drain — so
  P9 must cover `verify.py` (19.4 laps/s, zero errors), the CAN-only stress rig
  with M6 loss = 0, LIN wire timing on the scope, a card swap, and the heap floor
  over a long run. Behaviour changes to expect there: `inject()` refuses callers
  outside the main loop (cg#3); `bus_off` publishes at startup (cg#16); a queue
  whose consumer made no progress for 10 min is expired with loss markers
  (sdc#10 — a streaming queue never expires); LIN `error_rate` counts fault
  events over observed frames (lin#19); several configs that compiled but were
  broken now fail validation.

  Open "blocker" rows after batch 2, for after P9:
  - heap churn on hot paths — a vector or string per frame or action (lin#6,
    cg#13, ci#6, po#14, sdc#8, sdc#9, sdr#5). Works today; matters for a
    long-running car config, so let P9's heap-floor numbers rank them.
  - uds#7: flashed-catalog rebinding checks names and element count only, so a
    type change in a re-flashed catalog publishes wrong values silently.
  - upstream-only: cg#1 (`#error` on IDF ≥ 5.6), cg#2 (ISR rings may land in
    PSRAM — no PSRAM on the C6 boards).
  - convention/tests: schema extractors (uds#10, cg#10, po#4, sdr#6), `CONF_`
    redefinitions (lin#12), runtime coverage (lin#13, ci#14 — partly met by the
    `test_glue_*` binaries).
  - clang-tidy on the non-CI fixture `sd_logger/test-taponly` still reports two
    pre-existing findings (redundant `return` in the confine-format path,
    `tap_translate.h` nested namespaces); CI analyses only each `test.yaml`.

  The convention rows (enum prefixes, `millis()` in `loop()`, bare
  `mark_failed()`, annotations, schema extractors, `CONF_` redefinitions, `final`,
  includes) are P1–P8 work; the review's lesson 6 — port upstream's remaining
  `ci-custom` lints — would make CI catch them.

**1.10 C5 CAN in `can_gateway` (Todo 4, §3.4) — first, before the C5 can run
any ESPCars CAN code. Findings only (2026-12-06); no code changed.** The next
session sets a multi-agent plan with Jan first, no fix on the go.
The rejection's premise is now
confirmed from documentation, not yet on silicon (detail and sources in §3.4,
"Re-read 2026-12-06"): on the C5 every frame mounted in hardware gets
`on_tx_done(is_tx_success=false)` at bus-off, so `loop_()`'s eager
`reclaim_head()` pops a frame that is still in the driver's software queue and
will be replayed after recovery. `can_gateway` itself is otherwise C5-ready: it
uses the `esp_twai` on-chip API, which the OBDC5 bring-up drove successfully;
PCB-dev's B-108 (stock `esp32_can` does not link for the C5) does not touch it.
What the plan has to cover:
  - a contract switch keyed on `SOC_TWAI_SUPPORT_FD`: no eager reclaim on v2,
    every mounted frame completes through `on_tx_done`; keep `complete()`'s
    self-healing and the "release only if occupancy changed" guard;
  - the C5 mounts up to `tx_slot_num` frames at once (the 5.5.6 driver batches
    into `p_curr_tx[]`), not one — tracker capacity, `tx_queue_depth` accounting
    and the in-order-completion assumption must hold for a batch;
  - host cases in `tests/host` for the v2 event model (bus-off with a batch
    mounted and frames queued; completion before and after the loop's reclaim);
  - a silicon test: force bus-off on the C5 with frames mounted and queued,
    recover, and have a witness check the payload sequence — no stale or
    duplicated frame, no slot leak, no double release (counters);
  - only then drop `UNVERIFIED_HAL_VARIANTS[VARIANT_ESP32C5]` and the `#error`.

  Bench on 2026-12-06 (enumerated by MAC; boards attached but not ours to
  touch: Green `F0:F5:BD:0E:DD:50`, the retired Orange `20:6E:F1:0A:D1:E0`, and
  one non-Espressif modem port):
  - OBDC5 sample 2, ESP32-C5HR8 rev v1.2, `14:C1:9F:8B:24:FC` — **flash blank**
    (ROM boot loop, `invalid header: 0xffffffff`), not dead. Sample 1 in
    PCB-dev's G9 log is `…:24:D8`. Its CAN1 needs a termination on the bench:
    `R_BIAS1` is DNP, and unterminated CAN1 failed self-test at 500 kbit/s (G9).
  - a new C6, rev v0.2, `A0:F2:62:45:E0:C0`, 4 MB — unknown ESPHome image
    (IDF 6.1.1 bootloader, VERBOSE I2C scan). Not yet in `ports.py`.
  - Purple, confirmed by `esptool chip-id` (`94:B9:7E:E4:80:C0`). `ports.py`
    matches him on CP2102 serial `0001`, the factory default, so any CP2102
    board would show as Purple — confirm by chip MAC. His console turns to
    garbage right after the logger banner (UART0 reconfigured?) — unexplained.
  - The P9 runbook assumes three C6 adapters (Green, Blue, Orange); this rig
    (C5, C6, Purple) does not map onto it one-to-one.

**1.11 Rig v2 and the C5 — the multi-agent plan (decided with Jan 2026-12-06).**
The three-C6 ring (Green/Blue/Orange) is gone from the bench. The ESPCars rig
is now **the rear Ugreen hub** (`location 2-1.4.4.3.*`), chosen for hardware
variance: one C6 (TWAI HAL v1), one C5 (TWAI-FD HAL v2) and a classic ESP32
with an on-chip TWAI *and* an external MCP2515. The front hub (`2-1.4.4.2.*`:
Green `F0:F5:BD:0E:DD:50`, the old Orange `20:6E:F1:0A:D1:E0`) is not ours —
never flash or reset it.

| name | chip, MAC | CAN ports | LIN | beacon slots |
|---|---|---|---|---|
| **Mr. Cyan** | C6, `A0:F2:62:45:E0:C0` (adapter-board pinout assumed — selftest confirms) | bus0 GPIO2/3, bus1 GPIO10/11 | master | node 0: `0x0C0`/`0x0C1` |
| **Mr. Yellow** | C5 OBDC5 sample 2, `14:C1:9F:8B:24:FC` | can1 RX GPIO0 / TX GPIO8, can2 RX GPIO12 / TX GPIO11 (UART0 pins) | — | node 1: `0x0C2`/`0x0C3` |
| **Mr. Purple** | classic ESP32, CP2102 (`94:B9:7E:E4:80:C0`) | twai RX GPIO25 / TX GPIO26, MCP2515 CS GPIO5 | lin0 slave | node 3: `0x0C6`/`0x0C7` (unchanged) |
| Mr. White | S3, `DC:54:75:E1:B2:8C` | none | — | — |

Target topology, three two-node segments at 125 kbit/s, each terminated at
both ends (Yellow's CAN1 has `R_BIAS1` DNP — it needs an external 120 Ω):

```
segA:  Cyan.bus0  ======  Yellow.can1
segB:  Yellow.can2 =====  Purple.twai
segC:  Purple.mcp2515 ==  Cyan.bus1
LIN:   Cyan (master) ---- Purple lin0 (slave)
token: Cyan.bus0 -> [Yellow can_gateway, v2 HAL] -> segB -> Purple TWAI rx
       -> relay -> MCP2515 tx -> segC -> Cyan.bus1 rx = lap closed
```

Every controller type sits in the token path, and both of Yellow's ports have
a neighbour that can serve as bus-off injector and witness. The old 19.4 laps/s
baseline belongs to the old ring; the first green `verify.py` run on this ring
sets the new number, and CLAUDE.md / HIL.md are updated with it.

Work packages. Codex implements (it cannot compile, flash or reach the bench);
Claude reviews, compiles, runs every bench gate and merges. One branch and
one PR each, worktrees under `.claude/worktrees/`.

| id | who | branch | depends on | delivers |
|---|---|---|---|---|
| R1 | Codex | `codex/rig-v2` | — | `ports.py` (cast above, front hub marked foreign), slot map, `selftest.py` for Cyan/Yellow/Purple, `ring-{cyan,yellow,purple}.yaml`, `verify.py` criteria for the new ring, HIL.md cast/topology/ring rewritten, P9 runbook board mapping |
| C1 | Codex | `codex/c5-tracker` | — | §1.10: v2 contract in `gateway_core.h`/`can_gateway.cpp` keyed on `SOC_TWAI_SUPPORT_FD`, batch mounting, the untracked-slot counter (§3.4 "left open"), host cases; contract comments reworded to IDF 5.5.6. The C5 stays rejected by default; a temporary bench-only `allow_unverified_hal: true` lets the rig build it |
| C1r | Claude subagent | — | C1 | independent read-only review of C1 against §3.4, not against the PR's own claims |
| C2 | Codex | `codex/c5-busoff-gate` | R1, C1 | the silicon gate: a neighbour forces Yellow to bus-off with frames mounted and queued, recovers, a witness checks the numbered payload sequence (no stale, no duplicate), counters show no slot leak and no double release; `script/hil/c5_gate.py` exits 0/1 |
| B1 | Claude + Jan | — | R1 | Jan cables the topology; selftest all-PASS; `topology.py --expect` |
| B2 | Claude | — | B1, C2 | C5 gate green on both Yellow ports, then `verify.py` exit 0 on the new ring → new baseline |
| C3 | Codex | `codex/c5-enable` | B2 | drop `UNVERIFIED_HAL_VARIANTS[ESP32C5]`, the `#error` and `allow_unverified_hal` |
| K | Claude | — | B2 | everything on main: #66, R1, C1, C2, C3; #25 rebased; #26 after a green `verify.py` on the new ring; #63 finished; #17 closed; every stale branch, local `backup-old-main`/`rescue/*`, the stashes and merged worktrees deleted |

Done = selftest all-PASS, the C5 gate green, `verify.py` exit 0 on the new
ring, and `main` the only branch.

## 2. Where the detail lives

| document | what it carries |
|---|---|
| [`../tests/hil/HIL.md`](../tests/hil/HIL.md) | the bench: cast, gates, topology, wiring, and the hygiene traps that have each cost a session |
| [`../private/notes/HANDOVER-uds.md`](../private/notes/HANDOVER-uds.md) (gitignored, bench-specific) | the `uds` milestone — what is proven at which tier, what the factory database settled against an independently reverse-engineered reference, and the hazards that would have wedged the client |
| [`HANDOVER-m6-headroom.md`](HANDOVER-m6-headroom.md) | M6 headroom: the tap-loss mechanism and its fix, where the heap goes, the ranked catalog of unpulled levers, and §7a's heap floor — read before planning the in-car config |
| [`../private/notes/HANDOVER-guest-bms.md`](../private/notes/HANDOVER-guest-bms.md) (gitignored, bench-specific) | the bench pack: the DBC that actually matches (12/12 ids), the SNA convention, the `ALL_ERR` trap, and the Motorola decode gap. Diagnostic TX to it is authorised |
| [`DESIGN-uds.md`](DESIGN-uds.md), [`uds-catalog-format.md`](uds-catalog-format.md), [`uds-user-guide.md`](uds-user-guide.md) | `uds` design rationale, the normative `.dcat` format, and the how-to |
| [`can_gateway-user-guide.md`](can_gateway-user-guide.md), [`linbus-user-guide.md`](linbus-user-guide.md) | the how-to for `can_gateway` (bridging, filters, cyclic sends, bus-off recovery) and `linbus` (master/slave/listener, checksum handling, self-test) — no separate design docs for either, the component sources carry the "why" |
| [`sd_logger-spec.md`](sd_logger-spec.md), [`sdlog-collection-design.md`](sdlog-collection-design.md), [`sdlog-phase-b-wire-contract.md`](sdlog-phase-b-wire-contract.md), [`sd_logger-user-guide.md`](sd_logger-user-guide.md) | the recorder: component spec, collection design, the normative wire contract, and the how-to |
| [`PLAN-esphome-quality.md`](PLAN-esphome-quality.md), [`../AGENTS.md`](../AGENTS.md) | the road to upstream quality (phases P0–P8, what counts as behavior-neutral) and the agent guide for Codex |
| [`REVIEW-esphome-2026-11.md`](REVIEW-esphome-2026-11.md) | the ESPHome-style review: every finding with its ID, file, upstream rule and status — the queue behind §1.9 |
| [`commissioning-mr-purple.md`](commissioning-mr-purple.md), [`hil-rig-spec.md`](hil-rig-spec.md), [`bench-hmi-wiring.md`](bench-hmi-wiring.md), [`TODO-bench-hmi.md`](TODO-bench-hmi.md) | the second platform, the rig, and the board-level SW/HW items |

## 3. The `can_gateway` findings ledger

Todos 1–2 came off the bench on 2026-07-20 — real, reproduced on silicon. Todos
3–8 came out of a static code review on 2026-07-25 and were verified against the
source, not against reality; where the bench has since spoken, it says so.

All were addressed on 2026-07-25. Verification after: 273 pytest cases, 120 host
cases, `esphome config` on all ten build yamls, compile on the full-feature C6 /
no-diagnostics bridge / classic-ESP32 monitor, clang-format clean. The hardware
run of 2026-07-26 gave the verdicts in each entry below.

### 3.1 Todo 1 — a healthy port delivered no RX while its sibling cycled bus-off

**Fixed 2026-07-25; mechanism confirmed on the bench 2026-07-26. The bus-off
entry path is still unproven — it needs §1.5.**

*Symptom, reproduced twice on silicon:* a board with both TWAI ports up and
forward-all routes, where port 1 sits on a dead bus (bus-off → recovery ~1/s
forever) and receives a periodic `can_gateway.send`. Port 0 on a live bus then
transmits fine and **hardware-ACKs incoming frames** — the peer's TEC stays 0,
impossible otherwise — but software RX is dead from boot: `rx 0.0%`, zero
decode-sensor updates.

*Root cause:* `handle_rx_isr` shed **before** it retrieved the frame, and every
consumer of a received frame sat after the shed points (gateway disabled,
destination bus-off, no TX slot). So a port that both forwards and observes lost
all of its non-forwarding function whenever forwarding was shed. No IDF bug was
involved — `twai_hal_read_rx_fifo()` pops the frame before `on_rx_done`, so
declining to receive simply discards it; nothing wedges.

*What shipped:* every non-forwarding consumer — bus-load bits, per-ID timings,
snapshot ring, observation ring — moved into one inlined `run_rx_taps_()`
reached from all three receive paths. `tap_shed_frame_()` taps from
`rx_staging_frame_` after each shed, but only when some tap on that port has a
consumer, so the extra copy is the price of a shed and never of a forward. With
no diagnostics compiled in, `CAN_GATEWAY_HAS_RX_TAPS` collapses both helpers to
empty stubs and a shed stays one counter increment and a return — the v0.5 data
plane byte for byte. `tests/build/can_gateway/common_bridge.yaml` exists to keep
that branch compiled in CI; it broke once during the rework.

The second symptom closed with it: a disabled gateway still receives and taps,
so `bus_load`, per-ID timings, `last_frame` and the decode entities stay live.
`set_enabled`'s header contract was rewritten to say that instead of merely
claiming it.

*Bench verdict:* run on the enable gate rather than the bus-off gate, because
all three shed points call the same `tap_shed_frame_()` and only the enable gate
is reachable without re-wiring. Pre-fix, gating forwarding froze the observe ring
dead (`observed` +0/s) and made `bus_load` read 0.0 % on a 24 %-loaded segment;
post-fix both hold full values (`observed` +20/s, rx 11.9 %) while
`disabled_shed` climbs at 142/s, `observe_overflow` 0. The rework costs nothing
measurable: 875 laps / 45 s, the pre-fix baseline exactly.

*Still owed:* the destination-bus-off entry path. `shed bus_off` stayed at 0 for
a full run because the repro cannot arm — see §1.5. An earlier revision of this
file claimed Green's CAN2 "sits dominant"; that was inferred from TEC 0 and never
measured, and a quiet probe disproved it (REC 0, zero errors, idle recessive).

*The repro is the regression test.* Add to any `tests/hil/mr-green.yaml`:

```yaml
can_gateway:
  ports:
    - id: can1        # live segment (bridged to Blue by Orange)
      tx_pin: GPIO2
      rx_pin: GPIO3
      bit_rate: 125kbps
      observe_queue_depth: 32
    - id: dead        # CAN2, jumpers open on Green -> floats, goes bus-off
      tx_pin: GPIO10
      rx_pin: GPIO11
      bit_rate: 125kbps
  routes:
    - from: can1
      to: dead
    - from: dead
      to: can1
interval:
  - interval: 250ms
    then:
      - can_gateway.send: {port: dead, can_id: 0x123, data: [0x01]}
```

With it applied, Green's `Token return` sensor goes silent and the ring stalls
(`TOKEN LOST`); revert → ring green. Definition of done: ring stays green with
the repro configured, the `bus_off` route counter climbs at bus rate *while*
decode sensors keep updating, and a build yaml covers the
two-port-with-dead-sibling shape.

### 3.2 Todo 2 — `cyclic_sends` interval floored by the main-loop period — OPEN

**Untouched in code.** Intervals of 4 ms and 10 ms both transmit at ~62 f/s
(≈16 ms effective): cyclic transmission is paced by the ESPHome main loop, and
config validation accepts any interval, which misleads. Two streams configured
for ~35 % combined load produced 11.6 % per segment.

The 2026-07-26 attempt to quantify it **failed for instrument reasons**: a 10 ms
rotating-ID send measured +242.2/s, but `injected` is a port counter that
aggregates every software TX on that port, so it does not isolate one interval.
Two decompositions disagree (~13.5 ms vs ~10.7 ms effective), and frame-bit
estimation cannot settle it. *The measurement that would work:* send one **fixed**
`can_id` from one interval, subscribe the peer to that ID, and read the peer's
`observed` counter, which increments once per ring push.

*Where to look:* the cyclic engine in `can_gateway.cpp` (search `cyclic`, driven
from `loop_`) and the `cyclic_sends` schema in `components/can_gateway/__init__.py`.

*Options, short-term first:* (1) validate/warn when the interval is below
scheduler resolution, and document the floor plus the many-IDs aggregate pattern
(HW-22 sustained ~2000 f/s with ~100 cyclic IDs); (2) longer term, move cyclic TX
to a GPTimer/ISR path — which must respect the ISR-flash-audit discipline from
the PCB repo (`test/tools/isr_flash_audit.py`).

*Definition of done (short-term):* a schema test asserting the warning, a docs
note in the component, and a bench measurement showing either honest warnings or
true configured rates.

### 3.3 Todo 3 — `inject()`'s bus-off check was a TOCTOU

**Fixed 2026-07-25. Soak clean 2026-07-26, but the race was never exercised — it
needs §1.5.**

*Defect:* `inject()` read `is_bus_off()`, then ~100–200 cycles of slot setup ran
before `portENTER_CRITICAL`. A state-change ISR in that window flips the port to
bus-off, and `twai_node_transmit()` then hits a guard that expands to
`esp_rom_printf`: a busy-wait UART write of ~48 chars ≈ **4 ms with all
interrupts masked**. Both TWAI RX FIFOs overrun (a 500 kbit/s bus delivers ~20
frames in that window) and frames are silently lost on both ports.

*What shipped:* the `is_bus_off()` read moved inside `portENTER_CRITICAL`, next
to the occupancy gate, so check and hand-off are one atomic step and both feed
the same `accepted` decision. The outer check survives as a cheap early-out and
its comment now says it is not the binding one. Both driver-cost comments were
corrected while in there: the bus-off guard costs the lockless busy-wait UART
write, whereas the queue-full path is the one that can abort in
`lock_acquire_generic` — the old comment blamed the wrong mechanism for both.
The same check in `handle_rx_isr` was never affected: `dest`'s state-change ISR
runs at the same priority and cannot preempt.

*Bench verdict:* a 10 min soak (`tests/hil/mr-green-todo3.yaml`) ran ALL GREEN at
20.0 laps/s with 90 699 accepted injects, `tx_fail`/`bus_err`/`observe_overflow`
all 0, no loop-stall warning, and `fail_reason` correctly reporting "tx queue
full" rather than "bus off". **But the TOCTOU window never opened** — it needs
the destination to *transition* to bus-off between the outer read and the
critical section. No regression; the flapping-port soak is still owed.

### 3.4 Todo 4 — the `OutstandingTracker` bus-off contract does not hold on ESP32-C5

**Closed 2026-07-25 by rejecting the C5, in two layers plus a guard.**

*Why it matters:* the contract in `gateway_core.h` — a frame halted by bus-off
never gets `on_tx_done`, so `reclaim_head()` may free its slot — holds for the
**v1** TWAI HAL (the C6 has no `SOC_TWAI_SUPPORT_FD` and builds `twai_hal_v1.c`,
which clears the TX-occupied flag on bus-off without raising
`TWAI_HAL_EVENT_TX_BUFF_FREE`). The C5 is the only 5.5.4 target with
`SOC_TWAI_SUPPORT_FD`; `twai_hal_v2.c` derives `TX_BUFF_FREE` from the
TXT-buffer hardware-command interrupt, which **also** fires on the abort
transitions a bus-off causes, so the halted frame plausibly does complete.

*The failure scenario that justifies the rejection:* bus-off with
`outstanding_ = [F0 mounted, F1 queued]`. `on_tx_done(F0)` pops and releases F0;
`loop_` then sees bus-off with `bus_off_head_reclaimed_ == false` and
`reclaim_head()` pops **F1** — which the driver still holds a pointer to. After
recovery the driver transmits from a slot since re-acquired and overwritten:
**wrong ID/payload on a vehicle bus.** When F1's `on_tx_done` finally arrives,
`complete()` reports "not tracked", mutates nothing, and the slot is released
anyway → double release → cascading pool corruption.

*What shipped:* an `#error` on `defined(SOC_TWAI_SUPPORT_FD) &&
SOC_TWAI_SUPPORT_FD` so no build reaches the v2 HAL, with both HAL contracts
documented side by side above it; `_validate_hal_variant` (V27,
`UNVERIFIED_HAL_VARIANTS`) rejecting the same variant at config time with a
readable message rather than a preprocessor error in a build log, covered by
three tests including that the C6 stays accepted; and `handle_tx_done_isr`
releasing a slot only when `complete()` actually changed occupancy — leaking one
slot is recoverable, handing the same slot to two owners is not.

*Left open:* the untracked-slot path has no counter; `reclaim_head()` still does
not verify it is popping the frame the hardware halted; and C5 support itself —
teaching the tracker the v2 event model and confirming it on silicon — is future
work, not a lost cause.

*Re-read 2026-12-06 against ESP-IDF 5.5.6* (ESPHome 2026.11 pins 5.5.6 as
recommended/latest/dev). Work item: §1.10.
- **The driver changed since 5.5.4.** `esp_twai_onchip.c` no longer has a
  `tx_mount_queue` or "one hardware TX buffer": it fills up to `tx_slot_num`
  hardware slots per batch (`p_curr_tx[TWAI_HAL_TX_BUFFER_SLOT_NUM]`, 8 max in
  the HAL; `tx_slot_num` = the controller's buffer count), starts the next batch
  only when every slot of the current one is done and the node is not bus-off,
  and restarts from the queue on bus-off → error-active. The tracker's contract
  comment in `gateway_core.h` still describes 5.5.4 and needs rewording.
- **v1 (C6) still holds the contract.** `twai_hal_v1.c` clears
  `TX_BUFF_OCCUPIED` on bus-off ("Any TX would have been halted by entering bus
  off") and raises `TX0_DONE` only on the TX interrupt, so the halted frame gets
  no `on_tx_done`; on recovery the driver overwrites `p_curr_tx[0]`.
  `reclaim_head()` is right there. (C6 has one slot.)
- **v2 (C5): every mounted frame completes, as failed.** `twai_hal_v2.c`
  `twai_hal_get_events()` sets `TX_DONE_SLOT(i)` for each slot whose status is
  SUCCESS, FAILED or ABORTED on `TWAIFD_LL_INTR_TX_DONE` (=
  `TWAIFD_TXBHCI_INT_ST`); the ISR calls `on_tx_done` with
  `is_tx_success=false` for FAILED/ABORTED and clears the slot. The CTU CAN FD
  core decides what bus-off does: datasheet v2.7.0 §2.9.6 — with
  `SETTINGS[TBFBO] = 1`, "All TXT buffers which are in “Ready”, “TX in Progress”
  or “Abort in Progress” immediately go to “TX failed” state … it is default
  configuration". The C5 register header (`soc/esp32c5/register/soc/twaifd_struct.h`)
  gives `tbfbo` default 1 and IDF never writes it. §2.12.3: any move from Ready /
  TX in progress / Abort in progress to TX OK / Aborted / TX failed raises
  `TXBHCI` (only a SW abort of a Ready buffer does not). In the same ISR pass the
  FSM change (bus-off) is handled before the TX completions.
- **So the failure scenario above is real, and wider:** the halted frames —
  up to `tx_slot_num` of them — complete and are released through
  `complete()`; `loop_()` then sees bus-off and `reclaim_head()` pops the next
  tracked entry, which the driver still holds in its software queue and replays
  after recovery. With `fail_retry_cnt = -1` the `TBFBO = 0` path (buffer back to
  Ready, resumes after reintegration — CTU issue #129) is not the one we get,
  because the bit defaults to 1.
- **Still to confirm on silicon:** `tx_slot_num` on the C5; that this core
  revision behaves as datasheet v2.7.0 (CTU issue #331 records an older core
  that did not raise `TXBHCI` for Ready → TX failed while bus-off); whether
  completions inside one batch arrive in submission order (default slot
  priority 0 > 1 > 2 per the driver comment).

Sources:
[IDF v5.5.6 `twai_hal_v2.c`](https://github.com/espressif/esp-idf/blob/v5.5.6/components/hal/twai_hal_v2.c),
[`twai_hal_v1.c`](https://github.com/espressif/esp-idf/blob/v5.5.6/components/hal/twai_hal_v1.c),
[`esp_twai_onchip.c`](https://github.com/espressif/esp-idf/blob/v5.5.6/components/esp_driver_twai/esp_twai_onchip.c),
[`twaifd_ll.h`](https://github.com/espressif/esp-idf/blob/v5.5.6/components/hal/esp32c5/include/hal/twaifd_ll.h),
[`twaifd_struct.h`](https://github.com/espressif/esp-idf/blob/v5.5.6/components/soc/esp32c5/register/soc/twaifd_struct.h),
[CTU CAN FD datasheet](https://canbus.pages.fel.cvut.cz/ctucanfd_ip_core/doc/Datasheet.pdf) §2.9.6, §2.12.3,
[CTU issue #129](https://gitlab.fel.cvut.cz/canbus/ctucanfd_ip_core/issues/129),
[CTU issue #331](https://gitlab.fel.cvut.cz/canbus/ctucanfd_ip_core/-/issues/331).

### 3.5 Todo 5 — an unbounded `filters` list truncated to `uint8_t`, failing open

**Fixed 2026-07-25, fully.** `filters` was validated with `cv.Length(min=1)` and
no maximum, while `len(rules)` was passed into a `uint8_t rule_count`. 256
filters → 0 → every rule dropped → the route degrades to bare `default_action`.
With `default_action: accept`, a route written as an allow-list **forwards
everything onto a vehicle bus**, and neither config nor compile says a word —
narrowing in a call argument is not diagnosed. High impact, low likelihood.

`MAX_ROUTE_FILTERS = 255` applied as `cv.Length(min=1, max=…)`, with the
narrowing hazard spelled out at both the constant and the schema key; tests pin
255 accepted, 256 rejected, and the pre-existing empty-list rejection.

### 3.6 Todo 6 — `gateway_core.h` had no host test target, which is its whole purpose

**Fixed 2026-07-25, and it found a real bug on its first run.**

`tests/host/` is a plain `make` target — `c++ -std=c++17` over the header, no
CMake and no framework (`harness.h` is ~40 lines), ASan + UBSan with
`-fno-sanitize-recover=undefined` so a finding cannot exit 0. `RulePatch` lives
in `can_gateway.h`, which cannot be included on the host, so the Makefile
extracts the class text verbatim and fails loudly if the extraction stops
matching — the tests exercise the real code, never a copy that could drift.

*The find:* `SnapshotRing::read_latest()` validated its seqlock with a bare
acquire load. An acquire orders only what *follows* it, so the non-atomic payload
copy could sink below the `seq_after` load and a torn record passed validation —
reproduced reliably on arm64, ~666 torn reads in 125k. Fixed with an explicit
`std::atomic_thread_fence(std::memory_order_acquire)` between copy and
validation; the concurrent case in `tests/host/test_snapshot.cpp` is the
regression test. This is exactly the class of defect the bench cannot see:
`last_frame` would have shown a plausible frame that never existed on the wire.

Not run under TSAN, deliberately — a seqlock is a data race by construction and
TSAN reports it as one. ASan + UBSan plus the torn-record assertion is the
substitute.

**The W5 premise re-audit still stands.** When SPI/MCP2515 ports add a
task-context release path to `SlotPool`, the "nothing preempts an ISR"
assumption under *every* structure in `gateway_core.h` — not just the pool — has
to be re-checked. Those cases should land **before** W5, not after; same for the
H12 SMP audit, since the classic ESP32 is dual-core.

### 3.7 Todo 7 — two unbounded-work paths in `loop()`

**7a fixed 2026-07-25 and confirmed on the bench 2026-07-26. 7b is a decision,
not a patch, and is open.**

*7a:* with `id_timings: true` and `id_timings_max: 128`, `log_statistics_()`
emitted one `ESP_LOGI` per tracked ID per port in a single `loop()` pass — up to
~260 lines, well over half a second of blocking UART against a ~16 ms budget.
Guaranteed on a bus with 100+ IDs, not incidental. Knock-on: the "took a long
time" warning, `CyclicSend` schedule resync, and observe-ring overflow.

Now `log_statistics_()` only *arms* the dump (cursor + captured table size) and
`log_id_timings_step_()` emits at most `ID_LOG_LINES_PER_PASS` lines per port
per pass. That constant is 1, sized against the UART rather than picked round:
ESPHome's ESP32 logger drains ~184 bytes per ~16 ms pass at 115200 baud and an
ID line is ~70 characters, so one line on each of two ports stays under the drain
rate and `uart_write_bytes` returns without waiting. Nothing is silently
dropped — the walk is append-only and resumes where it left off, IDs first seen
mid-dump print next interval, and a dump still running when the next interval
arrives warns with how many entries it got through.

*Bench verdict:* pre-fix, 3 bursts of 128 consecutive lines, tripping the
component watchdog (`took a long time … 80 ms, max is 50 ms`). Post-fix, the
**same 393 lines** in 133 bursts, longest 5, interleaved with ordinary log
traffic, watchdog never fired. Identical line count confirms the paced walk drops
nothing. Ring ALL GREEN at 19.6 laps/s, segments at 30.3 %.

*7b, open:* the observation drain is bounded in records, not in work.
`max_frames_per_loop` defaults to the full `observe_queue_depth` (32, up to 128).
Each record fans out through `dispatch_record` to every matching subscriber, and
each decode entity's `publish_state` reaches the API/MQTT/logger stack — so a
signal changing every frame with the default `throttle: 0` yields up to 128 × N
publishes in one pass. Shrinking the default is a behavior change for existing
configs, so it needs an owner: a smaller default, or a documented publish budget.

### 3.8 Todo 8 — safety-net gaps

**Four of five closed 2026-07-25.**

- `try_hw_filter_offload_` and the no-RX-taps branch are compiled by
  `tests/build/can_gateway/test-bridge.esp32-c6-idf.yaml` — a v0.5-shaped bridge
  with no diagnostic surface, the only config that leaves
  `CAN_GATEWAY_HAS_RX_TAPS` false. It also carries the RTR filter flags no other
  config emits. Its header says why it must stay that way, so nobody "improves"
  it by adding statistics.
- `test-monitor.esp32-idf.yaml` (classic ESP32, single controller) and the bridge
  yaml joined the CI compile matrix.
- `can_gateway.inject` now warns (V26): a `cv.All` shim in front of the shared
  send schema, deduped through `CORE.data` so one `esphome config|compile|run`
  emits one warning however many call sites exist. Five tests pin that it warns
  once, names `can_gateway.send`, never rejects, still yields byte-identical
  config, and still reaches codegen. CLAUDE.md's "deprecate with a warning for
  one release cycle" precedent is real code now.
- `KindIndex` ↔ `ALL_KINDS` drift is fully locked:
  `test_sensor_kind_order_matches_cpp_enum` parses the enum out of
  `can_gateway.h` and compares it to the Python tuple, naming the first drifting
  index on failure. Previously only the Python tuple was frozen, so a one-line
  insertion would have silently published every later counter into the wrong
  sensor — wrong diagnostics, no failure anywhere.

**Left open:** `open_drain_tx` and a templated `set_patch` `can_id` are compiled
by no build yaml. One added config would cover both.

## 4. Bench crib

Identify boards by MAC (`script/hil/ports.py`), never by port path — paths churn.
`script/hil/flash.sh [green|blue|orange]`, then
`.venv/bin/python script/hil/verify.py --seconds 45 --min-laps 75`.
Boards need **12 V on J8** — USB-only looks exactly like broken wiring.
Baseline to beat: 19.4 laps/s, zero errors on every counter.
Start every bench session with `script/hil/selftest.py`; full detail in
[`../tests/hil/HIL.md`](../tests/hil/HIL.md).

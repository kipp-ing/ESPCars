# sd_logger — SD-card bus datalogger (component spec, draft)

Drafted 2026-07-22. Net-new ESPHome component for ESPCars: log CAN (via
`can_gateway`) and LIN (via `linbus`) traffic to an SD card on the ESP32-C5 or ESP32-C6,
under load, without disturbing bus timing. This is a design spec, not code —
promote sections to `components/sd_logger/` as they are built. Written in the
repo's English/esphome-docs style so it stays upstream-friendly.

Unlike `can_gateway`/`linbus`/`isotp`, there is **no upstream fork to import
from**. The closest ESPHome prior art (`n-serrette/esphome_sd_card`,
`Mnark/sdmmc`) is **ESP32/ESP32-S3 only and SDMMC-based** — it does not run on
the C6. So this is built from scratch, SPI-mode, on our own architecture.

**Implementation status (2026-07-22):** M1 landed — `components/sd_logger/`
(SDSPI mount with the H2 settle delay, lock-guarded RAM ring, writer task at
prio 1, batched `fsync`/rotation, the `sd_logger.log` action, and the VCC ADC
monitor → emergency close of §7 Layer B). Schema tests (`tests/sd_logger/`,
V1-V6/V8) and a build yaml (`tests/components/sd_logger/`) are green; the standalone
image and the Orange integration image both compile on the C6.

**Update (2026-07-26): M0 is closed and M1 is proven on hardware.** The card is
wired to Mr. Orange on the `docs/bench-hmi-wiring.md` pins and the logger ran on
the bench: mount + on-device format, `mounted=1`, `records` climbing at the full
40/s the test interval generates, **`dropped=0`**, writing `/sdcard/L0000000.CSV`
while LIN carried ~10 % bus load and CAN1 12.4 %. Card init succeeded at the
first attempt at 10 MHz, so H1/H2/H3/H5 are all confirmed on silicon.

Two things came out of that run, both resolved since: `vcc_monitor` read the
ADC 26 % low without calibration (fixed with `adc_cali` curve fitting), and the
ring gate later ran green against the merged logger on the retired three-C6
ring. The `can_gateway` tap (S2) has since run under load with every drop
counter at 0 (the M6 runs).

Still open: the `linbus` tap S3 does not exist (LIN is fed by the generic
action); M3's hold-up energy does not exist on the adapter board
([#86](https://github.com/kipp-ing/ESPCars/issues/86)); and rig v2 has no SD-capable board yet, so the sd_logger bench
items wait for one ([#75](https://github.com/kipp-ing/ESPCars/issues/75), [#76](https://github.com/kipp-ing/ESPCars/issues/76)).

**Update (2026-07-27): the write format is designed — §6 below is v1.** What
shipped in M1 was improvised, not designed: one `snprintf` plus one `snprintf`
*per payload byte* into a `char line[80]`, and a bare numeric `source` column
whose meaning lives only in the YAML that produced the card. §6 replaces it with
a typed-line format that carries both buses, the action and **ESPHome's own log**
in one file, and §5 gains the writer rules (block buffer, no `snprintf`, stateless
time reconstruction) that make it cheaper than what it replaces. The break is
clean rather than migrated: `script/hil/verify.py` does not parse the files, no
reader existed anywhere in the repo, and the format was never promised to anyone.

**Update (2026-07-28): format v1 is built — M5 steps 1-6 (§12).**
`log_format.h` plus `tests/host/test_log_format.cpp`, the writer rewrite (fd,
block buffer, meta lines, `#drop`, `#close` on every exit path), the text ring
and the ESPHome log capture (S4), the schema keys with V13-V18, and
`script/sdlog.py` as the reader. `pytest` (354 cases), `make -C tests/host` (179)
and both C6 build targets are green.

**M5.7 is done, same day — and v1 beat its own spec (table in F1g).** On Mr.
Orange the writer saturates at **~9 300 rec/s / 373 KB/s** and runs entirely clean
to **~8 460 rec/s / 338 KB/s at 64.6 % CPU**, against the M1 format's
5300-5700 rec/s / 190-211 KB/s at ~85 %. The line measures 41.0 B, inside the ~42 B
estimate — so removing ~9 `snprintf` parses per record buys **1.5× the record
ceiling and 1.75× the throughput at 20 points less CPU**, and pays for the wider
line several times over. Production load now has 2.3× headroom, against 1.5×.

Still open: M5.8 (the `HIL.md` readout criterion), the §10.6 ring gate against v1,
and **one card read back on a host** — nothing on the board can read its own file,
so the bytes v1 actually writes are verified today only by the host cases and the
reader suite, never end to end.

Writing the D8 host cases immediately found a real defect in the spec's own
timestamp formula — see the correction in D8 below. That is the case for keeping
the formatter host-testable in one line: on the bench it would have been a green
run and a card full of confident nonsense.

---

## 1. Goal & scope

- **G1** Persist CAN frames and LIN frames to an SD card at up to **60 %
  CAN-gateway bus load plus LIN**, on the single-core ESP32-C6, with **zero
  effect on CAN forwarding timing and LIN schedule timing**.
- **G2** Observe-first: the logger **never transmits** on any bus (aligns with
  the CLAUDE.md TX-safety rule). It is a pure sink.
- **G3** Survive power loss without corrupting the card beyond *at most the
  last un-synced batch*, and attempt a clean file close when the supply sags
  ("close-file emergency", §7).
- **G4** External-component-safe: no edits to esphome core; all `USE_*`/sizing
  defines emitted from Python via `cg.add_define(...)`; IDF components pulled
  with `include_builtin_idf_component(...)`.

Out of scope for the MVP: decoding/DBC-aware logging (log raw frames; decode is
a later layer), an on-device web UI.

---

## 2. Why this is feasible on a single-core C6 (the architecture fit)

The load study (see the investigation that spawned this spec) established the
one fact everything else depends on: **neither bus's wire timing lives in the
ESPHome main loop.**

- **CAN forwarding** runs in the TWAI RX ISR (`can_gateway` re-transmits in
  interrupt context; `can_gateway/__init__.py` sets `TWAI_ISR_CACHE_SAFE`,
  `TWAI_IO_FUNC_IN_IRAM`, and forces FreeRTOS into IRAM for exactly this).
- **LIN** runs in its own FreeRTOS task `lin_uart_evt` at priority 18
  (`LINCommunication.cpp` `uart_event_task_trampoline`), which carries RX
  decode, the master header cadence, and response TX. Schedule jitter bounded
  to ~2 ms.

Consequence: **SD write-latency spikes (the classic real-time-logger killer)
hit only the main loop / a writer task, never the buses.** Two corollaries:

- **C2a** SD over the *external* SPI does **not** disable the flash cache, so it
  does **not** threaten the gateway's IRAM/cache-safe discipline.
  → **Design rule: log to SD (external SPI), never to internal flash
  (LittleFS/NVS).** Internal-flash logging *would* create cache-off windows and
  directly endanger the gateway ISR path. SD is the correct medium *because* of
  this, not merely for capacity.
- **C2b** The design must **capture off the hot paths into a RAM ring** and let
  a **dedicated writer task** drain it. Never write to the card from a
  component `loop()` or a YAML lambda — that would convert SD latency into
  main-loop jitter and make Issue #2 (cyclic ~16 ms floor) worse and delay
  decode-sensor updates.

---

## 3. Hardware constraints (C6-specific, confirmed by research)

- **H1 — No SDMMC host on the C6.** SD must run in **SPI mode (SDSPI, 1-bit)**
  on the one general-purpose SPI (SPI2_HOST / GPSPI2). Clock is capped at
  `SDMMC_FREQ_DEFAULT` (**≤ 20 MHz**) over SPI. That is ~2.5 MB/s theoretical,
  ~1–2 MB/s realistic — versus a logging need of ~130–150 KB/s (§5 D3), so the
  **card** is not the limit.

  > **Corrected 2026-07-27.** This bullet used to say average throughput was a
  > non-issue and latency spikes were the whole problem. The bench says
  > otherwise: the writer tops out at **~5300–5700 rec/s ≈ 190–211 KB/s at
  > CPU ~85 %** — an order of magnitude below the card, because the cost is
  > *per-record CPU in the writer*, not card bandwidth. Sustained rate is a real
  > constraint; it is just not the card's. See §6 F1g.
- **H2 — Init ordering / C6 boot quirk.** `spi_bus_initialize()` must run
  **before** the mount. On the C6 a **few-ms delay between bus init and
  `esp_vfs_fat_sdspi_mount()`** is needed for reliable init on *every* boot
  (documented community gotcha). Bake a short settle delay into `setup()`.
- **H3 — Pins.** SDSPI needs 4 GPIO (MOSI/MISO/SCK/CS) + 3V3 + GND. On the
  busiest reference config (Mr. Orange = CAN gateway + LIN listener) the taken
  pins are GPIO2/3 + GPIO10/11 (CAN), GPIO18/19/7 (LIN), GPIO8 (LED), plus
  GPIO12/13 (USB-JTAG). Four free GPIO for SDSPI must therefore come from the
  **PCB** — this is a precondition, not a given (see M0 in §12).
- **H4 — ADC for VCC sensing** (§7): the C6 has ADC1 on **GPIO0–GPIO6** and the C5 on
  **GPIO1–GPIO6**. Setup resolves the GPIO to an ADC channel through ESP-IDF. The VCC-divider
  tap must land on a free ADC1 pin.
- **H5 — Card power (recommended, NOT built, and no longer needed).** A high-side load switch on
  card VCC (+1 GPIO) would let firmware hard-cut and re-init a wedged card, and
  de-power the card cleanly on the emergency path (§7). On the reference board
  the GPIO exists and the switch does not: SD_PWR reaches header J5.6 through
  R32 and terminates there. Every config that declared `card_power_pin: GPIO17`
  was therefore driving a header pin, and the `power_cycle` branch of Layer C
  has never removed this card's power. Corrected 2026-07-29; the configs no
  longer declare the pin. Note also that a switch alone would not be enough:
  `gpio_reset_pin()` leaves the bus pins pulled up and the board adds 2.2k/4.7k
  externals, so a card whose VCC is cut still back-powers through its I/O clamp
  diodes unless all four lines are driven low for the whole off window. Moot as
  of 2026-08-28: the wedge H5 was wanted for is handled in software — §7 Layer D.
- **H6 — Hold-up energy (required for §7 to mean anything).** A bulk cap /
  supercap on 3V3 behind a series diode, sized to finish one in-flight SD write
  + one `f_sync` + `f_close` after the supply starts sagging. Firmware cannot
  manufacture time; without hold-up, "emergency close" is best-effort at best.

**The chip can do all of this; whether the `PCB-ESP32C6-Adapter-CAN-Modbus-LIN`
board (git.kipp.ing) exposes 4 free GPIO + an ADC pin + hold-up + optional card
power, and whether the Modbus/RS-485 branch already claims wanted pins, is the
gating open question.**

---

## 4. Component shape & integration seams ("subkomponente")

New top-level component **`components/sd_logger/`**. Mirrors the siblings:
`DEPENDENCIES = ["esp32"]`, `only_on_variant` for ESP32-C5 and ESP32-C6,
`require_framework_version(esp_idf >= 5.5)`. It is a *sink* other components
feed. Five input **sources**, smallest-coupling first (S1/S2 ship; S3–S5 are
designed here so the format does not have to change when they land):

- **S1 — generic action `sd_logger.log`** (templated `data`, optional `tag`):
  any automation can push a record. Ships in the MVP; also the seam LIN uses at
  first (call it from an existing `linbus` `on_frame:` lambda).
- **S2 — `can_gateway` tap — shipped, and it landed *below* what this section
  originally proposed.** The draft called for a sink callback on the observe
  drain (loop context). What was built is a per-port **`ObserveRing<…,
  TapRecord>` filled in the RX ISR** (`log_tap: true`; `run_rx_taps_()`), which
  the writer task drains as the ring's single consumer. Two consequences the
  format depends on: `t_us` is stamped **at capture in the ISR**, so SD write
  latency cannot shift the time base (D8), and forwarded, filtered and shed
  frames are all captured — the `s` flag of F1b is what makes a shed frame
  visible.
- **S3 — native `linbus` source** (later): a registered sink equivalent to S2
  so LIN frames skip the lambda round-trip. The hook point is
  `LinProtocolHandler::on_data`, right after the frame is accepted: that is the
  only place where the PID *with* parity, the resolved checksum mode and the
  fallback flag are still live — none of them survive into `LinDiscoveredId`,
  and the `on_frame` trigger the logger uses today fires from the **main loop**,
  where frames arriving faster than a loop pass are coalesced away
  (`note_frames_coalesced()`). A LIN log fed through the trigger is therefore
  lossy by construction; S3 is what makes it complete.
- **S4 — ESPHome's own log** (format v1, §6 F1c). The component registers a
  logger callback and writes every captured message as an `X` line in the same
  file. Mechanics in §4a — every one of them is a *silent* failure if missed.
- **S5 — `isotp` messages** (later, `I` lines): `isotp` already exposes
  `add_on_message_callback` / `add_on_error_callback` with a non-owning
  `MessageView` valid only for the callback. Reassembled messages run to
  `max_message_size` (256 B default), so they do not fit the 20-byte record and
  need the variable-length path (D9) — and the `IsoTpError` codes are the
  failures a raw frame log cannot show. Reserved in the grammar so adding it
  later does not change the format.

Keep S2/S3 hooks minimal and generic (a `FrameSink` interface with a
`push(record)` that is **ISR-safe and non-blocking**) so they stay
upstream-mergeable and never stall the producer.

### 4a — S4: capturing ESPHome's log (verified against pinned esphome 2026.7.0)

Recorded here because each of these fails *quietly*:

- The API is **`Logger::add_log_callback(void *instance, void (*)(void *,
  uint8_t level, const char *tag, const char *message, size_t len))`**.
  `add_on_log_callback` and the `LogListener` interface are **gone** in this
  version; copy `components/syslog/`, the closest analogue in tree.
- It compiles to a **no-op** unless the Python side calls
  `request_log_listener()` in `to_code` — that is what emits `USE_LOG_LISTENERS`
  and `ESPHOME_LOG_MAX_LISTENERS`. Miss it and capture silently does nothing;
  under-count it and `StaticVector::push_back` silently drops the callback.
- `message` is the **fully formatted line**: ANSI colour, then `[I][tag:123]: `,
  plus an extra bracketed thread name (with its own escapes) for logs emitted off
  the main task. It is null-terminated and points into the logger's shared
  `tx_buffer_`, reused by the next line — **copy synchronously, never store the
  pointer**. Strip escapes generically, then drop the header at the **first**
  `]: ` (the first occurrence is always the end of the prefix); `level` and `tag`
  arrive as separate arguments anyway.
- Callbacks **only ever fire on the main loop task**. Messages from other tasks
  route through `TaskLogBuffer` and are replayed in `Logger::loop()` — but with
  `task_log_buffer_size: 0` they bypass listeners entirely, which would silently
  lose exactly the sd_logger writer and VCC-monitor tasks' own messages (V17).
- Recursion is guarded **by dropping**: an `ESP_LOGW` from inside the callback
  vanishes. The capture path must never log — failures get a counter.
- ESP-IDF's own output arrives too, under tag `esp-idf`.
- The level filter is `level <= configured` (numerically lower = more severe),
  and it can only ever see what `logger.level` already let through (V16).

Draft YAML (the shipped keys, not the M0-era sketch — there is no `spi:`
sub-block and no `rotate:` block; new in v1 are `label:`, `sources:` and
`esphome_logs:`):

```yaml
sd_logger:
  id: logger
  clk_pin: GPIO21
  mosi_pin: GPIO22
  miso_pin: GPIO20
  cs_pin: GPIO15
  clock: 10MHz              # capped at SDMMC_FREQ_DEFAULT over SPI (H1)
  card_power_pin: GPIO17    # optional high-side switch (H5)
  buffer_depth: 4096        # records in the RAM ring (§5 D3)
  sync_interval: 2s         # bounded fsync cadence => max loss window (§5,§7)
  max_file_size: 32MB       # rotation threshold (§6 F2)
  vcc_monitor:              # the close-file emergency (§7)
    adc_pin: 6              # ADC1 channel on the 12 V-rail divider (H4)
    threshold: 10.5V        # trip above regulator dropout, not at brownout
    divider: 10.8673
  can_ports:                # S2 — one entry per tapped can_gateway port
    - port: seg1            # label defaults to C1, C2, ... by position
    - port: seg2
    - port: seg3
      label: diag           # <= 8 chars; every character costs bytes/s (F1g)
  sources:                  # tags fed by the action today, by S3 later
    - tag: 5
      kind: lin             # can | lin | user -> the L/C/U type letter
      label: lin
  esphome_logs:             # S4 — ESPHome's own log as `X` lines
    level: INFO
    buffer_depth: 32
```

Marking, end to end: the producer stamps a 1-byte tag, the writer resolves it
through this table to a **type letter + label**, and each file re-emits the whole
table as `#src` lines (§6 F1d). A card found on a bench therefore explains itself
without the YAML that produced it — which the bare numeric column it replaces
could not. `sd_logger.log`'s `source:` accepts a declared label or the existing
integer; tag derivation (positional `index + 1`, 0 reserved for the action) does
not change.

---

## 5. Data path & buffering (the core design)

```
 producers (ISR / LIN task / lambda)     writer task (prio 1, no-affinity)
 ────────────────────────────────────    ──────────────────────────────────
 push fixed record ──▶ [ RAM ring ] ──▶  drain ▶ 512B-aligned batch ▶ FAT
                          (SPSC/MPSC,     f_sync every sync_interval
                           lock-free)     (never IMMEDIATE_FSYNC — see P3)
```

- **D1 — Record (packed, 20 B, as built):** `t_us` (uint32, `esp_timer`), `id`
  (uint32, CAN or LIN id), `source` (uint8 tag), `flags` (uint8, `REC_FLAG_*`),
  `len` (0–8), `data[8]` — `log_record.h`. **Format v1 does not change it.** The
  tag stays a single byte on the producer side, where every byte is ISR budget;
  the *writer* resolves it to a kind letter and a label through the table built
  at codegen (§4), because that resolve is pure formatting and belongs on the
  consumer side. An unmapped tag degrades to kind `U` and its decimal value, so
  a lambda calling `log_frame(1, …)` directly keeps working.
- **D2 — Ring:** static, in internal RAM, power-of-two, single-producer-safe per
  source (use an MPSC ring or per-source SPSC rings merged by the writer).
  Spec it **ISR-safe** (no malloc, no task-held lock on the producer side) even
  though the MVP CAN tap runs in loop/drain context — this future-proofs an
  ISR-side tap.
- **D3 — Sizing:** worst burst = one SD latency spike. **Measured**, not
  estimated (M2 stress run §9.6 (2026-07-26, git history)/§9.7): production load on a
  forwarding gateway at 90 % of 500 kbit/s is **~3600 rec/s** (not the 7200 an
  earlier draft assumed — a TWAI node does not receive its own transmissions),
  and the writer sustains **~5300–5700 rec/s** before the ring sheds. A 500 ms
  stall at 3600 rec/s is ~1800 records ≈ 36 KB at 20 B. `buffer_depth: 4096`
  (~80 KB) is therefore ~1.1 s of absorption at production load, ~570 ms at the
  forwarding-off worst case. Default 2048 is the standalone figure; a tapped
  gateway config should raise it.
- **D4 — Overflow policy:** **drop-newest, never block the producer** (blocking
  would stall the ISR or the LIN task — the whole thing we are protecting).
  Increment a `dropped_records` counter exposed as a sensor, **and write the
  `#drop` marker of F1d into the file itself** so the gap is visible to whoever
  reads the card. The marker half was specified in M1 and never built: today a
  dropped burst is indistinguishable from a quiet bus once the console scrollback
  is gone. Emit it on counter *change*, so a healthy run costs nothing.
- **D5 — Writer task:** `sdlog_wr` runs at ESPHome's `loopTask` priority (1).
  Equal priority lets loop-side CAN observation run while SDSPI busy-polls.
  The tap drain (7) can preempt the writer, and collection httpd (1) cannot
  preempt logging by priority. The writer polls every 20 ms and can be notified.
- **D6 — Batching, and the formatter (v1 makes this concrete):** the writer owns
  a 4 KiB batch plus one line of headroom and **formats records directly into it at the write cursor** —
  no intermediate line buffer, no per-line `memcpy`, no stdio lock, and no
  `char line[80]` cap. It flushes `floor(pos / 512) * 512` bytes and `memmove`s
  the sub-sector remainder to the front, so **every write is a whole number of
  sectors** during steady logging and FATFS never does a read-modify-write on a partial one; the
  `#pad` header line (F1d) puts the stream on a sector boundary at file open so
  the invariant holds from the first write. Drop stdio for
  `open()/write()/fsync()/close()` — `FILE*`/`setvbuf` buy nothing once the
  writer owns its buffer. See SDL-W-2 for the batch and age thresholds.

  > **No `snprintf` in the writer.** Today it costs ~9 format-string parses per
  > record (one for the header fields, one *per payload byte*), which at the
  > measured ceiling is where the 85 % CPU goes. Replace with table-driven
  > emitters — u64 decimal, u32 hex without leading zeros, byte → two hex chars.
  > This is the single biggest lever on the record ceiling, and the reason v1 can
  > afford a wider line than what it replaces (F1g).

  **Pre-allocating the file contiguously** (`f_expand`) would remove mid-stream
  FAT cluster allocation, a known spike source — but it is a FatFs API not
  exposed through the VFS layer the component writes through, so the mitigation
  in place is requesting `allocation_unit_size = 16 KB` at mount, which takes
  effect only when sd_logger formats the card (a card formatted elsewhere keeps
  its own cluster size). The soak run found
  rotation and allocation are *not* stall sources at production load, so this
  stays a documented non-fix rather than a reason to bypass the VFS.
- **D7 — fsync cadence:** **do not** enable `CONFIG_FATFS_IMMEDIATE_FSYNC` — it
  guarantees consistency but forces a disk op per write and destroys throughput.
  Instead call `f_sync()` on a **bounded cadence** (`sync_interval`, and/or
  every N KB). This makes the **maximum data loss on a hard cut = one batch**,
  which is the knob §7 tunes.
- **D8 — Timestamps: 32-bit on the producer, 64-bit in the file, bounded in
  queues.** Records carry a uint32 `t_us` — the CAN tap stamps it in the RX ISR
  (`can_gateway.h`, `run_rx_taps_()`), where 4 bytes matter and a 64-bit read
  does not belong. It wraps every ~71 min, so lines would march backwards in any
  log that runs longer than that. The writer samples `esp_timer_get_time()`
  at each FIFO pop and reconstructs the full value from a **signed** difference:

  ```c
  int32_t age = (int32_t) ((uint32_t) now64 - t32);   // + = older than the sample
  int64_t full = (int64_t) now64 - age;               // clamped at 0
  ```

  **Corrected 2026-07-28 — the version this replaces was wrong, and wrong in the
  common case.** It read `hi = now64 >> 32; if ((uint32_t) now64 < t32) hi--;`,
  which assumes every record predates the clock sample. They do not: the writer
  samples `now64` once and *then* drains, while the RX ISR keeps stamping records
  into the tap rings for the whole pass — so a record a few µs newer than the
  sample is the normal case at load, not an edge. With `hi == 0`, which is the
  first ~71 min after boot and therefore every bench run, the decrement
  underflowed to `0xFFFFFFFF` and stamped the line ~584 000 years out. The signed
  form reads that as the small negative age it is. Found by the property case in
  `tests/host/test_log_format.cpp`, which is the whole argument for keeping the
  formatter host-testable: on the bench it would have been a green run and a card
  full of confident nonsense.

  Exact for any record within **±~36 min** of the sample, in either direction
  (2^31 µs, the range a signed 32-bit delta spans). The writer uses a fresh sample
  at each FIFO pop so a stalled card call cannot age the pass sample out of range.
  Recovery and debug freeze can retain queued records for much longer than that.
  A nonempty queue expires only after its consumer makes **no successful pop for
  ten minutes**. Every successful pop refreshes its progress timestamp, as does
  push-into-empty or an observed-empty queue. The tap consumer maintains separate
  RX/TX timestamps and checks for inactivity while unmounted or backpressured;
  no ISR push or record layout changes are needed. A continuously nonempty queue
  with steady consumer progress never expires. A stalled queue's discarded entries
  remain counted in `card_dropped` and the existing `#drop,…,card` marker, with a
  warning log. This detects consumer inactivity, not individual record residence
  time; the signed reconstruction still requires capture time within ±~36 minutes
  of its pop-time sample.
  **Deliberately not a wrap counter**: a counter desyncs across a quiet
  period and is fooled by the few-ms out-of-order arrivals between two rings
  (F1f), while this is a pure function of two numbers and host-testable across
  the boundary in three lines.
- **D9 — Text ring (source S4).** ESPHome log lines are variable-length and
  cannot share the fixed 20-byte record ring, so S4 gets a second ring of fixed
  slots — `{uint32_t t_us; uint8_t level; uint8_t tag_len; uint8_t len; char
  buf[…]}` at `SD_LOGGER_TEXT_SLOT` 192 B, depth 32 (~6 KB) — drained by the same
  writer in the same pass. Same overflow policy as D4: drop-newest into a
  `text_dropped_` counter that surfaces as `#drop,…,text`. Longer messages are
  truncated with the `~` marker of F1e rather than split, so one log line stays
  one file line.

---

## 6. File format & rotation

**Format v2, designed 2026-07-29** — v1 (2026-07-27) with a delta-coded stamp
column (F1h) and nothing else moved. A v1 reader handed a v2 file calls every
record line malformed, so `script/sdlog.py` now **refuses a write format it does
not know** instead of only printing the number; that gap, not the byte saving, is
what made the version field worth having.

**Format v1, designed 2026-07-27.** What M1 shipped was improvised: a bare
`t_us,source,id_hex,flags,dlc,data_hex` line whose `source` column is a number
meaningful only next to the YAML that produced the card, emitted through one
`snprintf` plus one `snprintf` *per payload byte* into a `char line[80]`. v1
replaces it. There is nothing to migrate — `script/hil/verify.py` does not parse
these files and no reader exists in the repo — so this is a clean break. M1-era
files carry no version of their own, just a `# t_us,source,…` legend line, which
is why the `.CSV` → `.LOG` rename in F2 is worth its small cost: it tells the two
eras apart on a card that holds both, without sniffing.

- **F1 — Container: one file, typed lines.** Both buses, the generic action and
  **ESPHome's own log** go into the same file. Every line is comma-separated,
  newline-terminated, unquoted, and starts with a **type letter** that dispatches
  the rest of the line; only the last field may contain a comma. One open file
  means one fsync cadence, one rotation and one power-loss story, and it puts a
  firmware message inline with the traffic it explains — which is the whole point
  during a bus-off window or an emergency close, where a separate log file would
  have to be re-merged by hand.

  ```
  #sdlog,2,7,@64960,2026.7.0
  #src,C,C1,1,can_gateway:gw port0,500000
  #src,C,C2,2,can_gateway:gw port1,500000
  #src,L,lin,5,linbus:lin,19200
  #types,C=can,L=lin,U=user,X=esphome-log,#=meta
  #flags,x=extended,r=rtr,t=tx,s=shed,~=truncated,none=absent
  #layout,rec=<K><tag><flags>:t:id:data,log=X<level>:t:tag:msg,t=@abs|step us HEX,tag/id/data HEX,dlc=len(data)/2
  #pad,<spaces to the next 512-byte boundary>
  C1x,@64AB9,1A2,0011223344556677
  C2xs,2B,1A2,0011223344556677
  XI,72,sd_logger,records=4120 dropped=0 bytes=198112
  L5,6C,3C,55AA0000000000FF
  #drop,@65132,ring,17,17
  #close,@F3ED0,emergency
  ```

- **F1a — Record lines** — one layout for every bus, so one parser covers all of
  them. **Four fields, three commas**, because a separator only earns its place
  between fields whose width is not self-evident:

  ```
  <K><tag><flags>,<t>,<id>,<data>
  ```

  | field | radix | meaning |
  |---|---|---|
  | `K` | — | `C` CAN, `L` LIN, `U` user/unmapped (`I` reserved for isotp, §4 S5). The only thing a reader needs to dispatch the line. |
  | `tag` | **hex** | the producer's 1-byte source tag. `#src` maps it to a label and a kind, so the *name* is stated once per file instead of on every line. |
  | `flags` | — | concatenated letters, **nothing at all** when none |
  | `t` | **hex** | the stamp column (F1h): `@<µs>` absolute, or a bare step |
  | `id` | **hex** | uppercase, no leading zeros (`1A2`, `18DAF110`) |
  | `data` | **hex** | 2 uppercase chars per byte, opaque; empty for a zero-length frame |

  > **Every number on a record or text line is uppercase hex**, no `0x`, no
  > padding. Not a style rule: a decimal field is a divide-and-modulo *per digit*
  > on a path that runs ~3600 times a second, and one mixed-radix column is a trap
  > for whoever reads the card later. One rule for the whole line is the only
  > version that stays true. `#` meta lines are the exception and F1d states it.

  > **The leading token is self-delimiting**, which is what lets it fuse three of
  > v1's columns. The tag is uppercase hex, the flag letters are lowercase or `~`,
  > and **the two alphabets do not overlap** — so a reader takes hex characters
  > until one is not, and the rest is flags. `C1Ax` is tag `0x1A` with the extended
  > flag, never tag `0x1` with flags `Ax`. Keep it that way: a flag letter that is
  > also a hex digit would silently re-partition every token in the file.

  > **The payload is opaque bytes and is never decoded into a number.** No
  > widening, no byte-swap, no endianness — `hex_bytes()` walks bytes through a
  > nibble table, and that is the whole of it. Base64 would fit 8 bytes in 12
  > characters instead of 16, and is **rejected**: it is slower (bit-shuffling
  > across byte boundaries against a per-nibble lookup), it complicates every
  > reader, and a payload you can read by eye is worth 4 bytes on a bench log.

  > **`dlc` is gone**: it was always `len(data)/2`, and that holds for an RTR
  > frame too. A remote frame has no payload, but its requested length survives:
  > the tap keeps the frame's DLC and leaves the bytes zero
  > (`can_gateway/can_gateway.h:459`, `TapRecord::data` zero-initialised), and the
  > writer emits `len` bytes (`sd_logger/tap_translate.h:58`,
  > `sd_logger/log_format.h:552`). So an RTR line is the `r` flag plus *n* `00`
  > bytes, and *n* is the requested length. A reader must not treat those bytes as
  > data. An RTR frame this device injects has DLC 0 and logs no bytes
  > (`can_gateway/can_gateway.cpp:325`). Corrected in
  > [#226](https://github.com/kipp-ing/ESPCars/issues/226); before #171 the bytes
  > were stale receive-buffer contents instead of zeros.

- **F1b — Flag letters**, from the `REC_FLAG_*` bits already in `log_record.h`
  (the 20-byte RAM record does not change): `x` extended (bit0), `r` rtr (bit1),
  `t` tx (bit2), `s` shed (bit3), `~` truncated (bit7). Bits 4–6 stay reserved
  for LIN error marking when S3 lands. `s` is the flag this file exists for — a
  frame that was on the wire and was *not* forwarded, the Issue #1 signature.

  **No flags emits nothing** — v1's `-` placeholder went with the column it
  padded. The letters are the tail of the leading token (F1a), not a field, so an
  unflagged frame costs zero bytes here instead of a `-` and a comma; most frames
  on this bench are unflagged, so it is the saving that lands on the most lines.
  **Every letter is lowercase or `~`, and never a hex digit** — that disjointness
  is what makes the token self-delimiting, so it is a constraint on any future
  flag letter and not a coincidence.
  Letters rather than a number because the column is read far more often than it
  is parsed, and because the encoding trap in `tap_translate.h` (`TAP_FLAG_SHED`
  is 0x04, `REC_FLAG_TX` is 0x04, same bit opposite meanings) is invisible in a
  decimal column and obvious in a letter one.

- **F1c — Text lines: ESPHome's own log** (source S4, §4).

  ```
  X<L>,<t>,<tag>,<message>
  ```

  `L` is the ESPHome level letter (`E W I C D V`; VERY_VERBOSE collapses to `V`),
  and it rides in the leading token for the same reason the record's flags do: one
  fixed byte, so the comma after it was paying for nothing. `message` is the last
  field, so its commas need no escaping. The stamp column is the same one record
  lines carry and shares **one chain** with them (F1h).

- **F1d — Meta lines** all start `#`, so any reader that already skips comments
  keeps working:

  | line | when |
  |---|---|
  | `#sdlog,<fmtver>,<seq>,<t_us>,<esphome_ver>` | file open |
  | `#src,<K>,<label>,<tag>,<origin>,<detail>` | file open, one per declared source |
  | `#ident,id=…,mac=…,date=…,clock=…,build=…,elf=…,cfg=…[,project=…][,card=…]` | file open, **always**, directly after `#sdlog`; which device, which build, when — see F1j |
  | `#origin,<string>` | file open, once when `origin:` is configured; board/bench identity |
  | `#utc,<boot_us_anchor_hex>,<utc_us_hex>` | file open after a time sync, and immediately on each later sync; boot-to-UTC correspondence |
  | `#clock,@<t>,<utc_us_hex>,<basis>,<src>[,<detail>]` | file open, every 32 KiB / 10 s, after each sync, before `#close`; the wall clock and what it is worth — see [`sd_logger-clock-spec.md`](sd_logger-clock-spec.md) |
  | `#types,…` / `#flags,…` / `#layout,…` | file open — the legend, so a card found on a bench is self-describing |
  | `#pad,<spaces>` | file open — pads the header block to a 512-byte boundary (D6) |
  | `#drop,<t_us>,<what>,<delta>,<total>` | only when a drop counter moves; `what` ∈ `ring` \| `tap:<label>` \| `text` \| `card` \| `write` \| `ring_shutdown` \| `text_shutdown` \| `tap_shutdown:<label>` |
  | `#rotate,<t_us>,<next-file>` | immediately before rotation |
  | `#close,<t_us>,<clean\|rotate\|emergency\|recovered>` | last line of a file; `recovered` is written by the next boot for a torn file (F2c), never by the writer |

  Every `t_us` above is an **anchor-marked absolute** `@<hex>`, and outside the
  delta chain of F1h. Outside, because that is what lets a reader skip the markers
  it does not care about: a meta line that advanced the chain would make anyone
  ignoring `#drop` decode every record after one of them wrongly. Anchor-marked,
  because `@` then means one thing everywhere in the file — an absolute hex µs —
  rather than being a record-line convention a reader has to remember not to apply
  here.

  `#utc` is also outside that chain, but its two fields are bare uppercase hex
  values rather than stamp encodings: `boot_us_anchor_hex` is the same
  reconstructed 64-bit boot-µs domain as `reconstruct_us()`, and `utc_us_hex` is
  UTC microseconds. It states `record_utc = utc_us_anchor + (record_boot_us -
  boot_us_anchor)`. Its absence is normal before a time sync or when no
  `time_id:` is configured. `#origin` is emitted only when configured; both lines
  pay once per file instead of adding work or bytes to a record.

  **Radix on meta lines**: times are hex (they carry `@`), and `#src`'s `tag` is
  hex **because it is the same number the record token carries** — a decimal `10`
  here against a token of `CA` there is the kind of mismatch nobody notices until
  they are chasing a source that seems to have no records. Everything else on a
  meta line is **decimal**: `fmtver`, `seq`, the drop counters, `#gap`'s chunk and
  byte totals. Each of those names something outside the file — `seq` names a
  zero-padded decimal filename, the counters match the firmware's own stats line —
  and they are written a handful of times per file, so no CPU argument applies.

  `#layout` is new in v2 and states the column list and these rules in-band. It
  costs nothing: the header block is padded to a 512-byte boundary either way, so
  the line comes out of `#pad`'s budget. That is the trade the format makes
  everywhere — spend bytes on self-description in the header, where they are paid
  once, never in the record lines, where they are paid ~3600 times a second.

  `#drop` is D4's overflow marker, which was specified and never built — today a
  gap in the file is indistinguishable from a quiet bus. The three drop counters
  stay **separate** (logger ring / gateway tap ring / text ring) for the same
  reason `sd_logger.cpp`'s stats line refuses to sum them: they name different
  bottlenecks with different fixes.

  **A missing `#close` is the power-cut signature.** It costs one line and turns
  the manual bench criterion in `tests/hil/HIL.md` ("parses as valid CSV up to
  the last line") into something a script can decide.

- **F1e — Escaping, and the one invariant.** Applied to `tag`, `message` and
  string payloads: `\`→`\\`, LF→`\n`, CR→`\r`, TAB→`\t`, other bytes < 0x20 or
  0x7F→`\xNN`; bytes ≥ 0x80 pass through so UTF-8 survives. A comma in a `tag`
  becomes `_` (tags are identifiers); commas in `message` pass through. Lines are
  capped at `SD_LOG_MAX_LINE` (512 B) with a trailing `~` on truncation.

  > **The formatter never emits a bare newline except the line terminator.**
  > That single invariant is what makes a torn file recoverable: after a power
  > cut the reader discards one partial trailing line and everything before it is
  > sound. It is also the concrete reason v1 stays text — a binary container
  > needs a resync scanner to make the same promise. Host-test it against
  > adversarial payloads, because nothing on the bench will ever catch it.

- **F1f — Ordering: the file is not strictly time-sorted.** The writer drains the
  logger ring, then each gateway tap ring, then the text ring, once per pass, so
  skew is bounded by one writer pass. Every line
  carries `t_us`, so a bounded-window sort recovers exact order. Documented
  rather than fixed: a merge across ring heads would couple the writer to every
  producer for no operational gain.

- **F1g — Byte budget, and why v1 is still text.** The measured ceiling
  (M2 stress run §9.6 (2026-07-26, git history)) is **≈5300–5700 rec/s ≈ 190–211 KB/s with
  `dropped == 0`, at ~36 B/line and CPU ~85 %** — so the binding constraint is
  **CPU, not card bandwidth** (the card does 1–2 MB/s). Production load is
  ~3600 rec/s (that handover's §9.7: a forwarding TWAI node does not receive its
  own transmissions, so the tap sees 3600, not the 7200 its earlier §5 assumed),
  i.e. ~130 KB/s at the old line width — about 30 % headroom.

  v1 spends ~6 B/line more than that: `C,` (+2), the 64-bit timestamp (+1–2 vs a
  wrapping uint32), and a 4-char label instead of a 1-char tag (+3). ~42 B/line
  ⇒ ~151 KB/s at 3600 rec/s. **That headroom is only affordable because D6
  removes every `snprintf` from the writer** — at ~9 format-string parses per
  record, that is where the 85 % CPU goes, and it is the same lever that sets the
  ceiling.

  **Measured on the retired SD rig, 2026-07-28 (rate rig in git history, `sources:`
  declared so the line carries a real 4-character label):**

  | records/pass | rec/s | KB/s | B/line | dropped/s | CPU |
  |---|---|---|---|---|---|
  | 4 | 3 430–3 474 | 135–138 | 41.0 | 0 | 33.5 % |
  | 8 | 6 215–6 234 | 244–249 | 41.0 | 0 | 53 % |
  | 12 | **8 424–8 464** | **337–338** | 41.0 | **0** | 64.6 % |
  | 16 | 9 283–9 388 | 372–376 | 41.0 | ~1 500 | 70–76 % |

  **Ceiling: the writer saturates at ~9 300 rec/s ≈ 373 KB/s.** Past that the ring
  sheds a steady ~1 500 rec/s no matter how hard the producer pushes. The last
  rate that runs entirely clean is **~8 460 rec/s / 338 KB/s at 64.6 % CPU**.

  **Both predictions in this section were wrong in the same direction — v1 is
  better than it promised.** The line does measure ~41 B (inside the ~42 B
  estimate), but where this section expected that width to *cost* something, it
  buys a **1.5× higher record ceiling and 1.75× the byte throughput, at 20 points
  less CPU** than the M1 format's 5300–5700 rec/s / 190–211 KB/s at ~85 %. Removing
  ~9 format-string parses per record is worth far more than 5 extra bytes of line.
  Production load (~3 600 rec/s) now runs at a third of the CPU with **2.3× headroom
  to the clean ceiling**, against 1.5× before.

  (An earlier reading of the first two points extrapolated a ~12 600 rec/s knee.
  That was ~35 % optimistic — CPU is not linear in record rate once the SD path
  and the main loop start competing. The table above is measured; the
  extrapolation is gone.)

  **v2 takes 13 B off that line — 43 B to 30 B, ~30 %.** Measured off the real
  emitter, not estimated, at the bench's own steady state (~1 h uptime, so v1's
  absolute stamp is at its typical 10 digits, and the guest's ~238 rec/s on seg2,
  so the step is ~4200 µs):

  | | line | B |
  |---|---|---|
  | v1 | `C,3600412345,seg1,1A2,x,8,0011223344556677` | 43 |
  | v2, anchor | `C1x,@D699EEB9,1A2,0011223344556677` | 35 |
  | v2, step | `C1x,1068,1A2,0011223344556677` | **30** |
  | v2, step, no flags | `C1,1068,1A2,0011223344556677` | **29** |

  Where the 13 B come from: the stamp column ~6 B (a step instead of an absolute,
  in hex), the label 2 B (`seg1` -> the tag `1`), `dlc` and its comma 2 B, the
  flags comma 1 B, the label and flags commas 2 B.

  **Anchor rate: 0.389 %** — 3892 anchors in 1 000 000 records at 4200 µs spacing.
  Nothing on this profile trips the 1 s resync cap, so every one of those is the
  unconditional every-257th-line re-anchor, and it costs **0.023 B/record, 0.08 %
  of the line**. Amortised width **30.02 B/record**. That is the price of a
  garbled stamp being unable to shift timestamps past the end of its own 256-line
  window, and it is worth paying.

  **And it is faster, which is the same change and not a second one.** v1 spent
  one divide-and-modulo per decimal digit on its widest column — ~10 per record —
  plus one on `dlc`, and up to eight bounds-checked byte writes copying the label
  string. v2 has **none of that: zero `mul`/`div`/`rem` instructions and no
  libgcc division helper in the whole record path**, verified by disassembling it
  for the target ISA (`riscv32-esp-elf-g++ -O2 -march=rv32imac`); the same
  disassembly of v1's shape has 10. Host A/B of the two emitters at -O2:
  **22.2 ns/record -> 17.4 ns/record, 21.6 % less time**. Shorter and faster are
  the same edit here, which is why the format was worth breaking.

- **F1h — The stamp column (v2).** One field, two spellings, **both hex**:
  `@<µs>` is an **absolute anchor**, a bare `<µs>` is a **step from the previous
  stream line of the same file**. The chain runs over record and text lines in file
  order; `#` meta lines are anchor-marked absolutes and stay **outside** it, so a
  reader may skip a `#drop` it does not care about and still decode the records
  after it.

  **Diff-to-previous is the rule, not one option among several.** Every anchor
  costs bytes and works against the point of the column, so anchors exist only
  where correctness requires one — the four cases below and the resync bound. On
  this bench's traffic that is 0.389 % of lines (F1g).

  A step is 4 hex digits where v1's absolute was 10 decimal ones, and — the half
  that matters — it **does not widen as uptime grows**. An absolute stamp is at its
  widest during exactly the long soak where the log is worth having.

  **A delta chain is only safe if every way time misbehaves is handled by name.**
  All four of these are real on this bench, and each one anchors:

  | case | why it cannot be arithmetic |
  |---|---|
  | 32-bit wrap (~71.6 min) | steps are computed on `reconstruct_us()`'s 64-bit value, never the raw stamp — the wrap never reaches the chain |
  | a record older than the line before it | the writer samples the clock once and drains ring after ring (F1f), so this is routine at load; an unsigned step would underflow to ~1.8e19 µs |
  | a card stall | 1672 ms measured with records buffered through it — legal traffic, but past `SD_LOG_RESYNC_US` (1 s) a step is no narrower than the absolute |
  | a chunk boundary | the collection server serves chunks individually and retention deletes old ones, so **every chunk anchors its own first stream line** |

  A fifth anchor is unconditional: at most `SD_LOG_ANCHOR_EVERY` (256) steps hang
  off one anchor. A busy bus never trips the 1 s cap — 4 ms between frames, for the
  whole file — so without it a 32 MB chunk would be one unbroken chain and a single
  garbled stamp would shift every timestamp to the end of it. **Measured cost:
  0.023 B/record, 0.08 % of the line** (F1g), for bounding the damage to one
  256-line window.

  **A reader always recovers exact absolute µs**: the saving is in the file, not in
  what anyone gets back out of it. `script/sdlog.py extract` resolves the chain and
  prints absolute decimal µs, and puts back the label, the flags and `dlc` too —
  those cost ~3600 lines a second on the card and nothing at all in a CSV.

  The chain advances **inside the line formatters, after they have decided to write
  a line**. A chain advanced for a line that was never written is this format's
  quietest failure: the file parses, every column is present, and every timestamp
  after it is wrong by the step of a record that is not there.

- **F1i — Reading it back.** Type-first dispatch keeps the common questions to one
  line of shell, and `script/sdlog.py` (M5) does the rest — parse-check, report
  the `#drop` markers, and flag a missing `#close`:

  ```bash
  script/sdlog.py extract L0000007.LOG --type C   # a clean single-schema CAN CSV
  script/sdlog.py extract L0000007.LOG --type C --label C1 --shed
  grep '^C1'                   L0000007.LOG   # one interface — the token starts the line
  grep '^C[0-9A-F]*s'          L0000007.LOG   # shed frames — the Issue #1 hunt
  grep '^[X#]'                 L0000007.LOG   # firmware's side of the story
  ```

  > **Line-selecting one-liners got *easier*; time-selecting ones are gone.**
  > Everything that identifies a record — interface, kind, flags — is now in the
  > leading token, so `grep '^C1'` is a whole interface and `grep '^C[0-9A-F]*s'`
  > is every shed frame, both anchored at the start of the line. But `awk -F,
  > '$1=="C"'` yields a column of *steps*, and no line-at-a-time filter can resolve
  > those: decoding needs every stream line before it, whatever type it is. That is
  > what `extract` is for — it walks the whole chain and prints absolute decimal µs
  > with the label, flags and `dlc` columns put back.

  `StreamReader` refuses unreadable or unsupported `#sdlog` versions with `ReadError`.
  This includes non-ASCII digits accepted by `str.isdigit()` but not `int()`, and
  decimal fields beyond Python's integer-conversion limit (#206). Both corrupt-header
  reproducers are passing regressions in `tests/sd_logger/test_sdlog_fuzz.py`.

- **F1j — `#ident`: every file names its device, its build and its date
  (2026-10-11).** A chunk name is not an identity. `seq` is per *card* and starts
  again at 0 on a fresh or reformatted card, a card moves between devices, a
  device is re-flashed between two files, and a clock that never synced leaves
  only an estimate. So `L0000113.LOG` on a desk says nothing about where it came
  from, and the only place that can say it is the file itself. Every file opens
  with one line that does (fictional values):

  ```
  #sdlog,2,113,@64960,2026.7.0
  #ident,id=logger-bench,mac=02:00:5e:10:20:30,date=2026-10-11T12:00:03Z,clock=utc/sync,build=2026-10-04T09:12:33Z,elf=1a2b3c4d5e6f7a8b,cfg=5eed1234,project=acme.logger@1.2.0,card=03-5344-0badcafe
  ```

  | key | value | source on the device |
  |---|---|---|
  | `id` | the ESPHome node name (escaped, `,`→`_`) | `App.get_name()` |
  | `mac` | the device's MAC-48 (six octets), lowercase `aa:bb:cc:dd:ee:ff` — the MAC ESPHome logs as WiFi `Local MAC` | `get_mac_address_raw()` (ESPHome). **Not** `esp_efuse_mac_get_default()`: on chips with IEEE 802.15.4 (ESP32-C5, -C6, -H2) that returns the 8-byte EUI-64 (`aa:bb:cc:ff:fe:dd:ee:ff`), whose first six bytes are not the MAC |
  | `date` | wall clock at file open, UTC, whole seconds, `YYYY-MM-DDTHH:MM:SSZ`; `-` when there is no statement at all | the same `ClockPoint` the header's `#clock` line states |
  | `clock` | `<basis>/<src>` of that date (`utc/sync`, `utc/warm`, `drift/sleep`, `est/card`, `est/build`); `none` with `date=-` | as `#clock` (clock spec §3) |
  | `build` | firmware build time, UTC, same spelling as `date`; `-` if unknown | `App.get_build_time()` |
  | `elf` | first 16 hex digits of the app ELF SHA-256, lowercase; `-` if unknown | `esp_app_get_description()->app_elf_sha256` (the binary digest). The boot log's `ELF file SHA256` shows a shorter prefix of it. **Not** `esp_app_get_elf_sha256()`: IDF cuts that string to `CONFIG_APP_RETRIEVE_LEN_ELF_SHA` digits (default 9) whatever buffer it is given |
  | `cfg` | ESPHome config hash, 8 lowercase hex digits | `App.get_config_hash()` |
  | `project` | `<name>@<version>` (escaped), **only** when `esphome: project:` is set | `ESPHOME_PROJECT_NAME` / `ESPHOME_PROJECT_VERSION` |
  | `card` | `<MID>-<OID>-<PSN>` from the card's CID, lowercase hex (2/4/8 digits), **only** when the card reported one | `sdmmc_card_t::cid`, captured at mount |

  **`date` is only as good as `clock` says.** The pair is one statement: with
  `clock=est/…` the date is a *lower bound* (the true time is at least this), with
  `drift/sleep` it is a reading that may be minutes off, and only `utc/…` is a
  reading in the ordinary sense. The writer never writes a date without its basis
  next to it, and never a date it does not have (`date=-,clock=none`). The exact
  µs value and its later corrections stay with `#clock`; `#ident` is the
  human-readable copy taken at file open, and it is not restated when a sync
  arrives mid-file.

  The ESPHome version is not repeated — it is `#sdlog`'s last field. Together the
  two lines answer "which firmware wrote this" (ESPHome version, `build` time,
  `elf` digest, `cfg` hash), "on which device" (`id`, `mac`), "on which card"
  (`card`, plus `#sdlog`'s `seq`) and "when" (`date` with its `clock`). `#origin`
  stays what it was: an optional, free-text label on top.

  **Radix and spelling.** The values that are names rather than quantities — MAC,
  ELF digest, config hash, CID — are lowercase hex, the way the tools that print
  them elsewhere spell them (ESP-IDF boot log, `esptool`, ESPHome's own log), so
  a grep for the string from one of those finds the file. That is F1d's rule: a
  meta line matches the outside thing it names.

  **Key=value, not positional**, like `#types` and `#layout`: the line has
  optional fields, and a reader that knows only some keys must still read the
  ones it knows. Keys may be added; an existing key never changes meaning.
  Additive, so `fmtver` stays 2 and older readers skip the line (F1d).

  | ID | requirement | test |
  |---|---|---|
  | I1 | Every file the writer opens — the first after boot (a wake from deep sleep is a boot), every rotation, every file after a recovery remount — carries exactly one `#ident` line, directly after `#sdlog`. It does not depend on config: `id`, `mac`, `date`, `clock`, `build`, `elf` and `cfg` are always there (`-`/`none` when unknown). | host: `ident_*` golden lines; source test `tests/sd_logger/test_ident.py` (the header writer emits it unconditionally, right after `#sdlog`); HIL: `sdlog.py check` on a card after a boot, a rotation and a deep-sleep wake shows an `ident` line for every file |
  | I2 | Field order and spelling exactly as in the table; the untrusted strings (`id`, `project`) go through the F1e escape pass with `,`→`_`; an over-long line is cut with `~` like every other line and stays terminated. `mac` is the six-byte MAC-48 and equals `Local MAC`; `elf` has 16 digits. Both were wrong in the first field test (2026-10-11, ESP32-C6: `mac=20:6e:f1:ff:fe:0a` from the EUI-64, `elf=` 9 digits). | host: golden lines, escaping, truncation, `ident_i2_mac_is_the_six_byte_mac_48`, `ident_i2_elf_is_sixteen_digits_of_the_binary_digest`; source test: the MAC and digest sources (`test_ident.py`); HIL (with I1): `dump_config`'s `ident: mac=` equals the WiFi `Local MAC` |
  | I3 | `date`/`clock` are the header's `#clock` statement at file-open time, rounded down to whole seconds; `est` stays `est`. No statement → `date=-,clock=none`. | host: a golden line per basis; epoch, leap-day and year-end dates |
  | I4 | Cheap: MAC, ELF digest, config hash, build time and project are captured once in `setup()`, the CID once per mount; the line is built without heap and without `snprintf`. | review; `script/test_build_components.py compile` of the sd_logger fixtures |
  | I5 | Readers: `parse_file` exposes it (`Report.idents`) and `sdlog.py check` prints it (`ident` line); a file without `#ident` (written before 2026-10-11) reads exactly as before; unknown keys are kept, not refused; a field without `=` is a malformed line. | `tests/sd_logger/test_sdlog_reader.py` |

- **F2 — Rotation:** new file at `max_file_size` and at each boot. Filename =
  `L<7-digit seq>.LOG`, an 8.3 name so it is safe under FatFs with long names
  disabled (`CONFIG_FATFS_LFN_NONE`, which is what ESPHome builds).

  > **The extension changed from `.CSV` with format v1** (F1). It is the only
  > version marker an M1-era file carries — those have no `#sdlog` header line —
  > and it stops a reader having to sniff. **The boot scan must match both
  > extensions**, so the sequence stays monotonic across the change and F2a's
  > failure mode cannot reappear on a card holding files from both eras.

  The sequence is recovered at boot by **scanning the mount point for the
  highest existing `L#######.{LOG,CSV}` and adding one** — no NVS boot counter and no
  RTC, and nothing to keep in sync with the card. The spec originally called for
  an NVS counter; the scan replaced it because a card moved between boards, or a
  card wiped while NVS survives, both make a stored counter lie, and the
  directory is the single source of truth about what is actually on the card.

  > **F2a — the scan requires `CONFIG_VFS_SUPPORT_DIR`, and it is off by
  > default.** ESPHome disables it (~0.5 KB saving; core ESPHome never
  > enumerates directories), and with it off `opendir()` is compiled out and
  > returns `nullptr` **without setting errno** — an entirely silent failure.
  > The component therefore calls `esp32.require_vfs_dir()` from its
  > `_final_validate`; it must be a validator, because the esp32 component reads
  > that flag inside its own `to_code()` and the two coroutines are not
  > priority-ordered against each other.
  >
  > This is not a cosmetic dependency. `open_next_file_()` opens for append and
  > seeds `file_bytes_` from a real `ftell()`, so a scan that wrongly answers 0
  > makes every already-full file trip the `max_size` check the instant it is
  > opened: the writer walks the whole existing file set one `fopen` at a time
  > (~14/s measured) and **every record produced during the walk is dropped**,
  > getting one file worse on each boot. Measured on the bench before the fix:
  > 201 693 records lost across a 397-file walk. After: 1 rotation, `dropped ==
  > 0`. An `opendir()` or `readdir()` error now aborts the mount before any
  > append and records `scan_failed`, including on a format remount. A failed
  > `confine_format` with the writer parked records `format_failed` unless the
  > format remount already recorded `scan_failed`. Each recovery attempt clears
  > the previous cause before remounting. While unmounted, `recovery_state`
  > reports the first applicable state in this order — `stopped_no_bus_traffic`,
  > `exhausted`, `retrying`, the current failure reason, `idle`, `off`.

- **F2b — sequence exhaustion is not handled.** `L9999999.LOG` is the last
  representable name; the counter is `uint32_t` and `open_next_file_()` would
  start emitting names wider than 8.3. At the M2 rotation rate (one 32 MB file
  per ~3 min at 171 KB/s) that is years away, and cards are wiped long before —
  but it is unbounded by design, so it is written down rather than assumed safe.
- **F2c — A torn file is sealed by the next boot.** A file without `#close` is the
  power-cut signature (F1d), and a power cut is the *normal* end of a run in a car: the
  writer always holds one file OPEN until shutdown, and a hard power-off leaves it torn.
  The boot scan lists every `.LOG` as SEALED (`sdlog-collection-design.md` §3), and a
  collector must refuse a SEALED chunk without `#close` (it cannot tell short bytes from a
  torn file over HTTP). Without this rule every hard power-off leaves one chunk that is
  never collected, never confirmed and never reclaimed (found 2026-10-11, `L0000012`).

  | ID | requirement | test |
  |---|---|---|
  | R1 | Before the first file of this boot opens, every `.LOG` among the boot read's files (C5: the 3 newest, the same single read, no second pass) whose last line is not `#close` and that has at least one complete line is sealed: truncate it to just after its last `\n` (drops the torn line, F1e), append `#close,@<t>,recovered\n` and fsync. `t` = the newest `@`-timed line kept (C4's projection), `@0` if there is none. Only then is the file served: the boot scan's index entry is restated to the sealed size, and at setup the collection server has not started yet. | host: tail classifier + seal line — clean close, power-cut tail, torn line, NUL tail, no timed line; HIL: power-cut the board while logging, reboot, `sdlog.py check` on the fetched chunk shows `close recovered` and the fleet pass is `ok` |
  | R2 | A file whose last line is `#close` is never written; a `.UPL` never. Running the boot twice changes nothing (the second boot finds `#close`). | host: idempotence |
  | R3 | A failure (read, open, truncate, write, fsync, unlink) never stops logging: the file is indexed as it is, one `W` line, and `torn_unsealed` counts it in the stats line. The collector keeps refusing it, so it stays visible. | host: seal I/O fault injection |
  | R4 | Bounded like C5: at most 3 files, one truncate + one ≤ 64 B append or one unlink each, before the writer starts. A torn file older than the 3 newest (written by firmware before F2c) is left as it is; a card erase clears it. | review; HIL H5 `dropped=0` across boot |
  | R5 | Readers: `recovered` is a valid reason. `sdlog.py check` reports it as `close recovered (power cut)`; collector and decoder treat it like `clean`. | `tests/sd_logger/test_sdlog_reader.py`, collector and decoder tests |
  | R6 | The deep-sleep path (`on_shutdown`) keeps writing `#close,…,clean`; F2c is only the fallback for a power cut. | review |

  Implementation (`components/sd_logger/torn_seal.h`, `SdLogger::read_card_tails_()`): the
  classifier rides along in the clock scan's read and keeps only each line's first 48 bytes. A
  file the clock scan does not need is probed over its last 1 KiB and read over the full 64 KiB
  window only when that probe does not end in `#close`. `t` counts meta lines only, never record
  anchors, so a sealed file projects exactly as it did torn and the next boot's card floor does not
  move. A window that starts mid-file and holds no `\n` (64 KiB of NUL) has no known cut point and
  is left as it is (R3). A file with no complete line has no header or records, so the boot
  unlinks it and removes its index entry after a successful unlink. If a transfer already holds the
  file during first-mount recovery, it stays indexed and counts as `torn_unsealed`. The `W` line names the failed step;
  `torn_unsealed` is a second stats line and a key of `GET /sdlog/status`.

- **F3 — Partition:** one card-spanning FAT32 partition. **Small partitions are
  explicitly discouraged** (they restrict wear distribution). Use
  `format_if_mount_failed` as *recovery only*, never as routine.

---

## 7. Close-file emergency on VCC sag (the requested feature)

The honest framing first: **a FAT filesystem is not transactionally
power-safe, and a bare brownout gives µs–low-ms while a FAT flush + the card's
own internal write can take tens to ~500 ms.** So this feature is **two
independent layers** — the first is the real guarantee, the second is a
best-effort nicety that only works with hold-up energy.

### Layer A — crash-safe write discipline (always on, the real protection)
Append-only writes + bounded `f_sync` cadence (D7) mean: a power cut at **any**
instant loses **at most the last un-synced batch**, and the next boot mounts and
continues (or, worst case,
`format_if_mount_failed` recovers). This makes a clean close a *bonus*, not a
correctness requirement. **Ship Layer A even if the PCB has no hold-up cap.**
The file is **not** pre-allocated: `f_expand` is not reachable through the VFS
layer the component writes through, so the mount requests a 16 KB allocation
unit instead, which applies only when sd_logger formats the card (a card
formatted elsewhere keeps its own cluster size), and the file grows cluster by
cluster (§5 D6).

### Layer B — the emergency close (best-effort, needs hold-up energy H6)
Detect the supply sagging **early**, then do the minimum to close cleanly
before the rail collapses.

- **Detection — three options, recommend #1:**
  1. **Software ADC on the 12 V (J8) rail** via a divider to a free ADC1 pin
     (H4). Sample from a high-priority timer/task; trip the threshold **above
     the 3V3 regulator dropout** so warning arrives while 3V3 is still valid.
     The 12 V bulk cap discharges slowly → **most lead time**. Recommended,
     since these boards are 12-V-fed (the bench already treats USB-only power as
     "broken wiring").
  2. **Hardware brownout detector (BOD) in interrupt mode** on 3V3 — enable IDF
     BOD as an *interrupt* (not reset), attach a handler. Fast but **late**
     (fires near 2.5–3.0 V, little time left). Use as a last-resort trigger, not
     the primary.
  3. **External supervisor / comparator** driving a PWRGOOD GPIO interrupt —
     most deterministic, costs a BOM part.
- **Handler discipline:** the detector (ISR/BOD/timer) does **only** set an
  atomic `dying` flag and notify the writer — no filesystem work in ISR context
  (same ethos as the repo's ISR-flash-audit discipline). The writer, on seeing
  `dying`: stop accepting records → `fsync` the bytes already in the file first →
  drain the record and text rings under one **50 ms budget**, measured from before
  that first sync → write drop markers and `#close,…,emergency` → flush the remainder →
  final `fsync` → `close` → `unmount` → (optional) de-assert `card_power_pin`.
  No new record or text entry is popped once the budget expires; any tail is
  discarded and counted (`#drop,…,ring_shutdown` / `#drop,…,text_shutdown` before
  `#close`). A failed initial sync skips draining and takes the file-failure path;
  the tail is then counted and logged, with no file left to mark.
  The budget is checked between entries: an in-flight VFS operation can overrun
  it, and the final close still needs time. **This is not a hard deadline for the
  whole close**; hold-up must cover the card's I/O latency as well. The budget
  applies to every reason except `clean` (`emergency`, or a caller's own reason via
  `request_emergency_close()`): an orderly `clean` close (`on_shutdown()`: OTA, restart)
  has a healthy rail and drains both rings fully.
- **Hold-up sizing (HW ask on the PCB repo):**
  `E = ½·C·(V0² − Vmin²)` must cover
  `(in-flight write) + f_sync + (50 ms drain budget) + (one worst-case write) +
  flush + f_sync + f_close` at the 3V3
  load current. Worked starting point: budget ~150–500 ms of hold-up at the
  board's 3V3 current; a series diode prevents the cap back-feeding the sagging
  input rail. **This is a hardware requirement the firmware cannot substitute.**
- **Card power switch (H5):** with a high-side switch on card VCC, the emergency
  path can also cut card power *after* unmount so the card is never mid-write
  when the rail finally dies; and normal operation can hard-recover a wedged
  card by power-cycling it.

**Stated plainly for the record:** even with all of the above, worst case is the
loss of the last batch and an occasional `format_if_mount_failed` on next boot.
Layer A bounds that; Layer B lowers its probability. Do not promise more.

### Layer C — recovery (always on by default, and the one that pays daily)
Layers A and B are about the *end* of a run. Layer C is about the middle of one:
a card that failed does not stay failed for the rest of the boot.

Three failures used to be permanent, and all three are now retried:

| failure | what it looked like before |
|---|---|
| mount fails at boot | `mounted=NO (logging disabled)` for the whole run |
| a `write()` fails mid-run | file dropped, `mounted_` false, nothing ever retried |
| the post-rotation `open()` fails | **worse than permanent** — `mounted_` stayed *true*, so producers kept pushing into an `fd` of −1 and every record vanished without touching a counter |

The writer task owns recovery, which is why it now starts even when the card
never mounted. On a failure it takes the file down through the single
`enter_failed_()` path — the one place that can make `mounted_` and `fd_`
disagree, and now the one place that cannot — and arms a doubling retry ladder
(`recovery_policy.h`, host-tested). Each attempt unmounts, frees the SPI bus,
optionally drops card power for 150 ms, remounts, rescans the sequence and opens
a fresh file. **A retry never formats**, whatever `format_if_mount_failed` says
(V21).

**The step that actually addresses a wedge is the in-band reset**
(`card_reset.h`, V27–V28, host-tested), from the second attempt on — the first
stays a plain remount, which is all a transient failure needs. What a reset
mid-write leaves behind is not a dirty filesystem and not a card that lost its
supply: it is a card sitting inside an open CMD25, in Receive-Data state, waiting
for either another data token or the Stop Tran token. A CMD0 frame is neither, so
its bytes are consumed as write data and never answered — which is why the SD
spec's reset-without-repower procedure, which ESP-IDF already performs on every
mount (80 clocks with CS deasserted, then CMD0), cannot clear it. The sequence
sends the stop token, waits out busy on a budget the config sets instead of the
driver's fixed 40 ms (`wait_for_miso`, capped at 127 ms), then CMD12, CMD0 and
CMD13. It reports the measured busy time and the card's own status byte, which
are the two numbers that separate "wedged", "merely slower than 40 ms" and
"absent" — a distinction the bare `mount failed: ESP_ERR_TIMEOUT` never carried.
The busy budget doubles from the third attempt up to `max_busy_timeout`,
including the final attempt allowed by `max_attempts` (2 s, 2 s, 4 s, 8 s
for the first four attempts with the default initial budget).

**Proven on hardware 2026-07-29** (a wedge-probe config on the retired SD
board, 12/12; config and log in git history). The control run — the same
wedge with `in_band_reset: false` — left the card down through six plain
remounts, so the failure is real and a remount cannot clear it. With the reset
armed, **12 of 12 staged wedges recovered without touching the card's power**,
ten on attempt 2 and two on attempt 3; the real stress rig cut by a reflash
mid-write at 6400 rec/s was logging again 3.1 s after boot. Every successful
attempt reported `idle at cmd13 … status=0x00`.

Two things the bench corrected about this design. **Busy was 0 ms on every
cycle** — the card was sitting in the open CMD25, not programming, so the stop
token is the entire mechanism and the busy budget is belt-and-braces; the
"patience bug" hypothesis (a card slower than the driver's fixed 40 ms) is dead
for this card. And **`no response at cmd0` and `mute at cmd0` both turned out to
be transient**, each appearing once and clearing on the next attempt — neither
is evidence that the card is latched, and neither justifies fitting H5. That is
why the ladder retries the reset rather than reporting the first outcome as
final.

The power cycle was originally documented here as "the firmware doing what
'cycle 12 V on J8' did by hand". It never was: see H5 — the switch it drives was
never built. The branch is kept for boards that do fit one.

#### Layer D — the latched idle bit (2026-08-28, and it removed the last reason to want H5)

A second wedge, distinct from the open CMD25 above and immune to every part of
Layer C. After a soft reset the card keeps R1's "in idle state" bit set forever:
5455 ACMD41 polls over 60 s, HCS set and clear, the full voltage window, a 1 s
settle, twenty CMD0s and CMD1 — none of them clear it. Meanwhile the same card
reports `OCR=0xC0FF8000` with its own power-up-complete flag **set**, returns
CSD and CID, serves CMD17 block reads with a valid 55AA signature, and accepts
CMD24 writes at 400 kHz and 10 MHz. It is a working card with a latched
handshake, and only removing its power unlatches it.

ESP-IDF has no way to be told that, and treats the bit as fatal in exactly two
places: `sdmmc_send_cmd_send_op_cond()`, which polls it 300 times and returns
ESP_ERR_TIMEOUT, and `sdmmc_write_sectors_dma()`'s post-write CMD13 gate, which
demands `status == 0` while SPI-mode `SD_SPI_R2()` puts R1 in that status's low
byte. Fix only the first and the card mounts read-only.

So `mount_card_()` answers an `ESP_ERR_TIMEOUT` mount by running
`card_probe_ready()` (card_reset.h) — OCR bit 31 **and** a real block read — and
only on that evidence installs a `do_transaction` wrapper that clears bit 0 of
those two responses, armed for the life of the mount. Every other bit, including
R2's whole high byte, passes through untouched, so a card that is genuinely
failing still fails and an absent one is refused exactly as before. This is why
H5 is no longer worth fitting: the case it was wanted for is now handled in
software, on evidence, with no hardware.

Nothing is drained while there is no file. Producers are gated on `mounted_` and
count their losses into a fourth counter, `card_dropped` — separate from
`dropped`/`tap_dropped`/`text_dropped` for the same reason those are separate
from each other: it names a different fault (*nowhere to put it*, not *too
slow*). `write_file_header_()` resets **no** loss baseline — not `card`, and not
`ring`, `write`, `text` or `tap` either. For `card` that is the point: the loss
it reports happened while there was, by definition, no file to report it in, so
carrying it across makes the first marker pass in the recovered file state the
cost of the gap. The other baselines survive for the same reason: any loss since
the last writable file is stated by the next one. On an ordinary rotation
usually none of them has moved, so no marker is written.

---

## 8. Config schema & validation rules (repo Vxx discipline)

Enumerate numbered validators (matching the `can_gateway` convention). A rule
that rejects gets an accept-path and a reject-path schema test (§10); a rule
that only warns (V16, V17, V21, V32) gets a test that captures the warning and
one that shows it absent:

- **V1** exactly 4 SPI pins, all distinct, all valid GPIO; CS distinct from the
  data pins.
- **V2** `clock` ≤ `SDMMC_FREQ_DEFAULT` (20 MHz) — reject higher with the H1
  reason (do not silently clamp).
- **V3** `vcc_monitor.adc_pin` must be an **ADC1-capable** pin (C5 GPIO1–6, C6 GPIO0–6, H4).
  There is no `source:` key: the ADC is the only VCC source. Any other pin is
  rejected by the schema's generic integer-range error.
- **V4** `vcc_monitor.threshold` and the divider must be consistent with the ADC
  full-scale (reject a threshold the divider can't represent).
- **V5** `buffer_depth` power-of-two within [256, 16384], default 2048. Nothing
  checks the depth against a CAN bit rate or a latency burst, and nothing warns.
- **V6** `sync_interval` a non-negative duration, default 2 s. `0s` is accepted
  and syncs on every writer pass; no value warns. The interval is the loss
  window on a hard cut (§7 Layer A).
- **V7** `can_ports:` needs the `can_gateway` component installed; without it the
  key is rejected with a pointer to the `sd_logger.log` action. Each entry names
  a declared `can_gateway` port id. `sources:` entries reference no id; they
  declare a `tag`, `kind` and `label` (V14).
- **V8** `card_power_pin`, if present, distinct from all SPI/ADC pins.
- **V9** `only_on_variant` C5/C6 + IDF ≥ 5.5 (component-level, mirrors siblings).
- **V10** *not implemented, deferred.* sd_logger never sets
  `CONFIG_FATFS_IMMEDIATE_FSYNC` itself (§5 D7). If a user's
  `sdkconfig_options` enables it, the config validates with no error and no
  warning.
- **V11** `can_ports` source tags unique, a port tapped at most once, tag 0
  reserved for the action (shipped).
- **V12** a tapped port must carry `log_tap: true` on the `can_gateway` side —
  final-validate against the resolved config (shipped).

New with format v1 (§6). Each still needs both an accept and a reject test:

- **V13** `label` matches `[A-Za-z0-9_-]{1,8}` and is unique across `can_ports`
  **and** `sources` — two wires answering to one label makes every line
  ambiguous, and the file is the only artifact that survives the run.
- **V14** `sources[].tag` in 0–255 and disjoint from every `can_ports` tag;
  `kind` ∈ {`can`,`lin`,`user`}. At most 255 entries across `can_ports` and
  `sources` together, matching the source table's 8-bit count. Same reasoning
  as V11, other direction.
- **V15** `esphome_logs:` requires the `logger:` component — without
  `request_log_listener()` the callback compiles to a **no-op** and capture
  silently does nothing (§4a).
- **V16** *warn* when `logger.level` is more restrictive than
  `esphome_logs.level`: capture can never see what the logger already filtered.
- **V17** *warn* when `logger.task_log_buffer_size: 0` — messages from non-main
  tasks never reach listeners, which is exactly the writer and VCC-monitor tasks.
- **V18** `esphome_logs.buffer_depth` a power of two in [8, 256].

New with card recovery (§7 Layer C):

- **V19** `recovery.power_cycle: true` requires `card_power_pin:` — without a
  high-side switch there is nothing to cycle. It **defaults** from whether the
  pin is present, because cycling the card is the reason the switch is on the
  board. A card wedged mid-write does not come back from a remount alone, but
  it needs no power cycle: the in-band reset revives it without touching power
  (§7 Layer C, 12/12 on hardware), and Layer D handles the latched idle bit in
  software. With `recovery.power_cycle` on, every retry attempt also drops card
  power briefly before it remounts. The rejection message explains the in-band
  reset and that optional power drop rather than claiming power cycling is required.
- **V20** `recovery.initial_delay` and `recovery.max_delay` in [100 ms, 300 s],
  and `max_delay >= initial_delay` — the ladder doubles from the first to the
  second, so a lower maximum would step backwards. Below 100 ms a retry lands
  inside the card's own power-on ramp and fails for that reason alone.
- **V21** *warn* when `format_if_mount_failed: true` and recovery is enabled:
  retries deliberately **never** format, only the boot mount does. A ladder that
  reformatted would erase the logs it is being run to save, once per attempt.
- **V27** `recovery.busy_timeout` / `recovery.max_busy_timeout` must be between
  100 ms and 60 s. Below 100 ms the sequence is no more patient than the SDSPI
  driver's own 40 ms, which is the limitation it exists to lift; above 60 s one
  attempt outlasts what `on_shutdown()` can wait for the writer.
- **V28** `max_busy_timeout` cannot sit below `busy_timeout` — the budget doubles
  up to the maximum on each further attempt, so a lower maximum would hand a card
  that needs more patience less of it. Same shape as V20.

New with chunk collection ([sdlog-collection-design.md](sdlog-collection-design.md),
§12 M6) and capacity confinement:

- **V22** a `collection:` block with `enabled` and `serve` both true requires a
  `wifi:` block (final validate); Ethernet does not satisfy it.
- **V23** `max_file_seconds` is optional with no default; when present it is a
  whole number of seconds in [1, 3600]. Sub-second precision inside that range
  is rejected with a precision message, not a range one; a value outside it
  (`500ms`) gets the range message.
- **V24** `collection.retention_percent` is an integer strictly between 1 and 99,
  default 80.
- **V25** with collection enabled and serving, `collection.port` (default 8080)
  differs from every `web_server` port (final validate).
- **V26** `collection.max_chunks` is an integer in [16, 2048], default 256.
- **V29** `confine_bytes`, when present, is greater than zero, a multiple of 512
  and in [1 MiB, 0xFFFFFFFF × 512].

- **V35** `spi_trace_depth` power-of-two within [16, 512], default 16 in every
  image. Codegen sets the SDSPI command trace capacity.

Rules the code enforces without a number in its comments (§14.2 numbers them
SDL-V30–V34; V33, the schema-shape rules, and V34, the action's `source` label,
are listed only there):

- **V30** no `spi:` bus may use hardware SPI, because sd_logger drives SPI2
  itself (final validate); `interface: software` stays valid.
- **V31** with `vcc_monitor` configured, no `sensor:` of platform `adc` may be
  present, because sd_logger claims `ADC_UNIT_1` (final validate).
- **V32** Default to 512-byte wear-levelling sectors at codegen unless the user
  names a sector-size option. *Warn* on an explicit 4096-byte choice because
  `FF_MAX_SS` can give every FAT file a 4 KiB cache.

**Honest status:** V4 and V10 are listed above and **not implemented**
(`components/sd_logger/__init__.py` names V10 as deferred). V9 is enforced:
`only_on_variant` + `require_framework_version` at the component level, rather
than a numbered validator function. V13-V18 landed 2026-07-28 with format
v1; V16 and V17 are warnings by design, so they are asserted by capturing the
warning rather than by a rejection. V19-V21 landed 2026-07-28 with card
recovery; V21 is likewise a warning, and so is V32.

---

## 9. Interaction with existing constraints & open issues

- **Issue #2 (cyclic ~16 ms floor):** the logger must keep **all** SD work off
  the main loop (C2b/D5). Done right it adds **zero** main-loop jitter and does
  not worsen #2.
- **Issue #1 (RX-loss while a sibling port cycles bus-off):** the logger
  faithfully records whatever the observe path delivers. During that bug's
  window it logs **nothing** for the affected port. Note it in the docs so a
  gap there is not mis-attributed to the logger dropping frames.
- **TX-safety hard rule:** logger never transmits — satisfied by construction
  (G2).
- **ISR-priority interplay:** keep SPI on **DMA** (short ISRs) and keep the
  gateway `interrupt_priority` ≥ the SD-SPI ISR priority so TWAI RX-ISR latency
  is not stretched at high CAN frame rates.
- **RAM budget:** ring (~64 KB) + FAT work buffers (~4–8 KB) + writer stack
  (~4 KB) + a sector buffer, **on top of** the ~8 KB the gateway already spends
  forcing FreeRTOS into IRAM. The C6 has 512 KB SRAM — comfortable, but budget
  it and watch the build's RAM report.
- **external-component-safe:** emit `USE_SD_LOGGER`, ring/buffer sizes, and any
  `FF_*`/`FATFS_*` needs via `cg.add_define` / `add_idf_sdkconfig_option`;
  `include_builtin_idf_component("fatfs")`. No core edits.

---

## 10. Definition of done (mirrors CLAUDE.md)

1. Schema tests in `tests/sd_logger/` — **accept and reject** paths for every
   Vxx in §8.
2. A `tests/components/sd_logger/` yaml exercising every new key/action so CI runs
   `esphome config` + `esphome compile` on it (C6 target).
3. `pytest` green + `esphome config` green on all build yamls before commit.
4. C++ touched → `esphome compile` at least one C6 target locally.
5. clang-format clean. **Format changes also mean host cases in `tests/host/`:**
   `log_format.h`/`log_record.h`/`tap_translate.h` are ESPHome- and IDF-free
   precisely so they can be tested there, because a mis-encoded field yields a
   perfectly well-formed file that no bench run will ever flag (§6 F1e).
6. **HIL (release gate):** add `sd_logger` to an SD-capable rig board running
   CAN and LIN, logging both buses to the card, and
   run `verify.py --seconds 45 --min-laps 75`. Assert **both**: the ring stays
   green (the logger must not regress the ring's CAN round-trip time, `RING rtt`, #282) **and** the
   `dropped_records` counter stays at 0 under the ~40 %/segment ring load.
7. **Power-loss procedure (manual/HIL, not CI):** with 12 V on J8, pull power
   mid-log; confirm the file replays valid up to the last synced batch and the
   next boot mounts clean. Document as a repeatable bench step in
   `tests/hil/HIL.md`.

---

## 11. Open decisions for Jan

- **VCC-sense path** — recommend the **12 V-rail ADC + hold-up cap** (#1 in §7);
  depends on the PCB.
- **Record format** — ✅ **decided 2026-07-27: text, one file, typed lines**
  (§6 v1). Binary stays M4 and, per the measured ceiling, is not needed for the
  production topology. Also decided in the same pass: everything in one file
  including ESPHome's own log (S4), and sources marked by **type letter + label**
  rather than the bare numeric tag.
- **Component shape** — recommend **standalone `sd_logger` + sink hooks**, over
  making it a `can_gateway` platform (LIN also needs to feed it).
- **CAN tap point** — recommend the **observe drain (loop context)** for the
  MVP, but spec the ring **ISR-safe** anyway so a future ISR-side tap is a drop-in.

---

## 12. Milestones

- **M0 — PCB precondition — ✅ DONE 2026-07-26.** Pins traced from the PCB repo's
  `production/netlist.ipc` and recorded in `docs/bench-hmi-wiring.md`; RS-485
  cannot clash because U20 is removed from the board. Card wired and proven on
  Mr. Orange. Hold-up is the one part that is **not** satisfied — D6 is a shunt
  clamp, not a series element, so there is no hold-up energy on this board (see
  [#86](https://github.com/kipp-ing/ESPCars/issues/86)).
- **M1 — Standalone logger:** SDSPI mount (H2 settle delay), `sd_logger.log`
  action, ring + writer task, text format, rotation. Gate: config + compile.
- **M2 — Native sources + HIL:** `can_gateway` (S2) and `linbus` (S3) sinks,
  `dropped_records` sensor, HIL on Mr. Orange, wired into the release gate.
- **M3 — Power loss:** Layer A discipline + Layer B (VCC-sag detect + hold-up +
  card-power switch); documented power-loss bench procedure.
- **M4 — Later:** binary encoding of the v1 model (§6 F1g — *not* needed for the
  production topology), decode/DBC-aware logging, time sync.
- **M5 — Write format v1 (§6) — specified 2026-07-27; steps 1-6 built
  2026-07-28, steps 7-8 outstanding (they need the bench).** In order:

  1. ✅ **`components/sd_logger/log_format.h`** — ESPHome-free and IDF-free, for
     the same reason `log_record.h` and `tap_translate.h` are: the formatter is
     where a wrong byte produces a well-formed, quietly wrong file, which is
     exactly what a bench run does not catch. Holds the emitters, the escape
     pass, the source-table lookup, `reconstruct_us()` (D8) and the block buffer
     (D6). It earned its keep immediately — see the D8 correction above.
  2. ✅ **`tests/host/test_log_format.cpp`** — 40 cases, picked up automatically
     by the Makefile's `wildcard test_*.cpp`. A golden line per type; the
     **never-a-bare-newline** invariant (F1e) under adversarial payloads;
     cap/truncation; ANSI + bracketed-thread prefix stripping; unmapped-tag
     fallback; `reconstruct_us` across the 2^32 boundary *and* for a record
     stamped after the clock sample; the block buffer's "every flush is a whole
     number of sectors" invariant end to end; and `parse_log_seq` over both
     extensions.
  3. ✅ **Writer rewrite** in `sd_logger.cpp`: stdio → `open`/`write`/`fsync`/
     `close`, block buffer at the write cursor, header/meta emission, `#drop` on
     counter change, `#close` on *every* exit path — rotation, `on_shutdown()`
     and `emergency_close_()`, which now share one `close_file_(reason)`.
  4. ✅ **Text ring + logger listener** (D9, §4a): a second ring of 192 B slots,
     `add_log_callback` in `setup()`, `request_log_listener()` in `to_code`, and
     a `text_dropped_` counter surfacing as `#drop,…,text`.
  5. ✅ **Schema**: `can_ports[].label`, `sources:`, `esphome_logs:`; V13–V18 with
     accept and reject tests in `tests/sd_logger/` (48 new cases); every new key
     exercised in both `tests/components/sd_logger/common*.yaml`. The action's
     `source:` now also takes a declared label.
  6. ✅ **`script/sdlog.py`** — the counterpart reader: parse-check, report
     `#drop` markers apart, flag a missing `#close`, extract one type as a plain
     CSV, `head` the self-describing header. `--strict` is the bench-gate
     spelling (a drop or a missing `#close` fails). Tested against the same
     golden lines the host suite pins the writer to, so the two halves cannot
     drift — `tests/sd_logger/test_sdlog_reader.py`.
  7. ✅ **Re-measure the ceiling** — done 2026-07-28 on Mr. Orange, full sweep in
     the F1g table. v1 saturates at **~9 300 rec/s / 373 KB/s** and runs clean to
     **~8 460 rec/s / 338 KB/s at 64.6 % CPU**, against the M1 format's
     5300–5700 rec/s / 190–211 KB/s at ~85 %. The wider line more than pays for
     itself. The rate rig (git history) ramped its own rate and stopped on the
     first drop, so the whole curve cost one flash instead of one reset per
     point.
  8. ⬜ **Then** update `tests/hil/HIL.md`'s readout criterion and the bench
     configs' comments. Now unblocked on the measurement side; still wants **one
     card read back on a host** first — nothing on the board can read its own
     file, so the bytes v1 actually writes are verified only by the host cases
     and `tests/sd_logger/test_sdlog_reader.py`, never end to end. The criterion
     should become `script/sdlog.py check --strict`.

### M6 — collection over WiFi ("store everything, upload automatically")

Designed 2026-07-28 in **`docs/sdlog-collection-design.md`**; nothing built.
Summary of what that document settles, because each point closes off a plausible
wrong turn:

- **There is no PSRAM tier and cannot be** — the C6 has no SPIRAM interface, and
  DMA would relieve card bandwidth, which §3 H1 already shows is not the
  bottleneck. **The card is the buffer.**
- **One invariant carries the design:** the writer only appends to the open
  file, the collector only reads sealed files, never the same file. That removes
  the FATFS-lock and card-GC contention without any buffering.
- **Pull, not push** — the device serves sealed chunks over its own
  `esp_http_server`; the puller owns retries, dedup and the archive. `Range`
  makes transfers resumable, which the push direction cannot match for free.
- **Collected state is a rename** (`.LOG` → `.UPL`), never an in-file edit, and
  the order `serve → confirm → rename` is the one that cannot lose data.
- **Retention drops oldest un-collected** and states the hole in-band with a
  `#gap` line, the same way `#drop` markers already state theirs.
- Rotation gains a time bound, and chunks shrink to 1–4 MB — which means the
  rotation path, still never fired on hardware (§4b.5), starts firing every few
  seconds.

---

## 13. Sources (pitfall research, 2026-07-22)

- ESP-IDF FATFS (C6), `CONFIG_FATFS_IMMEDIATE_FSYNC`, small-partition warning,
  `disk_status_check_enable`:
  https://docs.espressif.com/projects/esp-idf/en/stable/esp32c6/api-reference/storage/fatfs.html
- ESP-IDF SD SPI host (C6), ≤`SDMMC_FREQ_DEFAULT` over SPI, `spi_bus_initialize`
  ordering, bus sharing:
  https://docs.espressif.com/projects/esp-idf/en/latest/esp32c6/api-reference/peripherals/sdspi_host.html
- C6 boot quirk — ms delay between `spi_bus_initialize` and mount; SD-SPI init
  pitfalls: https://esp32.com/viewtopic.php?t=38014 ,
  https://github.com/espressif/esp-idf/issues/1362
- SD write latency spikes (~5 ms typical, ~320 ms, up to ~0.5 s) + ring-buffer /
  dedicated-drain pattern: https://esp32.com/viewtopic.php?t=30232 ,
  https://calsol.berkeley.edu/2011/03/04/optimizing-sd-card-writes/
- Brownout interrupt mode + ADC Vcc monitoring divider:
  https://esp32.com/viewtopic.php?t=6855 ,
  https://www.robmiles.com/journal/2020/1/20/disabling-the-esp32-brownout-detector
- Hold-up cap / supercap clean-shutdown strategy (early-warning + small hold-up
  + fast critical flush): https://forums.raspberrypi.com/viewtopic.php?t=253104 ,
  https://thecavepearlproject.org/2017/05/21/switching-off-sd-cards-for-low-power-data-logging/
- ESPHome SD prior art is ESP32/S3-only (SDMMC), does not cover the C6:
  https://github.com/n-serrette/esphome_sd_card

---

## 14. Requirements and traceability (v1)

### 14.1 Status, scope, form

- **Status:** v1, as-is snapshot at `dedae38`, except SDL-V19 and SDL-W-19, updated by
  [#220](https://github.com/kipp-ing/ESPCars/issues/220) and
  [#193](https://github.com/kipp-ing/ESPCars/issues/193); those two requirements' code cites follow
  HEAD, while unchanged cites retain the snapshot pin. Where code, this spec, the
  [user guide](sd_logger-user-guide.md), the design docs or code
  comments disagree, the requirement says `(as-is, see D<n>)` and §14.6 lists the conflict. Nothing
  there is decided here. In §14, `D<n>` means a §14.6 divergence; the design decisions of §5 are
  always written "§5 D6" etc.
- **Scope (traceability package S4, scoped):** the configuration rules of §8 (SDL-V, §14.2); the
  crash-safe write discipline, recovery and the VCC-sag emergency close of §7 (SDL-W, §14.3); and
  the normative points of the §12 M6 collection contract (SDL-COL, §14.4). Out of scope: the file
  format (§6, except the F2c seal SDL-W-5 depends on), the clock ([sd_logger-clock-spec.md](sd_logger-clock-spec.md)),
  the reader, puller, fleet and decode tools (`docs/sdlog-*-spec.md`), the HTTP wire contract
  ([sdlog-phase-b-wire-contract.md](sdlog-phase-b-wire-contract.md)) and the debug-freeze `switch` platform.
- **TX:** sd_logger transmits on no vehicle bus. The `can_gateway` tap is receive-side
  observation (ARCHITECTURE.md gate matrix); nothing in §14 is TX-safety-relevant.
- **Hold-up energy** (§7 H6) is a hardware requirement the firmware cannot meet; the adapter board
  has none ([#86](https://github.com/kipp-ing/ESPCars/issues/86)). Every Layer B criterion
  that needs a real sag is therefore `GAP (bench)`.
- **Form:** each requirement is `**SDL-<AREA>-<n>**` (configuration rules keep the code's number:
  `SDL-V<n>`) and one normative *shall* sentence, then *Acceptance* and *Source*. `file:line` is
  relative to `components/` unless it names another root. Usage and YAML are in the
  [user guide](sd_logger-user-guide.md); this section does not repeat them.

### 14.2 Configuration rules (SDL-V)

**ID convention.** `sd_logger/__init__.py:8-14` and the docstring of `tests/sd_logger/test_schema.py`
number the rules V1–V29; they are kept as **SDL-V1** etc. There is no V0: the `V0` in §7 is the
hold-up capacitor's start voltage in `E = ½·C·(V0² − Vmin²)`. V4 and V10 have no implementation
and stay unassigned (D1; §8 lists V10 as deferred); a §8 rule the code does not implement is not
invented here. V22–V26 and V29 are numbered by the code and listed in §8. Validators that no number
cites are numbered from SDL-V30 on, each *(new ID, uncited in code)*; §8 lists SDL-V30–V32 as
V30–V32 and names SDL-V33 and SDL-V34, which are kept only here. All rules run at `esphome config`
time (`CONFIG_SCHEMA` or `FINAL_VALIDATE_SCHEMA`) except SDL-V34, which resolves at codegen; a
rejected config produces no firmware. Warnings (V16, V17, V21, V32) do not reject and are asserted
by capturing the log.

**SDL-V1** — `clk_pin`, `mosi_pin`, `miso_pin` and `cs_pin` shall be required internal GPIO numbers
(MISO input-capable, the others output-capable), and these four, `card_power_pin` and
`vcc_monitor.adc_pin`, where present, shall be pairwise distinct.
*Acceptance:* a config missing any SPI pin is rejected; `mosi_pin` equal to `clk_pin` is rejected
with "distinct".
*Source:* `sd_logger/__init__.py:764-767`, `:826-843`.

**SDL-V2** — `clock` shall be a frequency in [400 kHz, 20 MHz] (default 20 MHz) and a value outside
shall be rejected naming the `SDMMC_FREQ_DEFAULT` ceiling, never clamped.
The Yellow SD ring bench image uses 20 MHz, the Yellow PCB limit.
*Acceptance:* 25 MHz, 40 MHz and 100 kHz are rejected; 20 MHz and 400 kHz validate to Hz.
The Yellow SD ring bench config sets 20 MHz.
*Source:* `sd_logger/__init__.py:172-188`; `tests/hil/ring-yellow-sd.yaml`.

**SDL-V3** — `vcc_monitor.adc_pin` shall be a GPIO number in 1–6 on the C5 or 0–6 on the C6; `threshold` (a
voltage) and `divider` (a positive float) shall be required; `adc_full_scale` shall be 1000–3300 mV,
default 3100.
*Acceptance:* `adc_pin` 7, 10 and 21 are rejected, 0, 3 and 5 accepted; a block without
`threshold`/`divider` is rejected. On the C5, GPIO1 is accepted and GPIO0 is rejected.
*Source:* `sd_logger/__init__.py:734-755`, `sd_logger/sd_logger.cpp:653`.

**SDL-V5** — `buffer_depth` shall be a power of two in [256, 16384], default 2048.
*Acceptance:* 1000 and 3000 are rejected with "power of two"; 128 and 32768 with "between 256 and 16384".
*Source:* `sd_logger/__init__.py:340-347`, `:770`.

**SDL-V6** — `sync_interval` shall be a non-negative duration, default 2 s, and no value shall
produce a warning.
*Acceptance:* `5s` validates to 5000 ms; `-1s` is rejected; `0s` is accepted.
*Source:* `sd_logger/__init__.py:771-773`.

**SDL-V7** — `can_ports:` shall be accepted only when the `can_gateway` component is importable,
each entry (a mapping or a bare id) shall name a declared `GatewayPort` id, and an entry without
`source` shall get tag `index + 1`.
*Acceptance:* `[seg1, seg2]` validates to sources 1 and 2; an explicit `source: 7` is kept; with
`can_gateway` absent the key is rejected pointing to the `sd_logger.log` action.
*Source:* `sd_logger/__init__.py:72-92`, `:336-345`, `:423-454`.

**SDL-V8** — `card_power_pin`, when present, shall differ from every SPI pin, and
`vcc_monitor.adc_pin` shall differ from every SPI pin and from `card_power_pin` (one check with SDL-V1).
*Acceptance:* `card_power_pin` equal to `cs_pin` and `adc_pin: 6` with `clk_pin: GPIO6` are rejected.
*Source:* `sd_logger/__init__.py:826-843`.

**SDL-V9** — The component shall be accepted only on ESP32 with ESP-IDF, variants ESP32-C5 and ESP32-C6, IDF ≥ 5.5.0.
*Acceptance:* ESP8266, ESP32-Arduino, variants other than C5/C6 and IDF 5.4 are rejected. The Yellow pin set validates on C5.
*Source:* `sd_logger/__init__.py:817-822`.

**SDL-V11** — A `can_ports` port shall be tapped at most once, and its `source` tag shall be in 1–255
(0 belongs to the `sd_logger.log` action) and unique within `can_ports`, defaulted tags included.
*Acceptance:* `source: 0` is rejected; a port listed twice is rejected with "tapped twice"; two
explicit tag 3s, or an explicit 1 against the first port's default 1, are rejected with "distinct source".
*Source:* `sd_logger/__init__.py:131-133`, `:371`, `:423-454`.

**SDL-V12** — Every `can_ports` port shall have `log_tap: true` in its `can_gateway` port block
(final validate); a block not found by id is left to `can_gateway`'s own validation.
*Acceptance:* a tapped port without `log_tap` is rejected; with it the config is accepted; without
`can_ports` nothing is checked.
*Source:* `sd_logger/__init__.py:1169-1189`.

**SDL-V13** — Every label shall match `[A-Za-z0-9_-]{1,8}`; a `can_ports` label shall default to
`C<n>` in 1-based declaration order; labels shall be unique across `can_ports` and `sources`.
*Acceptance:* `a`, `seg1`, `A-b_9`, `abcdefgh` are accepted and illegal labels rejected; an explicit
`label: C2` on the first port collides with the second port's default and is rejected.
*Source:* `sd_logger/__init__.py:139-142`, `:348-362`, `:389-420`, `:457-507`.

**SDL-V14** — A `sources:` entry shall require `tag` in 0–255, `kind` in {`can`, `lin`, `user`}
(case-insensitive) and `label`; tags shall be unique across `sources` and `can_ports`; the two lists
together shall hold at most 255 entries.
*Acceptance:* tag −1 and 256 and kinds `spi`, `canfd`, `isotp`, `""` are rejected; a tag equal to
a tapped port's is rejected; 256 entries are rejected, 255 accepted; tag 0 is accepted.
*Source:* `sd_logger/__init__.py:135-144`, `:378-384`, `:457-507`.

**SDL-V15** — `esphome_logs:` shall require a `logger:` block (final validate).
*Acceptance:* `esphome_logs:` without `logger:` is rejected; with it accepted.
*Source:* `sd_logger/__init__.py:921-942`.

**SDL-V16** — A warning shall be logged when `logger.level` is more restrictive than
`esphome_logs.level` (default `INFO`).
*Acceptance:* capture `DEBUG` under logger `WARN` warns; a logger at least as permissive does not.
*Source:* `sd_logger/__init__.py:944-962`.

**SDL-V17** — A warning shall be logged when `logger.task_log_buffer_size` is 0.
*Acceptance:* size 0 warns; size 768 does not.
*Source:* `sd_logger/__init__.py:964-972`.

**SDL-V18** — `esphome_logs.buffer_depth` shall be a power of two in [8, 256], default 32.
*Acceptance:* 8, 32, 256 are accepted; 24 and 100 rejected as not a power of two; 4 and 512 as out of range.
*Source:* `sd_logger/__init__.py:145-148`, `:511-533`.

**SDL-V19** — `recovery.power_cycle` shall default to whether `card_power_pin` is set, and
`power_cycle: true` without `card_power_pin` shall be rejected with a message explaining that a
remount alone does not clear a mid-write wedge, the in-band reset does, and power cycling adds a
power drop on top.
*Acceptance:* the default is true with a pin and false without; `true` without a pin is rejected;
`false` with or without a pin is accepted; the rejection names the in-band reset and optional power drop.
*Source:* `sd_logger/__init__.py:858-869` (HEAD).

**SDL-V20** — `recovery.initial_delay` and `max_delay` shall each be in [100 ms, 300 s] (defaults
1 s / 30 s), and `max_delay` shall not be below `initial_delay`.
*Acceptance:* 10 ms, 99 ms, 301 s, 10 min are rejected on either key; `max_delay` below
`initial_delay` is rejected, equal accepted.
*Source:* `sd_logger/__init__.py:539-555`, `:579`, `:581` (defaults), `:870-878`.

**SDL-V21** — A warning shall be logged when `format_if_mount_failed: true` and `recovery.enabled`,
saying that retries never format.
*Acceptance:* the warning contains "never formats"; it is absent without `format_if_mount_failed`
or with recovery off.
*Source:* `sd_logger/__init__.py:891-898`.

**SDL-V22** — A `collection:` block with `enabled` and `serve` both true shall require a `wifi:`
block; Ethernet does not satisfy it (final validate).
*Acceptance:* collection without `wifi:` is rejected; `enabled: false` or `serve: false` without
`wifi:` is accepted; re-enabling either fires the rule again.
*Source:* `sd_logger/__init__.py:975-1014`.

**SDL-V23** — `max_file_seconds` shall be optional with no default, and when present a whole number
of seconds in [1, 3600], given as a number, a numeric string or a duration; booleans, non-finite
values and sub-second precision shall be rejected, the last with a precision message, not a range one.
*Acceptance:* `60`, `'60'`, `60s`, `1h` are accepted; `0`, `3601`, `500ms`, `.inf`, `true` are
rejected; `1500ms` and `1.9` are rejected as sub-second.
*Source:* `sd_logger/__init__.py:228-323`, `:782`.

**SDL-V24** — `collection.retention_percent` shall be an integer strictly between 1 and 99 (2–98),
default 80.
*Acceptance:* 2, 50, 80, 98 are accepted; −1, 0, 1, 99, 100, 150 rejected.
*Source:* `sd_logger/__init__.py:602-634`, `:699-707`.

**SDL-V25** — With `collection` enabled and serving, `collection.port` (default 8080) shall differ
from the port of every `web_server` block, list form included (final validate).
*Acceptance:* a colliding port is rejected; distinct ports, no `web_server`, `enabled: false` or
`serve: false` are accepted.
*Source:* `sd_logger/__init__.py:1016-1029`.

**SDL-V26** — `collection.max_chunks` shall be an integer in [16, 2048], default 256; non-integer,
boolean, fractional and non-finite values shall be rejected.
*Acceptance:* 16 and 2048 are accepted, 15 and 2049 rejected; `256.5`, `true`, `inf`, `nan` rejected
as config errors.
*Source:* `sd_logger/__init__.py:649-697`, `:699-707`.

**SDL-V27** — `recovery.busy_timeout` and `max_busy_timeout` shall each be in [100 ms, 60 s],
defaults 2 s / 10 s.
*Acceptance:* 10 ms, 99 ms, 61 s, 5 min are rejected on either key.
*Source:* `sd_logger/__init__.py:557-572`, `:596-597` (defaults).

**SDL-V28** — `recovery.max_busy_timeout` shall not be below `busy_timeout`.
*Acceptance:* below is rejected, equal accepted.
*Source:* `sd_logger/__init__.py:880-889`.

**SDL-V29** — `confine_bytes` shall be optional and, when present, greater than zero, a multiple of
512 and in [1 MiB, 0xFFFFFFFF × 512].
*Acceptance:* 0, `-1MB`, `5TB` and a non-multiple of 512 are rejected; sizes above 32 GiB up to the
MBR limit are accepted.
*Source:* `sd_logger/__init__.py:198-225`.

**SDL-V30** *(new ID, uncited in code)* — No `spi:` bus shall use hardware SPI
(`interface_index`), because sd_logger drives SPI2 itself (final validate).
*Acceptance:* a hardware `spi:` bus is rejected with "interface: software"; a software bus is accepted.
*Source:* `sd_logger/__init__.py:1126-1139`.

**SDL-V31** *(new ID, uncited in code)* — With `vcc_monitor` configured, no `sensor:` of platform
`adc` shall be present (sd_logger claims `ADC_UNIT_1`) (final validate).
*Acceptance:* an ADC sensor with `vcc_monitor` is rejected; either one alone is accepted.
*Source:* `sd_logger/__init__.py:1140-1153`.

**SDL-V32** *(new ID, uncited in code)* — Codegen shall default
`CONFIG_WL_SECTOR_SIZE_512` to `y` and `CONFIG_WL_SECTOR_SIZE_4096` to `n` if
`esp32.framework.sdkconfig_options` names none of `CONFIG_WL_SECTOR_SIZE`,
`CONFIG_WL_SECTOR_SIZE_512` and `CONFIG_WL_SECTOR_SIZE_4096`. An explicit 4096-byte
choice shall warn about the FatFs heap cost.
*Acceptance:* any of the three keys suppresses both defaults. Selecting 4096
with either spelling warns about `FF_MAX_SS`.
*Source:* `sd_logger/__init__.py` (`_warn_wl_sector_size`, `to_code`).

**SDL-V36** — When `collection.serve` is true, codegen shall default
`CONFIG_ESP_WIFI_STATIC_RX_BUFFER_NUM` to 6, `CONFIG_ESP_WIFI_DYNAMIC_RX_BUFFER_NUM`
to 12, `CONFIG_ESP_WIFI_DYNAMIC_TX_BUFFER_NUM` to 18, and
`CONFIG_ESP_WIFI_IRAM_OPT`, `CONFIG_ESP_WIFI_RX_IRAM_OPT` and
`CONFIG_LWIP_IRAM_OPTIMIZATION` to `n` on all supported chips. Each explicit
key under `esp32.framework.sdkconfig_options` takes precedence independently.
*Acceptance:* serving applies all six defaults, including over WiFi component
defaults; a YAML override leaves the other five defaults in effect. With serving
off or collection absent, sd_logger applies none of the six.
*Source:* `sd_logger/__init__.py` (`to_code`).

**SDL-V33** *(new ID, uncited in code)* — `max_file_size` shall be in [64 KiB, 1 GiB] (default 16 MB,
`B`/`KB`/`MB` suffixes, finite); `recovery.max_attempts` shall be 0–1000 (0 = unlimited);
`can_ports` and `sources`, when present, shall be non-empty; unknown keys shall be rejected.
*Acceptance:* `1KB`, `.inf`, `max_attempts: 1001` and `can_ports: []` are rejected.
*Source:* `sd_logger/__init__.py:178-204`, `:774-776`, `:585`, `:791-798`.

**SDL-V34** *(new ID, uncited in code)* — The `sd_logger.log` action's `source` shall be 0–255 or a
label declared under `sources:` or `can_ports:`, resolved to its tag at codegen; an undeclared
label shall be rejected listing the declared ones.
*Acceptance:* a declared label resolves to its tag; an undeclared one is rejected.
*Source:* `sd_logger/__init__.py:1155-1168`, `:1370-1417`.

**SDL-V35** — `spi_trace_depth` shall be a power of two in [16, 512], default 16,
regardless of collection server configuration.
*Acceptance:* 16, 64 and 512 are accepted; 8 and 1024 are out of range; 24 is
rejected with "power of two".
*Source:* `sd_logger/__init__.py` (`_validate_spi_trace_depth`, `to_code`),
`sd_logger/sd_diagnostics.h`.

### 14.3 Crash-safe writing, recovery and the emergency close (SDL-W)

Layer A (§7) is the guarantee; Layer B is best-effort; Layers C and D keep a failed card from
staying failed. Source paths are `sd_logger/sd_logger.cpp` unless named.

**SDL-W-1** — The writer shall open each log file `O_WRONLY | O_CREAT | O_APPEND`, only ever append
to it, and hand `write()` whole 512-byte sectors in total per flush (the `#pad` header line aligns
the stream), with one exception: the final flush of `close_file_()`. A short write shall be retried
with the remainder until the file offset is sector-aligned again, so a retry's own length need not
be a multiple of 512.
*Acceptance:* each flush before the closing one hands `write()` whole sectors in total and leaves the
file offset on a sector boundary, a short write included; a full pass of records stays
sector-aligned end to end.
*Source:* `:1677`, `:2794-2874`; `sd_logger/log_format.h` (block buffer).
buffer, `#pad`).

**SDL-W-2** — The writer shall `fsync()` the open file when `sync_interval` has elapsed since the
last sync, checked once per writer pass. A pass drains at most the records and text lines queued at
its start, so a busy producer cannot postpone the check; the writer waits its 20 ms poll only when
nothing it can write is queued. Between syncs, steady logging flushes
whole sectors when eight (4 KiB) are pending or, at the end of a pass, when the oldest pending full
sector is older than 100 ms. Time spent filling the first sector does not count towards its age.
A line may cross the eight-sector boundary and leave a partial sector buffered. A full drop-marker
undo table defers new deltas until a flush frees space. Periodic sync still flushes every pending
whole sector before fsync. Rotation and emergency close use SDL-W-4 and SDL-W-19.
`sync_interval: 0s` syncs on every pass. sd_logger shall not enable `CONFIG_FATFS_IMMEDIATE_FSYNC`;
a user's `sdkconfig_options` that enables it is accepted without an error or a warning.
*Acceptance:* over a run of N × `sync_interval` with a steady producer, the writer issues N fsyncs
(± 1); a hard cut loses at most the records committed since the last fsync.
*Source:* `commit_line_`, `ensure_room_`, `flush_batch_if_due_`, `sync_file_`, and `writer_loop_`;
`sd_logger/__init__.py` sets no
`CONFIG_FATFS_IMMEDIATE_FSYNC` option.

**SDL-W-3** — The mount shall request `allocation_unit_size` 16 KB, which applies only when
sd_logger formats the card; files are not pre-allocated.
*Acceptance:* the mount configuration carries 16384; no `f_expand` or pre-allocation call exists.
*Source:* `:1070-1073`.

**SDL-W-4** — An orderly end of a file (rotation, shutdown, emergency) shall write the clock line
and `#close,<t>,<reason>`, flush all of the block, `fsync()`, `close()`, and only then mark the
chunk SEALED; an `fsync()` failure on that path or on a cadence sync shall go through
`enter_failed_()`.
*Acceptance:* a file ended by rotation, shutdown or sag ends in `#close` with `rotate`, `clean` or
`emergency`; a failing fsync leaves the chunk unsealed and the logger in the failed state.
*Source:* `:2264-2305`, `:2589-2610`, `:4162-4277`.

**SDL-W-5** — Before the first file of a boot opens, the boot shall seal each of the three newest
`.LOG` files that lacks a `#close` and has a complete line, as §6 F2c R1–R4 specify. A file with no
complete line is removed. A failing step logs one warning and logging continues.
*Acceptance:* the F2c host criteria: clean close untouched, power-cut tail sealed, torn line and NUL
tail dropped, idempotent on a second boot, each failing step named.
*Source:* `:2069-2160`; `sd_logger/torn_seal.h`.

**SDL-W-6** — Every discovery of an unusable file or card (write, fsync, rotate failure) shall go
through `enter_failed_()`, which sets `mounted_` false, closes the fd, counts the records still in
the block buffer into `write_lost` (frame records) and `write_lost_text` (captured log lines; meta
lines are not counted — `#drop`/`#gap` are replayed and the next header restates clock lines),
publishes `card_percent` as unknown (null; with retention on the next mount reads it, with
retention off it stays null until the first retention pass), resets the block, clears the chunk index, and then arms the
retry ladder, or with recovery off logs that logging stops for the run. For `CARD_FULL` with
retention off, it resets the recovery ladder, logs "card full (retention off)", and publishes
failure `card_full`. With retention on, SDL-W-24 applies. `records` counts frame
records formatted into the block, so it includes `write_lost`; `records - write_lost` reached
`write()`.
*Acceptance:* after an injected failure `mounted_` is false, `fd_` < 0, unflushed records are counted
before the block reset, and the next `loop()` raises the component warning, cleared on recovery.
*Source:* `:2307-2376`.

**SDL-W-7** — Classify `ENOSPC` from `write()` as `CARD_FULL` before applying the SPI command-count
rule. For other write failures, the logger shall stop recovery for the run (log one error,
`write_recovery_stopped`) when no SD command was issued during the call. When any command was
issued, it shall keep the ladder.
*Acceptance:* `ENOSPC` yields `CARD_FULL` at any command count. For other failures, 0 traced
commands yields `STOP_NO_BUS_TRAFFIC`, and 1 or more yields `RETRY_RECOVERY`.
*Source:* `:2353-2367`, `:2748-2775`, `:2794-2863`; `sd_logger/sd_diagnostics.h` (`classify_write_failure`).

**SDL-W-8** — A card that fails to mount, or mounts with no file openable, at boot shall not stop the
component or the buses: with recovery enabled the writer task shall start and the ladder be armed;
with recovery off logging shall stay disabled for the run. The boot mount alone may format, and
only with `format_if_mount_failed: true`.
*Acceptance:* boot with no card logs "SD card not available — retrying in 1000 ms, buses
unaffected" and a card inserted later is logged to without a reboot.
*Source:* `:584-620`.

**SDL-W-9** — While no file is writable, producers shall not fill the rings: `push_record()` and the
tap drain shall count each record into `card_dropped`, and the writer shall drain nothing.
*Acceptance:* with `mounted_` false a push returns false and leaves the ring empty, and queued tap
records are counted into `card_dropped`.
*Source:* `:2612-2626`, `:2668-2700`, `:4102-4106`.

**SDL-W-10** — The retry ladder shall wait `initial_delay` before the first attempt and double the
delay per failed attempt up to `max_delay`, compare deadlines by signed difference (millis-wrap
safe), stop after `max_attempts` attempts (0 = never), and restart from scratch after a success.
*Acceptance:* 1 s, 2 s, 4 s … 30 s, 30 s with the defaults; due exactly at the deadline, also across
the 2³² ms wrap; exhausted never due again.
*Source:* `recovery_policy.h:44-50`, `:89-127`.

**SDL-W-11** — Each recovery attempt shall unmount and free the bus; when `power_cycle` and
`card_power_pin`, drop card power for 150 ms and settle 10 ms; from the second attempt on, with
`in_band_reset`, run the in-band reset (an `ABORTED` reset skips the mount); mount with formatting
forbidden; rescan the sequence; open a fresh file.
*Acceptance:* attempt 1 is a plain remount, attempt 2 resets with the configured busy budget, and no
attempt formats whatever `format_if_mount_failed` says.
*Source:* `:107-112`, `:2507-2557`; `recovery_policy.h:70`.

**SDL-W-12** — The in-band reset shall run at 400 kHz on a raw SPI device with CS driven by hand and
run, in order: a busy wait with CS asserted, 80 clocks with CS deasserted, the Stop Tran token
`0xFD`, a busy wait, CMD12, a busy wait, CMD0 (retried) and CMD13. Each of the three busy waits gets
the attempt's whole `busy_timeout_ms` budget, so one attempt can wait up to three budgets; a card
still busy when the first wait ends is reported still busy and never receives the token. The reset
shall report outcome, step reached, busy times, CMD0 tries, R1 and the CMD13 status byte, and abort
when `dying_` is set (checked after the first two waits and between CMD0 tries).
*Acceptance:* a card in an open multi-block write reaches idle; an absent card is reported mute, not
busy; a card still busy at the budget is reported still busy and is sent no command; a set `dying_`
aborts mid-wait.
*Source:* `:116`, `:2411` (`aborted()` reads `dying_`), `:2427-2476`; `card_reset.h:37`,
`:134-158`, `:191-289` (waits at `:199`, `:230`, `:242`; still-busy return at `:205-212`).

**SDL-W-13** — The busy budget shall be `busy_timeout` for the first reset (attempt 2), double from
attempt 3 up to `max_busy_timeout`, apply to the final allowed attempt, and return to
`busy_timeout` after a success.
*Acceptance:* defaults give 2 s, 4 s, 8 s, 10 s for attempts 2–5; no overflow at a huge cap.
*Source:* `recovery_policy.h:61-73`, `:106-115`.

**SDL-W-14** — On an `ESP_ERR_TIMEOUT` card init, the logger shall probe the card (OCR power-up bit
and a real block read) and only if it proves usable mask bit 0 of the ACMD41 and CMD13 responses
for the life of that mount and retry once; otherwise the driver's error stands. `unmount_card_()`
disarms the mask.
*Acceptance:* a latched-but-working card mounts, logs again and reports `identification_degraded()`; an absent
card, one still powering up, or one that will not read is refused as before; no other response bit
changes.
*Source:* `:894-932`, `:1075`; `card_reset.h:317-404`.

**SDL-W-15** — A new file's header shall reset no loss baseline (ring, write, tap, text, card), so
the first marker pass in a recovered file states every loss accrued while no file was writable.
A `#drop` baseline is provisional until `write()` accepts the complete line. Discarding a RAM
block restores only unwritten deltas, including a marker split by a short write.
*Acceptance:* losses counted during an outage appear as `#drop` deltas in the first recovered file;
an ordinary rotation emits no marker.
*Source:* `:1741-1755`, `:2949-2994`, `:3074-3098`.

**SDL-W-16** — With `vcc_monitor`, a task at `SD_VCC_MONITOR_PRIORITY` shall sample the ADC every
5 ms and, after 2 samples below `threshold` with no good sample between them, log one warning with
the measured rail, the threshold and calibration state, call `request_emergency_close()` and end
itself (one-way). A failed read neither counts nor resets the run, and a read that keeps failing is
neither logged nor flagged (as-is, see D14).
*Acceptance:* a rail held below threshold for ≥ 10 ms ends the file in `#close,…,emergency`; a single
low sample does not.
*Source:* `:4279-4326`.

**SDL-W-17** — If the ADC, its channel or the monitor task cannot be set up, the logger shall log it,
keep logging without the emergency close, and keep the component warning raised. A read that fails
at run time is not covered (as-is, see D14).
*Acceptance:* a failed monitor task creation leaves `monitor_task_` null and the warning set, also
next to a healthy card.
*Source:* `:647-683`, `:4373`.

**SDL-W-18** — `request_emergency_close(reason)` shall only store the reason, set the atomic
`dying_` (release) and notify the writer; no filesystem work shall run in the caller's context.
*Acceptance:* one call produces exactly one writer notification and no card access.
*Source:* `sd_logger.h:288-292`.

**SDL-W-19** — On `dying_`, the writer shall leave a running drain before the next record, skip the
pass's housekeeping and run `emergency_close_()`: stop accepting records, add
the tap rings' remaining entries to `shutdown_lost`, close the collection gate, disable recovery,
and, only if a file is open, fsync its existing bytes before draining the record and text rings
— for the `emergency` reason under one 50 ms budget measured from before that sync, for any other
reason (`clean` from `on_shutdown()`) fully — then discard what is still queued, counted into
`ring_shutdown` / `text_shutdown`, write the drop markers and `close_file_(reason)` (including
`#close` and a final fsync); then unmount, drive `card_power_pin` low, stop the collection server
and end the writer task.
*Acceptance:* the first fsync precedes all ring pops and new writes; under any reason but `clean` neither ring
pops another entry at or after 50 ms, even if a VFS call overran the budget, and the discarded tail
appears as `#drop,…,ring_shutdown,<n>,<n>` / `#drop,…,text_shutdown,<n>,<n>` before
`#close,…,emergency`; a `clean` close drains both rings however slow the card is. The close marker
precedes the final fsync. An initial sync failure skips both drains and counts and logs the tail,
with no file to mark. With no file open nothing is drained; the tail is counted and logged. After a
sag the last file ends in `#close,…,emergency`, the card is unmounted and card power is off
(best-effort, requiring hold-up energy).
*Source:* `sd_logger/sd_logger.cpp:4162-4277`.

**SDL-W-20** — While `dying_` is set the writer shall not rotate, start a recovery attempt or run
retention, and card init shall not take the latched-idle path.
*Acceptance:* a sag at a rotation boundary leaves one closed file and no fresh one.
*Source:* `:894-932`, `:2576-2587`, `:3372-3388`, `:4102`.

**SDL-W-21** — `on_shutdown()` shall request the same close with reason `clean` without blocking the
main loop, and `teardown()` shall return true only once the writer has stopped.
*Acceptance:* after `on_shutdown()` the writer is notified and `teardown()` is false until the writer
reports stopped.
*Source:* `:4154-4158`.

**SDL-W-22** — The tap drain samples combined RX and TX occupancy per port before consuming
either ring. The record ring samples occupancy after each successful push. The getters expose
the highest observed counts since boot. The periodic statistics line (10 s on the Yellow SD
bench image) appends
`tap_hw=<max over ports> ring_hw=<records>` after the existing fields. With no tap, `tap_hw=0`.
*Source:* `GatewayPort::sample_log_tap_fill`, `tap_drain_loop_`, `push_record`, and `log_stats_`.

**SDL-W-23** — The tap drain shall outrank the writer, the writer shall share the ESPHome loop
priority (1), and collection httpd shall explicitly use priority 1, at most the writer priority.
*Source:* `espcars_task_priorities.h`, `start_writer_`, and `collection_server.cpp`.

**SDL-W-24** — With retention enabled, a writable mount shall reclaim indexed chunks until the
fill is below the retention threshold or no eligible victim remains. It shall keep the newest
indexed chunk for clock learning. On `ENOSPC` the writer shall discard a victim and retry the
same unwritten span, with retries bounded by the index count. After an unlink failure, victim
selection advances to the next eligible chunk in the same tier, within the index count.
If no victim can be reclaimed, the writer shall hold the buffered span and retry every 5 s.
While held, it shall fsync the open file at entry and on the sync cadence without flushing the
buffered span. `GET /sdlog/status` shall report `card_full_hold`, and the main loop shall raise the
component warning while the hold is active.
*Acceptance:* mount retention keeps the newest chunk; a successful reclaim retries the same
bytes. A held block stays buffered until a retry succeeds, with the hold flag clearing on exit
and emergency close syncing the open fd before unmount.
*Source:* `retention_at_mount_()`, `discard_retention_victim_()`, `flush_block_()`, and `writer_loop_()`.

**SDL-W-25** — The tap drain shall take a record from a tap ring only once the record ring has
accepted it. A full record ring ends the pass for all taps and counts nothing; the record stays in
its tap ring, so a tap record is lost only when both rings are full, in `tap_dropped`. The other
producers of the record ring still count their refusals in `dropped`. A tap ring's expiry clock
restarts only when the drain takes a record or finds the ring empty.
*Acceptance:* with the record ring full, any number of passes leave the queued tap records in place
and in order, and they all reach the record ring once it has room.
*Source:* `tap_drain_loop_`, `try_push_record_`; `can_gateway/gateway_core.h` `ObserveRing::peek`, `commit`.

### 14.4 Collection contract (SDL-COL)

The M6 contract is designed in [sdlog-collection-design.md](sdlog-collection-design.md) (§2 invariant,
§3 lifecycle, §6 backpressure, §7/§7a retention and `#gap`, §8 one mutator) and not restated here.
Stop-token wedge recovery is SDL-W-12/13; the latched idle bit SDL-W-14. Source paths are relative
to `components/sd_logger/`.

**SDL-COL-1** — The collection server shall open chunks read-only and grant a transfer only for a
SEALED chunk not already being served; the writer shall only append to the OPEN chunk.
*Acceptance:* the OPEN chunk can be neither marked serving nor confirmed; a SEALED chunk can be
served once at a time; OPEN and CONFIRMED chunks are refused.
*Source:* `collection_policy.h:494-500`, `collection_server.cpp:534-538`, `sd_logger.cpp:3861-3906`
(SEALED only at `:3786`, already serving refused at `:3802`).

**SDL-COL-2** — A chunk shall become SEALED only after its `#close` line and `fsync()` succeeded
(see SDL-W-4); a boot-sealed torn file shall be restated at its sealed size.
*Acceptance:* only the OPEN chunk can be sealed; a boot seal restates the index size.
*Source:* `sd_logger.cpp:2275-2304`; `collection_policy.h:401-433`.

**SDL-COL-3** — Every filesystem mutation (rename, unlink) shall run on the writer task; the httpd
task shall only post confirm intents into a queue the writer drains, and an intent from an older
mount generation or one pending across an unmount shall be dropped.
*Acceptance:* a confirm queued before a remount, or for a replaced card, leaves the chunk SEALED.
*Source:* `sd_logger.cpp:3453-3577`, `:3265-3451`, `:934-975`.

**SDL-COL-4** — The handler shall mark a SEALED chunk CONFIRMED when it queues the rename intent,
before any rename runs. The writer shall rename `L<seq>.LOG` to `L<seq>.UPL` and
re-apply CONFIRMED after a rename that succeeded or hit ENOENT; any other failed rename is counted
in `confirm_rename_failed` and leaves the chunk CONFIRMED with retention on (retention reclaims the
`.LOG`), or returns it to SEALED with retention off, so it is listed again and the next confirm
retries the rename. A confirm of the OPEN chunk shall be refused by the handler and dropped by the writer;
confirm shall be idempotent and never resurrect a discarded chunk.
*Acceptance:* POST confirm answers exactly 200; the chunk is listed `.UPL` after the next writer
pass; a second confirm changes nothing.
*Source:* `sd_logger.cpp:3918-3945` (CONFIRMED on enqueue at `:3943`), `:3453-3577` (rename at `:3541`); `collection_policy.h:434-449`.

**SDL-COL-5** — Above `retention_percent` card fill, checked every 5 s, retention shall delete the
oldest CONFIRMED chunk first, else the oldest SEALED one, never the OPEN chunk and never one being
served, choosing and reserving under one lock.
*Acceptance:* a served chunk is never unlinked under a live reader; with all chunks confirmed the
oldest goes first and no loss is billed.
*Source:* `sd_logger.cpp:136`, `:3372-3451`, `:4083-4090`; `collection_policy.h:535-612`.

**SDL-COL-6** — Only discarded SEALED chunks shall be billed as loss, and the marker pass shall emit
`#gap,<t>,<chunks>,<bytes>,<first_seq>,<last_seq>` only when that window moved, with the endpoints in
the order retention emptied them (§7a: a width, not a loss claim).
*Acceptance:* discarding a CONFIRMED chunk bills nothing; a confirm mid-run punctures the window
without widening the loss; a window across the seq wrap is not read as the whole card; a healthy
run has no `#gap`.
*Source:* `sd_logger.cpp:2996-3035`, `:3265-3350`; `collection_policy.h:563-640`; `log_format.h` (`format_gap`).

**SDL-COL-7** — The writer shall hold a taken `#gap` window until the bytes behind its line have
passed `write()`, fold it back into the next file if a failure discards the block first, and never
state a window whose line reached the card a second time.
*Acceptance:* a write failure right after the `#gap` commit restates the window once in the next
file; a failure after the line was written does not restate it.
*Source:* `sd_logger.cpp:2996-3035`, `:3058-3098`, `:2279-2288`.

**SDL-COL-8** — Between served blocks, while the card is mounted and record-ring fill is ≥ 50 %, the
handler shall sleep 5 ms, at most 8 times per block.
*Acceptance:* `dropped == 0` while a transfer runs at production load.
*Source:* `collection_server.cpp:419-433`, `:664-671`; `collection_server.h:81-87`.

**SDL-COL-9** — No transfer shall be granted while the card is down or after the unmount drain, the
unmount shall wait for in-flight readers, and the emergency close shall close the gate before the
unmount and stop the server only after the card is down.
*Acceptance:* every transfer is refused while the card is down; no grant follows the drain; a raw
transfer cancelled before its next card read reads nothing.
*Source:* `sd_logger.cpp:934-975`, `:3861-3875`, `:3918-3928`, `:4182-4204`.

**SDL-COL-10** — A file shall rotate when `max_file_size` or `max_file_seconds` is reached,
whichever first, checked per record with the writer pass's clock; an unset bound shall be
unbounded, not immediate.
*Acceptance:* rotation happens exactly at the size bound and exactly at the time bound.
*Source:* `sd_logger.cpp:2576-2587`; `collection_policy.h:309-320`.

### 14.5 Traceability

`tests/sd_logger/test_schema.py` runs `CONFIG_SCHEMA` (and the final validators) on a C6 / IDF 5.5.4
core (`tests/sd_logger/common.py`). `tests/host/test_glue_sd_logger.cpp` runs functions extracted
verbatim from `sd_logger.cpp` by `tests/host/extract_sd_logger_runtime.py` against fakes, among
them `push_record`, `pop_record_`, `enter_failed_`, `unmount_card_`, `close_file_`, `sync_file_`,
`flush_block_`, the `#gap` owing (`owe_gap_`, `retire_gap_if_durable_`, `drop_unflushed_gap_`),
`emergency_close_`, `monitor_loop_`, `try_recover_`, `maybe_rotate_`, `rotate_file_`,
`writer_loop_`, `drain_confirms_`, `collection_confirm`, `collection_begin_serve`, `on_shutdown`,
`request_emergency_close`, the header baselines, and three branches of `setup()`: the boot mount,
the writer-task start and the monitor start. The host also runs `scan_next_seq_` and the format
remount and restart paths. Fakes replace directory access, `mount_card_`, `open_next_file_`,
the card probe, and the in-band reset's `CardResetIo` adapter
with its 400 kHz raw SPI device (`run_card_reset_`, `aborted()` at `sd_logger.cpp:2347`). Status:
**covered** (the tests assert the acceptance criterion), **partial** (the GAP line names the rest),
**GAP (host|compile|bench)**.
The compile fixtures `tests/components/sd_logger/test.esp32-c5-idf.yaml`, `test.esp32-c6-idf.yaml`, `test-taponly…` and
`test-cantap…` prove that every key generates and compiles; they assert no behavior. sd_logger
bench items wait for an SD-capable board on rig v2 ([#75](https://github.com/kipp-ing/ESPCars/issues/75),
[#76](https://github.com/kipp-ing/ESPCars/issues/76)).

| ID | Test(s) | Status |
|---|---|---|
| SDL-V1 | `tests/sd_logger/test_schema.py::test_spi_pins_required`, `::test_v1_duplicate_spi_pins_rejected`, `::test_distinct_pins_accepted`, `::test_pins_are_resolved_to_numbers` | covered |
| SDL-V2 | `tests/sd_logger/test_schema.py::test_v2_clock_accepted`, `::test_v2_clock_out_of_range_rejected`, `::test_defaults`; `tests/hil/test_rig_v2.py::test_board_configs_keep_binding_power_pins_and_probe_order` | covered |
| SDL-V3 | `tests/sd_logger/test_schema.py::test_v3_adc_pin_accepted`, `::test_v3_adc_pin_off_adc1_rejected`, `::test_vcc_monitor_requires_threshold_and_divider`, `::test_vcc_monitor_absent_by_default`; `tests/sd_logger/test_schema.py::test_v3_adc_full_scale_bounds`, `::test_v3_adc_full_scale_default` | covered |
| SDL-V5 | `tests/sd_logger/test_schema.py::test_v5_buffer_depth_accepted`, `::test_v5_buffer_depth_not_power_of_two_rejected`, `::test_v5_buffer_depth_out_of_range_rejected`, `::test_defaults` | covered |
| SDL-V6 | `tests/sd_logger/test_schema.py::test_v6_sync_interval_overridable`, `::test_defaults`; `tests/sd_logger/test_schema.py::test_v6_negative_sync_interval_rejected`, `::test_v6_zero_and_long_interval_without_warning_as_is` (pins the documented behaviour, #194) | covered |
| SDL-V7 | `tests/sd_logger/test_schema.py::test_v7_can_ports_bare_ids_get_sequential_source_tags`, `::test_v7_can_ports_explicit_source`; `tests/sd_logger/test_schema.py::test_v7_can_ports_without_can_gateway_rejected` | covered |
| SDL-V8 | `tests/sd_logger/test_schema.py::test_v8_card_power_pin_must_differ`, `::test_v8_adc_pin_must_differ_from_spi`, `::test_distinct_pins_accepted` | covered |
| SDL-V9 | `tests/test_platform_limits.py::test_platform_rejected` (parametrized over `sd_logger`: ESP8266, ESP32-Arduino); `tests/sd_logger/test_schema.py::test_v9_variant_and_idf_floor` (ESP32-S3 variant, IDF 5.4) | covered |
| SDL-V11 | `tests/sd_logger/test_schema.py::test_v11_source_zero_rejected`, `::test_v11_duplicate_port_rejected`, `::test_v11_duplicate_source_tag_rejected`, `::test_v11_explicit_tag_colliding_with_a_default_rejected` | covered |
| SDL-V12 | `tests/sd_logger/test_schema.py::test_v12_tapped_port_needs_log_tap`, `::test_v12_accepts_ports_with_log_tap`, `::test_v12_noop_without_can_ports` | covered |
| SDL-V13 | `tests/sd_logger/test_schema.py::test_v13_can_port_label_defaults_to_the_interface_number`, `::test_v13_the_interface_number_follows_declaration_order_not_the_id`, `::test_v13_explicit_label_wins`, `::test_v13_an_explicit_label_that_collides_with_a_default_is_rejected`, `::test_v13_label_accepted`, `::test_v13_bad_label_rejected`, `::test_v13_duplicate_label_across_can_ports_rejected`, `::test_v13_duplicate_label_across_can_ports_and_sources_rejected`, `::test_v13_a_port_id_no_longer_has_to_be_a_usable_label`, `::test_label_trailing_newline_cannot_collide_after_sanitization` | covered |
| SDL-V14 | `tests/sd_logger/test_schema.py::test_v14_sources_accepted`, `::test_v14_tag_zero_is_allowed_for_a_declared_source`, `::test_v14_unknown_kind_rejected`, `::test_v14_kind_is_case_insensitive`, `::test_v14_tag_out_of_range_rejected`, `::test_v14_tag_colliding_with_a_can_port_rejected`, `::test_v14_duplicate_tag_within_sources_rejected`, `::test_source_table_rejects_256_entries`, `::test_source_table_accepts_255_entries` | covered |
| SDL-V15 | `tests/sd_logger/test_schema.py::test_v15_esphome_logs_requires_a_logger_block`, `::test_v15_accepts_a_config_with_a_logger`, `::test_v15_noop_without_esphome_logs` | covered |
| SDL-V16 | `tests/sd_logger/test_schema.py::test_v16_warns_when_the_logger_is_more_restrictive`, `::test_v16_quiet_when_the_logger_is_permissive_enough` | covered |
| SDL-V17 | `tests/sd_logger/test_schema.py::test_v17_warns_when_the_task_log_buffer_is_disabled`, `::test_v17_quiet_with_a_task_log_buffer` | covered |
| SDL-V18 | `tests/sd_logger/test_schema.py::test_v18_defaults`, `::test_v18_config_level_is_accepted`, `::test_v18_buffer_depth_accepted`, `::test_v18_buffer_depth_not_power_of_two_rejected`, `::test_v18_buffer_depth_out_of_range_rejected` | covered |
| SDL-V19 | `tests/sd_logger/test_schema.py::test_v19_power_cycle_defaults_on_with_a_card_power_pin`, `::test_v19_power_cycle_defaults_off_without_one`, `::test_v19_power_cycle_true_without_a_pin_rejected`, `::test_v19_power_cycle_can_be_declined_with_a_pin_present`, `::test_v19_power_cycle_false_without_a_pin_accepted` | covered |
| SDL-V20 | `tests/sd_logger/test_schema.py::test_v20_delays_accepted`, `::test_v20_delays_out_of_range_rejected`, `::test_v20_both_delays_are_range_checked`, `::test_v20_max_delay_below_initial_rejected`, `::test_v20_max_delay_equal_to_initial_accepted` | covered |
| SDL-V21 | `tests/sd_logger/test_schema.py::test_v21_warns_that_retries_never_format`, `::test_v21_quiet_without_format_if_mount_failed` | covered |
| SDL-V22 | `tests/sd_logger/test_schema.py::test_v22_collection_requires_wifi`, `::test_v22_accepts_a_config_with_wifi`, `::test_v22_noop_without_collection`, `::test_v22_disabled_collection_does_not_need_wifi`, `::test_v22_still_fires_when_the_block_is_re_enabled`, `::test_v22_serve_false_does_not_need_wifi`, `::test_v22_still_fires_when_serve_is_turned_back_on`, `::test_v22_ethernet_does_not_satisfy_the_wifi_requirement` | covered |
| SDL-V23 | `tests/sd_logger/test_schema.py::test_max_file_seconds_absent_by_default`, `::test_v23_max_file_seconds_accepted`, `::test_v23_max_file_seconds_accepts_the_string_form`, `::test_v23_max_file_seconds_out_of_range_rejected`, `::test_v23_max_file_seconds_sub_second_precision_rejected`, `::test_v23_max_file_seconds_non_finite_rejected`, `::test_v23_max_file_seconds_boolean_rejected`, `::test_v23_time_and_size_bounds_coexist` | covered |
| SDL-V24 | `tests/sd_logger/test_schema.py::test_v24_retention_percent_accepted`, `::test_v24_retention_percent_out_of_range_rejected`, `::test_collection_defaults` | covered |
| SDL-V25 | `tests/sd_logger/test_schema.py::test_v25_port_colliding_with_web_server_rejected`, `::test_v25_collision_with_the_web_server_default_port_rejected`, `::test_v25_distinct_ports_accepted`, `::test_v25_noop_without_web_server`, `::test_v25_noop_without_collection`, `::test_v25_disabled_collection_may_name_the_web_server_port`, `::test_v25_still_fires_when_the_block_is_re_enabled`, `::test_v25_serve_false_may_name_the_web_server_port`, `::test_v25_web_server_given_as_a_list_is_still_checked`, `::test_v25_web_server_list_without_a_collision_accepted` | covered |
| SDL-V26 | `tests/sd_logger/test_schema.py::test_v26_max_chunks_accepted`, `::test_v26_max_chunks_defaults_to_256`, `::test_v26_the_schema_default_matches_the_headers_own_fallback`, `::test_v26_max_chunks_out_of_range_rejected`, `::test_v26_max_chunks_accepts_the_string_form`, `::test_v26_max_chunks_non_integer_rejected`, `::test_v26_max_chunks_boolean_rejected`, `::test_v26_max_chunks_fractional_rejected`, `::test_v26_max_chunks_non_finite_rejected`, `::test_v26_nan_is_rejected_as_a_config_error`, `::test_v26_max_chunks_is_a_collection_key_not_a_top_level_one` | covered |
| SDL-V27 | `tests/sd_logger/test_schema.py::test_v27_busy_timeouts_accepted`, `::test_v27_busy_timeouts_out_of_range_rejected`, `::test_v27_both_budgets_are_range_checked` | covered |
| SDL-V28 | `tests/sd_logger/test_schema.py::test_v28_max_busy_below_initial_rejected`, `::test_v28_max_busy_equal_to_initial_accepted` | covered |
| SDL-V29 | `tests/sd_logger/test_schema.py::test_v29_confine_bytes_accepts_data_sizes`, `::test_v29_confine_bytes_rejects_zero_negative_and_absurd_sizes`, `::test_v29_confine_bytes_accepts_cards_above_32_gib`, `::test_v29_confine_bytes_must_be_a_sector_multiple`, `::test_size_nonfinite_is_invalid` | covered |
| SDL-V30 | `tests/sd_logger/test_schema.py::test_hardware_spi_bus_rejected`, `::test_software_spi_bus_accepted` | covered |
| SDL-V31 | `tests/sd_logger/test_schema.py::test_adc_sensor_with_vcc_monitor_rejected`, `::test_adc_sensor_without_vcc_monitor_accepted`, `::test_vcc_monitor_without_adc_sensor_accepted` | covered |
| SDL-V32 | `tests/sd_logger/test_schema.py::test_wl_sector_size_and_spi_trace_codegen`, `::test_wl_sector_size_4096_warns_about_ff_max_ss_4096`, `::test_wl_sector_size_without_explicit_4096_is_quiet` | covered |
| SDL-V36 | `tests/sd_logger/test_schema.py::test_v36_serving_wifi_heap_codegen` | covered |
| SDL-V33 | `tests/sd_logger/test_schema.py::test_max_file_size_units`, `::test_max_file_size_too_small_rejected`, `::test_size_nonfinite_is_invalid`, `::test_recovery_max_attempts_accepted`, `::test_recovery_max_attempts_out_of_range_rejected`, `::test_can_ports_empty_list_rejected`, `::test_sources_empty_list_rejected`, `::test_unknown_key_rejected`; `tests/sd_logger/test_schema.py::test_v33_max_file_size_ceiling` | covered |
| SDL-V34 | `tests/sd_logger/test_schema.py::test_action_source_accepts_a_declared_label`, `::test_action_source_rejects_an_undeclared_label` | covered |
| SDL-V35 | `tests/sd_logger/test_schema.py::test_defaults`, `::test_v35_spi_trace_depth_accepted`, `::test_v35_spi_trace_depth_rejected`, `::test_wl_sector_size_and_spi_trace_codegen` | covered |
| SDL-W-1 | `tests/host/test_log_format.cpp: the_block_buffer_only_ever_offers_whole_sectors`, `consuming_a_flush_keeps_the_sub_sector_remainder`, `a_full_pass_of_records_stays_sector_aligned_end_to_end`, `the_pad_line_puts_the_stream_on_a_sector_boundary`; `tests/sd_logger/test_collection_server.py::test_sdl_w1_only_closing_flush_can_write_partial_sectors`; `tests/host/test_glue_sd_logger.cpp: sdl_w1_open_append_and_sector_writes`, `sdl_w1_short_write_retries_the_remainder_to_a_sector_boundary` | covered |
| SDL-W-2 | `tests/host/test_glue_sd_logger.cpp: sdl_w2_writer_sync_cadence`, `sdl_w2_batch_waits_for_eight_sectors_and_carries_line_suffix`, `sdl_w2_batch_ages_from_first_full_sector`, `sdl_w2_sync_flushes_a_young_sector_and_keeps_partial_tail`; `tests/sd_logger/test_collection_server.py::test_sdl_w2_codegen_does_not_enable_immediate_fsync`; `tests/sd_logger/test_schema.py::test_v10_immediate_fsync_validates_as_is` (pins the documented behaviour, #194) | partial. **GAP (bench)**: a hard cut mid-run loses at most the records committed since the last fsync (FATFS power-loss behaviour; no host fake can show it). |
| SDL-W-3 | `tests/host/test_glue_sd_logger.cpp: sdl_w3_mount_allocation_unit_is_16k`; `tests/sd_logger/test_collection_server.py::test_sdl_w3_no_preallocation_as_is` (pins the documented behaviour, #194) | covered |
| SDL-W-4 | `tests/sd_logger/test_collection_server.py::test_fsync_failure_enters_the_single_failure_path_and_counts_buffered_records`; `tests/sd_logger/test_sdlog_reader.py::test_each_close_reason_is_read_back` (reader side); `tests/host/test_glue_sd_logger.cpp: sdl_w4_close_orders_flush_sync_close_seal`, `sdl_w4_sync_failure_never_seals`, `sdl_w4_rotation_through_maybe_rotate_seals_and_opens_successor` (rotation driven through `maybe_rotate_()` past the size and the time bound) | covered |
| SDL-W-5 | `tests/host/test_torn_seal.cpp: torn_seal_R1_R2_a_clean_close_is_never_written`, `torn_seal_R1_a_power_cut_between_lines_gets_a_close`, `torn_seal_R1_a_torn_last_line_is_dropped`, `torn_seal_R1_a_nul_padded_tail_is_dropped`, `torn_seal_R1_a_torn_close_line_is_replaced`, `torn_seal_R1_no_timed_line_seals_at_zero`, `torn_seal_R2_idempotent_a_second_boot_changes_nothing`, `torn_seal_R3_a_read_error_writes_nothing`, `torn_seal_R3_each_failing_step_is_named_and_the_next_boot_recovers` | partial. **GAP (bench)**: power-cut while logging, reboot, the fetched chunk ends `close recovered` (F2c R1 HIL). |
| SDL-W-6 | `tests/sd_logger/test_collection_server.py::test_fsync_failure_enters_the_single_failure_path_and_counts_buffered_records`; `tests/host/test_glue_sd_logger.cpp: sdc14_card_warning_on_loop_and_recovery`; `tests/host/test_log_format.cpp: unflushed_frame_records_survive_partial_write_accounting_until_their_line_finishes`; `tests/host/test_glue_sd_logger.cpp: sdl_w6_failure_accounts_before_reset_and_arms_ladder`, `sdl_w6_rotation_successor_open_failure_enters_failed`, `sdl_card_full_with_retention_off_stops_without_recovery` | covered |
| SDL-W-7 | `tests/host/test_write_failure_recovery.cpp: write_failure_without_spi_traffic_stops_recovery`, `write_failure_with_any_spi_traffic_keeps_the_ladder`, `write_failure_trace_summary_pins_the_failing_span`; `tests/host/test_glue_sd_logger.cpp: sdl_w7_no_bus_traffic_stops_configured_recovery`; `tests/host/test_write_failure_recovery.cpp: write_failure_enospc_takes_precedence_over_spi_traffic` | covered |
| SDL-W-8 | `tests/host/test_glue_sd_logger.cpp: sdl_w8_boot_without_card_arms_ladder_and_logs_once_a_card_appears` (extracted boot mount branch, then the writer's ladder with a faked mount); `sdc7_writer_creation_failure_releases_card` (writer creation failure, not the acceptance) | partial. **GAP (bench)**: boot with no card, insert a real one, logging starts without a reboot. |
| SDL-W-9 | `tests/host/test_glue_sd_logger.cpp: sdc7_writer_creation_failure_releases_card` (push refused, ring empty), `sdc10_tap_queues_expire_while_unmounted`, `sd_tap_ignores_switch`; `tests/host/test_glue_sd_logger.cpp: sdl_w9_unmounted_push_counts_one_and_writer_drains_nothing` | covered |
| SDL-W-10 | `tests/host/test_recovery_policy.cpp: recovery_default_constructed_is_disabled`, `recovery_configure_clamps_max_below_initial`, `recovery_arm_schedules_first_retry`, `recovery_due_is_exact_at_the_deadline`, `recovery_arm_while_waiting_does_not_restart_the_ladder`, `recovery_ladder_doubles_to_the_cap`, `recovery_ladder_does_not_overflow_at_a_huge_cap`, `recovery_unlimited_never_exhausts`, `recovery_budget_spends_exactly_max_attempts`, `recovery_exhausted_is_never_due_again`, `recovery_reset_clears_the_ladder_and_the_budget`, `recovery_deadline_across_the_millis_wrap`, `recovery_ladder_across_the_millis_wrap` | covered |
| SDL-W-11 | `tests/host/test_recovery_policy.cpp: recovery_first_attempt_remounts_without_resetting`, `recovery_second_attempt_resets_at_the_configured_budget`, `recovery_reset_can_be_turned_off_entirely`; `tests/host/test_glue_sd_logger.cpp: sdl_w11_recovery_never_formats_and_power_requires_both` | covered |
| SDL-W-12 | `tests/host/test_card_reset.cpp: card_reset_crc7_matches_the_spec_vectors`, `card_reset_clean_card_reaches_idle`, `card_reset_waits_out_a_busy_card`, `card_reset_needs_two_nonzero_bytes_to_call_a_card_ready`, `card_reset_ends_an_open_multi_block_write`, `card_reset_open_write_that_is_also_busy`, `card_reset_reports_still_busy_rather_than_dead`, `card_reset_absent_card_is_mute_not_busy`, `card_reset_card_that_answers_but_never_idles`, `card_reset_reports_the_status_byte`, `card_reset_aborts_mid_busy_wait` (each clause asserted at the `card_reset()` core with a fake `aborted()`) | partial. **GAP (compile/bench)**: the production adapter's `dying_` → `aborted()` wiring (`sd_logger.cpp:2347`) and the 400 kHz raw device with CS driven by hand. |
| SDL-W-13 | `tests/host/test_recovery_policy.cpp: recovery_second_attempt_resets_at_the_configured_budget`, `recovery_busy_budget_doubles_then_clamps`, `recovery_busy_budget_clamp_does_not_overflow`, `recovery_success_rearms_the_reset_ladder`, `recovery_exhausted_budget_stops_the_reset_ladder_too`, `recovery_final_attempt_gets_its_full_busy_budget` | covered |
| SDL-W-14 | `tests/host/test_card_reset.cpp: card_probe_ready_accepts_a_latched_but_working_card`, `card_probe_ready_refuses_a_card_still_powering_up`, `card_probe_ready_refuses_an_absent_card`, `card_probe_ready_refuses_a_card_that_answers_but_will_not_read`, `card_probe_ready_accepts_a_card_whose_sector_zero_is_not_a_boot_record`, `card_probe_ready_does_not_need_cmd8_to_recover_a_v1_card`; `tests/host/test_glue_sd_logger.cpp: sdl_w14_idle_override_preserves_every_other_response_bit`, `sdl_w14_latched_idle_retry_only_after_a_usable_probe` (the retry decision, with a scripted init) | partial. **GAP (bench)**: a latched card mounts and logs again. |
| SDL-W-15 | `tests/host/test_glue_sd_logger.cpp: sdc11_rotation_preserves_text_loss`, `sdl_w15_full_pending_drop_table_waits_for_sync`; `tests/sd_logger/test_collection_server.py::test_outage_marker_baselines_are_not_reset_by_a_new_file_header`; `tests/host/test_log_format.cpp: drop_marker_baseline_survives_a_simulated_outage`; `tests/host/test_glue_sd_logger.cpp: sdl_w15_all_loss_baselines_survive_header_as_is` (pins the documented behaviour, #194) | covered |
| SDL-W-16 | `tests/host/test_glue_sd_logger.cpp: sdl_w16_monitor_requires_two_consecutive_low_samples`, `sdl_w16_monitor_start_uses_sd_vcc_monitor_priority`; `sdl_w16_monitor_failed_read_breaks_the_low_streak_and_is_counted`, `sdl_w16_monitor_blind_after_failed_reads_warns_logs_once_and_recovers` (D14, fixed) | partial. **GAP (bench)**: a real sag ends the file in `#close,…,emergency` (needs hold-up, #86). |
| SDL-W-17 | `tests/host/test_glue_sd_logger.cpp: sdc12_monitor_task_creation_failure_visible`, `sdc12_monitor_warning_survives_healthy_card`; `tests/host/test_glue_sd_logger.cpp: sdl_w17_adc_initialization_failures_disable_monitor_visibly` | covered |
| SDL-W-18 | `tests/host/test_glue_sd_logger.cpp: sdc5_emergency_notifies_frozen_writer`, `sdc3_task_retirement_cannot_overlap_notification`; `tests/host/test_glue_sd_logger.cpp: sdl_w18_request_only_notifies_without_card_access` | covered |
| SDL-W-19 | `tests/host/test_glue_sd_logger.cpp: sdl_w19_emergency_orders_gate_drain_unmount_power`, `sdl_w19_emergency_syncs_before_a_bounded_ring_drain`, `sdl_w19_clean_close_drains_the_whole_ring_without_the_budget`, `sdl_w19_emergency_initial_sync_spends_the_shared_drain_budget`, `sdl_w19_emergency_initial_sync_failure_skips_the_drain`, `sdl_w19_writer_pass_leaves_the_drain_on_dying`, `sdl_card_full_syncs_at_entry_on_cadence_and_at_emergency_close` | partial. **GAP (bench)**: sag test with hold-up (#86). |
| SDL-W-20 | `tests/host/test_glue_sd_logger.cpp: sdl_w20_dying_blocks_rotation_retention_and_recovery`, `sdl_w20_dying_refuses_latched_idle_probe` | covered |
| SDL-W-21 | `tests/host/test_glue_sd_logger.cpp: sdc3_teardown_waits_for_close`; `tests/host/test_glue_sd_logger.cpp: sdl_w21_shutdown_requests_clean_without_blocking` | covered |
| SDL-W-22 | `tests/host/test_glue_sd_logger.cpp: sdl_stats_report_port_and_record_high_water_after_drain` | covered |
| SDL-W-23 | `tests/host/test_glue_sd_logger.cpp: sdl_writer_runs_at_loop_priority`; `tests/ci_custom/test_task_priorities.py` | covered for priority wiring |
| SDL-W-24 | `tests/host/test_glue_sd_logger.cpp: sdl_mount_discards_before_opening_the_first_log`, `sdl_mount_retention_keeps_newest_indexed_chunk`, `sdl_retention_skips_failed_unlink_within_tier`, `sdl_card_full_retries_same_block_after_discard`, `sdl_card_full_holds_final_rotation_flush_until_retention_cadence`, `sdl_card_full_syncs_at_entry_on_cadence_and_at_emergency_close`, `sdl_card_full_hold_updates_status_and_warning`; `tests/host/test_write_failure_recovery.cpp: card_full_action_requires_retention_and_an_available_victim_to_retry`; `tests/host/test_status_json.cpp: status_json_reports_active_card_full_hold`; `tests/sd_logger/test_collection_server.py::test_status_route_reads_card_full_hold_state_and_counters` | partial. **GAP (bench)**: full-card hold and resume on hardware. |
| SDL-W-25 | `tests/host/test_glue_sd_logger.cpp: sdl_tap_full_record_ring_keeps_records_until_the_writer_resumes`, `sdl_tap_both_rings_full_only_the_tap_ring_drops`, `sdl_tap_expiry_clock_refreshes_only_on_progress`; `tests/host/test_observe.cpp: observe_ring_peek_leaves_the_record_until_commit` | covered |
| SDL-COL-1 | `tests/host/test_collection_policy.cpp: collection_only_sealed_chunks_are_servable`, `collection_mark_serving_needs_a_tracked_non_open_chunk`, `collection_confirm_never_touches_the_open_chunk`, `collection_add_rejects_a_second_open_chunk`; `tests/host/test_glue_sd_logger.cpp: sdl_col9_production_gate_refuses_after_unmount` (production grant: SEALED once, OPEN and CONFIRMED refused) | covered |
| SDL-COL-2 | `tests/host/test_collection_policy.cpp: collection_seal_closes_the_open_chunk`, `collection_seal_refuses_anything_but_the_open_chunk`, `collection_restate_sealed_bytes_after_a_boot_seal`; `tests/host/test_glue_sd_logger.cpp: sdl_w4_close_orders_flush_sync_close_seal`, `sdl_w4_sync_failure_never_seals` | covered |
| SDL-COL-3 | `tests/host/test_glue_sd_logger.cpp: sdc2_remount_drops_overlapping_confirm`, `sdc2_old_generation_cannot_confirm_replacement_card`; `tests/host/test_collection_concurrency.cpp: sdlog_confirm_queue_models_the_freertos_semantics`, `sdlog_confirm_intents_survive_a_second_producer` | covered |
| SDL-COL-4 | `tests/host/test_collection_policy.cpp: collection_confirm_promotes_a_sealed_chunk`, `collection_confirm_is_idempotent`, `collection_confirm_of_a_discarded_seq_does_not_resurrect_it`; `tests/sd_logger/test_collection_server.py::test_a_successful_confirm_is_exactly_200_and_never_204`; puller side: `tests/sd_logger/test_collect.py::test_a_confirm_never_precedes_the_verified_bytes_on_disk`, `::test_the_wire_order_is_serve_then_confirm`; `tests/host/test_glue_sd_logger.cpp: sdl_col4_handler_confirms_on_enqueue_and_a_failed_rename_is_counted` (#194, #266 item 11) | covered |
| SDL-COL-5 | `tests/host/test_collection_policy.cpp: collection_retention_is_off_until_configured`, `collection_next_victim_arms_at_the_threshold_not_before`, `collection_next_victim_prefers_the_oldest_confirmed`, `collection_next_victim_takes_a_confirmed_chunk_newer_than_every_sealed_one`, `collection_next_victim_falls_back_to_the_oldest_sealed`, `collection_next_victim_is_never_the_open_chunk`, `collection_next_victim_skips_a_chunk_being_served`, `collection_next_victim_skips_a_served_chunk_in_the_sealed_fallback`, `collection_next_victim_across_the_seq_wrap`, `collection_every_chunk_confirmed_drains_oldest_first_and_costs_nothing`; `tests/host/test_collection_concurrency.cpp: sdlog_retention_never_unlinks_a_chunk_a_reader_holds` | covered |
| SDL-COL-6 | `tests/host/test_collection_policy.cpp: collection_discard_of_a_confirmed_chunk_is_not_a_gap`, `collection_discard_of_a_sealed_chunk_bills_the_gap`, `collection_every_chunk_sealed_over_threshold_is_billed_as_loss`, `collection_a_confirm_mid_run_punctures_the_window_without_widening_the_loss`, `collection_discard_window_spans_the_seq_wrap`, `collection_take_pending_discards_clears_the_window_but_not_the_totals`; `tests/host/test_log_format.cpp: the_gap_line_is_the_documented_shape`; `tests/sd_logger/test_sdlog_reader.py::test_a_punctured_window_never_claims_the_seqs_inside_it`, `::test_a_window_that_straddles_the_seq_wrap_is_not_the_whole_card`, `::test_a_healthy_run_carries_no_gap_markers` | covered |
| SDL-COL-7 | `tests/host/test_collection_policy.cpp: collection_clear_forgets_the_chunks_but_not_the_losses`; `tests/host/test_glue_sd_logger.cpp: sdl_col7_gap_restatement_depends_on_written_bytes` | covered |
| SDL-COL-8 | `tests/host/test_glue_sd_logger.cpp: sdl_col8_backpressure_threshold_and_sleep_budget` | partial. **GAP (bench)**: `dropped == 0` during a transfer at production load. |
| SDL-COL-9 | `tests/host/test_collection_concurrency.cpp: sdlog_serving_gate_refuses_every_transfer_while_the_card_is_down`, `sdlog_no_transfer_is_granted_after_the_unmount_drain`; `tests/host/test_glue_sd_logger.cpp: sdc1_reader_outlives_drain_deadline`, `sdc1_raw_transfer_cancels_before_next_card_read`; `tests/host/test_glue_sd_logger.cpp: sdl_w19_emergency_orders_gate_drain_unmount_power`, `sdl_col9_production_gate_refuses_after_unmount` | covered |
| SDL-COL-10 | `tests/host/test_collection_policy.cpp: collection_rotation_is_unbounded_until_configured`, `collection_rotates_exactly_at_the_size_bound`, `collection_rotates_exactly_at_the_time_bound`, `collection_either_bound_rotates`, `collection_a_zero_bound_is_unbounded_not_immediate`, `collection_time_bound_does_not_overflow_thirty_two_bits`; `tests/host/test_glue_sd_logger.cpp: sdl_w4_rotation_through_maybe_rotate_seals_and_opens_successor` (the per-record wiring: one below each bound nothing happens, at it the file rotates) | covered |
| S10 | Range GET reads from a 512-byte boundary into the aligned staging block and skips the preceding bytes. `tests/host/test_collection_policy.cpp: collection_odd_range_is_aligned_and_byte_exact` | Host covered. DMA allocation requires a bench check. |
| S11 | Each writer stall warning emits at most once per second and reports suppressed events on its next emission. `tests/host/test_glue_sd_logger.cpp: sd_stall_warning_reports_suppressed_events_after_one_second` | Host covered. |
| S12 | VCC sag logs use integer millivolts. `tests/host/test_glue_sd_logger.cpp: sdl_w16_monitor_requires_two_consecutive_low_samples` | Host covered. Stack usage on a real sag requires a bench check. |
| S13 | The HTTP staging block and writer stack use fixed storage. The writer seals and parks during format, then resumes on the same task. `tests/host/test_glue_sd_logger.cpp: sd_format_parks_and_resumes_the_same_static_writer`, `sd_failed_format_restarts_recovery` | Host covered. Format handoff and server retry under memory pressure require a bench check. |
| S14 | Record and text rings and the write block are sized at code generation. Stats use the component interval scheduler and server retry uses the loop start time. `tests/host/test_glue_sd_logger.cpp: sd_stats_registers_only_a_nonzero_interval`, `sdl_w2_writer_sync_cadence`, `sdl_w2_writer_pass_is_bounded_under_an_endless_producer`, `sdl_w2_writer_waits_on_a_backlog_it_cannot_write`, `tests/sd_logger/test_schema.py` | Stats scheduling, writer sync and validation covered. Firmware fixtures exercise generated storage and the format action. |
| S15 | Schema extraction exposes the existing primitive and gateway port types. Protocol bytes and rendered names retain their existing formats. `tests/sd_logger/test_schema.py::test_language_schema_validator_types`, `tests/host/test_card_reset.cpp: card_reset_crc7_matches_the_spec_vectors`, `tests/host/test_clock_basis.cpp`, `tests/host/test_status_json.cpp` | Host and schema validator coverage. |
| S16 | Index waits are checked every second. Each stalled acquisition increments `index_lock_stalls` and emits one warning. A timed-out HTTP acquisition returns 503 before sending the response. Writer updates and transfer cleanup wait until they acquire the lock. The debug freeze loop checks every writer poll period. `tests/host/test_glue_sd_logger.cpp: sd_index_stall_returns_busy_and_writer_keeps_waiting`, `sd_collection_snapshot_and_status_share_the_sealed_index`, `sd_debug_freeze_polls_for_shutdown_without_notification`, `tests/host/test_status_json.cpp` | Host covered with a contending thread. |
| S17 | Retry state precedes stale failure causes and each attempt starts with the cause cleared. The route table size is checked at compile time. `tests/host/test_glue_sd_logger.cpp: sd_retrying_clears_previous_scan_failure`, `sd_failed_format_restarts_recovery` | Host covered. |

### 14.6 Divergences and open questions

D1 and D14 remain items of [#86](https://github.com/kipp-ing/ESPCars/issues/86).
D2–D10 and D13 were closed by matching docs to code in
[#194](https://github.com/kipp-ing/ESPCars/issues/194); D11 and D12 were removed after the
software fixes in [#193](https://github.com/kipp-ing/ESPCars/issues/193) and
[#220](https://github.com/kipp-ing/ESPCars/issues/220). Numbers are not reused.
None is TX-safety-relevant: sd_logger transmits on no bus.

**Data loss.** The two remaining items can lose logged data: **D1** (a mis-set threshold
stops logging ~10 ms after boot) and **D14** (repeated ADC read failures leave the emergency
close silently off). Both are tracked in #86.

- **D1 (V4).** §8 V4 (`docs/sd_logger-spec.md:1066-1067`) requires `threshold` and `divider` to be
  consistent with the ADC full scale; no validator exists (`sd_logger/__init__.py:733-755`). A
  threshold above `divider × adc_full_scale` reads every sample below it, so the monitor trips
  ~10 ms after boot and logging stops for the run (`sd_logger.cpp:4147-4166`). §8's "Honest status"
  (`docs/sd_logger-spec.md:1161-1162`) lists V4 as not implemented. Pinned by
  `tests/sd_logger/test_schema.py::test_v4_inconsistent_threshold_validates_as_is`. **Data loss**;
  tracked in [#86](https://github.com/kipp-ing/ESPCars/issues/86).
- **D14 (monitor read failures) — fixed (#266 item 9).** A failed `adc_oneshot_read()` is no
  sample: it never counts as low and it breaks a low streak (`VCC_TRIP_SAMPLES` means consecutive
  measured samples). Every failed read is counted in `vcc_read_failures` (`/sdlog/status`, stats
  line); `VCC_READ_FAIL_LIMIT` (4) failures in a row raise the component warning and log one `W`
  line per boot until a read succeeds. Pinned by `sdl_w16_monitor_failed_read_breaks_the_low_streak_and_is_counted`
  and `sdl_w16_monitor_blind_after_failed_reads_warns_logs_once_and_recovers`.

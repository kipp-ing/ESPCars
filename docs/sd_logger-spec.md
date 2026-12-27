# sd_logger — SD-card bus datalogger (component spec)

The contract of `components/sd_logger/`: capture CAN frames (via `can_gateway`), tagged user records and
ESPHome's own log to an SD card on the ESP32-C5 or ESP32-C6, without disturbing bus timing. This document
describes the code as it is. Keys, YAML and how to use them are in the
[user guide](sd_logger-user-guide.md); the wall clock in [sd_logger-clock-spec.md](sd_logger-clock-spec.md);
collection over WiFi in [sdlog-collection-design.md](sdlog-collection-design.md) and
[sdlog-phase-b-wire-contract.md](sdlog-phase-b-wire-contract.md); reader, puller, fleet and decode tools in
`docs/sdlog-*-spec.md`.

How to read it:

- Numbered requirements are the contract: `SDL-V<n>` (configuration, §8), `SDL-W-<n>` (writing, recovery,
  emergency close, §7), `SDL-COL-<n>` (collection, §9), `SDL-E-<n>` (entities, §9a), and `I<n>`/`R<n>` inside the file format (§6). Each
  is one *shall* rule, then *Acceptance* and *Source* (file and symbol, never lines). §10 maps each to its tests.
- `G`, `C2`, `H`, `S`, `D` and `F` items are design statements that code comments cite by number.
- Older comments name milestones: M1 is the first format (`.CSV` files), M5 is format v1, M6 is collection.
- §11 lists what is open, including where the code deviates from a requirement.

## 1. Goal & scope

- **G1** Persist the logged CAN and LIN traffic with **zero effect on CAN forwarding timing and LIN schedule
  timing**, on a single core.
- **G2** The logger **never transmits** on any vehicle bus. It is a pure sink; the `can_gateway` tap observes.
- **G3** Survive power loss with at most the records since the last sync lost (SDL-W-2), and try a clean
  file close when the supply sags (§7).
- **G4** Safe as an external component: no edit to esphome core; defines and sizes come from codegen; IDF
  components are pulled in with `include_builtin_idf_component(...)`.

Out of scope: decoding on the device (raw frames only) and an on-device web UI.

## 2. Why the buses are not disturbed

Neither bus's wire timing lives in the ESPHome main loop: CAN forwarding runs in the TWAI RX ISR, LIN in its
own task (`LIN_UART_EVT_PRIORITY`). Card latency can therefore reach only the writer task and its peers at
loop priority. Two rules follow:

- **C2a** Log to SD over the external SPI, **never to internal flash** (LittleFS, NVS). A flash write disables
  the flash cache and would endanger the gateway's ISR path; SDSPI does not.
- **C2b** Capture into RAM off the hot paths, and let one dedicated writer task touch the card. Never write to
  the card from a component `loop()` or a YAML lambda; that turns card latency into main-loop jitter.

## 3. Hardware constraints

- **H1 — SPI mode only.** The C6 has no SDMMC host. The card runs as SDSPI (1 bit) on SPI2, capped at
  `SDMMC_FREQ_DEFAULT` = 20 MHz. The card is not the throughput limit; CPU time per record is (F1g).
- **H2 — Settle delay.** `spi_bus_initialize()` runs before the mount, with a few ms between the two;
  without the delay the C6 does not initialise the card reliably on every boot.
- **H3 — Pins.** SDSPI needs four GPIO (MOSI, MISO, SCK, CS), plus 3V3 and GND.
- **H4 — VCC sensing** needs a free ADC1 pin behind a divider: GPIO0–6 on the C6, GPIO1–6 on the C5.
- **H5 — Card power switch: optional and not needed.** With a high-side switch on the card supply,
  `card_power_pin` drives it. A pin without a switch does nothing. A switch alone does not power the card down
  either: the card back-powers through its I/O clamp diodes unless all four bus lines are low. Both known
  wedges are cleared in software (§7 Layers C and D).
- **H6 — Hold-up energy: required for the emergency close.** The supply must outlast one in-flight write, a
  sync, the 50 ms drain budget, one worst-case write, the flush, a sync and the close:
  `½·C·(V0² − Vmin²) ≥ P · (sum of those times)`, with P the 3V3 load. A series diode keeps the capacitor from
  feeding the input rail. Firmware cannot replace this; the adapter board has none
  ([#86](https://github.com/kipp-ing/ESPCars/issues/86)).

## 4. Input sources

| # | Source | Path |
|---|---|---|
| **S1** | the `sd_logger.log` action, from any automation | `log_frame()` → `push_record()`. LIN uses it today, from `linbus` `on_frame:`. That trigger fires on the main loop and coalesces fast frames, so a LIN log fed this way is lossy |
| **S2** | the `can_gateway` tap (`can_ports:` plus `log_tap: true`) | per port one RX and one TX `ObserveRing`, filled in the ISR with the timestamp taken at capture; the `sdlog_tap` task moves the records into the record ring. Forwarded, filtered and shed frames are all captured |
| **S3** | native `linbus` tap | not built; it would hook `LinProtocolHandler::on_data`, the only place where PID parity and checksum mode are still known |
| **S4** | ESPHome's own log (`esphome_logs:`) | logger callback → text ring (§4a, D9) |
| **S5** | `isotp` messages | not built; the type letter `I` is reserved |

The producer stamps a 1-byte tag. The writer resolves it to a type letter and a label through the table built
at codegen, and every file states the table in `#src` lines. An unmapped tag is written as kind `U`.

### 4a. Capturing ESPHome's log

Each of these fails silently when missed:

- `Logger::add_log_callback()` compiles to a no-op unless codegen calls `request_log_listener()`.
- `message` is the fully formatted line in the logger's shared buffer. It is copied at once, never kept by
  pointer; the ANSI codes and the prefix up to the first `]: ` are stripped.
- Callbacks fire on the main loop only. Other tasks' messages are replayed there, but bypass listeners with
  `task_log_buffer_size: 0` (SDL-V17).
- The capture path never logs: the logger drops recursive calls. Failures move a counter.
- `logger.level` filters first (SDL-V16).

## 5. Data path & buffering

```
 TWAI ISR ──▶ tap ring (per port: RX, TX) ──▶ sdlog_tap (prio 7, every 5 ms) ──┐
 sd_logger.log action, lambdas ────────────────────────────────────────────────┼─▶ record ring ─┐
 ESPHome log callback ──▶ text ring ───────────────────────────────────────────┼────────────────┤
                                                                  sdlog_wr (prio 1) ◀───────────┘
                                                       block buffer ▶ write() ▶ fsync() per sync_interval
```

Priorities are SDL-W-23. The tap drain never makes a filesystem call, so a busy card cannot stop it.

- **D1 — Record:** 20 bytes, `log_record.h` `LogRecord`: `t_us` (uint32), `id`, `source` tag, `flags`, `len`
  (0–8), `data[8]`. Every byte is ISR budget, so names stay out of it.
- **D2 — Rings:** the tap rings are lock-free, single producer (ISR) and single consumer (`sdlog_tap`), owned by
  `can_gateway`. The record ring has several task producers and takes a short critical section; it is not for
  ISRs. With guaranteed PSRAM it lives there, otherwise in static internal RAM; it costs
  `buffer_depth × 20 B`. The text ring and block buffer are static.
- **D3 — Sizing.** With `R` = records/s from all sources, `R_tap` = records/s into one tap ring (one port, one
  direction) and `T_stall` = the longest card stall to survive:

  | ring | rule |
  |---|---|
  | record ring, no transfer running | `buffer_depth ≥ R · T_stall` |
  | record ring, with collection | `buffer_depth ≥ 2 · R · T_stall`: a transfer is throttled only from 50 % fill (SDL-COL-8), so half the ring is the reserve |
  | tap ring (`log_tap_queue_depth`) | `depth ≥ R_tap · T_drain`, `T_drain` = the 5 ms poll plus preemption. Behind a full record ring it adds `depth / R_tap` |

  Card stalls of 150–240 ms are normal during a WiFi pull (measured on the C5). At R = 8000/s (two ports at
  4000 frames/s) that needs `2 · 8000 · 0.24 = 3840`, so 4096 is the minimum and 8192, the default with guaranteed PSRAM, leaves a
  factor of two. The default without it, 2048, holds this reserve only up to R ≈ 4200/s. At boot a single stall of 700–1000 ms occurs;
  the rule does not cover it.
- **D4 — Overflow: drop the newest, never block the producer, count it, and say so in the file.** The counters
  stay separate because each names a different fault, and each has its `#drop` marker (F1d):

  | counter | marker | counted when | what to change |
  |---|---|---|---|
  | `dropped` | `ring` | a producer other than the tap drain finds the record ring full | `buffer_depth`, or the record rate |
  | `tap_dropped` | `tap:<label>` | the ISR finds a tap ring full, on its own or behind a full record ring (SDL-W-25) | `buffer_depth` first, then `log_tap_queue_depth` |
  | `text_dropped` | `text` | the text ring is full | `esphome_logs.buffer_depth` |
  | `card_dropped` | `card` | there is no writable file, or a queue expired (D8) | the card |
  | `write_lost` | `write` | a formatted record was still in the block buffer when the file failed (SDL-W-6) | the card |
  | shutdown losses | `ring_shutdown`, `text_shutdown`, `tap_shutdown:<label>` | still queued at the closing of the log (SDL-W-19) | — |
- **D5 — Tasks:** the writer shares the main loop's priority, so the loop keeps running while SDSPI
  busy-polls. The tap drain outranks the writer.
- **D6 — Block buffer:** the writer formats straight into a 4 KiB batch plus one line of headroom and writes
  whole sectors (SDL-W-1, SDL-W-2), so FATFS never does a read-modify-write on a partial sector. No stdio and
  **no `snprintf` per record**: format parsing per field was the largest CPU cost.
- **D7 — Sync cadence:** SDL-W-2. `CONFIG_FATFS_IMMEDIATE_FSYNC` stays off: it forces a card operation per write.
- **D8 — Time reconstruction.** Records carry 32 bits of `esp_timer` µs, which wrap after about 71 min. The
  writer samples the 64-bit clock **at each pop** and restores the full value from a *signed* difference:

  ```c
  int32_t age = (int32_t) ((uint32_t) now64 - t32);   // + = older than the sample
  int64_t full = (int64_t) now64 - age;               // clamped at 0
  ```

  Signed, because a producer can stamp a record after the sample; an unsigned form or a wrap counter puts
  such a record far off. Exact within ±2³¹ µs (about 36 min). A nonempty queue whose consumer makes no
  progress for 10 min is therefore discarded, counted in `card_dropped` and logged as a warning. This measures
  consumer inactivity, not the age of a record; any pop, or an empty queue, restarts the clock.
- **D9 — Text ring:** 192-byte slots (`TextRecord`), at most 24 characters of tag; a longer message is cut and
  marked `~`. One log line stays one file line.

## 6. File format & rotation

Write format **v2**. `script/sdlog.py` is the reader and refuses a version it does not know.

- **F1 — One file, typed lines.** Records, the action and ESPHome's log share one file, so there is one sync
  cadence and one power-loss story. Every line is comma-separated, unquoted, ends in LF and starts with its
  type; only the last field may contain a comma.

  ```
  #sdlog,2,7,@64960,2026.7.0
  #ident,id=logger-bench,mac=…,date=…,clock=…,…
  #src,C,C1,1,can_gateway,500000
  #src,L,lin,5,action,-
  #types,C=can,L=lin,U=user,I=isotp,X=esphome-log,#=meta
  #flags,x=extended,r=rtr,t=tx,s=shed,~=truncated,none=absent
  #layout,…
  #pad,<spaces to the next 512-byte boundary>
  C1x,@64AB9,1A2,0011223344556677
  C1xs,2B,1A2,0011223344556677
  XI,72,sd_logger,records=4120 dropped=0 bytes=198112
  L5,6C,3C,55AA0000000000FF
  #drop,@65132,ring,17,17
  #close,@F3ED0,emergency
  ```

- **F1a — Record lines:** `<K><tag><flags>,<t>,<id>,<data>`

  | field | meaning |
  |---|---|
  | `K` | `C` CAN, `L` LIN, `U` user or unmapped (`I` reserved) |
  | `tag` | the source tag, hex; `#src` maps it to a label |
  | `flags` | F1b; nothing at all when none |
  | `t` | the stamp column (F1h) |
  | `id` | hex, no leading zeros |
  | `data` | two hex digits per byte, in wire order, never decoded; empty for a zero-length frame |

  Every number on a record or text line is **uppercase hex** without `0x` or padding: decimal costs a division
  per digit on the hot path. The first token splits without a separator because tag digits are uppercase hex
  and flag letters are lowercase or `~`. **A new flag letter must never be a hex digit.** There is no `dlc`
  field: it is `len(data)/2`. A remote frame carries its requested length as that many `00` bytes, which a
  reader must not treat as data.
- **F1b — Flags** (`REC_FLAG_*`, `log_record.h`): `x` extended, `r` remote, `t` sent by this device, `s` shed
  (on the wire but not forwarded), `~` truncated. Bits 4–6 are reserved for LIN errors. The gateway's
  `TAP_FLAG_*` bits differ, so `tap_translate.h` converts field by field, never by copy.
- **F1c — Text lines:** `X<L>,<t>,<tag>,<message>`, with `L` one of `E W I C D V`. `message` is the last field, so
  its commas stay. The stamp shares one chain with the record lines (F1h).
- **F1d — Meta lines** start with `#`:

  | line | when |
  |---|---|
  | `#sdlog,<fmtver>,<seq>,<t_us>,<esphome_ver>` | file open |
  | `#src,<K>,<label>,<tag>,<origin>,<detail>` | file open, one per declared source; `detail` is the bit rate for a `can_gateway` port, else `-` |
  | `#ident,id=…,mac=…,date=…,clock=…,build=…,elf=…,cfg=…[,project=…][,card=…]` | file open, **always**, directly after `#sdlog`; which device, which build, when (F1j) |
  | `#origin,<string>` | file open, once when `origin:` is configured; free-text label |
  | `#utc,<boot_us_anchor_hex>,<utc_us_hex>` | file open after a time sync, and immediately on each later sync; boot-to-UTC correspondence |
  | `#clock,@<t>,<utc_us_hex>,<basis>,<src>[,<detail>]` | file open, every 32 KiB / 10 s, after each sync, before `#close`; the wall clock and what it is worth — see [`sd_logger-clock-spec.md`](sd_logger-clock-spec.md) |
  | `#types,…` / `#flags,…` / `#layout,…` | file open — the legend, so a card found on a bench is self-describing |
  | `#pad,<spaces>` | file open — pads the header block to a 512-byte boundary, so later writes stay sector-aligned (D6) |
  | `#drop,<t_us>,<what>,<delta>,<total>` | only when a drop counter moves (D4); `what` ∈ `ring` \| `tap:<label>` \| `text` \| `card` \| `write` \| `ring_shutdown` \| `text_shutdown` \| `tap_shutdown:<label>` |
  | `#gap,<t_us>,<chunks>,<bytes>,<first_seq>,<last_seq>` | retention deleted uncollected chunks (SDL-COL-6) |
  | `#rotate,<t_us>,<next-file>` | immediately before rotation |
  | `#close,<t_us>,<reason>` | last line of a file; `clean`, `rotate`, `emergency`, `debug_freeze`, `confine-format`, a caller's own reason, or `recovered`, which the next boot writes for a torn file (F2c) |

  Times are absolute, written `@<hex µs>`, and stand **outside** the step chain of F1h, so a reader may skip
  any meta line. `#utc` carries two bare hex values:
  `record_utc = utc_us + (record_boot_us − boot_us_anchor)`. `#src`'s tag is hex, like the token it explains;
  every other number on a meta line is decimal. `#drop` and `#gap` appear only when their counter moved.
  **A file without `#close` was cut by a power loss.**
- **F1e — Escaping.** In tags, messages and strings: `\`→`\\`, LF→`\n`, CR→`\r`, TAB→`\t`, other bytes below
  0x20 and 0x7F→`\xNN`; bytes from 0x80 pass, so UTF-8 survives. A comma in a tag becomes `_`. A line is at most
  `SD_LOG_MAX_LINE` (512) bytes, cut with a trailing `~`. **The formatter never emits a newline except the line
  terminator**; that is what limits a torn file's damage to its last line.
- **F1f — The file is not strictly time-sorted.** One pass writes the queued records, then the queued log
  lines. The skew is bounded by the tap drain's delay (5 ms, longer while the record ring is full) plus one
  writer pass. Every stream line carries its time; sort on read-out.
- **F1g — Byte and CPU budget.** An unflagged 8-byte CAN record costs about 30 bytes with a step stamp. CPU
  time per record is the limit, not the card: on the C6 the v1 formatter ran clean to about 8460 records/s and
  saturated at about 9300 (the earlier `snprintf` one at 5300–5700); v2 costs less per record. Keep
  self-description in the header, where it is paid once per file, and out of the record lines.
- **F1h — The stamp column** is `@<µs>`, an absolute **anchor**, or a bare `<µs>`, a **step** from the previous
  record or text line of the same file. Both are hex. The writer anchors on:

  | case | why |
  |---|---|
  | the first stream line of every file | files are served and deleted one by one |
  | a line older than the one before it | routine (F1f); an unsigned step would underflow |
  | a gap over `SD_LOG_RESYNC_US` (1 s) | a step would be no shorter |
  | `SD_LOG_ANCHOR_EVERY` (256) steps since the last anchor | bounds what one damaged stamp can shift |

  Steps use the 64-bit time of D8, so the 32-bit wrap never reaches the chain. The chain advances only when a
  line was really written; otherwise every later time in the file would be silently wrong.
- **F1i — Reading back.** `script/sdlog.py check` validates a file and reports `#drop`, `#gap` and a missing
  `#close`; `extract` resolves the chain into a CSV with absolute decimal µs, label, flags and `dlc`. A plain
  `grep '^C1'` selects one source, `grep '^C[0-9A-F]*s'` the shed frames; line tools cannot recover times.
- **F1j — `#ident`: every file names its device, build and date.** A file name is not an identity: `seq` is per
  card and restarts on a fresh one. Example (fictional values):

  ```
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

  `date` and `clock` are one statement: with `est/…` the date is a lower bound, with `drift/sleep` it may be
  minutes off. A later sync does not restate it; `#clock` does. The line is `key=value`: keys may be added, an
  existing key never changes meaning, and readers skip keys they do not know.

  | ID | requirement | test |
  |---|---|---|
  | I1 | Every file the writer opens — the first after boot (a wake from deep sleep is a boot), every rotation, every file after a recovery remount — carries exactly one `#ident` line, directly after `#sdlog`. It does not depend on config: `id`, `mac`, `date`, `clock`, `build`, `elf` and `cfg` are always there (`-`/`none` when unknown). | host: `ident_*` golden lines; source test `tests/sd_logger/test_ident.py` (the header writer emits it unconditionally, right after `#sdlog`); HIL: `sdlog.py check` on a card after a boot, a rotation and a deep-sleep wake shows an `ident` line for every file |
  | I2 | Field order and spelling exactly as in the table; the untrusted strings (`id`, `project`) go through the F1e escape pass with `,`→`_`; an over-long line is cut with `~` like every other line and stays terminated. `mac` is the six-byte MAC-48 and equals `Local MAC`; `elf` has 16 digits. | host: golden lines, escaping, truncation, `ident_i2_mac_is_the_six_byte_mac_48`, `ident_i2_elf_is_sixteen_digits_of_the_binary_digest`; source test: the MAC and digest sources (`test_ident.py`); HIL (with I1): `dump_config`'s `ident: mac=` equals the WiFi `Local MAC` |
  | I3 | `date`/`clock` are the header's `#clock` statement at file-open time, rounded down to whole seconds; `est` stays `est`. No statement → `date=-,clock=none`. | host: a golden line per basis; epoch, leap-day and year-end dates |
  | I4 | Cheap: MAC, ELF digest, config hash, build time and project are captured once in `setup()`, the CID once per mount; the line is built without heap and without `snprintf`. | review; `script/test_build_components.py compile` of the sd_logger fixtures |
  | I5 | Readers: `parse_file` exposes it (`Report.idents`) and `sdlog.py check` prints it (`ident` line); a file without `#ident` reads exactly as before; unknown keys are kept, not refused; a field without `=` is a malformed line. | `tests/sd_logger/test_sdlog_reader.py` |

- **F2 — Files and rotation.** Files are `L<7-digit seq>.LOG`, an 8.3 name that works without FatFs long names.
  A new file starts at each boot and at the bounds of SDL-COL-10. The boot scan continues after the highest
  `L#######` number on the card, counting `.LOG`, `.UPL` and the old `.CSV`; the card's directory is the only
  truth, because a stored counter lies when a card is moved or wiped.
- **F2a — An incomplete scan aborts the mount.** FatFs directory open, read or close errors unmount
  the card before any append and record `scan_failed`. VFS unlink, rename and torn-tail repair still
  require `CONFIG_VFS_SUPPORT_DIR`. A failed `confine_format` records `format_failed`
  unless `scan_failed` is already recorded. While unmounted, `recovery_state` reports the first that applies:
  `stopped_no_bus_traffic`, `exhausted`, `retrying`, the current failure reason, `idle`, `off`.
- **F2b — Sequence exhaustion is not handled.** After `L9999999.LOG` names grow beyond 8.3.
- **F2c — The next boot seals a torn file.** A power cut is the normal end of a run in a car and leaves a file
  without `#close`. A collector must refuse such a file, so unsealed it would never be collected or reclaimed.

  | ID | requirement | test |
  |---|---|---|
  | R1 | Before the first file of this boot opens, every `.LOG` among the boot read's files (C5: the 3 newest, the same single read, no second pass) whose last line is not `#close` and that has at least one complete line is sealed: truncate it to just after its last `\n` (drops the torn line, F1e), append `#close,@<t>,recovered\n` and fsync. `t` = the newest `@`-timed line kept (C4's projection), `@0` if there is none. Only then is the file served: the boot scan's index entry is restated to the sealed size, and at setup the collection server has not started yet. | host: tail classifier + seal line — clean close, power-cut tail, torn line, NUL tail, no timed line; HIL: power-cut the board while logging, reboot, `sdlog.py check` on the fetched chunk shows `close recovered` and the fleet pass is `ok` |
  | R2 | A file whose last line is `#close` is never written; a `.UPL` never. Running the boot twice changes nothing (the second boot finds `#close`). | host: idempotence |
  | R3 | A failure (read, open, truncate, write, fsync, unlink) never stops logging: the file is indexed as it is, one `W` line, and `torn_unsealed` counts it in the stats line. The collector keeps refusing it, so it stays visible. | host: seal I/O fault injection |
  | R4 | Bounded like C5: at most 3 files, one truncate + one ≤ 64 B append or one unlink each, before the writer starts. A torn file older than the 3 newest is left as it is; a card erase clears it. | review; HIL H5 `dropped=0` across boot |
  | R5 | Readers: `recovered` is a valid reason. `sdlog.py check` reports it as `close recovered (power cut)`; collector and decoder treat it like `clean`. | `tests/sd_logger/test_sdlog_reader.py`, collector and decoder tests |
  | R6 | The deep-sleep path (`on_shutdown`) keeps writing `#close,…,clean`; F2c is only the fallback for a power cut. | review |

  Details (`torn_seal.h`, `SdLogger::read_card_tails_`): `t` counts meta lines only, never record anchors, so a
  sealed file projects the same time as the torn one. A window that starts mid-file and holds no line boundary
  has no known cut point and is left as it is (R3). A file with no complete line is unlinked and leaves the
  index, unless a transfer holds it; then it stays indexed and counts as `torn_unsealed`.
- **F2d — The mount index keeps the newest chunks.** In one directory walk, keep up to `max_chunks - 1`
  entries, newest SEALED first and then newest CONFIRMED, ordered by `seq_before` within each state.
  Read names and sizes together from FatFs directory entries. Chunk-shaped directory names contribute
  to the sequence range, while only files enter the index. A `.LOG` and `.UPL` sharing a sequence occupy
  one slot, with the `.LOG` indexed. A numeric span greater than half the sequence space, or a next
  sequence beyond the seven-digit limit, warns once and disables mount retention and SEALED index reclaim.
  Recovery admits transfers after mount retention and clock learning.
- **F2e — Mount counts and, when permitted, prunes surplus.** If the first walk saw more chunk names
  than indexed sequences, a second walk counts files whose sequence is absent from the index. It only
  counts when retention is off, the card is read-only, or numbering is ambiguous. A writable mount with
  retention enabled prunes surplus before fill-based retention and clock learning. It preserves the
  predecessor of the next sequence so a power cut before the first open cannot roll the sequence back.
  Both names of an unindexed twin are visited in the same walk. Successful `.LOG` deletions bill the
  size from the directory entry as loss. All remaining surplus counts in `index_refused`,
  using the remaining upper bound on an interrupted walk. The summary distinguishes the preserved newest
  names from failures. Both walks yield and feed the watchdog when the task is subscribed.
- **F3 — One card-spanning FAT32 partition.** Small partitions restrict wear distribution. Formatting is for
  recovery, never routine.

## 7. Power loss and recovery

FAT is not power-safe, and a card write can take longer than a collapsing supply lasts. Four layers, of which
only the first is a guarantee:

- **Layer A — crash-safe writing** (SDL-W-1 to 5). Append only, sync on a bounded cadence: a cut at any instant
  loses at most what came after the last sync, and the next boot mounts and continues.
- **Layer B — the emergency close** (SDL-W-16 to 21). Best effort; it needs H6. The ADC senses the input rail
  ahead of the 3V3 regulator, because its bulk capacitance gives the most warning. The threshold belongs above
  the regulator's dropout.
- **Layer C — recovery** (SDL-W-6 to 13). A failed card does not stay failed for the rest of the boot. A reset in
  the middle of a write leaves the card inside an open CMD25, waiting for data or a stop token. CMD0 is neither,
  so no remount clears it; the in-band reset sends the stop token. A reset that reports a mute card is not
  final: the ladder tries again.
- **Layer D — the latched idle bit** (SDL-W-14). Some cards keep R1's idle bit set after a soft reset although they
  read and write; only a power cut clears it. ESP-IDF treats the bit as fatal in ACMD41 and in the CMD13 after a
  write, so both are masked, and only on evidence that the card works.

Loss accounting is SDL-W-9, 15, 22 and 25, the task order SDL-W-23, a full card SDL-W-24.

Symbols below are in `sd_logger/sd_logger.cpp` (class `SdLogger`) unless a file is named.

**SDL-W-1** — The writer shall open each log file `O_WRONLY | O_CREAT | O_APPEND`, only ever append to it,
and hand `write()` whole 512-byte sectors in total per flush (the `#pad` header line aligns the stream),
with one exception: the final flush of `close_file_()`. A short write shall be retried with the remainder
until the file offset is sector-aligned again, so a retry's own length need not be a multiple of 512.
*Acceptance:* each flush before the closing one hands `write()` whole sectors in total and leaves the file
offset on a sector boundary, a short write included; a full pass of records stays sector-aligned end to end.
*Source:* `open_next_file_`, `flush_block_`; `log_format.h` `BlockBuffer`.

**SDL-W-2** — The writer shall `fsync()` the open file when `sync_interval` has elapsed since the last sync,
checked once per writer pass. A pass drains at most the records and text lines queued at its start, so a
busy producer cannot postpone the check; the writer waits its 20 ms poll only when nothing it can write is
queued. Between syncs, steady logging flushes whole sectors when eight (4 KiB) are pending or, at the end of
a pass, when the oldest pending full sector is older than 100 ms. Time spent filling the first sector does
not count towards its age. A line may cross the eight-sector boundary and leave a partial sector buffered. A
full drop-marker undo table defers new deltas until a flush frees space. Periodic sync still flushes every
pending whole sector before fsync. Rotation and emergency close use SDL-W-4 and SDL-W-19. `sync_interval:
0s` syncs on every pass. sd_logger shall not enable `CONFIG_FATFS_IMMEDIATE_FSYNC`; a user's
`sdkconfig_options` that enables it is accepted without an error or a warning.
*Acceptance:* over a run of N × `sync_interval` with a steady producer, the writer issues N fsyncs (± 1); a
hard cut loses at most the records committed since the last fsync.
*Source:* `commit_line_`, `ensure_room_`, `flush_batch_if_due_`, `sync_file_`, `writer_loop_`.

**SDL-W-3** — The mount shall request `allocation_unit_size` 16 KB, which applies only when sd_logger
formats the card; files are not pre-allocated.
*Acceptance:* the mount configuration carries 16384; no `f_expand` or pre-allocation call exists.
*Source:* `mount_card_`.

**SDL-W-4** — An orderly end of a file (rotation, shutdown, emergency, debug freeze, `confine_format`) shall
write the clock line and `#close,<t>,<reason>`, flush all of the block, `fsync()`, `close()`, and only then
mark the chunk SEALED; an `fsync()` failure on that path or on a cadence sync shall go through
`enter_failed_()`.
*Acceptance:* a file ended by rotation, shutdown or sag ends in `#close` with `rotate`, `clean`, `emergency`
or the caller's own reason; a failing fsync leaves the chunk unsealed and the logger in the failed state.
*Source:* `close_file_`, `rotate_file_`, `sync_fd_`, `sync_file_`.

**SDL-W-5** — Before the first file of a boot opens, the boot shall seal each of the three newest `.LOG`
files that lacks a `#close` and has a complete line, as §6 F2c R1–R4 specify. A file with no complete line
is removed. A failing step logs one warning and logging continues.
*Acceptance:* the F2c host criteria: clean close untouched, power-cut tail sealed, torn line and NUL tail
dropped, idempotent on a second boot, each failing step named.
*Source:* `read_card_tails_`, `seal_torn_file_`; `torn_seal.h`.

**SDL-W-6** — Every discovery of an unusable file or card (write, fsync, rotate failure) shall go through
`enter_failed_()`, which sets `mounted_` false, closes the fd, counts the records still in the block buffer
into `write_lost` (frame records) and `write_lost_text` (captured log lines; meta lines are not counted —
`#drop`/`#gap` are replayed and the next header restates clock lines), publishes `card_percent` as unknown
(null; with retention on the next mount reads it, with retention off it stays null until the first retention
pass), resets the block, clears the chunk index, and then arms the retry ladder, or with recovery off logs
that logging stops for the run. For `CARD_FULL` with retention off, it resets the recovery ladder, logs
"card full (retention off)", and publishes failure `card_full`. With retention on, SDL-W-24 applies.
`records` counts frame records formatted into the block, so it includes `write_lost`; `records - write_lost`
reached `write()`.
*Acceptance:* after an injected failure `mounted_` is false, `fd_` < 0, unflushed records are counted before
the block reset, and the next `loop()` raises the component warning, cleared on recovery.
*Source:* `enter_failed_`, `loop`.

**SDL-W-7** — Classify `ENOSPC` from `write()` as `CARD_FULL` before applying the SPI command-count rule.
For other write failures, the logger shall stop recovery for the run (log one error,
`write_recovery_stopped`) when no SD command was issued during the call and the logger's bounce buffer exists.
Otherwise it shall keep the ladder: without that buffer the SD driver allocates one per access, and a lack of
memory passes. The buffer (one sector) is allocated at the first mount and kept, so that an empty heap does not
fail a write in the first place.
*Acceptance:* `ENOSPC` yields `CARD_FULL` at any command count. For other failures, 0 traced commands yields
`STOP_NO_BUS_TRAFFIC` with the buffer and `RETRY_RECOVERY` without it; 1 or more commands yield
`RETRY_RECOVERY`.
*Source:* `flush_block_`, `capture_write_failure_`; `sd_diagnostics.h` `classify_write_failure`.

**SDL-W-8** — A card that fails to mount, or mounts with no file openable, at boot shall not stop the
component or the buses: with recovery enabled the writer task shall start and the ladder be armed; with
recovery off logging shall stay disabled for the run. The boot mount alone may format, and only with
`format_if_mount_failed: true`.
*Acceptance:* boot with no card logs "SD card not available — retrying in 1000 ms, buses unaffected" and a
card inserted later is logged to without a reboot.
*Source:* `setup`, `start_writer_`.

**SDL-W-9** — While no file is writable, `push_record()` shall count each record into `card_dropped` without
queueing it, the writer shall drain nothing, and the tap drain shall leave the records in their tap rings, so
that an overflow there counts as `tap_dropped`. Tap records that expire there (D8) count into `card_dropped`.
*Acceptance:* with `mounted_` false a push returns false and leaves the ring empty; queued tap records stay in
their tap ring, a full tap ring refuses the next one and `card_dropped` does not move.
*Source:* `push_record`, `tap_drain_loop_`, `writer_loop_`.

**SDL-W-10** — The retry ladder shall wait `initial_delay` before the first attempt and double the delay per
failed attempt up to `max_delay`, compare deadlines by signed difference (millis-wrap safe), stop after
`max_attempts` attempts (0 = never), and restart from scratch after a success.
*Acceptance:* 1 s, 2 s, 4 s … 30 s, 30 s with the defaults; due exactly at the deadline, also across the 2³²
ms wrap; exhausted never due again.
*Source:* `recovery_policy.h` `RecoveryPolicy`.

**SDL-W-11** — Each recovery attempt shall unmount and free the bus; when `power_cycle` and
`card_power_pin`, drop card power for 150 ms and settle 10 ms; from the second attempt on, with
`in_band_reset`, run the in-band reset (an `ABORTED` reset skips the mount); mount with formatting
forbidden; rescan the sequence; apply mount retention (SDL-W-24); open a fresh file.
*Acceptance:* attempt 1 is a plain remount, attempt 2 resets with the configured busy budget, and no attempt
formats whatever `format_if_mount_failed` says.
*Source:* `try_recover_`; `recovery_policy.h` `reset_due`.

**SDL-W-12** — The in-band reset shall run at 400 kHz on a raw SPI device with CS driven by hand and run, in
order: a busy wait with CS asserted, 80 clocks with CS deasserted, the Stop Tran token `0xFD`, a busy wait,
CMD12, a busy wait, CMD0 (retried) and CMD13. Each of the three busy waits gets the attempt's whole
`busy_timeout_ms` budget, so one attempt can wait up to three budgets; a card still busy when the first wait
ends is reported still busy and never receives the token. The reset shall report outcome, step reached, busy
times, CMD0 tries, R1 and the CMD13 status byte, and abort when `dying_` is set (checked after the first two
waits and between CMD0 tries).
*Acceptance:* a card in an open multi-block write reaches idle; an absent card is reported mute, not busy; a
card still busy at the budget is reported still busy and is sent no command; a set `dying_` aborts mid-wait.
*Source:* `run_card_reset_`; `card_reset.h` `card_reset`, `sd_wait_not_busy`.

**SDL-W-13** — The busy budget shall be `busy_timeout` for the first reset (attempt 2), double from attempt
3 up to `max_busy_timeout`, apply to the final allowed attempt, and return to `busy_timeout` after a
success.
*Acceptance:* defaults give 2 s, 4 s, 8 s, 10 s for attempts 2–5; no overflow at a huge cap.
*Source:* `recovery_policy.h` `configure_reset`, `note_attempt`, `busy_timeout_ms`.

**SDL-W-14** — On an `ESP_ERR_TIMEOUT` card init, the logger shall probe the card (OCR power-up bit and a
real block read) and only if it proves usable mask bit 0 of the ACMD41 and CMD13 responses for the life of
that mount and retry once; otherwise the driver's error stands. `unmount_card_()` disarms the mask.
*Acceptance:* a latched-but-working card mounts, logs again and reports `identification_degraded()`; an
absent card, one still powering up, or one that will not read is refused as before; no other response bit
changes.
*Source:* `init_card_with_latched_idle_recovery_`, `unmount_card_`; `card_reset.h` `card_probe_ready`.

**SDL-W-15** — A new file's header shall reset no loss baseline (ring, write, tap, text, card), so the first
marker pass in a recovered file states every loss accrued while no file was writable. A `#drop` baseline is
provisional until `write()` accepts the complete line. Discarding a RAM block restores only unwritten
deltas, including a marker split by a short write. When the table of unwritten markers is full, a new delta
waits for the next flush.
*Acceptance:* losses counted during an outage appear as `#drop` deltas in the first recovered file; an
ordinary rotation emits no marker.
*Source:* `write_file_header_`, `write_drop_markers_`.

**SDL-W-16** — With `vcc_monitor`, a task at `SD_VCC_MONITOR_PRIORITY` shall sample the ADC every 5 ms and,
after 2 consecutive measured samples below `threshold`, log one warning with the measured rail, the
threshold and calibration state, call `request_emergency_close()` and end itself (one-way). A failed read is
no sample: it breaks the run and is counted in `vcc_read_failures`. After 4 failed reads in a row the
component warning shall be raised until a read succeeds, with one log line per boot.
*Acceptance:* a rail held below threshold for ≥ 10 ms ends the file in `#close,…,emergency`; a single low
sample, or two around a failed read, do not; a blind monitor warns and recovers.
*Source:* `monitor_loop_`.

**SDL-W-17** — If the ADC, its channel or the monitor task cannot be set up, the logger shall log it, keep
logging without the emergency close, and keep the component warning raised. Reads that fail at run time are
SDL-W-16.
*Acceptance:* a failed monitor task creation leaves `monitor_task_` null and the warning set, also next to a
healthy card.
*Source:* `setup`, `loop`.

**SDL-W-18** — `request_emergency_close(reason)` shall only store the reason, set the atomic `dying_`
(release) and notify the writer; no filesystem work shall run in the caller's context.
*Acceptance:* one call produces exactly one writer notification and no card access.
*Source:* `sd_logger.h` `request_emergency_close`.

**SDL-W-19** — On `dying_`, the writer shall leave a running drain before the next record, skip the pass's
housekeeping and run `emergency_close_()`: stop accepting records, add the tap rings' remaining entries to
`shutdown_lost`, close the collection gate, disable recovery, and, only if a file is open, fsync its
existing bytes before draining the record and text rings — for `clean` (`on_shutdown()`) fully, for every
other reason under one 50 ms budget measured from before that sync and checked between entries — then
discard what is still queued, counted into `ring_shutdown` / `text_shutdown`, write the drop markers and
`close_file_(reason)` (including `#close` and a final fsync); then unmount, drive `card_power_pin` low, stop
the collection server and end the writer task. The budget is no deadline for the whole close: a card call in
flight and the final close come on top (H6).
*Acceptance:* the first fsync precedes all ring pops and new writes; under any reason but `clean` neither
ring pops another entry at or after 50 ms, even if a VFS call overran the budget, and the discarded tail
appears as `#drop,…,ring_shutdown,<n>,<n>` / `#drop,…,text_shutdown,<n>,<n>` before `#close,…,emergency`; a
`clean` close drains both rings however slow the card is. The close marker precedes the final fsync. An
initial sync failure skips both drains and counts and logs the tail, with no file to mark. With no file open
nothing is drained; the tail is counted and logged. After a sag the last file ends in `#close,…,emergency`,
the card is unmounted and card power is off (best-effort, requiring hold-up energy).
*Source:* `writer_loop_`, `emergency_close_`.

**SDL-W-20** — While `dying_` is set the writer shall not rotate, start a recovery attempt or run retention,
and card init shall not take the latched-idle path.
*Acceptance:* a sag at a rotation boundary leaves one closed file and no fresh one.
*Source:* `maybe_rotate_`, `retention_pass_`, `emergency_close_`, `init_card_with_latched_idle_recovery_`.

**SDL-W-21** — `on_shutdown()` shall request the same close with reason `clean` without blocking the main
loop, and `teardown()` shall return true only once the writer has stopped.
*Acceptance:* after `on_shutdown()` the writer is notified and `teardown()` is false until the writer
reports stopped.
*Source:* `on_shutdown`, `teardown`.

**SDL-W-22** — The tap drain samples combined RX and TX occupancy per port before consuming either ring. The
record ring samples occupancy after each successful push. The getters expose the highest observed counts
since boot. The periodic statistics line appends `tap_hw=<max over ports> ring_hw=<records>` after the
existing fields. With no tap, `tap_hw=0`.
*Acceptance:* after a drain the line still reports the peak of each ring.
*Source:* `GatewayPort::sample_log_tap_fill`, `tap_drain_loop_`, `push_record`, and `log_stats_`.

**SDL-W-23** — The tap drain shall outrank the writer, the writer shall share the ESPHome loop priority (1),
and collection httpd shall explicitly use priority 1, at most the writer priority.
*Acceptance:* the priority constants compile only in this order.
*Source:* `espcars_task_priorities.h`, `start_writer_`, and `collection_server.cpp`.

**SDL-W-24** — With retention enabled, a writable mount shall reclaim indexed chunks until the fill is below
the retention threshold or no eligible victim remains. It shall keep the newest indexed chunk for clock
learning. On `ENOSPC` the writer shall discard a victim and retry the same unwritten span, with retries
bounded by the index count. After an unlink failure, victim selection advances to the next eligible chunk in
the same tier, within the index count. If no victim can be reclaimed, the writer shall hold the buffered
span and retry every 5 s. While held, it shall fsync the open file at entry and on the sync cadence without
flushing the buffered span. `GET /sdlog/status` shall report `card_full_hold`, and the main loop shall raise
the component warning while the hold is active.
*Acceptance:* mount retention keeps the newest chunk; a successful reclaim retries the same bytes. A held
block stays buffered until a retry succeeds, with the hold flag clearing on exit and emergency close syncing
the open fd before unmount.
*Source:* `retention_at_mount_`, `discard_retention_victim_`, `flush_block_`, `writer_loop_`.

**SDL-W-25** — The tap drain shall take a record from a tap ring only once the record ring has accepted it.
A full record ring ends the pass for all taps and counts nothing; the record stays in its tap ring, so a tap
record is lost only when both rings are full, in `tap_dropped`. The other producers of the record ring still
count their refusals in `dropped`. Each pass that takes a record moves the first turn to the next queue (every
tap's RX and TX), so freed slots are shared; the order within a queue is kept. A tap ring's expiry clock restarts only when the drain takes a record or
finds the ring empty.
*Acceptance:* with the record ring full, any number of passes leave the queued tap records in place and in
order, and they all reach the record ring once it has room. With one slot freed at a time, two taps' four
queues get the same number of slots.
*Source:* `tap_drain_loop_`, `try_push_record_`; `can_gateway/gateway_core.h` `ObserveRing::peek`, `commit`.

## 8. Configuration rules

All rules run at `esphome config` time, except SDL-V34, SDL-V36 and the defaults of SDL-V32, which act at
codegen.
SDL-V16, V17, V21 and V32 only warn. Code and tests cite SDL-V<n> as V<n>. One number has no
implementation: **V10** (a warning for
`CONFIG_FATFS_IMMEDIATE_FSYNC`, deferred; see SDL-W-2). Symbols are in `sd_logger/__init__.py` unless a file is
named.

**SDL-V1** — `clk_pin`, `mosi_pin`, `miso_pin` and `cs_pin` shall be required internal GPIO numbers (MISO
input-capable, the others output-capable), and these four, `card_power_pin` and `vcc_monitor.adc_pin`, where
present, shall be pairwise distinct.
*Acceptance:* a config missing any SPI pin is rejected; `mosi_pin` equal to `clk_pin` is rejected with
"distinct".
*Source:* `_pins_distinct`, `CONFIG_SCHEMA`.

**SDL-V2** — `clock` shall be a frequency in [400 kHz, 20 MHz] (default 20 MHz) and a value outside shall be
rejected naming the `SDMMC_FREQ_DEFAULT` ceiling, never clamped.
*Acceptance:* 25 MHz, 40 MHz and 100 kHz are rejected; 20 MHz and 400 kHz validate to Hz.
*Source:* `_validate_clock`.

**SDL-V3** — `vcc_monitor.adc_pin` shall be a GPIO number in 1–6 on the C5 or 0–6 on the C6; `threshold` (a
voltage) and `divider` (a positive float) shall be required; `adc_full_scale` shall be 1000–3300 mV, default
3100.
*Acceptance:* `adc_pin` 7, 10 and 21 are rejected, 0, 3 and 5 accepted; a block without
`threshold`/`divider` is rejected. On the C5, GPIO1 is accepted and GPIO0 is rejected.
*Source:* `VCC_MONITOR_SCHEMA`, `_validate_adc1_pin`.

**SDL-V4** — `vcc_monitor.threshold` shall not exceed `divider × adc_full_scale`; a higher one shall be
rejected with a message naming that largest threshold. The full scale is the one `sd_logger.cpp` has: the
channel runs at `ADC_ATTEN_DB_12` on both C5 and C6, and `vcc_rail_volts_()` scales the uncalibrated raw
count by `adc_full_scale` (default 3100 mV). With eFuse curve fitting the mV at the top raw count comes from
the chip's own eFuse values and is not known at config time, so `adc_full_scale` is the bound there too.
*Acceptance:* with `divider: 4.0` and the default full scale, 12.4 V validates and 12.41 V is rejected with
"largest possible threshold is 12.4V", on C5 and C6.
*Source:* `_validate_vcc_threshold`; `init_vcc_calibration_`, `vcc_rail_volts_` (`sd_logger.cpp`).

**SDL-V5** — `buffer_depth` shall be a power of two in [256, 16384]. Default: 8192 with guaranteed PSRAM
(`psram:` with `ignore_not_found: false`), otherwise 2048. A set value always wins.
*Acceptance:* 1000 and 3000 are rejected with "power of two"; 128 and 32768 with "between 256 and 16384".
*Source:* `_validate_buffer_depth`.

**SDL-V6** — `sync_interval` shall be a non-negative duration, default 2 s, and no value shall produce a
warning.
*Acceptance:* `5s` validates to 5000 ms; `-1s` is rejected; `0s` is accepted and syncs on every pass.
*Source:* `CONFIG_SCHEMA`.

**SDL-V7** — `can_ports:` shall be accepted only when the `can_gateway` component is importable, each entry
(a mapping or a bare id) shall name a declared `GatewayPort` id, and an entry without `source` shall get tag
`index + 1`.
*Acceptance:* `[seg1, seg2]` validates to sources 1 and 2; an explicit `source: 7` is kept; with
`can_gateway` absent the key is rejected pointing to the `sd_logger.log` action.
*Source:* `_validate_can_port_ref`, `_validate_can_ports`.

**SDL-V8** — `card_power_pin`, when present, shall differ from every SPI pin, and `vcc_monitor.adc_pin`
shall differ from every SPI pin and from `card_power_pin` (one check with SDL-V1).
*Acceptance:* `card_power_pin` equal to `cs_pin` and `adc_pin: 6` with `clk_pin: GPIO6` are rejected.
*Source:* `_pins_distinct`.

**SDL-V9** — The component shall be accepted only on ESP32 with ESP-IDF, variants ESP32-C5 and ESP32-C6, IDF
≥ 5.5.0.
*Acceptance:* ESP8266, ESP32-Arduino, variants other than C5/C6 and IDF 5.4 are rejected.
*Source:* `CONFIG_SCHEMA`.

**SDL-V11** — A `can_ports` port shall be tapped at most once, and its `source` tag shall be in 1–255 (0
belongs to the `sd_logger.log` action) and unique within `can_ports`, defaulted tags included.
*Acceptance:* `source: 0` is rejected; a port listed twice is rejected with "tapped twice"; two explicit tag
3s, or an explicit 1 against the first port's default 1, are rejected with "distinct source".
*Source:* `CAN_PORT_SCHEMA`, `_validate_can_ports`.

**SDL-V12** — Every `can_ports` port shall have `log_tap: true` in its `can_gateway` port block (final
validate); a block not found by id is left to `can_gateway`'s own validation.
*Acceptance:* a tapped port without `log_tap` is rejected; with it the config is accepted; without
`can_ports` nothing is checked.
*Source:* `_final_validate`, `_find_port_config`.

**SDL-V13** — Every label shall match `[A-Za-z0-9_-]{1,8}`; a `can_ports` label shall default to `C<n>` in
1-based declaration order; labels shall be unique across `can_ports` and `sources`.
*Acceptance:* `a`, `seg1`, `A-b_9`, `abcdefgh` are accepted and illegal labels rejected; an explicit `label:
C2` on the first port collides with the second port's default and is rejected.
*Source:* `_validate_label`, `_default_can_port_label`, `_validate_sources_and_labels`.

**SDL-V14** — A `sources:` entry shall require `tag` in 0–255, `kind` in {`can`, `lin`, `user`}
(case-insensitive) and `label`; tags shall be unique across `sources` and `can_ports`; the two lists
together shall hold at most 255 entries.
*Acceptance:* tag −1 and 256 and kinds `spi`, `canfd`, `isotp`, `""` are rejected; a tag equal to a tapped
port's is rejected; 256 entries are rejected, 255 accepted; tag 0 is accepted.
*Source:* `SOURCE_SCHEMA`, `_validate_sources_and_labels`.

**SDL-V15** — `esphome_logs:` shall require a `logger:` block (final validate).
*Acceptance:* `esphome_logs:` without `logger:` is rejected; with it accepted.
*Source:* `_validate_esphome_logs`.

**SDL-V16** — A warning shall be logged when `logger.level` is more restrictive than `esphome_logs.level`
(default `INFO`).
*Acceptance:* capture `DEBUG` under logger `WARN` warns; a logger at least as permissive does not.
*Source:* `_validate_esphome_logs`.

**SDL-V17** — A warning shall be logged when `logger.task_log_buffer_size` is 0.
*Acceptance:* size 0 warns; size 768 does not.
*Source:* `_validate_esphome_logs`.

**SDL-V18** — `esphome_logs.buffer_depth` shall be a power of two in [8, 256], default 32.
*Acceptance:* 8, 32, 256 are accepted; 24 and 100 rejected as not a power of two; 4 and 512 as out of range.
*Source:* `_validate_text_depth`.

**SDL-V19** — `recovery.power_cycle` shall default to whether `card_power_pin` is set, and `power_cycle:
true` without `card_power_pin` shall be rejected with a message explaining that a remount alone does not
clear a mid-write wedge, the in-band reset does, and power cycling adds a power drop on top.
*Acceptance:* the default is true with a pin and false without; `true` without a pin is rejected; `false`
with or without a pin is accepted; the rejection names the in-band reset and optional power drop.
*Source:* `_validate_recovery`.

**SDL-V20** — `recovery.initial_delay` and `max_delay` shall each be in [100 ms, 300 s] (defaults 1 s / 30
s), and `max_delay` shall not be below `initial_delay`.
*Acceptance:* 10 ms, 99 ms, 301 s, 10 min are rejected on either key; `max_delay` below `initial_delay` is
rejected, equal accepted.
*Source:* `_validate_recovery_delay`, `_validate_recovery`.

**SDL-V21** — A warning shall be logged when `format_if_mount_failed: true` and `recovery.enabled`, saying
that retries never format.
*Acceptance:* the warning contains "never formats"; it is absent without `format_if_mount_failed` or with
recovery off.
*Source:* `_validate_recovery`.

**SDL-V22** — A `collection:` block with `enabled` and `serve` both true shall require a `wifi:` block;
Ethernet does not satisfy it (final validate).
*Acceptance:* collection without `wifi:` is rejected; `enabled: false` or `serve: false` without `wifi:` is
accepted; re-enabling either fires the rule again.
*Source:* `_validate_collection`.

**SDL-V23** — `max_file_seconds` shall be optional with no default, and when present a whole number of
seconds in [1, 3600], given as a number, a numeric string or a duration; booleans, non-finite values and
sub-second precision shall be rejected, the last with a precision message, not a range one.
*Acceptance:* `60`, `'60'`, `60s`, `1h` are accepted; `0`, `3601`, `500ms`, `.inf`, `true` are rejected;
`1500ms` and `1.9` are rejected as sub-second.
*Source:* `_validate_max_file_seconds`.

**SDL-V24** — `collection.retention_percent` shall be an integer strictly between 1 and 99 (2–98), default
80.
*Acceptance:* 2, 50, 80, 98 are accepted; −1, 0, 1, 99, 100, 150 rejected.
*Source:* `_validate_retention_percent`.

**SDL-V25** — With `collection` enabled and serving, `collection.port` (default 8080) shall differ from the
port of every `web_server` block, list form included (final validate).
*Acceptance:* a colliding port is rejected; distinct ports, no `web_server`, `enabled: false` or `serve:
false` are accepted.
*Source:* `_validate_collection`.

**SDL-V26** — `collection.max_chunks` shall be an integer in [16, 2048], default 256; non-integer, boolean,
fractional and non-finite values shall be rejected.
*Acceptance:* 16 and 2048 are accepted, 15 and 2049 rejected; `256.5`, `true`, `inf`, `nan` rejected as
config errors.
*Source:* `_validate_max_chunks`.

**SDL-V27** — `recovery.busy_timeout` and `max_busy_timeout` shall each be in [100 ms, 60 s], defaults 2 s /
10 s.
*Acceptance:* 10 ms, 99 ms, 61 s, 5 min are rejected on either key.
*Source:* `_validate_busy_timeout`.

**SDL-V28** — `recovery.max_busy_timeout` shall not be below `busy_timeout`.
*Acceptance:* below is rejected, equal accepted.
*Source:* `_validate_recovery`.

**SDL-V29** — `confine_bytes` shall be optional and, when present, greater than zero, a multiple of 512 and
in [1 MiB, 0xFFFFFFFF × 512].
*Acceptance:* 0, `-1MB`, `5TB` and a non-multiple of 512 are rejected; sizes above 32 GiB up to the MBR
limit are accepted.
*Source:* `_validate_confine_bytes`.

**SDL-V30** — No `spi:` bus shall use hardware SPI (`interface_index`), because sd_logger drives SPI2 itself
(final validate).
*Acceptance:* a hardware `spi:` bus is rejected with "interface: software"; a software bus is accepted.
*Source:* `_final_validate`.

**SDL-V31** — With `vcc_monitor` configured, no `sensor:` of platform `adc` shall be present (sd_logger
claims `ADC_UNIT_1`) (final validate).
*Acceptance:* an ADC sensor with `vcc_monitor` is rejected; either one alone is accepted.
*Source:* `_final_validate`.

**SDL-V32** — Codegen shall default `CONFIG_WL_SECTOR_SIZE_512` to `y` and `CONFIG_WL_SECTOR_SIZE_4096` to
`n` if `esp32.framework.sdkconfig_options` names none of `CONFIG_WL_SECTOR_SIZE`,
`CONFIG_WL_SECTOR_SIZE_512` and `CONFIG_WL_SECTOR_SIZE_4096`. An explicit 4096-byte choice shall warn about
the FatFs heap cost.
*Acceptance:* any of the three keys suppresses both defaults. Selecting 4096 with either spelling warns
about `FF_MAX_SS`.
*Source:* `_warn_wl_sector_size`, `to_code`.

**SDL-V33** — `max_file_size` shall be in [64 KiB, 1 GiB] (default 16 MB, `B`/`KB`/`MB` suffixes, finite);
`recovery.max_attempts` shall be 0–1000 (0 = unlimited); `can_ports` and `sources`, when present, shall be
non-empty; unknown keys shall be rejected.
*Acceptance:* `1KB`, `.inf`, `max_attempts: 1001` and `can_ports: []` are rejected.
*Source:* `_validate_size`, `RECOVERY_SCHEMA`, `CONFIG_SCHEMA`.

**SDL-V34** — The `sd_logger.log` action's `source` shall be 0–255 or a label declared under `sources:` or
`can_ports:`, resolved to its tag at codegen; an undeclared label shall be rejected listing the declared
ones.
*Acceptance:* a declared label resolves to its tag; an undeclared one is rejected.
*Source:* `_resolve_action_source`, `LOG_ACTION_SCHEMA`.

**SDL-V35** — `spi_trace_depth` shall be a power of two in [16, 512], default 16, regardless of collection
server configuration.
*Acceptance:* 16, 64 and 512 are accepted; 8 and 1024 are out of range; 24 is rejected with "power of two".
*Source:* `_validate_spi_trace_depth`, `to_code`.

**SDL-V36** — When `collection.serve` is true, codegen shall default `CONFIG_ESP_WIFI_STATIC_RX_BUFFER_NUM`
to 6, `CONFIG_ESP_WIFI_DYNAMIC_RX_BUFFER_NUM` to 12, `CONFIG_ESP_WIFI_DYNAMIC_TX_BUFFER_NUM` to 18, and
`CONFIG_ESP_WIFI_IRAM_OPT`, `CONFIG_ESP_WIFI_RX_IRAM_OPT` and `CONFIG_LWIP_IRAM_OPTIMIZATION` to `n` on all
supported chips. Each explicit key under `esp32.framework.sdkconfig_options` takes precedence independently.
*Acceptance:* serving applies all six defaults, including over WiFi component defaults; a YAML override
leaves the other five defaults in effect. With serving off or collection absent, sd_logger applies none of
the six.
*Source:* `to_code`.

**SDL-V37** — The `uncollected_files` sensor shall need `collection:` with `serve: true` (final validate), and
each entity platform shall need at least one entity.
*Acceptance:* the sensor without `collection:` or with `serve: false` is rejected with "serve: true"; the other
sensors are accepted without `collection:`.
*Source:* `sensor.py` `_final_validate`, `CONFIG_SCHEMA`.

## 9. Collection contract

Lifecycle, `#gap` semantics and the reasons are in [sdlog-collection-design.md](sdlog-collection-design.md).
Symbols are in `sd_logger.cpp` unless a file is named.

**SDL-COL-1** — The collection server shall open chunks read-only and grant a transfer only for a SEALED
chunk not already being served; the writer shall only append to the OPEN chunk.
*Acceptance:* the OPEN chunk can be neither marked serving nor confirmed; a SEALED chunk can be served once
at a time; OPEN and CONFIRMED chunks are refused.
*Source:* `collection_begin_serve`, `open_next_file_`; `collection_policy.h` `is_servable`, `mark_serving`.

**SDL-COL-2** — A chunk shall become SEALED only after its `#close` line and `fsync()` succeeded (SDL-W-4);
a boot-sealed torn file shall be restated at its sealed size.
*Acceptance:* only the OPEN chunk can be sealed; a boot seal restates the index size.
*Source:* `close_file_`, `seal_torn_file_`; `collection_policy.h` `seal`, `restate_sealed_bytes`.

**SDL-COL-3** — Filesystem mutations shall run in setup before the writer starts or on the writer task;
the httpd task
shall only post confirm intents into a queue the writer drains, and an intent from an older mount generation
or one pending across an unmount shall be dropped.
*Acceptance:* a confirm queued before a remount, or for a replaced card, leaves the chunk SEALED.
*Source:* `drain_confirms_`, `discard_reserved_chunk_`, `unmount_card_`.

**SDL-COL-4** — The handler shall mark a SEALED chunk CONFIRMED when it queues the rename intent, before any
rename runs. The writer shall rename `L<seq>.LOG` to `L<seq>.UPL` and re-apply CONFIRMED after a rename that
succeeded or hit ENOENT; any other failed rename is counted in `confirm_rename_failed` and leaves the chunk
CONFIRMED with retention on (retention reclaims the `.LOG`), or returns it to SEALED with retention off, so
it is listed again and the next confirm retries the rename. A confirm of the OPEN chunk shall be refused by
the handler and dropped by the writer; confirm shall be idempotent and never resurrect a discarded chunk.
*Acceptance:* POST confirm answers exactly 200; the chunk is listed `.UPL` after the next writer pass; a
second confirm changes nothing.
*Source:* `collection_confirm`, `drain_confirms_`; `collection_policy.h` `confirm`, `unconfirm`.

**SDL-COL-5** — Above `retention_percent` card fill, checked every 5 s, retention shall delete the oldest
CONFIRMED chunk first, else the oldest SEALED one, never the OPEN chunk and never one being served, choosing
and reserving under one lock. A busy CONFIRMED chunk blocks the fill-based SEALED fallback.
At rotation with retention enabled, a full index reclaims the oldest non-serving CONFIRMED chunk or
falls back to the oldest non-serving SEALED chunk when numbering is unambiguous. A failed unlink advances
to the next eligible chunk. With retention on and unambiguous numbering, an open that fails with
`ENOSPC`, or with `EACCES` and `stat` returning `ENOENT` for the target, reclaims in the same order and
retries even below index capacity. Index-only reclaim follows a successful open. FAT16 roots with 512
entries can fill before the card or the index. Each open call allows eight victim attempts total and the
mount's first open protects the newest chunk. Retention unlinks the victim's other name before the writer
can reuse clusters and bills only the SEALED victim, once.
*Acceptance:* serving and OPEN chunks are protected. A full index of SEALED chunks keeps tracking new
chunks at rotation, bills the oldest eligible SEALED chunk as loss and counts an untracked file if no
slot can be reclaimed.
*Source:* `retention_pass_`, `discard_retention_victim_`, `reclaim_index_pressure_slot_`;
`collection_policy.h` `next_victim`, `index_pressure_victim`.

**SDL-COL-6** — Retention bills discarded SEALED chunks and pruned surplus `.LOG` files as loss. The
marker pass shall emit `#gap,<t>,<chunks>,<bytes>,<first_seq>,<last_seq>` only when that window moves.
The endpoints are the oldest and newest discarded sequences by `seq_before` (§7a).
*Acceptance:* discarding a CONFIRMED chunk bills nothing; a confirm mid-run punctures the window without
widening the loss; a window across the seq wrap is not read as the whole card; a healthy run has no `#gap`.
*Source:* `write_drop_markers_`, `owe_gap_`; `collection_policy.h` `discard`, `record_discards`; `log_format.h` `format_gap`.

**SDL-COL-7** — The writer shall hold a taken `#gap` window until the bytes behind its line have passed
`write()`, fold it back into the next file if a failure discards the block first, and never state a window
whose line reached the card a second time.
*Acceptance:* a write failure right after the `#gap` commit restates the window once in the next file; a
failure after the line was written does not restate it.
*Source:* `owe_gap_`, `retire_gap_if_durable_`, `drop_unflushed_gap_`.

**SDL-COL-8** — Between served blocks, while the card is mounted and record-ring fill is ≥ 50 %, the handler
shall sleep 5 ms, at most 8 times per block. This bounds the wait to 40 ms per block, inside the client's 10
s timeout. It is no guarantee against loss: the half of the ring above the mark must cover the longest card
stall (§5 D3).
*Acceptance:* `dropped == 0` while a transfer runs, with `buffer_depth` sized by §5 D3.
*Source:* `collection_server.cpp` `backpressure_`.

**SDL-COL-9** — No transfer shall be granted while the card is down or after the unmount drain, the unmount
shall wait for in-flight readers, and the emergency close shall close the gate before the unmount and stop
the server only after the card is down.
*Acceptance:* every transfer is refused while the card is down; no grant follows the drain; a raw transfer
cancelled before its next card read reads nothing.
*Source:* `unmount_card_`, `collection_begin_serve`, `emergency_close_`.

**SDL-COL-10** — A file shall rotate when `max_file_size` or `max_file_seconds` is reached, whichever first,
checked after each record with the clock sampled at its pop, and once per writer pass so that a quiet bus
rotates too; an unset bound shall be unbounded, not immediate.
*Acceptance:* rotation happens exactly at the size bound and exactly at the time bound.
*Source:* `maybe_rotate_`; `collection_policy.h` `should_rotate`.

**SDL-COL-11** — The server shall answer a chunk request with 503 while less than 20 KB of DMA-capable internal
heap is free. A running transfer shall pause before a 4 KB block while less than 6 KB is free, for at most 20 times
50 ms, and then end; it shall not wait once the unmount has cancelled transfers. The client resumes by `Range`.
Total internal heap is the wrong measure: on the C5 and C6 it includes about 16 KB of RTC RAM. Measured on the
ESP32-C5: a transfer holds about 15 KB; started at 24 KB it leaves 9 KB, at 20 KB 5 KB, at 16 KB under 2 KB.
*Acceptance:* no transfer starts below the first limit, and no block is read below the second.
*Source:* `collection_server.cpp` `serve_chunk_`, `wait_for_heap_`.

## 9a. State entities

Optional platforms `binary_sensor`, `text_sensor` and `sensor`. Without them nothing is polled or published. The
main loop publishes from atomics; it never touches the card or takes the index lock.

**SDL-E-1** — The `logging` binary sensor and the `state` text sensor shall come from the same evaluation,
once per second, and `logging` shall be on exactly when `state` is `logging`. The words are `logging`, `card_full`,
`read_only`, `closed`, `frozen`, `failed`, or the `recovery_state` of `/sdlog/status`. A failed setup is
published at once, because the scheduler skips a failed component.
A write failure publishes its reason before `mounted_` falls, so no poll sees `failed` in between.
*Acceptance:* a full-card hold, a write failure, a debug freeze and a failed capacity check each switch `logging`
off and name the reason; an unchanged state is not sent again.
*Source:* `log_state.h` `log_state`, `publish_state_entities_`, `enter_failed_`.

**SDL-E-2** — With the `card_fill` sensor the fill shall be read at mount and every 5 s on the writer task,
also without `collection:`.
*Acceptance:* the fill is known after a mount with retention off.
*Source:* `mount_card_`, `read_card_fill_`, `retention_pass_`, `writer_loop_`.

**SDL-E-3** — `card_fill` and `uncollected_files` shall be unknown without a mounted card, never the last value.
`uncollected_files` counts the SEALED chunks in the index. `lost_records` shall be the sum of all loss counters
of §5, each counted once, including a block still held when the log closes; chunks deleted by retention are not in it.
*Acceptance:* both read NaN after an unmount; a sum with a distinct value per counter matches.
*Source:* `publish_number_entities_`, `publish_uncollected_`, `discard_block_`.

## 10. Traceability

**covered**: the tests assert the acceptance criterion. **partial**: the GAP names the rest. Abbreviations:
`TS` = `tests/sd_logger/test_schema.py`, `TCS` = `tests/sd_logger/test_collection_server.py`,
`TSR` = `tests/sd_logger/test_sdlog_reader.py`, `glue` = `tests/host/test_glue_sd_logger.cpp` (functions
extracted verbatim from `sd_logger.cpp`, run against fakes), and any other bare `test_*.cpp` = `tests/host/`. A name
without a prefix belongs to the file named before it. The compile fixtures in `tests/components/sd_logger/`
prove that every key generates and builds; they assert no behaviour. `I` and `R` rows name their tests in §6.

| ID | Tests | Status |
|---|---|---|
| F2a | `glue: sd_failed_format_restarts_recovery`, `sdl_mount_prune_counts_leftovers_after_directory_failure` | covered |
| F2d | `test_collection_policy.cpp: collection_mount_scan_matches_a_sorted_reference`, `collection_mount_scan_selects_the_newest_across_wrap`; `glue: sdl_mount_scan_counts_only_unkept_seqs_as_surplus`, `sdl_mount_scan_prunes_unordered_surplus_before_clock_and_open`, `sdl_mount_counts_ambiguous_surplus_without_pruning`, `sdl_mount_services_watchdog_and_idle_in_both_walks`, `sdl_mount_advances_past_a_directory_with_the_next_sequence` | covered |
| F2e | `glue: sdl_mount_prune_preserves_next_seq_across_a_power_cut`, `sdl_mount_scan_prunes_unordered_surplus_before_clock_and_open`, `sdl_mount_prune_unlink_errors_and_missing_files_are_distinct`, `sdl_mount_prune_counts_leftovers_after_directory_failure`, `sdl_mount_prune_stops_as_soon_as_the_logger_is_dying`, `sdl_mount_scan_leaves_surplus_with_retention_off_or_card_read_only`, `sdl_mount_services_watchdog_and_idle_in_both_walks`, `sdl_mount_counts_ambiguous_surplus_without_pruning`, `sdl_mount_prunes_both_twins_with_fatfs_sizes_and_counts_directory_sequences` | partial. Prior C5 setup measured 155 files in 1.6 s. **GAP (bench)**: time the FatFs walks at setup and on recovery with hundreds or thousands of files. |
| SDL-V1 | `TS::test_spi_pins_required`, `::test_v1_duplicate_spi_pins_rejected`, `::test_distinct_pins_accepted`, `::test_pins_are_resolved_to_numbers` | covered |
| SDL-V2 | `TS::test_v2_clock_accepted`, `::test_v2_clock_out_of_range_rejected`, `::test_defaults`; `tests/hil/test_rig_v2.py::test_board_configs_keep_binding_power_pins_and_probe_order` | covered |
| SDL-V3 | `TS::test_v3_adc_pin_accepted`, `::test_v3_adc_pin_off_adc1_rejected`, `::test_vcc_monitor_requires_threshold_and_divider`, `::test_vcc_monitor_absent_by_default`, `::test_v3_adc_full_scale_bounds`, `::test_v3_adc_full_scale_default` | covered |
| SDL-V4 | `TS::test_v4_threshold_above_adc_range_rejected`, `::test_v4_limit_follows_divider_and_full_scale` | covered |
| SDL-V5 | `TS::test_v5_buffer_depth_accepted`, `::test_v5_buffer_depth_not_power_of_two_rejected`, `::test_v5_buffer_depth_out_of_range_rejected`, `::test_psram_ring_codegen` (default) | covered |
| SDL-V6 | `TS::test_v6_sync_interval_overridable`, `::test_defaults`, `::test_v6_negative_sync_interval_rejected`, `::test_v6_zero_and_long_interval_without_warning_as_is` | covered |
| SDL-V7 | `TS::test_v7_can_ports_bare_ids_get_sequential_source_tags`, `::test_v7_can_ports_explicit_source`, `::test_v7_can_ports_without_can_gateway_rejected` | covered |
| SDL-V8 | `TS::test_v8_card_power_pin_must_differ`, `::test_v8_adc_pin_must_differ_from_spi`, `::test_distinct_pins_accepted` | covered |
| SDL-V9 | `tests/test_platform_limits.py::test_platform_rejected` (parametrized over `sd_logger`: ESP8266, ESP32-Arduino); `TS::test_v9_variant_and_idf_floor` (ESP32-S3 variant, IDF 5.4) | covered |
| SDL-V11 | `TS::test_v11_source_zero_rejected`, `::test_v11_duplicate_port_rejected`, `::test_v11_duplicate_source_tag_rejected`, `::test_v11_explicit_tag_colliding_with_a_default_rejected` | covered |
| SDL-V12 | `TS::test_v12_tapped_port_needs_log_tap`, `::test_v12_accepts_ports_with_log_tap`, `::test_v12_noop_without_can_ports` | covered |
| SDL-V13 | `TS::test_v13_can_port_label_defaults_to_the_interface_number`, `::test_v13_the_interface_number_follows_declaration_order_not_the_id`, `::test_v13_explicit_label_wins`, `::test_v13_an_explicit_label_that_collides_with_a_default_is_rejected`, `::test_v13_label_accepted`, `::test_v13_bad_label_rejected`, `::test_v13_duplicate_label_across_can_ports_rejected`, `::test_v13_duplicate_label_across_can_ports_and_sources_rejected`, `::test_v13_a_port_id_no_longer_has_to_be_a_usable_label`, `::test_label_trailing_newline_cannot_collide_after_sanitization` | covered |
| SDL-V14 | `TS::test_v14_sources_accepted`, `::test_v14_tag_zero_is_allowed_for_a_declared_source`, `::test_v14_unknown_kind_rejected`, `::test_v14_kind_is_case_insensitive`, `::test_v14_tag_out_of_range_rejected`, `::test_v14_tag_colliding_with_a_can_port_rejected`, `::test_v14_duplicate_tag_within_sources_rejected`, `::test_source_table_rejects_256_entries`, `::test_source_table_accepts_255_entries` | covered |
| SDL-V15 | `TS::test_v15_esphome_logs_requires_a_logger_block`, `::test_v15_accepts_a_config_with_a_logger`, `::test_v15_noop_without_esphome_logs` | covered |
| SDL-V16 | `TS::test_v16_warns_when_the_logger_is_more_restrictive`, `::test_v16_quiet_when_the_logger_is_permissive_enough` | covered |
| SDL-V17 | `TS::test_v17_warns_when_the_task_log_buffer_is_disabled`, `::test_v17_quiet_with_a_task_log_buffer` | covered |
| SDL-V18 | `TS::test_v18_defaults`, `::test_v18_config_level_is_accepted`, `::test_v18_buffer_depth_accepted`, `::test_v18_buffer_depth_not_power_of_two_rejected`, `::test_v18_buffer_depth_out_of_range_rejected` | covered |
| SDL-V19 | `TS::test_v19_power_cycle_defaults_on_with_a_card_power_pin`, `::test_v19_power_cycle_defaults_off_without_one`, `::test_v19_power_cycle_true_without_a_pin_rejected`, `::test_v19_power_cycle_can_be_declined_with_a_pin_present`, `::test_v19_power_cycle_false_without_a_pin_accepted` | covered |
| SDL-V20 | `TS::test_v20_delays_accepted`, `::test_v20_delays_out_of_range_rejected`, `::test_v20_both_delays_are_range_checked`, `::test_v20_max_delay_below_initial_rejected`, `::test_v20_max_delay_equal_to_initial_accepted` | covered |
| SDL-V21 | `TS::test_v21_warns_that_retries_never_format`, `::test_v21_quiet_without_format_if_mount_failed` | covered |
| SDL-V22 | `TS::test_v22_collection_requires_wifi`, `::test_v22_accepts_a_config_with_wifi`, `::test_v22_noop_without_collection`, `::test_v22_disabled_collection_does_not_need_wifi`, `::test_v22_still_fires_when_the_block_is_re_enabled`, `::test_v22_serve_false_does_not_need_wifi`, `::test_v22_still_fires_when_serve_is_turned_back_on`, `::test_v22_ethernet_does_not_satisfy_the_wifi_requirement` | covered |
| SDL-V23 | `TS::test_max_file_seconds_absent_by_default`, `::test_v23_max_file_seconds_accepted`, `::test_v23_max_file_seconds_accepts_the_string_form`, `::test_v23_max_file_seconds_out_of_range_rejected`, `::test_v23_max_file_seconds_sub_second_precision_rejected`, `::test_v23_max_file_seconds_non_finite_rejected`, `::test_v23_max_file_seconds_boolean_rejected`, `::test_v23_time_and_size_bounds_coexist` | covered |
| SDL-V24 | `TS::test_v24_retention_percent_accepted`, `::test_v24_retention_percent_out_of_range_rejected`, `::test_collection_defaults` | covered |
| SDL-V25 | `TS::test_v25_port_colliding_with_web_server_rejected`, `::test_v25_collision_with_the_web_server_default_port_rejected`, `::test_v25_distinct_ports_accepted`, `::test_v25_noop_without_web_server`, `::test_v25_noop_without_collection`, `::test_v25_disabled_collection_may_name_the_web_server_port`, `::test_v25_still_fires_when_the_block_is_re_enabled`, `::test_v25_serve_false_may_name_the_web_server_port`, `::test_v25_web_server_given_as_a_list_is_still_checked`, `::test_v25_web_server_list_without_a_collision_accepted` | covered |
| SDL-V26 | `TS::test_v26_max_chunks_accepted`, `::test_v26_max_chunks_defaults_to_256`, `::test_v26_the_schema_default_matches_the_headers_own_fallback`, `::test_v26_max_chunks_out_of_range_rejected`, `::test_v26_max_chunks_accepts_the_string_form`, `::test_v26_max_chunks_non_integer_rejected`, `::test_v26_max_chunks_boolean_rejected`, `::test_v26_max_chunks_fractional_rejected`, `::test_v26_max_chunks_non_finite_rejected`, `::test_v26_nan_is_rejected_as_a_config_error`, `::test_v26_max_chunks_is_a_collection_key_not_a_top_level_one` | covered |
| SDL-V27 | `TS::test_v27_busy_timeouts_accepted`, `::test_v27_busy_timeouts_out_of_range_rejected`, `::test_v27_both_budgets_are_range_checked` | covered |
| SDL-V28 | `TS::test_v28_max_busy_below_initial_rejected`, `::test_v28_max_busy_equal_to_initial_accepted` | covered |
| SDL-V29 | `TS::test_v29_confine_bytes_accepts_data_sizes`, `::test_v29_confine_bytes_rejects_zero_negative_and_absurd_sizes`, `::test_v29_confine_bytes_accepts_cards_above_32_gib`, `::test_v29_confine_bytes_must_be_a_sector_multiple`, `::test_size_nonfinite_is_invalid` | covered |
| SDL-V30 | `TS::test_hardware_spi_bus_rejected`, `::test_software_spi_bus_accepted` | covered |
| SDL-V31 | `TS::test_adc_sensor_with_vcc_monitor_rejected`, `::test_adc_sensor_without_vcc_monitor_accepted`, `::test_vcc_monitor_without_adc_sensor_accepted` | covered |
| SDL-V32 | `TS::test_wl_sector_size_and_spi_trace_codegen`, `::test_wl_sector_size_4096_warns_about_ff_max_ss_4096`, `::test_wl_sector_size_without_explicit_4096_is_quiet` | covered |
| SDL-V33 | `TS::test_max_file_size_units`, `::test_max_file_size_too_small_rejected`, `::test_size_nonfinite_is_invalid`, `::test_recovery_max_attempts_accepted`, `::test_recovery_max_attempts_out_of_range_rejected`, `::test_can_ports_empty_list_rejected`, `::test_sources_empty_list_rejected`, `::test_unknown_key_rejected`, `::test_v33_max_file_size_ceiling` | covered |
| SDL-V34 | `TS::test_action_source_accepts_a_declared_label`, `::test_action_source_rejects_an_undeclared_label` | covered |
| SDL-V35 | `TS::test_defaults`, `::test_v35_spi_trace_depth_accepted`, `::test_v35_spi_trace_depth_rejected`, `::test_wl_sector_size_and_spi_trace_codegen` | covered |
| SDL-V36 | `TS::test_v36_serving_wifi_heap_codegen` | covered |
| SDL-V37 | `TS::test_v37_uncollected_files_needs_the_collection_server`, `::test_v37_accepts_the_server_and_the_other_sensors_without_it`, `::test_v37_entity_platform_without_an_entity_is_rejected` | covered |
| SDL-W-1 | `test_log_format.cpp: the_block_buffer_only_ever_offers_whole_sectors`, `consuming_a_flush_keeps_the_sub_sector_remainder`, `a_full_pass_of_records_stays_sector_aligned_end_to_end`, `the_pad_line_puts_the_stream_on_a_sector_boundary`; `TCS::test_sdl_w1_only_closing_flush_can_write_partial_sectors`; `glue: sdl_w1_open_append_and_sector_writes`, `sdl_w1_short_write_retries_the_remainder_to_a_sector_boundary` | covered |
| SDL-W-2 | `glue: sdl_w2_writer_sync_cadence`, `sdl_w2_sync_cadence_reads_the_clock_after_the_drain`, `sdl_w2_writer_pass_is_bounded_under_an_endless_producer`, `sdl_w2_writer_waits_on_a_backlog_it_cannot_write`, `sdl_w2_batch_waits_for_eight_sectors_and_carries_line_suffix`, `sdl_w2_batch_ages_from_first_full_sector`, `sdl_w2_sync_flushes_a_young_sector_and_keeps_partial_tail`; `TCS::test_sdl_w2_codegen_does_not_enable_immediate_fsync`; `TS::test_v10_immediate_fsync_validates_as_is` | partial. **GAP (bench)**: a hard cut mid-run loses at most the records committed since the last fsync (FATFS power-loss behaviour; no host fake can show it). |
| SDL-W-3 | `glue: sdl_w3_mount_allocation_unit_is_16k`; `TCS::test_sdl_w3_no_preallocation_as_is` | covered |
| SDL-W-4 | `TCS::test_fsync_failure_enters_the_single_failure_path_and_counts_buffered_records`; `TSR::test_each_close_reason_is_read_back` (reader side); `glue: sdl_w4_close_orders_flush_sync_close_seal`, `sdl_w4_sync_failure_never_seals`, `sdl_w4_rotation_through_maybe_rotate_seals_and_opens_successor` (rotation driven through `maybe_rotate_()` past the size and the time bound) | covered |
| SDL-W-5 | `test_torn_seal.cpp: torn_seal_R1_R2_a_clean_close_is_never_written`, `torn_seal_R1_a_power_cut_between_lines_gets_a_close`, `torn_seal_R1_a_torn_last_line_is_dropped`, `torn_seal_R1_a_nul_padded_tail_is_dropped`, `torn_seal_R1_a_torn_close_line_is_replaced`, `torn_seal_R1_no_timed_line_seals_at_zero`, `torn_seal_R2_idempotent_a_second_boot_changes_nothing`, `torn_seal_R3_a_read_error_writes_nothing`, `torn_seal_R3_each_failing_step_is_named_and_the_next_boot_recovers` | partial. **GAP (bench)**: power-cut while logging, reboot, the fetched chunk ends `close recovered` (F2c R1 HIL). |
| SDL-W-6 | `TCS::test_fsync_failure_enters_the_single_failure_path_and_counts_buffered_records`; `glue: sdc14_card_warning_on_loop_and_recovery`; `test_log_format.cpp: unflushed_frame_records_survive_partial_write_accounting_until_their_line_finishes`; `glue: sdl_w6_failure_accounts_before_reset_and_arms_ladder`, `sdl_w6_rotation_successor_open_failure_enters_failed`, `sdl_card_full_with_retention_off_stops_without_recovery` | covered |
| SDL-W-7 | `test_write_failure_recovery.cpp: write_failure_without_spi_traffic_stops_recovery`, `write_failure_with_any_spi_traffic_keeps_the_ladder`, `write_failure_without_a_bounce_buffer_keeps_the_ladder`, `write_failure_trace_summary_pins_the_failing_span`; `glue: sdl_w7_no_bus_traffic_stops_configured_recovery`, `sdl_w7_write_failure_without_a_bounce_buffer_arms_the_ladder`; `test_write_failure_recovery.cpp: write_failure_enospc_takes_precedence_over_spi_traffic` | covered |
| SDL-W-8 | `glue: sdl_w8_boot_without_card_arms_ladder_and_logs_once_a_card_appears` (extracted boot mount branch, then the writer's ladder with a faked mount); `sdc7_writer_creation_failure_releases_card` (writer creation failure, not the acceptance) | partial. **GAP (bench)**: boot with no card, insert a real one, logging starts without a reboot. |
| SDL-W-9 | `glue: sdl_w9_unmounted_push_counts_one_and_writer_drains_nothing`, `sdl_w9_unmounted_tap_records_stay_queued_and_overflow_at_the_tap_ring`, `sdc10_tap_queues_expire_while_unmounted`, `sd_tap_ignores_switch`, `sdc7_writer_creation_failure_releases_card` | covered. The `tap_dropped` increment itself is the gateway's (`log_tap_`). |
| SDL-W-10 | `test_recovery_policy.cpp: recovery_default_constructed_is_disabled`, `recovery_configure_clamps_max_below_initial`, `recovery_arm_schedules_first_retry`, `recovery_due_is_exact_at_the_deadline`, `recovery_arm_while_waiting_does_not_restart_the_ladder`, `recovery_ladder_doubles_to_the_cap`, `recovery_ladder_does_not_overflow_at_a_huge_cap`, `recovery_unlimited_never_exhausts`, `recovery_budget_spends_exactly_max_attempts`, `recovery_exhausted_is_never_due_again`, `recovery_reset_clears_the_ladder_and_the_budget`, `recovery_deadline_across_the_millis_wrap`, `recovery_ladder_across_the_millis_wrap` | covered |
| SDL-W-11 | `test_recovery_policy.cpp: recovery_first_attempt_remounts_without_resetting`, `recovery_second_attempt_resets_at_the_configured_budget`, `recovery_reset_can_be_turned_off_entirely`; `glue: sdl_w11_recovery_never_formats_and_power_requires_both` | covered |
| SDL-W-12 | `test_card_reset.cpp: card_reset_crc7_matches_the_spec_vectors`, `card_reset_clean_card_reaches_idle`, `card_reset_waits_out_a_busy_card`, `card_reset_needs_two_nonzero_bytes_to_call_a_card_ready`, `card_reset_ends_an_open_multi_block_write`, `card_reset_open_write_that_is_also_busy`, `card_reset_reports_still_busy_rather_than_dead`, `card_reset_absent_card_is_mute_not_busy`, `card_reset_card_that_answers_but_never_idles`, `card_reset_reports_the_status_byte`, `card_reset_aborts_mid_busy_wait` (each clause asserted at the `card_reset()` core with a fake `aborted()`) | partial. **GAP (compile/bench)**: the production adapter's `dying_` → `aborted()` wiring (`run_card_reset_`) and the 400 kHz raw device with CS driven by hand. |
| SDL-W-13 | `test_recovery_policy.cpp: recovery_second_attempt_resets_at_the_configured_budget`, `recovery_busy_budget_doubles_then_clamps`, `recovery_busy_budget_clamp_does_not_overflow`, `recovery_success_rearms_the_reset_ladder`, `recovery_exhausted_budget_stops_the_reset_ladder_too`, `recovery_final_attempt_gets_its_full_busy_budget` | covered |
| SDL-W-14 | `test_card_reset.cpp: card_probe_ready_accepts_a_latched_but_working_card`, `card_probe_ready_refuses_a_card_still_powering_up`, `card_probe_ready_refuses_an_absent_card`, `card_probe_ready_refuses_a_card_that_answers_but_will_not_read`, `card_probe_ready_accepts_a_card_whose_sector_zero_is_not_a_boot_record`, `card_probe_ready_does_not_need_cmd8_to_recover_a_v1_card`; `glue: sdl_w14_idle_override_preserves_every_other_response_bit`, `sdl_w14_latched_idle_retry_only_after_a_usable_probe` (the retry decision, with a scripted init) | partial. **GAP (bench)**: a latched card mounts and logs again. |
| SDL-W-15 | `glue: sdc11_rotation_preserves_text_loss`, `sdl_w15_full_pending_drop_table_waits_for_sync`; `TCS::test_outage_marker_baselines_are_not_reset_by_a_new_file_header`; `test_log_format.cpp: drop_marker_baseline_survives_a_simulated_outage`; `glue: sdl_w15_all_loss_baselines_survive_header_as_is` | covered |
| SDL-W-16 | `glue: sdl_w16_monitor_requires_two_consecutive_low_samples`, `sdl_w16_monitor_start_uses_sd_vcc_monitor_priority`; `sdl_w16_monitor_failed_read_breaks_the_low_streak_and_is_counted`, `sdl_w16_monitor_blind_after_failed_reads_warns_logs_once_and_recovers` | partial. **GAP (bench)**: a real sag ends the file in `#close,…,emergency` (needs hold-up, #86). |
| SDL-W-17 | `glue: sdc12_monitor_task_creation_failure_visible`, `sdc12_monitor_warning_survives_healthy_card`; `sdl_w17_adc_initialization_failures_disable_monitor_visibly` | covered |
| SDL-W-18 | `glue: sdc5_emergency_notifies_frozen_writer`, `sdc3_task_retirement_cannot_overlap_notification`; `sdl_w18_request_only_notifies_without_card_access` | covered |
| SDL-W-19 | `glue: sdl_w19_emergency_orders_gate_drain_unmount_power`, `sdl_w19_emergency_syncs_before_a_bounded_ring_drain`, `sdl_w19_clean_close_drains_the_whole_ring_without_the_budget`, `sdl_w19_emergency_initial_sync_spends_the_shared_drain_budget`, `sdl_w19_emergency_initial_sync_failure_skips_the_drain`, `sdl_w19_writer_pass_leaves_the_drain_on_dying`, `sdl_card_full_syncs_at_entry_on_cadence_and_at_emergency_close` | partial. **GAP (bench)**: sag test with hold-up (#86). |
| SDL-W-20 | `glue: sdl_w20_dying_blocks_rotation_retention_and_recovery`, `sdl_w20_dying_refuses_latched_idle_probe` | covered |
| SDL-W-21 | `glue: sdc3_teardown_waits_for_close`; `sdl_w21_shutdown_requests_clean_without_blocking` | covered |
| SDL-W-22 | `glue: sdl_stats_report_port_and_record_high_water_after_drain` | covered |
| SDL-W-23 | `glue: sdl_writer_runs_at_loop_priority`; `tests/ci_custom/test_task_priorities.py` | covered for priority wiring |
| SDL-W-24 | `glue: sdl_mount_discards_before_opening_the_first_log`, `sdl_mount_retention_keeps_newest_indexed_chunk`, `sdl_retention_skips_failed_unlink_within_tier`, `sdl_card_full_retries_same_block_after_discard`, `sdl_card_full_holds_final_rotation_flush_until_retention_cadence`, `sdl_card_full_syncs_at_entry_on_cadence_and_at_emergency_close`, `sdl_card_full_hold_updates_status_and_warning`; `test_write_failure_recovery.cpp: card_full_action_requires_retention_and_an_available_victim_to_retry`; `test_status_json.cpp: status_json_reports_active_card_full_hold`; `TCS::test_status_route_reads_card_full_hold_state_and_counters` | partial. **GAP (bench)**: full-card hold and resume on hardware. |
| SDL-W-25 | `glue: sdl_tap_full_record_ring_keeps_records_until_the_writer_resumes`, `sdl_tap_both_rings_full_only_the_tap_ring_drops`, `sdl_tap_expiry_clock_refreshes_only_on_progress`, `sdl_tap_full_record_ring_shares_freed_slots_between_queues`; `test_observe.cpp: observe_ring_peek_leaves_the_record_until_commit` | covered |
| SDL-COL-1 | `test_collection_policy.cpp: collection_only_sealed_chunks_are_servable`, `collection_mark_serving_needs_a_tracked_non_open_chunk`, `collection_confirm_never_touches_the_open_chunk`, `collection_add_rejects_a_second_open_chunk`; `glue: sdl_col9_production_gate_refuses_after_unmount` (production grant: SEALED once, OPEN and CONFIRMED refused) | covered |
| SDL-COL-2 | `test_collection_policy.cpp: collection_seal_closes_the_open_chunk`, `collection_seal_refuses_anything_but_the_open_chunk`, `collection_restate_sealed_bytes_after_a_boot_seal`; `glue: sdl_w4_close_orders_flush_sync_close_seal`, `sdl_w4_sync_failure_never_seals` | covered |
| SDL-COL-3 | `glue: sdc2_remount_drops_overlapping_confirm`, `sdc2_old_generation_cannot_confirm_replacement_card`; `test_collection_concurrency.cpp: sdlog_confirm_queue_models_the_freertos_semantics`, `sdlog_confirm_intents_survive_a_second_producer` | covered |
| SDL-COL-4 | `test_collection_policy.cpp: collection_confirm_promotes_a_sealed_chunk`, `collection_confirm_is_idempotent`, `collection_confirm_of_a_discarded_seq_does_not_resurrect_it`; `TCS::test_a_successful_confirm_is_exactly_200_and_never_204`; puller side: `tests/sd_logger/test_collect.py::test_a_confirm_never_precedes_the_verified_bytes_on_disk`, `::test_the_wire_order_is_serve_then_confirm`; `glue: sdl_col4_handler_confirms_on_enqueue_and_a_failed_rename_is_counted` | covered |
| SDL-COL-5 | `test_collection_policy.cpp: collection_retention_is_off_until_configured`, `collection_next_victim_arms_at_the_threshold_not_before`, `collection_next_victim_prefers_the_oldest_confirmed`, `collection_next_victim_takes_a_confirmed_chunk_newer_than_every_sealed_one`, `collection_next_victim_falls_back_to_the_oldest_sealed`, `collection_next_victim_is_never_the_open_chunk`, `collection_next_victim_skips_a_chunk_being_served`, `collection_next_victim_skips_a_served_chunk_in_the_sealed_fallback`, `collection_next_victim_across_the_seq_wrap`, `collection_every_chunk_confirmed_drains_oldest_first_and_costs_nothing`, `collection_index_pressure_overwrites_the_oldest_sealed_chunk`, `collection_index_pressure_falls_back_when_confirmed_is_busy`; `glue: sdl_rotation_keeps_the_newest_chunks_tracked_without_confirms`, `sdl_rotation_retries_unlink_in_both_tiers_with_a_serving_guard`, `sdl_index_pressure_checks_write_guards_and_bounds_unlink_attempts`, `sdl_mount_counts_ambiguous_surplus_without_pruning`, `sdl_open_reclaims_space_below_index_capacity`, `sdl_mount_open_stops_when_only_the_newest_chunk_can_be_reclaimed`, `sdl_open_retries_after_space_reclaim_at_rotation`, `sdl_open_bounds_space_reclaims_and_keeps_retention_guards`, `sdl_rotation_with_an_occupied_target_does_not_reclaim`; `test_collection_concurrency.cpp: sdlog_retention_never_unlinks_a_chunk_a_reader_holds` | covered |
| SDL-COL-6 | `test_collection_policy.cpp: collection_discard_of_a_confirmed_chunk_is_not_a_gap`, `collection_discard_of_a_sealed_chunk_bills_the_gap`, `collection_every_chunk_sealed_over_threshold_is_billed_as_loss`, `collection_a_confirm_mid_run_punctures_the_window_without_widening_the_loss`, `collection_discard_window_spans_the_seq_wrap`, `collection_unordered_discard_window_merges_endpoints_and_billing`, `collection_take_pending_discards_clears_the_window_but_not_the_totals`; `test_log_format.cpp: the_gap_line_is_the_documented_shape`; `TSR::test_a_punctured_window_never_claims_the_seqs_inside_it`, `::test_a_window_that_straddles_the_seq_wrap_is_not_the_whole_card`, `::test_a_healthy_run_carries_no_gap_markers` | covered |
| SDL-COL-7 | `test_collection_policy.cpp: collection_clear_forgets_the_chunks_but_not_the_losses`; `glue: sdl_col7_gap_restatement_depends_on_written_bytes` | covered |
| SDL-COL-8 | `glue: sdl_col8_backpressure_threshold_and_sleep_budget` | partial. **GAP (bench)**: `dropped == 0` during a transfer at production load. |
| SDL-COL-9 | `glue: sdl_mount_scan_prunes_unordered_surplus_before_clock_and_open`, `sdl_mount_prune_stops_as_soon_as_the_logger_is_dying`, `sdl_confine_format_finishes_the_mount_before_opening`; `test_collection_concurrency.cpp: sdlog_serving_gate_refuses_every_transfer_while_the_card_is_down`, `sdlog_no_transfer_is_granted_after_the_unmount_drain`; `glue: sdc1_reader_outlives_drain_deadline`, `sdc1_raw_transfer_cancels_before_next_card_read`; `sdl_w19_emergency_orders_gate_drain_unmount_power`, `sdl_col9_production_gate_refuses_after_unmount` | covered |
| SDL-COL-10 | `test_collection_policy.cpp: collection_rotation_is_unbounded_until_configured`, `collection_rotates_exactly_at_the_size_bound`, `collection_rotates_exactly_at_the_time_bound`, `collection_either_bound_rotates`, `collection_a_zero_bound_is_unbounded_not_immediate`, `collection_time_bound_does_not_overflow_thirty_two_bits`; `glue: sdl_w4_rotation_through_maybe_rotate_seals_and_opens_successor` (the per-record wiring: one below each bound nothing happens, at it the file rotates) | covered |
| SDL-COL-11 | `glue: sdl_col11_transfer_pauses_on_a_low_heap_and_ends_if_it_stays_low` | partial. The 503 before the grant is checked on the bench only. |
| SDL-E-1 | `test_log_state.cpp`; `glue: sdl_e1_state_entities_agree_and_publish_changes_only`, `sdl_e1_failure_reason_is_out_before_the_file_closes` | partial. **GAP**: the publish after a failed setup has no test. |
| SDL-E-2 | `glue: sdl_e2_card_fill_sensor_reads_the_fill_at_mount_without_retention` | covered |
| SDL-E-3 | `glue: sdl_e3_number_entities_publish_changes_and_unknown_without_a_card`, `sdl_e3_a_block_held_at_the_close_counts_as_lost` | covered |

Behaviour pinned by tests without a requirement of its own:

| ID | Behaviour and tests | Status |
|---|---|---|
| S10 | Range GET reads from a 512-byte boundary into the aligned staging block and skips the preceding bytes. `test_collection_policy.cpp: collection_odd_range_is_aligned_and_byte_exact` | Host covered. DMA allocation requires a bench check. |
| S11 | Each writer stall warning emits at most once per second and reports suppressed events on its next emission. `glue: sd_stall_warning_reports_suppressed_events_after_one_second` | Host covered. |
| S12 | VCC sag logs use integer millivolts. `glue: sdl_w16_monitor_requires_two_consecutive_low_samples` | Host covered. Stack usage on a real sag requires a bench check. |
| S13 | The HTTP staging block and writer stack use fixed storage. The writer seals and parks during format, then resumes on the same task. `glue: sd_format_parks_and_resumes_the_same_static_writer`, `sd_failed_format_restarts_recovery` | Host covered. Format handoff and server retry under memory pressure require a bench check. |
| S14 | Record and text rings and the write block are sized at code generation. Stats use the component interval scheduler and server retry uses the loop start time. `glue: sd_stats_registers_only_a_nonzero_interval`, `sdl_w2_writer_sync_cadence`, `sdl_w2_writer_pass_is_bounded_under_an_endless_producer`, `sdl_w2_writer_waits_on_a_backlog_it_cannot_write`, `TS` | Stats scheduling, writer sync and validation covered. Firmware fixtures exercise generated storage and the format action. |
| S15 | Schema extraction exposes the existing primitive and gateway port types. Protocol bytes and rendered names retain their existing formats. `TS::test_language_schema_can_port_ref_is_use_id`, `test_card_reset.cpp: card_reset_crc7_matches_the_spec_vectors`, `test_clock_basis.cpp`, `test_status_json.cpp` | Host covered; schema extraction only for the port reference. |
| S16 | Index waits are checked every second. Each stalled acquisition increments `index_lock_stalls` and emits one warning. A timed-out HTTP acquisition returns 503 before sending the response. Writer updates and transfer cleanup wait until they acquire the lock. The debug freeze loop checks every writer poll period. `glue: sd_index_stall_returns_busy_and_writer_keeps_waiting`, `sd_collection_snapshot_and_status_share_the_sealed_index`, `sd_debug_freeze_polls_for_shutdown_without_notification`, `test_status_json.cpp` | Host covered with a contending thread. |
| S17 | Retry state precedes stale failure causes and each attempt starts with the cause cleared. The route table size is checked at compile time. `glue: sd_retrying_clears_previous_scan_failure`, `sd_failed_format_restarts_recovery` | Host covered. |

## 11. Open items

- **One record can be counted twice at shutdown (dual core only).** If the tap drain has peeked a record when
  `emergency_close_()` takes its snapshot, it can be counted as a shutdown loss and also be written or counted
  again. At most one per stop; by reading only, not reproduced
  ([#317](https://github.com/kipp-ing/ESPCars/issues/317)). Documented limit.
- **Boot limit with WiFi on a single core** ([#318](https://github.com/kipp-ing/ESPCars/issues/318)). From CAN
  start until the log opens nothing drains the taps, and `esp_wifi_start()` then keeps the core for about 0.6 s,
  mostly in PHY calibration, so neither the tap drain nor the writer runs. A tap ring overflows meanwhile and
  counts in `tap_dropped`. ESP32-C5, two ports, about 8000 frames/s: 6100-6700 records once per boot, about
  1700 of them before the log opens. Starting CAN after WiFi would lose the same frames uncounted.
- **Gap when WiFi connects, single core** ([#334](https://github.com/kipp-ing/ESPCars/issues/334)). Deriving the
  WPA2 key from the passphrase keeps the core in the WiFi task for about 0.1 s. Same board and load: 325-350
  records per connect after boot, in `tap_dropped`. The `can_gateway` observation rings overflow in the same gap, about
  300 frames per port in `observe_overflow`. Accepted: the tap drain stays below LIN and WiFi, because the buses
  matter more than the log.
- **S15** has no test for the schema-extraction half.
- **Bench gaps** of §10 (power cut, sag with hold-up, card inserted after boot, latched card, full card).

## 12. References

- FATFS on ESP-IDF, `CONFIG_FATFS_IMMEDIATE_FSYNC`, partition size:
  https://docs.espressif.com/projects/esp-idf/en/stable/esp32c6/api-reference/storage/fatfs.html
- SD over SPI, clock limit and bus order:
  https://docs.espressif.com/projects/esp-idf/en/latest/esp32c6/api-reference/peripherals/sdspi_host.html
- C6 delay between bus init and mount: https://esp32.com/viewtopic.php?t=38014 ,
  https://github.com/espressif/esp-idf/issues/1362
- SD write latency spikes: https://esp32.com/viewtopic.php?t=30232
- VCC monitoring and hold-up: https://esp32.com/viewtopic.php?t=6855 ,
  https://forums.raspberrypi.com/viewtopic.php?t=253104

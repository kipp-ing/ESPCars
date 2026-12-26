# Using `sd_logger` — a bus datalogger in an ESPHome project

Supported variants are **ESP32-C5 and ESP32-C6** with **ESP-IDF 5.5 or later**.

A practical guide: what the component does, how a project is actually put
together, and the end-to-end workflow from a wired-up card to a checked-out
`.LOG` file on your desk. For *why* it is built this way — the ring/writer
split, the write format, the chunk lifecycle — see
[`sd_logger-spec.md`](sd_logger-spec.md) and
[`sdlog-collection-design.md`](sdlog-collection-design.md). This document only
covers the *how*.

## 1. The shape of it

```
producers (ISR / lambda / action)     writer task              collection server (optional)
──────────────────────────────────    ──────────────────────    ────────────────────────────
sd_logger.log / can_gateway tap  ──▶  [ RAM ring ] ──▶ drain ──▶  FAT file, one line per record
                                        f_sync on a bounded          ▼ seal (rotate/close)
                                        cadence, never per write   SEALED chunk ──▶ served over
                                                                    WiFi, confirmed, renamed .UPL
```

`sd_logger` is a **sink**, never a source. It never transmits on any bus (a
repo-wide rule; the whole point of a datalogger is to be safe to leave running).
Producers push fixed 20-byte records into a RAM ring from ISR/loop context;
a dedicated writer task drains the ring and formats records directly into a
FAT file, so an SD write-latency spike lands on the writer task, never on the
CAN forwarding ISR or the LIN task. Everything else in this guide — chunk
rotation, retention, the collection server — sits downstream of that one
invariant.

Two things make this different from a normal ESPHome sensor component:

- **There is nothing to decode.** `sd_logger` writes raw CAN/LIN frames, its
  own action's data, and (optionally) ESPHome's own log — one typed CSV line
  per record — into a file on the card. It publishes no entities; what comes
  back is a file, read with `script/sdlog.py` on your workstation.
- **The card is the buffer, not RAM.** There is no PSRAM on the ESP32-C6, so
  the 40–80 KB RAM ring only has to absorb one SD latency spike (hundreds of
  ms); the card absorbs hours. "Store everything all the time" is bounded by
  either card size or by collection keeping up — see §3.5.

## 2. The three things a working setup needs

1. **A card wired to four free GPIO in SPI mode** (`clk`/`mosi`/`miso`/`cs`) —
   SD-over-SPI, capped at 20 MHz. FAT32, one partition, formatted
   (`format_if_mount_failed: true` is a recovery switch, not a routine one).
2. **Firmware YAML** — `sd_logger:` (the card + writer) fed by one or more of
   its three shipped sources: the generic `sd_logger.log` action, a native
   `can_gateway` tap, or ESPHome's own log — plus, optionally, `collection:`
   to serve chunks over WiFi.
3. **`script/sdlog.py`** on your workstation to read a card back — a `.LOG`
   file is a plain, self-describing CSV with a legend in its own header, but
   parsing the delta-coded timestamp column by eye is not something to
   attempt; that is what the reader is for.

## 3. Workflow, step by step

### 3.1 Wire the card, write the `sd_logger:` block

```yaml
external_components:
  - source: github://kipp-ing/ESPCars@v0.2
    components: [sd_logger]

sd_logger:
  id: sd_log
  clk_pin: GPIO21
  mosi_pin: GPIO22
  miso_pin: GPIO20
  cs_pin: GPIO15
  clock: 10MHz              # capped at 20MHz over SPI — start lower with long/flying leads
  buffer_depth: 4096        # records in the RAM ring; raise it on a config that taps a busy bus
  sync_interval: 1s         # bounded fsync cadence => max data-loss window on a hard cut
  max_file_size: 4MB        # rotation threshold — 1-4MB chunks are the collection sweet spot
  max_file_seconds: 60s     # the *other* rotation bound: a quiet bus still seals a chunk
```

`clk_pin`/`mosi_pin`/`miso_pin`/`cs_pin` are the only required keys — a
config with just those and nothing feeding it will mount the card and write
nothing, which is a legal (if pointless) starting point to prove the wiring
before adding a source.

### 3.2 Feed it — pick one or more sources

- **The generic action, `sd_logger.log`** — works from any automation, no
  other component required. This is the only path for LIN today (the native
  `linbus` tap is designed but not built — see §5's `sources:` entry):

  ```yaml
  sources:
    - tag: 5
      kind: lin
      label: lin

  # in a linbus on_frame: automation, or any interval/lambda
  - sd_logger.log:
      source: lin           # a declared label, or the bare numeric tag
      can_id: !lambda "return frame.id;"
      data: !lambda "return frame.data;"
  ```

- **The native `can_gateway` tap (S2)** — a per-port ring filled in the RX
  ISR, so `t_us` is stamped at capture and forwarded/filtered/**shed** frames
  are all captured (the `s` flag is what makes a shed frame visible — the
  reason this tap exists). Needs `log_tap: true` on the gateway port; without
  it `sd_logger`'s own config validation rejects the config rather than
  logging silence:

  ```yaml
  can_gateway:
    id: gw
    ports:
      - id: seg1
        log_tap: true          # required — see V12 in §5
        # ...
      - id: seg2
        log_tap: true

  sd_logger:
    can_ports:
      - seg1                   # bare id: source tag = position (1), label = C1
      - port: seg2
        source: 9               # optional explicit tag
        label: diag              # optional explicit label, <=8 chars
  ```

- **ESPHome's own log (S4)** — every captured line lands as an `X` record in
  the same file, inline with the traffic it explains. Needs a `logger:`
  block (V15) and reads what `logger.level` already let through (V16):

  ```yaml
  logger:
  sd_logger:
    esphome_logs:
      level: INFO
      buffer_depth: 32
  ```

Every producer stamps a 1-byte tag; `can_ports:`/`sources:` name it once so
the file's `#src` header maps it to a type letter and a short label instead
of a bare number meaningful only next to the YAML that produced it. Tag `0`
is the `sd_logger.log` action's own default — declare it under `sources:` to
give the action's own records a name too (`common.yaml`'s `label: act`).

### 3.3 Flash, and confirm from the log

One flashing step — unlike `uds`, there is no separate catalog. `dump_config`
states what was actually found at boot:

```
[C][sd_logger:XXX]: SD logger:
[C][sd_logger:XXX]:   SPI: clk=21 mosi=22 miso=20 cs=15 @ 10000000 Hz
[C][sd_logger:XXX]:   mount=/sdcard buffer_depth=4096 sync_interval=1000ms
[C][sd_logger:XXX]:   max_file_size=4194304 B  mounted=yes
[C][sd_logger:XXX]:   max_file_seconds=60 s (rotation takes whichever bound fires first)
[C][sd_logger:XXX]:   recovery: retry in 1000 ms, max_attempts=0, power_cycle=no
[C][sd_logger:XXX]:   recovery: in-band reset from attempt 2, busy budget 2000 ms doubling to 10000 ms
```

`mounted=NO (logging disabled)` is not fatal — a missing/failed card never
blocks boot, and `recovery:` (on by default) keeps retrying for as long as
the board runs (§6). With `statistics: {log_interval: 5s}` set, a periodic
line is the thing to watch on a bench:

```
[I][sd_logger:XXX]: records=41823 dropped=0 tap_dropped=0 text_dropped=0 card_dropped=0
                     bytes=1738562 file=L0000012 index_refused=0 mounted=1 capacity=healthy tap_hw=38 ring_hw=207
```

The four drop counters name **different bottlenecks and different fixes** —
never sum them: `dropped` is a producer that found the logger's own ring
full (raise `buffer_depth`), `tap_dropped` is the gateway's RX ISR finding a
tap ring full (raise `can_gateway`'s `log_tap_queue_depth`, or `buffer_depth` if
`ring_hw` is at its top: the tap rings hold what a full record ring cannot take), `text_dropped`
is a captured log line finding the text ring full (raise
`esphome_logs.buffer_depth`), `card_dropped` is what was lost because
there was no writable file at all — the card is gone, not merely slow, and
`mounted=0` is why. CAN tap records wait in their tap rings meanwhile, so
what overflows there during an outage counts in `tap_dropped`. `index_refused` is not a drop: it counts chunks the
collection index couldn't track even after trying to reclaim a confirmed
chunk (§3.5), which is a `collection.max_chunks` / collection cadence
question, never a throughput one. `tap_hw` is the highest combined RX and TX
tap occupancy observed on any one port since boot. `ring_hw` is the highest
record-ring occupancy since boot. Both are counts of records.

### 3.4 Read the file back

```bash
script/sdlog.py head    L0000012.LOG                        # the file's own #src/#types legend
script/sdlog.py check   L0000012.LOG                        # verdict: intact? anything dropped?
script/sdlog.py check   --strict /Volumes/SD/*.LOG           # a whole card, fail on any #drop/#gap/no-#close
script/sdlog.py extract L0000012.LOG --type C --label C1     # one interface as a plain decimal CSV
script/sdlog.py extract L0000012.LOG --type C --shed         # every shed frame: dropped before forwarding was attempted
```

`extract` refuses corrupt or unsupported `#sdlog` version fields with a reader
error, including non-ASCII digits and decimals too long for integer conversion.

A **shed** frame (`s` flag) is one the gateway dropped before it attempted
to forward it: the transmit switch was off, the destination port was in
bus-off, or no route TX slot was free. It is not every frame that failed to
cross. A frame the route's filter dropped is logged without the `s` flag,
and so is a frame the destination refused late, after the attempt began.
Late refusals stay visible through the route's `tx_full` counter
(`can_gateway` user guide §5), which also counts the no-free-slot sheds.

`check` answers the two questions that matter on a bench: **is the file
intact**, and **did anything get dropped**. A missing `#close` as the last
line is the power-cut signature — every orderly end (rotation, shutdown, the
VCC emergency close) writes one, so a file without one was cut; that is
expected after pulling the power and is reported, not treated as failure,
unless `--strict` is asked for (the CI/bench-gate shape). A malformed line
*anywhere but the very end* is a real defect — a formatter bug or a card
returning garbage; one torn trailing line after a cut is expected and
harmless.

Since F2c (spec §6) the device does this itself on the **next boot**: each of
the three newest `.LOG` files that ends without `#close` and has a complete line is cut back to its
last complete line and sealed with `#close,@<t>,recovered`, before the first
new file opens. `check` reports that as `close recovered (power cut)`, and the
collector and decoder take it like any other close. The boot removes an empty
file or one containing only a partial header. A failed repair or a read-only
card leaves the file as MISSING and increments `torn_unsealed` in the stats
and in `/sdlog/status`. Files older than the three newest fall outside the scan.

Every stream line is `grep`-able directly, because type, tag and flags all
sit in the self-delimiting leading token:

```bash
grep '^C1'          L0000012.LOG   # everything from interface C1
grep '^C[0-9A-F]*s' L0000012.LOG   # every shed frame, whichever interface
grep '^[X#]'        L0000012.LOG   # firmware's own log lines and the meta/legend lines
```

What a one-liner like that **can't** do is resolve an actual timestamp — the
stamp column is delta-coded against the previous line to keep the file small
(§5's `#layout`), so decoding needs every stream line before it. That's what
`extract`/`check` are for; they walk the chain and print absolute decimal µs.

**When was it written?** Every file opens with a `#clock` line that states
the wall clock and what it is worth
([`sd_logger-clock-spec.md`](sd_logger-clock-spec.md)):

| `#clock` says | meaning |
|---|---|
| `utc/sync` | a `time_id:` clock synced this boot — a reading |
| `utc/warm` | the ESP's clock survived a warm reset (OTA, crash) after a sync — a reading |
| `drift/sleep:<s>` | the clock ran through `<s>` seconds of deep sleep on the internal RC — a reading that may be minutes off, either way |
| `est/card:<seq>` | cold boot, no clock: at least the end of file `<seq>`, plus this boot's uptime |
| `est/build` | nothing better: at least the firmware's build time |

`check` prints it, and once a real clock syncs it prints how far the
earlier statement was off — for `drift` as seconds per day slept, the number
that sizes the RC drift on your board. The `utc_us` column of `extract` stays
readings only; `extract --estimates` adds `utc_best_us,utc_basis`.

**Which device, which firmware?** The file name is not an answer: the number
in `L0000113.LOG` counts per *card*, starts again on a fresh card, and a card
can move between devices. So the second line of every file says it
([spec §6 F1j](sd_logger-spec.md)):

```
#ident,id=logger-bench,mac=02:00:5e:10:20:30,date=2026-10-11T12:00:03Z,clock=utc/sync,build=2026-10-04T09:12:33Z,elf=1a2b3c4d5e6f7a8b,cfg=5eed1234
```

`id` is the ESPHome node name, `mac` the device MAC (the WiFi `Local MAC`),
`build`/`elf`/`cfg` the firmware's build time, a 16-digit ELF SHA-256 prefix
(the boot log shows the first digits of the same hash) and config hash;
`dump_config` shows the same values as `ident:`. `project=` appears
when `esphome: project:` is set, `card=` when the card reports a CID. `date`
is the wall clock at file open and always comes with its `clock` basis — with
`est/…` it is only a lower bound. `check` prints both as `ident` and `date`
lines. Nothing to configure.

### 3.5 Collect chunks over WiFi (optional)

Rotation seals a file into a chunk (SEALED); a private `esp_http_server`
(never ESPHome's own `web_server` — a deliberate separation, see §5) serves
sealed chunks and takes the confirm that renames one to `.UPL`. **The order
is the whole design and only one order is safe**: serve bytes → puller
verifies locally → confirm → device renames. A crash anywhere in that window
just re-serves the chunk; confirming *before* the bytes are safely on disk
is the one mistake that loses data permanently.

```yaml
wifi:
  ssid: my-car-wifi
  password: !secret wifi_password

sd_logger:
  collection:
    enabled: true          # the card half: chunk index, retention, the #gap marker
    serve: true             # the network half: the esp_http_server (needs wifi:, V22)
    port: 8080               # not 80 — keeps clear of a web_server you might add later (V25)
    retention_percent: 80    # arm "drop oldest un-collected" at 80% card fill
    max_chunks: 512           # in-RAM chunk index; size for the longest run between collections
```

From a Mac (never from the device itself — the puller owns retries,
dedup and the archive; the ECU only ever answers "what exists and what state
is it in"):

```bash
script/sdlog_collect.py index http://my-logger.local:8080
script/sdlog_collect.py pull  http://my-logger.local:8080 --into ~/sdlog-archive
```

`pull` fetches every SEALED chunk, verifies it locally with the same reader
as §3.4, dedups on `(device, seq)`, resumes a partial download with `Range`,
and only then confirms. `index` alone confirms nothing — safe to run any
time.

Its exit status is made for a caller that runs it unattended: `0` all
collected, `75` only the network failed (car away, WiFi cut mid-chunk — run
again later), `1` a defect, `3` something other than the expected device
answered (`--expect NAME` pins it), `74` the local archive cannot be written.
`script/sdlog_fleet.py` is that caller: many devices from one config, every
few minutes, silent while a car is away and loud on a defect or when
collection stops (heartbeat file plus an optional Uptime Kuma push). See
[`sdlog-fleet-spec.md`](sdlog-fleet-spec.md) and the examples in
`deploy/sdlog-fleet/`.

`serve: false` is a real, supported configuration: a device whose card is
collected by pulling it out, with the chunk index, retention and the `#gap`
marker still active. It is also the only shape that lets a bench soak
rotation and retention without WiFi — associating brings tasks above the LIN
task's priority, and the effect on bus timing is unmeasured (see
`sdlog-collection-design.md` §9.1), so don't add `serve: true` to a
bus-critical board casually.

**Watch the card, not just the logs, once retention is armed.** Above
`retention_percent`, retention deletes CONFIRMED chunks first. If none are
available, it deletes never-collected SEALED chunks and states that loss
in-band as a `#gap,<t_us>,<chunks>,<bytes>,<first_seq>,<last_seq>` line so a
card found later doesn't read as a quiet period. `script/sdlog.py check
--verbose` reports it. Separately, if the index fills below the card-fill
threshold, confirmed `.UPL` chunks are also the free list: the oldest
non-serving confirmed file is deleted and the new chunk is tracked. A card
that produces chunks faster than they are confirmed will still hit
`collection.max_chunks`; those refused chunks are untracked and unservable
until a remount can see them. Size `max_chunks` for the longest stretch the
device will run **without confirmations**, not for a single drive.

#### ESP32-C5 with PSRAM

On a board with quad PSRAM, use
`psram: {mode: quad, speed: 80MHz, ignore_not_found: false}`. The record ring
moves to PSRAM only when `ignore_not_found: false` guarantees PSRAM at boot.
With the upstream default `ignore_not_found: true`, the ring stays in internal
RAM. The boot log reports the placement. A 2,048-record ring uses 40 KiB.
Allocation failure stops sd_logger and logs an error.

Under `esp32:`, set `flash_mode: qio` only if the module's flash supports QIO.
Set `framework.advanced.flash_chip: generic` under `esp32:` only if the boot
log reports the generic flash driver. These settings depend on the board.

Keep the writer, tap-drain, and collection HTTP stacks internal. SDSPI
command and response buffers on an external stack require temporary DMA
buffers per transaction. Under full load, moving the stacks cut pull rate
by 30–40% and saturated the writer.

With two CAN buses at 89.5% load each and 500 kbit/s, QIO flash and the PSRAM
ring together kept pull rate within the run-to-run spread of about 330–350
KiB/s and raised minimum free internal heap from about 25 to 70 KB. QIO without
PSRAM raised pull rate by about 25%, with minimum free internal
heap still around 25 KB. Quad PSRAM at 120 MHz measured a 16% pull-rate gain.
Treat 120 MHz as an opt-in because the C5 tunes quad PSRAM
once at boot, with no temperature retuning. Keep WiFi and lwIP internal for
collection throughput. Setting `use_psram: true` under `wifi:` reduced pull
rate by 22–24% in the same workload.

#### ESP32-C5 with a full application

The internal heap on a C5, measured after each setup phase on an image with
two logged CAN ports, the PSRAM ring, WiFi with collection serving, `api`,
`ota`, the `portal`, `captive_portal` and `mdns`:

| Setup step | Internal heap |
|---|---:|
| `can_gateway` (tap ring of 1,024 records per logged port, observation and TWAI) | 46.7 KB |
| `sd_logger` | 3.1 KB |
| `network` (lwIP and its task) | 10.4 KB |
| `wifi` | 36.7 KB |
| `portal` HTTP server | 8.8 KB |
| `api`, `ota`, `captive_portal` | ~1 KB |
| `mdns` | 5.1 KB |
| After WiFi connects (collection HTTP server, sockets) | ~12 KB |

Internal heap ends at about 75 KB free, with a minimum of 59 KB. `isotp` adds
three `max_message_size` buffers per instance. Every other component's
static RAM counts on top of the table above.

`log_tap_queue_depth` under `can_gateway` defaults to 256 here, because PSRAM is
guaranteed. That is 15 KB less per logged port than the 1024 used without PSRAM. The tap interrupt fills that ring, so it stays
in internal RAM. With two buses at 89% load at 500 kbit/s, a 256-record ring
dropped no records in steady state. It drops when WiFi connects to a WPA2
network: deriving the key from the passphrase holds the single core for about
0.1 s (325-350 records in the test). `tap_dropped` counts every drop, and the
file records the gap.
`wifi: use_psram: true` does not reduce the heap that WiFi takes at setup.

### 3.6 Profile queue and write latency (optional)

Set `-DESPCARS_SD_LATENCY` in `esphome.build_flags` and enable esp_timing
latency profiling with `--latency cg_fwd cg_obs sd_rec sd_wr`. The
`ring-yellow-sd.yaml` bench image already supplies the build flag.

- `sd_rec` measures from frame acceptance into the logger's queue through the
  block write that completes its line. Check esp_timing's `lost` and
  `unmatched` counters alongside percentiles. When more records are pending
  than the endpoint has in-flight slots, later records overwrite older starts.
- `sd_wr` measures each buffered block write, including calls that return a
  short write or an error. File sync duration is separate.
- A memory-gauge build emits `sd_setup_begin` and `sd_ready`.

## 4. `packages:` — splitting "this board" from "this logging setup"

Same pattern as every other component in this repo: a leaf file carries what
is genuinely per-board (pins, board type, the rest of that board's
automations); a package carries the logging config, reusable across any
board wired the same way.

```yaml
# my-board-sdlog.yaml — layers sd_logger onto a proven board config
packages:
  board: !include my-board.yaml   # the board: CAN gateway, LIN, its own automations, untouched

sd_logger:
  id: sd_log
  clk_pin: GPIO21
  # ...
```

This is worth doing even for a single board: it keeps a change to the
logging setup (a new `max_file_seconds`, a `collection:` block) from ever
touching the file that proves the board's core behavior still works, and
keeps the reverse true too. See
`tests/components/sd_logger/common.yaml` / `common_cantap.yaml` for the two
minimal, fully-annotated configs (action-only, and native CAN-tap) that CI
compiles on every change.

## 5. Config reference

### `sd_logger:` (one instance on ESP32-C5 or ESP32-C6)

| key | meaning |
|---|---|
| `clk_pin` / `mosi_pin` / `miso_pin` / `cs_pin` | the only required keys — SD-over-SPI pins, all distinct from each other and from every other pin below |
| `clock` | default `20MHz`; SD-over-SPI is capped there (400kHz–20MHz) — start lower with long/flying leads |
| `mount_point` | default `/sdcard` |
| `card_power_pin` | optional high-side switch on the card's supply; enables `recovery.power_cycle` by default |
| `buffer_depth` | records in the RAM ring; default 8192 with guaranteed PSRAM (`psram:` with `ignore_not_found: false`), otherwise 2048; power of two, 256–16384. Size it for records/s × the longest card stall, twice that with `collection`: 8000/s × 0.24 s × 2 = 3840, so at least 4096 |
| `spi_trace_depth` | SDSPI command trace entries, default 16 in every image. Must be a power of two from 16 to 512 (V35) |
| `sync_interval` | default `2s`; bounded `f_sync` cadence — the maximum data loss on a hard cut is one batch, this is the knob |
| `max_file_size` | default `16MB`; rotation threshold, 64KB–1GB. 1–4MB is the collection sweet spot (§3.5) |
| `max_file_seconds` | no default (rotation is size-only until set); 1–3600s, whole seconds only. A quiet bus otherwise traps its newest records in a chunk that is never SEALED and so never servable |
| `format_if_mount_failed` | default `false`; recovery only, never routine — it erases the card |
| `can_ports` | list — see below; native `can_gateway` tap (S2) |
| `sources` | list — see below; names a tag fed by `sd_logger.log` or a future native tap |
| `esphome_logs` | `level` (default `INFO`) / `buffer_depth` (default 32, power of two, 8–256); needs `logger:` (V15) |
| `recovery` | card-failure retry ladder — see below |
| `vcc_monitor` | the close-file emergency on rail sag — see below |
| `collection` | chunk lifecycle + optional serving over WiFi — see below |
| `statistics.log_interval` | default `60s`; periodic `records=… dropped=…` line (§3.3) |
| `time_id` | optional; one ESPHome `time:` id or a list (e.g. an RTC chip and SNTP). Each sync moves the files' `#clock` to `utc/sync`. Without it files still get `#clock`, but only `warm`/`drift`/`est` |

**Flash FAT compatibility.** The logger defaults ESP-IDF to 512-byte wear-levelling
sectors to reduce FatFs heap use. If the image uses a wear-levelled FAT partition
on internal flash, explicitly select 4096-byte sectors with
`esp32.framework.sdkconfig_options.CONFIG_WL_SECTOR_SIZE_4096: y`.
Naming any of `CONFIG_WL_SECTOR_SIZE`, `CONFIG_WL_SECTOR_SIZE_512` or
`CONFIG_WL_SECTOR_SIZE_4096` gives the image full control of the sector size.

### `can_ports:` (native CAN tap, S2)

| key | meaning |
|---|---|
| `port` | a `can_gateway` port id; that port must have `log_tap: true` or config validation rejects it (V12) — a port may be tapped once |
| `source` | optional tag, 0–255; defaults to `1 + position` in the list |
| `label` | optional, ≤8 characters (`A-Za-z0-9_-`); defaults to `C1`, `C2`, … by position. Every character costs bytes/s at production load — 4 is the recommendation, 8 the cap |

### `sources:` (named tags for the action, and future native taps)

| key | meaning |
|---|---|
| `tag` | required, 0–255; tag `0` is `sd_logger.log`'s own default source |
| `kind` | required: `can`, `lin`, or `user` — the type letter (`C`/`L`/`U`) the file uses |
| `label` | required, same rule as above |

Tags and labels must be unique across `can_ports` *and* `sources` together.
The combined list is limited to 255 entries (the source table's 8-bit count),
even though individual tags may use any value from 0 to 255.

### `recovery:` (card-failure retry ladder, on by default)

| key | meaning |
|---|---|
| `enabled` | default `true` — off means a card failure disables logging for the rest of the run |
| `initial_delay` / `max_delay` | default `1s` / `30s`; the retry delay doubles between these on each attempt |
| `max_attempts` | default `0` = retry for as long as the board runs — the right default in a car, where nobody is there to power-cycle it |
| `power_cycle` | defaults to whether `card_power_pin` is set (V19); needs it to mean anything |
| `in_band_reset` | default `true`; talks a card that hung mid-write out of it (stop token, then CMD0) without touching power — the step that actually addresses "wedged after a reset mid-write" |
| `busy_timeout` / `max_busy_timeout` | default `2s` / `10s`; how long one in-band reset attempt waits for the card to release the bus, doubling up to the max on further attempts |

A remount alone does not clear a mid-write wedge; the in-band reset does.
`power_cycle: true` adds a power drop on top and is rejected without `card_power_pin`.

### `vcc_monitor:` (the close-file emergency)

Detects the 12 V rail sagging and attempts a clean file close before power
is gone. Best-effort — it needs hold-up energy on the board to mean
anything; the real crash-safety guarantee is `sync_interval` (Layer A),
this is a bonus (Layer B).

The writer first fsyncs bytes already in the file, then drains record and text
rings within one 50 ms budget starting before that sync. Remaining queued entries
are discarded and counted (`#drop,…,ring_shutdown` / `#drop,…,text_shutdown`
before `#close`) when time runs out. It then writes the close marker and performs
the final flush and fsync. The budget is checked between entries; a card operation
already in flight can overrun it, so it is not a deadline for the whole close.
The budget applies to a sag and to any reason you pass to `request_emergency_close()`;
only an orderly shutdown (OTA, restart) closes with `#close,…,clean` and drains both
rings fully.

| key | meaning |
|---|---|
| `adc_pin` | required; an ADC1-capable GPIO (1–6 on C5, 0–6 on C6) on the rail's divider |
| `threshold` | required, a voltage; trip **above** the 3V3 regulator's dropout, not at brownout, so warning arrives while 3V3 is still valid |
| `divider` | required; `V_rail = V_adc * divider`, the physical resistor ratio |
| `adc_full_scale` | default `3100`; ADC full-scale in mV at 12dB attenuation; `threshold` above `divider × adc_full_scale` fails validation. This is a sag detector, not a calibrated meter — if a board logs `UNCALIBRATED estimate` at setup it has no eFuse curve and the threshold is not trustworthy without checking against a meter |

### `collection:` (chunk lifecycle + serving)

| key | meaning |
|---|---|
| `enabled` | default `true`; the **card** half — chunk index, retention, the `#gap` marker. `false` is declared-but-down: nothing indexed, retained or served |
| `serve` | default `true`; the **network** half — whether the `esp_http_server` runs at all. `false` is a real config: chunks collected by pulling the card, or a bench soak that must not add WiFi's effect on bus timing to what it's measuring |
| `port` | default `8080`; must not collide with `web_server`'s port (V25) |
| `retention_percent` | default `80`, strictly 1–99; card fill that arms "drop oldest un-collected" |
| `max_chunks` | default `256`, 16–2048; in-RAM index capacity, 12 bytes/entry. Confirmed chunks act as the free list when the index is full: the oldest non-serving `.UPL` is deleted and the new chunk is tracked. Size this for the longest unconfirmed stretch; if the index fills with only `.LOG` chunks, new chunks are still refused rather than forgetting files that remain on the card |

`collection.enabled: true` with `serve: true` (the default) requires a
`wifi:` block (V22) — otherwise the server binds an interface that never
exists and the card just fills.
With retention on, a full card is reclaimed at mount or on demand while writing, and the writer waits if no chunk can be reclaimed. With retention off, the card fills and the writer stops for the run.

**ESP32-C5 with WiFi serving needs heap headroom.** On the C5, chunk downloads
can stall below about 25 KB of free heap. One download holds about 15 KB. On every chip the
server therefore refuses a download (`503`) while less than 20 KB of DMA-capable internal heap is free, and pauses
or ends a running one below 6 KB; the collector retries and resumes. The server sends one file at a time: parallel
downloads wait and can run into their timeout. When `collection.serve: true`, sd_logger
defaults WiFi static RX, dynamic RX, and dynamic TX buffer counts to 6, 12, and
18, and disables the WiFi, WiFi RX, and lwIP IRAM optimizations on all supported
chips. Set any of these keys under `esp32.framework.sdkconfig_options` to
override that default individually.

### Collection server endpoints (Phase B, private `esp_http_server`)

| route | purpose |
|---|---|
| `GET /sdlog/index` | JSON: every SEALED chunk — name, seq, bytes. OPEN and CONFIRMED are never listed |
| `GET /sdlog/f/<name>` | raw bytes, `Range` supported for resume; SEALED only, `409` for the still-open file, `503` while the heap is low |
| `POST /sdlog/done/<name>` | the confirm — marks the chunk CONFIRMED and queues the `.LOG` → `.UPL` rename for the writer task; idempotent |
| `GET /sdlog/status` | counters, card fill, oldest-un-collected seq, discarded totals (not used by `script/sdlog_collect.py` itself — a manual/monitoring endpoint). `card_percent` is `null` while no card is mounted and after a failed fill read, never the previous card's value. With retention on, a mount (also a read-only one) publishes its own reading; with retention off (`collection.enabled: false`) the mount skips that FAT walk, so it stays `null` until the first retention pass reads it — and on a read-only mount, which opens no file, for the whole mount |

The diagnostic `/sdlog/spitrace?clear=1` clears the displayed trace window and
drop count after serving it; command sequence numbers continue across clears
(wrapping at 32 bits). Trace reads retry at most three times for a coherent
slot; an unavailable row has a mismatching sequence so consumers can detect
loss. The trace retains `spi_trace_depth` commands, with a default of 16 even
when the collection server is enabled. A depth of 512 uses about 28 KiB of RAM
and provides a longer window for debugging with this endpoint. Write-failure
summaries use the retained slots for `worst_err` and count older or unavailable
entries as missing. Failure classification uses the command counter.

### State entities for Home Assistant

All optional. Leave out what you do not need.

```yaml
binary_sensor:
  - platform: sd_logger
    logging:
      name: SD logging
text_sensor:
  - platform: sd_logger
    state:
      name: SD state
sensor:
  - platform: sd_logger
    card_fill:
      name: SD card fill
    lost_records:
      name: SD lost records
    uncollected_files:        # needs collection: with serve: true
      name: SD uncollected files
```

| key | meaning |
|---|---|
| `logging` | on while records are written to a file |
| `state` | `logging`, or why not: `retrying` (no card or a card error, it tries again), `exhausted` (retries used up), `card_full`, `read_only` (the card failed the capacity check), `stopped_no_bus_traffic`, `scan_failed`, `format_failed`, `closed` (shutdown or low supply voltage), `frozen` (the debug switch is on), `failed` (no retry is running) |
| `card_fill` | used space in %, every 5 s; unknown without a card |
| `lost_records` | records and captured log lines lost since boot, all causes added up. `/sdlog/status` and the statistics line name the cause. Files that retention deleted before they were collected are not in it |
| `uncollected_files` | finished files that nobody has fetched and confirmed yet, every 5 s; unknown without a card. Files beyond `max_chunks` are not counted |

`logging` and `state` follow within a second. An alarm needs only `logging`: off means that nothing is being
written.

### Action: `sd_logger.log`

| key | meaning |
|---|---|
| `source` | default `0`; a declared `sources:`/`can_ports:` label, or the bare numeric tag |
| `can_id` | default `0`; templatable, 0–0x1FFFFFFF |
| `data` | required; templatable — a list of up to 8 hex bytes, a `!lambda` returning `std::vector<uint8_t>`, or a plain string (encoded as bytes) |

## 6. Safety model

`sd_logger` is a pure sink and **never transmits** on any bus it observes —
there is no TX path in the component at all, so the repo's TX-safety rule is
satisfied by construction rather than by a config gate. Two things are worth
being deliberate about anyway:

- **A failed card must never take the bus stack down with it.** It doesn't:
  a missing/failed card is non-fatal at boot, `recovery:` retries
  indefinitely by default, and every producer path (the action, the native
  taps) degrades to "records get dropped and counted", never to a stall —
  the drop-newest ring policy exists specifically so a slow writer can never
  back-pressure an ISR or the LIN task.
- **The emergency close is best-effort, and says so.** `vcc_monitor` tries
  to close the file cleanly before a sagging rail collapses, but a FAT
  filesystem is not transactionally power-safe and firmware cannot
  manufacture time it doesn't have. The real guarantee is `sync_interval`:
  a power cut at any instant loses at most the last un-synced batch, and the
  next boot mounts and continues. Don't promise more than that in an
  automation built on top of this component.

## 7. Troubleshooting

When recovery is enabled, `scan_failed` and `format_failed` mean the writer
is retrying. A complete directory scan clears the reason. Until then,
`stopped_no_bus_traffic` takes precedence over `exhausted`, and both take
precedence over the reason.

| symptom | what it means |
|---|---|
| `recovery_state: scan_failed` | directory scan failed, including during a format remount. No log opens until a complete scan succeeds |
| `recovery_state: format_failed` | `confine_format` failed after stopping the writer. The restarted writer never retries the erase |
| `tap_dropped` rises once in the first second after boot and once more when WiFi connects, then stays | WiFi start holds a single core for about 0.6 s, the WPA2 key derivation at connect for about 0.1 s; on a busy bus the tap rings overflow meanwhile. Known limit |
| `mounted=NO (logging disabled)` at boot, `recovery` retrying | no card, or a failed mount — non-fatal; `recovery:` keeps trying (§3.3). Check `card_dropped` and, for CAN taps, `tap_dropped` to see the cost |
| `L#######.LOG refused: ... DMA heap free` | too little memory for a download; logging goes on and the collector retries. If it stays, free internal heap: fewer API clients, PSRAM, smaller WiFi buffers |
| `dropped` climbing | the logger's own RAM ring is full — raise `buffer_depth`, or the producer rate genuinely exceeds the writer's throughput ceiling |
| `tap_dropped` climbing | the `can_gateway` tap ring is full — raise that port's `log_tap_queue_depth`, a `can_gateway` key. The drain also leaves records there while the logger's ring is full: if `ring_hw` is at the top of `buffer_depth`, raise `buffer_depth`. With `mounted=NO` it is the outage, not the ring size |
| `text_dropped` climbing | the captured-log ring is full — raise `esphome_logs.buffer_depth`, or the board is logging faster than the writer can drain |
| `card_dropped` climbing | there was no writable file at all for that stretch — the card is gone, not merely slow; look at `mounted` for why |
| `write_lost` / `write_lost_text` (stats line when nonzero, `/sdlog/status`) | frame records / captured log lines already formatted into the write block when the card failed, lost with that block. `records` counts formatted frame records, so it includes `write_lost`: what reached the card is `records - write_lost` |
| `vcc_read_failures` (stats line when nonzero, `/sdlog/status`) | VCC monitor ADC reads that returned no sample. A failed read never counts as low and breaks a low streak, so it cannot trip a false power loss. Four in a row raise the component warning and one `W` line per boot ("power-loss protection blind") until a read succeeds |
| `confirm_rename_failed` (stats line when nonzero, `/sdlog/status`) | a confirmed chunk the card could not rename to `.UPL`. With retention on it stays confirmed and retention reclaims the `.LOG`; with retention off it goes back to SEALED and is listed again, so the collector's next confirm retries the rename |
| `collection server not running — retrying in <n> s` | the collection server failed to start (heap or sockets — the `E` line before it says which). It is retried with a doubling backoff up to 5 min, and the component warning stays up until it runs; `/sdlog/status` cannot say this, because that server serves it |
| `index_refused` climbing (or nonzero) | the in-RAM index filled and had no confirmed, non-serving chunk to reclaim for at least one rotation — raise `collection.max_chunks`, collect more often, or shorten the unconfirmed stretch. Refused chunks are not listed, served or reclaimed until a remount can see them |
| a `.LOG` file has no trailing `#close` | the power-cut signature — expected on a card read *before* the device booted again, harmless if it's the very last line (one torn line is recoverable by design). The next boot seals it as `#close,…,recovered` (F2c) if it has a complete line, or removes it if it has none. `check --strict` is what turns this into a bench-gate failure when it shouldn't be there |
| `boot: Lxxxxxxx.LOG held no complete line (reset before its first flush) — removed` | the reset left no complete header or records, and boot removed the file from the card and the chunk index |
| `#close,@<t>,recovered` as the last line | the file was cut by a power loss and sealed by the next boot (F2c): complete up to its last whole line, and collected like any other chunk |
| `torn_unsealed=<n>` stats line, `"torn_unsealed"` in `/sdlog/status` | a torn file the boot could not seal — the `W` line at boot names it and the step that failed. The collector takes it on its own after two equal full fetches: archived unchanged with a `.torn` sidecar, confirmed, reported as `TORN` — a warning, not an alarm (`sdlog-fleet-spec.md` C11–C13) |
| `script/sdlog.py check` reports a malformed line mid-file | a real defect — a formatter bug, or the card returned garbage; not the torn-trailing-line case above |
| `#drop,<t_us>,ring\|tap:<label>\|text,<delta>,<total>` in the file | the in-band version of the counters above — read together with which counter moved to find the bottleneck |
| `#drop,<t_us>,ring_shutdown\|text_shutdown\|tap_shutdown:<label>,<delta>,<total>` just before `#close` | entries still queued when the close stopped draining — the 50 ms emergency budget ran out, or the file failed mid-close — discarded and counted. Not a throughput problem; on a sag the hold-up energy is what bounds it |
| `#gap,<t_us>,<chunks>,<bytes>,<first_seq>,<last_seq>` in the file | retention discarded never-collected chunks. `first_seq`/`last_seq` are the **endpoints of the window emptied**, not a promise every seq between them is gone — `script/sdlog.py` states "punctured" when some seqs inside the window were actually collected safely |
| "unknown field"-style config error on `can_ports:` | that port needs `log_tap: true` on the `can_gateway` side (V12) — without it nothing is logged and nothing looks wrong |
| `esphome_logs:` compiles but the file has no `X` lines | check for a missing `logger:` block (V15, a config error), `logger.level` quieter than `esphome_logs.level` (V16, a warning — capture can't see what the logger already dropped), or `logger.task_log_buffer_size: 0` (V17, a warning — messages from the writer/VCC-monitor tasks bypass listeners entirely) |
| `collection:` config error about `wifi:` | `serve: true` (the default) needs a `wifi:` block (V22) — set `serve: false` to keep the card-side index/retention/`#gap` without a server |
| `collection.port` config error | collides with `web_server`'s port (V25) — give one of them a different port |
| `UNCALIBRATED estimate` at setup, `vcc_monitor` | the chip has no eFuse ADC curve; the threshold is a rough estimate — verify against a meter before trusting it |
| `/sdlog/status` times out mid-transfer | known open item — the server is single-threaded, so a status poll can't get in while a pull is streaming ([#84](https://github.com/kipp-ing/ESPCars/issues/84)) |

## 8. Going deeper

- [`sd_logger-spec.md`](sd_logger-spec.md) — full design rationale: the
  ring/writer split, why SD-over-SPI and never internal flash, the write
  format grammar (`#`-prefixed meta lines, the delta-coded stamp column),
  rotation, and the VCC emergency-close layers.
- [`sd_logger-clock-spec.md`](sd_logger-clock-spec.md) — the `#clock`
  line: which clock a file trusts after a sync, a warm reset, a deep-sleep
  wake and a cold boot, and what a car needs in hardware for real UTC.
- [`sdlog-collection-design.md`](sdlog-collection-design.md) — the chunk
  lifecycle (OPEN → SEALED → CONFIRMED → GONE), retention policy, and the
  ownership/locking rules behind the collection server.
- [`sdlog-phase-b-wire-contract.md`](sdlog-phase-b-wire-contract.md) — the
  normative HTTP wire contract the firmware and `script/sdlog_collect.py`
  both have to satisfy, if you're writing an alternative puller.
- `script/sdlog.py --help` / `script/sdlog_collect.py --help` — `check` /
  `extract` / `head`, and `index` / `pull`.
- `tests/components/sd_logger/common.yaml` (action-only) + `common_cantap.yaml`
  (native CAN tap) — minimal, fully-annotated worked examples of every
  config key.

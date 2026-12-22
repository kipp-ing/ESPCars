# `uds` — design background

Why the `uds` component is shaped the way it is. The rules are in the [spec](uds-spec.md) and only there; where a
section below is about a rule, it links to it. Section numbers are cited in code and tests and stay. Examples use
the fictional `MINI` catalog in `tests/uds/fixtures/`.

## 1. What it is, and what it deliberately is not

`uds` is the **client** layer above `components/isotp`: it builds requests, validates and decodes positive
responses, schedules polling and publishes ESPHome entities. It never emulates an ECU; a responder rig is a second
`isotp` instance in plain YAML (§9).

```
can_gateway   frames, ISR data plane, inject()
   └ isotp    ISO-TP transport: segmentation, flow control, reassembly
       └ uds  requests, decode, schedule, entities
```

**The decode rules live neither in the firmware nor in YAML.** They live in a `.dcat` catalog compiled from the
factory diagnostic database and flashed into its own memory-mapped partition, see
[`uds-catalog-format.md`](uds-catalog-format.md). YAML names a *field*; the catalog owns its bit position, sign,
scaling, unit, enum texts and "not available" sentinels. Adding or correcting a DID is a catalog reflash, not a
firmware change, and no magic number is transcribed into a config by hand.

## 2. Why a memory-mapped partition

`esp_partition_mmap(part, 0, size, ESP_PARTITION_MMAP_DATA, &ptr, &handle)` maps
flash into the data address space, so the catalog is addressable as ordinary
memory with **zero heap and no boot-time parse**. All lookups run against flash.
The component's own RAM is then only what the *live* work needs: a small polled
group table plus one reassembly buffer inside `isotp`.

The partition is requested from codegen with stock ESPHome's
`esphome.components.esp32.add_partition(name, "data", 0x06, size)` — no core
edit, no hand-written CSV, so the external-component rule holds. Custom
partitions steal from both app slots: 256 KB of catalog costs 128 KB of each
1.8 MB slot, against a ~230 KB firmware. Offsets are auto-placed by
`gen_esp32part.py`, so the flasher reads them back from the build's
`partition-table.bin` rather than assuming (§7).

A second source is supported for exactly one reason — CI must compile the whole
decode path without anything being flashed:

- `catalog: {partition: diag, size: 256KB}` — mmap. The normal case.
- `catalog: {embed: true}` — the blob is emitted as a `const uint8_t[]` in the
  generated code. Also zero-RAM (flash-resident) but needs a recompile to
  change, so it is for build tests and tiny catalogs.

Both reduce to `const uint8_t *base, size_t size` behind one reader, so the code
under test is the code that runs.

## 3. Configuration

YAML and keys: [user guide §5](uds-user-guide.md#5-config-reference). Rules: [spec §9](uds-spec.md#9-configuration-rules-uds-v).
`field:` is resolved at config time by the same Python reader the compiler uses, so a typo cannot survive to runtime
although nothing is hardcoded.

### 3.0 How a field is addressed, and why it needed a second pass

The first draft of this section assumed a field name identifies a field. Compiling
a real factory database disproved it: two services can share one presentation
name in the same group — mini's DID `0x0101` names both its maximum and
minimum cell voltage `PRES_Mini_Voltage_2Byte` — and an array field can repeat
one presentation name across every element, as `0x0208` does across its four
cells. `service:` cannot break either tie, because the colliding services
merged into that one group.

The fix is in the compiler, not the YAML — the catalog now guarantees that a
group's field names are unique (format §5.1a) and collapses arrays into one
record (§5.1b). So three keys address anything, and the third is only for arrays:

| key | meaning |
|---|---|
| `field:` | the field's name as listed in the `.manifest.json` |
| `service:` | the group, by canonical name, by any original service qualifier, or by DID (`0x0101`) — required only when `field:` occurs in more than one group |
| `element:` | 0-based index into a collapsed array; `0` or omitted for a scalar |

Two consequences worth knowing. A field whose presentation name collided is
listed under its **originating service qualifier** — so mini's DID `0x0101`
maximum is `DT_Mini_Voltage_Maximum_Cell`, a factory-style name rather than an
invented one. And an array element is addressed by `element:`, not a name that
differs from its neighbour by an offset — cell 2 of `0x0208` is `element: 2`.

**The manifest is the discoverability surface.** It lists every group, every
field's final name, unit, geometry and scale rows, and every name that was
changed to keep a group unique. A YAML author reads it; nobody is expected to
guess a qualifier.

### 3.1 The transport must be big enough, and that is checked at config time

Rule: UDS-U12. The catalog knows the largest response a group can produce, the `isotp` instance owns the buffer that
must hold it, and the failure when they disagree is quiet: an `OVERFLOW_LOCAL` looks like a flaky ECU. The validator
fails the build instead of correcting the `isotp` config, because a silent cross-component change would make the
effective transport settings unreadable from the YAML.

### 3.2 `dump_config` must prove the catalog is really there

Rule: UDS-STAT-7. Boot output is often the only evidence on a bench, so it states what was found, not what was
configured.

## 4. Requests, responses, and what counts as an error

Rules with their reasons: response validation and the echo table UDS-RX-2, negative responses UDS-RX-4 to UDS-RX-7,
P2 and P2* UDS-RX-5 and UDS-RX-9, transport errors UDS-RX-10, backoff UDS-SCHED-6
([spec §4](uds-spec.md#4-receive-and-decode-uds-rx), [§5](uds-spec.md#5-scheduling-and-the-idle-loop-uds-sched)).

### 4.1 Decode in the callback, publish from `loop()`

Rule: UDS-RX-16. isotp calls its consumer from inside can_gateway's bounded observation drain. Publishing a wide
response there would push dozens of entity states through the API, MQTT and logger stack in one drain
([#79](https://github.com/kipp-ing/ESPCars/issues/79)). So the callback validates and decodes into value slots, and
`loop()` publishes a bounded slice. The alternative, copying the response out and decoding later, defers the same
work and costs more RAM than one value slot per entity.

## 5. Scheduling

Rules: [spec §5](uds-spec.md#5-scheduling-and-the-idle-loop-uds-sched). Polling is per **group**, not per sensor:
per-sensor due times against a shared request would send the same request once per sensor, which the group format
exists to prevent. Selection is a linear scan over 16-byte records, unmeasurable next to a CAN frame.

## 6. Safety

What may be transmitted, and by whom, is specified in [spec §3](uds-spec.md#3-transmit-uds-tx) and
[§9.1](uds-spec.md#91-rules-that-bound-transmission). Diagnostics transmits by definition, so the repo's TX rule is
honored by bounding what can be transmitted, not by refusing to transmit.

## 7. Toolchain

`script/uds_catalog.py`, with `components/uds/catalog.py` as the shared reader
(shared because ESPHome codegen needs it too, and a second implementation would
drift):

| command | does |
|---|---|
| `compile` | factory-database JSON + profile → `.dcat` |
| `dump` | `.dcat` → human-readable listing; also the debugging tool |
| `verify` | header/CRC/bounds check plus limit enforcement |
| `flash` | write a `.dcat` to the device's partition |

`compile` reads a JSON export produced by an external, vendor-specific
conversion tool for the ECU's factory diagnostic database. That tool and its
multi-megabyte export stay in a private repo, out of this one: what is checked
in is the compiled `.dcat`, the profile that selected it, and the command in
the profile's header. Same precedent as the DBC in `script/dbc2yaml.py`.
`tests/uds/fixtures/mini-source.json` is a hand-authored stand-in shaped
exactly like that export — small enough to read in full and to recompile in
CI without the real one (see its own header comment for what each of its
groups is chosen to exercise).

The **profile** is a small YAML naming the ECU, the variant, which groups to
include, and any per-scale `INVALID` override. It is the reviewable artifact:
the compiler's sentinel heuristic proposes, the profile decides.

`flash` reads the partition offset out of the build's `partition-table.bin`
(magic `0xAA50`, 32-byte entries) and calls `esptool write_flash`. Offsets are
auto-placed, so reading them back is the only correct way to know them.

## 7a. The ESPHome-facing shape

One `UdsHub` per `uds:` entry owns everything. Entities are ordinary ESPHome sensors registered by their platform, and
a binding (`UdsBinding`) is a plain struct in the hub's static array rather than a component per entity. Both catalog
sources end at `Catalog::open(base, size)`, so one code path is under test either way. The freestanding headers
(`uds_catalog.h`, `uds_decode.h`, `uds_proto.h`, `uds_sched.h`) hold everything that runs without ESPHome.

## 8. Verification, per tier

| tier | what it must show |
|---|---|
| `tests/host` | catalog reader against a truncated-at-every-length blob under ASan, with no out-of-bounds read and no crash; extraction truth table (signed, byteswap, cross-byte, ASCII); scale evaluation incl. sentinel → NaN and no-row-matches → NaN; response validation incl. the identifier-echo and short-response guards; NRC classification; scheduler due order, backoff schedule and one-in-flight |
| `tests/uds` (pytest) | schema accept **and** reject paths; unknown/ambiguous `field:` diagnostics; the `SAFE_READ` gate; partition sizing; compiler round-trip; byte-identical golden `mini.dcat`; **cross-check of a compiled catalog against a hand-curated reference table for the same ECU, when that private fixture is present locally** |
| `tests/components/uds` | `embed: true` config compiled by CI (no partition needed) and a partition config compiled beside it |
| `tests/hil` | a responder rig (§9) proving multi-frame reassembly on our own hardware, then real hardware |

The cross-check is the interesting one, where it can run. Two independent
derivations of the same interface can exist: the factory database, and a
table reverse-engineered independently and flagged wherever its author
distrusted a formula. Asserting them against each other turns those flags into
either agreement or a named, located discrepancy — for free, in pytest. Where
they disagree the test records both and the factory value wins; that is a
finding worth writing down, not a test to relax. The real fixture this runs
against is bench-specific and kept out of this repo (`private/`, see
`docs/CONVENTIONS.md`); `tests/uds/test_crosscheck_bms.py` skips cleanly when
it is absent, so a fresh clone still passes on the synthetic `mini` fixture
alone.

## 9. Bench validation

A responder rig is built first, because a real ECU cannot be asked to reproduce
a flow-control edge on demand: a second `isotp` instance with `tx_id` and
`rx_id` swapped, plus an `on_message` automation that answers with a canned
payload, including one large enough to force multi-frame reassembly. This
needs **no component code** — `isotp` already sends flow control as receiver
and segments as sender — so the rig is pure YAML (a per-bench config under
the gitignored `private/hil/`, see `docs/CONVENTIONS.md`).

Then real hardware, in increasing order of what it exercises: a single-frame,
shortest-possible group first, then a group whose one request serves several
fields, then the largest multi-frame response the catalog declares, to reach
the reassembly path at full stretch.

Findings specific to one bench — a bus-id collision with another node's
traffic, a front end that turns out mute, and the like — belong in the
per-bench private notes under `private/` (§`docs/CONVENTIONS.md`), not in this
design doc: they are facts about that hardware, not about the component.

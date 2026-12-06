# P9 bench sequence — rig v2

Keep binaries, credentials, logs, JSON, scope traces and archives outside this
repository, e.g. `/tmp/p9`. Only fictional traffic on the isolated rear rig hub.
The binding board/pin/power map is in `HIL.md`. Front-hub
boards are foreign: never flash or reset. Purple requires targeted chip-MAC
confirmation; White is registered only. All mutation entry points use ports.py.

## First commissioning (after C1)

1. Compile the six test images on the bench machine, which has the overridable
   `usb_pd_components` directory. Yellow includes `allow_unverified_hal: true`;
   C1 must be merged before validation/compilation. No component is vendored.

   ```bash
   for config in selftest-master selftest-yellow selftest-purple ring-cyan ring-yellow ring-purple; do
     .venv/bin/esphome compile "tests/hil/$config.yaml"
   done
   ```

2. Stage all quiet selftests and run `.venv/bin/python script/hil/selftest.py`.
   Require all expected gates and measured target topology to pass. Cyan first
   negotiates its own 12V; rail PASS, not a contract log, guards CAN results.
   The command allows the PD warm-up, then resets the quiet cast for early echo.
   If rail fails, restore the 12V contract before interpreting CAN, then rerun.
   Yellow rail/LIN/SD are n/a; Purple SD and LED are n/a; Cyan SD is disabled to
   reserve GPIO21/22 for PD. Cyan drives LIN, Purple lin0 answers.

3. Flash `script/hil/flash.sh` (Cyan, Yellow, Purple), then require:

   ```bash
   .venv/bin/python script/hil/topology.py --expect cyan.bus0=yellow.bus0 --expect yellow.bus1=purple.bus0 --expect purple.bus1=cyan.bus1
   ```

   Wiring: segA Cyan.can1↔Yellow.can1; segB Yellow.can2↔Purple.can0;
   segC Purple.mcp2515↔Cyan.can2. 125kbps; both ends terminated, including
   Yellow CAN1's external 120Ω. Do not infer this wiring from error symptoms.

4. Run C2's silicon bus-off gate on **both Yellow ports**, following its own
   runbook once merged. R1 does not implement that gate or enable C5 by default.
   Restore the ring images and recheck topology after C2's test firmware.

5. Inside one held session (`bench_lock.py run … --` or `take`):
   `.venv/bin/python script/hil/verify.py --seconds 45 --min-laps 75 --outdir /tmp/p9/first-green`
   must exit 0. The rig v2 baseline is 8.3 laps/s (HIL.md, first green run
   2026-12-06); the retired ring's rate is not comparable.

## Repeatable P9 comparisons

Supported mapping (9 images per reference):

| Role family | Cyan C6 | Yellow C5 OBDC5 | Purple classic ESP32 |
|---|---|---|---|
| ring | `ring-cyan.yaml` | `ring-yellow.yaml` | `ring-purple.yaml` |
| selftest | `selftest-master.yaml` | `selftest-yellow.yaml` | `selftest-purple.yaml` |
| profile | `p9-profile-cyan.yaml` | `p9-profile-yellow.yaml` | `p9-profile-purple.yaml` |

Choose a **compatible green rig-v2 reference SHA**. Frozen rig-v2 YAML cannot
validate against cb0db60's C5-rejecting schema. `p9_build.py --reference` is
explicit; do not compare different rigs. Preserve equal YAML hashes/tool/window.

```bash
.venv/bin/python script/hil/p9_build.py "$REF" --reference "$REF" --out /tmp/p9/ref
.venv/bin/python script/hil/p9_build.py HEAD --reference "$REF" --out /tmp/p9/now --yaml-source /tmp/p9/ref/yaml
```

`--config-only` produces no flashable images. Build off-bench; measurement tools
flash hashed factory images at 0x0 with the correct chip (C6/C5/classic ESP32),
resolve identities anew, and confirm Purple before mutation. For each manifest,
inside one held session (`bench_lock.py run … --` or `take`):

```bash
M=/tmp/p9/ref/manifest.json
D=/tmp/p9/ref
.venv/bin/python script/hil/p9_measure.py --manifest "$M" --role ring --seconds 45 --flash --out "$D/ring.json"
.venv/bin/python script/hil/verify.py --seconds 45 --min-laps 75 --outdir "$D/verify"
.venv/bin/python script/hil/p9_measure.py --manifest "$M" --role profile --seconds 90 --flash --out "$D/profile.json"
```

Repeat with `/tmp/p9/now`. Profiles add runtime sampling overhead: **never use
profile lap rates for the release baseline**. `p9_compare.py` requires zero
errors, ≥75 laps and at least the positive rig-v2 reference rate; missing data
stays REVIEW. `--no-flash` selftest provides no reach evidence; successful
preceding uploads must be retained if used to supply it.

## Evidence still owed

Old C6 SD/gateway/500kbps stress roles have no equivalent proven OBDC5 fixture.
They are removed from the supported build/flash role map rather than silently
reassigned. Their SD rotation/collection, listener and detailed timing evidence
remains open in the component `bench-pending` issues (H1,
[#132](https://github.com/kipp-ing/ESPCars/issues/132)). R1's ring covers Cyan LIN master, Purple LIN0
slave, Yellow forwarding and all controller types; it does not claim those
additional gates or the future phased sequencer.

The existing `p9_scope.py`, `p9_scope_format.py`, `p9_scope_helper.py` and
`p9_scope_compare.py` retain their
public fictional-data analysis tests. Preserve tool/settings/raw-capture hashes
outside git. Follow the scope plugin's grounding contract before acquisition;
USB/source changes can drop PD, so restore Cyan's 12V contract and rerun rail
checks afterwards. Protocol hard limits and missing evidence remain separate
from descriptive timing tolerances.

**RX-ISR entry→forward-call remains REVIEW.** Current esp_timing excludes the
IRAM callback context; wire EOF→SOF latency includes arbitration/queueing and
cannot replace that metric. No trace wrapper or component instrumentation is
added here. Detailed LIN finalization/timeout, teardown and observation-shed
checks in the component `bench-pending` issues still need dedicated compatible exercises.

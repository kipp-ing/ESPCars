# Conventions — layout, done, and the rules that don't bend

Split out of `CLAUDE.md` on 2026-07-29 to keep that file a router. Nothing here
changed in the move.

## Layout

- `components/<name>/` — the ESPHome components (Python codegen + C++ runtime)
- `docs/esphome.io/components/` — MDX component references matching the esphome.io
  content layout: flat pages for standalone components, folders with `index.mdx`
  and platform pages otherwise. Existing `docs/<component>-user-guide.md` files
  remain the longer workflow guides.
- `CODEOWNERS` — generated from component/platform `CODEOWNERS` lists by
  `script/build_codeowners.py`; do not edit the generated rules.
- `tests/<name>/` — pytest schema/codegen suites (`tests/conftest.py` maps
  `esphome.components.<name>` onto `components/`, so suites written in-tree run
  unmodified)
- `tests/components/<name>/` — component fixture fragments: `common*.yaml`
  packages, `test[-variant].<target>-idf.yaml` for compilation, and
  `validate[-variant].<target>-idf.yaml` for config-only checks.
- `tests/test_build_components/` — shared platform bases. Run fixtures through
  `script/test_build_components.py`; it composes the base and fixture with package
  vars into `.esphome/test_build_components/`, using a unique node name and
  `.esphome/build/<node>/` for each config. `config` selects all fixtures;
  `compile` (including `--only-generate`) selects only compile fixtures.
- `tests/host/` — C++ unit tests for `can_gateway/gateway_core.h`, which is
  ESPHome- and IDF-free precisely so the code that runs in the RX ISR also runs
  on the host. Plain `make`, no CMake, no test framework (`harness.h` is it),
  ASan+UBSan. This is where rule engine, slot pool/tracker, rings and backoff
  are actually tested — the bench cannot reach them.
  Freestanding core tests share `build/run_tests`. Component glue tests using
  host stubs must be named `test_glue_<name>.cpp`; each builds and runs in its
  own `build/glue_<name>` executable with the shared `main.cpp`/`harness.h`,
  flags and sanitizers. Never link glue tests together: their stubbed
  `esphome::` types and inline functions can violate the ODR, silently running
  another test's implementation. Make's `gluecheck` rejects transitive stub
  header paths (`stubs/`, `*_stubs/`, `*_stubs.h`) and generated glue runtime
  includes in the core objects' compiler dependency files.
- `tests/hil/` — the hardware bench; see [`HIL.md`](../tests/hil/HIL.md).
- `deploy/` — fictional example configs and service units for the host-side
  tools (`deploy/sdlog-fleet/`). Real instance configs live with the deployment.

## Commands

```bash
script/check.sh                                      # pytest + clang-format + config
.venv/bin/python -m pytest tests/ -q                 # fast (<1s), run always
make -C tests/host                                   # host C++ tests (~10 s)
make -C tests/host tsan                              # all host binaries with TSan in build-tsan; FILTER works
make -C tests/host coverage                          # report-only clang line coverage: tests/host/build-cov/
make -C tests/host fuzz-smoke                        # every fuzz target, seed corpus + seeded mutations (~20 s cold, ~4 s warm)
make -C tests/host fuzz CXX=clang++                  # libFuzzer (CXX defaults to clang++), FUZZ_TIME=60 s per target; Linux only
make -C tests/host fuzz-seeds                        # regenerate tests/host/fuzz/corpus/ from fuzz/gen_seeds.cpp
script/coverage_py.sh                                # report-only pytest line coverage: coverage/python/
.venv/bin/python script/check_docs.py                 # loaded schema → MDX key coverage
.venv/bin/python script/build_codeowners.py --check   # generated owner rules are current
.venv/bin/python script/ci_custom.py --list-checks    # active custom checks and count
.venv/bin/python script/check_language_schema.py      # pinned upstream dump in a temporary tree
.venv/bin/python script/test_build_components.py config tests/components/<c>/<t>.yaml    # fast, run always
.venv/bin/python script/test_build_components.py compile tests/components/<c>/<t>.yaml   # minutes, run when C++ changed
.venv/bin/python script/clang_tidy.py --list-targets  # every compile fixture, including variants and classic ESP32
.venv/bin/python script/clang_tidy.py --matrix        # CI compile/tidy target matrix (all blocking)
.venv/bin/python script/clang_tidy.py --strict        # per-target findings; requires every target build
.venv/bin/python script/size_delta.py <base-build-dir> <head-build-dir> --label <config>  # static DRAM/IRAM/flash byte deltas
```

`make -C tests/host FILTER=<substring>` runs a subset; `SAN=` drops the
sanitizers. Default `make` and `compile` build every host binary; default `make`
runs them all. The filter applies across binaries: an individual binary with
no matches is ignored, but no matches anywhere fails, as does any test or
sanitizer failure. If `.venv` is missing:
`python3 -m venv .venv && .venv/bin/pip install -r requirements_test.txt -r requirements_lint.txt`.

Coverage has no percentage gate and is separate from `script/check.sh`. Host
coverage uses clang without sanitizers in `build-cov`, runs every test binary,
and writes `coverage.lcov`, `report.txt` and per-file `html/`. Only compiled
production sources and generated production extracts count; uncompiled firmware
code is outside the host denominator. Extractors emit `*.map.json` sidecars
mapping extract lines to their original production .h/.cpp lines. The summary
unions DA lines across files, binaries and overlapping extracts: a production
line hit anywhere counts once as covered. Synthetic wrappers, sentinels and
stubs have no mapping and are excluded; DA lines count even if LLVM emits LF:0.
The LLVM text/HTML reports retain raw extract counts; the per-component summary
is the deduplicated production-line baseline. Override `CXX`, `LLVM_PROFDATA` and
`LLVM_COV` with matching clang/LLVM tools if needed (macOS defaults: `clang++`,
`xcrun llvm-profdata`, `xcrun llvm-cov`; Linux: `clang++`, `llvm-profdata`, `llvm-cov`).
Python coverage includes all Python under `components/` and `script/`, including
unexecuted files and Python subprocesses; it excludes tests. It writes terminal,
XML and HTML reports; `PYTHON` can override `.venv/bin/python`. The command
refuses to run pytest if that interpreter lacks coverage's subprocess `.pth`
hook; reinstall coverage into that venv with the command it prints.
The independent CI job **Coverage (report-only)** runs nightly on `main` and on
`workflow_dispatch`, not per PR (Jan, 2026-12-08). It publishes both totals and a
per-component line table in its summary, and uploads reports as an artifact.
It fails for broken tooling or failed tests, never for a coverage percentage,
and is deliberately absent from `Required checks`' dependencies.

## Fuzzing

Every parser of bus, network or card input has a fuzz target (Q3, #129):
`tests/host/fuzz_<name>.cpp`, built twice from the same source.

- `fuzz-smoke` links each target with `fuzz_driver.cpp` under the host compiler
  and ASan+UBSan, replays `fuzz/corpus/<name>/`, then runs `FUZZ_ITERATIONS`
  (100 000) fixed-seed mutations. Deterministic and blocking: `script/check.sh`
  and CI's host-tests job run it. It fails on any sanitizer report, any
  `FUZZ_CHECK`, any `FUZZ_COUNTER` the run never reached, and a checked-in
  corpus that differs from `make fuzz-seeds` output. Run it whenever a
  parser below, a target, or a seed changes.
- `fuzz` is coverage-guided libFuzzer (`-fsanitize=fuzzer`). Apple clang ships no
  libFuzzer, so it runs on Linux clang with the runtime installed
  (`apt-get install clang libclang-rt-dev`). CI's **Fuzz** job runs it for 60 s per
  target and uploads crash artifacts. #211 made it block every PR once it ran with
  zero findings; since 2026-12-08 (Jan) it runs nightly on `main` (02:17 UTC) and on
  `workflow_dispatch` instead, outside `Required checks`. A finding shows as a red
  scheduled run on `main`; triage it as below. Its job summary shows
  the `make fuzz` outcome and every `FAILED:` run, so a broken build never reads as
  "no findings".
- One target by hand, from `tests/host`:
  `./build-fuzz-smoke/fuzz_<name> --iterations N --seed S --artifact-dir D fuzz/corpus/<name>`;
  `--replay-only <file>` replays one reproducer (`--iterations` must be a positive
  number; `fuzz-smoke` refuses `FUZZ_ITERATIONS=0`). Create `D` first.

| Target | Entry points |
|---|---|
| `lin` | `LinProtocolHandler::receive_decode`, break/timeout/frame-error events |
| `isotp` | `RxTransfer::on_frame` + `poll`; `TxTransfer` round trip |
| `uds_response` | `classify_response`, `field_covered`, `extract_raw_bits/ascii/hexdump` |
| `uds_catalog` | `Catalog::open` (raw and CRC-fixed), accessors, `find()` |
| `ccp` | `decode_dto`, `daq_anchor_matches`, `CcpHub::on_frame` |
| `portal` | `form_value`, `evaluate_action_text/json`, `match_route`, `parse_after` |
| `collection` | `parse_range`, `decode_chunk_name`, `parse_chunk_name`, `parse_raw_sector_query`, `parse_chain_page_query` |
| `sdlog` | `TornTailScanner`, `ClockTailScanner`, `parse_clock_line`, `parse_utc_line`, `parse_meta_stamp`, `parse_raw_fat32_bpb` |

Two seeded or exhaustive tests sit next to them. `test_uds_catalog.cpp`'s
`uds_catalog_truncation_fuzz_every_length` cuts a valid blob at every length and
requires each prefix to be refused, so `uds_catalog` covers contents, not length.
`tests/sd_logger/test_sdlog_fuzz.py` is the Python reader's half of `sdlog`: a
seeded `random.Random` mutation of the synthetic reader fixtures through
`StreamReader(estimates=True)` and `parse_file`, where only `ReadError` may
escape the first and nothing the second.

**Adding a target.** One `fuzz_<name>.cpp` that defines only
`LLVMFuzzerTestOneInput` (no `main`, no `harness.h`) and includes
`fuzz_common.h`. Document the input layout and invariants in its header comment;
check each invariant with `FUZZ_CHECK`; declare at least one `FUZZ_COUNTER` that
proves the parser was reached; hand the parser `fuzz::exact_copy` slices, never a
`std::vector`; reset global and stub state per input. The Makefile wildcard picks
the file up; per-target flags, stubs and generated headers go next to the other
`fuzz_*.o` lines and mirror the matching `test_glue_*` lines. Fuzz objects never
join `CORE_OBJS`, so `gluecheck` and default `make` stay as they are. A helper
extracted from an anonymous namespace goes into a generated extract that
`tests/host/coverage_report.py` classifies as production (`sd_logger_<x>.inc`,
`gateway_<x>.inc` or a listed name); any other name fails `make coverage` with
"Unclassified generated extract". Seeds: a `<name>_seeds()` section in
`fuzz/gen_seeds.cpp`, synthetic only, 1-20 files of at most 4 KiB, then
`make -C tests/host fuzz-seeds` and commit them (it never deletes a renamed
seed; `fuzz-smoke` fails on the stale file). Add the name to `tests/ci_custom/test_fuzz_wiring.py`. Prove once that the
target bites: plant a bug in a scratch copy (`*_DIR=` override, or the generated
extract) and watch it fail.

**Crash triage.** A finding in production code is never fixed silently in the
same change. Copy the reproducer (the driver prints its path, under
`build-fuzz-smoke/artifacts/<name>/`) to `tests/host/fuzz/crashes/<name>/`, which
neither run replays, and open an issue with file:line and the cause. A Python
reader finding stays as a strict `xfail` carrying the reproducer bytes (see
`KNOWN_FINDINGS` in `test_sdlog_fuzz.py`). A wrong harness invariant is not a
finding: fix the harness.

## Definition of done — every change

1. Behavior changes ship with schema tests in `tests/<component>/` (validation
   acceptance AND rejection paths).
2. New config keys/actions must also appear in a `tests/components/` yaml so CI
   compiles them.
3. `pytest` green and `esphome config` green on all build yamls before commit.
4. C++ touched → `esphome compile` at least one affected target locally.
5. `gateway_core.h` touched → host cases in `tests/host/` and `make -C
   tests/host` green. Concurrency contracts (seqlocks, the slot tracker's
   driver-FIFO mirror) get a case with a real thread, not a reasoned argument:
   that is how the `SnapshotRing` reader fence was found.
6. C++ follows `.clang-format` (ESPHome style); CI enforces it.
7. Component behavior changed → the bench gate, `verify.py` exit 0, run once per
   wave on its train (see "Trains" below and [`HIL.md`](../tests/hil/HIL.md)).
   Without the bench the change is
   bench-pending: the PR says `Refs #N`, not `Closes #N`, and #N is labelled
   `bench-pending` (open one if none) with a **Bench check.** section: what
   could differ and the bench check (see Behavior neutrality).

## Behavior neutrality

Moved from the upstream-quality plan (deleted in F5,
[last version](https://github.com/kipp-ing/ESPCars/blob/d32cd38600b4614fb22c2b0dfa08fa229fe3d5a8/docs/PLAN-esphome-quality.md#L36)).

The bench (`verify.py`) is the gate for component behavior, and it may be
offline. Every PR is therefore one of three kinds:

- **mechanical**: the gates `script/check.sh` and the CI compile matrix are
  enough to merge.
- **behavior change**: component behavior changes and the bench ran it:
  `verify.py` exit 0 is recorded under Bench in the PR (item 7 above). An
  intended behavior change needs Jan's approval at spec time
  ([`PLAN-robustness.md`](PLAN-robustness.md), the loop, step 1).
- **bench-pending**: `[bench-pending]` in the title. It is merged once the
  review and CI are green. The PR says `Refs #N`, not `Closes #N`, so its issue
  stays open, labelled `bench-pending` (open one if none) with a **Bench check.**
  section: what could differ and the bench check. Its bench check happens once,
  in the bench run, not per PR (decided 2026-11-22); that run is now H1
  ([#132](https://github.com/kipp-ing/ESPCars/issues/132)), which closes the issue with the evidence.

These must stay **exactly** the same, and any change to them is bench-pending:

- whatever goes on the wire: CAN/LIN frames, IDs, payloads, TX timing and TX
  conditions
- the RX ISR path, the slot tracker, rings, seqlocks, and everything else in
  `gateway_core.h`
- on-card and on-wire formats: the sd_logger record format and file naming, the
  collection protocol, the portal JSON and the UDS catalog format. These are
  contracts with code outside the device.
- the YAML schema: what validates, defaults, error behavior. Deprecate rather
  than break (see Hard rules below).

These may differ when the result is near-identical, so they count as mechanical:

- log text, log level, `dump_config()` output
- internal container types and buffer sizes, as long as capacity limits stay
  the same or grow
- the order of initialization inside one component's `setup()`, if nothing
  observable depends on it
- RAM and flash use, as long as nothing regresses by more than a few percent

When in doubt, call it bench-pending.

## CI and `main`

### Trains: component PRs, the train PR and the bench gate

Decided by Jan on 2026-12-08: one bench gate per wave, not one per PR, and CI
to match.

- A wave's component PRs target `train/<wave>`, a branch off `main`, and are
  reviewed and merged there. Stack them in the wave's train order. They get the
  fast CI tier: schema tests + config validation + no-private-data, host tests
  with fuzz-smoke, clang-format, source and hook lint, and the HA glue.
- One train PR, `train/<wave>` → `main`, gets the full CI (TSan, the compile
  matrix with clang-tidy, the bench ring images, size delta) and the bench gate:
  `verify.py` exit 0 on that tree, with the result posted on the train PR. Then
  it merges with a merge commit.
- `Closes #N` lines go in the train PR body: GitHub closes issues only on a
  merge into the default branch, so one in a component PR into `train/<wave>`
  closes nothing. Bench-pending work still says `Refs #N`.
- A PR that is not part of a wave (CI, tooling, docs) targets `main` directly
  and gets the full tier. A PR into `main` that changes only `docs/**` and
  `*.md` files gets the fast tier; validation and lint still check the docs.
  A push to `main`, the nightly schedule and `workflow_dispatch` always run
  everything.
- CI's first job, **Select CI tier** (`changes`), decides this with a
  `git diff --name-only` between the PR merge commit and its first parent, and
  heavy jobs skip on its `full_ci` output. Its summary says which tier ran and why.
- A base change does not re-run CI. If GitHub retargets an open component PR
  to `main` (its train branch was deleted), its green `Required checks` is still
  the fast tier's: push a commit or re-run CI before merging.

### Rules

- `script/vendor_skills.py verify` blocks and `drift` is report-only in both
  `script/check.sh` and the CI `upstream-lint` job; CI appends drift to its summary.

- `main` takes changes only through a PR, and the ruleset `main-protection`
  requires a green `Required checks`, pinned to the GitHub Actions app. That job
  in `.github/workflows/ci.yml` collects all the others. Add a new job to its
  `needs:`, never to the ruleset: a required context that never reports blocks
  every merge. It runs on every PR, whatever its base: a job the tier skipped
  reads as passed, a failed or cancelled one fails it. Nightly-only jobs (Fuzz,
  Coverage) and the report-only size delta are not in its `needs:`.
- The bench ring images `tests/hil/ring-yellow.yaml` and `ring-purple.yaml`
  compile in the full tier (`hil-images`) exactly as `script/hil/flash.sh` builds
  them. `ring-cyan.yaml` cannot: `cyan_power.yaml` pulls the usb_pd fork from a
  local path ([#95](https://github.com/kipp-ing/ESPCars/issues/95)).
- CI runs everything `script/check.sh` runs, plus the compile matrix. When you
  add a step to one of them, add it to the other too. Until 2026-10-10 the
  private-data guard ran only in `check.sh`.
- Ruff, Ruff format, pyupgrade, yamllint, EOF, trailing-whitespace, ci-custom,
  hook-config and clang-tidy block both `script/check.sh` and CI. Local
  clang-tidy analyzes available builds and skips missing/stale targets; CI's
  compile matrix uses `--strict` on every compile fixture (including variants
  and classic ESP32). Every target has zero findings and blocks both the local
  lint runner and CI.
  Successful runner compile/codegen writes per-target source hashes to
  `.esphome/build/<node>/espcars-build-stamp.json` (already covered by `.gitignore`'s
  `.esphome/` rule), so checkout mtime changes are harmless; unstamped builds use
  the legacy mtime fallback.
- The compile/tidy matrix and target discovery use the default checkout ref,
  the PR merge commit on pull requests, just like validation and host tests.
  The report-only `size-delta` job reuses three merge-commit ELFs from that
  matrix and builds its first parent (the current base-branch tip): can_gateway
  C6, linbus classic ESP32, and sd_logger C6. The delta measures what merging
  the PR changes. Reusing the head avoids three additional compiles; all compile
  legs and size-delta share one OS/requirements-keyed cache for PlatformIO and
  native IDF/ccache; `ESPHOME_IDF_DEFAULT_TARGETS=all` makes the first saver
  install every chip's toolchain. ELF uploads tolerate failures, and size-delta is excluded
  from Required checks. Its summary gives
  static DRAM (data/bss/noinit), IRAM (vectors/code/data), and flash bytes with
  signed deltas; flash includes allocated PROGBITS and init/fini/preinit arrays,
  so initialized RAM also occupies flash. C6 DRAM and IRAM share
  SRAM. Runtime heap/stack usage and RTC RAM are excluded. Fixture/compiler changes
  can affect the totals; this is a fixed-config comparison, not a component-only
  attribution. Missing builds are reported as unavailable, never as zero.
- Documentation key coverage (`script/check_docs.py`) and generated ownership
  (`script/build_codeowners.py --check`) also block `check.sh` and the CI lint
  job. The docs checker imports hub/platform schemas and automation registries
  in a fresh process, walks nested mappings and validates each automation section.
  It requires local keys as bold configuration bullets; inherited ESPHome entity,
  pin and automation options are covered by links to their upstream references.
  Deprecated aliases count. Key names in examples/comments alone do not count.
  Missing/unknown keys, missing platform pages and stale owner rules fail.
- The language-schema gate (`script/check_language_schema.py`) copies installed
  ESPHome and overlays this tree's components in a temporary directory, then runs
  the checksum-verified upstream dumper from the pinned tag unchanged. Exceptions,
  missing component dumps or missing hub/platform CONFIG_SCHEMA entries fail.
  Q4 tolerates four known omitted CONFIG_SCHEMA entries: can_gateway's sensor,
  binary_sensor and text_sensor platforms, and uds.sensor. They use function
  dispatchers that upstream does not extract (cg#10 in #135, uds#10 in #133).
  Only those `KNOWN_FINDINGS` are tolerated; new findings and setup/dump failures
  block `check.sh` and CI's validate job. `--report-only` is a compatibility
  alias for the same policy. A disappeared known finding fails with exit 1 and
  requires removal from `KNOWN_FINDINGS`, so it cannot hide a later regression.
  The verified upstream script is cached in `.cache/language-schema/`, keyed by
  tag and SHA256 and checked again on every use. The cache is used before the
  network. Offline, an explicit copy can also be supplied with
  `--upstream-script <copy-of-script/build_language_schema.py-from-the-pinned-tag>`
  or `ESPCARS_UPSTREAM_SCHEMA_SCRIPT` (the option takes precedence).
  `check.sh` uses `--prepare-script` to acquire the script first: only exit 75
  (no cache and download unavailable) prints a SKIP reason and continues.
  Normal invocation, including CI, always fails in that situation; invalid
  checksums, version mismatches and dump failures never skip.
  An ESPHome pin bump must re-read that script and update `SCRIPT_HASHES` too.
- The no-commit-to-branch hook also remains advisory in `check.sh` and CI: the commit-time
  hook rejects `main`, including legitimate post-merge CI runs on that branch.
- Merge with a merge commit, as the history does.
- If PRs stop getting runs: this repo got its first run ever only from a manual
  `gh workflow run CI --ref <branch>`, and push/PR runs followed only after
  that. `workflow_dispatch:` stays in `ci.yml` for that reason. Check
  `gh api 'repos/kipp-ing/ESPCars/actions/runs?per_page=1'` before assuming
  that a PR without checks is green.

## Hard rules

- Components must stay **external-component-safe**: never require edits to
  esphome core. `USE_*`/sizing defines are emitted via `cg.add_define(...)` in
  the component's Python — never assume `esphome/core/defines.h` entries.
- Don't break released YAML schemas silently. Deprecate with a warning for one
  release cycle (see `can_gateway.inject` → `can_gateway.send`).
- TX on a vehicle bus is safety-relevant: keep examples/docs observe-first, and
  never widen a default that causes transmission.
- Pin esphome and every direct test dependency exactly (`==`) in
  `requirements_test.txt`; `tests/ci_custom/test_tooling.py` rejects any other
  specifier. The esphome pin also fixes PlatformIO, esptool and the ESP-IDF
  version (no platform base sets one). Transitive deps of the test tools are not
  locked. The esphome pin is **bumped regularly**: every esphome release, in its
  own PR, with the full compile matrix (decided 2026-11-22). That PR also runs
  `clang-tidy` n/n, updates README's tested version, and needs `verify.py` exit 0
  when the bump changes the IDF version or component behavior.
- **Real, bench-specific diagnostic data never goes in this repo.** A DID, a
  tester address, a field name, a catalog format — all fine as generic or
  fictional examples (the `mini` fixture in `tests/uds/fixtures/` is the
  canonical one; extend it rather than inventing a second). What is never
  committed: a real vehicle's model/manufacturer name, a compiled factory
  catalog derived from a real vehicle's diagnostic database, real
  reverse-engineered decode tables, real measured telemetry, or an absolute
  path into a sibling private repo. That data lives outside this repo
  entirely, in the consuming project's own repository — not under a
  gitignored directory here either. Tests that could use it skip cleanly
  (pytest `skipif`/`pytestmark`, or C++ `SKIP_IF` in `tests/host/harness.h`)
  when it is absent, so a fresh clone and CI both pass without it. A test
  whose *source*, not just its data, hardcodes real field names/DIDs belongs
  in that consuming project, not here.
  `script/check_no_private_data.py` (run from `script/check.sh`) greps
  tracked and non-ignored new text files (including MDX) for the known markers of this — extend its pattern list
  rather than silencing a hit.

## Review lessons

From the 2026-11-23 ESPHome-style review (deleted in F5,
[last version](https://github.com/kipp-ing/ESPCars/blob/d32cd38600b4614fb22c2b0dfa08fa229fe3d5a8/docs/REVIEW-esphome-2026-11.md#L25)). Its open rows
are GitHub issues; lesson 6, porting the rest of upstream's `ci-custom`, is Q4
([#130](https://github.com/kipp-ing/ESPCars/issues/130)).

1. Bugs live in the glue, not the cores: setup ordering, subscription timing,
   task boundaries, stop/undo paths. Host tests covered `gateway_core.h`,
   `isotp_core.h`, the policies and the schemas, and no test ran component glue.
   Since #49–#53, `tests/host/test_glue_*.cpp` does, one binary each (see
   Layout above).
2. A gate belongs at the send choke point, not at one entry point (`uds` read
   was gated, poll was not).
3. Schema bounds must match the C++ widths: `uint8_t` counts, payload lengths,
   millisecond timeouts at or above 2^31.
4. Never pass a pointer into an automation: `delay:` copies the pointer, not the
   data.
5. When a bug class is fixed once, sweep for its siblings (the `log_tap`
   receive gate missed statistics and `last_frame`).

## Sources

Moved from the upstream-quality plan (deleted in F5,
[last version](https://github.com/kipp-ing/ESPCars/blob/d32cd38600b4614fb22c2b0dfa08fa229fe3d5a8/docs/PLAN-esphome-quality.md#L18)).

The standard, as read from esphome `dev` on 2026-11-22:

- https://developers.esphome.io/contributing/code/ — naming, memory, logging, `final`
- https://developers.esphome.io/architecture/components/ — `DOMAIN`, `CODEOWNERS`, `MULTI_CONF`, setup/loop rules
- https://developers.esphome.io/architecture/ci/component_tests/ — `tests/components/<name>/` layout
- https://developers.esphome.io/contributing/submitting-your-work/ — PR size and scope rules, AI policy
- https://github.com/esphome/esphome/blob/dev/script/ci-custom.py — the custom lint checks
- https://github.com/esphome/esphome/blob/dev/.clang-tidy — `Checks: '*'`, `WarningsAsErrors: '*'`
- https://github.com/esphome/esphome/blob/dev/pyproject.toml — ruff rule set
- https://github.com/esphome/esphome/blob/dev/.pre-commit-config.yaml — tool versions
- https://github.com/esphome/esphome/blob/dev/requirements_test.txt — tool pins

Pinned upstream versions on that date: ruff 0.17.5, pyupgrade 3.22.0 (`--py312-plus`),
yamllint 1.38.0, clang-format 23.1.3, pylint 4.1.4, prek 0.5.11. Re-read the
sources at the start of each work package, because upstream moves.

On every esphome bump (see Hard rules), re-read these sources and update the
tool pins (`requirements_lint.txt`, `.pre-commit-config.yaml`) to match.

## Known sharp edges

- `cyclic_sends` intervals are floored by the main-loop period (~16 ms) —
  high aggregate load needs many cyclic IDs ([#78](https://github.com/kipp-ing/ESPCars/issues/78)). A healthy TWAI port
  delivering no RX while its sibling cycles bus-off was fixed on 2026-07-25, but
  its bus-off entry path has **not yet run on the bench** ([#77](https://github.com/kipp-ing/ESPCars/issues/77)). Open
  work is tracked in GitHub issues, not in docs.
- The ESP32-C5 stays rejected by default at config time (V27) and by an
  `#error`: its TWAI-FD HAL v2 contract is host-tested but still silicon-pending.
  C1 (#67) added the temporary `allow_unverified_hal: true` for the bench only;
  C3 removes the bypass and rejection after the silicon gate C2
  ([#70](https://github.com/kipp-ing/ESPCars/issues/70)). Don't delete the guard early.
- A shed forward still gets received and tapped, so observation, snapshot and
  bus load survive a shed — except in a build with no diagnostics at all, where
  `CAN_GATEWAY_HAS_RX_TAPS` compiles the whole tap path away. Keep
  `tests/components/can_gateway/common_bridge.yaml` diagnostics-free; it is the only
  config compiling that branch.

## Provenance

Extracted from the in-tree development fork `swifty99/esphome`:
`can_gateway` from branch `can-gateway-v06` (eed11f7b46),
`linbus` from branch `linbus` (e9bfc1bdb6),
`isotp` from branch `can-gateway-v06` (805122b5c, layered on can_gateway v0.6).
Upstreaming to esphome/esphome remains a goal — keep component code in
upstream-mergeable shape (in-tree layout, CODEOWNERS-style docs, esphome test
conventions).

The ESP32-C6 reference PCB (CAN + Modbus + LIN) lives in the
`PCB-ESP32C6-Adapter-CAN-Modbus-LIN` repo (git.kipp.ing); its docs hold the
can_gateway spec history.

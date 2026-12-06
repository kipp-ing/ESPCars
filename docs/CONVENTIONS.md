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
.venv/bin/python script/check_docs.py                 # loaded schema → MDX key coverage
.venv/bin/python script/build_codeowners.py --check   # generated owner rules are current
.venv/bin/python script/test_build_components.py config tests/components/<c>/<t>.yaml    # fast, run always
.venv/bin/python script/test_build_components.py compile tests/components/<c>/<t>.yaml   # minutes, run when C++ changed
```

`make -C tests/host FILTER=<substring>` runs a subset; `SAN=` drops the
sanitizers. Default `make` and `compile` build every host binary; default `make`
runs them all. The filter applies across binaries: an individual binary with
no matches is ignored, but no matches anywhere fails, as does any test or
sanitizer failure. If `.venv` is missing:
`python3 -m venv .venv && .venv/bin/pip install -r requirements_test.txt -r requirements_lint.txt`.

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
7. Component behavior changed → the bench gate, `verify.py` exit 0. See
   [`HIL.md`](../tests/hil/HIL.md).

## CI and `main`

- `script/vendor_skills.py verify` blocks and `drift` is report-only in both
  `script/check.sh` and the CI `upstream-lint` job; CI appends drift to its summary.

- `main` takes changes only through a PR, and the ruleset `main-protection`
  requires a green `Required checks`, pinned to the GitHub Actions app. That job
  in `.github/workflows/ci.yml` collects all the others. Add a new job to its
  `needs:`, never to the ruleset: a required context that never reports blocks
  every merge.
- CI runs everything `script/check.sh` runs, plus the compile matrix. When you
  add a step to one of them, add it to the other too. Until 2026-10-10 the
  private-data guard ran only in `check.sh`.
- Ruff, Ruff format, pyupgrade, yamllint, EOF, trailing-whitespace, ci-custom,
  hook-config and clang-tidy block both `script/check.sh` and CI. Local
  clang-tidy analyzes available builds and skips missing/stale targets; CI's
  dedicated Required check uses `--strict` and requires all seven builds.
  Successful runner compile/codegen writes per-target source hashes to
  `.esphome/build/<node>/espcars-build-stamp.json` (already covered by `.gitignore`'s
  `.esphome/` rule), so checkout mtime changes are harmless; unstamped builds use
  the legacy mtime fallback.
- Documentation key coverage (`script/check_docs.py`) and generated ownership
  (`script/build_codeowners.py --check`) also block `check.sh` and the CI lint
  job. The docs checker imports hub/platform schemas and automation registries
  in a fresh process, walks nested mappings and validates each automation section.
  It requires local keys as bold configuration bullets; inherited ESPHome entity,
  pin and automation options are covered by links to their upstream references.
  Deprecated aliases count. Key names in examples/comments alone do not count.
  Missing/unknown keys, missing platform pages and stale owner rules fail.
- Only no-commit-to-branch remains advisory in `check.sh` and CI: the commit-time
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
  locked. Bump esphome in its own PR: full `compile` matrix, `clang-tidy` n/n,
  README's tested version, and `verify.py` exit 0 when the bump changes the IDF
  version or component behavior.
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

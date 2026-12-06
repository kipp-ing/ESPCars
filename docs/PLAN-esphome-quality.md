# Plan — ESPHome upstream quality

**Goal:** every component in this repo meets the standard that esphome/esphome
enforces on code it merges. Upstreaming itself is *not* scheduled. The goal is
that it could start any time without a cleanup first.

Decided 2026-11-22 (Jan):

1. Target is **upstream-mergeable**, not just "ESPHome-style external".
2. While the bench is offline, changes stay **behavior-neutral where it
   matters** (definition below). A result that is almost identical is fine.
3. The esphome pin is **bumped regularly**: every esphome release, in its own PR,
   with the full compile matrix. Phase 0 bumps it to 2026.11.0.

Executed mostly by Codex, one phase per branch and per PR. Agent rules are in
[`AGENTS.md`](../AGENTS.md).

## Sources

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
sources at the start of each phase, because upstream moves.

## Baseline (2026-11-22)

| Area | Upstream | ESPCars |
|---|---|---|
| ruff, upstream rule set | clean | 42 findings in `components/`, 100 in `script/`, 91 in `tests/`, 4 in `custom_components/`; 27 files need `ruff format` |
| `DOMAIN = "<name>"` | required | missing in 6 of 7 components (linbus has it) |
| `ci-custom.py` checks | clean | 6 banned calls (`std::to_string`, `sprintf`), 8 integer `#define`s, 1 header without `#pragma once`, 7 linbus files without a namespace, 2 linbus TAGs in the wrong form, no `ESPHOME_LOG_TAG` |
| clang-tidy | enforced, warnings are errors | not run at all |
| clang-format | 23.1.3 | 13.0.1 |
| `final` on leaf classes | required | 0 |
| Heap after `setup()`, `std::vector` for fixed sizes | avoid | 76 `std::vector`, 32 `std::function`, 28 `std::string`; not yet sorted into "fine" and "fix" |
| Component tests | `tests/components/<name>/common.yaml` + `test.<target>.yaml` | equivalent under `tests/build/`, plus pytest schema suites and host C++ tests |

## Behavior neutrality

The bench (`verify.py`) is the gate for component behavior, and it may be
offline. Every PR is therefore one of two kinds:

- **mechanical**: the gates `script/check.sh` and the CI compile matrix are
  enough to merge.
- **bench-pending**: `[bench-pending]` in the title. It is merged once the
  review and CI are green, and gets a row in the P9 ledger below. Its bench
  check happens in P9, not per PR (decided 2026-11-22).

These must stay **exactly** the same, and any change to them is bench-pending:

- whatever goes on the wire: CAN/LIN frames, IDs, payloads, TX timing and TX
  conditions
- the RX ISR path, the slot tracker, rings, seqlocks, and everything else in
  `gateway_core.h`
- on-card and on-wire formats: the sd_logger record format and file naming, the
  collection protocol, the portal JSON and the UDS catalog format. These are
  contracts with code outside the device.
- the YAML schema: what validates, defaults, error behavior. Deprecate rather
  than break (`docs/CONVENTIONS.md`).

These may differ when the result is near-identical, so they count as mechanical:

- log text, log level, `dump_config()` output
- internal container types and buffer sizes, as long as capacity limits stay
  the same or grow
- the order of initialization inside one component's `setup()`, if nothing
  observable depends on it
- RAM and flash use, as long as nothing regresses by more than a few percent

When in doubt, call it bench-pending.

## Phases

Each phase lists its scope, its kind, and when it is done. Every phase ends
with `script/check.sh` green and CI green.

### P0 — Agent setup and pin bump · mechanical

Add `AGENTS.md` and this plan. Bump `esphome` to 2026.11.0, and fix whatever
the bump surfaces.

**Done:** the full CI compile matrix is green on 2026.11.0.

### P1 — Upstream tooling · infrastructure, no component code

Two PRs: **P1a** is items 1–3 and 5 (pre-commit, ruff, `ci_custom.py`, CI
wiring). **P1b** is item 4 (clang-tidy) plus its own CI wiring.

1. `.pre-commit-config.yaml` with the upstream hooks and versions: ruff,
   ruff-format, pyupgrade `--py312-plus`, yamllint and clang-format, plus the
   pre-commit-hooks for whitespace and newlines.
2. Copy the ruff `[tool.ruff]` config from upstream `pyproject.toml`, except
   `known-first-party`, which becomes our component layout.
3. `script/ci_custom.py`: port the upstream checks that apply to external
   components. Leave out the `esphome/const.py`, core-only, board-generation
   and alias-registry checks. Each check that is left out gets a one-line reason
   in the file.
4. clang-tidy: adopt upstream `.clang-tidy`. Get `compile_commands.json` from
   a `script/test_build_components.py compile` of each `tests/components/` target, then run
   `clang-tidy` (the upstream-pinned version) on `components/` only.
   This is the hardest step, so it goes in its own PR.
5. Every new check goes into both `script/check.sh` and `ci.yml`
   (`docs/CONVENTIONS.md`, "CI and main"). New CI jobs start **report-only**.
   A job moves into `needs:` of `Required checks` only once it reports zero
   findings, and never goes into the ruleset directly.

**Done:** each tool runs locally and in CI and reports a finding count that
matches the baseline.

#### P1a reproducible baseline

Reference: esphome/esphome dev at
`03eebae7b6e4cc81058f36a00a7f8c0c98eba341`. Use
`.venv/bin/python script/lint_report.py` with `requirements_lint.txt` installed.
The runner is read-only, includes tracked and non-ignored new files, and shares
the pre-commit byte-exact exclusions. `ci_custom.py` scans tracked `components/`
only. The existing blocking clang-format gate still scans only `components/`.

Measured against the pre-P1a tree (`ab95f7d`) with the new configuration, and
again after P1a; no existing source findings were fixed:

| Tool | Before | After | Count unit |
|---|---:|---:|---|
| ruff | 242 | 242 | diagnostics |
| ruff-format | 72 | 72 | files |
| pyupgrade | 4 | 4 | files |
| yamllint | 7 | 7 | diagnostics (all warnings) |
| clang-format 13.0.1, all hook-selected C/C++ | 86 | 86 | replacements in 11 test files |
| clang-format 13.0.1, existing components gate | 0 | 0 | replacements |
| end-of-file-fixer | 1 | 1 | files |
| trailing-whitespace | 1 | 1 | files |
| no-commit-to-branch | 0 | 0 | protected-branch findings |
| ci-custom | 120 | 120 | diagnostics |
| prek hook-config validation | 0 | 0 | errors |

These measurements supersede the preliminary counts above for P1a tooling.
Ruff's component-layout configuration reports 37 in `components/`, 100 in
`script/`, 100 in `tests/`, 4 in `custom_components/`, and 1 in `tests_ha/`.
The preliminary 42/100/91/4 and 27 formatter files were not reproduced against
this reference/configuration; the source tree was unchanged during measurement.
The wider pre-commit C/C++ scope accounts for the 86 formatting replacements
outside the existing clean component gate. Both whitespace hooks flag only
`CLAUDE.md`.

The full applicable upstream custom-check set finds 6 missing domains, 8 integer
defines, 1 missing pragma, 7 namespace findings, 11 legacy tag declarations,
30 unbraced log bodies, 44 bare log ternary literals, 5 `std::nothrow` uses,
7 inclusive-language findings, and 1 `sprintf` call. No `std::to_string` call was
found; the preliminary combined count of 6 banned calls was not reproduced.
All other ported checks report zero. Each of the 36 checks has bad/good snippet
coverage. The port documents its two upstream scanner corrections (offset-zero
matches and the extension check's empty-suffix wildcard) and every omitted check.
Clang-tidy remains P1b; clang-format's upgrade remains the P3 reformat-only PR.

#### P1b reproducible clang-tidy baseline

Reference: esphome/esphome dev at
`03eebae7b6e4cc81058f36a00a7f8c0c98eba341`; clang-tidy **23.1.4** from
upstream `requirements_dev.txt`. `.clang-tidy` preserves upstream's complete
check selections and options, adding only the external-component header filter.
No additional checks are disabled.

For the P1b baseline, compile the seven YAMLs printed by
`.venv/bin/python script/clang_tidy.py --list-targets`, then run
`.venv/bin/python script/clang_tidy.py --report-only -j 6`.
The native ESP-IDF CMake databases supply flags and toolchain paths. The runner
ports upstream's GCC flag filtering, target handling, toolchain/multilib include
probes, C++20 and module options. Xtensa explicitly selects i386 so upstream's
32-bit x86 fallback also works on ARM hosts. GCC's CMake PCH is omitted.

Repository C++ sources and headers are analyzed directly using the matching
build-copy TU's flags. Temporary include symlinks take precedence over generated
component copies. A Clang VFS overlay also redirects copied component paths to
repository files, covering quoted includes resolved relative to generated build
headers before `-I` search paths. A synthetic `clang++ -E -H` regression test
uses divergent repo/build files to verify both current headers and the generated
core headers/defines, without compiling firmware or modifying the build copies.

Existing C++ source/header edits do not require refreshing copies. The runner
skips the target with its `esphome compile` command (fails with `--strict`) if
any active component's C/C++ file is absent from its build copy (including new
headers/TUs), generated
`src/esphome/core/defines.h` is missing, or its timestamp predates an active
component's `__init__.py`. Header-only dependencies are checked too. Python and
assets are not build-copyable C++ files; YAML/codegen/define changes still need
`esphome compile`. The timestamp check is conservative, not a content hash.
Each target also analyzes a TU including every header of its
active repository components, equivalent to upstream `--all-headers`. The seven
prepared builds cover all 11 repository C++ TUs and 33 headers: 15 ordinary TU
invocations (including dependencies) plus seven header TUs, **22 invocations**.
This baseline covers the enabled branches of these seven configs, not every
optional branch in the full compile matrix.

Measured before and after P1b, with no changes under `components/`: **266 → 266**
findings, **zero `clang-diagnostic-error`**, zero tool errors. A finding is unique
by repository path, line, column, check and message across all TUs/targets.
Diagnostics naming several checks count once per named check; notes do not count.

| Check | Before | After |
|---|---:|---:|
| bugprone-branch-clone | 1 | 1 |
| bugprone-incorrect-roundings | 2 | 2 |
| bugprone-not-null-terminated-result | 1 | 1 |
| clang-analyzer-core.BitwiseShift | 1 | 1 |
| clang-analyzer-deadcode.DeadStores | 1 | 1 |
| clang-analyzer-optin.performance.Padding | 1 | 1 |
| clang-diagnostic-unused-private-field | 1 | 1 |
| cppcoreguidelines-avoid-non-const-global-variables | 5 | 5 |
| cppcoreguidelines-no-malloc | 6 | 6 |
| modernize-concat-nested-namespaces | 18 | 18 |
| modernize-loop-convert | 10 | 10 |
| modernize-raw-string-literal | 64 | 64 |
| modernize-use-using | 6 | 6 |
| readability-braces-around-statements | 45 | 45 |
| readability-duplicate-include | 1 | 1 |
| readability-identifier-naming | 96 | 96 |
| readability-inconsistent-ifelse-braces | 3 | 3 |
| readability-redundant-control-flow | 1 | 1 |
| readability-simplify-boolean-expr | 3 | 3 |
| **Total** | **266** | **266** |

| Component | Before | After |
|---|---:|---:|
| can_gateway | 7 | 7 |
| ccp | 1 | 1 |
| isotp | 1 | 1 |
| linbus | 93 | 93 |
| portal | 35 | 35 |
| sd_logger | 121 | 121 |
| uds | 8 | 8 |

P5 keeps its risk-based order: the counts support starting with ccp/isotp,
then uds/portal before the larger linbus/sd_logger work. can_gateway remains
last despite its small count because its ISR and lock-free contracts dominate
risk. No finding fixes belong in P1b.

`lint_report.py` includes clang-tidy and explicitly skips it when no local CMake
build exists. With partial local builds, available targets are analyzed; each
missing or stale target gets a SKIP line with its reason and compile command.
Summaries list the analyzed targets and mark incomplete counts as partial.
The separate CI job uses `--strict` to treat missing or stale builds as tool
errors, compiles these same seven configs, caches native ESP-IDF/ccache as well
as PlatformIO, and writes per-check and per-component tables to the step summary.
It started report-only and outside Required checks in P1b; P5e makes it blocking
and adds it to `Required checks.needs` after the cleanup reaches zero findings.
Tool/compiler errors fail even in report-only mode. The P1a tool counts above
remain unchanged after adding this infrastructure.

### P2 — Python cleanup · mechanical

One PR each for `components/`, `script/`, `tests/` and `custom_components/`.
Each PR first runs `ruff --fix` and `ruff format`, then fixes the remaining
findings by hand. Add `DOMAIN` to every component.

**P2 done:** P2a cleaned `components/` and `custom_components/`; P2b cleaned
`script/`, `tests/` and `tests_ha/`, plus YAML comments and whitespace/EOF.
The last P2 PR makes all six clean hooks blocking in `script/check.sh` and the
`upstream-lint` CI job, which is now in `Required checks.needs`. It reuses
`lint_report.py --only`; no new runner or flag is needed. At the end of P2,
ci-custom and clang-tidy stayed report-only pending cleanup. P5e promotes both
to blocking after P4/P5 clear their findings.

| Tool | P1a baseline | After P2, repository-wide |
|---|---:|---:|
| ruff | 242 diagnostics | 0 |
| ruff-format | 72 files | 0 |
| pyupgrade | 4 files | 0 |
| yamllint | 7 warnings | 0 |
| end-of-file-fixer | 1 file | 0 |
| trailing-whitespace | 1 file | 0 |

P2b alone cleared 201 Ruff diagnostics and 60 formatter files (including
`tests_ha/`), plus all pyupgrade/YAML/whitespace findings above. Review also
removed 16 unused `noqa` directives: scoped `RUF100` findings **16 → 0**.
P1b's added Python tooling and tests are included in the final zero counts;
P3a's clang-format cleanup is tracked separately below.

### P3 — C++ format and custom lint · mechanical, with exceptions

1. Bump clang-format to the upstream version. The PR contains only the
   reformat.
   **P3a done:** pinned 23.1.3; 99 → 0 replacements across all 87 hook-selected C/C++ files (12 reformatted).
   The blocking CI and local gates now share the hook's full scope and exclusions.
2. Fix what `ci_custom.py` finds, one PR per component:
   - integer `#define` → `static constexpr`
   - `sprintf` → `snprintf`
   - replace `std::to_string`
   - add `#pragma once`
   - `ESPHOME_LOG_TAG`
   - `this->`
   - `final` on leaf classes

   A change in `gateway_core.h`, or in the text written to a file by
   sd_logger, is bench-pending (the second case is a format contract).

**Done:** clang-format and `ci_custom.py` are blocking in CI. Custom lint's
promotion waits for P4's remaining linbus findings to reach zero and is wired
in P5e alongside clang-tidy.

### P4 — linbus restructure · bench-pending

Put everything in namespace `esphome::linbus`. Rename files to snake_case
(`LinSerial.cpp` → `lin_serial.cpp` etc.), use the TAG form upstream requires,
and remove the Arduino-isms. LIN timing must not change.

The inclusive-language check flags linbus's public YAML `mode: master|slave`
and the corresponding C++ names. Rename them to the ISO 17987 terms
`commander`/`responder`. Keep `master`/`slave` accepted for one release cycle
with a deprecation warning, following [CONVENTIONS](CONVENTIONS.md)'s
"Don't break released YAML schemas silently" rule. Update the linbus user guide,
schema tests, and `tests/components/` YAMLs to use the new terms.

**P4 implemented; compile and bench evidence pending:** all C++ declarations
and definitions now use the C++17 namespace `esphome::linbus`; the seven mixed-case
files have snake_case names and their includes are updated. Custom lint findings
in linbus are **32 → 0** (namespace, tags, pragma, integer constants, bounded
formatting, log literals and inclusive language). Integer logs use matching
`PRIu32`/`PRId64` formats. The UART/FreeRTOS/`esp_timer_get_time()` timing
expressions, read/write order, buffers, synchronization and timeouts are unchanged.
The statistics clock is explicitly `esphome::millis()`; no Arduino dependency
remains in linbus. In the three low-level sources, every former IDF W/I/D call
is now `ESP_LOGV`: those calls were compiled out by `CONFIG_LOG_MAXIMUM_LEVEL=1`
before P4 and remain compiled out at the default/test ESPHome DEBUG level.
There are no dump/action exceptions. The six ERROR calls retain their level
and now route through ESPHome instead of IDF; P9 checks that remaining behavior
difference. `linbus.cpp` log levels are unchanged. VERBOSE explicitly enables
the low-level diagnostics for diagnosis and can affect LIN timing.

Canonical modes are `commander`/`responder`/`listener`; the default remains the
same bus-driving role (enum value 0). Old mode spellings warn and normalize to
the same validated configuration and generated code for one release cycle.
The renamed `commander_requests` sensor likewise retains `master_requests` as
a warning alias, rejecting simultaneous old/new keys. The guide, build YAMLs
and schema/codegen tests use the new names except explicit compatibility cases.
Existing bench mode spellings remain unchanged through P9 so the reference can
accept the same YAML. P9 preparation may add host harnesses and bench-only probe
wrappers; see `tests/hil/P9-RUNBOOK.md`.
The operator reported all four configs (ESP32, ESP32 dual, ESP32-C3 and ESP32-C6)
compiled with zero warnings before the logging-level correction. The available
ESP32 build supports a scoped clang-tidy run on the corrected repository sources:
89 findings, zero tool errors; cleanup remains P5. Compilation of the corrected
sources and the full clang-tidy matrix remain operator gates; the sandbox cannot
compile or reach the bench. The current `script/check.sh` runner (#36) skips
missing/stale local builds while analyzing available targets. P5e preserves that
behavior when findings become blocking. P4's completion gate below is unchanged.

**Done:** compiles on all three linbus targets. The LIN timing check is part
of P9.

### P5 — clang-tidy down to zero · one PR per component

Order by risk: ccp → isotp → uds → portal → linbus → sd_logger → can_gateway.
The P1b baseline supports this order (1/1/8/35/93/121/7 findings respectively);
can_gateway stays last because of its ISR and lock-free contracts.

- Naming and readability fixes are mechanical.
- Memory work is bench-pending wherever it touches the paths listed under
  "Behavior neutrality". That means no heap after `setup()`; `std::vector` →
  `std::array`/`StaticVector` wherever the size is fixed; and `std::function`
  only where a callback really has to be stored.
- Before editing, sort the 76 `std::vector` / 32 `std::function` uses into
  "setup-time only, fine" and "runtime, fix", and put that list in the PR
  description.

**P5 closing gates implemented; final seven-build CI evidence pending:** P5e is
the mechanical closing step, with no component changes. The operator reports
zero clang-tidy findings for ccp, isotp, uds, portal and linbus on main, and zero
for sd_logger (#40) and can_gateway (#41) on their cleanup branches. Those two
PRs must merge before P5e; the seven real builds are checked again afterwards.
Repo-wide ci-custom and hook-config are already at zero.

P5e makes ci-custom and hook-config blocking in both `script/check.sh` and the
existing `upstream-lint` job (now named "Source and hook lint"). The dedicated
`clang-tidy` job drops `--report-only`, keeps `--strict`, and joins
`Required checks.needs`. Locally clang-tidy findings fail `check.sh`, but missing
or stale targets still SKIP; partial counts and compile instructions stay visible.
The existing runners already distinguish findings, skips and tool errors, so
no runner change is needed. Regression tests cover one finding failing each
blocking path, skips alone passing locally, and strict CI rejecting unavailable
builds.

Only no-commit-to-branch stays advisory: the pinned hook returns 1 on `main`,
including legitimate post-merge CI pushes, and 0 on a feature branch. Making
that hook blocking would fail those main runs. It remains a commit-time guard
in pre-commit.

**Done:** ci-custom, hook-config and clang-tidy block locally and in Required
checks with zero findings across all seven real clang-tidy builds. CI requires
fresh builds; local missing/stale builds alone remain non-fatal. P5e merges only
after #40/#41 and the zero-finding CI-equivalent run, preserving P1's rule that
report-only jobs join Required checks only at zero findings.

### P6 — Test layout like upstream · bench-pending (schema limits)

Use `tests/components/<name>/`, with `common*.yaml` as
named packages and `test.<target>-<framework>.yaml` named the upstream way.
Add `validate.*.yaml` for configs that are only validated. Spell out each
component's platform limits in its schema (ESP32 + ESP-IDF only; the C5 is
rejected, V27), and document them. Update `ci.yml`, `check.sh`,
`docs/CONVENTIONS.md` and every path that refers to the old location.

**Done:** CI runs the same set of configs as before under the new paths, and
only historical records refer to the old layout; the old→new codegen equivalence was verified once with a temporary mapping before merge.

P6 uses shared platform bases plus a small composer, preserving the existing
boards, partition defaults and logger level instead of upstream's larger test
boards/partitions and VERY_VERBOSE logger. Every composed config has its own
node name and build directory. CI's compile matrix remains 17 configs; the
seven-target clang-tidy job additionally compiles the standalone sd_logger
fixture (18 distinct compiled configs total). Three fixtures remain config-only:
LIN dual, CAN ISR-hook API and sd_logger CAN tap. The pinned sparse reference has
no `tests/components/sdmmc/` directory; the available CAN/UART/web_server examples
and runner define the layout.

The move is mechanical; explicit unsupported-platform errors change the YAML
schema, so the complete phase is bench-pending under "Behavior neutrality".

### P7 — Docs in esphome.io format · mechanical

One page per component in the esphome.io structure: configuration variables,
actions, triggers, conditions, and observe-first examples. Generate a
`CODEOWNERS` file from the components' `CODEOWNERS` lists, with a CI check that
it is up to date.

**P7 implemented; CI evidence pending:** 17 MDX pages under
`docs/esphome.io/components/` cover all seven hubs and ten entity platforms.
Pages follow esphome.io's current MDX/front-matter structure, link inherited
ESPHome options, retain deprecated aliases, and begin with passive examples.
Existing user guides remain intact. Transmitting actions and controls have
separate headings and warnings; the CAN listen-only and LIN commander defaults
are stated explicitly. No component code or schemas change.

`script/check_docs.py` loads actual hub/platform schemas and action/condition
registries in a fresh process. It tracks locally declared keys through nested
schemas, wrapper closures, dispatchers, recursive mappings and inline mapping
validators. Inherited upstream keys may be documented but are covered by links
rather than copied exhaustively. Every local key must be a bold configuration
bullet on its own hub/platform page; each trigger/action/condition needs its
own heading, example and configuration list. Missing/unknown keys or pages fail.
Tests remove real nested, platform, alias and per-action descriptions to prove
failure, and exercise synthetic wrapped schemas and a condition.

`script/build_codeowners.py` generates root `CODEOWNERS` from literal hub and
platform lists, preserving the former `.github/CODEOWNERS` catch-all policy.
The shadowing `.github/CODEOWNERS` is removed so GitHub uses the generated file.
Missing hub owners are reported, never invented. Tests prove owner changes,
missing files and shadowing fail `--check`. Both new checks block `check.sh`
and CI's existing required lint job. The private-data guard now includes MDX
and non-ignored new files so documentation is scanned before staging.

The format reference was read from the local esphome.io checkout (`current`,
2026-11-23): `CONTRIBUTING.md` and `components/canbus/{index,esp32_can,mcp2515}.mdx`.
The supplied P7 format takes precedence over legacy explicit anchors in those
examples. Generation follows esphome's `script/build_codeowners.py` component
and platform ownership rules. P8 remains deferred; these local pages do not
schedule upstream submission or a component split.

**Done criteria:** every locally declared config key in every loaded hub,
platform and registered automation schema appears on its page, including nested
keys and deprecated aliases; both checks and their negative tests pass locally
and in CI. Inherited configuration is linked using esphome.io conventions.

### P8 — Upstream split · only when upstreaming is scheduled

Upstream rejects PRs over ~1000 lines outside `tests/`, and takes a hub plus one
platform first. Plan the split for can_gateway and isotp. sd_logger (~12k
lines) and portal may stay external. Decide that when P8 is scheduled.

### P9 — Hardware verification with ESP timing · after P7, on the bench

This is the one bench gate for everything above (decided 2026-11-22). It runs
the firmware from the end of P7 against the reference, which is `main` at
`cb0db60`: P0 merged, before any component code changed. Both builds come from
the same YAML on the same boards.

1. `selftest.py`, then `verify.py --seconds 45 --min-laps 75`: exit 0, zero
   errors, laps/s no worse than the reference (baseline 19.4).
2. ESP timing, reference vs. now, on each affected board:
   - main-loop period and the longest loop iteration (blocking warnings)
   - RX-wire EOF to forwarded-wire SOF via PicoScope (includes arbitration/queueing); true RX ISR to forward-call latency and unprinted slot tracker counters remain REVIEW until safe endpoint instrumentation exists
   - LIN frame timing: header break/sync and the response window, in
     commander, responder and listener modes
   - cyclic-send interval jitter (issue #2 floor)
   - heap: free and largest block after setup, and during load
3. sd_logger: the files written decode identically with `sdlog_decode`, and a
   rotation and a collection run are clean.
4. Each ledger row below is checked off with its evidence, or it gets a fix PR.

**Ledger of merged bench-pending PRs**

| PR | Phase | What could differ | P9 check | Result |
| C1 (PR pending) | C1; bench-pending | C5 bench opt-in uses HAL v2 exact-pointer completion for batches and no eager bus-off reclaim; C5 remains rejected by default. Ownership checks refuse anomalous releases and stats expose retained slots. Normal C6/classic ESP32 FIFO/reclaim behavior stays unchanged. | C2: on both C5 ports force bus-off with mounted + queued numbered frames, recover, witness no stale/duplicate replay; untracked/refusal counters zero and all tracker/pool occupancies drain to zero. Then verify.py on rig v2 (new baseline), plus C6/classic regression. | Pending silicon/bench; host evidence only |
|---|---|---|---|---|
| rig-v2 (R1) | R1, bench-pending | New C6/C5/classic-ESP32 cast, PD power, bounded MCP2515 echo, token path and LIN lap echo; new load/timing baseline. Retired SD/stress roles are not reassigned. | Compile after C1, selftest all three, exact bidirectional topology, C2 both Yellow ports, verify 45s/75 laps; establish first green rig-v2 baseline. Preserve deferred SD/listener/ISR evidence as open. | Pending bench; no measurements claimed. |
| ccp-isotp-receive (#53) | Review fixes ci#1/2/3/5/8/9; bench-pending | CCP receives configured responses/DAQ and therefore progresses through requested sequences; refused memory sends release state; failed cleanup reports failure. ISO-TP requires an explicit local extended address, filters received addresses and reports local overflow. Existing CCP TX/write gate and command types stay unchanged. | Check configured CCP reads/DAQ end to end, including a predeclared templated DTO ID and refusal of an undeclared ID before CRO; inject initial/continuation send refusal and failed stop/status replies; verify one failure and recovery. Exercise extended SF/FF/CF/FC for own/other addresses (no FC for another node), and overflow error/counter delivery. Compare unrelated traffic/timing against cb0db60. | Pending bench; no measurements claimed. |
| gateway-restore-taps (#52) | Review fixes cg#4, cg#8, cg#6; bench-pending | Switch boot restoration now applies inversion before controller startup; route-less statistics/snapshot consumers receive frames; deferred on_frame actions retain fixed-size payload copies. Forwarding gates/defaults are unchanged. | Reboot after both physical forwarding states with inversion on/off; confirm no forwarding boot window after a saved physical OFF. Exercise route-less statistics-only and last_frame-only monitors and a destination-only port without consumers. Check delayed on_frame payloads during repeated RX and compare forwarding timing/load against cb0db60 outside these fixes. | Pending bench; host regressions only. |
| linbus-selftest-stop (#51) | Safety fixes (review linbus #1/#11/#9), bench-pending | Self-test installs all nine cases atomically or refuses TX with INCOMPLETE; explicit stop restores exact pre-test schedule and responses. BASIC PASS latches and test traffic continues until stopped, preserving the existing bench behavior. UART2 rejected on targets without a third HP UART; direct UART enum codegen removes fallback. Two fixed table snapshots add 512 bytes per LIN instance. | Compare normal LIN traffic/cadence against cb0db60; confirm PASS latches and the dual-LIN listener receives at least 100 synthetic frames over the 40 s P4 window. Explicitly stop mid-run and after PASS: verify no test-only headers/responses (including 0x3C/0x3D), restored user payload/checksum/intervals, and re-arm. Exhaust each table: warning, false pass sensor, no partial test TX. Confirm C3/C6 reject UART2; measure setup heap. | Pending bench; no measurements claimed. |
| portal-origin (#50) | Safety fixes portal#1/#2/#9; bench-pending | Shared origin policy now gates portal requests and body chunks; failed or unconfirmed UI prerequisites abort dependent actions; non-text unknown/trust targets fail validation. No TX defaults widened. | With unchanged safe YAML, verify public GETs and authenticated/unauthenticated same-origin POSTs; foreign form/text POSTs return 403 with unchanged seq and zero action/TX. Confirm sequential prerequisites, abort on network loss/timeout, and compare httpd stack headroom with reference. | Pending bench. |
| portal-b2 (#59) | Review fixes po#3/5/6/7/8/10/11/12/13/22; bench-pending | Main-loop absence/AP snapshots replace live HTTP reads; generated path buffers accept long configured IDs with after; invalid IDs, duplicate keys, float limits, overflowing budgets/indices and oversized role/select strings are rejected. Large finite numbers retain magnitude, non-finite series become SNA, decoded NULs are refused, and mutex failure retains its reason. JSON keys, origin policy and TX defaults stay unchanged. | Against cb0db60, toggle switch_off and AP during polling: consistent state/why/seq/links and no HTTP entity reads. Exercise longest dotted paths with after, valid/oversized UTF-8 select options, NUL refusals without action/TX, and large/non-finite numeric sensors/series. Confirm safe YAML behavior, public GET/authenticated POST and origin refusals; compare heap and httpd stack headroom (buffers now scale with path length). | Pending bench |
| ccp-isotp-b2 (#56) | Review fixes ci#4/7/10/11/12/13; bench-pending | Busy CCP connect preserves callback ownership; oversized static/templated payloads and unsupported signed deadlines are refused before TX; negative replies log and warn until a positive response. ISO-TP drops obsolete/expired pending FC and ignores PCI-only CF without extending N_Cr. Valid wire formats and the #46 CCP write gate stay unchanged. | Against cb0db60, check valid CCP/ISO-TP payload boundaries and unchanged bytes/timing; concurrent connect callbacks, negative-response warning/recovery and failed DAQ cleanup warning. Verify zero TX for 257-byte CCP and 65,537-byte ISO-TP actions, including lambdas; reject timeouts above 2147483647 ms. Refuse FC, then complete/timeout/replace reception: no stale CTS; overflow retries expire once. Send empty CF in normal/extended addressing: no new FC, original N_Cr expires, valid same-SN CF still works. | Pending bench |
| uds-tx-gates (PR pending) | Safety fixes uds#1/#3/#2/#4, bench-pending | Unsafe polls, unresolved-ECU actions and oversized requests are refused; permanent refusals no longer starve polling. Error automations receive static reasons, with group context in logs. | Confirm zero TX for a flashed catalog without SAFE_READ, unresolved ECU and oversized raw/group requests; verify safe polling and explicitly enabled execute/raw still work, busy retries recover, other groups progress, and delayed on_error retains its reason. Compare safe traffic with cb0db60. | Pending bench; no measurements claimed. |
| sdlog-core-b2 (#61) | Review fixes sdc#1–7, #10–14; bench-pending | Reader cancellation/release now gates unmount; confirmations are mount-bound and cleared on unmount; shutdown wakes the writer and polls a completion acknowledgement; freeze callbacks run on the main loop and format/emergency requests exit the wait. Task creation failures gate logging/protection visibly. Only nonempty queues with no successful pop for ten minutes expire; steady consumer progress preserves continuously nonempty streams. Expired entries retain existing card-loss markers. Text-loss baselines survive rotation; HTTP failure facts are synchronized and card outages set a warning. No format, TX default, ISR or task-structure changes. | Against cb0db60: collect across a >2.5 s transfer and card recovery (no released-card reads); swap cards with overlapping sequences/pending confirms (no uncollected .UPL); OTA/reboot and format/emergency-close while frozen under ring load (#close and responsive main loop within ESPHome deadline); inject writer/VCC task allocation failure; hold recovery/freeze beyond 36/72 min and verify stalled-queue loss markers with no wrong timestamp epoch; stream continuously nonempty queues for over ten minutes and confirm zero expiry/card losses; overflow text immediately before rotation; poll status through failures/recovery and check component warnings. Compare normal decoded bytes, drop counts, writer/tap throughput, stack and bus timing outside these fixes. | Pending bench |
| sdlog-rest-b2 (#60) | Review fixes sdr#1/#2/#3/#4/#7/#8/#9; bench-pending | SPI trace clear uses a display baseline; summaries inspect at most 512 slots; seqlock reads reject torn entries (2048 B extra static trace RAM). Combined sources/taps capped at 255, nonfinite sizes and newline labels rejected, freeze switch restricted to boot-off modes. Final recovery attempt receives its full busy budget. On-card records and HTTP schemas unchanged; diagnostic trace sequence values no longer restart on clear. | Compare against cb0db60: clear /sdlog/spitrace during writes/failures and confirm no watchdog, coherent rows or detectable missing sequences, correct command counts and recovery classification. Stage recovery with max_attempts 3/4 and verify final busy budgets 4/8 s at default settings. Reboot the freeze switch and confirm writer unfrozen; compare decoded files, collection/status responses, setup heap and normal bus timing/load outside these fixes. | Pending bench |
| gateway-b2 (#58) | Review fixes cg#3/5/7/9/11/12/14/15/16/25; bench-pending | Injection is restricted to the owning main-loop task; non-power-of-two observation/tap FIFOs keep physical indices across uint32 rollover; RTR frames never decode; hooks disable hardware offload; filters receive steady samples (subject to explicit throttle); bus-off publishes on startup; startup failures retain a reason. Enum codegen escapes controls and set_patch rejects duplicate/oversized lists. Snapshot runtime is unchanged; its host test now serializes plain payload access and no longer claims portable overlapping-copy coverage. | Against cb0db60 confirm 19.4 laps/s, zero errors and unchanged forwarding timing/load; compare depth 32/1024 hot paths and depth 48 rings under load (uint32 rollover is host-tested), raw RTR observation with no decode output, hook delivery of route-rejected IDs, timeout/window/sample filters on steady signals with and without explicit throttle, unchanged change-only rate without filters, healthy/bus-off/recovered boot states, startup-failure diagnostics and off-task inject rejection with zero TX. Check snapshot consistency under ISR preemption and loop stalls; host serialization does not prove that property. | Pending bench |
| linbus-b2 (#57) | Review fixes lin#2/3/4/5/7/8/10/19/20/21/22; bench-pending | UART ownership/pin/length clashes now refuse configuration or setup; hints/tables precede task startup; every matching on_frame handler receives the same coalesced update. Response length follows updates with a per-header snapshot; failed response writes report send faults without answer/echo expectations. CS inversion is honored; listener fault rate and observed bus load are corrected, contended counters retained, and failed task startup unwinds resources. Fixed atomic deltas/derived lengths and a 64-byte self-test length snapshot add RAM. | P4 LIN: compare wire bytes, response latency and schedule cadence against cb0db60 using the same safe YAML, including PASS-latched self-test traffic for the full 40 s window, explicit stop/restore/re-arm, classic/diagnostic checksums and busy-bus boot. Exercise two handlers per ID, response resize/clear and explicit-hint refusal, installed-driver/mutex/task/TX failures and inverted CS. Reconcile listener/responder/commander load and valid/corrupt frame fault rates; stress table-lock contention and measure setup heap. No intended wire-format, timer, priority or schedule-policy changes. | Pending bench |
| uds-b2 (#55) | Review fixes uds#5/#6/#8/#9/#11; bench-pending | P2 waits for ISO-TP sent notification; group names/aliases resolve within the selected ECU; signed/unsigned 64-bit decode follows the catalog spec; config validates scheduler/binding limits; failures set a warning and the next accepted response clears it. TX gates/defaults, retry backoff, catalog layout and ISR/RX hot path stay unchanged. | Compare safe polling/one-shot/raw traffic with cb0db60 under CAN backpressure and paced multi-frame requests: no P2 expiry during TX, full P2 afterward, unchanged retry count/backoff and receive/P2* handling. Use fictional duplicated ECU names and shared 64-bit boundary vectors to confirm correct requests/values. Disconnect/reconnect the ECU and check warning transitions without additional per-loop logs. Confirm existing safe configs still validate and limit errors name their bound. | Pending bench |
| ccp-gate-cal-page (PR pending) | Safety fix (Jan, 2026-11-23) | `SELECT_CAL_PAGE` and `SET_S_STATUS` refused when `allow_write: false` (narrower TX). | On the bench BMS config, confirm DAQ read with `allow_write: true` still works end to end; with `false`, confirm raw `SET_S_STATUS` (including STORE/RESUME) and `select_cal_page` are refused; with `true`, confirm `select_cal_page` is accepted. | |
| P3b-sd_logger | P3 step 2 | Five `new (std::nothrow)` allocations → RAMAllocator PREFER_INTERNAL (record ring, text ring, writer block, clock-tail scanner, collection serve block); same sizes and lifetimes, same region on the C6 (no PSRAM). On exhaustion the existing nullptr path now runs instead of an abort. | Compare heap free and largest block after setup and under load vs reference; decoded files identical; one rotation + collection run clean. Allocation failure is outside the design envelope (F-069): no allocation-failure checks or fault injection. | |
| P4 | P4 | Commander timing after namespace/file/role renames and constant conversion; intended wire behavior unchanged, with no new low-level RX/TX/event-task log calls at DEBUG. | Compare break length (half-baud 0x00), sync/PID order, 20 ms TX completion timeout, schedule cadence/jitter, idle gate and inter-byte windows against reference at DEBUG; repeat during main-loop stalls. | |
| P4 | P4 | Responder RX-to-TX path after namespace/file/role renames; intended response timing and payloads unchanged, with no new low-level RX/TX/event-task log calls at DEBUG. | Compare first-response-byte latency, response window, payload/checksum, length-hint and timeout finalization, echo/collision and framing recovery against reference at DEBUG. | |
| P4 | P4 | Listener RX path after namespace/file/role renames and constant conversion; intended passive behavior unchanged, with no new low-level RX/TX/event-task log calls at DEBUG. | Confirm zero TX; compare decoded IDs/data/checksums, inter-byte finalization, hardware-break/error resynchronization and reboot-on-busy-bus recovery against reference at DEBUG. | |
| P4 | P4 | The six existing low-level ERROR calls now route through ESPHome instead of IDF. All 28 former W/I/D calls are VERBOSE, compiled out at DEBUG; no dump/action exceptions. VERBOSE diagnosis deliberately adds logging cost. | At DEBUG, confirm no new low-level diagnostics during RX/TX/event-task traffic and no timing/counter regression; exercise existing initialization-error paths and compare reporting through ESPHome. Record any timing impact separately when explicitly enabling VERBOSE diagnosis. | |
| P4 | P4 | YAML modes normalize old spellings with warnings; commander_requests keeps the released sensor spelling as an alias. | Build reference/new firmware from unchanged bench YAML; confirm mode/TX conditions, counters, sensor totals and self-test outcome match. Schema/codegen equivalence is also covered by pytest. | |
| P6 | P6 | Explicit ESP32/ESP-IDF schema guards reject unsupported platform/framework combinations earlier. Existing supported configs and generated runtime code must remain equivalent; can_gateway retains V27 C5 rejection and sd_logger retains C6-only support. | Build unchanged supported bench YAML on reference/new firmware and run selftest/verify; schema rejection tests and old-to-new codegen comparison cover config behavior outside the bench. | |
| P9 harness | P9 | Bench-only retained setup heap snapshot and existing CPU/task/loop probes add RAM and sampling cost; separate runtime_stats images add per-dispatch timer reads. No component or TX-default changes. | Same frozen YAML at cb0db60/HEAD; gate images omit runtime_stats; compare separate profiles and setup/load heap. Hashed 3203D raw blocks via pico-bench x86 helper and stdlib LIN/CAN/forward analysis supply wire evidence (P9-RUNBOOK.md); compare with max(2 sample intervals, 5%) provisional tolerance and independent protocol/error hard limits. Current esp_timing excludes the IRAM RX/forward callbacks on both refs, so true ISR-entry→forward-call latency and unprinted tracker diagnostics remain REVIEW pending safe instrumentation; wire latency includes arbitration/queueing. Traced images never supply the laps/s gate. | Pending bench; no measurements claimed. |

**Done:** every row is checked off, with no regression against the reference
outside what the rows allow.

## Recurring

- **esphome pin:** one PR per esphome release. Bump `requirements_test.txt`,
  run the full matrix, then re-read the upstream sources above and update the
  tool pins in P1 to match.

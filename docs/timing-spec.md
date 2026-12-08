# `script/hil/timing.py` — specification v1 (M2, #119)

## 1. Status, scope, owner, sources

- **Status:** v1, implemented by PR for #119. Folds in orchestrator decisions N44 (1–7); §8 lists what stays open.
- **Scope:** one ESPCars command that runs esp_timing's measurement ladder on one rig board, by MAC, under the lock, with all
  results outside the repo. Not in scope: developing esp_timing, a deep (step 4) trace, replacing `verify.py`.
- **Owner:** the spec owner role ([PLAN-robustness.md §Roles](PLAN-robustness.md#roles-espcars-session)).
  **Form:** `**TIM-<n>**`, one *shall* sentence, *Acceptance*, *Source*.
- **Cites:** `ET:` = esp_timing at HEAD `f6e38ef940019651859b10f09a3ea3dfdfb202b2`, read with `git show` (its working
  tree had uncommitted memory-gauge edits). Pin `045522a6613dc08cc172de38e699bd1bf2f00fab` ("select-board-by-mac
  4.1/5.1") is an ancestor of it. Unprefixed paths are ESPCars `origin/main` `6fc20490`.

## 2. Synopsis

```
script/hil/timing.py BOARD YAML --component C [C ...] --ladder
                     [--seconds S] [--out DIR] [--dry-run]

  BOARD        cyan | yellow | purple | a full MAC of one of them (resolved through ports.py)
  YAML         an ESPHome YAML, used as is (never edited, no substitutions added)
  --component  one or more ESPHome component names (esp_timing's --component, extend semantics)
  --ladder     run steps 1–3 of §3 (required in v1)
  --seconds    session length for every step, default 5 (one value, so pairs match)
  --out        new run dir outside the repo; default ~/.local/state/kipp-bench/timing/<run-id>/
  --dry-run    resolve, check and print the three esp_timing argvs; no lock, no board, no write
env: ESP_TIMING_DIR (required), BENCH_LOCK_TOKEN (optional: the caller's held session)
```

## 3. What `--ladder` maps to in esp_timing

esp_timing has **no `--ladder` option**. `profile` has no such flag (ET:esp_timing/cli/commands.py:213-251).
In esp_timing, "ladder" is a documented sequence of separate `profile` runs, and each run builds, flashes and
captures its own image:

- the measurement steps: ET:openspec/changes/measure-driver-efficiently/data/measurement-v1.json:48-103
  (id 1 "untraced baseline", 2 "aggregate observer cost", 3 "narrow trace", 4 "deep short window");
- the commands: ET:docs/howto-component-profile.md:7-19;
- the wrapper this package builds: ET:docs/gap-2026-12-06-espcars-use.md:245 ("runs untraced → aggregate → lean").

`--ladder` in ESPCars therefore means three `profile` runs, in order, with the same YAML, `--seconds` and board:

| Step | Dir | esp_timing argv after `profile YAML` (always plus `--board MAC [--port P] --esphome 'sh <ESP_TIMING_DIR>/scripts/esphome.sh' --seconds S --out <dir>`) |
|---|---|---|
| 1 untraced | `1-untraced/` | `--untraced` (no `--component`: ET:commands.py:604-608) |
| 2 aggregate | `2-aggregate/` | `--component C… --aggregate --lean --baseline <out>/1-untraced` (observer cost, ET:commands.py:806-807) |
| 3 lean | `3-lean/` | `--component C… --lean` |

Step 4 (deep) needs a function list that step 3 points to. It stays a manual `profile` call (§8 Q4).

esp_timing facts the wrapper relies on:

- `profile` prints one JSON result on stdout, progress on stderr (ET:commands.py:18-20). Exit codes 0/1/2/3
  (ET:commands.py:57; ET:openspec/changes/specify-toolchain/data/cli-v1.json:210-216): 2 is every UserError
  (ET:commands.py:1063-1065), including a failed esphome step (ET:commands.py:828) and a lock refusal from `esphome.sh`
  (ET:scripts/esphome.sh:8; ET:esp_timing/core/bench_lock.py:347-356); 3 = capture incomplete, outputs written and marked.
- An existing `--out` is refused (ET:commands.py:777; ET:esp_timing/analyse/driver_measure.py:147). The default out is
  `<yaml dir>/profiles/…` (ET:commands.py:750), inside the repo, so the wrapper always passes `--out`.
- The overlay is written **beside the YAML**: `<stem>.profile.yaml` (ET:esp_timing/decode/component_profile.py:233-235)
  or `<stem>.untraced.yaml` (ET:driver_measure.py:129); the build dir is `<yaml dir>/.esphome/build/<name>` (ET:commands.py:733).
- `--board`: checked before the compile (ET:driver_measure.py:32-37) and before the flash (ET:driver_measure.py:50).
  Native USB = the port whose USB serial is the MAC; a UART bridge with `--port` has its chip MAC read only after the lock
  check (ET:esp_timing/decode/capture_dir.py:859-882). With a token set, its entry must hold the board; an `esp_timing/`
  entry of another token refuses every board (ET:esp_timing/core/bench_lock.py:285-316). Never takes, releases or breaks
  an entry (ET:openspec/specs/toolchain-cli/spec.md:133-170). `capture.json` / `untraced-capture.json` record `board`
  (ET:commands.py:460; ET:driver_measure.py:175).
- Lock-dir test override: `KIPP_BENCH_LOCK_DIR` (ET:bench_lock.py:40,60-64) vs ESPCars' `ESPCARS_TEST_BENCH_LOCK_DIR`
  (script/hil/bench_lock.py:25,69-71). esp_timing builds with ESPHome 2026.11.1 (ET:pyproject.toml:6,13); ESPCars pins
  2026.11.0 (requirements_test.txt:1).

## 4. Requirements

### 4.1 esp_timing location and pin (N44-1, N44-2)

**TIM-1** timing.py shall find esp_timing only through `ESP_TIMING_DIR`. It shall refuse with exit 2 when that variable
is unset, is not the top level of a git work tree, or lacks `.venv/bin/python` or `scripts/esp_timing.py`.
The repo shall contain no default esp_timing path.
*Acceptance:* each of the four cases exits 2 before any lock or USB access. A grep of `script/hil/timing.py` finds no
`esp_timing` path literal outside the env name. *Source:* N44-1; CLAUDE.md "no absolute path into a sibling private repo";
script/check_no_private_data.py:75.

**TIM-2** timing.py shall define a constant `ESP_TIMING_MIN_COMMIT = "045522a6613dc08cc172de38e699bd1bf2f00fab"`. It shall
refuse with exit 2 unless `git -C $ESP_TIMING_DIR merge-base --is-ancestor <min> HEAD` succeeds.
*Acceptance:* a fake repo whose HEAD lacks the pin exits 2. A fake repo whose HEAD descends from it passes.
*Source:* N44-2; ET commit 045522a6 is where `--board` landed.

**TIM-3** timing.py shall refuse with exit 2 when the esp_timing tree is dirty, meaning
`git --no-optional-locks -C $ESP_TIMING_DIR status --porcelain` prints any line (tracked change or untracked, non-ignored file).
*Acceptance:* one modified file exits 2. One untracked file exits 2. An ignored file passes.
*Source:* N44-2, "reproducible from a commit".

**TIM-4** timing.py shall not write inside `ESP_TIMING_DIR`. That rules out checkout, fetch, pull and any write.
Its only git calls there shall be `rev-parse`, `merge-base --is-ancestor` and `--no-optional-locks status`.
*Acceptance:* a host test snapshots the fake esp_timing tree, including `.git/index` mtime, before the run and after it,
and the two are identical. The fake script's own writes go to `--out` only. *Source:* N44-2.

### 4.2 Board (N44-4)

**TIM-5** timing.py shall accept as BOARD only a name or MAC that resolves through `ports.resolve_board` to `cyan`,
`yellow` or `purple`. It shall pass that board's MAC to every esp_timing step as `--board` and never `--usb-serial`.
Foreign boards, esp_timing boards, unknown boards, absent boards and ambiguous boards shall be refused before any lock
action, with ports.py's message and exit 1.
*Acceptance:* `white`, `timing-c5`, `14:C1:9F:8B:24:DC`, `F0:F5:BD:0E:DD:50` and an absent `yellow` each exit 1 with
the resolve_board text. `cyan` yields `--board A0:F2:62:45:E0:C0`.
*Source:* script/hil/ports.py:35-53,65-101,202-204; ET:driver_measure.py:40-45 (`--board` with `--usb-serial` is exit 2).

**TIM-6** For Purple, timing.py shall resolve the board passively with `resolve_board`, which needs a unique CP2102,
serial `0001` and the rear hub. It shall pass that port as `--port`. It shall not call `mutation_board` or
`ports.py --confirm-purple`, because esp_timing reads the chip MAC itself after its lock check.
For Cyan and Yellow, it shall pass no `--port`.
*Acceptance:* the fake esp_timing receives `--board 94:B9:7E:E4:80:C0 --port <cp2102>` for purple and no `--port` for cyan.
No esptool call comes from timing.py itself.
*Source:* script/hil/ports.py:86-98,104-136; ET:capture_dir.py:878-882; HIL.md:24-29.

**TIM-7** timing.py shall resolve the board again before each step, because native-USB port paths renumber on reset.
*Acceptance:* `resolve_board` is called once per step (3 per ladder). *Source:* HIL.md:21-22; ports.py:4-6.

### 4.3 Lock (N44-3)

**TIM-8** When `BENCH_LOCK_TOKEN` is set, timing.py shall run under that session. It shall require that the token's
entry holds the board, through `bench_lock.require_held(board)`. Otherwise (a foreign holder, a missing entry or a
stale token, or an entry whose owner does not start with `espcars/`) it shall exit 3 and acquire nothing.
*Acceptance:* a token holding Yellow only exits 3 for `cyan`; an `esp_timing/x` token exits 3; the lock stays byte-identical.
*Source:* script/hil/bench_lock.py:37-48,248-262; HIL.md:52-58; ports.py:194-198 (no `x_espcars` in a foreign entry).

**TIM-9** When `BENCH_LOCK_TOKEN` is unset, timing.py shall run itself again under
`bench_lock.run([board], argv, owner="espcars/timing", purpose="timing.py ladder <components> <yaml stem> on <name>")`.
The run takes that one board for the whole ladder, exports the token, forwards signals and releases in `finally`.
A held board shall exit 3 through `cli_guard`.
*Acceptance:* Cyan held by `esp_timing/x` → exit 3, entry unchanged; after a normal run and after SIGINT (exit 130)
`held` has no `espcars/timing` entry.
*Source:* script/hil/bench_lock.py:209-238,349-391.

**TIM-10** timing.py shall never break, steal, edit or remove another entry. Its only lock writes shall be `take` and
`release` (TIM-9 only) and `record_flash` on the board it holds.
*Acceptance:* a diff of a temp lock with a second, foreign entry shows that entry byte-identical. *Source:* N44-3.

**TIM-11** Before each step, timing.py shall call `bench_lock.record_flash(board)`, which writes image `unknown`.
After a step that exits 0 or 3, it shall call
`record_flash(board, image="esp_timing:<step>:<yaml repo-relative or name> @<esp_timing sha12>", sha256=factory_sha256(overlay, started), commit=<espcars sha12>[+dirty])`.
Then `left` on release (TIM-9), or the caller's `x_espcars.flashed[MAC]` (TIM-8), names the timing image.
*Acceptance:* after an own-lock run `left[MAC].image`, and under a caller token the caller's `flashed[MAC].image`,
starts with `esp_timing:3-lean:`; after a step that exits 2 it is `unknown`.
*Source:* script/hil/bench_lock.py:265-296; the pattern is script/hil/hil_flash.py:40-49,57-77; verify.py:197-207
refuses a non-ring image.

**TIM-12** Each esp_timing child shall get the same lock file as ESPCars. With `ESPCARS_TEST_BENCH_LOCK_DIR` set, the child
env shall set `KIPP_BENCH_LOCK_DIR` to the same path. With `KIPP_BENCH_LOCK_DIR` set to any other path, timing.py
shall exit 3 before acting.
*Acceptance:* the fake records `KIPP_BENCH_LOCK_DIR` equal to the temp dir; a mismatched value exits 3.
*Source:* script/hil/bench_lock.py:25,69-71; ET:bench_lock.py:40,60-64.

### 4.4 Ladder execution

**TIM-13** `--ladder` shall run steps 1, 2 and 3 of §3, in that order, with the argv shown there. Each child shall be
`$ESP_TIMING_DIR/.venv/bin/python $ESP_TIMING_DIR/scripts/esp_timing.py profile …`, run with cwd `ESP_TIMING_DIR`, its
stdout captured and its stderr streamed and teed to a log.
*Acceptance:* the fake esp_timing logs three argvs that equal the §3 table exactly, including `--baseline <out>/1-untraced` in step 2.
*Source:* ET:docs/howto-component-profile.md:16-19; ET:scripts/esphome.sh:3.

**TIM-14** The ladder shall stop after a step that exits 1 or 2. It shall continue after exit 3, because outputs are
written and marked. Each step not run shall be recorded as `skipped` with the step that stopped the ladder.
*Acceptance:* the fake exits 2 at step 2 → step 3 is `skipped`, and the overall exit is 2. The fake exits 3 at step 1 →
steps 2 and 3 run. *Source:* ET:cli-v1.json:210-216.

**TIM-15** timing.py shall pass the given YAML path to esp_timing unchanged. It shall add no `-s` substitution, no
packages and no option that changes the device config. It shall record the YAML's sha256 before step 1 and after each
step, and exit 1 if the YAML changed.
*Acceptance:* a fake that edits the YAML causes exit 1. A clean run records equal hashes. timing.py has no CLI option
that reaches the YAML. *Source:* N44-6; CLAUDE.md TX rule; ET:openspec/specs/component-profile/spec.md:13-15.

**TIM-16** The overlay that esp_timing writes beside the YAML shall not stay in the repo tree: before a step timing.py
shall exit 2 if `<stem>.profile.yaml` or `<stem>.untraced.yaml` already exists (a concurrent run or a crash); after the
step, passed or failed, it shall move the overlay to `<out>/meta/<step>.overlay.yaml`. The M2 PR adds both patterns to `.gitignore`.
*Acceptance:* after a fake run, `git status --porcelain` in a temp repo copy shows no new file. A pre-existing overlay exits 2.
*Source:* ET:component_profile.py:233-235; ET:driver_measure.py:129; .gitignore:3-4 (`.esphome/` is already ignored).

### 4.5 Output and provenance (N44-2, N44-5)

**TIM-17** The run dir shall be `--out` or `~/.local/state/kipp-bench/timing/<UTC yyyymmddThhmmssZ>-<name>-<yaml stem>-<components joined +>/`.
timing.py shall exit 2 when the resolved run dir lies inside the ESPCars repo root (`Path(__file__).resolve().parents[2]`)
or inside `ESP_TIMING_DIR`, or exists and is not empty.
*Acceptance:* `--out ./x`, a symlink outside that points into the repo, and `--out $ESP_TIMING_DIR/x` each exit 2.
`--out $TMP/new` passes. *Source:* N44-5; docs/CONVENTIONS.md:328-331 ("real measured telemetry").

**TIM-18** timing.py shall write `<out>/timing-run.json` (schema `espcars-timing-run/1`, §5) at start and rewrite it
after every step, so a crash leaves a valid partial index. It shall hold the full esp_timing HEAD SHA, the pin, the
esp_timing dirty flag (always false, TIM-3), the full ESPCars HEAD SHA and dirty flag (taken before step 1), the board,
YAML, steps and overall exit, and never the lock token.
*Acceptance:* the JSON validates against §5 after a full run and after a run killed at step 2, and it contains no
16-hex token value. *Source:* N44-2.

**TIM-19** `--dry-run` shall run TIM-1–7 and TIM-17, then print the three argvs and the run dir. It shall take no lock,
call no `record_flash`, start no esp_timing child and create no dir.
*Acceptance:* the lock file and the filesystem are unchanged, and the fake was never invoked. *Source:* task (host-testable preview).

### 4.6 Exit codes (N44-7)

**TIM-20** The exit code shall follow the table in §6. If several steps run, the overall code is the most fundamental
one by the order 1 > 2 > 4 > 0. A refusal before any step is the only code. esp_timing's 3 becomes 4, because 3 is
ESPCars' lock refusal (script/hil/bench_lock.py:33-48).
*Acceptance:* the fake exit sequences (0,0,0)→0, (3,0,0)→4, (0,2,–)→2 and (3,1,–)→1 each give that code.
*Source:* N44-7; ET:cli-v1.json:225-233.

## 5. Output layout and metadata

```
<out>/                                   outside the repo (TIM-17)
  timing-run.json                        index, rewritten after each step (TIM-18)
  1-untraced/   2-aggregate/   3-lean/   esp_timing capture dirs, untouched by timing.py
  meta/<step>.result.json                esp_timing's stdout JSON result
  meta/<step>.stderr.log                 esp_timing progress, esphome output
  meta/<step>.overlay.yaml               the overlay moved out of the repo (TIM-16)
```

`timing-run.json`:

```json
{"schema": "espcars-timing-run/1", "started_utc": "…", "finished_utc": "…|null",
 "argv": ["…"], "board": {"name": "cyan", "mac": "A0:F2:62:45:E0:C0", "transport": "native_usb|uart_bridge"},
 "yaml": {"path": "tests/hil/ring-cyan.yaml", "sha256_before": "…", "sha256_after": "…"},
 "components": ["can_gateway"], "seconds": 5,
 "espcars": {"commit": "<40 hex>", "dirty": false},
 "esp_timing": {"commit": "<40 hex>", "min_commit": "045522a6…", "dirty": false,
                "esphome": "sh <resolved ESP_TIMING_DIR>/scripts/esphome.sh"},
 "lock": {"mode": "caller|own", "owner": "espcars/timing", "purpose": "…"},
 "steps": [{"id": "1-untraced", "argv": ["…"], "started_utc": "…", "port": "/dev/cu.…",
            "status": "done|failed|skipped", "esp_timing_exit": 0, "exit_reason": null,
            "image": "esp_timing:1-untraced:…", "factory_sha256": "…|null"}],
 "exit_code": 0, "exit_reason": null}
```

`yaml.path` is relative to the repo when the YAML lives in it, else the absolute path. Absolute paths are fine here,
because this file never enters a repo.

## 6. Refusals and exit codes

| Code | When | Before any board step |
|---|---|---|
| 0 | all three steps exited 0 | — |
| 1 | board identity refused, as ports.py does (TIM-5/6/7); YAML changed (TIM-15); an esp_timing step exited 1; an internal error | identity: yes |
| 2 | argparse error; `ESP_TIMING_DIR` missing, not git, no venv/script (TIM-1); pin not an ancestor (TIM-2); esp_timing dirty (TIM-3); out dir in the repo, in esp_timing, or not empty (TIM-17); overlay already present (TIM-16); an esp_timing step exited 2, passed through (its own board, lock and host-quiet refusals included) | yes, except the pass-through |
| 3 | lock refusal: board held by another entry on acquire (TIM-9); a set token whose entry does not hold the board, is stale, or is not `espcars/`-owned (TIM-8); lock file unreadable or invalid; lock dir mismatch (TIM-12) | yes |
| 4 | an esp_timing step exited 3: capture incomplete or untrusted, outputs written and marked | — |
| 130 / 128+n | interrupted, from `bench_lock.run` (TIM-9) or forwarded by timing.py under a caller token | — |

## 7. Test plan

### 7.1 Host-only pytest: `tests/hil/test_timing.py`, run by `script/check.sh`

Fixtures: a temp lock dir through `ESPCARS_TEST_BENCH_LOCK_DIR` (seeded as tests/hil/test_bench_lock.py does); a fake
`ESP_TIMING_DIR` = a `git init` repo with two commits (pin constant monkeypatched to the first), `.venv/bin/python` symlinked
to `sys.executable`, and a `scripts/esp_timing.py` that appends argv, cwd and env (`BENCH_LOCK_TOKEN` set?,
`KIPP_BENCH_LOCK_DIR`) to `calls.jsonl` in tmp, writes the overlay beside the YAML, creates `--out` with a stub
`capture.json` holding `board`, prints a result JSON and exits with a scripted code; `ports.enumerate_boards`
monkeypatched to fixed lists (rig, foreign, ambiguous Purple, absent Yellow); esptool spawns fail the test.

One test group per requirement: TIM-1 four cases; TIM-2 ancestor/non-ancestor; TIM-3 modified/untracked/ignored; TIM-4
tree and `.git/index` snapshot; TIM-5 five refusals and the MAC; TIM-6 Purple `--port`, no esptool; TIM-7 call count;
TIM-8–10 token holds board / holds another / stale / `esp_timing/` owner / free board taken and released / foreign holder
/ SIGINT, foreign entry byte-identical; TIM-11 images after exit 0, 3, 2; TIM-12 env and mismatch; TIM-13 argv table;
TIM-14 and TIM-20 exit sequences; TIM-15 YAML-editing fake; TIM-16 overlay moved / pre-existing refused; TIM-17 out-dir
refusals incl. symlink; TIM-18 schema, partial index after kill, no token; TIM-19 dry run touches nothing.

The tests need no USB and no network. Add each `TIM-n` to a traceability table in the spec PR, as S4 did.

### 7.2 Bench acceptance, M2 done-when (bench lead runs; Measurement owner reads)

The bench lead runs the acceptance inside one outer session, as CLAUDE.md requires. Cyan's 12 V rail gate passes before
any CAN reading.

1. **Cyan, under the caller's token:**

   ```sh
   .venv/bin/python script/hil/bench_lock.py run --purpose "M2 acceptance" cyan yellow purple -- sh -c '
     .venv/bin/python script/hil/selftest.py &&
     .venv/bin/python script/hil/timing.py cyan tests/hil/ring-cyan.yaml --component can_gateway --ladder --seconds 5 \
         --out ~/.local/state/kipp-bench/timing/m2-accept-cyan;
     echo timing=$?;
     script/hil/flash.sh && .venv/bin/python script/hil/verify.py --seconds 45 --min-laps 75'
   ```

   Pass: `timing` is 0 (or 4 with the reason named); `1-untraced/` holds `untraced-capture.json` with board
   `A0:F2:62:45:E0:C0`, `loop-metrics.json`, `profile.md`; `2-aggregate/` holds `observer-cost.md`; `3-lean/` holds
   `report/profile.md`; `timing-run.json` holds both full SHAs; no overlay in `tests/hil/`, `git status` clean; after
   `flash.sh`, `verify.py` exits 0 (the handback).

2. **Cyan, own lock:** with no token set, run `timing.py cyan … --ladder` alone. Pass when `held` is empty afterwards,
   `left[A0:F2:62:45:E0:C0].image` starts with `esp_timing:3-lean:`, and the 12 V rail gate still holds.
   The next `flash.sh` restores the ring under a new session.
3. **Purple, UART path:** the same as 1 with `purple tests/hil/ring-purple.yaml --component can_gateway`. Pass: esp_timing's stderr shows its
   chip-MAC read on the CP2102 port; every capture records board `94:B9:7E:E4:80:C0`; no other port was opened or reset.

Record the three run dirs' `timing-run.json` (outside the repo) in #119. Commit no measured numbers.

## 8. Open questions (each with a recommended answer)

**All decided as recommended** (orchestrator decision N45, #196). Added during implementation:
- The `--esphome` value carries the **resolved** esp_timing path, joined with `shlex.join`. esp_timing
  shlex-splits it and runs it without a shell (ET:commands.py:749 at the pin), so a `$VAR` would never expand.
- A YAML path is passed absolute (not resolved) because the child runs in `ESP_TIMING_DIR`.
- ESPCars runs esp_timing from its own read-only clone pinned to a SHA that esp_timing names (decision N46);
  `ESP_TIMING_DIR` points there.

- **Q1 Identity-refusal code.** ports.py exits 1 (ports.py:202-204), which also means "internal error". *Recommend:* keep 1
  (N44-4 "exactly as ports.py does"); the message tells them apart.
- **Q2 esp_timing's 3 vs ESPCars' lock 3.** *Recommend:* remap esp_timing's 3 to 4 (TIM-20); moving the lock code would
  break the bench-wide "refusals exit 3" rule (HIL.md:53).
- **Q3 Token set, board not in its entry.** N44-3 says "otherwise acquire". *Recommend:* refuse, exit 3 (TIM-8):
  `bench_lock.run` refuses nesting (bench_lock.py:350-351), HIL.md:57-58 says scripts in a session do not take, and esp_timing refuses it too.
- **Q4 Step 4 (deep) in `--ladder`?** *Recommend:* no; it needs `--functions` chosen from step 3. Add `--step N` only if M3 needs it.
- **Q5 ESPHome version.** Timing images build on esp_timing's 2026.11.1, the ring on 2026.11.0. *Recommend:* accept;
  record both in `timing-run.json`; revisit if a compile differs.
- **Q6 Shared build dir.** The overlay keeps the node name, so it reuses `.esphome/build/<name>`; an `upload` without a
  fresh compile would flash the timing image. *Recommend:* accept; flash.sh compiles first, and TIM-11 makes `verify.py` refuse until reflash.
- **Q7 HIL.md "scripts do not take or release for themselves"** (HIL.md:57-58). *Recommend:* the M2 PR names timing.py
  there as the one exception, only with no token set.
- **Q8 Yellow (C5).** esp_timing's C5 support is new (provider-c5 closed 2026-12-08). *Recommend:* allow it; M2
  acceptance needs only Cyan and Purple; a Yellow run belongs to M3.
- **Q9 Overlay: stage a YAML copy outside the repo, or move the overlay?** *Recommend:* move (TIM-16). Ring YAMLs use
  relative `!include` (tests/hil/ring-cyan.yaml:10-15), which a staged copy would break.
- **Q10 The esp_timing dev tree is often dirty.** During this spec it had 6 modified and 2 untracked files (memory-gauge
  work), so TIM-3 would refuse. *Recommend:* keep TIM-3; point `ESP_TIMING_DIR` at a clean checkout that only follows
  commits (e.g. a worktree the esp_timing session keeps at the commit it last told ESPCars), requested via the REQ protocol.

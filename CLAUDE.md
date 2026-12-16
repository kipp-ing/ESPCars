# ESPCars — agent guide

ESPHome external components for automotive buses (CAN, LIN, ISO-TP), pulled via
`external_components:` — so the repo must work untouched against stock esphome.
Detail lives in four docs; read the one you need rather than guessing:

- [`docs/CONVENTIONS.md`](docs/CONVENTIONS.md) — layout, commands, definition of done, hard rules, sharp edges
- [`tests/hil/HIL.md`](tests/hil/HIL.md) — the bench: the boards, the gates, topology, hygiene
- [`docs/HANDOVER.md`](docs/HANDOVER.md) — **start here**: current focus (optimize ESPCars drivers with esp_timing, one at a time) and bench state; open work is in GitHub issues
- [`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md) — as-is architecture: component graph, layers, execution contexts, resource ownership, the TX gate matrix, task priorities

```bash
script/check.sh                                    # pytest + clang-format + config — before every commit
make -C tests/host                                 # host C++ (~10 s) — when gateway_core.h changes
.venv/bin/python script/test_build_components.py compile tests/components/<c>/<t>.yaml # minutes — when C++ changed
# Routine gate, budget 15 min (cap 30): build OUTSIDE the lock, hold it for upload + verify only.
for b in cyan yellow purple; do .venv/bin/esphome compile tests/hil/ring-$b.yaml & done; wait
.venv/bin/python script/hil/bench_lock.py run --purpose "gate" cyan yellow purple -- sh -c '
  script/hil/flash.sh &&
  .venv/bin/python script/hil/verify.py --seconds 45 --min-laps 75
'
# NOT GREEN only: diagnose in a held session with selftest.py (then topology.py) before any verdict.
```

Five things that do not bend — each has already cost a session or ships a hazard:

- **`verify.py` exit 0 gates every component-behavior change.** Rig v2 at 125 kbit/s: zero errors, LIN within its 10 % fault budget (accepted 2026-12-06). With the standard `ring-*` images, Cyan passes the CAN round-trip time gate (#282) with at least one sample, mean ≤ 3300 µs, p99 ≤ 7000 µs, and zero lost tokens. Cyan negotiates the bench 12 V via USB-PD; require its measured rail gate before reading CAN results — `ring-cyan` closes no lap without `rail_ok` (≥ 11 V measured), so a green `verify.py` includes it.
- **TX on a vehicle bus is safety-relevant.** Keep examples and docs observe-first; never widen a default that causes transmission.
- **Stay external-component-safe** — never require an edit to esphome core.
- **Never infer a wiring fault from symptoms.** An unpowered transceiver reproduces every one of them, so run `selftest.py` and read its report — it refuses to give a wiring verdict for a port whose transceiver gate failed, and a board it cannot reach at all fails the `reach` gate rather than silently skewing the rest. Identify boards by MAC (`script/hil/ports.py`), never by port path.
- **Onboard LEDs show state and identity**: hue is identity, brightness is state, under 40% at all times, red for errors only.
- **Real, bench-specific diagnostic data never goes in this repo.** No real vehicle name, no compiled catalog or decode table derived from a real vehicle's factory database, no real measured telemetry, no absolute path into a sibling private repo. Generic and fictional examples are fine — extend the `mini` fixture in `tests/uds/fixtures/` rather than reaching for real data. Real data lives outside this repo, in the consuming project's own repository — not even gitignored here; `script/check_no_private_data.py` (part of `script/check.sh`) guards against it leaking back in. See `docs/CONVENTIONS.md`.


## Way of working
Do not assume. Recheck your knowledge online if in doubt. Keep the links. This helps to not go into guessing trying loops.
Do not say done, if things left to do. Do another round until task done, or the user will request this anyway

## Working principles

**Plan before acting.** Plan what you want to do. Without a proper plan this will
end in iterative fixing, which very costly

**No speculative fixes.** Reproduce the bug first, then fix it, or things can get worse.

**Done = green tests.** A feature without tests is unfinished. A milestone
without passing tests on the relevant tier is not done. If you discover open items
which lie in the task, do a loop, fix it. This is what a succesful task produces.

**Worktrees live in `~/dev/worktrees/ESPCars/<name>`** (literal path; enforced by a local hook, Jan 2026-12-08; `EnterWorktree` / subagent `isolation: "worktree"` land there), never next to the repo like `../ESPCars-<feature>`. Older worktrees under `.claude/worktrees/` stay until their PR merges. One worktree per branch; after the PR is merged, remove it at once (`git worktree remove <path> && git branch -d <branch>`). Throwaway work (merges, scrub experiments) goes to the scratchpad/`$TMPDIR`. Check `git worktree list` at the start and end of a task.

**Branch and PR** Do the work on a branch and open a PR. Commiting is always a good
thing and allowed.

**Do not assume HW fails and stop** Although they can and did happen, most times it was misconfigured SW. If in doubt reflash a working verfy copy check HW and resume. This did cost us a lot of time to circle around assumed HW issues.

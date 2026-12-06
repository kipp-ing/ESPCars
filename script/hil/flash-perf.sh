#!/usr/bin/env bash
# Flash the token ring built at PERF (-O2) — the A/B twin of flash.sh; uploads via
# hil_flash.py (lock check, identity, record).
# Usage: script/hil/flash-perf.sh [cyan|yellow|purple ...]   (default: all three)
#
# Same identity resolution and same `run` (not `upload`) reasoning as flash.sh; the only
# difference is the config set, tests/hil/ring-perf-*.yaml, which is ring-*.yaml plus
# tests/hil/opt_perf.yaml.
#
# Flash ALL THREE before gating. A ring with one board at -O2 and two at -Os measures nothing,
# and because the node names are unchanged the build directory is shared with the -Os build —
# so every switch between flash.sh and this script is a full rebuild per board.
set -euo pipefail
cd "$(dirname "$0")/../.."

# The bench runs .venv; CI has no .venv and puts its interpreter on PATH as python3.
py=${ESPCARS_PYTHON:-.venv/bin/python}
[ -x "$py" ] || py=python3

boards=("$@")
[ ${#boards[@]} -eq 0 ] && boards=(cyan yellow purple)

for x in "${boards[@]}"; do
  case "$x" in cyan|yellow|purple) ;; *) echo "Not a rig CAN board: $x" >&2; exit 1 ;; esac
done
# Validate the complete selection before the first upload.
"$py" script/hil/bench_lock.py check "${boards[@]}"
for x in "${boards[@]}"; do
  "$py" script/hil/hil_flash.py "$x" "tests/hil/ring-perf-$x.yaml"
done
echo "All flashed (PERF)."

#!/usr/bin/env bash
# Flash HIL bench boards over USB (sequential — shared hub bandwidth); uploads via
# hil_flash.py (lock check, identity, record).
# Usage: script/hil/flash.sh [cyan|yellow|purple ...]   (default: all three)
#
# Ports are resolved by board identity at run time via script/hil/ports.py and
# never hardcoded here: the hub renumbers whenever a board resets or drops into
# the bootloader, so a baked-in path either fails outright or — worse — flashes
# the wrong board. `run` rather than `upload`: upload ships the last binary
# built, which silently reflashes stale firmware after a YAML edit.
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
  "$py" script/hil/hil_flash.py "$x" "tests/hil/ring-$x.yaml"
done
echo "All flashed."

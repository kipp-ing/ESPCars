#!/usr/bin/env bash
# One bus-off session inside a held bench lock: flash each setup, capture its rows, grade them all,
# then restore the ring images and run verify.py. Build outside the lock first, see HIL.md.
# Usage: script/hil/busoff_session.sh OUT [--quick] [--only ROW[,ROW]]
set -uo pipefail
cd "$(dirname "$0")/../.."
py=.venv/bin/python
out=${1:?usage: busoff_session.sh OUT [--quick] [--only ROWS]}
shift
[ ! -e "$out" ] || { echo "$out exists" >&2; exit 2; }
"$py" script/hil/bench_lock.py check cyan yellow purple || exit
plan=$("$py" script/hil/busoff_check.py --setups "$@") || exit
mkdir -p "$out"

finish() {
  code=$?
  trap - EXIT INT TERM HUP
  echo "== restore $(date +%T)"
  if script/hil/flash.sh > "$out/restore.log" 2>&1 &&
    "$py" script/hil/verify.py --seconds 45 --min-laps 75 > "$out/verify.log" 2>&1; then
    echo "verify: GREEN"
  else
    echo "restore or verify: NOT GREEN, see $out"
    [ "$code" -ne 0 ] || code=1
  fi
  exit "$code"
}
trap finish EXIT
trap 'exit 130' INT TERM HUP

flash() { # flash BOARD IMAGE, unless the board already runs it
  local var="on_$1"
  [ "${!var:-}" != "$2" ] || return 0
  "$py" script/hil/hil_flash.py "$1" "$2" > "$out/flash-$(basename "$2" .yaml).log" 2>&1 ||
    { echo "flash $2 failed" >&2; exit 1; }
  printf -v "$var" %s "$2"
}

for setup in $(awk '!seen[$1]++ {print $1}' <<< "$plan"); do
  echo "== $setup $(date +%T)"
  while read -r _ board image; do
    flash "$board" "$image" < /dev/null
  done < <(grep "^$setup " <<< "$plan")
  "$py" script/hil/busoff_check.py --out "$out/rows" "$@" > /dev/null
  [ $? -ne 3 ] || exit 3 # the lock is gone
done
"$py" script/hil/busoff_check.py --grade "$out/rows" "$@" | tee "$out/result.tsv"
exit "${PIPESTATUS[0]}"

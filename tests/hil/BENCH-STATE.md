# Bench state — rig v2

`script/hil/selftest.py` overwrites this file with its report; no selftest
report is checked in. Last known gate: `verify.py --seconds 45 --min-laps 75`
ALL GREEN on 2026-12-06, LIN within its fault budget (`HIL.md`); compare `RING rtt`, not laps/s (#282).
Run `script/hil/selftest.py` before interpreting CAN or LIN symptoms. The
retired cast's measurements are in git history.

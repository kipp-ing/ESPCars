#!/usr/bin/env python3
"""HIL bench verifier: capture all boards' serial logs, assert the token ring.

Usage: .venv/bin/python script/hil/verify.py [--seconds 30] [--min-laps 50] [--outdir DIR]

Rig v2: Cyan bus0 -> Yellow gateway -> Purple TWAI -> MCP2515 -> Cyan bus1.
Cyan closes each lap only after both CAN return and Purple's LIN lap echo.
Every segment carries cyclic background load. See tests/hil/HIL.md.

LIN on this bench is lossy hardware (scope, 2026-12-06: Purple's U6 drops
dominant bits, Purple misses ~2 % of headers). The gate therefore demands
that the receiver *detects* every loss and that losses stay within a budget,
not that the wire is clean. See "LIN fault budget" in tests/hil/HIL.md.

Exit 0 iff every criterion on every board passes.
"""

from __future__ import annotations

import argparse
from pathlib import Path
import re
import sys
import time

import serial
import yaml

sys.path.insert(0, str(Path(__file__).resolve().parent))
import bench_lock
from ports import enumerate_boards

REPO = Path(__file__).resolve().parent.parent.parent

CRITERIA = {
    "mr-cyan": {
        "need": ["RING lap", "RING LIN echo"],
        "forbid": ["TOKEN LOST", "degraded", "bus-off"],
    },
    "mr-yellow": {
        "need": ["RING gw"],
        "forbid": ["TOKEN LOST", "degraded", "bus-off", "LIN error:"],
    },
    "mr-purple": {
        "need": ["RING relay"],
        "forbid": ["TOKEN LOST", "degraded", "bus-off"],
    },
}

# Failed LIN transactions allowed, as a fraction of the window's requests
# (Cyan) or answers (Purple). Measured 2-5 %; a dead slave or a wrong baud
# rate is ~100 %.
LIN_FAULT_BUDGET = 0.10
# Snapshot skew: a statistics block may land between a header and its
# response, so up to one transaction per window end is still in flight.
LIN_IN_FLIGHT = 2
LIN_STAT_RE = re.compile(
    r"\]: (Commander Requests|ID Answers|Frames RX|Checksum Errors|No Responses"
    r"|Framing Errors|PID Errors): \d+ \| (\d+)"
)


def lin_window(text):
    """Lifetime LIN counters, last statistics block minus the first one.

    None when the capture holds fewer than two complete blocks. One linbus
    instance per board is assumed — the ring images run exactly one.
    """
    blocks, current = [], None
    for line in text.splitlines():
        if "LIN Bus Statistics" in line:
            current = {}
            blocks.append(current)
        elif current is not None and (match := LIN_STAT_RE.search(line)):
            current[match[1]] = int(match[2])
    blocks = [b for b in blocks if "Frames RX" in b]
    if len(blocks) < 2:
        return None
    first, last = blocks[0], blocks[-1]
    return {k: last[k] - first[k] for k in last if k in first}


def lin_gate(name, text):
    """(ok, note) for one board's LIN evidence; boards without LIN pass."""
    if name == "mr-yellow":
        return True, ""
    d = lin_window(text)
    if d is None:
        return False, "LIN: fewer than two statistics blocks"
    detected_keys = ("Checksum Errors", "Framing Errors", "PID Errors")
    if name == "mr-cyan":
        if "No Responses" not in d:
            return False, "LIN: no 'No Responses' line - firmware predates it, reflash"
        requests = d.get("Commander Requests", 0)
        if requests <= 0:
            return False, "LIN: commander sent no requests"
        lost = requests - d.get("Frames RX", 0)
        detected = d["No Responses"] + sum(d.get(k, 0) for k in detected_keys)
        unaccounted = lost - detected
        ok = lost <= LIN_FAULT_BUDGET * requests and unaccounted <= LIN_IN_FLIGHT
        return ok, (
            f"LIN: {lost}/{requests} lost ({100 * lost / requests:.1f} %, budget "
            f"{100 * LIN_FAULT_BUDGET:.0f} %), {detected} detected, {unaccounted} unaccounted"
        )
    answers = d.get("ID Answers", 0)
    if answers <= 0:
        return False, "LIN: slave answered nothing"
    faults = sum(d.get(k, 0) for k in detected_keys)
    ok = faults <= LIN_FAULT_BUDGET * answers
    return ok, (
        f"LIN: {faults} faults on {answers} answers ({100 * faults / answers:.1f} %, "
        f"budget {100 * LIN_FAULT_BUDGET:.0f} %)"
    )


def assess(name, text, min_laps):
    """Judge captured evidence without hardware; missing/reset evidence fails."""
    criteria = CRITERIA[name]
    need_hits = {p: p in text for p in criteria["need"]}
    forbid_hits = {p: p.lower() in text.lower() for p in criteria["forbid"]}
    # TEC/REC are gauges. bus_err/tx_fail are lifetime counters: compare
    # windows per port, so a sequential-flash transient cannot poison the rig.
    gauges = [int(value) for value in re.findall(r"\b(?:TEC|REC)[ =](\d+)", text)]
    previous, moved = {}, False
    port = "unknown"
    for line in text.splitlines():
        if match := re.search(r"Port (\d+) stats:", line):
            port = match[1]
        for counter, value in re.findall(r"\b(bus_err|tx_fail)[ =](\d+)", line):
            key = (port, counter)
            count = int(value)
            moved |= key in previous and count > previous[key]
            previous[key] = count
    progress = 0
    laps = [int(value) for value in re.findall(r"RING lap (\d+) closed", text)]
    monotonic = len(laps) >= 2 and all(
        b > a for a, b in zip(laps, laps[1:], strict=False)
    )
    if monotonic:
        progress = laps[-1] - laps[0]
    ok = (
        all(need_hits.values())
        and not any(forbid_hits.values())
        and not text.startswith("__CAPTURE_ERROR__")
        and not any(gauges)
        and not moved
    )
    if name == "mr-cyan":
        ok &= monotonic and progress >= min_laps
    ok &= lin_gate(name, text)[0]
    return ok, need_hits, forbid_hits, progress


def capture(port: str, seconds: float, out: dict, key: str) -> None:
    try:
        bench_lock.require_port(port)
    except ValueError as e:  # renumbered away since main resolved it: a failed open
        out[key] = f"__CAPTURE_ERROR__ {e}"
        return
    try:
        # Deassert DTR/RTS *before* the port is opened, not after. On the C6's
        # USB-Serial-JTAG these two lines are the boot-mode controls (DTR drives
        # GPIO9, RTS drives reset), and macOS asserts both on open. Opening with
        # them asserted and clearing them afterwards can leave the chip in the
        # ROM download stub — it then sits at "waiting for download" with no
        # firmware running, which reads on the bench as a dead board or a
        # silent bus. Observed on Mr. Orange 2026-07-27; costs a full
        # investigation every time it happens.
        s = serial.Serial()
        s.port = port
        s.baudrate = 115200
        s.timeout = 1
        s.dtr = False
        s.rts = False
        s.open()
        end = time.time() + seconds
        buf = b""
        while time.time() < end:
            buf += s.read(4096)
        s.close()
        out[key] = re.sub(r"\x1b\[[0-9;]*m", "", buf.decode("utf-8", "replace"))
    except Exception as e:  # noqa: BLE001 -- Port failures remain capture errors, not worker crashes.
        out[key] = f"__CAPTURE_ERROR__ {e}"


@bench_lock.cli_guard
def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--seconds", type=float, default=30)
    ap.add_argument("--min-laps", type=int, default=50)
    ap.add_argument("--outdir", type=Path, default=None)
    args = ap.parse_args()

    records = bench_lock.require_held("cyan", "yellow", "purple")
    variants = [
        all(
            records[bench_lock.board_id(name)].get("image")
            == f"tests/hil/{prefix}-{name}.yaml"
            for name in ("cyan", "yellow", "purple")
        )
        for prefix in ("ring", "ring-perf")
    ]
    # Print before refusing, so a refusal shows which record is wrong.
    for name in ("cyan", "yellow", "purple"):
        record = records[bench_lock.board_id(name)]
        print(
            f"Image {name}: image={record.get('image')} commit={record.get('commit')} sha256={record.get('sha256')}"
        )
    if not any(variants):
        raise bench_lock.LockError(
            "reflash all three matching ring images in this session (no mixed PERF)"
        )

    bench = yaml.safe_load((REPO / "tests/hil/bench.yaml").read_text())["boards"]

    # Resolve ports by board identity now — the hub renumbers on every reset,
    # so a path recorded anywhere is already suspect. A missing board is not a
    # ring failure to be reported per-criterion; it is "the bench is not here".
    live = {b["name"]: b["port"] for b in enumerate_boards() if b["name"]}
    missing = [b["name"] for b in bench if b["name"].removeprefix("mr-") not in live]
    if missing:
        print(
            f"NOT ATTACHED: {', '.join(missing)} — the ring needs all three",
            file=sys.stderr,
        )
        print(
            f"attached and identified: {', '.join(sorted(live)) or 'none'}",
            file=sys.stderr,
        )
        print("run script/hil/ports.py to see everything on the hub", file=sys.stderr)
        return 2
    for b in bench:
        b["port"] = live[b["name"].removeprefix("mr-")]

    logs: dict[str, str] = {}
    threads = [
        bench_lock.HardwareThread(
            target=capture, args=(b["port"], args.seconds, logs, b["name"])
        )
        for b in bench
    ]
    print(f"Capturing {args.seconds:.0f}s from {len(bench)} boards in parallel...")
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    bench_lock.check_threads(threads)

    if args.outdir:
        args.outdir.mkdir(parents=True, exist_ok=True)
        for name, text in logs.items():
            (args.outdir / f"{name}.log").write_text(text)

    all_ok = True
    for b in bench:
        name, text = b["name"], logs[b["name"]]
        err = text.startswith("__CAPTURE_ERROR__")
        ok, need_hits, forbid_hits, progress = assess(name, text, args.min_laps)
        lap_note = ""
        if name == "mr-cyan":
            rate = progress / args.seconds
            lap_note = f"  laps: progress={progress} (~{rate:.1f}/s; new baseline TBD on first green run)"
            if progress < args.min_laps:
                lap_note += f"  << below --min-laps {args.min_laps}"

        all_ok &= ok
        print(f"\n== {name} — {'GREEN' if ok else 'NOT GREEN'} ==")
        if err:
            print(f"  capture failed: {text}")
            continue
        for p, hit in need_hits.items():
            print(f"  {'ok  ' if hit else 'MISS'} {p!r}")
        for p, hit in forbid_hits.items():
            if hit:
                print(f"  HIT  forbidden {p!r}")
        if lap_note:
            print(lap_note)
        lin_ok, lin_note = lin_gate(name, text)
        if lin_note:
            print(f"  {'ok  ' if lin_ok else 'FAIL'} {lin_note}")
        if not ok:
            tail = "\n    ".join(text.splitlines()[-12:])
            print(f"  log tail:\n    {tail}")

    print(f"\nBENCH: {'ALL GREEN' if all_ok else 'NOT GREEN'}")
    return 0 if all_ok else 1


if __name__ == "__main__":
    sys.exit(main())

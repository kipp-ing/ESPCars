#!/usr/bin/env python3
"""HIL bench verifier: capture all boards' serial logs, assert the token ring.

Usage: .venv/bin/python script/hil/verify.py [--seconds 30] [--min-laps 50] [--outdir DIR]

Rig v2: Cyan bus0 -> Yellow gateway -> Purple TWAI -> MCP2515 -> Cyan bus1.
Cyan closes each lap only after both CAN return and Purple's LIN lap echo.
Every segment carries cyclic background load. See tests/hil/HIL.md.

Performance figure: Cyan's CAN round-trip time (`RING rtt` lines, #282), in µs.
The lap rate is bound to the 50 ms timer phases and is not a performance figure.

LIN on this bench is lossy hardware (scope, 2026-12-06: Purple's U6 drops
dominant bits, Purple misses ~2 % of headers). The gate therefore demands
that the receiver *detects* every loss and that losses stay within a budget,
not that the wire is clean. See "LIN fault budget" in tests/hil/HIL.md.

Exit 0 iff every criterion on every board passes.
"""

from __future__ import annotations

import argparse
import contextlib
import math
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
# Snapshot skew: a statistics line may land between a header and its
# response, so up to one transaction per window end is still in flight.
LIN_IN_FLIGHT = 2
LIN_STAT_RE = re.compile(
    r"LIN stats \(window\|lifetime\): req \d+\|(?P<req>\d+) ans \d+\|(?P<ans>\d+)"
    r" rx_bytes \d+\|(?P<rx_bytes>\d+) frames \d+\|(?P<frames>\d+)"
    r" bus_bytes \d+ ids (?P<ids>\d+) csum \d+\|(?P<csum>\d+)"
    r" send_fail \d+\|(?P<send_fail>\d+) no_resp \d+\|(?P<no_resp>\d+)"
    r" framing \d+\|(?P<framing>\d+) pid \d+\|(?P<pid>\d+) coll \d+\|(?P<coll>\d+)"
    r" load -?\d+\.\d% err (?P<err>-?\d+\.\d{2})%"
)


def lin_window(text):
    """Lifetime LIN counter deltas between the first and last complete lines."""
    samples = list(LIN_STAT_RE.finditer(text))
    if len(samples) < 2:
        return None
    first, last = samples[0], samples[-1]
    return {
        key: int(last[key]) - int(first[key])
        for key in last.groupdict()
        if key != "err"
    }


def lin_gate(name, text):
    """(ok, note) for one board's LIN evidence; boards without LIN pass."""
    if name == "mr-yellow":
        return True, ""
    if "LIN Bus Statistics" in text:
        return False, "LIN: legacy statistics format, reflash with current firmware"
    d = lin_window(text)
    if d is None:
        return False, "LIN: fewer than two complete statistics lines"
    detected_keys = ("csum", "framing", "pid")
    if name == "mr-cyan":
        requests = d["req"]
        if requests <= 0:
            return False, "LIN: commander sent no requests"
        lost = requests - d["frames"]
        detected = d["no_resp"] + sum(d[k] for k in detected_keys)
        unaccounted = lost - detected
        ok = lost <= LIN_FAULT_BUDGET * requests and unaccounted <= LIN_IN_FLIGHT
        return ok, (
            f"LIN: {lost}/{requests} lost ({100 * lost / requests:.1f} %, budget "
            f"{100 * LIN_FAULT_BUDGET:.0f} %), {detected} detected, {unaccounted} unaccounted"
        )
    answers = d["ans"]
    if answers <= 0:
        return False, "LIN: slave answered nothing"
    faults = sum(d[k] for k in detected_keys)
    ok = faults <= LIN_FAULT_BUDGET * answers
    return ok, (
        f"LIN: {faults} faults on {answers} answers ({100 * faults / answers:.1f} %, "
        f"budget {100 * LIN_FAULT_BUDGET:.0f} %)"
    )


# #282 RTT gate re-baselined in seven 90 s runs with #247's true 4/10 ms load.
# Mean 3046–3549 µs (average 3320 µs), p99 5700–7460 µs, min 2043–2072 µs.
# All seven runs lost zero tokens.
RTT_MAX_MEAN_US = 3900
RTT_MAX_P99_US = 8500
RTT_MAX_LOST = 0

# Cumulative since Cyan's first matched return; the last line covers the capture
# (opening the console reboots the boards, #164).
RTT_RE = re.compile(
    r"RING rtt n=(?P<n>\d+) p50=(?P<p50>\d+)us p99=(?P<p99>\d+)us min=(?P<min>\d+)us"
    r" max=(?P<max>\d+)us mean=(?P<mean>\d+)us lost=(?P<lost>\d+) over=(?P<over>\d+)"
)
LAP_RE = re.compile(r"RING lap (\d+) closed")


def rtt_summary(text):
    """The last cumulative `RING rtt` line as ints, or None."""
    matches = list(RTT_RE.finditer(text))
    if not matches:
        return None
    return {k: int(v) for k, v in matches[-1].groupdict().items()}


def format_rtt(summary):
    if summary is None:
        return "rtt: no 'RING rtt' line (firmware before #282?)"
    if summary["n"] == 0:
        return "rtt: no samples yet"
    return (
        f"rtt: n={summary['n']} p50={summary['p50']}us p99={summary['p99']}us "
        f"min={summary['min']}us max={summary['max']}us mean={summary['mean']}us "
        f"lost={summary['lost']} over={summary['over']} (cumulative, #282)"
    )


def rtt_gate(text):
    """(ok, note) for Cyan's last cumulative RTT summary."""
    summary = rtt_summary(text)
    note = format_rtt(summary)
    if summary is None or summary["n"] == 0:
        return False, note

    exceeded = [
        f" << {field} {summary[field]}{unit} > {limit}{unit}"
        for field, limit, unit in (
            ("mean", RTT_MAX_MEAN_US, "us"),
            ("p99", RTT_MAX_P99_US, "us"),
            ("lost", RTT_MAX_LOST, ""),
        )
        if summary[field] > limit
    ]
    return not exceeded, note + "".join(exceeded)


def steady_lap_rate(stamped):
    """(laps, seconds) between the first and last logged lap, by host receive time.

    `stamped` is [(host_time, line)]. Excludes boot and rail negotiation before
    the first logged lap. None if fewer than two laps were logged.
    """
    laps = [
        (t, int(m[1])) for t, line in stamped if (m := LAP_RE.search(line)) is not None
    ]
    if len(laps) < 2 or laps[-1][0] <= laps[0][0]:
        return None
    return laps[-1][1] - laps[0][1], laps[-1][0] - laps[0][0]


class LineStamper:
    """Split a serial byte stream into lines, each stamped with its host receive time."""

    def __init__(self):
        self.lines: list[tuple[float, str]] = []
        self._partial = b""

    def feed(self, data: bytes, now: float) -> None:
        *complete, self._partial = (self._partial + data).split(b"\n")
        for raw in complete:
            self.lines.append((now, strip_ansi(raw.decode("utf-8", "replace"))))


def strip_ansi(text: str) -> str:
    return re.sub(r"\x1b\[[0-9;]*m", "", text)


def assess(name, text, min_laps, *, gate_rtt: bool = True):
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
    laps = [int(value) for value in LAP_RE.findall(text)]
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
        if gate_rtt:
            ok &= rtt_gate(text)[0]
    ok &= lin_gate(name, text)[0]
    return ok, need_hits, forbid_hits, progress


REOPEN_LIMIT = (
    2  # a reboot loop drops the port more often than this and still fails the gate
)
REOPEN_WAIT_S = 5.0


def capture(
    port: str,
    seconds: float,
    out: dict,
    key: str,
    stamps: dict | None = None,
    reopens: dict | None = None,
) -> None:
    try:
        bench_lock.require_port(port)
    except ValueError as e:  # renumbered away since main resolved it: a failed open
        out[key] = f"__CAPTURE_ERROR__ {e}"
        return
    # Opening a console resets the board (#164). On the C6's USB-Serial-JTAG that
    # reset can drop the device for a moment, and the first read then fails with
    # "[Errno 6] Device not configured" (#282, #243). Reopen the same port, at most
    # REOPEN_LIMIT times; every reopen is reported, and a board that keeps
    # dropping still fails on the limit, on boot banners and on lap progress.
    buf = b""
    stamper = LineStamper()
    events: list[str] = []
    end = time.time() + seconds
    s = None
    try:
        # The first open happens even for a zero-length capture; later opens
        # are reopens after a drop, bounded by REOPEN_WAIT_S.
        while s is None or time.time() < end:
            if s is None:
                deadline = time.time() + REOPEN_WAIT_S if events else 0.0
                while s is None:
                    try:
                        if events:  # identity again: the port path was gone
                            bench_lock.require_port(port)
                        # Deassert DTR/RTS *before* the port is opened, not after. On
                        # the C6's USB-Serial-JTAG these two lines are the boot-mode
                        # controls (DTR drives GPIO9, RTS drives reset), and macOS
                        # asserts both on open. Opening with them asserted and
                        # clearing them afterwards can leave the chip in the ROM
                        # download stub — it then sits at "waiting for download" with
                        # no firmware running, which reads on the bench as a dead
                        # board or a silent bus. Observed on Mr. Orange 2026-07-27;
                        # costs a full investigation every time it happens.
                        candidate = serial.Serial()
                        candidate.port = port
                        candidate.baudrate = 115200
                        # Short timeout and read-what-is-waiting: each line gets a
                        # host receive time within ~0.1 s, for the steady-window
                        # lap count.
                        candidate.timeout = 0.1
                        candidate.dtr = False
                        candidate.rts = False
                        candidate.open()
                        s = candidate
                    except (serial.SerialException, OSError, ValueError):
                        if not events or time.time() >= deadline:
                            raise
                        time.sleep(0.2)
                continue
            try:
                data = s.read(s.in_waiting or 1)
            except (serial.SerialException, OSError) as e:
                if len(events) >= REOPEN_LIMIT:
                    raise
                events.append(str(e))
                with contextlib.suppress(Exception):  # the device is already gone
                    s.close()
                s = None
                continue
            buf += data
            stamper.feed(data, time.time())
        if s is not None:
            s.close()
        out[key] = strip_ansi(buf.decode("utf-8", "replace"))
        if stamps is not None:
            stamps[key] = stamper.lines
    except Exception as e:  # noqa: BLE001 -- Port failures remain capture errors, not worker crashes.
        out[key] = f"__CAPTURE_ERROR__ {e}"
    if reopens is not None:
        reopens[key] = events


def positive_float(value: str) -> float:
    seconds = float(value)
    if not math.isfinite(seconds) or seconds <= 0:
        raise argparse.ArgumentTypeError("must be a finite number greater than zero")
    return seconds


@bench_lock.cli_guard
def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--seconds", type=positive_float, default=30)
    ap.add_argument("--min-laps", type=int, default=50)
    ap.add_argument("--outdir", type=Path, default=None)
    args = ap.parse_args()

    records = bench_lock.require_held("cyan", "yellow", "purple")
    variants = {
        prefix: all(
            records[bench_lock.board_id(name)].get("image")
            in (
                (
                    f"tests/hil/{prefix}-{name}.yaml",
                    "tests/hil/ring-yellow-sd.yaml",
                    "tests/hil/ring-yellow-sd-wifi.yaml",
                    "tests/hil/ring-yellow-e2e.yaml",
                )
                if prefix == "ring" and name == "yellow"
                else (f"tests/hil/{prefix}-{name}.yaml",)
            )
            for name in ("cyan", "yellow", "purple")
        )
        for prefix in ("ring", "ring-perf")
    }
    # Print before refusing, so a refusal shows which record is wrong.
    for name in ("cyan", "yellow", "purple"):
        record = records[bench_lock.board_id(name)]
        print(
            f"Image {name}: image={record.get('image')} commit={record.get('commit')} sha256={record.get('sha256')}"
        )
    if not any(variants.values()):
        raise bench_lock.LockError(
            "reflash all three matching ring images in this session (no mixed PERF)"
        )
    gate_rtt = variants["ring"]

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
    stamps: dict[str, list[tuple[float, str]]] = {}
    reopens: dict[str, list[str]] = {}
    threads = [
        bench_lock.HardwareThread(
            target=capture,
            args=(b["port"], args.seconds, logs, b["name"], stamps, reopens),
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
        ok, need_hits, forbid_hits, progress = assess(
            name, text, args.min_laps, gate_rtt=gate_rtt
        )
        lap_note = ""
        if name == "mr-cyan":
            lap_note = f"  laps: progress={progress}"
            steady = steady_lap_rate(stamps.get(name, []))
            if steady:
                laps, span = steady
                lap_note += (
                    f" ({laps / span:.1f}/s over the {span:.0f} s steady window;"
                    " timer-phase bound, not a performance figure, #282)"
                )
            if progress < args.min_laps:
                lap_note += f"  << below --min-laps {args.min_laps}"

        all_ok &= ok
        print(f"\n== {name} — {'GREEN' if ok else 'NOT GREEN'} ==")
        if err:
            print(f"  capture failed: {text}")
            continue
        for event in reopens.get(name, []):
            print(f"  note: port dropped and was reopened ({event}; #164)")
        for p, hit in need_hits.items():
            print(f"  {'ok  ' if hit else 'MISS'} {p!r}")
        for p, hit in forbid_hits.items():
            if hit:
                print(f"  HIT  forbidden {p!r}")
        if lap_note:
            print(lap_note)
        if name == "mr-cyan":
            if gate_rtt:
                rtt_ok, rtt_note = rtt_gate(text)
                print(f"  {'ok  ' if rtt_ok else 'FAIL'} {rtt_note}")
            else:
                print(
                    f"  info {format_rtt(rtt_summary(text))} (ring-perf: not gated, #282)"
                )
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

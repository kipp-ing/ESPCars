#!/usr/bin/env python3
"""Capture a held bench running the gw-* images, or grade its three logs (#74, #140)."""

import argparse
from pathlib import Path
import re
import sys

BOARDS = ("cyan", "yellow", "purple")
SECONDS = 100
# gw-cyan.yaml's step table. Restore rows: (SET, REBOOT, POST) per combination.
RESTORE = (
    ("off", 0, 0, 3),
    ("on", 1, 0, 6),
    ("off-inverted", 0, 1, 9),
    ("on-inverted", 1, 1, 12),
)
E2E_STEPS = {15: 341, 16: None, 17: 682}  # Motorola override, None = pass-through
RTR_STEP, STEADY, CHANGING, SILENT, DONE = 18, 19, 20, 21, 26
LINE = re.compile(r"\b(GW[CPY]) (\w+) (.*?)\s*$")


def parse(text):
    """{KIND: [fields]} in console order; the last key takes the rest of the line."""
    records = {}
    for line in text.splitlines():
        if not (match := LINE.search(line)):
            continue
        body, fields = match[3], {}
        while body:
            key, _, body = body.partition("=")
            if key in ("f", "c"):
                fields[key], body = body, ""
            else:
                fields[key], _, body = body.partition(" ")
        records.setdefault(match[2], []).append(fields)
    return records


def crc_j1850(data):
    crc = 0xFF
    for byte in data:
        crc ^= byte
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1D if crc & 0x80 else crc << 1) & 0xFF
    return crc ^ 0xFF


def forwarded(source, motorola):
    """The frame gw_e2e_rule.yaml must put on segB."""
    out = bytearray(source)
    out[1] = 0xBC
    out[2] = (out[2] & 0xF0) | 0x0A
    if motorola is not None:
        out[4] = motorola >> 2
        out[5] = (out[5] & 0x3F) | ((motorola & 3) << 6)
    out[7] = crc_j1850(out[:7])
    return bytes(out)


def e2e_rows(cyan, yellow, purple):
    source = [(int(r["step"]), bytes.fromhex(r["d"])) for r in cyan.get("E2E", [])]
    seen = [bytes.fromhex(r["d"]) for r in purple.get("E2E", [])]
    bad_crc = sum(len(d) != 8 or d[7] != crc_j1850(d[:7]) for d in seen)
    yield (
        "74-crc",
        len(seen) >= 100 and len(seen) == len(source) and not bad_crc,
        f"sent={len(source)} witnessed={len(seen)} bad_crc={bad_crc}",
    )
    wrong, settled = 0, dict.fromkeys(E2E_STEPS, 0)
    for (step, sent), got in zip(source, seen, strict=False):
        if sent[6] & 1:
            settled[step] += 1
            wrong += got != forwarded(sent, E2E_STEPS[step])
        else:  # the command and this step's first frames may cross
            wrong += got not in {forwarded(sent, v) for v in E2E_STEPS.values()}
    yield (
        "74-set-signal",
        not wrong and len(seen) == len(source) and min(settled.values()) >= 30,
        f"override/pass-through/override settled={list(settled.values())} wrong={wrong}",
    )
    decoded = [int(r["v"]) for r in yellow.get("MOTO", [])]
    expected = [(d[4] << 2) | (d[5] >> 6) for _, d in source]
    yield (
        "74-motorola-decode",
        bool(expected) and decoded == expected,
        f"published={len(decoded)} sent={len(expected)} equal={decoded == expected}",
    )


def restore_rows(yellow, counts):
    status = yellow.get("S", [])
    for boot, (name, phys, inverted, reboot) in enumerate(RESTORE, 2):
        after = [
            s
            for s in status
            if int(s["step"]) in (reboot, reboot + 1) and int(s["boot"]) == boot
        ]
        fwd = max((int(s["fwd"]) for s in after), default=None)
        dis = max((int(s["dis"]) for s in after), default=None)
        state = bool(after) and all(
            (int(s["en"]), int(s["inv"])) == (phys, inverted) for s in after
        )
        wire = (counts.get(reboot, 0), counts.get(reboot + 1, 0))
        if phys:
            ok = state and fwd > 0 and wire[1] >= 150
        else:
            ok = state and fwd == 0 and dis > 0 and wire == (0, 0)
        yield (
            f"04-restore-{name}",
            ok,
            (
                f"boot={boot} lines={len(after)} state_ok={state} route_fwd={fwd} disabled={dis} "
                f"witnessed(reboot,post)={wire}"
            ),
        )


def snapshot_rows(yellow):
    frames = yellow.get("LF", [])
    torn = 0
    for record in frames:
        match = re.fullmatch(
            r"0x([0-9A-F]+) \[8\] ((?:[0-9A-F]{2}[ .]?){8})", record["f"]
        )
        data = bytes.fromhex(match[2].replace(".", " ")) if match else b""
        torn += not (
            match and len(set(data)) == 1 and int(match[1], 16) == 0x400 | (data[0] & 7)
        )
    distinct = len({r["f"] for r in frames})
    ok = len(frames) >= 50 and distinct >= 20
    yield "04-last-frame-only", ok, f"published={len(frames)} distinct={distinct}"
    yield (
        "12-snapshot-consistency",
        ok and not torn,
        f"checked={len(frames)} torn={torn}",
    )


def delayed_row(cyan, yellow):
    sent = max((int(r["sent"]) for r in cyan.get("DLY", [])), default=0)
    now = [r["d"] for r in yellow.get("NOW", [])]
    later = [r["d"] for r in yellow.get("LATER", [])]

    def intact(text):
        data = bytes.fromhex(text)
        return (
            len(data) == 8
            and data[0] ^ data[2] == data[1] ^ data[3] == 0xFF
            and data[4:] == b"\x11\x22\x33\x44"
        )

    bad = sum(not intact(d) for d in later)
    # Each frame once, after its delay; ESPHome does not order timers that fall due
    # in the same loop pass, so arrival order is reported, not required.
    ok = sent >= 100 and len(set(now)) == len(now) == sent and not bad
    ok = ok and sorted(later) == sorted(now)
    moved = sum(a != b for a, b in zip(now, later, strict=False))
    return (
        "04-delayed-on-frame",
        ok,
        f"sent={sent} at_rx={len(now)} after_150ms={len(later)} corrupt={bad} out_of_order={moved}",
    )


def filter_rows(yellow):
    values = {}
    for r in yellow.get("F", []):
        values.setdefault((r["k"], int(r["step"])), []).append(r["v"])

    def get(kind, step):
        return values.get((kind, step), [])

    plain = [len(get("plain", s)) for s in (STEADY, CHANGING, SILENT)]
    yield (
        "12-change-only",
        plain == [1, 4, 0],
        f"no filters: publications steady/4-changes/silent={plain} (want [1, 4, 0])",
    )
    steady = len(get("timeout", STEADY))
    nans = sum(v == "nan" for v in get("timeout", SILENT))
    yield (
        "12-filter-timeout",
        steady >= 25 and nans == 1,
        f"steady publications={steady}, NaN after silence={nans}",
    )
    for kind, name, low, high in (
        ("window", "12-filter-window", 5, 10),
        ("sample", "12-filter-sample", 6, 10),
        ("throttle", "12-filter-explicit-throttle", 5, 10),
    ):
        got = get(kind, STEADY)
        yield (
            name,
            low <= len(got) <= high and set(got) == {"42.0"},
            f"steady publications={len(got)} (want {low}..{high}) values={sorted(set(got))}",
        )


def verdicts(logs):
    """logs: {board: text}. Yields (row, passed, evidence)."""
    cyan, yellow, purple = (parse(logs[b]) for b in BOARDS)
    table = purple.get("T", [])
    counts = {}
    if table:
        for item in table[-1]["c"].strip(",").split(","):
            step, _, n = item.partition(":")
            counts[int(step)] = int(n)
    errors = [b for b in BOARDS if "__CAPTURE_ERROR__" in logs[b]]
    steps = [int(r["n"]) for r in cyan.get("STEP", [])]
    ends = (
        "DONE" in cyan,
        bool(table) and int(table[-1]["step"]) == DONE,
        any(int(s["step"]) == DONE for s in yellow.get("S", [])),
    )
    whole = not errors and steps == list(range(2, DONE + 1)) and all(ends)
    yield "capture", whole, f"errors={errors} cyan_steps={len(steps)} end(c,p,y)={ends}"
    yield from e2e_rows(cyan, yellow, purple)
    baseline = counts.get(1, 0)
    yield "04-forwarding-baseline", baseline >= 150, f"witnessed in 2 s: {baseline}"
    yield from restore_rows(yellow, counts)
    load = [float(r["v"]) for r in cyan.get("BL", []) if int(r["step"]) > 1]
    yield (
        "04-statistics-only",
        len(load) >= 5 and max(load) > 1.0,
        f"route-less bus1 bus_load samples={len(load)} max={max(load, default=0)} %",
    )
    yield from snapshot_rows(yellow)
    yield delayed_row(cyan, yellow)
    t = {k: int(v) for k, v in yellow.get("T", [{}])[-1].items()}
    raw = [int(r["rtr"]) for r in yellow.get("RAW", [])]
    decoded = [r["v"] for r in yellow.get("DEC", [])]
    yield (
        "12-rtr-no-decode",
        (raw.count(0), raw.count(1), decoded) == (1, 10, ["7"]),
        f"raw data={raw.count(0)} rtr={raw.count(1)}, decode publications={decoded}",
    )
    sent = max((int(r["sent"]) for r in cyan.get("HOOK", [])), default=0)
    x = {k: int(v) for k, v in purple.get("X", [{}])[-1].items()}
    yield (
        "12-hook-rejected-id",
        sent >= 40 and t.get("hook") == sent and x.get("rejected") == 0,
        f"sent={sent} hook={t.get('hook')} witnessed={x.get('rejected')}",
    )
    control = [r["ok"] for r in yellow.get("CTL", [])]
    got = (t.get("ot_calls"), t.get("ot_ok"), t.get("ot_refused"), x.get("off_task"))
    yield (
        "12-off-task-inject",
        got == (20, 0, 20, 0) and control == ["1"] and x.get("control") == 1,
        f"calls/accepted/counted/on_wire={got}, loop-task control witnessed={x.get('control')}",
    )
    yield (
        "12-ring-depth-48",
        t.get("seq_n", 0) >= 500 and t.get("gaps") == 0 and t.get("overflow") == 0,
        f"in-order frames={t.get('seq_n')} gaps={t.get('gaps')} overflow={t.get('overflow')}",
    )
    yield from filter_rows(yellow)
    boot = {(s.get("busoff1"), s.get("busoff2")) for s in yellow.get("S", [])}
    yield (
        "12-healthy-boot",
        boot == {("0", "0")},
        f"bus_off (can1, can2) seen={sorted(boot, key=str)}",
    )
    yield (
        "no-foreign-ids",
        x.get("other") == 0,
        f"unexpected IDs on segB={x.get('other')}",
    )


def capture(directory):
    import bench_lock
    from selftest import board_port, reset_all
    import verify

    bench_lock.require_held(*BOARDS)
    # Yellow reboots four times, and each may drop its USB console.
    verify.REOPEN_LIMIT = 40
    failed = reset_all(BOARDS)
    if failed:
        raise ValueError(f"reset failed for {', '.join(failed)}")
    logs = {}
    workers = [
        bench_lock.HardwareThread(
            target=verify.capture, args=(board_port(b), SECONDS, logs, b)
        )
        for b in BOARDS
    ]
    for worker in workers:
        worker.start()
    for worker in workers:
        worker.join()
    bench_lock.check_threads(workers)
    directory.mkdir(parents=True, exist_ok=True)
    for board in BOARDS:
        (directory / f"{board}.log").write_text(logs[board], encoding="utf-8")


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mode", choices=("capture", "grade"))
    parser.add_argument("directory", type=Path, help="log directory, outside the repo")
    args = parser.parse_args(argv)
    try:
        if args.mode == "capture":
            import bench_lock

            if status := bench_lock.cli_guard(capture)(args.directory):
                return status
        logs = {
            b: (args.directory / f"{b}.log").read_text(encoding="utf-8") for b in BOARDS
        }
        rows = list(verdicts(logs))
    except (OSError, ValueError, KeyError) as error:
        print(f"capture-files\tFAIL\t{error!r}")
        return 1
    for name, passed, evidence in rows:
        print(f"{name}\t{'PASS' if passed else 'FAIL'}\t{evidence}")
    return 0 if all(passed for _, passed, _ in rows) else 1


if __name__ == "__main__":
    sys.exit(main())

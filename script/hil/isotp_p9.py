#!/usr/bin/env python3
"""Grade F19 from Cyan and Yellow console logs, or capture a held diag bench."""

import argparse
from collections import defaultdict
from pathlib import Path
import re
import sys

ANSI = re.compile(r"\x1b\[[0-?]*[ -/]*[@-~]")
RECORDS = {
    "STEP": r"n=(\d+) t_ms=(\d+)",
    "FRAME": r"id=([0-9a-f]{3}) dlc=(\d) data=([0-9a-f]*) ide=([01]) rtr=([01]) t_ms=(\d+)",
    "INPUT": r"id=([0-9a-f]{3}) dlc=(\d) data=([0-9a-f]*) ok=([01]) t_ms=(\d+)",
    "SEEN": r"id=([0-9a-f]{3}) dlc=(\d) data=([0-9a-f]*) t_ms=(\d+)",
    "MSG": r"instance=(p9_normal|p9_extended) size=(\d+) data=([0-9a-f]+) t_ms=(\d+)",
    "ERROR": r"instance=(p9_normal|p9_extended) cause=(\d+) count=(\d+) t_ms=(\d+)",
    "CHECK": r"refused=(\d+) t_ms=(\d+)",
    "RESTORE": r"refused=(\d+) t_ms=(\d+)",
    "SEND": r"size=(\d+) refused=(\d+) t_ms=(\d+)",
    "COUNT": r"instance=(p9_normal|p9_extended) rx=(\d+) errors=(\d+) ignored=(\d+) tx=(\d+) refused=(\d+)",
    "READY": r"ok=([01]) t_ms=(\d+)",
    "DONE": r"drops=(\d+) t_ms=(\d+)",
}
# P9_03/P9_08 ISO-TP cases. The raw controls (step marker and optional restore)
# are checked separately from the transport stimuli.
STIMULI = (
    "a1021112 a1100d2122232425 b221eeee a121262728292a2b a1222c2d",
    "b2023132 b210083132333435 b221363738",
    "a110214142434445",
    "1008515253545556 21",
    "1008616263646566 21 216768",
    "a110087172737475 a121",
    "a110088182838485 a121 a121868788",
    "1008919293949596 f0 219798",
    "1008a1a2a3a4a5a6 21a7a8 f0",
    "1008b1b2b3b4b5b6 f0",
    "1008c1c2c3c4c5c6 02c7c8 f0",
    "a11021d1d2d3d4d5 f1 f0",
    "",
    "",
)
EXTENDED_STEPS = {1, 2, 3, 6, 7, 12}
CTS = ("660", "300100")
EXT_CTS = ("662", "c3300100")
NORMAL = "p9_normal"
EXTENDED = "p9_extended"
# Expected DUT frames, delivered payloads and numeric IsoTpError causes.
CASES = (
    ("P9-03-address-A", [EXT_CTS, EXT_CTS], ["1112", "2122232425262728292a2b2c2d"], []),
    ("P9-03-address-B", [], [], []),
    ("P9-03-overflow", [("662", "c3320000")], [], [4]),
    ("P9-08-empty-normal-timeout", [CTS], [], [2]),
    ("P9-08-empty-normal-recovery", [CTS], ["6162636465666768"], []),
    ("P9-08-empty-extended-timeout", [EXT_CTS], [], [2]),
    ("P9-08-empty-extended-recovery", [EXT_CTS], ["8182838485868788"], []),
    ("P9-08-retry-control", [CTS], ["9192939495969798"], []),
    ("P9-08-refused-complete", [], ["a1a2a3a4a5a6a7a8"], []),
    ("P9-08-refused-timeout", [], [], [2]),
    ("P9-08-refused-replace-SF", [], ["c7c8"], [9]),
    ("P9-08-overflow-retry-expires", [], [], [4]),
    ("P9-08-zero-TX-4096", [], [], []),
    ("P9-08-zero-TX-65537", [], [], []),
)


def parse(text, allowed):
    """Use board clocks for timing and accept console prefixes and ANSI color."""
    steps = defaultdict(lambda: defaultdict(list))
    order = []
    faults = []
    step = 0
    for line in ANSI.sub("", text).splitlines():
        if "__CAPTURE_ERROR__" in line:
            faults.append(line.strip())
        if line.rstrip().endswith("p9_extended: dropping expired flow control"):
            steps[step]["EXPIRED"].append(line.strip())
        _, marker, record = line.partition("P9 ")
        if not marker:
            continue
        kind, _, fields = record.strip().partition(" ")
        match = re.fullmatch(RECORDS.get(kind, r"(?!)"), fields)
        if kind not in allowed or match is None:
            faults.append(record.strip())
            continue
        values = match.groups()
        if kind in {"FRAME", "INPUT", "SEEN"} and 2 * int(values[1]) != len(values[2]):
            faults.append(record.strip())
            continue
        if kind == "STEP":
            step = int(values[0])
            order.append(step)
        if kind in {"INPUT", "SEEN"} and values[:2] == ("665", "1"):
            marker_step = int(values[2], 16)
            if 1 <= marker_step <= len(CASES) + 1:
                # The wire marker carries its own step number. Cyan logs SEEN
                # before STEP, while Yellow logs INPUT after STEP.
                step = marker_step
                steps[step][kind].insert(0, values)
                continue
        steps[step][kind].append(values)
        if kind in {"MSG", "ERROR"}:
            steps[step]["CALLBACK_ORDER"].append(kind)
    return steps, order, faults


def payloads(records):
    return [(can_id, data) for can_id, _, data, *_ in records]


def case_results(step, cyan, yellow):
    name, frames, messages, errors = CASES[step - 1]
    instance = EXTENDED if step in EXTENDED_STEPS else NORMAL
    incoming = [("665", f"{step:02x}")]
    incoming += [
        (
            "665" if data in {"f0", "f1"} else "663" if instance == EXTENDED else "661",
            data,
        )
        for data in STIMULI[step - 1].split()
    ]
    previous_errors = sum(
        len(case[3])
        for number, case in enumerate(CASES[: step - 1], 1)
        if (number in EXTENDED_STEPS) == (step in EXTENDED_STEPS)
    )
    expected = {
        "inputs": incoming,
        "frames": frames,
        "messages": [(instance, len(data) // 2, data) for data in messages],
        "errors": [
            (instance, cause, previous_errors + i) for i, cause in enumerate(errors, 1)
        ],
        "restore": [True] if 8 <= step <= 12 else [],
        "expired": int(step == 12),
        "send": [(4096 if step == 13 else 65537, 1)] if step in (13, 14) else [],
    }
    observed = {
        "inputs": payloads(cyan["SEEN"]),
        "frames": payloads(yellow["FRAME"]),
        "messages": [(tp, int(size), data) for tp, size, data, _ in cyan["MSG"]],
        "errors": [
            (tp, int(cause), int(count)) for tp, cause, count, _ in cyan["ERROR"]
        ],
        "restore": [int(refused) > 1 for refused, _ in cyan["RESTORE"]],
        "expired": len(cyan["EXPIRED"]),
        "send": [(int(size), int(refused)) for size, refused, _ in cyan["SEND"]],
    }
    observed |= {
        "queued": payloads(row for row in yellow["INPUT"] if row[3] == "1"),
        "standard_data": all(row[3:5] == ("0", "0") for row in yellow["FRAME"]),
    }
    expected |= {"queued": incoming, "standard_data": True}
    if step in (4, 6, 10):
        expected["timeout"] = "900..1150 ms after FF"
        ff = next(
            (row for row in cyan["SEEN"] if (row[0], row[2]) == incoming[1]),
            None,
        )
        callback = cyan["ERROR"]
        # Both timestamps come from Cyan: FF receive and N_Cr error callback.
        elapsed = int(callback[0][-1]) - int(ff[-1]) if ff and callback else None
        observed["timeout"] = (
            expected["timeout"]
            if elapsed is not None and 900 <= elapsed <= 1150
            else elapsed
        )
    if step == 8:
        expected["cts_in_restore_window"] = True
        restore = [int(row[-1]) for row in yellow["INPUT"] if row[2] == "f0"]
        cts = yellow["FRAME"]
        observed["cts_in_restore_window"] = bool(
            restore and cts and 0 <= int(cts[0][-1]) - restore[0] < 150
        )
    expected["stopped_retrying"] = [True] if step == 12 else []
    observed["stopped_retrying"] = [
        len(cyan["RESTORE"]) == 1 and refused == cyan["RESTORE"][0][0]
        for refused, _ in cyan["CHECK"]
    ]
    if step in (9, 10, 11, 12):
        expected["callback_before_restore"] = True
        before = cyan["MSG"] + cyan["ERROR"]
        restored = cyan["RESTORE"]
        observed["callback_before_restore"] = bool(
            restored
            and before
            and all(int(row[-1]) < int(restored[0][-1]) for row in before)
        )
    if name == "P9-08-refused-replace-SF":
        expected["callback_order"] = ["ERROR", "MSG"]
        observed["callback_order"] = cyan["CALLBACK_ORDER"]
    return name, expected, observed


def verdicts(cyan_text, yellow_text):
    cyan, cyan_order, cyan_faults = parse(
        cyan_text,
        {
            "READY",
            "STEP",
            "SEEN",
            "MSG",
            "ERROR",
            "RESTORE",
            "CHECK",
            "SEND",
            "COUNT",
            "DONE",
        },
    )
    yellow, yellow_order, yellow_faults = parse(
        yellow_text, {"STEP", "FRAME", "INPUT", "DONE"}
    )
    order = list(range(1, 16))
    yield (
        "capture-records",
        (order, order, []),
        (cyan_order, yellow_order, cyan_faults + yellow_faults),
    )
    yield (
        "ready-beacon",
        (["1"], [("664", "1", "90", "0", "0")], []),
        (
            [row[0] for row in cyan[0].pop("READY", [])],
            [row[:-1] for row in yellow[0].pop("FRAME", [])],
            sorted(set(cyan[0]) | set(yellow[0])),
        ),
    )
    for step in range(1, 15):
        yield case_results(step, cyan[step], yellow[step])
    expected_counts = [
        (NORMAL, "4", "3", "2", "0", "2"),
        (EXTENDED, "3", "3", "6", "0", "0"),
    ]
    yield (
        "final-counters",
        expected_counts,
        cyan[15].pop("COUNT", []),
    )
    yield (
        "capture-end",
        (["0"], ["0"], [("665", "0f")], [("665", "0f")], []),
        (
            [row[0] for row in cyan[15].pop("DONE", [])],
            [row[0] for row in yellow[15].pop("DONE", [])],
            payloads(cyan[15].pop("SEEN", [])),
            payloads(row for row in yellow[15].pop("INPUT", []) if row[3] == "1"),
            sorted((set(cyan[15]) | set(yellow[15])) - {"STEP"}),
        ),
    )
    misplaced = [
        (board, step, kind)
        for board, records in (("cyan", cyan), ("yellow", yellow))
        for step in range(1, 15)
        for kind in {"COUNT", "DONE", "READY"} & records[step].keys()
    ]
    yield "markers-in-scope", [], sorted(misplaced)


def capture_logs(cyan_path, yellow_path):
    """Use the bench's MAC selection, owned reset and existing serial reader."""
    import bench_lock
    from selftest import board_port, reset_all
    from verify import capture

    boards = ("yellow", "cyan")
    bench_lock.require_held(*boards)
    failed = reset_all(boards)
    if failed:
        raise ValueError(f"reset failed for {', '.join(failed)}")
    logs = {}
    workers = [
        bench_lock.HardwareThread(
            target=capture, args=(board_port(board), 55, logs, board)
        )
        for board in boards
    ]
    for worker in workers:
        worker.start()
    for worker in workers:
        worker.join()
    bench_lock.check_threads(workers)
    cyan_path.write_text(logs["cyan"], encoding="utf-8")
    yellow_path.write_text(logs["yellow"], encoding="utf-8")


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("cyan", type=Path)
    parser.add_argument("yellow", type=Path)
    parser.add_argument(
        "--capture",
        action="store_true",
        help="reset owned boards and save consoles before grading",
    )
    args = parser.parse_args(argv)
    try:
        if args.cyan.resolve() == args.yellow.resolve():
            raise ValueError("use separate Cyan and Yellow paths")
        if args.capture:
            import bench_lock

            status = bench_lock.cli_guard(capture_logs)(args.cyan, args.yellow)
            if status:
                return status
        rows = list(
            verdicts(
                *(path.read_text(encoding="utf-8") for path in (args.cyan, args.yellow))
            )
        )
    except (OSError, ValueError) as error:
        print(f"capture-files\texpected=two readable logs\tobserved={error}\tFAIL")
        return 1
    print("id\texpected\tobserved\tverdict")
    for name, expected, observed in rows:
        result = "PASS" if expected == observed else "FAIL"
        print(f"{name}\t{expected}\t{observed}\t{result}")
    return int(any(expected != observed for _, expected, observed in rows))


if __name__ == "__main__":
    sys.exit(main())

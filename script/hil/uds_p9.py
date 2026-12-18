#!/usr/bin/env python3
"""Build fictional catalog variants, capture a held UDS bench, or grade its logs."""

import argparse
from collections import Counter
import csv
from dataclasses import dataclass, replace
from pathlib import Path
import re
import struct

FIXTURES = Path(__file__).resolve().parents[2] / "tests/uds/fixtures"
VARIANTS = ("mini", "unsafe", "missing", "forged", "multi")
VOLTAGE = "220101"
STATE = "22d000"
TEMPERATURE = "220102"
CELLS = "220208"
FC = "300164" + "ff" * 5
P2 = 150
P2_STAR = 2000
NOT_READY = "catalog or ECU unavailable; request refused, no transmission"
UNSAFE = "group is not SAFE_READ; request refused, no transmission"
RAW_LENGTH = "raw request outside 1..32 bytes; request refused, no transmission"
RAW_CAPACITY = (
    "raw request exceeds isotp max_message_size; request refused, no transmission"
)
TIMEOUT = "response timeout (on demand)"

# Require exact fields so a truncated line cannot establish an empty or clean window.
FIELDS = {
    "READY": "ok rail crc t_ms",
    "STEP": "n t_ms",
    "COUNT": "n ready tx ok timeout nrc suspended foreign short partial uncovered unmatched last t_ms",
    "DONE": "drops t_ms",
    "ERROR": "n nrc t_ms what",
    "LATER": "n nrc t_ms what",
    "VALUE": "n nrc valid value t_ms what",
    "WARN": "n set t_ms",
    "VECTOR": "n ok wire bits t_ms",
    "SEEN": "n id data ide rtr t_ms",
    "INPUT": "n ok data t_ms",
}
HEX = {"id": 3, "crc": 8, "bits": 16, "wire": 16}
CYAN = {"READY", "STEP", "COUNT", "DONE", "ERROR", "LATER", "VALUE", "WARN", "VECTOR"}
YELLOW = {"STEP", "DONE", "SEEN", "INPUT"}
ANSI = re.compile(r"\x1b\[[0-9;]*m")


def catalog_blobs():
    """Use the production writer, including its CRC, with three deliberate changes."""
    # uds_catalog loads the portable catalog module without ESPHome.
    import sys

    sys.path.insert(0, str(FIXTURES.parents[2] / "script"))
    try:
        from uds_catalog import catalog
    finally:
        sys.path.pop(0)

    mini = (FIXTURES / "mini.dcat").read_bytes()
    source = catalog.read_catalog(mini)
    (ecu,) = source.ecus

    class ChangedSafetyFlag(catalog.Group):
        @property
        def flags(self):
            return super().flags ^ catalog.GROUP_FLAG_SAFE_READ

    def change_flag(name):
        groups = tuple(
            ChangedSafetyFlag(**vars(group)) if group.name == name else group
            for group in ecu.groups
        )
        return catalog.write_catalog(
            replace(source, ecus=(replace(ecu, groups=groups),))
        )

    return {
        "mini": mini,
        "unsafe": change_flag("DT_Mini_Voltage"),
        "missing": catalog.write_catalog(
            replace(source, ecus=(replace(ecu, name="MINI_RENAMED"),))
        ),
        "forged": change_flag("RT_Mini_Routine_Start"),
        "multi": (FIXTURES / "mini-multi.dcat").read_bytes(),
    }


def catalog_crcs():
    return {
        name: struct.unpack_from("<I", blob, 16)[0]
        for name, blob in catalog_blobs().items()
    }


@dataclass
class Record:
    kind: str
    fields: dict

    def __getitem__(self, field):
        return self.fields[field]


def parse(log, kinds):
    records = []
    step = 0
    last_time = 0
    for line in ANSI.sub("", log).splitlines():
        # A half-captured boot line is irrelevant. Every U13 record is required
        # to have a known shape and local order once its marker is visible.
        _, marker, raw = line.partition("U13 ")
        if not marker:
            continue
        kind, _, body = raw.partition(" ")
        if kind not in kinds:
            raise ValueError(f"unexpected record {raw}")
        fields = {}
        for key in FIELDS[kind].split():
            prefix = f"{key}="
            if not body.startswith(prefix):
                raise ValueError(f"missing {key} in {raw}")
            value, _, rest = body[len(prefix) :].partition(" ")
            body = rest
            if key == "what":
                value = value + (" " + rest if rest else "")
                body = ""
                if not value:
                    raise ValueError(f"empty reason or field name in {raw}")
            elif key in HEX:
                if not re.fullmatch(rf"[0-9a-f]{{{HEX[key]}}}", value):
                    raise ValueError(f"invalid {key} in {raw}")
                value = int(value, 16)
            elif key == "data":
                if not re.fullmatch(r"(?:[0-9a-f]{2}){0,8}", value):
                    raise ValueError(f"invalid CAN data in {raw}")
            elif key == "value":
                value = float(value)
            else:
                if not value.isascii() or not value.isdecimal():
                    raise ValueError(f"invalid {key} in {raw}")
                value = int(value)
            fields[key] = value
        if body or fields["t_ms"] < last_time:
            raise ValueError(f"malformed or out-of-order record {raw}")
        last_time = fields["t_ms"]
        if kind == "STEP":
            step += 1
        if fields.get("n", step) != step:
            raise ValueError(f"record outside its step {raw}")
        records.append(Record(kind, fields))
    return records


def sf(payload):
    return f"{len(payload) // 2:02x}" + payload + "ff" * (7 - len(payload) // 2)


class Run:
    def __init__(self, cyan, yellow):
        self.cyan = parse(cyan, CYAN)
        self.yellow = parse(yellow, YELLOW)

    @staticmethod
    def select(records, kind, n=None):
        return [
            row for row in records if row.kind == kind and (n is None or row["n"] == n)
        ]

    def c(self, kind, n=None):
        return self.select(self.cyan, kind, n)

    def y(self, kind, n=None):
        return self.select(self.yellow, kind, n)

    def frames(self, step):
        return [r["data"] for r in self.y("SEEN", step)]

    def errors(self, step):
        return [(r["nrc"], r["what"]) for r in self.c("ERROR", step)]

    def valid(self, step, name):
        return [
            r for r in self.c("VALUE", step) if r["what"] == name and r["valid"] == 1
        ]

    def count(self, step, metric):
        return self.c("COUNT", step)[0][metric]

    def delta(self, step, metric):
        return self.count(step, metric) - self.count(step - 1, metric)

    def time(self, step, row, yellow=False):
        start = (self.y if yellow else self.c)("STEP", step)[0]["t_ms"]
        return row["t_ms"] - start

    def integrity(self, crc):
        expected = list(range(1, 25))
        if any(
            [r["n"] for r in self.select(side, "STEP")] != expected
            for side in (self.cyan, self.yellow)
        ):
            return False, "missing or repeated steps"
        if [r["n"] for r in self.c("COUNT")] != list(range(24)):
            return False, "missing or repeated snapshots"
        ready = self.c("READY")
        if len(ready) != 1 or any(
            ready[0][key] != value
            for key, value in {"crc": crc, "rail": 1, "ok": 1}.items()
        ):
            return False, "missing rail/start proof or wrong flashed catalog"
        if self.frames(0) != ["f900"] or self.frames(24):
            return False, "unexpected tester traffic outside steps"
        for side in (self.cyan, self.yellow):
            done = self.select(side, "DONE")
            if len(done) != 1 or done[0]["drops"] != 0 or side[-1] != done[0]:
                return False, "missing clean end marker or traffic after DONE"
        for metric in (
            "tx",
            "ok",
            "timeout",
            "nrc",
            "suspended",
            "foreign",
            "short",
            "partial",
            "unmatched",
        ):
            values = [self.count(n, metric) for n in range(24)]
            if values != sorted(values):
                return False, f"{metric} counter decreased"
        if any((r["id"], r["ide"], r["rtr"]) != (0x7E7, 0, 0) for r in self.y("SEEN")):
            return False, "unexpected standard data frame ID/flags"
        for n in expected:
            inputs = self.y("INPUT", n)
            if (
                not inputs
                or inputs[0]["data"] != f"f9{n:02x}"
                or any(r["ok"] != 1 for r in inputs)
            ):
                return False, f"step {n} missing a successful stimulus marker"
        return True, f"24 steps, clean end markers, rail OK, catalog CRC {crc:08x}"


def healthy_poll(run):
    times = {
        payload: [r["t_ms"] for r in run.y("SEEN", 1) if r["data"] == sf(payload)]
        for payload in (VOLTAGE, STATE)
    }
    gaps = {
        p: [b - a for a, b in zip(t, t[1:], strict=False)] for p, t in times.items()
    }
    packets = sum(map(len, times.values()))
    return (
        all(len(t) >= 4 for t in times.values())
        and all(370 <= gap <= 430 for group in gaps.values() for gap in group)
        and len(run.frames(1)) == packets == run.delta(1, "ok") == run.delta(1, "tx")
        and not run.errors(1),
        f"poll gaps {gaps}, frames={len(run.frames(1))}, accepted={run.delta(1, 'ok')}",
    )


def action(run, step, payload, field=None, controls=0):
    frames = run.frames(step)
    accepted = run.delta(step, "ok")
    value = run.valid(step, field) if field is not None else run.c("VALUE", step)
    valid = (
        len(value) == 1 and value[0]["value"] == 7 if field is not None else not value
    )
    label = f"valid {field}" if field is not None else "VALUE records"
    return (
        frames == [sf(payload), *([FC] * controls)]
        and accepted == run.delta(step, "tx") == 1
        and not run.errors(step)
        and valid,
        f"frames={frames}, accepted={accepted}, {label}={len(value)}",
    )


def oversize(run, step, reason):
    frames, errors = run.frames(step), run.errors(step)
    return (
        not frames and run.delta(step, "tx") == 0 and errors == [(0, reason)],
        f"frames={frames}, tx delta={run.delta(step, 'tx')}, errors={errors}",
    )


def busy(run):
    times = [r["t_ms"] for r in run.y("SEEN", 2) if r["data"] == sf(VOLTAGE)]
    gaps = [b - a for a, b in zip(times, times[1:], strict=False)]
    errors = run.errors(2)
    return (
        len(gaps) >= 2
        and 790 <= gaps[0] <= 850
        and all(370 <= gap <= 430 for gap in gaps[1:])
        and errors == [(0x21, "negative response")]
        and bool(run.valid(2, "DT_Mini_Voltage_Maximum_Cell"))
        and run.delta(2, "nrc") == 1
        and run.delta(2, "suspended") == 0,
        f"voltage gaps={gaps}, errors={errors}",
    )


def unsupported(run):
    frames = Counter(run.frames(3))
    errors = run.errors(3)
    return (
        frames[sf(VOLTAGE)] == 1
        and frames[sf(STATE)] >= 4
        and sum(frames.values()) == frames[sf(STATE)] + 1
        and len(run.valid(3, "PRES_Mini_State")) >= 3
        and run.delta(3, "suspended") == run.delta(3, "nrc") == 1
        and errors == [(0x31, "group unsupported")],
        f"poll frames={dict(frames)}, suspended delta={run.delta(3, 'suspended')}, errors={errors}",
    )


def delayed(run):
    first = run.c("ERROR", 2) + run.c("ERROR", 3)
    later = run.c("LATER")
    return (
        len(first) == len(later) == 2
        and first[1]["t_ms"] < later[0]["t_ms"]
        and [row["what"] for row in first] == ["negative response", "group unsupported"]
        and all(
            (a["nrc"], a["what"]) == (b["nrc"], b["what"])
            and 3190 <= b["t_ms"] - a["t_ms"] <= 3260
            for a, b in zip(first, later, strict=False)
        ),
        f"before={[r.fields for r in first]}, after={[r.fields for r in later]}",
    )


def p2_from_sent(run):
    step = 11
    frames = run.y("SEEN", step)
    data = run.frames(step)
    expected = ["101b" + "22" * 6] + [f"2{i}" + "22" * 7 for i in range(1, 4)]
    errors = run.c("ERROR", step)
    offsets = [run.time(step, r, yellow=True) for r in frames]
    after = (
        run.time(step, errors[0]) - offsets[-1] if offsets and len(errors) == 1 else -1
    )
    return (
        data == expected
        and offsets[-1] - offsets[0] > P2
        and all(
            95 <= b - a <= 135 for a, b in zip(offsets[1:], offsets[2:], strict=False)
        )
        and P2 - 12 <= after <= P2 + 35
        and run.errors(step) == [(0, TIMEOUT)]
        and run.delta(step, "timeout") == run.delta(step, "tx") == 1
        and run.delta(step, "ok") == 0,
        f"request frame offsets={offsets}, timeout after final CF={after} ms, errors={run.errors(step)}",
    )


SLOW = ["10186202080f000f", "21100f200f300000", "2200000000000000", "2300000000"]
PENDING = [
    "037f2278",
    "037f2278",
    "1018620209000000",
    "2100000000000000",
    "2200000000000000",
    "2300000000",
    "100b6202080f000f",
    "21100f200f30",
]


def paced(run, step, pending=False):
    inputs = run.y("INPUT", step)[1:]
    frames = run.y("SEEN", step)
    data = [r["data"] for r in inputs]
    first = 2 if pending else 0
    times = [r["t_ms"] for r in inputs]
    offsets = [t - frames[0]["t_ms"] for t in times] if frames else []
    return (
        run.frames(step) == [sf(CELLS), *([FC] * (4 if pending else 3))]
        and data == (PENDING if pending else SLOW)
        and all(
            times[i] <= frames[i - first + 1]["t_ms"] <= times[i + 1]
            and 100 <= times[i + 1] - times[i] <= 145
            for i in range(first, first + 3)
        )
        and times[first + 3] - times[first] > P2
        and (
            P2 < times[1] - times[0] < P2_STAR
            and times[6] - times[5] > P2
            and times[6] <= frames[4]["t_ms"] <= times[7]
            and 100 <= times[7] - times[6] <= 145
            and times[-1] - times[1] < P2_STAR
            and run.delta(step, "foreign") == 1
            and run.delta(step, "nrc") == 2
            if pending
            else 0 < offsets[0] < P2 and run.delta(step, "nrc") == 0
        )
        and not run.errors(step)
        and run.delta(step, "timeout") == 0
        and run.delta(step, "ok") == run.delta(step, "tx") == 1,
        (
            f"stimulus offsets={offsets}, frames={run.frames(step)}, "
            f"accepted={run.delta(step, 'ok')}, pending={run.delta(step, 'nrc')}, foreign={run.delta(step, 'foreign')}"
        ),
    )


def warning(run):
    timeout = run.c("ERROR", 14)
    recovered = run.valid(15, "DT_Mini_Temperature_Maximum")
    edges = run.c("WARN", 14) + run.c("WARN", 15)
    return (
        run.frames(14) == [sf(TEMPERATURE)]
        and run.delta(14, "timeout") == 1
        and run.delta(14, "ok") == 0
        and run.errors(14) == [(0, TIMEOUT)]
        and [(r["n"], r["set"]) for r in edges] == [(14, 1), (15, 0)]
        and 0 <= edges[0]["t_ms"] - timeout[0]["t_ms"] <= 40
        and action(run, 15, TEMPERATURE, "DT_Mini_Temperature_Maximum", controls=1)[0]
        and abs(edges[1]["t_ms"] - recovered[0]["t_ms"]) <= 40,
        (
            f"warning edges={[r.fields for r in edges]}, silence errors={run.errors(14)}, "
            f"recovery accepted={run.delta(15, 'ok')}"
        ),
    )


def vectors(run):
    observed = []
    passed = True
    with (FIXTURES / "mini-64-vectors.csv").open(newline="", encoding="utf-8") as file:
        for index, (name, _, wire, expected) in enumerate(csv.reader(file)):
            step = 16 + index
            records = run.c("VECTOR", step)
            bits = int(expected) % (1 << 64)
            valid = (
                len(records) == 1
                and records[0]["ok"] == 1
                and records[0]["bits"] == bits
                and records[0]["wire"] == int(wire, 16)
                and action(run, step, f"22f2{index:02x}", controls=1)[0]
            )
            passed &= valid
            observed.append(
                f"{name}={records[0]['bits']:016x}" if records else f"{name}=missing"
            )
    return passed, ", ".join(observed)


def unsafe_poll(run):
    frames = run.frames(1)
    read = run.frames(23)
    return (
        len(frames) >= 4
        and set(frames) == {sf(STATE)}
        and run.errors(1) == [(0, UNSAFE)]
        and run.delta(1, "suspended") == 1
        and run.delta(1, "ok") == len(frames) == run.delta(1, "tx")
        and not read
        and run.delta(23, "tx") == 0,
        f"poll frames={frames}, errors={run.errors(1)}, on-demand frames={read}",
    )


def inert_catalog(run):
    frames = run.y("SEEN")[1:]
    expected_steps = {5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, *range(16, 24)}
    errors = run.c("ERROR")
    return (
        not frames
        and all(
            run.count(n, metric) == 0
            for n in range(24)
            for metric in ("tx", "ok", "ready")
        )
        and Counter(row["n"] for row in errors) == Counter(expected_steps)
        and all((row["nrc"], row["what"]) == (0, NOT_READY) for row in errors),
        (
            f"post-handshake frames={len(frames)}, ready={run.count(23, 'ready')}, "
            f"refusal steps={[row['n'] for row in errors]}"
        ),
    )


def multi_ecu(run):
    ok, evidence = healthy_poll(run)
    demand, extra = action(
        run, 5, TEMPERATURE, "DT_Mini_Temperature_Maximum", controls=1
    )
    return ok and demand and run.count(5, "ready") == 1, f"{evidence}; {extra}"


CHECKS = (
    ("P9-09a", "unsafe", unsafe_poll),
    ("P9-09b", "missing", inert_catalog),
    ("P9-09-cadence", "mini", healthy_poll),
    (
        "P9-09-read",
        "mini",
        lambda r: action(r, 5, TEMPERATURE, "DT_Mini_Temperature_Maximum", controls=1),
    ),
    ("P9-09e", "forged", inert_catalog),
    ("P9-09-multi", "multi", multi_ecu),
    ("P9-14-execute", "mini", lambda r: action(r, 6, "31010300")),
    ("P9-14-raw-static", "mini", lambda r: action(r, 7, "22f190")),
    ("P9-14-raw-template", "mini", lambda r: action(r, 8, "22f18c")),
    ("P9-14-raw-33", "mini", lambda r: oversize(r, 9, RAW_LENGTH)),
    ("P9-14-raw-29", "mini", lambda r: oversize(r, 10, RAW_CAPACITY)),
    ("P9-14-busy", "mini", busy),
    ("P9-14-unsupported", "mini", unsupported),
    ("P9-14-delay", "mini", delayed),
    ("P9-14-P2-from-sent", "mini", p2_from_sent),
    ("P9-14-P2-slide", "mini", lambda r: paced(r, 12)),
    ("P9-14-P2-star", "mini", lambda r: paced(r, 13, pending=True)),
    ("P9-14-warning", "mini", warning),
    ("P9-14-64-bit", "mini", vectors),
)


def verdicts(captures):
    """Grade text pairs keyed by catalog CRC. Every required capture must be clean."""
    runs = {}
    failures = {}
    crcs = catalog_crcs()
    by_crc = {crc: name for name, crc in crcs.items()}
    for label, cyan, yellow in captures:
        try:
            run = Run(cyan, yellow)
            ready = run.c("READY")
            if len(ready) != 1 or ready[0]["crc"] not in by_crc:
                raise ValueError("missing READY or unexpected catalog CRC")
            variant = by_crc[ready[0]["crc"]]
            if variant in runs or variant in failures:
                failures[variant] = "duplicate capture for catalog"
                continue
            ok, evidence = run.integrity(crcs[variant])
            if ok:
                runs[variant] = run
            else:
                failures[variant] = evidence
        except ValueError as error:
            failures[f"capture {label}"] = str(error)

    for variant in VARIANTS:
        yield (
            f"capture-{variant}",
            variant in runs and variant not in failures,
            failures.get(
                variant,
                f"valid catalog CRC {crcs[variant]:08x}"
                if variant in runs
                else "capture missing",
            ),
        )
    for key, error in failures.items():
        if key not in VARIANTS:
            yield key, False, error
    for row, variant, check in CHECKS:
        if variant not in runs or variant in failures:
            yield row, False, f"requires a clean {variant} capture"
        else:
            passed, evidence = check(runs[variant])
            yield row, passed, evidence


def capture(directory):
    import bench_lock
    from selftest import board_port, reset_all
    from verify import capture as capture_serial

    # Stop any previous tester run before bringing up the new responder window.
    boards = ("cyan", "yellow")
    bench_lock.require_held(*boards)
    failed = reset_all(boards)
    if failed:
        raise ValueError(f"reset failed for {', '.join(failed)}")
    logs = {}
    workers = [
        bench_lock.HardwareThread(
            target=capture_serial, args=(board_port(board), 45, logs, board)
        )
        for board in boards
    ]
    for worker in workers:
        worker.start()
    for worker in workers:
        worker.join()
    bench_lock.check_threads(workers)
    directory.mkdir(parents=True, exist_ok=True)
    for board in boards:
        (directory / f"{board}.log").write_text(logs[board], encoding="utf-8")


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_subparsers(dest="mode", required=True)
    build = mode.add_parser("catalogs", help="generate the fictional .dcat variants")
    build.add_argument("directory", type=Path)
    record = mode.add_parser("capture", help="reset and record both held boards")
    record.add_argument("directory", type=Path)
    grade = mode.add_parser("grade", help="grade all five catalog runs together")
    grade.add_argument("directories", type=Path, nargs="+")
    args = parser.parse_args(argv)
    try:
        if args.mode == "catalogs":
            args.directory.mkdir(parents=True, exist_ok=True)
            for name, data in catalog_blobs().items():
                (args.directory / f"{name}.dcat").write_bytes(data)
            return 0
        if args.mode == "capture":
            from bench_lock import cli_guard

            return cli_guard(capture)(args.directory) or 0
        captures, rows = [], []
        for directory in args.directories:
            try:
                cyan = (directory / "cyan.log").read_text(encoding="utf-8")
                yellow = (directory / "yellow.log").read_text(encoding="utf-8")
            except (OSError, UnicodeError) as error:
                rows.append((f"capture {directory}", False, str(error)))
            else:
                captures.append((str(directory), cyan, yellow))
        rows.extend(verdicts(captures))
        for row, passed, evidence in rows:
            print(f"{row}\t{'PASS' if passed else 'FAIL'}\t{evidence}")
        return 0 if all(passed for _, passed, _ in rows) else 1
    except (OSError, ValueError, KeyError) as error:
        print(f"capture-files\tFAIL\t{error}")
        return 1


if __name__ == "__main__":
    raise SystemExit(main())

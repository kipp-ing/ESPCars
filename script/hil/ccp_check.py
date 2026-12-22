#!/usr/bin/env python3
"""Capture the held CCP master/slave bench pair (#142, #322), or grade its logs."""

import argparse
from pathlib import Path
import re

ANSI = re.compile(r"\x1b\[[0-9;]*m")
STEPS = list(range(1, 13))

# CROs as the slave sees them, without the counter byte.
CONNECT = "01175a00000000"
READ = [CONNECT, "020000" + "00dec000"] + [f"04{n:02x}0000000000" for n in (5, 5, 2)]
SETUP = [
    "140000f2060000",  # GET_DAQ_SIZE list 0, DTO ID 0x6F2
    "15000000000000",
    "16030040dec000",  # anchor first
    "16020050dec000",
    "16010060dec000",
    "0c820000000000",
    "06010000000a00",
]
STOP = "08000000000000"
STATUS = "0c000000000000"
DAQ = SETUP + [STOP, STATUS]
CAL_PAGE = "11000000000000"
READ_DATA = "".join(f"{(7 * i + 3) & 0xFF:02x}" for i in range(12))
VALUES = "333aa3"
# on_response hands over all 5 CRM data bytes: the last UPLOAD 2 brings 3 padding bytes.
READ_REPLIES = READ_DATA + "000000"

HOST_PROVEN = (
    (
        "undeclared DTO ID refused before any CRO",
        "ccp_runtime_undeclared_daq_id_refuses_before_tx_and_write_gate_stays_closed",
    ),
    (
        "refused initial and continuation send",
        (
            "ccp_s3_gate_order_and_inject_refusal_counter, "
            "ccp_runtime_read_continuation_refusal_completes_once_and_reenters"
        ),
    ),
    ("concurrent connect callbacks", "ccp_b2_connect_busy_preserves_first_callback"),
    (
        "negative-reply warning and recovery",
        "ccp_b2_negative_response_warns_without_callback_and_recovers",
    ),
    (
        "257-byte action incl. lambda, zero TX",
        "ccp_b2_payload_actions_reject_before_narrowing",
    ),
    (
        "payload bytes at the boundaries",
        "ccp_b2_payload_boundaries_preserve_write_gate_and_wire_bytes",
    ),
)


class Log:
    """CCPC records of one console, plus every line by the step it was printed in."""

    def __init__(self, text):
        self.records = []
        self.lines = {}
        step = 0
        for line in ANSI.sub("", text).splitlines():
            _, marker, raw = line.partition("CCPC ")
            if marker:
                kind, _, body = raw.partition(" ")
                fields = dict(re.findall(r"(\w+)=(\S+)", body))
                self.records.append((kind, fields))
                if kind == "STEP":
                    step = int(fields["n"])
            self.lines.setdefault(step, []).append(line)

    def get(self, kind, n=None):
        return [
            f
            for k, f in self.records
            if k == kind and (n is None or f.get("n") == str(n))
        ]

    def one(self, kind, n=None):
        rows = self.get(kind, n)
        if len(rows) != 1:
            raise ValueError(f"expected one {kind} n={n}, got {len(rows)}")
        return rows[0]

    def count(self, step, needle):
        return sum(needle in line for line in self.lines.get(step, []))


class Run:
    def __init__(self, cyan, yellow):
        self.cyan, self.yellow = Log(cyan), Log(yellow)

    def cros(self, step):
        return [r["data"][:2] + r["data"][4:] for r in self.yellow.get("CRO", step)]

    def counter(self, row):
        return int(row["data"][2:4], 16)

    def integrity(self):
        ready = self.cyan.one("READY")
        ok = (
            ready["clean"] == ready["rail"] == "1"
            and ready["foreign"] == "0"
            and int(ready["listen_ms"]) >= 5000
        )
        for side in (self.cyan, self.yellow):
            done = side.one("DONE")
            ok = ok and done == {"drops": "0", "foreign": "0"}
            ok = ok and [int(r["n"]) for r in side.get("STEP")] == STEPS
            ok = ok and not side.get("FOREIGN") and not side.get("FAULT")
        ok = ok and not self.yellow.get("CRO", 0)
        return ok, (
            f"listen {ready['listen_ms']} ms, foreign={ready['foreign']}, "
            f"rail={ready['rail']}, drops/foreign at end "
            f"{self.cyan.one('DONE')}/{self.yellow.one('DONE')}"
        )

    def daq(self, step):
        """One DAQ read: (result, wire CROs, cleanup-failed lines)."""
        return (
            self.cyan.one("DAQ", step),
            self.cros(step),
            self.cyan.count(step, "DAQ cleanup failed"),
        )

    def healthy(self, step):
        result, cros, failed = self.daq(step)
        slave = self.yellow.one("SLAVE", step)
        ok = (
            cros == DAQ
            and result["ok"] == "1"
            and result["anchor"] == result["frames"] == "5"
            and result["values"] == VALUES
            and result["warn"] == "0"
            and failed == 0
            and slave["streaming"] == "0"
        )
        return ok, (
            f"ok={result['ok']} frames={result['frames']} anchor={result['anchor']} "
            f"values={result['values']} warn={result['warn']} CROs={len(cros)}"
        )

    def read(self):
        row = self.cyan.one("READ", 1)
        cros = self.cros(1)
        ok = (
            cros == READ
            and row["data"] == READ_REPLIES
            and row["connected"] == "1"
            and row["warn"] == "0"
        )
        return ok, f"data={row['data']} connected={row['connected']} CROs={len(cros)}"

    def negative(self, step, what, recovery):
        result, cros, failed = self.daq(step)
        named = self.cyan.count(step, f"cleanup failed at teardown {what}")
        again, evidence = self.healthy(recovery)
        ok = (
            cros == DAQ
            and result["ok"] == "0"
            and result["warn"] == "1"
            and failed == named == 1
            and again
        )
        return ok, (
            f"ok={result['ok']} warn={result['warn']} cleanup-failed lines={failed} "
            f"(at {what}: {named}), next read: {evidence}"
        )

    def lost_stop(self):
        """#322-1 as it behaves today: one stop, no resend, the ECU keeps streaming."""
        result, cros, failed = self.daq(7)
        stops = [r for r in self.yellow.get("CRO", 7) if r["data"].startswith("08")]
        slave = self.yellow.one("SLAVE", 7)
        after = int(slave["dtos"]) - int(stops[0]["dtos"]) if stops else 0
        again, _ = self.healthy(8)
        ok = (
            cros == DAQ
            and len(stops) == 1
            and slave["streaming"] == "1"
            and after >= 20
            and result["ok"] == "0"
            and result["warn"] == "1"
            and failed == 1
            and again
        )
        return ok, (
            f"stop CROs={len(stops)}, SET_S_STATUS(0) sent after the timeout="
            f"{cros[-1:] == [STATUS]}, DTOs after the lost stop={after}, "
            f"streaming={slave['streaming']}, ok={result['ok']}, next read ok={again}"
        )

    def refused_stop(self):
        """#322-4: one WARNING and one counter value per loop pass while refused."""
        result, cros, failed = self.daq(9)
        rows = self.yellow.get("CRO", 9)
        warns = self.cyan.count(9, "command 0x08 refused: CAN port cannot transmit")
        other = self.cyan.count(9, "refused: CAN port cannot transmit") - warns
        deferred = self.cyan.count(9, "teardown START_STOP_ALL deferred: send refused")
        used = None
        if cros == DAQ:
            used = (self.counter(rows[7]) - self.counter(rows[6]) - 1) % 256
        ok = (
            warns >= 10
            and other == 0
            and deferred == 1
            and used == warns % 256
            and result["ok"] == "0"  # ended by collect_timeout, not by the sample count
            and failed == 0
            and self.cyan.one("END", 9)["warn"] == "0"
        )
        return ok, (
            f"refusal WARNINGs={warns}, counter values used (mod 256)={used}, "
            f"deferred lines={deferred}, stop sent afterwards={STOP in cros}, "
            f"ok={result['ok']}"
        )

    def writes_off(self):
        warns = [
            self.cyan.count(10, f"write command 0x{cmd} refused")
            for cmd in ("11", "0C")
        ]
        cros = self.cros(10)
        before, after = self.yellow.get("CRO", 9), self.yellow.get("CRO", 11)
        unused = bool(before and after) and (
            self.counter(after[0]) == (self.counter(before[-1]) + 1) % 256
        )
        return warns == [1, 2] and not cros and unused, (
            f"refusal lines select_cal_page={warns[0]} SET_S_STATUS(STORE, RESUME)="
            f"{warns[1]}, CROs on the wire={len(cros)}, counter untouched={unused}"
        )

    def writes_on(self):
        cros = self.cros(11)
        replies = [r for r in self.cyan.get("RSP", 11) if r["cmd"] == "11"]
        ok = cros == [CAL_PAGE] and [r["rc"] for r in replies] == ["0"]
        return ok, f"CROs={cros}, positive replies={len(replies)}"


CHECKS = (
    ("listen-gate", Run.integrity),
    ("P9-03 configured read", Run.read),
    ("P9-03 DAQ read, templated DTO ID", lambda r: r.healthy(2)),
    ("P9-03 failed stop reply", lambda r: r.negative(3, "START_STOP_ALL", 4)),
    ("P9-03 failed status reply", lambda r: r.negative(5, "SET_S_STATUS", 6)),
    ("#322-1 reproduced", Run.lost_stop),
    ("#322-4 reproduced", Run.refused_stop),
    ("P9-15 allow_write false", Run.writes_off),
    ("P9-15 allow_write true", Run.writes_on),
)


def verdicts(cyan, yellow):
    run = Run(cyan, yellow)
    clean = False
    for row, check in CHECKS:
        try:
            passed, evidence = check(run)
        except (ValueError, KeyError, IndexError) as error:
            passed, evidence = False, f"incomplete capture: {error!r}"
        if row == "listen-gate":
            clean = passed
        elif not clean:
            passed, evidence = False, f"no clean run; {evidence}"
        yield row, "PASS" if passed else "FAIL", evidence
    for row, test in HOST_PROVEN:
        yield row, "SKIP", f"host test {test}"


def capture(directory):
    import bench_lock
    from selftest import board_port, reset_all
    from verify import capture as capture_serial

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
    parser.add_argument("mode", choices=("capture", "grade"))
    parser.add_argument("directory", type=Path)
    args = parser.parse_args(argv)
    try:
        if args.mode == "capture":
            from bench_lock import cli_guard

            return cli_guard(capture)(args.directory) or 0
        logs = [
            (args.directory / f"{board}.log").read_text(encoding="utf-8")
            for board in ("cyan", "yellow")
        ]
        rows = list(verdicts(*logs))
    except (OSError, ValueError) as error:
        print(f"capture-files\tFAIL\t{error}")
        return 1
    for row, verdict, evidence in rows:
        print(f"{row}\t{verdict}\t{evidence}")
    return 1 if any(verdict == "FAIL" for _, verdict, _ in rows) else 0


if __name__ == "__main__":
    raise SystemExit(main())

#!/usr/bin/env python3
"""The bus-off gate for can_gateway on rig v2 (#298, #70, #77, #331) with the tests/hil/busoff-* images.

--out captures every selected row whose images the held session has flashed and that DIR does not
hold yet, then grades DIR. --grade grades DIR alone. Exit 0: every selected row passed, 1: a row
failed, 2: a row did not run. It flashes nothing; busoff_session.sh does.
"""

import argparse
from itertools import pairwise
import json
from pathlib import Path
import re
import sys
import time
from typing import NamedTuple

import bench_lock
from portal_check import PANIC
from sd_check import Refused, wait_for
import serial
from verify import strip_ansi

PULSES = 48  # the injector's own limit; bus-off takes 32 hits from TEC 0
FLAP_PERIOD_MS = 1000
SENDER_PERIOD_MS = 10
MARK = "HOST start"
END = "HOST end"

IMAGES = {
    "victim-yellow": {
        "yellow": "vic-yellow",
        "cyan": "inj-cyan",
        "purple": "inj-purple",
    },
    "gate-yellow": {
        "yellow": "gate-yellow",
        "cyan": "inj-cyan",
        "purple": "inj-purple",
    },
    "flap-yellow": {
        "yellow": "flap-yellow",
        "cyan": "inj-cyan",
        "purple": "inj-purple",
    },
    "victim-purple": {"purple": "vic-purple", "yellow": "inj-yellow-b"},
    "victim-cyan": {"cyan": "vic-cyan", "yellow": "inj-yellow"},
    "rxd-cyan": {"cyan": "rx-cyan", "yellow": "rx-yellow"},
    "rxd-purple": {"purple": "rx-purple", "yellow": "rx-yellow"},
}


# kind selects the plan and the grader; inj drives port of dut; peer is the witness on the
# sibling segment (flap rows only). An rxd row names the witness's port as sibling.
class Row(NamedTuple):
    setup: str
    kind: str
    dut: str
    port: str
    inj: str
    peer: str = ""
    sibling: str = ""
    proves: str = ""


ROWS = {
    "base-can1": Row(
        "victim-yellow",
        "shots",
        "yellow",
        "can1",
        "cyan",
        proves="C5 can1, tx_order priority",
    ),
    "base-can2": Row(
        "victim-yellow",
        "shots",
        "yellow",
        "can2",
        "purple",
        proves="C5 can2, tx_order priority",
    ),
    "c5-can1": Row(
        "gate-yellow",
        "gate",
        "yellow",
        "can1",
        "cyan",
        proves="#70: mounted and queued frames",
    ),
    "c5-can2": Row(
        "gate-yellow",
        "gate",
        "yellow",
        "can2",
        "purple",
        proves="#70: mounted and queued frames",
    ),
    "flap-can1": Row(
        "flap-yellow",
        "flap",
        "yellow",
        "can1",
        "cyan",
        "purple",
        "can2",
        "#77: can2 stays healthy",
    ),
    "flap-can2": Row(
        "flap-yellow",
        "flap",
        "yellow",
        "can2",
        "purple",
        "cyan",
        "can1",
        "#77: can1 stays healthy",
    ),
    "fifo-purple": Row(
        "victim-purple",
        "shots",
        "purple",
        "can0",
        "yellow",
        proves="classic ESP32, tx_order fifo",
    ),
    "base-cyan": Row(
        "victim-cyan", "shots", "cyan", "can1", "yellow", proves="C6, tx_order priority"
    ),
    "rxd-cyan": Row(
        "rxd-cyan",
        "rxd",
        "cyan",
        "can1",
        "yellow",
        sibling="can1",
        proves="#298: no mute port after RXD loss",
    ),
    "errata-purple": Row(
        "rxd-purple",
        "rxd",
        "purple",
        "can0",
        "yellow",
        sibling="can2",
        proves="#331: no mute port after the errata reset at bus-off",
    ),
}
FULL = {"shots": 5, "fifo": 6, "gate": 6, "flap_s": 60, "rxd_runs": 10}
QUICK = {"shots": 2, "fifo": 2, "gate": 2, "flap_s": 20, "rxd_runs": 4}
RXD_FAULTS = {  # command letters, fault for ms, loop stall ms
    "rxd-cyan": (("RLP", 283, 20), ("RLP", 200, 0)),
    "errata-purple": (("ELP", 50, 0), ("ELF", 50, 0)),
}
MIN_SENDER_FPS = 40


# ---- console ---------------------------------------------------------------------------------


class Board:
    """One board's console with commands: one capture from the reset to the end of the row."""

    def __init__(self, name, port, path):
        self.name, self.port, self.path = name, port, path
        self.lines, self.outbox, self.stop = [], [], False
        self.thread = bench_lock.HardwareThread(target=self.run, daemon=True)
        self.thread.start()

    def open(self):
        bench_lock.require_port(self.port)
        port = serial.Serial(baudrate=115200, timeout=0.05, write_timeout=1)
        port.dtr = port.rts = False
        port.port = self.port
        port.open()
        return port

    def note(self, text):
        self.output.write(f"{time.monotonic():.3f} {text}\n")
        self.lines.append(text)

    def run(self):
        with self.path.open("w", encoding="utf-8", buffering=1) as self.output:
            deadline = time.monotonic() + 15
            while not self.stop:
                try:
                    with self.open() as port:
                        self.note("HOST attached")
                        self.pump(port)
                except (serial.SerialException, OSError) as err:
                    self.note(f"HOST dropped {err}")
                    if time.monotonic() > deadline:
                        self.note("HOST lost")
                        return
                    time.sleep(0.2)

    def pump(self, port):
        partial = b""
        while not self.stop:
            while self.outbox:
                text = self.outbox.pop(0)
                if text.startswith("HOST"):
                    self.note(text)
                else:
                    self.note(f"HOST send {text}")
                    port.write(text.encode() + b"\n")
            partial += port.read(port.in_waiting or 1)
            *whole, partial = partial.split(b"\n")
            for line in whole:
                self.note(strip_ansi(line.decode(errors="replace")).rstrip())


class Bench:
    def __init__(self, directory, names):
        from selftest import board_port, reset_all

        self.names = names
        if failed := reset_all(names):
            raise Refused(f"reset failed for {', '.join(failed)}")
        ports = {name: board_port(name) for name in names}
        self.boards = {
            name: Board(name, port, directory / f"{name}.log")
            for name, port in ports.items()
        }

    def seen(self, name, pattern, since=0, seconds=45):
        """Wait for a console line; the answer is the index behind it."""
        board = self.boards[name]

        def probe():
            for i in range(since, len(board.lines)):
                if re.search(pattern, board.lines[i]):
                    return i + 1
            return None if board.thread.is_alive() else 0

        found = wait_for(f"{name}: {pattern}", probe, seconds)
        if not found:
            raise Refused(f"{name}: console lost")
        return found

    def send(self, name, text):
        mark = len(self.boards[name].lines)
        self.boards[name].outbox.append(text)
        return mark

    def mark(self, text):
        for name in self.names:
            self.send(name, text)
        time.sleep(0.3)

    def close(self):
        for board in self.boards.values():
            board.stop = True
        for board in self.boards.values():
            board.thread.join()
        bench_lock.check_threads([b.thread for b in self.boards.values()])


# ---- plans -----------------------------------------------------------------------------------


def shots_of(name, sizes):
    return sizes["fifo" if name == "fifo-purple" else ROWS[name].kind]


def fire(bench, row, count):
    for _ in range(count):
        mark = len(bench.boards[row.dut].lines)
        bench.send(row.inj, f"BUSOFF {PULSES}")
        try:
            mark = bench.seen(row.dut, rf"BO bus_off {row.port}\b", mark, 3)
            bench.seen(row.dut, rf"BO recovered {row.port}\b", mark, 8)
        except Refused:
            pass  # the grader names the missing bus-off or recovery
        time.sleep(1.5)


def plan(bench, name, sizes):
    row = ROWS[name]
    if row.kind == "rxd":
        bench.seen(row.dut, r"12V rail \S+ V (-> )?OK", seconds=30)
        time.sleep(6)
        bench.mark(MARK)
        for how, dur, stall in RXD_FAULTS[name]:
            runs = sizes["rxd_runs"]
            mark = bench.send(
                row.dut, f"RX {row.port} {' '.join(how)} {dur} {stall} {runs} 5"
            )
            bench.seen(row.dut, r"RX \w+ (BATCH|REFUSED)", mark, 10 + 10 * runs)
        time.sleep(6)  # the witness reports every 5 s
        bench.mark(END)
        return
    # An injector sends only after its listen phase and while it hears the victim.
    for name_ in filter(None, (row.inj, row.peer)):
        bench.seen(name_, r"BO wit .*\btx=[1-9]", seconds=40)
    time.sleep(1.5)
    bench.mark(MARK)
    if row.kind == "flap":
        seconds = sizes["flap_s"]
        bench.send(row.peer, f"LOAD {SENDER_PERIOD_MS} {seconds + 8}")
        time.sleep(2.5)
        mark = bench.send(row.inj, f"REPEAT {PULSES} {FLAP_PERIOD_MS} {seconds}")
        bench.seen(row.inj, r"BO (REPEAT done|REFUSED command)", mark, seconds + 10)
        time.sleep(8)  # the longest backoff and the end of LOAD
    else:
        fire(bench, row, shots_of(name, sizes))
        if row.kind == "gate":
            bench.send(row.dut, "QUIET")
            time.sleep(3)
    time.sleep(2.5)
    bench.mark(END)


def capture_row(name, directory, quick, records):
    directory.mkdir(parents=True)
    row = ROWS[name]
    boards = list(IMAGES[row.setup])
    print(f"-- {name}", file=sys.stderr, flush=True)
    meta = {"row": name, "quick": quick, "flashed": records, "error": None}
    bench = None
    try:
        bench = Bench(directory, boards)
        plan(bench, name, QUICK if quick else FULL)
    except (Refused, OSError, ValueError) as err:
        meta["error"] = str(err)
    finally:
        try:
            if bench is not None:
                bench.close()
        finally:
            (directory / "meta.json").write_text(
                json.dumps(meta, indent=1), encoding="utf-8"
            )


# ---- grading ---------------------------------------------------------------------------------

LINE = re.compile(r"\b(BO|RX) (.*)$")
KV = re.compile(r"(\w+)=(\S+)")
BOOT = re.compile(r"ESP-ROM:|\brst:0x|HOST (dropped|lost|attached)")


class Rec(NamedTuple):
    at: float
    words: list
    kv: dict


def number(text):
    return int(text) if text.isdigit() else text


class Log:
    """The part of one console between MARK and END."""

    def __init__(self, name, text):
        self.name, self.problems, self.records = name, [], []
        lines = [line.partition(" ")[::2] for line in text.splitlines()]
        starts = [i for i, (_, body) in enumerate(lines) if body == MARK]
        ends = [i for i, (_, body) in enumerate(lines) if body == END]
        if not starts or not ends:
            self.problems.append(f"{name}: short capture")
        self.begin = float(lines[starts[0]][0]) if starts else 0.0
        self.end = float(lines[ends[-1]][0]) if ends else 0.0
        lines = lines[starts[0] : ends[-1]] if starts and ends else []
        for at, body in lines:
            if BOOT.search(body) or PANIC.search(body):
                self.problems.append(f"{name}: reset or console loss: {body[:60]}")
            if "injector itself is bus-off" in body or "foreign id" in body:
                self.problems.append(f"{name}: {body[-70:]}")
            if match := LINE.search(body):
                kv = {k: number(v) for k, v in KV.findall(match[2])}
                self.records.append(Rec(float(at), match[2].split(), kv))

    def all(self, *words):
        return [r for r in self.records if tuple(r.words[: len(words)]) == words]

    def reports(self, *words):
        """1 s reports: they must cover the capture and their clock must not step back."""
        found = self.all(*words)
        label = f"{self.name} {' '.join(words)}"
        if len(found) < 3:
            raise ValueError(f"{label}: {len(found)} reports, silent or short capture")
        times = [self.begin, *(r.at for r in found), self.end]
        if (gap := max(b - a for a, b in pairwise(times))) > 4:
            self.problems.append(f"{label}: no report for {gap:.1f} s")
        if any(b.kv["t"] < a.kv["t"] for a, b in pairwise(found)):
            self.problems.append(f"{label}: board reset")
        return found


def zero(problems, who, kv, *keys):
    problems += [f"{who} {k}={kv[k]}" for k in keys if kv[k] != 0]


def grade_shots(row, logs, sizes, name):
    """Numbered traffic across single bus-offs; shared by the base, fifo and C5 rows."""
    problems, dut, inj = [], logs[row.dut], logs[row.inj]
    want = shots_of(name, sizes)
    fired, off = inj.all("FIRED"), dut.all("bus_off", row.port)
    good = [
        f
        for f in fired
        if f.kv["dominant"] == f.kv["pulses"] and f.kv["matrix_restored"] == 1
    ]
    if inj.all("REFUSED"):
        problems.append(f"injector refused: {' '.join(inj.all('REFUSED')[0].words)}")
    if len(good) != want:
        problems.append(f"clean shots {len(good)}/{want}")
    vic, wit = dut.reports("vic", row.port), inj.reports("wit")
    last, seen = vic[-1].kv, wit[-1].kv
    recovered = min(len(dut.all("recovered", row.port)), last["recov"])
    if len(off) != want or recovered != want:
        problems.append(f"bus-off {len(off)}, recovered {recovered}, want {want}")
    if last["off"] or last["run"]:
        problems.append(f"port not back: off={last['off']} refusing={last['run']}")
    if seen["n"] - wit[0].kv["n"] < 50:
        problems.append(f"witness silent: {seen['n'] - wit[0].kv['n']} frames")
    zero(problems, "witness", seen, "dup", "back", "foreign")
    zero(problems, row.port, last, "untr", "dbl")
    # Every number the witness lacks was refused or reported as failed, and the other way round.
    missing, known = seen["last"] + 1 - seen["n"], last["txfail"] + last["ref"]
    if missing != known:
        problems.append(f"lost {missing}, but tx_fail+refused={known}")
    evidence = (
        f"bus-off {len(off)}/{want}, witnessed {seen['n']}, dup={seen['dup']} back={seen['back']}, "
        f"lost {missing} = tx_fail {last['txfail']} + refused {last['ref']}, untracked {last['untr']}"
    )
    return problems, evidence, vic, wit


def grade_gate(row, logs, sizes, name):
    problems, evidence, vic, wit = grade_shots(row, logs, sizes, name)
    dut, last, seen = logs[row.dut], vic[-1].kv, wit[-1].kv
    if not dut.all("QUIET"):
        problems.append("traffic was not stopped")
    if vic[-2].kv["seq"] != last["seq"] or seen["last"] + 1 != last["seq"]:
        problems.append(f"last number sent {last['seq'] - 1}, witnessed {seen['last']}")
    own = [r.kv for r in dut.reports("own", row.port)[-2:]]
    if any(r["out"] or r["pool"] for r in own):
        problems.append(
            f"not drained: outstanding={own[-1]['out']} pool={own[-1]['pool']}"
        )
    episodes = [r.kv for r in dut.all("ep", row.port)]
    if len(episodes) != shots_of(name, sizes):
        problems.append(f"{len(episodes)} recorded bus-offs")
    if any(e["mounted"] < 1 or e["queued"] < 1 for e in episodes):
        problems.append("a bus-off without mounted and queued frames")
    called = sum(e["fail_off"] == e["mounted"] for e in episodes)
    evidence += (
        f", drained to {own[-1]['out']}/{own[-1]['pool']}; tx_slot_num={episodes[0]['slots']}, "
        f"mounted+queued {[(e['mounted'], e['queued']) for e in episodes]}, all mounted failed "
        f"while bus-off in {called}/{len(episodes)} (us {[e['last_us'] for e in episodes]}), "
        f"completions out of order {own[-1]['ooo']}"
    )
    return problems, evidence


def reachable(seconds, period_s=FLAP_PERIOD_MS / 1000):
    """Bus-offs the recovery backoff allows: 100 ms doubling to 3.2 s, 128 x 11 bits of recovery,
    about 0.15 s from the first frame to the next bus-off."""
    at, delay, count = 0.0, 0.1, 0
    while at < seconds:
        count += 1
        at += max(period_s, delay + 0.09 + 0.15)
        delay = min(delay * 2, 3.2)
    return count


def near(record, others):
    return any(abs(record.at - other.at) < 0.1 for other in others)


def grade_flap(row, logs, sizes, name):
    problems, dut, inj, peer = [], logs[row.dut], logs[row.inj], logs[row.peer]
    seconds = sizes["flap_s"]
    start, done = inj.all("REPEAT", "start"), inj.all("REPEAT", "done")
    if not start or not done:
        raise ValueError("the injector's repeat run did not start and end")
    window = done[0].at - start[0].at
    if window < seconds - 1:
        problems.append(f"flapped only {window:.0f} s of {seconds}")
    # Rate from the first bus-off on: the port must have flapped as often as its backoff allows.
    off = [
        r.at
        for r in dut.all("bus_off", row.port)
        if start[0].at <= r.at <= done[0].at + 1
    ]
    expected = reachable(seconds)
    if len(off) < 0.7 * expected:
        problems.append(f"bus-off {len(off)}, reachable {expected}")
    if dut.all("bus_off", row.sibling):
        problems.append(f"healthy {row.sibling} went bus-off")

    sick, well = dut.reports("flap", row.port), dut.reports("flap", row.sibling)
    route = dut.reports("route", row.sibling)
    # One pass prints all of them; MARK or END can cut the first or last pass.
    well = [r for r in well if near(r, sick) and near(r, route)]
    sick, route = ([r for r in found if near(r, well)] for found in (sick, route))
    if not len(sick) == len(well) == len(route) >= 3:
        raise ValueError("the reports of the two ports do not belong together")
    end, ill, sent = well[-1].kv, sick[-1].kv, peer.reports("wit")
    # The healthy port saw every number of its neighbour, from 0 to the last one sent.
    zero(problems, row.sibling, end, "miss", "dup", "back", "ovf", "untr", "dbl")
    zero(problems, row.port, ill, "untr", "dbl")
    if end["n"] != end["last"] + 1:
        problems.append(f"{row.sibling} received {end['n']} of {end['last'] + 1}")
    earlier = [s.kv["tx"] for s in sent if s.at < well[-1].at - 0.2]
    if not earlier or end["last"] < earlier[-1] - 2:
        problems.append(
            f"{row.sibling} stopped at {end['last']}, sender at {earlier[-1:]}"
        )

    inside = [i for i, r in enumerate(well) if start[0].at <= r.at <= done[0].at]
    pairs = [(i, i + 1) for i in inside if i + 1 in inside]
    if len(pairs) < seconds / 2:
        raise ValueError(f"{len(pairs)} report pairs in the flap window")
    frames = sheds = checked = 0
    for a, b in pairs:
        got = well[b].kv["n"] - well[a].kv["n"]
        if got < MIN_SENDER_FPS * (well[b].kv["t"] - well[a].kv["t"]) / 1000:
            problems.append(
                f"only {got} frames on {row.sibling} at t={well[b].kv['t']}"
            )
        if well[b].kv["dec"] <= well[a].kv["dec"]:
            problems.append(f"decode sensor stood still at t={well[b].kv['t']}")
        same = sick[a].kv["recov"] == sick[b].kv["recov"]
        if not (sick[a].kv["off"] and sick[b].kv["off"] and same):
            continue
        shed = route[b].kv["shed"] - route[a].kv["shed"]
        frames, sheds, checked = frames + got, sheds + shed, checked + 1
        if abs(shed - got) > 3:
            problems.append(f"shed {shed} of {got} frames at t={well[b].kv['t']}")
    if checked < min(5, seconds // 10):
        problems.append(f"only {checked} whole seconds with the port off")
    counters = route[-1].kv
    routed = sum(counters[k] for k in ("fwd", "shed", "full", "filt", "dis"))
    if abs(routed - end["n"]) > 3:
        problems.append(f"route counted {routed} of {end['n']} frames")
    # The state can change between the bench's look and the send, once per bus-off.
    if ill["attoff"] < 1 or ill["injref"] < ill["attoff"] - len(off):
        problems.append(
            f"sends while off {ill['attoff']}, inject refusals {ill['injref']}"
        )
    gaps = [round(b - a, 1) for a, b in pairwise(off)]
    evidence = (
        f"{len(off)} bus-offs in {window:.0f} s = {len(off) / window:.2f}/s (reachable {expected}; "
        f"gaps {gaps[:7]} s), {row.sibling} received {end['n']}/{end['last'] + 1}, shed {sheds} of "
        f"{frames} frames in {checked} s off, route shed={counters['shed']} full={counters['full']} "
        f"fwd={counters['fwd']}, decodes {end['dec']}, refused {ill['injref']} for {ill['attoff']} "
        f"sends while off, tx_fail {ill['txfail']}"
    )
    return problems, evidence


def grade_rxd(row, logs, sizes, name):
    problems, facts, dut = [], [], logs[row.dut]
    runs = [r for r in dut.all(row.port) if "run" in r.kv]
    batches = dut.all(row.port, "BATCH")
    faults = RXD_FAULTS[name]
    if [(b.words[2], b.kv["dur"], b.kv["stall"]) for b in batches] != list(faults):
        problems.append(f"{len(batches)} of {len(faults)} batches finished")
    previous = 0.0
    for batch in batches:
        mine = [r for r in runs if previous < r.at <= batch.at]
        previous = batch.at
        good = [r for r in mine if r.words[1] == "GOOD"]
        offs = sum(r.kv["offs"] >= 1 for r in good)
        label = f"{batch.words[2]} {batch.kv['dur']} ms"
        if batch.kv["mute"] or batch.kv["runs"] != sizes["rxd_runs"]:
            problems.append(f"{label}: mute {batch.kv['mute']}/{batch.kv['runs']}")
        if not len(mine) == len(good) == offs == sizes["rxd_runs"]:
            problems.append(
                f"{label}: {len(good)} good, {offs} bus-off of {len(mine)} runs"
            )
        if batch.words[2].startswith("E"):
            lost = sum(r.kv["early"] + r.kv["odd"] >= 1 for r in good)
            if lost != sizes["rxd_runs"]:
                problems.append(f"{label}: the reset ended {lost} bus-offs")
        facts.append(
            f"{label}: mute {batch.kv['mute']}/{batch.kv['runs']}, bus-off in {offs}"
        )
    # The peer never sends here; it counts what reaches the wire.
    heard = [r.kv for r in logs[row.inj].all(row.sibling) if "heard" in r.kv]
    if len(heard) < 2 or heard[-1]["heard"] - heard[0]["heard"] < 20:
        problems.append("witness silent")
    if heard:
        zero(problems, "witness", heard[-1], "foreign")
        facts.append(f"witnessed {heard[-1]['heard']}")
    return problems, ", ".join(facts)


GRADERS = {"gate": grade_gate, "flap": grade_flap, "rxd": grade_rxd}


def grade(name, texts, sizes):
    """(problems, evidence) of one row from its consoles {board: text}."""
    row = ROWS[name]
    logs = {
        board: Log(board, texts[board]) for board in IMAGES[row.setup] if board in texts
    }
    try:
        for board in filter(None, (row.dut, row.inj, row.peer)):
            if board not in logs:
                raise ValueError(f"no console of {board}")
        grader = GRADERS.get(row.kind, grade_shots)
        problems, evidence = grader(row, logs, sizes, name)[:2]
    except (KeyError, IndexError, TypeError, ValueError) as err:
        problems, evidence = [f"missing evidence: {err}"], ""
    # A board that only holds the third segment is no evidence.
    used = {row.dut, row.inj, row.peer}
    return [
        p for b, log in logs.items() if b in used for p in log.problems
    ] + problems, evidence


def verdict(name, directory, quick):
    """(state, text) of one row in DIR."""
    try:
        meta = json.loads((directory / name / "meta.json").read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return "NOT RUN", f"no capture; needs {images_text(ROWS[name].setup)}"
    if meta["quick"] and not quick:
        return "NOT RUN", "only a --quick capture"
    texts = {
        p.stem: p.read_text(encoding="utf-8") for p in (directory / name).glob("*.log")
    }
    problems, evidence = grade(name, texts, QUICK if meta["quick"] else FULL)
    if meta["error"]:
        problems.insert(0, meta["error"])
    note = "quick: " if meta["quick"] else ""
    if problems:
        text = "; ".join(problems[:6]) + (f" | {evidence}" if evidence else "")
        return "FAIL", note + text
    return "PASS", note + evidence


def report(names, directory, quick):
    states = []
    for name in names:
        state, text = verdict(name, directory, quick)
        states.append(state)
        print(f"{name}\t{state}\t{text}")
    if "FAIL" in states:
        return 1
    return 2 if "NOT RUN" in states or not states else 0


# ---- main ------------------------------------------------------------------------------------


def image(short):
    return f"tests/hil/busoff-{short}.yaml"


def images_text(setup):
    return " ".join(f"{b}={i}" for b, i in IMAGES[setup].items())


def select(only):
    if not only:
        return list(ROWS)
    names = [n for part in only for n in part.split(",")]
    if unknown := [n for n in names if n not in ROWS]:
        raise SystemExit(f"unknown row: {', '.join(unknown)}; see --list")
    return [n for n in ROWS if n in names]


@bench_lock.cli_guard
def capture(names, directory, quick):
    boards = ("cyan", "yellow", "purple")
    records = bench_lock.require_held(*boards)
    flashed = {b: records[bench_lock.board_id(b)] for b in boards}
    directory.mkdir(parents=True, exist_ok=True)
    for name in names:
        needed = IMAGES[ROWS[name].setup]
        fits = all(flashed[b].get("image") == image(i) for b, i in needed.items())
        if fits and not (directory / name).exists():
            capture_row(name, directory / name, quick, {b: flashed[b] for b in needed})
    return 0


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--list", action="store_true", help="rows, setups and images")
    mode.add_argument(
        "--setups", action="store_true", help="setup, board, image to flash"
    )
    mode.add_argument("--out", type=Path, help="evidence directory, outside the repo")
    mode.add_argument("--grade", type=Path, help="grade an evidence directory again")
    parser.add_argument("--only", action="append", help="rows, comma-separated")
    parser.add_argument("--quick", action="store_true", help="fewer and shorter runs")
    args = parser.parse_args(argv)
    names = select(args.only)
    if args.list:
        for name in names:
            row = ROWS[name]
            print(f"{name}\t{row.proves}\t{images_text(row.setup)}")
        return 0
    if args.setups:
        for setup in dict.fromkeys(ROWS[n].setup for n in names):
            for board, short in IMAGES[setup].items():
                print(setup, board, image(short))
        return 0
    if args.out and (status := capture(names, args.out, args.quick)):
        return status
    return report(names, args.out or args.grade, args.quick)


if __name__ == "__main__":
    sys.exit(main())

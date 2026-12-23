"""Grader of script/hil/busoff_check.py on synthetic consoles, mostly on what must not pass."""

import json
from pathlib import Path
import re
import sys

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "script/hil"))
import busoff_check as B

SIZES = B.QUICK


class Consoles:
    """Consoles of one row as [time, text] lists; tests bend single lines before grading."""

    def __init__(self, row):
        self.row = row
        self.lines = {board: [[0.0, B.MARK]] for board in B.IMAGES[B.ROWS[row].setup]}

    def add(self, board, at, text):
        self.lines[board].append([at, f"[I][busoff:001]: {text}"])

    def close(self, at):
        for lines in self.lines.values():
            lines.sort(key=lambda line: line[0])
            lines.append([at, B.END])
        return self

    def edit(self, board, pattern, new, count=0):
        hits = 0
        for line in reversed(self.lines[board]):  # the last reports decide most checks
            line[1], n = re.subn(pattern, new, line[1])
            hits += n
            if count and hits >= count:
                break
        assert hits, pattern
        return self

    def drop(self, board, pattern):
        kept = [line for line in self.lines[board] if not re.search(pattern, line[1])]
        assert len(kept) < len(self.lines[board])
        self.lines[board] = kept
        return self

    def grade(self):
        texts = {
            board: "".join(f"{at:.3f} {text}\n" for at, text in lines)
            for board, lines in self.lines.items()
        }
        problems, evidence = B.grade(self.row, texts, SIZES)
        return problems, evidence


def fired(c, at):
    c.add(
        B.ROWS[c.row].inj,
        at,
        "BO FIRED t=1 pulses=32 limit=48 dominant=32 sofs=32 took_us=64000 matrix_restored=1",
    )


def shots(row="base-can1"):
    """100 numbers a second; each of two shots costs 1 failed and 9 refused frames."""
    c, r = Consoles(row), B.ROWS[row]
    fire_at = (3.5, 6.5)
    for at in fire_at:
        fired(c, at)
        c.add(r.dut, at + 0.1, f"BO bus_off {r.port} t={at * 1000:.0f}")
        c.add(r.dut, at + 0.3, f"BO recovered {r.port} t={at * 1000 + 200:.0f}")
    quiet = 9 if r.kind == "gate" else 99
    for s in range(1, 13):
        done = sum(at < s for at in fire_at)
        seq = 100 * min(s, quiet)
        c.add(
            r.dut,
            s,
            f"BO vic {r.port} t={1000 * s} seq={seq} acc={seq - 9 * done} ref={9 * done} run=0 "
            f"off=0 tec=0 rec=0 recov={done} txfail={done} injref={9 * done} untr=0 dbl=0 wn=5 "
            "wmiss=0 wdup=0 wback=0",
        )
        c.add(
            r.inj,
            s + 0.01,
            f"BO wit t={1000 * s} n={seq - 10 * done} last={seq - 1} miss={10 * done} dup=0 back=0 "
            "foreign=0 tx=9 txref=0 tec=0 rec=0",
        )
        if r.kind == "gate":
            out = 0 if s >= quiet else 6
            c.add(
                r.dut,
                s,
                f"BO own {r.port} t={1000 * s} out={out} pool={out} done={seq} ooo=0 eps={done}",
            )
    if r.kind == "gate":
        c.add(r.dut, 9.1, "BO QUIET t=9100")
        for k, at in enumerate(fire_at):
            c.add(
                r.dut,
                at + 0.9,
                f"BO ep {r.port} k={k} slots=4 out=24 queued=21 mounted=3 fail_off=3 ok_off=0 "
                "last_us=5 left=21 seqs=1,2,3",
            )
    return c.close(12.5)


def flap(row="flap-can1"):
    """100 numbers a second from the neighbour; the port is off except in every fourth second."""
    c, r = Consoles(row), B.ROWS[row]
    end = 2 + SIZES["flap_s"]
    c.add(r.inj, 2.0, "BO REPEAT start t=2000 s=20")
    c.add(r.inj, end, "BO REPEAT done t=22000 shots=10 foreign=0")
    for k in range(10):
        c.add(r.dut, 2.1 + 2 * k, f"BO bus_off {r.port} t=1")
    shed = 0
    for s in range(1, end + 6):
        off = int(2 < s <= end and s % 4 != 0)
        if off and (s - 1) % 4 != 0:
            shed += 100
        n = 100 * s
        base = f"t={1000 * s}"
        tail = f"ovf=0 dec={n} declast={n - 1}"
        c.add(
            r.dut,
            s,
            f"BO flap {r.port} {base} off={off} recov={s // 4} n=0 last=0 miss=0 dup=0 back=0 "
            f"ovf=0 dec=0 declast=0 att={50 * s} attoff={shed // 2} injref={shed // 2 + 3} "
            "txfail=9 untr=0 dbl=0",
        )
        c.add(
            r.dut,
            s,
            f"BO flap {r.sibling} {base} off=0 recov=0 n={n} last={n - 1} miss=0 dup=0 back=0 {tail} "
            f"att={50 * s} attoff=0 injref=0 txfail=0 untr=0 dbl=0",
        )
        c.add(
            r.dut,
            s,
            f"BO route {r.sibling} {base} fwd={n - shed} shed={shed} full=0 filt=0 dis=0",
        )
        for board in (r.inj, r.peer):
            c.add(
                board,
                s + 0.02,
                f"BO wit {base} n={n} last={n - 1} miss=0 dup=0 back=0 foreign=0 tx={n} txref=0 "
                "tec=0 rec=0",
            )
    return c.close(end + 5.5)


def rxd(row="rxd-cyan"):
    c = Consoles(row)
    dut, port, witness = B.ROWS[row].dut, B.ROWS[row].port, B.ROWS[row].sibling
    at = 1.0
    for how, dur, stall in B.RXD_FAULTS[row]:
        for run in range(SIZES["rxd_runs"]):
            at += 0.5
            c.add(
                dut,
                at,
                f"RX {port} GOOD run={run} drv=0 hw=00 offs=2 resets=1 early=1 odd=1 err=64 fail=2",
            )
        at += 0.1
        c.add(
            dut,
            at,
            f"RX {port} BATCH {how} dur={dur} stall={stall} runs={SIZES['rxd_runs']} mute=0",
        )
    for k in range(3):
        c.add(
            "yellow",
            1 + 5 * k,
            f"RX {witness} last=none offs=0 idle=1 heard={200 * k} peer={200 * k} foreign=0 up=1",
        )
    return c.close(13)


BUILD = {
    "base-can1": shots,
    "base-can2": lambda: shots("base-can2"),
    "base-cyan": lambda: shots("base-cyan"),
    "fifo-purple": lambda: shots("fifo-purple"),
    "c5-can1": lambda: shots("c5-can1"),
    "c5-can2": lambda: shots("c5-can2"),
    "flap-can1": flap,
    "flap-can2": lambda: flap("flap-can2"),
    "rxd-cyan": rxd,
    "errata-purple": lambda: rxd("errata-purple"),
}


@pytest.mark.parametrize("row", B.ROWS)
def test_good_capture_passes(row):
    problems, evidence = BUILD[row]().grade()
    assert problems == []
    assert evidence


W = r"(BO wit .*)"  # edits hit the last report
BAD = {
    # single bus-offs, any board
    "lost frame": ("base-can1", "cyan", r"n=1180 ", "n=1179 ", "lost 21, but"),
    "loss hidden by the counters": (
        "base-can1",
        "yellow",
        "txfail=2 ",
        "txfail=1 ",
        "lost 20, but",
    ),
    "duplicate": ("fifo-purple", "yellow", W + "dup=0", r"\1dup=1", "witness dup=1"),
    "stale frame": (
        "fifo-purple",
        "yellow",
        W + "back=0",
        r"\1back=1",
        "witness back=1",
    ),
    "untracked": ("fifo-purple", "purple", "untr=0", "untr=26", "untr=26"),
    "double release": ("c5-can1", "yellow", "dbl=0", "dbl=1", "dbl=1"),
    "foreign id": ("base-can1", "cyan", "foreign=0", "foreign=1", "foreign=1"),
    "pulse without effect": (
        "base-can1",
        "cyan",
        "dominant=32",
        "dominant=30",
        "clean shots 1/2",
    ),
    "port stays off": ("base-can1", "yellow", "off=0", "off=1", "port not back"),
    # C5 gate
    "no drain": ("c5-can1", "yellow", "out=0 pool=0", "out=1 pool=1", "not drained"),
    "nothing queued": (
        "c5-can1",
        "yellow",
        "queued=21",
        "queued=0",
        "without mounted and queued",
    ),
    "nothing mounted": (
        "c5-can2",
        "yellow",
        "mounted=3",
        "mounted=0",
        "without mounted and queued",
    ),
    # flapping
    "healthy port lost one": (
        "flap-can1",
        "yellow",
        r"(flap can2 .*)miss=0",
        r"\1miss=1",
        "miss=1",
    ),
    "healthy port duplicate": (
        "flap-can2",
        "yellow",
        r"(flap can1 .*)dup=0",
        r"\1dup=1",
        "dup=1",
    ),
    "ring overflow": (
        "flap-can1",
        "yellow",
        r"(flap can2 .*)ovf=0",
        r"\1ovf=2",
        "ovf=2",
    ),
    "refusals not counted": (
        "flap-can1",
        "yellow",
        r"(flap can1 .*)injref=\d+",
        r"\1injref=0",
        "refusals 0",
    ),
    # RXD loss
    "mute port": ("rxd-cyan", "cyan", "mute=0", "mute=1", "mute 1/4"),
    "mute run": ("rxd-cyan", "cyan", "GOOD run=3", "MUTE run=3", "3 good"),
    "run without bus-off": (
        "rxd-cyan",
        "cyan",
        r"(run=\d.*)offs=2",
        r"\1offs=0",
        "3 bus-off",
    ),
    "errata reset without effect": (
        "errata-purple",
        "purple",
        "resets=1",
        "resets=0",
        "errata reset in 3 runs",
    ),
    "mute after the errata reset": (
        "errata-purple",
        "purple",
        "mute=0",
        "mute=1",
        "mute 1/4",
    ),
}


@pytest.mark.parametrize("case", BAD)
def test_bad_value_fails(case):
    row, board, pattern, new, message = BAD[case]
    problems, _ = BUILD[row]().edit(board, pattern, new, 1).grade()
    assert any(message in p for p in problems), problems


def test_sender_ahead_of_the_healthy_port_fails():
    c = flap().edit("purple", r"\btx=\d+", "tx=99999")
    assert any("stopped at" in p for p in c.grade()[0])


@pytest.mark.parametrize("row", [r for r in B.ROWS if B.ROWS[r].kind != "rxd"])
def test_no_bus_off_fails(row):
    r = B.ROWS[row]
    c = BUILD[row]().drop(r.dut, "BO bus_off")
    assert any("bus-off 0" in p for p in c.grade()[0])
    # The injector's shots alone are no proof either.
    c = BUILD[row]().edit(r.dut, r"recov=\d+", "recov=0")
    if r.kind != "flap":
        assert any("recovered 0" in p for p in c.grade()[0])


@pytest.mark.parametrize("row", B.ROWS)
def test_silent_witness_fails(row):
    r = B.ROWS[row]
    witness = r.peer or r.inj
    problems, _ = BUILD[row]().drop(witness, r"BO wit|heard=").grade()
    assert problems
    # A witness that reports but hears nothing is as silent.
    if r.kind != "flap":
        c = BUILD[row]().edit(witness, r"\b(n|heard)=\d+", r"\1=7")
        assert any("witness silent" in p for p in c.grade()[0])


@pytest.mark.parametrize("row", B.ROWS)
def test_short_capture_fails(row):
    r = B.ROWS[row]
    for board in filter(None, (r.dut, r.inj, r.peer)):
        c = BUILD[row]().drop(board, f"^{B.END}$")
        assert any("short capture" in p for p in c.grade()[0])
        c = BUILD[row]()
        del c.lines[board]
        assert any("no console" in p for p in c.grade()[0])


@pytest.mark.parametrize("row", B.ROWS)
@pytest.mark.parametrize(
    "text", ["ESP-ROM:esp32c5-20240813", "HOST dropped x", "Guru Meditation"]
)
def test_reset_or_console_loss_fails(row, text):
    c = BUILD[row]()
    c.lines[B.ROWS[row].dut].insert(-3, [c.lines[B.ROWS[row].dut][-3][0], text])
    assert any("reset or console loss" in p for p in c.grade()[0])


def test_clock_step_back_and_report_gap_fail():
    c = shots().edit("yellow", "t=12000", "t=300")
    assert any("board reset" in p for p in c.grade()[0])
    c = shots()
    c.lines["yellow"] = [x for x in c.lines["yellow"] if not 5 < x[0] < 11]
    assert any("no report for" in p for p in c.grade()[0])


def test_flap_needs_shed_frames_and_live_decode():
    frozen = flap().edit("yellow", r"shed=\d+", "shed=0")
    assert any("shed 0 of 100" in p for p in frozen.grade()[0])
    frozen = flap().edit("yellow", r"(flap can2 .*) dec=\d+", r"\1 dec=9")
    assert any("decode sensor stood still" in p for p in frozen.grade()[0])
    never_off = flap().edit("yellow", "off=1", "off=0")
    assert any("whole seconds with the port off" in p for p in never_off.grade()[0])


def test_flap_rate_model():
    # 1/s only while the backoff is below a second, then one bus-off per 3.4 s.
    assert B.reachable(4) == 4
    assert B.reachable(60) == 21
    slow = flap()
    keep = [i for i, x in enumerate(slow.lines["yellow"]) if "BO bus_off" in x[1]][4:]
    slow.lines["yellow"] = [
        x for i, x in enumerate(slow.lines["yellow"]) if i not in keep
    ]
    assert any("bus-off 4, reachable" in p for p in slow.grade()[0])


def store(root, row, quick=True, error=None):
    directory = root / row
    directory.mkdir()
    for board, lines in BUILD[row]().lines.items():
        text = "".join(f"{at:.3f} {body}\n" for at, body in lines)
        (directory / f"{board}.log").write_text(text)
    (directory / "meta.json").write_text(json.dumps({"quick": quick, "error": error}))


def test_exit_code(tmp_path, capsys):
    grade = ["--grade", str(tmp_path), "--quick"]
    assert B.main(grade) == 2  # nothing captured
    for row in B.ROWS:
        store(tmp_path, row)
    assert B.main(grade) == 0
    assert capsys.readouterr().out.count("\tPASS\t") == len(B.ROWS)
    # A quick capture never answers for the full gate.
    assert B.main(["--grade", str(tmp_path)]) == 2
    (tmp_path / "rxd-cyan/meta.json").unlink()
    assert B.main(grade) == 2
    assert B.main([*grade, "--only", "base-can1,flap-can2"]) == 0
    meta = tmp_path / "base-can1/meta.json"
    meta.write_text(json.dumps({"quick": True, "error": "cyan: console lost"}))
    assert B.main(grade) == 1


def test_unknown_row_is_refused(tmp_path):
    with pytest.raises(SystemExit, match="unknown row"):
        B.main(["--grade", str(tmp_path), "--only", "base-can9"])


def test_every_image_exists_and_injectors_boot_disarmed():
    root = Path(__file__).resolve().parents[2]
    for setup in B.IMAGES.values():
        for short in setup.values():
            assert (root / B.image(short)).is_file()
    header = (root / "tests/hil/busoff_bench.h").read_text()
    assert "repeat_ms_{0}" in header
    assert "pending_{0}" in header
    assert f"MAX_PULSES = {B.PULSES};" in header
    for limit in ("MAX_SHOTS = 60", "MAX_REPEAT_S = 60", "MAX_LOAD_S = 90"):
        assert limit in header


def test_injector_that_goes_bus_off_itself_fails():
    c = flap()
    c.lines["cyan"].insert(5, [3.0, "[E][busoff:025]: BO injector itself is bus-off"])
    assert any("injector itself" in p for p in c.grade()[0])


def test_flap_needs_reports_of_both_ports_from_one_pass():
    c = flap()
    for line in c.lines["yellow"]:
        if "flap can1" in line[1]:
            line[0] += 0.3
    assert any("do not belong together" in p for p in c.grade()[0])
    # One pass cut in half by the end of the capture is no fault.
    c = flap()
    last = max(i for i, x in enumerate(c.lines["yellow"]) if "BO route" in x[1])
    del c.lines["yellow"][last]
    assert c.grade()[0] == []

"""F19 grader tests using fictional console records."""

from pathlib import Path
import runpy

import pytest

P9 = runpy.run_path(str(Path(__file__).resolve().parents[2] / "script/hil/isotp_p9.py"))
CYAN = """\x1b[32m[12:00:00][I][p9:123]: P9 STEP n=4 t_ms=11000\x1b[0m
P9 SEEN id=665 dlc=1 data=04 t_ms=11000
P9 SEEN id=661 dlc=8 data=1008515253545556 t_ms=11100
P9 SEEN id=661 dlc=1 data=21 t_ms=11750
P9 ERROR instance=p9_normal cause=2 count=1 t_ms=12100
"""
YELLOW = """[I][p9:123]: P9 STEP n=4 t_ms=1600
P9 INPUT id=665 dlc=1 data=04 ok=1 t_ms=1600
P9 INPUT id=661 dlc=8 data=1008515253545556 ok=1 t_ms=1700
P9 FRAME id=660 dlc=3 data=300100 ide=0 rtr=0 t_ms=1703
P9 INPUT id=661 dlc=1 data=21 ok=1 t_ms=2350
"""


def grade(cyan, yellow):
    return {
        name: expected == observed
        for name, expected, observed in P9["verdicts"](cyan, yellow)
    }


def test_empty_cf_at_original_deadline_with_unsynchronized_board_clocks(
    tmp_path, capsys
):
    results = grade(CYAN, YELLOW)
    assert results["P9-08-empty-normal-timeout"]
    assert not results["capture-records"]
    assert not results["capture-end"]
    cyan = tmp_path / "cyan.log"
    yellow = tmp_path / "yellow.log"
    cyan.write_text(CYAN, encoding="utf-8")
    yellow.write_text(YELLOW, encoding="utf-8")
    assert P9["main"]([str(cyan), str(yellow)]) == 1
    assert "P9-08-empty-normal-timeout" in capsys.readouterr().out


@pytest.mark.parametrize(
    ("cyan", "yellow"),
    [
        (CYAN.replace("12100", "12750"), YELLOW),
        (CYAN.replace("11100", "11600"), YELLOW.replace("1700", "11100")),
        (CYAN.replace("count=1", "count=2"), YELLOW),
        (CYAN, YELLOW + "P9 FRAME id=660 dlc=3 data=300100 ide=0 rtr=0 t_ms=2353\n"),
        (CYAN, YELLOW.replace("dlc=1 data=21", "dlc=2 data=21")),
        (CYAN, YELLOW.replace("ok=1 t_ms=2350", "ok=0 t_ms=2350")),
    ],
)
def test_empty_cf_bad_evidence_fails(cyan, yellow):
    assert not grade(cyan, yellow)["P9-08-empty-normal-timeout"]


def test_wire_markers_open_their_own_steps_on_both_consoles():
    cyan = """P9 READY ok=1 t_ms=1000
P9 SEEN id=665 dlc=1 data=01 t_ms=1300
P9 STEP n=1 t_ms=1301
"""
    step, marker, ff, rest = CYAN.split("\n", 3)
    yellow = """P9 FRAME id=664 dlc=1 data=90 ide=0 rtr=0 t_ms=500
P9 STEP n=1 t_ms=800
P9 INPUT id=665 dlc=1 data=01 ok=1 t_ms=800
"""
    cyan_end = """P9 SEEN id=665 dlc=1 data=0f t_ms=13200
P9 STEP n=15 t_ms=13201
P9 DONE drops=0 t_ms=13202
"""
    yellow_end = """P9 STEP n=15 t_ms=3800
P9 INPUT id=665 dlc=1 data=0f ok=1 t_ms=3800
P9 DONE drops=0 t_ms=3801
"""
    # Allow either logging order around STEP and keep the FF's own Cyan clock.
    for middle in ((marker, step, ff), (step, ff, marker)):
        text = cyan + "\n".join((*middle, rest)) + cyan_end
        results = grade(text, yellow + YELLOW + yellow_end)
        assert results["ready-beacon"]
        assert results["P9-08-empty-normal-timeout"]
        assert results["capture-end"]
        assert not grade(text.replace(marker + "\n", ""), yellow + YELLOW + yellow_end)[
            "P9-08-empty-normal-timeout"
        ]


def test_pre_release_cts_is_not_a_successful_retry():
    cyan = """P9 STEP n=8 t_ms=1000
P9 SEEN id=665 dlc=1 data=08 t_ms=1000
P9 SEEN id=661 dlc=8 data=1008919293949596 t_ms=1100
P9 SEEN id=665 dlc=1 data=f0 t_ms=1350
P9 RESTORE refused=20 t_ms=1350
P9 SEEN id=661 dlc=3 data=219798 t_ms=1500
P9 MSG instance=p9_normal size=8 data=9192939495969798 t_ms=1502
"""
    yellow = """P9 STEP n=8 t_ms=1000
P9 INPUT id=665 dlc=1 data=08 ok=1 t_ms=1000
P9 INPUT id=661 dlc=8 data=1008919293949596 ok=1 t_ms=1100
P9 INPUT id=665 dlc=1 data=f0 ok=1 t_ms=1350
P9 FRAME id=660 dlc=3 data=300100 ide=0 rtr=0 t_ms=1360
P9 INPUT id=661 dlc=3 data=219798 ok=1 t_ms=1500
"""
    assert grade(cyan, yellow)["P9-08-retry-control"]
    assert not grade(cyan, yellow.replace("1360", "1200"))["P9-08-retry-control"]


def test_overflow_retries_stop_before_tx_restores():
    cyan = """P9 STEP n=12 t_ms=1000
P9 SEEN id=665 dlc=1 data=0c t_ms=1000
P9 SEEN id=663 dlc=8 data=a11021d1d2d3d4d5 t_ms=1100
P9 ERROR instance=p9_extended cause=4 count=3 t_ms=1102
[W][isotp:226]: p9_extended: dropping expired flow control
P9 SEEN id=665 dlc=1 data=f1 t_ms=2250
P9 CHECK refused=40 t_ms=2250
P9 SEEN id=665 dlc=1 data=f0 t_ms=2400
P9 RESTORE refused=40 t_ms=2400
"""
    yellow = """P9 STEP n=12 t_ms=1000
P9 INPUT id=665 dlc=1 data=0c ok=1 t_ms=1000
P9 INPUT id=663 dlc=8 data=a11021d1d2d3d4d5 ok=1 t_ms=1100
P9 INPUT id=665 dlc=1 data=f1 ok=1 t_ms=2250
P9 INPUT id=665 dlc=1 data=f0 ok=1 t_ms=2400
"""
    expected = "P9-08-overflow-retry-expires"
    assert grade(cyan, yellow)[expected]
    assert not grade(cyan.replace("RESTORE refused=40", "RESTORE refused=44"), yellow)[
        expected
    ]
    assert not grade(
        cyan, yellow + "P9 FRAME id=662 dlc=4 data=c3320000 ide=0 rtr=0 t_ms=2405\n"
    )[expected]


def frame(can_id, data, time):
    return (
        f"P9 FRAME id={can_id} dlc={len(data) // 2} data={data} ide=0 rtr=0 t_ms={time}"
    )


@pytest.fixture
def passing_run():
    """Generate only the console records needed for a complete passing run."""
    cyan = [["P9 READY ok=1 t_ms=900"]]
    yellow = [[frame("664", "90", 4900)]]
    messages = {
        1: ("1112", "2122232425262728292a2b2c2d"),
        5: ("6162636465666768",),
        7: ("8182838485868788",),
        8: ("9192939495969798",),
        9: ("a1a2a3a4a5a6a7a8",),
        11: ("c7c8",),
    }
    errors = {
        3: (4, 1, 120),
        4: (2, 1, 1100),
        6: (2, 2, 1100),
        10: (2, 2, 1100),
        11: (9, 3, 250),
        12: (4, 3, 120),
    }
    for step, stimuli in enumerate((*P9["STIMULI"], ""), 1):
        # Distinct board clocks. The step spacing exceeds the timeout window.
        c_time = step * 2000
        y_time = c_time + 4000
        extended = step in {1, 2, 3, 6, 7, 12}
        instance = "p9_extended" if extended else "p9_normal"
        cyan.append([f"P9 STEP n={step} t_ms={c_time}"])
        yellow.append([f"P9 STEP n={step} t_ms={y_time}"])
        inputs = [("665", f"{step:02x}", 0)]
        for index, data in enumerate(stimuli.split(), 1):
            can_id = "663" if extended else "661"
            if data in ("f0", "f1"):
                can_id = "665"
            offset = {"f0": 1400 if step in (10, 12) else 350, "f1": 1250}.get(
                data, index * 100
            )
            inputs.append((can_id, data, offset))
        for can_id, data, offset in inputs:
            fields = f"id={can_id} dlc={len(data) // 2} data={data}"
            cyan[step].append(f"P9 SEEN {fields} t_ms={c_time + offset}")
            yellow[step].append(f"P9 INPUT {fields} ok=1 t_ms={y_time + offset}")
        if step in errors:
            cause, count, offset = errors[step]
            cyan[step].append(
                f"P9 ERROR instance={instance} cause={cause} count={count} t_ms={c_time + offset}"
            )
        for data in messages.get(step, ()):
            cyan[step].append(
                f"P9 MSG instance={instance} size={len(data) // 2} data={data} t_ms={c_time + 260}"
            )
        if 8 <= step <= 12:
            cyan[step].append(
                f"P9 RESTORE refused=20 t_ms={c_time + (1400 if step in (10, 12) else 350)}"
            )
        if step in (13, 14):
            size = 4096 if step == 13 else 65537
            cyan[step].append(f"P9 SEND size={size} refused=1 t_ms={c_time + 10}")
        if step in (1, 4, 5, 6, 7, 8):
            can_id, data = ("662", "c3300100") if extended else ("660", "300100")
            yellow[step].append(
                frame(can_id, data, y_time + (360 if step == 8 else 110))
            )
        if step == 1:
            yellow[step].append(frame("662", "c3300100", y_time + 420))
        if step == 3:
            yellow[step].append(frame("662", "c3320000", y_time + 110))
    cyan[12].extend(
        [
            "[W][isotp:226]: p9_extended: dropping expired flow control",
            "P9 CHECK refused=20 t_ms=25250",
        ]
    )
    cyan[15].extend(
        [
            "P9 COUNT instance=p9_normal rx=4 errors=3 ignored=2 tx=0 refused=2",
            "P9 COUNT instance=p9_extended rx=3 errors=3 ignored=6 tx=0 refused=0",
            "P9 DONE drops=0 t_ms=30010",
        ]
    )
    yellow[15].append("P9 DONE drops=0 t_ms=34010")
    return {"cyan": cyan, "yellow": yellow}


def failed_rows(run):
    texts = [
        "\n".join(line for step in run[board] for line in step)
        for board in ("cyan", "yellow")
    ]
    return {name for name, passed in grade(*texts).items() if not passed}


@pytest.mark.parametrize(
    ("target", "board", "step", "before", "after"),
    [
        (
            "P9-03-address-A",
            "yellow",
            1,
            frame("662", "c3300100", 6110),
            frame("662", "a1300100", 6110),
        ),
        ("P9-03-address-B", "yellow", 2, None, frame("662", "c3300100", 8220)),
        ("P9-03-overflow", "yellow", 3, frame("662", "c3320000", 10110), None),
        ("P9-03-overflow", "yellow", 3, None, frame("662", "c3320000", 10120)),
        (
            "P9-03-overflow",
            "cyan",
            3,
            None,
            "P9 ERROR instance=p9_extended cause=4 count=2 t_ms=6130",
        ),
        (
            "P9-08-empty-normal-timeout",
            "yellow",
            4,
            None,
            frame("660", "300100", 12210),
        ),
        (
            "P9-08-empty-normal-timeout",
            "cyan",
            4,
            "P9 ERROR instance=p9_normal cause=2 count=1 t_ms=9100",
            "P9 ERROR instance=p9_normal cause=2 count=1 t_ms=8999",
        ),
        (
            "P9-08-empty-extended-timeout",
            "cyan",
            6,
            "P9 ERROR instance=p9_extended cause=2 count=2 t_ms=13100",
            "P9 ERROR instance=p9_extended cause=2 count=2 t_ms=13251",
        ),
        (
            "P9-08-empty-extended-timeout",
            "yellow",
            6,
            None,
            frame("662", "c3300100", 16210),
        ),
        (
            "P9-08-empty-normal-recovery",
            "cyan",
            5,
            "P9 MSG instance=p9_normal size=8 data=6162636465666768 t_ms=10260",
            None,
        ),
        (
            "P9-08-empty-extended-recovery",
            "cyan",
            7,
            "P9 MSG instance=p9_extended size=8 data=8182838485868788 t_ms=14260",
            None,
        ),
        ("P9-08-retry-control", "yellow", 8, frame("660", "300100", 20360), None),
        ("P9-08-refused-complete", "yellow", 9, None, frame("660", "300100", 22360)),
        ("P9-08-refused-timeout", "yellow", 10, None, frame("660", "300100", 25410)),
        ("P9-08-refused-replace-SF", "yellow", 11, None, frame("660", "300100", 26360)),
        (
            "P9-08-overflow-retry-expires",
            "yellow",
            12,
            None,
            frame("662", "c3320000", 29410),
        ),
        (
            "P9-08-overflow-retry-expires",
            "cyan",
            12,
            "P9 RESTORE refused=20 t_ms=25400",
            "P9 RESTORE refused=21 t_ms=25400",
        ),
        (
            "P9-08-zero-TX-4096",
            "yellow",
            13,
            None,
            frame("660", "1000e1e1e1e1e1e1", 30020),
        ),
        ("P9-08-zero-TX-65537", "yellow", 14, None, frame("660", "01e1", 32020)),
        (
            "final-counters",
            "cyan",
            15,
            "P9 COUNT instance=p9_extended rx=3 errors=3 ignored=6 tx=0 refused=0",
            "P9 COUNT instance=p9_extended rx=3 errors=4 ignored=6 tx=0 refused=0",
        ),
    ],
)
def test_one_mutated_record_fails_only_its_dut_check(
    passing_run, target, board, step, before, after
):
    assert not failed_rows(passing_run)
    records = passing_run[board][step]
    if before is None:
        records.append(after)
    elif after is None:
        records.remove(before)
    else:
        records[records.index(before)] = after
    assert failed_rows(passing_run) == {target}


def test_replacement_sf_before_superseded_error_fails(passing_run):
    assert not failed_rows(passing_run)
    records = passing_run["cyan"][11]
    error = next(i for i, record in enumerate(records) if record.startswith("P9 ERROR"))
    message = next(i for i, record in enumerate(records) if record.startswith("P9 MSG"))
    records[error], records[message] = records[message], records[error]
    assert failed_rows(passing_run) == {"P9-08-refused-replace-SF"}

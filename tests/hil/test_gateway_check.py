"""Grader of script/hil/gateway_check.py on synthetic consoles."""

from pathlib import Path
import runpy

import pytest

G = runpy.run_path(
    str(Path(__file__).resolve().parents[2] / "script/hil/gateway_check.py")
)


def consoles():
    cyan = [f"GWC STEP n={n}" for n in range(2, 27)]
    yellow, purple = [], []
    seq = 0
    for step, override in G["E2E_STEPS"].items():
        for _ in range(40):
            seq += 1
            src = bytearray([step, 1, 2, seq, seq * 37 % 256, 3, 1, 0])
            src[7] = G["crc_j1850"](src[:7])
            cyan.append(f"GWC E2E step={step} d={src.hex()}")
            purple.append(f"GWP E2E d={G['forwarded'](src, override).hex()}")
            yellow.append(f"GWY MOTO v={(src[4] << 2) | (src[5] >> 6)}")
    counts = {1: 400}
    for boot, (_, phys, inv, reboot) in enumerate(G["RESTORE"], 2):
        counts[reboot], counts[reboot + 1] = (300, 400) if phys else (0, 0)
        yellow.append(
            f"GWY S step={reboot + 1} boot={boot} inv={inv} en={phys} "
            f"fwd={400 if phys else 0} dis={0 if phys else 400} busoff1=0 busoff2=0"
        )
    cyan += [f"GWC BL step={n} v=4.40" for n in range(2, 8)]
    yellow.extend(
        f"GWY LF step=22 f=0x40{n & 7} [8] " + " ".join([f"{n:02X}"] * 8)
        for n in range(60)
    )
    for n in range(1, 121):
        data = bytes([0, n, 0xFF, 255 - n, 0x11, 0x22, 0x33, 0x44]).hex()
        yellow += [f"GWY NOW d={data}", f"GWY LATER d={data}"]
    cyan += ["GWC DLY sent=120", "GWC HOOK sent=50", "GWC DONE stream=9 e2e=120"]
    yellow += ["GWY RAW step=18 rtr=0 dlc=8"] + ["GWY RAW step=18 rtr=1 dlc=0"] * 10
    yellow.append("GWY DEC step=18 v=7")
    plain = [(19, "42.0")] + [(20, "43.0")] * 4
    for kind, rows in {
        "plain": plain,
        "timeout": [(19, "42.0")] * 38 + [(21, "nan")],
        "window": [(19, "42.0")] * 7,
        "sample": [(19, "42.0")] * 8,
        "throttle": [(19, "42.0")] * 7,
    }.items():
        yellow += [f"GWY F k={kind} step={s} v={v}" for s, v in rows]
    yellow += [
        "GWY CTL ok=1",
        "GWY T hook=50 seq_n=900 gaps=0 overflow=0 ot_calls=20 ot_ok=0 ot_refused=20",
        "GWY S step=26 boot=5 inv=0 en=1 fwd=9 dis=0 busoff1=0 busoff2=0",
    ]
    table = "".join(f"{step}:{n}," for step, n in counts.items())
    purple += [
        f"GWP T step=26 c={table}",
        "GWP X rejected=0 off_task=0 control=1 other=0",
    ]
    return {
        "cyan": "\n".join(cyan),
        "yellow": "\n".join(yellow),
        "purple": "\n".join(purple),
    }


def failed(logs):
    return {row for row, passed, _ in G["verdicts"](logs) if not passed}


def test_clean_consoles_pass():
    assert failed(consoles()) == set()


@pytest.mark.parametrize(
    ("board", "old", "new", "row"),
    [
        ("cyan", "GWC STEP n=7\n", "", "capture"),
        ("purple", "GWP E2E d=0fbc", "GWP E2E d=0fbd", "74-crc"),
        ("yellow", "GWY MOTO v=", "GWY MOTO v=9", "74-motorola-decode"),
        ("purple", "3:0,", "3:1,", "04-restore-off"),
        ("yellow", "boot=4 inv=1 en=0", "boot=4 inv=1 en=1", "04-restore-off-inverted"),
        ("yellow", "[8] 05 05", "[8] 05 06", "12-snapshot-consistency"),
        ("yellow", "GWY LATER d=0001", "GWY LATER d=0002", "04-delayed-on-frame"),
        ("yellow", "GWY DEC step=18 v=7", "GWY DEC step=18 v=0", "12-rtr-no-decode"),
        ("purple", "off_task=0", "off_task=1", "12-off-task-inject"),
        ("yellow", "gaps=0", "gaps=1", "12-ring-depth-48"),
        (
            "yellow",
            "k=timeout step=21 v=nan",
            "k=timeout step=20 v=1",
            "12-filter-timeout",
        ),
        ("yellow", "busoff1=0", "busoff1=-1", "12-healthy-boot"),
    ],
)
def test_one_defect_fails_its_row(board, old, new, row):
    logs = consoles()
    assert old in logs[board]
    logs[board] = logs[board].replace(old, new, 1)
    assert row in failed(logs)


def test_pass_through_step_rejects_an_override():
    logs = consoles()
    lines = logs["purple"].splitlines()
    source = bytes.fromhex(logs["cyan"].split("GWC E2E step=16 d=")[1][:16])
    lines[40] = f"GWP E2E d={G['forwarded'](source, 341).hex()}"
    logs["purple"] = "\n".join(lines)
    assert failed(logs) == {"74-set-signal"}


def test_delayed_frames_may_swap_but_not_repeat():
    logs = consoles()
    later = [x for x in logs["yellow"].splitlines() if "LATER" in x][:2]
    swap = logs["yellow"].replace(later[0], "@").replace(later[1], later[0])
    logs["yellow"] = swap.replace("@", later[1])
    assert failed(logs) == set()
    logs["yellow"] = swap.replace("@", later[0])
    assert failed(logs) == {"04-delayed-on-frame"}


def test_empty_consoles_fail_every_row_without_raising():
    rows = list(G["verdicts"](dict.fromkeys(G["BOARDS"], "")))
    assert not any(passed for _, passed, _ in rows)


def test_missing_logs_exit_1(tmp_path, capsys):
    assert G["main"](["grade", str(tmp_path)]) == 1
    assert "capture-files" in capsys.readouterr().out

"""CCP bench grader coverage with synthetic Cyan and Yellow consoles."""

from pathlib import Path
import runpy

import pytest

ROOT = Path(__file__).resolve().parents[2]
CCP = runpy.run_path(str(ROOT / "script/hil/ccp_check.py"))
DAQ, READ, STOP = CCP["DAQ"], CCP["READ"], CCP["STOP"]
REFUSALS = 80


def consoles():
    cyan = [
        "CCPC READY clean=1 rail=1 foreign=0 listen_ms=11000",
    ]
    yellow = []
    counter = 0

    def cro(n, body, dtos=0):
        nonlocal counter
        data = body[:2] + f"{counter % 256:02x}" + body[2:]
        counter += 1
        yellow.append(f"CCPC CRO n={n} data={data} dtos={dtos}")

    def daq(n, ok=1, warn=0):
        cyan.append(
            f"\x1b[0;32m[I][ccpc]: CCPC DAQ n={n} ok={ok} anchor=5 frames=5 "
            f"values=333aa3 warn={warn}\x1b[0m"
        )

    for n in range(1, 13):
        cyan.append(f"CCPC STEP n={n}")
        yellow.append(f"CCPC STEP n={n}")
        streaming, dtos = 0, 9
        if n == 1:
            for body in READ:
                cro(n, body)
            cyan.append(f"CCPC READ n=1 connected=1 data={CCP['READ_REPLIES']} warn=0")
        elif 2 <= n <= 9:
            for body in DAQ:
                if n == 9 and body == STOP:
                    cyan.extend(
                        ["CCP command 0x08 refused: CAN port cannot transmit"]
                        * REFUSALS
                    )
                    cyan.append(
                        "CCP DAQ teardown START_STOP_ALL deferred: send refused"
                    )
                    counter += REFUSALS
                cro(n, body, dtos=5 if body == STOP else 0)
            failed = {3: "START_STOP_ALL", 5: "SET_S_STATUS", 7: "START_STOP_ALL"}
            if n in failed:
                cyan.append(f"CCP DAQ cleanup failed at teardown {failed[n]}; x")
            if n == 7:
                streaming, dtos = 1, 70
            daq(n, ok=int(n not in failed and n != 9), warn=int(n in failed))
            if n == 9:
                cyan.append("CCPC END n=9 warn=0")
        elif n == 10:
            cyan.append("CCP write command 0x11 refused: allow_write is false")
            cyan.extend(["CCP write command 0x0C refused: allow_write is false"] * 2)
        elif n == 11:
            cro(n, CCP["CAL_PAGE"])
            cyan.append("CCPC RSP n=11 cmd=11 rc=0")
        else:
            cyan.append("CCPC DONE drops=0 foreign=0")
            yellow.append("CCPC DONE drops=0 foreign=0")
        yellow.append(f"CCPC SLAVE n={n} streaming={streaming} dtos={dtos} blocked=0")
    return "\n".join(cyan), "\n".join(yellow)


def graded(cyan, yellow):
    return {row: verdict for row, verdict, _ in CCP["verdicts"](cyan, yellow)}


def failures(cyan, yellow):
    return [row for row, verdict in graded(cyan, yellow).items() if verdict == "FAIL"]


def test_good_consoles_pass_and_host_rows_are_skipped():
    result = graded(*consoles())
    assert list(result.values()).count("PASS") == len(CCP["CHECKS"])
    assert list(result.values()).count("SKIP") == len(CCP["HOST_PROVEN"])


def test_named_host_tests_exist():
    host = (ROOT / "tests/host/test_glue_transport_runtime.cpp").read_text()
    host += (ROOT / "tests/host/test_glue_ccp_spec.cpp").read_text()
    for _, names in CCP["HOST_PROVEN"]:
        for name in names.split(", "):
            assert f"TEST({name})" in host


@pytest.mark.parametrize(
    "old, new",
    [
        ("clean=1", "clean=0"),
        ("listen_ms=11000", "listen_ms=40"),
        ("CCPC DONE drops=0", "CCPC DONE drops=3"),
    ],
)
def test_a_dirty_run_fails_every_row(old, new):
    cyan, yellow = consoles()
    assert len(failures(cyan.replace(old, new), yellow)) == len(CCP["CHECKS"])


@pytest.mark.parametrize(
    "side, old, new, row",
    [
        ("cyan", CCP["READ_REPLIES"], "00" * 15, "P9-03 configured read"),
        (
            "cyan",
            "DAQ n=2 ok=1",
            "DAQ n=2 ok=0",
            "P9-03 DAQ read, templated DTO ID",
        ),
        (
            "cyan",
            "failed at teardown SET_S_STATUS; x",
            (
                "failed at teardown SET_S_STATUS; x\n"
                "CCP DAQ cleanup failed at teardown SET_S_STATUS; x"
            ),
            "P9-03 failed status reply",
        ),
        ("yellow", "n=7 streaming=1", "n=7 streaming=0", "#322-1 reproduced"),
        (
            "cyan",
            "CCP command 0x08 refused: CAN port cannot transmit\n",
            "",
            "#322-4 reproduced",
        ),
        (
            "yellow",
            "CCPC STEP n=10",
            "CCPC STEP n=10\nCCPC CRO n=10 data=0c0040 dtos=0",
            "P9-15 allow_write false",
        ),
        ("cyan", "cmd=11 rc=0", "cmd=11 rc=51", "P9-15 allow_write true"),
    ],
)
def test_each_row_can_fail(side, old, new, row):
    logs = dict(zip(("cyan", "yellow"), consoles(), strict=True))
    assert old in logs[side]
    logs[side] = logs[side].replace(old, new, 1)
    assert failures(**logs) == [row]


def test_empty_consoles_and_missing_files_exit_nonzero(tmp_path, capsys):
    assert len(failures("", "")) == len(CCP["CHECKS"])
    assert CCP["main"](["grade", str(tmp_path)]) == 1
    for board, log in zip(("cyan", "yellow"), consoles(), strict=True):
        (tmp_path / f"{board}.log").write_text(log)
    assert CCP["main"](["grade", str(tmp_path)]) == 0
    assert "SKIP" in capsys.readouterr().out

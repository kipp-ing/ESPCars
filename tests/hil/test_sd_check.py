"""Recorded-shape synthetic evidence for the Yellow SD campaign."""

import argparse
from pathlib import Path
import runpy
from types import SimpleNamespace

import pytest

SCRIPT = Path(__file__).resolve().parents[2] / "script/hil/sd_check.py"
with pytest.MonkeyPatch.context() as patch:
    patch.syspath_prepend(str(SCRIPT.parent))
    SD = runpy.run_path(str(SCRIPT))
MAC = SD["MAC"]
ELF = "0123456789abcdef"
BUILD = 1_800_000_000
BUILD_US = BUILD * 1_000_000
OPEN_US = 100_000
SYNC_US = 2_000_000
SYNC_UTC = BUILD_US + 52_000_321
STATS = (
    "[I][sd_logger:4436]: records=80 dropped=0 tap_dropped=0 text_dropped=0 "
    "card_dropped=0 bytes=5120 file=L0000001 index_refused=0 mounted=1 capacity=ok tap_hw=6 ring_hw=16"
)

FORMAT_CONSOLE = [
    "[I][sd_logger:1446]: confine format: remounting",
    "[I][sd_logger:1668]: logging to /sd/L0000001.LOG",
    "[I][sd_logger:1500]: confine format complete: 419430400 B volume; self-test passed",
]


def clock(t, utc, label):
    return f"#clock,@{t:X},{utc:X},{label}\n"


def anchor(t, utc):
    return f"#utc,{t:X},{utc:X}\n"


def trace(seq):
    return (
        f"#write_index_start,{seq + 1},dropped,0\n{SD['TRACE_HEADER']}\n"
        f"{seq},{seq * 42},sdlog_wr,24,17,512,512,0,0,0,0\n"
        f"#write_index_end,{seq + 1},dropped,0\n"
    )


@pytest.fixture
def capture(tmp_path):
    def logfile(key, seq, clocks, close):
        path = tmp_path / f"{key}.log"
        path.write_text(
            f"#sdlog,2,{seq},@{OPEN_US:X},2026.11.0\n"
            f"#ident,id=mr-yellow-sd-wifi,mac={MAC.lower()},elf={ELF},cfg=5eed1234\n"
            f"{clocks}C1,@{SYNC_US + 2:X},1A2,0011223344556677\n"
            f"#close,@{SYNC_US + 3:X},{close}\n",
            encoding="utf-8",
        )
        return str(path)

    def console(reason, seq):
        return [
            f"[I][sd_logger:1700]: logging to /sd/L{seq:07d}.LOG",
            f"[I][sd_check:041]: boot reset={reason} build={BUILD}",
            "[I][sd_check:042]: heap setup=120000/60000",
            f"[C][sd_logger:4534]:   ident: mac={MAC.lower()} elf={ELF} cfg=5eed1234",
            f"[C][wifi:1772]:   Local MAC: {MAC}",
            "[I][sd_logger:2227]: clock: files state est/build",
            STATS,
            "[I][sd_check:043]: heap load=115000/57000",
            STATS.replace("records=80", "records=5500"),
        ]

    cold_open = clock(OPEN_US, BUILD_US + OPEN_US, "est,build")
    real_sync = anchor(SYNC_US, SYNC_UTC) + clock(SYNC_US + 1, SYNC_UTC + 1, "utc,sync")
    warm_utc = SYNC_UTC - (SYNC_US - OPEN_US) - 25_000
    warm_open = anchor(OPEN_US, warm_utc) + clock(OPEN_US, warm_utc, "utc,warm")
    files = {
        "first": logfile("first", 1, cold_open + real_sync, "rotate"),
        "warm": logfile("warm", 3, warm_open + real_sync, "rotate"),
        "torn": logfile("torn", 4, warm_open, "recovered"),
        "torn_again": logfile("torn_again", 4, warm_open, "recovered"),
        "en_first": logfile(
            "en_first", 5, clock(OPEN_US, SYNC_UTC, "est,card,4"), "clean"
        ),
        "ota_old": logfile("ota_old", 6, warm_open, "clean"),
    }
    length = Path(files["first"]).stat().st_size
    return {
        "complete": True,
        "format_console": FORMAT_CONSOLE.copy(),
        "boots": {
            name: console(reason, seq)
            for seq, (name, reason) in enumerate(
                zip(SD["BOOTS"], [1, 3, 1, 3, 3, 3], strict=True), 1
            )
        },
        "files": files,
        "sdlog_check": {
            key: SD["cmd_check"](
                argparse.Namespace(files=[path], strict=True, verbose=False)
            )
            for key, path in files.items()
        },
        "fetch_errors": {},
        "fleet_exit": 0,
        "fleet_result": "ok",
        "en_target": "L0000004.LOG",
        "en_writing": [35, 91],
        "en_recovery_console": [
            "boot: L0000004.LOG had no #close (power cut) — sealed"
        ],
        "torn_status": {"torn_unsealed": 0, "dropped": 0},
        "ota_writing": [50, 110],
        "ota_exit": 0,
        "ota_console": [
            "[W][sd_logger:4199]: closing log (clean): 500 records, 0 dropped"
        ],
        "transfer": {
            "seconds": 2.7,
            "overlap": True,
            "status_ms": 2900.5,
            "records_before": 80,
            "records_after": 880,
            "bytes": length,
            "expected_bytes": length,
            "error": None,
        },
        "traces": [trace(i) for i in range(3)],
        "trace_console": [],
        "trace_records": [80, 1200],
        "freeze": {
            "before": True,
            "after": False,
            "records_before": 30,
            "records_after": 55,
        },
        "ref_heap": [180_000, 110_000, 165_000, 90_000],
    }


def update_file(capture, key, old, new, *, count=-1):
    path = Path(capture["files"][key])
    text = path.read_text(encoding="utf-8")
    assert old in text
    path.write_text(text.replace(old, new, count), encoding="utf-8")


def test_clean_campaign(capture):
    assert set(capture["sdlog_check"].values()) == {0}
    results = SD["grade"](capture)
    assert {key for key, row in results.items() if row["result"] == "PASS"} == {
        "I1",
        "H1",
        "H2",
        "H3",
        "H7",
        "F2c",
        "OTA",
        "P9-10",
        "P9-11",
        "Global drops",
    }
    assert results["P9-16"]["result"] == "REPORT"
    assert results["P9-16"]["evidence"]["minimum_delta"]["load"] == [-50_000, -33_000]
    assert results["H7"]["evidence"]["en"]["kept_clock"] is False


def test_refuse_when_format_is_not_confirmed(capture):
    capture["format_console"].pop()
    with pytest.raises(SD["Refused"], match="format not confirmed on the console"):
        SD["grade"](capture)


@pytest.mark.parametrize(("reason", "result"), [(1, "FAIL"), (2, "PASS"), (3, "FAIL")])
def test_h1_retained_clock_requires_compatible_en_reason(capture, reason, result):
    initial = capture["boots"]["initial"]
    initial[1] = f"[I][sd_check:041]: boot reset={reason} build={BUILD}"
    initial[5] = initial[5].replace("est/build", "utc/warm")
    warm_utc = BUILD_US + OPEN_US + 123
    update_file(
        capture,
        "first",
        clock(OPEN_US, BUILD_US + OPEN_US, "est,build"),
        anchor(OPEN_US, warm_utc) + clock(OPEN_US, warm_utc, "utc,warm"),
    )
    row = SD["grade"](capture)["H1"]
    assert row["result"] == result
    assert row["evidence"]["esp_reset_reason"] == reason


def test_h1_card_floor_is_projected_from_formatter_file(capture, tmp_path):
    previous = tmp_path / "L0000001.LOG"
    previous.write_text(
        clock(100, BUILD_US + 100, "est,build")
        + "#drop,@C8,ring,1\n#close,@12C,recovered\n",
        encoding="utf-8",
    )
    capture["files"]["formatted"] = str(previous)
    initial = capture["boots"]["initial"]
    initial[5] = initial[5].replace("est/build", "est/card")
    initial.insert(
        5,
        "[I][sd_logger:2223]: clock: power-on, card floor from L0000001 (est/build), read in 1 ms",
    )
    update_file(
        capture,
        "first",
        clock(OPEN_US, BUILD_US + OPEN_US, "est,build"),
        clock(OPEN_US, BUILD_US + 200 + OPEN_US, "est,card,1"),
    )
    assert SD["grade"](capture)["H1"]["result"] == "PASS"
    update_file(capture, "first", ",est,card,1", ",est,card,2")
    assert SD["grade"](capture)["H1"]["result"] == "FAIL"


@pytest.mark.parametrize(
    ("check", "break_evidence"),
    [
        ("I1", lambda cap: update_file(cap, "first", f"elf={ELF}", f"elf={ELF[:9]}")),
        (
            "H1",
            lambda cap: update_file(
                cap, "first", f"{BUILD_US + OPEN_US:X}", f"{BUILD_US:X}"
            ),
        ),
        (
            "H2",
            lambda cap: update_file(
                cap,
                "first",
                anchor(SYNC_US, SYNC_UTC)
                + clock(SYNC_US + 1, SYNC_UTC + 1, "utc,sync"),
                anchor(SYNC_US, SYNC_UTC - 321)
                + clock(SYNC_US + 1, SYNC_UTC - 320, "utc,sync"),
            ),
        ),
        (
            "H3",
            lambda cap: update_file(
                cap,
                "warm",
                anchor(SYNC_US, SYNC_UTC)
                + clock(SYNC_US + 1, SYNC_UTC + 1, "utc,sync"),
                anchor(500_000, SYNC_UTC) + clock(500_001, SYNC_UTC + 1, "utc,sync"),
            ),
        ),
        (
            "H7",
            lambda cap: cap["boots"]["sw"].__setitem__(
                1, f"[I][sd_check:041]: boot reset=7 build={BUILD}"
            ),
        ),
        (
            "F2c",
            lambda cap: update_file(
                cap, "torn_again", "0011223344556677", "0011223344556688"
            ),
        ),
        ("OTA", lambda cap: update_file(cap, "ota_old", ",clean\n", ",rotate\n")),
        ("P9-10", lambda cap: cap["transfer"].update(bytes=8)),
        ("P9-11", lambda cap: cap["freeze"].update(after=True)),
        (
            "Global drops",
            lambda cap: cap["boots"]["recheck"].append(
                STATS.replace("tap_dropped=0", "tap_dropped=1")
            ),
        ),
    ],
)
def test_mutations_fail(capture, check, break_evidence):
    break_evidence(capture)
    assert SD["grade"](capture)[check]["result"] == "FAIL"


@pytest.mark.parametrize(
    "trace_error",
    ["watchdog", "partial", "reset"],
)
def test_trace_defects_fail(capture, trace_error):
    if trace_error == "watchdog":
        capture["trace_console"] = ["E task_wdt: Task watchdog got triggered"]
    elif trace_error == "partial":
        capture["traces"][1] = capture["traces"][1].split("#write_index_end")[0]
    else:
        capture["boots"]["ota"].append(f"[I][sd_check:041]: boot reset=7 build={BUILD}")
    assert SD["grade"](capture)["P9-11"]["result"] == "FAIL"


def test_trace_detects_overwritten_row():
    body = trace(10).replace("10,420,sdlog_wr", "11,0,")
    assert SD["trace_rows"](body)[:2] == (0, 1)


def test_heap_is_report_only_without_reference_or_samples(capture):
    capture["ref_heap"] = None
    for lines in capture["boots"].values():
        lines[:] = [line for line in lines if "heap " not in line]
    result = SD["grade"](capture)["P9-16"]
    assert result["result"] == "REPORT"
    assert result["evidence"]["minimum_delta"] == {}


@pytest.mark.parametrize(
    "reason", ["missing boot", "truncated stats", "short transfer"]
)
def test_refuse_incomplete_capture(capture, reason):
    if reason == "missing boot":
        del capture["boots"]["en"]
    elif reason == "truncated stats":
        capture["boots"]["en"].append(STATS.split("card_dropped", maxsplit=1)[0])
    else:
        capture["transfer"]["overlap"] = False
    with pytest.raises(SD["Refused"]):
        SD["grade"](capture)


def test_reset_windows_keep_upload_stats_and_next_boot(tmp_path):
    console = SimpleNamespace(lines=[STATS] * 2, error=None)
    run = SD["Campaign"](
        SimpleNamespace(out=tmp_path, host=None, ref_heap=None), console
    )
    old_rotation = "[I][sd_logger:1700]: logging to /sd/L0000008.LOG"
    closing = "[W][sd_logger:4199]: closing log (clean): 500 records, 0 dropped"
    boot_open = "[I][sd_logger:1700]: logging to /sd/L0000009.LOG"
    diagnostics = "[W][app:415]: sd_logger did not complete teardown within 1000 ms"

    def upload():
        console.lines.extend(
            [
                STATS,
                old_rotation,
                closing,
                diagnostics,
                "[capture] detached",
                "[I][sd_logger:2220]: clock: files state utc/warm",
                boot_open,
                f"[I][sd_check:041]: boot reset=3 build={BUILD}",
            ]
        )

    assert run.transition("recheck", upload) == [closing, diagnostics]
    assert run.boots["recheck"] == [STATS] * 3 + [old_rotation]
    assert boot_open in run.lines()
    assert old_rotation not in run.lines()


def test_transfer_polls_after_response_starts(tmp_path, monkeypatch):
    transfer = SD["measure_transfer"]
    served = tmp_path / "L0000001.LOG"
    served.write_bytes(b"test bytes")
    from threading import Event

    status_called = Event()
    reads = []

    class FakeCollector:
        finished = None
        seconds = 2.8

        def __init__(self, _base, _dest, started):
            self.started = started

        def fetch(self, _chunk):
            assert reads == [0]
            self.started.set()
            assert status_called.wait(2)
            self.finished = SD["time"].monotonic()
            return served

    def status():
        reads.append(len(reads))
        if len(reads) == 2:
            status_called.set()
        return {"records": 100 + len(reads)}

    monkeypatch.setitem(transfer.__globals__, "TimedCollector", FakeCollector)
    path, evidence = transfer(
        "http://fake-yellow",
        tmp_path,
        SimpleNamespace(
            name=served.name,
            size=served.stat().st_size,
        ),
        status,
    )
    assert path == served and evidence["overlap"] and evidence["status_ms"] is not None
    assert evidence["records_after"] > evidence["records_before"]


def test_transfer_status_retry_after_pull_is_no_overlap(monkeypatch, tmp_path):
    # A status try that fails during the pull, answered only after it, measured nothing.
    transfer = SD["measure_transfer"]
    served = tmp_path / "L0000001.LOG"
    served.write_bytes(b"test bytes")
    from threading import Event

    failed = Event()
    fetched = Event()
    reads = []

    class FakeCollector:
        finished = None
        seconds = 2.8

        def __init__(self, _base, _dest, started):
            self.started = started

        def fetch(self, _chunk):
            self.started.set()
            assert failed.wait(2)
            self.finished = SD["time"].monotonic()
            fetched.set()
            return served

    def status():
        reads.append(len(reads))
        if len(reads) == 2:
            failed.set()
            raise OSError("timed out")
        return {"records": 100 + len(reads)}

    monkeypatch.setitem(transfer.__globals__, "TimedCollector", FakeCollector)
    # The retry backoff outlasts the pull.
    monkeypatch.setattr(SD["time"], "sleep", lambda _s: fetched.wait(2))
    _path, evidence = transfer(
        "http://fake-yellow",
        tmp_path,
        SimpleNamespace(name=served.name, size=served.stat().st_size),
        status,
    )
    assert evidence["status_errors"] == ["timed out"]
    assert not evidence["overlap"]


@pytest.mark.parametrize("kept_line", [True, False])
def test_h3_c12_kept_basis_without_sync_line(capture, kept_line):
    # An SNTP sync within the C12 tolerance leaves the warm file utc/warm for its whole life.
    update_file(
        capture,
        "warm",
        anchor(SYNC_US, SYNC_UTC) + clock(SYNC_US + 1, SYNC_UTC + 1, "utc,sync"),
        "",
    )
    capture["boots"]["sw"].append(
        "[D][sntp:099]: Synchronized time: 2026-12-19 19:29:43"
    )
    if kept_line:
        capture["boots"]["sw"].append(
            "[I][sd_logger:1870]: clock: a time-sync callback left the clock where it was"
            " — not a sync, the basis stands"
        )
    row = SD["grade"](capture)["H3"]
    assert row["result"] == ("PASS" if kept_line else "FAIL")
    assert row["evidence"]["c12_confirmed"] is kept_line


def test_open_line_with_task_tag():
    line = "[I][sd_logger:1668][sdlog_wr]: logging to /sdcard/L0000004.LOG"
    assert SD["OPEN"].search(line).group(1) == "L0000004.LOG"

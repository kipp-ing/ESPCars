"""U13 grader coverage with synthetic, unsynchronized Cyan and Yellow consoles."""

import csv
from pathlib import Path
import runpy

import pytest

P9 = runpy.run_path(str(Path(__file__).resolve().parents[2] / "script/hil/uds_p9.py"))
CATALOGS = P9["catalog_crcs"]()
sf = P9["sf"]
FC = "300164ffffffffff"
VOLTAGE, STATE, TEMPERATURE = "220101", "22d000", "220102"
VOLTAGE_FIELD = "DT_Mini_Voltage_Maximum_Cell"
TEMP_FIELD = "DT_Mini_Temperature_Maximum"


def step_fixture(variant, n, c_start, y_start, counts, pending_errors):
    events_c, events_y = [], []
    ready = counts["ready"]

    def seen(data, at=35):
        events_y.append(
            (
                at,
                f"U13 SEEN n={n} id=7e7 data={data} ide=0 rtr=0 t_ms={y_start + at}",
            )
        )

    def stimulate(data, at):
        events_y.append((at, f"U13 INPUT n={n} ok=1 data={data} t_ms={y_start + at}"))

    def error(nrc, reason, at=40):
        events_c.append(
            (at, f"U13 ERROR n={n} nrc={nrc} t_ms={c_start + at} what={reason}")
        )
        if (n, nrc) in ((2, 33), (3, 49)):
            pending_errors.append((c_start + at + 3200, nrc, reason))

    def value(field, at=45):
        events_c.append(
            (
                at,
                f"U13 VALUE n={n} nrc=0 valid=1 value=7 t_ms={c_start + at} what={field}",
            )
        )

    def warn(on, at):
        events_c.append((at, f"U13 WARN n={n} set={on} t_ms={c_start + at}"))

    def request(payload, at=35, controls=0, accepted=True):
        seen(sf(payload), at)
        for i in range(controls):
            seen(FC, at + 10 + i * 120)
        counts["tx"] += 1
        counts["ok"] += accepted

    if not ready:
        if n in {5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, *range(16, 24)}:
            error(0, "catalog or ECU unavailable; request refused, no transmission")
    elif n == 1:
        if variant == "unsafe":
            error(0, "group is not SAFE_READ; request refused, no transmission")
            counts["suspended"] += 1
        for at in (35, 435, 835, 1235, 1635):
            if variant != "unsafe":
                request(VOLTAGE, at)
                value(VOLTAGE_FIELD, at + 4)
            request(STATE, at + 6)
    elif n == 2:
        if variant != "unsafe":
            request(VOLTAGE, accepted=False)
            error(33, "negative response")
            counts["nrc"] += 1
            counts["last"] = 33
            for at in (840, 1240, 1640):
                request(VOLTAGE, at)
                value(VOLTAGE_FIELD, at + 4)
        for at in (55, 455, 855, 1255, 1655):
            request(STATE, at)
    elif n == 3:
        if variant != "unsafe":
            request(VOLTAGE, accepted=False)
            error(49, "group unsupported")
            counts["nrc"] += 1
            counts["last"] = 49
            counts["suspended"] += 1
        for at in (55, 455, 855, 1255, 1655):
            request(STATE, at)
            value("PRES_Mini_State", at + 4)
    elif n == 4:
        request(STATE, accepted=False)
        error(49, "group unsupported")
        counts["nrc"] += 1
        counts["last"] = 49
        counts["suspended"] += 1
    elif n in (5, 15):
        request(TEMPERATURE, controls=1)
        value(TEMP_FIELD, 55)
        if n == 15:
            warn(0, 56)
    elif n == 6:
        request("31010300")
    elif n == 7:
        request("22f190")
    elif n == 8:
        request("22f18c")
    elif n == 9:
        error(0, "raw request outside 1..32 bytes; request refused, no transmission")
    elif n == 10:
        error(
            0,
            "raw request exceeds isotp max_message_size; request refused, no transmission",
        )
    elif n == 11:
        seen("101b" + "22" * 6)
        for i, at in enumerate((40, 142, 244), 1):
            seen(f"2{i}" + "22" * 7, at)
        error(0, "response timeout (on demand)", 394)
        counts["timeout"] += 1
        counts["tx"] += 1
    elif n in (12, 13):
        request("220208")
        if n == 12:
            payloads = (
                "10186202080f000f",
                "21100f200f300000",
                "2200000000000000",
                "2300000000",
            )
            offsets = (55, 175, 295, 415)
            ff = offsets[0]
        else:
            payloads = (
                "037f2278",
                "037f2278",
                "1018620209000000",
                "2100000000000000",
                "2200000000000000",
                "2300000000",
                "100b6202080f000f",
                "21100f200f30",
            )
            offsets = (55, 275, 335, 455, 575, 695, 1085, 1205)
            ff = offsets[2]
            seen(FC, 1090)
            counts["foreign"] += 1
            counts["nrc"] += 2
            counts["last"] = 120
        for data, at in zip(payloads, offsets, strict=True):
            stimulate(data, at)
        for at in (ff + 5, ff + 125, ff + 245):
            seen(FC, at)
    elif n == 14:
        request(TEMPERATURE, accepted=False)
        error(0, "response timeout (on demand)", 185)
        warn(1, 186)
        counts["timeout"] += 1
    elif 16 <= n <= 22:
        index = n - 16
        request(f"22f2{index:02x}", controls=1)
        with (P9["FIXTURES"] / "mini-64-vectors.csv").open(
            newline="", encoding="utf-8"
        ) as file:
            _, _, wire, expected = list(csv.reader(file))[index]
        bits = int(expected) % (1 << 64)
        events_c.append(
            (
                55,
                f"U13 VECTOR n={n} ok=1 wire={wire.lower()} bits={bits:016x} t_ms={c_start + 55}",
            )
        )
    elif n == 23 and variant != "unsafe":
        request(VOLTAGE)
    return events_c, events_y


def fixture(variant):
    """Model the record contract with fixed timestamps and independent counters."""
    cyan, yellow = [], []
    c_start, y_start = 15000, 8000
    ready = int(variant not in ("missing", "forged"))
    counts = {
        "ready": ready,
        "tx": 0,
        "ok": 0,
        "timeout": 0,
        "nrc": 0,
        "suspended": 0,
        "foreign": 0,
        "short": 0,
        "partial": 0,
        "uncovered": 0,
        "unmatched": 0,
        "last": 0,
    }
    cyan.append(
        f"U13 READY ok=1 rail=1 crc={CATALOGS[variant]:08x} t_ms={c_start - 200}"
    )
    yellow.append(f"U13 SEEN n=0 id=7e7 data=f900 ide=0 rtr=0 t_ms={y_start - 200}")
    pending_errors = []

    for n in range(1, 25):
        snapshot = " ".join(f"{key}={value}" for key, value in counts.items())
        cyan.extend(
            (
                f"U13 COUNT n={n - 1} {snapshot} t_ms={c_start}",
                f"U13 STEP n={n} t_ms={c_start}",
            )
        )
        yellow.extend(
            (
                f"U13 STEP n={n} t_ms={y_start}",
                f"U13 INPUT n={n} ok=1 data=f9{n:02x} t_ms={y_start}",
            )
        )

        events_c, events_y = step_fixture(
            variant, n, c_start, y_start, counts, pending_errors
        )
        if n == 24:
            cyan.append(f"U13 DONE drops=0 t_ms={c_start}")
            yellow.append(f"U13 DONE drops=0 t_ms={y_start}")
        duration = 450 if n == 9 else 3000
        for t, nrc, reason in pending_errors[:]:
            if c_start <= t < c_start + duration:
                events_c.append(
                    (t - c_start, f"U13 LATER n={n} nrc={nrc} t_ms={t} what={reason}")
                )
                pending_errors.remove((t, nrc, reason))
        cyan.extend(line for _, line in sorted(events_c))
        yellow.extend(line for _, line in sorted(events_y))
        c_start += duration
        y_start += duration
    return variant, "\n".join(cyan), "\n".join(yellow)


@pytest.fixture(scope="module")
def captures():
    return [fixture(variant) for variant in P9["VARIANTS"]]


def grade(captures):
    return {row: passed for row, passed, _ in P9["verdicts"](captures)}


def test_positive_cli(captures, tmp_path, capsys):
    directories = []
    for variant, cyan, yellow in reversed(captures):
        directory = tmp_path / variant
        directory.mkdir()
        (directory / "cyan.log").write_text(cyan, encoding="utf-8")
        (directory / "yellow.log").write_text(yellow, encoding="utf-8")
        directories.append(str(directory))
    assert P9["main"](["grade", *directories]) == 0
    assert capsys.readouterr().out.count("\tPASS\t") == len(P9["CHECKS"]) + len(
        CATALOGS
    )


@pytest.mark.parametrize(
    ("row", "variant", "side", "old", "new"),
    [
        (
            "P9-09a",
            "unsafe",
            1,
            f"n=1 id=7e7 data={sf(STATE)}",
            f"n=1 id=7e7 data={sf(VOLTAGE)}",
        ),
        ("P9-09b", "missing", 0, "n=5 nrc=0", "n=5 nrc=1"),
        ("P9-09-cadence", "mini", 1, "t_ms=8435", "t_ms=8285"),
        ("P9-09-read", "mini", 0, f"what={TEMP_FIELD}", "what=unexpected_field"),
        ("P9-09e", "forged", 0, "n=6 nrc=0", "n=6 nrc=1"),
        (
            "P9-09-multi",
            "multi",
            1,
            f"n=5 id=7e7 data={sf(TEMPERATURE)}",
            "n=5 id=7e7 data=03220901ffffffff",
        ),
        ("P9-14-execute", "mini", 1, "0431010300ffffff", "0431010301ffffff"),
        ("P9-14-raw-static", "mini", 1, "0322f190ffffffff", "0322f191ffffffff"),
        ("P9-14-raw-template", "mini", 1, "0322f18cffffffff", "0322f18dffffffff"),
        (
            "P9-14-raw-static",
            "mini",
            0,
            "U13 STEP n=7 t_ms=33000",
            (
                "U13 STEP n=7 t_ms=33000\n"
                f"U13 VALUE n=7 nrc=0 valid=0 value=0 t_ms=33045 what={TEMP_FIELD}"
            ),
        ),
        (
            "P9-14-raw-33",
            "mini",
            1,
            "data=f909 t_ms=32000",
            "data=f909 t_ms=32000\nU13 SEEN n=9 id=7e7 data=0122 ide=0 rtr=0 t_ms=32035",
        ),
        (
            "P9-14-raw-29",
            "mini",
            1,
            "data=f90a t_ms=32450",
            "data=f90a t_ms=32450\nU13 SEEN n=10 id=7e7 data=0122 ide=0 rtr=0 t_ms=32485",
        ),
        ("P9-14-busy", "mini", 1, "t_ms=11840", "t_ms=11820"),
        (
            "P9-14-unsupported",
            "mini",
            1,
            f"n=3 id=7e7 data={sf(STATE)}",
            f"n=3 id=7e7 data={sf(VOLTAGE)}",
        ),
        (
            "P9-14-delay",
            "mini",
            0,
            "t_ms=21240 what=negative response",
            "t_ms=21240 what=changed across delay",
        ),
        (
            "P9-14-P2-from-sent",
            "mini",
            0,
            "t_ms=42844 what=response timeout",
            "t_ms=42600 what=response timeout",
        ),
        ("P9-14-P2-slide", "mini", 1, "data=2300000000", "data=2400000000"),
        ("P9-14-P2-star", "mini", 1, "data=100b6202080f000f", "data=100b6202090f000f"),
        ("P9-14-warning", "mini", 0, "U13 WARN n=15 set=0", "U13 WARN n=15 set=1"),
        ("P9-14-64-bit", "mini", 0, "bits=7fffffffffffffff", "bits=ffffffffffffffff"),
    ],
)
def test_mutation_fails_its_check(captures, row, variant, side, old, new):
    changed = []
    for name, cyan, yellow in captures:
        logs = [cyan, yellow]
        if name == variant:
            assert old in logs[side]
            logs[side] = logs[side].replace(old, new, 1)
        changed.append((name, *logs))
    results = grade(changed)
    assert results[f"capture-{variant}"]
    assert not results[row]


@pytest.mark.parametrize(
    "old,new",
    [
        ("U13 DONE drops=0", "U13 DONE drops=1"),
        ("rail=1", "rail=0"),
        ("U13 COUNT n=0", "U13 COUNT n=1"),
        ("data=f900", "data=03220101"),
        ("U13 STEP n=1 ", "U13 STEP n=2 "),
        ("U13 INPUT n=24 ok=1", "U13 INPUT n=24 ok=0"),
    ],
)
def test_bad_capture_fails_closed(captures, old, new):
    variant, cyan, yellow = captures[0]
    assert old in cyan or old in yellow
    changed = (variant, cyan.replace(old, new, 1), yellow.replace(old, new, 1))
    results = grade([changed, *captures[1:]])
    assert not results["capture-mini"]
    assert not results["P9-14-raw-static"]


def test_missing_or_duplicate_capture_fails(captures):
    assert not grade(captures[1:])["capture-mini"]
    assert not grade([*captures, captures[0]])["capture-mini"]


def test_cli_unreadable_capture_reports_all_checks(tmp_path, capsys):
    assert P9["main"](["grade", str(tmp_path)]) == 1
    output = capsys.readouterr().out
    for row, _, _ in P9["CHECKS"]:
        assert f"{row}\tFAIL\t" in output

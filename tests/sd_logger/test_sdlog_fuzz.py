"""Seeded mutation fuzz of script/sdlog.py's two card readers (Q3-8, #129).

A card file is untrusted input: a power cut, a worn card or a foreign file can put
any bytes on it. The readers' contract for bad input is narrow, and this pins it:

* ``StreamReader(path, estimates=True)`` stops with ``ReadError`` — its docstring
  names that as the one way it gives up ("raises `ReadError` where continuing would
  print wrong numbers"). Nothing else may escape it.
* ``parse_file(path)`` raises nothing for bad content. It turns every malformed
  line into a ``bad_lines`` entry (its per-line ``except ValueError``); a file it
  cannot read at all is ``OSError``, which ``cmd_check`` catches, and the fuzz
  never produces one. So no exception type is allowed out of it.

``ValueError`` is deliberately not allowed out of ``StreamReader``: every
``ValueError`` its helpers raise is converted to ``ReadError`` at the call site, so
one that escapes is a guard that is missing.

The mutations are a plain seeded ``random.Random`` (no new dependency): byte-level
flips, sets, inserts, erases and power-cut truncation, plus line- and field-level
edits that splice in tokens from a small dictionary of what the format's parsers
treat specially. The inputs are the synthetic golden lines of test_sdlog_reader.py
(no real data). The run is deterministic and takes about a second or two.

A crash the fuzz finds is not fixed here: it goes into ``KNOWN_FINDINGS`` with a
minimal reproducer, and ``test_known_finding_still_reproduces`` keeps it as a
strict xfail, so a fix turns that test red until both entries are removed.
"""

from __future__ import annotations

import contextlib
from pathlib import Path
import random
import traceback

import pytest

from .test_sdlog_reader import (
    GAP_GOLDEN,
    HEADER,
    IDENT,
    RECORDS,
    V1_HEADER,
    V1_RECORDS,
    sdlog,
)

# Per base file; ~0.3 s each on the dev Mac. The iteration count is the only bound on the
# work: no wall-clock assert, which would flake on a shared or traced (coverage) runner.
ITERATIONS = 2500
SEED = 0x5D106  # fixed: a failure is replayed by rerunning the test

# The meta lines below are golden lines copied from test_sdlog_reader.py
# (the clock, #utc and #rotate tests), so every reader branch has a seed.
_V2_FULL = (
    HEADER
    + [
        IDENT,
        "#utc,110,F4240",
        "#clock,@0,F4240,est,card,41",
        "#clock,@1F4,3D0AF4,utc,sync",
        "#clock,@0,5F5E100,drift,sleep,600",
    ]
    + RECORDS
    + [
        "#drop,@65132,ring,17,17",
        GAP_GOLDEN,
        "#origin,bench-orange",
        "#rotate,@7A120,L0000008.LOG",
        "#close,@7A121,rotate",
    ]
)

BASES: dict[str, bytes] = {
    "v2_full": ("\n".join(_V2_FULL) + "\n").encode("latin-1"),
    # Cut mid-record, the power-loss shape.
    "v2_torn": ("\n".join(HEADER + RECORDS))[:-5].encode("latin-1"),
    "v2_pad": (
        "\n".join([*HEADER, "#pad," + " " * 200, *RECORDS, "#close,@1,clean"]) + "\n"
    ).encode("latin-1"),
    "v1": ("\n".join(V1_HEADER + V1_RECORDS) + "\n").encode("latin-1"),
    # The M1-era legend (test_sdlog_reader.py's legacy test): named, never parsed.
    "legacy": b"# t_us,source,id_hex,flags,dlc,data_hex\n412345,1,1A2,1,8,0011223344556677\n",
}

# Tokens the parsers treat specially. `\xb2`/`\xb9` are latin-1 superscripts that
# `str.isdigit()` accepts and `int()` refuses; the long decimal crosses CPython's
# int-from-string digit limit.
DICTIONARY: list[bytes] = [
    b"",
    b"@",
    b"@0",
    b"0",
    b"2",
    b"F",
    b"a",
    b"-1",
    b"+1",
    b" 1",
    b"1_0",
    b"0x1A",
    b"FFFFFFFFFFFFFFFF",
    b"FFFFFFFFFFFFFFFFF",
    b"9" * 4301,
    b"\xb2",
    b"\xb9",
    b"\xbc",
    b"\x00",
    b"\xff",
    b"\r",
    b"\n",
    b",",
    b",,",
    b"#",
    b"#sdlog",
    b"#src",
    b"#utc",
    b"#clock",
    b"#ident",
    b"#gap",
    b"#drop",
    b"#close",
    b"#pad",
    b"C",
    b"L",
    b"U",
    b"I",
    b"X",
    b"x~",
    b"=",
    b"utc",
    b"est",
    b"drift",
    b"card",
    b"sleep",
    b"sync",
    b"build",
]

ALLOWED_FROM_STREAM_READER = (sdlog.ReadError,)
ALLOWED_FROM_PARSE_FILE: tuple[type[BaseException], ...] = ()

# Real escapes the fuzz has found, keyed by (exception type, sdlog.py function,
# the raising source line), each with a minimal reproducer. Not fixed here (Q3 is
# test-only); see test_known_finding_still_reproduces.
KNOWN_FINDINGS: dict[tuple[str, str, str], list[bytes]] = {}


def _mutate_bytes(rng: random.Random, data: bytearray) -> None:
    op = rng.randrange(6)
    if op == 0 and data:  # flip one bit
        data[rng.randrange(len(data))] ^= 1 << rng.randrange(8)
    elif op == 1 and data:  # set one byte, any value
        data[rng.randrange(len(data))] = rng.randrange(256)
    elif op == 2:  # insert a dictionary token
        at = rng.randrange(len(data) + 1)
        data[at:at] = rng.choice(DICTIONARY)
    elif op == 3 and data:  # erase a short range
        at = rng.randrange(len(data))
        del data[at : at + rng.randrange(1, 9)]
    elif op == 4 and data:  # power cut: truncate anywhere
        del data[rng.randrange(len(data)) :]
    elif op == 5 and data:  # overwrite a short run with random bytes
        at = rng.randrange(len(data))
        n = rng.randrange(1, 5)
        data[at : at + n] = bytes(rng.randrange(256) for _ in range(n))


def _mutate_lines(rng: random.Random, data: bytearray) -> None:
    lines = bytes(data).split(b"\n")
    i = rng.randrange(len(lines))
    op = rng.randrange(5)
    if op == 0:  # replace, drop or duplicate one field with a dictionary token
        fields = lines[i].split(b",")
        j = rng.randrange(len(fields))
        how = rng.randrange(3)
        if how == 0:
            fields[j] = rng.choice(DICTIONARY)
        elif how == 1:
            del fields[j]
        else:
            fields.insert(j, fields[j])
        lines[i] = b",".join(fields)
    elif op == 1:  # drop a line
        del lines[i]
    elif op == 2:  # duplicate a line
        lines.insert(i, lines[i])
    elif op == 3:  # swap two lines
        k = rng.randrange(len(lines))
        lines[i], lines[k] = lines[k], lines[i]
    else:  # splice in a line from another base file
        donor = rng.choice(list(BASES.values())).split(b"\n")
        lines.insert(i, rng.choice(donor))
    data[:] = b"\n".join(lines)


def _known(err: BaseException) -> tuple[str, str, str] | None:
    """The KNOWN_FINDINGS key of an exception that sdlog.py raised, if listed."""
    frames = [
        f
        for f in traceback.extract_tb(err.__traceback__)
        if Path(f.filename).name == "sdlog.py"
    ]
    if not frames:
        return None
    key = (type(err).__name__, frames[-1].name, (frames[-1].line or "").strip())
    return key if key in KNOWN_FINDINGS else None


def _read_stream(path: Path) -> None:
    for line in sdlog.StreamReader(path, estimates=True):
        assert line.kind in sdlog.RECORD_KINDS or line.kind == "X"
        # Every stamp is unsigned hex, anchored or stepped: never negative.
        assert line.t_us >= 0
        if line.utc_best is not None:
            assert line.utc_best[0] >= 0


def _own_invariant(err: BaseException) -> str | None:
    """The source line of this file's own assert that raised `err`; None if sdlog.py raised it."""
    frames = traceback.extract_tb(err.__traceback__)
    if not frames or Path(frames[-1].filename) != Path(__file__):
        return None
    return (frames[-1].line or "").strip()


def _check_one(path: Path, data: bytes) -> None:
    path.write_bytes(data)
    try:
        _read_stream(path)
    except ALLOWED_FROM_STREAM_READER:
        pass
    except Exception as err:  # noqa: BLE001 - classified below
        invariant = _own_invariant(err) if isinstance(err, AssertionError) else None
        if invariant is not None:
            raise AssertionError(
                f"StreamReader output broke the fuzz invariant `{invariant}` "
                f"on {data[:300]!r}"
            ) from err
        key = _known(err)
        if key is None:
            raise AssertionError(
                f"StreamReader let {type(err).__name__} escape on {data[:300]!r}"
            ) from err
    try:
        report = sdlog.parse_file(path)
    except ALLOWED_FROM_PARSE_FILE:
        return
    except Exception as err:  # noqa: BLE001 - nothing may escape
        raise AssertionError(
            f"parse_file let {type(err).__name__} escape on {data[:300]!r}"
        ) from err
    assert report.total_lines <= data.count(b"\n") + 1
    for number, _why in report.bad_lines:
        assert 1 <= number <= data.count(b"\n") + 1


@pytest.mark.parametrize("base", sorted(BASES))
def test_mutated_card_files_fail_only_by_contract(tmp_path: Path, base: str) -> None:
    rng = random.Random(f"{SEED}:{base}")
    path = tmp_path / "L0000007.LOG"
    for _ in range(ITERATIONS):
        data = bytearray(BASES[base])
        for _ in range(rng.randrange(1, 4)):
            if rng.random() < 0.5:
                _mutate_bytes(rng, data)
            else:
                _mutate_lines(rng, data)
        _check_one(path, bytes(data))


@pytest.mark.parametrize(
    "repro",
    [
        pytest.param(repro, id=f"{key[0]}-{n}")
        for key, repros in KNOWN_FINDINGS.items()
        for n, repro in enumerate(repros)
    ],
)
@pytest.mark.xfail(
    strict=True,
    raises=ValueError,
    reason="known finding: ValueError escapes StreamReader",
)
def test_known_finding_still_reproduces(tmp_path: Path, repro: bytes) -> None:
    path = tmp_path / "L0000007.LOG"
    path.write_bytes(repro)
    with contextlib.suppress(sdlog.ReadError):
        _read_stream(path)
    sdlog.parse_file(path)


@pytest.mark.parametrize(
    "version", [b"\xb2", b"9" * 4301], ids=["non-ascii", "overlong"]
)
def test_invalid_version_raises_read_error(tmp_path: Path, version: bytes) -> None:
    """#206: both former strict-xfail reproducers now obey the reader contract."""
    path = tmp_path / "L0000007.LOG"
    path.write_bytes(b"#sdlog," + version + b",7,@1,2026.7.0\nC1,@1,1A2,00\n")
    with pytest.raises(sdlog.ReadError, match="write format") as exc:
        _read_stream(path)
    # The raw field, quoted and capped, rather than a parsed-out "vNone".
    assert "vNone" not in str(exc.value)
    assert repr(version.decode("latin-1")[:16]) in str(exc.value)
    sdlog.parse_file(path)


def test_the_seed_files_read_cleanly(tmp_path: Path) -> None:
    """The bases themselves are well-formed, so a mutation is what breaks them."""
    path = tmp_path / "L0000007.LOG"
    path.write_bytes(BASES["v2_full"])
    assert sdlog.parse_file(path).clean
    assert len(list(sdlog.StreamReader(path, estimates=True))) == len(RECORDS)

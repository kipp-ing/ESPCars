#!/usr/bin/env python3
"""Capture and grade one SD logger campaign on the held Yellow WiFi bench."""

import argparse
import asyncio
from concurrent.futures import ThreadPoolExecutor
from contextlib import redirect_stdout, suppress
import csv
from dataclasses import dataclass, field
import hashlib
import http.client
from ipaddress import IPv4Address
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import threading
import time
from urllib.request import urlopen

import aioesphomeapi
import bench_lock
from ports import enumerate_boards, resolve_board
from selftest import _pulse_en
import serial
from uds_p9 import ANSI

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / "script"))
from sdlog import cmd_check, parse_clock_line, parse_file  # noqa: E402
from sdlog_collect import Collector, _ChunkFailed, _Unreachable  # noqa: E402

MAC = "14:C1:9F:8B:24:FC"
NODE = "mr-yellow-sd-wifi"
IMAGE = "tests/hil/ring-yellow-sd-wifi.yaml"
ESPHOME = REPO / ".venv/bin/esphome"
BOOTS = ("initial", "sw", "en", "recheck", "ota", "unfreeze")
DROP_KEYS = ("dropped", "tap_dropped", "card_dropped")
BOOT = re.compile(r"\[sd_check:\d+\]: boot reset=(\d+) build=(\d+)$")
IDENT = re.compile(
    r"\[sd_logger:\d+\](?:\[[^]]+\])?:\s+ident: mac=(\S+) elf=(\S+) cfg=\S+$"
)
WIFI_MAC = re.compile(r"Local MAC: (\S+)")
OPEN = re.compile(r"\[sd_logger:\d+\](?:\[[^]]+\])?: logging to \S*/(L\d{7}\.LOG)$")
FORMAT_REMOUNT = re.compile(
    r"\[sd_logger:\d+\](?:\[[^]]+\])?: confine format: remounting$"
)
FORMAT_COMPLETE = re.compile(
    r"\[sd_logger:\d+\](?:\[[^]]+\])?: confine format complete: \d+ B volume; self-test passed$"
)
FORMAT_ERROR = re.compile(
    r"\[sd_logger:\d+\](?:\[[^]]+\])?: confine format (?:failed|refused|stopped)"
)
CLOCK_STATE = re.compile(r"\[sd_logger:\d+\](?:\[[^]]+\])?: clock: files state (\S+)$")
CLOCK_REJECTED = re.compile(
    r"\[sd_logger:\d+\](?:\[[^]]+\])?: clock: system clock after a .* is not plausible"
)
CARD_FLOOR = re.compile(
    r"\[sd_logger:\d+\](?:\[[^]]+\])?: clock: .*card floor from (L\d{7}) "
)
EN_REASONS = (1, 2, 11, 12)
STATS = re.compile(r"\[sd_logger:\d+\](?:\[[^]]+\])?: records=")
HEAP = re.compile(r"\[sd_check:\d+\]: heap (setup|load)=(\d+)/(\d+)$")
IP = re.compile(r"IP Address: (\d+\.\d+\.\d+\.\d+)")
WATCHDOG = re.compile(
    r"watchdog|\b(?:TG[01]|RTC|I|T)?_?WDT(?:_|\b)|Guru Meditation", re.IGNORECASE
)
TRACE_HEADER = "seq,us,task,opcode,arg,blklen,datalen,flags,response_raw,response,err"
MASK = (1 << 32) - 1
IO_ERRORS = (OSError, http.client.HTTPException)
NOT_RUN = [
    "H4 deep sleep (Yellow keeps AWAKE high)",
    "H7 USB and 12 V replug",
    "Card swap",
    "36/72-minute holds",
    "Queues older than 10 minutes",
]


class Refused(ValueError):
    """The evidence cannot support a campaign verdict."""


def matches(pattern, lines):
    return [match for line in lines if (match := pattern.search(line))]


def get_stats(lines):
    rows = []
    for line in lines:
        if STATS.search(line):
            fields = dict(re.findall(r"(\w+)=(\d+)(?=\s|$)", line))
            if not all(
                key in fields for key in ("records", *DROP_KEYS, "mounted", "ring_hw")
            ):
                raise Refused(f"truncated stats line: {line}")
            rows.append({key: int(value) for key, value in fields.items()})
    return rows


@dataclass
class LogFile:
    path: Path
    lines: list[str] = field(init=False)
    report: object = field(init=False)

    def __post_init__(self):
        self.lines = self.path.read_text(
            encoding="utf-8", errors="replace"
        ).splitlines()
        self.report = parse_file(self.path)

    def clocks(self):
        points = []
        for line in self.lines:
            if line.startswith("#clock,"):
                try:
                    points.append(parse_clock_line(line))
                except ValueError:
                    continue  # sdlog check grades the malformed line.
        return points

    def anchors(self):
        return [
            (i, int(match[1], 16), int(match[2], 16))
            for i, line in enumerate(self.lines)
            if (match := re.fullmatch(r"#utc,([0-9a-fA-F]+),([0-9a-fA-F]+)", line))
        ]

    def closed(self, reasons):
        tail = self.lines[-1].split(",") if self.lines else []
        return len(tail) == 3 and tail[0] == "#close" and tail[2] in reasons


def sync(logs, previous=None):
    """Pair a sync statement with the preceding UTC anchor in its file."""
    for log in logs:
        anchors = log.anchors()
        for i, line in enumerate(log.lines):
            if not line.endswith(",utc,sync") or not line.startswith("#clock,"):
                continue
            try:
                point = parse_clock_line(line)
            except ValueError:
                continue
            earlier = [(boot, utc) for j, boot, utc in anchors if j < i]
            if earlier:
                boot, utc = earlier[-1]
                if (previous is None or boot > previous.t_us) and (
                    boot <= point.t_us and utc + point.t_us - boot == point.utc_us
                ):
                    return point, boot, utc
    return None


def trace_rows(body):
    """Return coherent rows and detected losses from a single clear snapshot."""
    lines = body.splitlines()
    if len(lines) < 3 or lines[1] != TRACE_HEADER or not body.endswith("\n"):
        raise ValueError("incomplete SPI trace")
    start = re.fullmatch(r"#write_index_start,(\d+),dropped,(\d+)", lines[0])
    end = re.fullmatch(r"#write_index_end,(\d+),dropped,(\d+)", lines[-1])
    if not start or not end:
        raise ValueError("missing SPI trace bounds")
    first, dropped_start = map(int, start.groups())
    last, dropped_end = map(int, end.groups())
    rows = list(csv.reader(lines[2:-1], strict=True))
    if (
        len(rows) > 512
        or max(first, last, dropped_start, dropped_end) > MASK
        or (last - first) & MASK > MASK // 2
        or dropped_end < dropped_start
        or ((last - first) & MASK) < dropped_end - dropped_start
    ):
        raise ValueError("impossible SPI trace bounds")
    coherent = missing = 0
    for sequence, row in enumerate(rows, first - len(rows)):
        if len(row) != 11:
            raise ValueError("wrong SPI row width")
        seq, stamp = map(int, row[:2])
        task = row[2]
        opcode, *unsigned, error = map(int, row[3:])
        if not (
            0 <= seq <= MASK
            and 0 <= stamp < 1 << 63
            and len(task) <= 8
            and -(1 << 31) <= opcode < 1 << 31
            and all(0 <= value <= MASK for value in unsigned)
            and -(1 << 31) <= error < 1 << 31
        ):
            raise ValueError("invalid SPI row")
        if seq != sequence & MASK:
            missing += 1
        elif task:
            coherent += 1
        else:
            raise ValueError("SPI row has no task or missing sequence")
    return coherent, missing, dropped_end, (first - len(rows)) & MASK, last


def confirmed_format(lines):
    if "[capture] detached" in lines or matches(BOOT, lines):
        raise Refused("format not confirmed on the console: interrupted capture")
    for line in lines:
        if FORMAT_ERROR.search(line):
            raise Refused(f"format not confirmed on the console: {line}")
    for i, line in enumerate(lines):
        if FORMAT_REMOUNT.search(line):
            return matches(FORMAT_COMPLETE, lines[i + 1 :]) or None
    return None


def card_end(log):
    """Project the formatter's tail as seen before boot sealed it (C4)."""
    point = stamp = None
    with log.path.open("rb") as source:
        offset = max(0, source.seek(0, os.SEEK_END) - 64 * 1024)
        source.seek(offset)
        if offset:
            source.readline()  # C5: skip the potentially partial first line.
        for raw in source:
            if len(raw) >= 512 or not raw.endswith(b"\n"):
                continue
            line = raw[:-1].decode("ascii", errors="replace")
            if line.startswith("#clock,"):
                with suppress(ValueError):
                    point = parse_clock_line(line)
                    stamp = point.t_us
            elif match := re.fullmatch(r"#utc,([0-9A-F]{1,16}),([0-9A-F]{1,16})", line):
                point = parse_clock_line(f"#clock,@{match[1]},{match[2]},utc,sync")
                stamp = point.t_us
            elif (
                point
                and not (line.startswith("#close,") and line.endswith(",recovered"))
                and (match := re.match(r"#[^,]+,@([0-9A-F]{1,16})(?:,|$)", line))
            ):
                stamp = max(stamp, int(match[1], 16))
    return point.resolve(stamp) if point else None


def grade_h1(lines, boot_marker, first, prior):
    reason, build = boot_marker
    header = None
    header_line = None
    if first:
        for i, line in enumerate(first.lines):
            if line.startswith("#clock,"):
                header_line = i
                with suppress(ValueError):
                    header = parse_clock_line(line)
                break
    states = matches(CLOCK_STATE, lines)
    floors = matches(CARD_FLOOR, lines)
    rejected = bool(matches(CLOCK_REJECTED, lines))
    build_us = build * 1_000_000
    floor = build_us
    expected = "est/build"
    if floors:
        prior_end = card_end(prior) if prior else None
        if prior_end is None:
            raise Refused("H1: missing formatted file for the console card floor")
        if prior_end >= build_us:
            floor = prior_end
            expected = f"est/card:{int(floors[0][1][1:])}"

    ok = False
    if header and reason in EN_REASONS and build > 0 and len(states) == 1:
        state = states[0][1]
        anchors = [(t, utc) for i, t, utc in first.anchors() if i < header_line]
        if state == "utc/warm" and reason != 1:
            ok = (
                header.label == state
                and not rejected
                and header.utc_us >= build_us
                and header.utc_us + 2_000_000 >= floor + header.t_us
                and len(anchors) == 1
                and anchors[0][0] <= header.t_us
                and anchors[0][1] >= build_us
                and anchors[0][1] + header.t_us - anchors[0][0] == header.utc_us
            )
        elif state in ("est/build", "est/card"):
            ok = (
                header.label == expected
                and (reason == 1 or rejected)
                and header.label.split(":")[0] == state
                and header.utc_us == floor + header.t_us
                and not anchors
            )

    return ok, {
        "spec": "docs/sd_logger-clock-spec.md §3 T2a/T3/T4 and §5 C1–C4",
        "esp_reset_reason": reason,
        "build_s": build,
        "floor_us_at_boot": floor,
        "console_basis": [match[1] for match in states],
        "console_rejected_clock": rejected,
        "header": vars(header) if header else None,
    }


def grade(capture):
    """Grade captured console, HTTP measurements and collected files."""
    if not capture.get("complete") or tuple(capture.get("boots", {})) != BOOTS:
        raise Refused("missing required campaign phases")

    if not confirmed_format(capture.get("format_console", [])):
        raise Refused("format not confirmed on the console")

    boots = capture["boots"]
    boot_markers = {}
    identities = {}
    stats = {}
    for name, lines in boots.items():
        markers = matches(BOOT, lines)
        ident = matches(IDENT, lines)
        mac = matches(WIFI_MAC, lines)
        stats[name] = get_stats(lines)
        if (
            not markers
            or not ident
            or not mac
            or not matches(OPEN, lines)
            or len(stats[name]) < 2
        ):
            raise Refused(f"{name}: missing boot, file, identity or stats evidence")
        if name != "ota" and (len(markers) > 1 or "[capture] detached" in lines):
            raise Refused(f"{name}: unexpected boot boundary or console disconnect")
        boot_markers[name] = [tuple(map(int, match.groups())) for match in markers]
        identities[name] = (ident[0][1].lower(), ident[0][2].lower(), mac[0][1].lower())

    results = {}

    def record(name, ok, evidence):
        results[name] = {"result": "PASS" if ok else "FAIL", "evidence": evidence}

    files = capture["files"]
    logs = {key: LogFile(Path(path)) for key, path in files.items() if path is not None}
    if not all(
        key in files
        for key in ("first", "warm", "torn", "torn_again", "ota_old", "en_first")
    ):
        raise Refused("missing chunk lookup evidence")
    console_pairs = {(mac, elf) for mac, elf, _ in identities.values()}
    # A missing/truncated #ident in a collected file is a defect, as is a
    # foreign file on the dedicated campaign card.
    bad = []
    for key, log in logs.items():
        ids = log.report.idents
        if (
            len(ids) != 1
            or len(log.lines) < 2
            or not log.lines[0].startswith("#sdlog,")
            or not log.lines[1].startswith("#ident,")
            or sum(line.startswith("#ident,") for line in log.lines) != 1
            or ((ids[0].get("mac") or "").lower(), (ids[0].get("elf") or "").lower())
            not in console_pairs
        ):
            bad.append(key)
    record(
        "I1",
        bool(logs)
        and not bad
        and len(console_pairs) == 1
        and all(
            mac == wifi == MAC.lower() and re.fullmatch(r"[a-f0-9]{16}", elf)
            for mac, elf, wifi in identities.values()
        ),
        {"console_mac_elf_wifi": identities, "files": len(logs), "bad_files": bad},
    )

    first = logs.get("first")
    h1_ok, h1_evidence = grade_h1(
        boots["initial"], boot_markers["initial"][0], first, logs.get("formatted")
    )
    record(
        "H1",
        h1_ok,
        {
            **h1_evidence,
            "file": matches(OPEN, boots["initial"])[0][1],
            "format_console": capture["format_console"],
        },
    )
    cold_sync = sync([first]) if first else None
    frac = cold_sync[2] % 1_000_000 if cold_sync else None
    record("H2", bool(frac), {"sync_fraction_us": frac, "file": files["first"]})

    warm = logs.get("warm")
    warm_clocks = warm.clocks() if warm else []
    warm_header = warm_clocks[0] if warm_clocks else None
    following = sync([warm], previous=warm_header) if warm_header else None
    correction = following[2] - warm_header.resolve(following[1]) if following else None
    early_sync = any(p.label == "utc/sync" and p.t_us < 1_000_000 for p in warm_clocks)
    # C12: an SNTP sync that finds the warm clock within 2 ms + 100 ppm is not a sync, so a file can
    # stay utc/warm for its whole life. That is the H3 bound met with room to spare, provided SNTP
    # did sync during the boot and the logger said it kept the basis.
    sntp_synced = any("Synchronized time:" in line for line in boots["sw"])
    c12_kept = any("left the clock where it was" in line for line in boots["sw"])
    c12_confirmed = bool(
        following is None
        and warm_clocks
        and all(p.label == "utc/warm" for p in warm_clocks)
        and sntp_synced
        and c12_kept
    )
    record(
        "H3",
        bool(
            cold_sync
            and warm_header
            and warm_header.label == "utc/warm"
            and not early_sync
            and (
                c12_confirmed
                or (
                    following
                    and following[1] >= 1_000_000
                    and abs(correction) <= 1_000_000
                )
            )
        ),
        {
            "header": vars(warm_header) if warm_header else None,
            "sync_boot_us": following[1] if following else None,
            "early_sync": early_sync,
            "correction_us": correction,
            "c12_confirmed": c12_confirmed,
        },
    )
    en = logs.get("en_first")
    en_clocks = en.clocks() if en else []
    reset_names = {
        1: "power-on",
        2: "external pin",
        3: "software",
        11: "USB",
        12: "JTAG",
    }
    matrix = {}
    for name, points in (("sw", warm_clocks), ("en", en_clocks)):
        reason = boot_markers[name][0][0]
        label = points[0].label if points else None
        matrix[name] = {
            "esp_reset_reason": reason,
            "reset": reset_names.get(reason, "unexpected"),
            "header": label,
            "kept_clock": label == "utc/warm",
        }
    # IDF also distinguishes USB and JTAG reset reasons (11 and 12).
    # Whether EN kept time is a measurement. A power-on cannot claim utc/warm.
    record(
        "H7",
        matrix["sw"]["esp_reset_reason"] == 3
        and matrix["sw"]["kept_clock"]
        and matrix["en"]["esp_reset_reason"] in EN_REASONS
        and (
            matrix["en"]["header"] == "est/card"
            or str(matrix["en"]["header"]).startswith("est/card:")
            or (matrix["en"]["esp_reset_reason"] != 1 and matrix["en"]["kept_clock"])
        ),
        matrix,
    )

    torn, again = logs.get("torn"), logs.get("torn_again")
    hashes = [
        hashlib.sha256(log.path.read_bytes()).hexdigest() if log else None
        for log in (torn, again)
    ]
    drops = [row["dropped"] for row in stats["en"]]
    recovery_status = capture["torn_status"]
    recovery_console = [
        line for line in boots["en"] if "#close" in line or "torn_unsealed=" in line
    ] + capture["en_recovery_console"]
    record(
        "F2c",
        bool(
            torn
            and again
            and torn.closed({"recovered"})
            and hashes[0] == hashes[1]
            and recovery_status["torn_unsealed"] == 0
            and recovery_status["dropped"] == 0
            and not any(drops)
            and capture["sdlog_check"].get("torn") == 0
            and capture["fleet_exit"] == 0
            and capture["fleet_result"] == "ok"
            and capture["en_writing"][1] > capture["en_writing"][0]
        ),
        {
            "target": capture["en_target"],
            "records_before_reset": capture["en_writing"],
            "sha256": hashes,
            "dropped": drops,
            "torn_unsealed": recovery_status["torn_unsealed"],
            "console": recovery_console,
            "sdlog_check_exit": capture["sdlog_check"].get("torn"),
            "fleet_exit": capture["fleet_exit"],
            "fleet_result": capture["fleet_result"],
            "fetch_errors": {
                key: capture["fetch_errors"][key]
                for key in ("torn", "torn_again")
                if key in capture["fetch_errors"]
            },
        },
    )

    old = logs.get("ota_old")
    record(
        "OTA",
        capture["ota_exit"] == 0
        and capture["ota_writing"][1] > capture["ota_writing"][0]
        and bool(
            old
            and old.closed({"clean", "recovered"})
            and capture["sdlog_check"].get("ota_old") == 0
        ),
        {
            "file": files["ota_old"],
            "close": old.report.close_reason if old else None,
            "upload_exit": capture["ota_exit"],
            "records_before_upload": capture["ota_writing"],
            "console": capture["ota_console"],
            "fetch_error": capture["fetch_errors"].get("ota_old"),
        },
    )

    transfer = capture["transfer"]
    # The status probe must land inside the pull; a fast pull without that overlap measured nothing.
    if transfer["error"] is None and not transfer["overlap"]:
        raise Refused(
            f"P9-10 status probe did not overlap the {transfer['seconds']}s transfer"
        )
    record(
        "P9-10",
        transfer["error"] is None
        and transfer["overlap"]
        and transfer["status_ms"] is not None
        and transfer["records_after"] > transfer["records_before"]
        and transfer["bytes"] == transfer["expected_bytes"]
        and capture["sdlog_check"].get("first") == 0
        and bool(first and first.closed({"rotate"})),
        transfer,
    )

    snapshots, errors = [], []
    for body in capture["traces"]:
        try:
            snapshots.append(trace_rows(body))
        except (ValueError, csv.Error) as err:
            errors.append(str(err))
    watchdogs = [line for line in capture["trace_console"] if WATCHDOG.search(line)]
    trace_records = capture["trace_records"]
    progress = snapshot_progress(snapshots)
    freeze = capture["freeze"]
    record(
        "P9-11",
        not errors
        and len(snapshots) >= 3
        and sum(row[0] for row in snapshots) > 0
        and progress is not None
        and not watchdogs
        and "[capture] detached" not in capture["trace_console"]
        and trace_records[1] > trace_records[0]
        and len(boot_markers["ota"]) == 1
        and freeze["before"] is True
        and freeze["after"] is False
        and freeze["records_after"] > freeze["records_before"],
        {
            "snapshots": snapshots,
            "errors": errors,
            "watchdogs": watchdogs,
            "between_snapshots": progress,
            "trace_records": trace_records,
            "freeze": freeze,
            "ota_boot_markers": boot_markers["ota"],
        },
    )

    heap = {"setup": [], "load": []}
    for lines in boots.values():
        for match in matches(HEAP, lines):
            heap[match[1]].append([int(match[2]), int(match[3])])
    ref = capture["ref_heap"]
    deltas = {}
    for i, phase in enumerate(heap):
        if ref and heap[phase]:
            deltas[phase] = [
                min(sample[j] for sample in heap[phase]) - ref[2 * i + j]
                for j in range(2)
            ]
    results["P9-16"] = {
        "result": "REPORT",
        "evidence": {
            "bytes": heap,
            "radio_off_reference": ref,
            "minimum_delta": deltas,
            "api_heap": (
                "Native API listener, connection state and TCP buffers use heap. "
                "The radio-off delta includes API and WiFi together."
            ),
        },
    }
    failures = [
        {"boot": name, **row}
        for name, rows in stats.items()
        for row in rows
        if any(row[key] for key in DROP_KEYS)
    ]
    record(
        "Global drops",
        not failures,
        {"stats_rows": sum(map(len, stats.values())), "nonzero": failures},
    )
    return results


def snapshot_progress(snapshots):
    gaps = []
    for previous, current in zip(snapshots, snapshots[1:], strict=False):
        if not sum(current[:2]):
            continue
        gap = (current[3] - previous[4]) & MASK
        if gap > MASK // 2:
            return None
        gaps.append(gap)
    return gaps


def wait_for(description, probe, seconds=45):
    deadline = time.monotonic() + seconds
    while True:
        evidence = probe()
        if evidence is not None:
            return evidence
        if time.monotonic() >= deadline:
            raise Refused(f"timed out waiting for {description}")
        time.sleep(0.1)


class Console:
    """One capture across USB re-enumerations. Drop partial lines on disconnect."""

    def __init__(self, path):
        self.path = path
        self.lines = []
        self.ready = threading.Event()
        self.stop = threading.Event()
        self.thread = threading.Thread(target=self.read, daemon=True)
        self.error = None

    def __enter__(self):
        self.thread.start()
        return self

    def __exit__(self, *_):
        self.stop.set()
        self.thread.join()

    def read(self):
        bench_lock.require_held("cyan", "yellow", "purple")
        try:
            with self.path.open("w", encoding="utf-8", buffering=1) as output:
                while not self.stop.is_set():
                    try:
                        bench_lock.require_held("cyan", "yellow", "purple")
                        board = resolve_board(MAC, enumerate_boards())
                        port = serial.Serial(baudrate=115200, timeout=0.05)
                        port.dtr = False
                        port.rts = False
                        port.port = board["port"]
                        with port:
                            self.ready.set()
                            output.write(f"{time.monotonic():.3f} [capture] attached\n")
                            partial = b""
                            while not self.stop.is_set():
                                partial += port.read_until()
                                if not partial.endswith(b"\n"):
                                    continue
                                line = ANSI.sub(
                                    "", partial.decode(errors="replace")
                                ).rstrip()
                                partial = b""
                                output.write(f"{time.monotonic():.3f} {line}\n")
                                self.lines.append(line)
                    except (serial.SerialException, OSError, ValueError) as err:
                        if self.ready.is_set():
                            self.lines.append("[capture] detached")
                        output.write(
                            f"{time.monotonic():.3f} [capture] waiting: {err}\n"
                        )
                        self.stop.wait(0.05)
                    finally:
                        self.ready.clear()
        except (OSError, bench_lock.LockError) as err:
            self.error = err


async def control(host, *, restart=False, freeze=None, format_card=False):
    """Use device info to bind commands to Yellow, including with --host."""
    client = aioesphomeapi.APIClient(
        host, 6053, None, expected_name=NODE, expected_mac=MAC
    )
    await client.connect(login=True)
    try:
        info, entities, _ = await client.device_info_and_list_entities()
        if (
            info.name != NODE
            or info.mac_address.replace(":", "").lower() != MAC.replace(":", "").lower()
        ):
            raise Refused(f"{host}: API device identity does not match Yellow")
        if freeze is not None:
            switch = next(
                entity for entity in entities if entity.name == "SD Bench Freeze"
            )
            update = asyncio.Event()
            state = None

            def on_state(event):
                nonlocal state
                if (
                    isinstance(event, aioesphomeapi.SwitchState)
                    and event.key == switch.key
                ):
                    state = event.state
                    if state is freeze:
                        update.set()

            client.subscribe_states(on_state)
            if freeze:
                client.switch_command(switch.key, True)
            with suppress(TimeoutError):  # Grade the state actually observed.
                await asyncio.wait_for(update.wait(), timeout=4)
            if not restart:
                return state
        else:
            state = None
        name = "SD Bench Format" if format_card else "SD Bench Restart"
        button = next(
            entity
            for entity in entities
            if isinstance(entity, aioesphomeapi.ButtonInfo) and entity.name == name
        )
        client.button_command(button.key)
        # Graceful disconnect is a round trip, so the button packet is already
        # on the wire when returning. A disconnect from the reboot is normal.
        return state
    finally:
        with suppress(aioesphomeapi.APIConnectionError):
            await client.disconnect()


def request(base, route, timeout=20):
    with urlopen(f"{base}/sdlog/{route}", timeout=timeout) as response:
        return response.read()


class TimedCollector(Collector):
    """Notify the parallel status probe once the server starts the file body."""

    def __init__(self, base, dest, started):
        super().__init__(base, dest, expect=NODE, timeout=30, retries=1)
        self.started = started
        self.seconds = None
        self.finished = None

    def _write_body(self, *args, **kwargs):
        self.started.set()
        return super()._write_body(*args, **kwargs)

    def _download(self, *args):
        start = time.monotonic()
        try:
            return super()._download(*args)
        finally:
            self.finished = time.monotonic()
            self.seconds = self.finished - start


def measure_transfer(base, out, chunk, read_status):
    started = threading.Event()
    pull = TimedCollector(base, out, started)
    pull.device = NODE
    before = read_status()["records"]

    def poll():
        if not started.wait(30):
            return None, None, []
        begin = time.monotonic()
        errors = []
        while time.monotonic() - begin < 60:
            sent = time.monotonic()
            try:
                read_status()
            except IO_ERRORS as err:
                errors.append(str(err))
                time.sleep(0.25)
            else:
                # The answered request, not the first try, must start inside the pull.
                return sent, (time.monotonic() - begin) * 1000, errors
        return None, None, errors

    path = error = None
    with ThreadPoolExecutor(max_workers=1) as pool:
        future = pool.submit(poll)
        try:
            path = pull.fetch(chunk)
        except _ChunkFailed as err:
            error = str(err)
        attempt, latency, status_errors = future.result()
    after = read_status()["records"]
    return path, {
        "file": chunk.name,
        "error": error,
        "seconds": pull.seconds,
        "overlap": bool(
            attempt is not None
            and pull.finished is not None
            and attempt < pull.finished
        ),
        "status_ms": latency,
        "status_errors": status_errors,
        "records_before": before,
        "records_after": after,
        "bytes": path.stat().st_size if path else None,
        "expected_bytes": chunk.size,
    }


class Campaign:
    def __init__(self, args, console):
        self.out = args.out
        self.console = console
        self.host_override = args.host
        self.host = None
        self.base = None
        self._status_client = None
        self.begin = 0
        self.boots = {}
        self.files = {}
        self.evidence = {
            "ref_heap": args.ref_heap,
            "fetch_errors": {},
            "variant": {
                key: os.getenv("ESPCARS_" + key.upper(), default)
                for key, default in (
                    ("wifi_power_save", "light"),
                    ("lwip_core_locking", "default"),
                    ("sd_ntp_server", "0.pool.ntp.org"),
                )
            },
        }

    def lines(self):
        if self.console.error:
            raise Refused(f"serial capture failed: {self.console.error}")
        return self.console.lines[self.begin :]

    def status(self, timeout=20):
        if self._status_client is None or self._status_client.base_url != self.base:
            self._status_client = Collector(self.base, self.out)
        with self._status_client._open("/sdlog/status", timeout=timeout) as response:
            payload = json.loads(self._status_client._read_body(response))
        if payload["device"] != NODE:
            raise Refused("collection status device name changed")
        if not all(
            type(payload[key]) is int
            for key in ("records", "torn_unsealed", *DROP_KEYS)
        ):
            raise Refused("status response lacks integer counters")
        return payload

    def mounted(self):
        try:
            status = self.status()
        except IO_ERRORS:
            return None
        return status if status["mounted"] else None

    def ready(self):
        lines = self.lines()
        ips = matches(IP, lines)
        if not matches(BOOT, lines) or not matches(OPEN, lines):
            return None
        if not matches(IDENT, lines) or not matches(WIFI_MAC, lines):
            return None
        if not self.host_override and not ips:
            return None
        self.host = self.host_override or str(IPv4Address(ips[-1][1]))
        self.base = f"http://{self.host}:8080"
        return self.mounted()

    def boot(self, name):
        print(f"Waiting for {name} boot and stats", flush=True)
        wait_for(
            f"{name} boot, console identity and mounted HTTP", self.ready, seconds=90
        )
        wait_for(
            f"{name} periodic stats",
            lambda: True if len(get_stats(self.lines())) >= 2 else None,
        )
        return matches(OPEN, self.lines())[0][1]

    def index(self):
        pull = Collector(self.base, self.out, expect=NODE, timeout=10, retries=3)
        entries = pull.index()
        if pull.index_problems:
            raise Refused(f"invalid index entries: {pull.index_problems}")
        return {chunk.name: chunk for chunk in entries}

    def fetch(self, key, name, *, wait=False):
        chunk = (
            wait_for(f"rotation of {name}", lambda: self.index().get(name), seconds=165)
            if wait
            else self.index().get(name)
        )
        path = None
        if chunk:
            pull = Collector(
                self.base, self.out / "chunks" / key, device=NODE, timeout=30
            )
            try:
                path = pull.fetch(chunk)
            except _ChunkFailed as err:
                self.evidence["fetch_errors"][key] = str(err)
        self.files[key] = str(path) if path else None

    def writing(self):
        before = self.status()["records"]

        def growth():
            after = self.status()["records"]
            return after if after > before else None

        after = wait_for("ring records reaching the writer", growth, seconds=10)
        return matches(OPEN, self.lines())[-1][1], [before, after]

    def transition(self, name, action):
        start = len(self.console.lines)
        action()

        def next_boot():
            lines = self.console.lines[start:]
            return lines if matches(BOOT, lines) else None

        boundary = wait_for(f"reboot after {name}", next_boot, seconds=50)
        marker = next(i for i, line in enumerate(boundary) if BOOT.search(line))
        # The clock and first file lines are emitted during setup, before the
        # bench boot marker. Search backwards so an OTA-time rotation stays
        # in the old boot.
        first_new = next(
            (
                i
                for i in range(marker - 1, -1, -1)
                if "clock: files state" in boundary[i]
            ),
            next(
                (i for i in range(marker - 1, -1, -1) if OPEN.search(boundary[i])),
                marker,
            ),
        )
        if name == "format":
            # The card-floor diagnostic precedes the boot's clock state.
            if first_new and (
                CARD_FLOOR.search(boundary[first_new - 1])
                or "no card floor" in boundary[first_new - 1]
            ):
                first_new -= 1
            if first_new and CLOCK_REJECTED.search(boundary[first_new - 1]):
                first_new -= 1
            self.begin = start + first_new
            return []
        preceding = boundary[:first_new]
        shutdown = next(
            (i for i, line in enumerate(preceding) if "closing log (" in line),
            len(preceding),
        )
        self.boots[name] = self.console.lines[self.begin : start]
        if name == "recheck":
            # Keep upload-time stats and cut at shutdown or USB disconnect.
            upload_lines = preceding[:shutdown]
            stop = next(
                (
                    i
                    for i, line in enumerate(upload_lines)
                    if line == "[capture] detached"
                ),
                len(upload_lines),
            )
            self.boots[name].extend(upload_lines[:stop])
        self.begin = start + first_new
        return [
            line
            for line in boundary[:marker]
            if re.search(
                r"\[[^]]*ota[.:]|teardown|shutdown|timeout|closing log|boot: L",
                line,
                re.IGNORECASE,
            )
        ]

    def restart(self, freeze=None):
        bench_lock.require_held("cyan", "yellow", "purple")
        resolve_board(MAC, enumerate_boards())
        return asyncio.run(control(self.host, restart=True, freeze=freeze))

    def en_reset(self):
        bench_lock.require_held("cyan", "yellow", "purple")
        board = resolve_board(MAC, enumerate_boards())
        _pulse_en(board["port"], uses_usb=True)

    def upload(self):
        bench_lock.require_held("cyan", "yellow", "purple")
        resolve_board(MAC, enumerate_boards())
        asyncio.run(control(self.host, freeze=False))
        with (self.out / "ota.log").open("w", encoding="utf-8") as output:
            result = subprocess.run(
                [str(ESPHOME), "upload", IMAGE, "--device", self.host],
                cwd=REPO,
                stdout=output,
                stderr=subprocess.STDOUT,
                timeout=180,
                check=False,
            )
        self.evidence["ota_exit"] = result.returncode

    def ota_then_boot(self):
        start = len(self.console.lines)
        self.upload()
        if self.evidence["ota_exit"]:
            try:
                wait_for(
                    "reboot after failed upload",
                    lambda: matches(BOOT, self.console.lines[start:]) or None,
                    seconds=8,
                )
            except Refused:
                self.restart()

    def command(self, label, argv, timeout):
        path = self.out / f"{label}.log"
        with path.open("w", encoding="utf-8") as output:
            result = subprocess.run(
                argv,
                cwd=REPO,
                stdout=output,
                stderr=subprocess.STDOUT,
                timeout=timeout,
                check=False,
            )
        return path, result.returncode

    def fleet(self):
        archive = self.out / "fleet"
        config = self.out / "fleet.toml"
        config.write_text(
            f"archive = {json.dumps(str(archive))}\nstate = {json.dumps(str(self.out / 'fleet-state'))}\n"
            f"min_free_mb = 0\ntimeout_s = 180\n[[device]]\nname = {json.dumps(NODE)}\n"
            f"url = {json.dumps(self.base)}\n",
            encoding="utf-8",
        )
        _, code = self.command(
            "fleet",
            [
                sys.executable,
                str(REPO / "script/sdlog_fleet.py"),
                "run",
                "--config",
                str(config),
            ],
            190,
        )
        self.evidence["fleet_exit"] = code
        state_path = self.out / "fleet-state" / f"{NODE}.json"
        self.evidence["fleet_result"] = (
            json.loads(state_path.read_text(encoding="utf-8")).get("last_result")
            if state_path.is_file()
            else "no heartbeat"
        )
        for path in archive.rglob("*.LOG"):
            self.files[f"fleet/{path.name}"] = str(path)

    def format_card(self):
        wait_for(
            "Yellow serial attachment", lambda: self.console.ready.is_set() or None
        )
        self.begin = len(self.console.lines)
        self.en_reset()

        def boot_host():
            lines = self.lines()
            ips = matches(IP, lines)
            if matches(BOOT, lines) and ips:
                return self.host_override or str(IPv4Address(ips[-1][1]))
            return None

        self.host = wait_for("pre-format Yellow boot and IP", boot_host, seconds=90)
        start = len(self.console.lines)
        print("Formatting Yellow's built-in campaign card", flush=True)
        asyncio.run(control(self.host, format_card=True))
        wait_for(
            "format confirmation on the console",
            lambda: confirmed_format(self.lines()[start - self.begin :]),
            seconds=90,
        )
        self.evidence["format_console"] = self.console.lines[start:]

    def run(self):
        self.format_card()
        self.transition("format", self.en_reset)
        first = self.boot("initial")
        floors = matches(CARD_FLOOR, self.lines())
        if floors:
            self.fetch("formatted", floors[0][1] + ".LOG")
        chunk = wait_for(
            f"rotation of {first}", lambda: self.index().get(first), seconds=165
        )
        path, self.evidence["transfer"] = measure_transfer(
            self.base, self.out / "transfer", chunk, lambda: self.status(timeout=60)
        )
        self.files["first"] = str(path) if path else None
        if path is None:
            self.fetch("first", first)

        self.writing()
        self.transition("initial", self.restart)
        warm = self.boot("sw")
        self.fetch("warm", warm, wait=True)

        target, records = self.writing()
        sw_begin = self.begin
        recovery_diagnostics = self.transition("sw", self.en_reset)
        # A rotation can land between writing() and the reset: the torn file is the last one the
        # sw boot opened, up to where the en boot's setup lines start.
        final_opens = matches(OPEN, self.console.lines[sw_begin : self.begin])
        if final_opens:
            target = final_opens[-1][1]
        self.evidence.update(en_target=target, en_writing=records)
        en_first = self.boot("en")
        self.evidence["en_recovery_console"] = recovery_diagnostics
        self.evidence["torn_status"] = self.status()
        self.fetch("torn", target)

        self.writing()
        self.transition("en", self.restart)
        self.boot("recheck")
        self.fetch("torn_again", target)
        self.fetch("en_first", en_first)

        target, self.evidence["ota_writing"] = self.writing()
        diagnostics = self.transition("recheck", self.ota_then_boot)
        # Upload may span a rotation. Take the final open file before teardown.
        final_opens = matches(OPEN, self.boots["recheck"])
        if final_opens:
            target = final_opens[-1][1]
        self.evidence["ota_console"] = diagnostics
        self.boot("ota")
        self.fetch("ota_old", target)

        self.writing()
        trace_start = len(self.console.lines)
        trace_before = self.status()["records"]
        traces = []
        for n in range(12):
            try:
                body = request(self.base, "spitrace?clear=1", timeout=4).decode()
            except (OSError, http.client.HTTPException, UnicodeError) as err:
                body = f"request {n + 1} failed: {err}"
            traces.append(body)
            time.sleep(0.35)
        self.evidence["traces"] = traces
        self.evidence["trace_records"] = [trace_before, self.status()["records"]]
        trace_end = len(self.console.lines)
        freeze = {}
        self.transition(
            "ota",
            lambda: freeze.update(before=self.restart(freeze=True)),
        )
        self.evidence["trace_console"] = self.console.lines[trace_start:trace_end] + [
            line
            for line in self.console.lines[trace_end : self.begin]
            if WATCHDOG.search(line)
        ]
        self.boot("unfreeze")
        freeze["after"] = asyncio.run(control(self.host, freeze=False))
        freeze["records_before"] = self.status()["records"]
        with suppress(
            Refused
        ):  # A live HTTP server with a parked writer is a graded defect.
            wait_for(
                "post-freeze record growth",
                lambda: (
                    True
                    if self.status()["records"] > freeze["records_before"]
                    else None
                ),
                seconds=8,
            )
        freeze["records_after"] = self.status()["records"]
        self.evidence["freeze"] = freeze

        self.fleet()
        self.boots["unfreeze"] = self.lines()
        check_results = {}
        with (
            (self.out / "sdlog-check.log").open("w", encoding="utf-8") as output,
            redirect_stdout(output),
        ):
            for key, path in self.files.items():
                if path is not None:
                    check_results[key] = cmd_check(
                        argparse.Namespace(files=[path], verbose=False, strict=False)
                    )
        self.evidence.update(
            complete=True, boots=self.boots, files=self.files, sdlog_check=check_results
        )
        return self.evidence


def write_report(out, results=None, refusal=None, variant=None):
    payload = {
        "checks": results or {},
        "refused": refusal,
        "not_run": NOT_RUN,
        "variant": variant,
    }
    (out / "report.json").write_text(
        json.dumps(payload, indent=2) + "\n", encoding="utf-8"
    )
    lines = ["# Yellow WiFi SD campaign", ""]
    if refusal:
        lines.extend([f"**REFUSED** — {refusal}", ""])
    if variant:
        lines.extend(
            [", ".join(f"{key}={value}" for key, value in variant.items()), ""]
        )
    for name, result in (results or {}).items():
        lines.extend(
            [
                f"## {name} — {result['result']}",
                "",
                "```json",
                json.dumps(result["evidence"], indent=2),
                "```",
                "",
            ]
        )
    lines.extend(["## Not run", "", *(f"- {item}" for item in NOT_RUN)])
    (out / "report.md").write_text("\n".join(lines) + "\n", encoding="utf-8")


@bench_lock.cli_guard
def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--out", required=True, type=Path, help="new evidence directory"
    )
    parser.add_argument(
        "--host",
        type=lambda value: str(IPv4Address(value)),
        help="override console IPv4 address",
    )
    parser.add_argument(
        "--ref-heap",
        type=int,
        nargs=4,
        metavar=("SETUP_FREE", "SETUP_LARGEST", "LOAD_FREE", "LOAD_LARGEST"),
    )
    args = parser.parse_args()
    args.out = args.out.resolve()
    records = bench_lock.require_held("cyan", "yellow", "purple")
    expected = {
        "cyan": "tests/hil/ring-cyan.yaml",
        "yellow": IMAGE,
        "purple": "tests/hil/ring-purple.yaml",
    }
    for board, image in expected.items():
        mac = bench_lock.board_id(board)
        current = records[mac]
        if board == "yellow" and current.get("image") != image:
            parser.error(f"{board}: held session must record {image}")
        if board != "yellow" and current and current.get("image") != image:
            parser.error(
                f"{board}: held session recorded a different image from {image}"
            )
    try:
        args.out.mkdir(parents=True, exist_ok=True)
        if any(args.out.iterdir()):
            parser.error("--out must be empty")
    except OSError as err:
        parser.error(str(err))
    try:
        with Console(args.out / "console.log") as console:
            capture = Campaign(args, console).run()
        (args.out / "capture.json").write_text(
            json.dumps(capture, indent=2) + "\n", encoding="utf-8"
        )
        results = grade(capture)
    except (
        ValueError,
        KeyError,
        StopIteration,
        OSError,
        http.client.HTTPException,
        subprocess.TimeoutExpired,
        _ChunkFailed,
        _Unreachable,
        aioesphomeapi.APIConnectionError,
    ) as err:
        write_report(args.out, refusal=str(err))
        print(f"REFUSED — {err}", file=sys.stderr)
        return 2
    write_report(args.out, results, variant=capture["variant"])
    print(args.out / "report.md")
    return int(any(row["result"] == "FAIL" for row in results.values()))


if __name__ == "__main__":
    sys.exit(main())

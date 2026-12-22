"""Hardware entry point refusal spies, flash evidence and reflash gate tests."""

import ast
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import subprocess
import sys
import threading
import time
from types import SimpleNamespace
from unittest.mock import Mock

import pytest

SCRIPTS = Path(__file__).resolve().parents[2] / "script/hil"
sys.path.insert(0, str(SCRIPTS))
lock = __import__("bench_lock")
hil_flash = __import__("hil_flash")
measure = __import__("p9_measure")
ports = __import__("ports")
selftest = __import__("selftest")
topology = __import__("topology")
verify = __import__("verify")
sd_check = __import__("sd_check")
busoff_check = __import__("busoff_check")

spec = importlib.util.spec_from_file_location(
    "bench_topo_watch", SCRIPTS / "topo-watch.py"
)
watch = importlib.util.module_from_spec(spec)
spec.loader.exec_module(watch)

NAMES = ("cyan", "yellow", "purple")


def inventory():
    return [
        {
            "name": name,
            "mac": lock.board_id(name) if name != "purple" else "",
            "port": f"fake-{name}",
            "location": "5-1.2",
            "vid_pid": "0x10c4:0xea60" if name == "purple" else "0x303a:0x1001",
            "usb_serial": "0001" if name == "purple" else lock.board_id(name),
        }
        for name in NAMES
    ]


def fake_inventory(monkeypatch):
    for module in (ports, selftest, verify, topology, watch, measure, sd_check):
        monkeypatch.setattr(module, "enumerate_boards", inventory)


def manifest_fixture(tmp_path):
    image = tmp_path / "firmware.factory.bin"
    image.write_bytes(b"fictional-firmware")
    entry = {
        "role": "ring-cyan",
        "board": "cyan",
        "image": str(image),
        "sha256": measure.sha256(image),
        "flash_image": str(image),
        "flash_sha256": measure.sha256(image),
        "flash_offset": "0x0",
        "yaml": "tests/hil/ring-cyan.yaml",
    }
    path = tmp_path / "manifest.json"
    path.write_text(
        json.dumps(
            {
                "images": [entry],
                "sha": "1234567890abcdef",
                "ref": "fake",
                "yaml_sha256": "fake",
                "tool_version": "fictional",
            }
        ),
        encoding="utf-8",
    )
    return path, entry


# Every direct hardware call site is included here, in addition to public entry points.
ENTRY_POINTS = [
    "ports.positional",
    "ports.confirm-purple",
    "ports.mutation_board",
    "ports.mutation_board_raw",
    "selftest.main",
    "selftest.flash",
    "selftest.reset_all",
    "selftest.board_port",
    "selftest.capture",
    "selftest._pulse_en",
    "verify.main",
    "verify.capture",
    "topology.main",
    "topology.capture",
    "topo-watch.main",
    "topo-watch.reader",
    "p9_measure.flash_image",
    "p9_measure.measure",
    "p9_measure.capture",
    "hil_flash.main",
    "hil_flash.flash",
    "sd_check.main",
    "sd_check.read",
    "sd_check.upload",
    "busoff_check.main",
    "busoff_check.open",
]


def entry_call(entry, monkeypatch, tmp_path):
    manifest, image = manifest_fixture(tmp_path)
    pulse = selftest._pulse_en
    calls = {
        "ports.positional": (ports.main, ["ports.py", "cyan"]),
        "ports.confirm-purple": (ports.main, ["ports.py", "--confirm-purple"]),
        "ports.mutation_board": (lambda: ports.mutation_board("purple"), []),
        "ports.mutation_board_raw": (lambda: ports.mutation_board("fake-purple"), []),
        "selftest.main": (
            selftest.main,
            ["selftest.py", "--report", str(tmp_path / "report.md")],
        ),
        "selftest.flash": (
            lambda: selftest.flash("cyan", selftest.PROFILES["cyan"]),
            [],
        ),
        "selftest.reset_all": (lambda: selftest.reset_all(list(NAMES)), []),
        "selftest.board_port": (lambda: selftest.board_port("cyan"), []),
        "selftest.capture": (lambda: selftest.capture("fake-cyan", 0, []), []),
        "selftest._pulse_en": (lambda: pulse("fake-purple", False), []),
        "verify.main": (verify.main, ["verify.py", "--seconds", "0.01"]),
        "verify.capture": (lambda: verify.capture("fake-cyan", 0, {}, "mr-cyan"), []),
        "topology.main": (topology.main, ["topology.py", "--seconds", "0"]),
        "topology.capture": (lambda: topology.capture("fake-cyan", 0, {}, "cyan"), []),
        "topo-watch.main": (watch.main, ["topo-watch.py", "--seconds", "0"]),
        "topo-watch.reader": (
            lambda: watch.reader(
                "fake-cyan", "cyan", [], threading.Lock(), threading.Event()
            ),
            [],
        ),
        "p9_measure.flash_image": (lambda: measure.flash_image(image, manifest), []),
        "p9_measure.measure": (lambda: measure.measure(manifest, ["ring-cyan"], 1), []),
        "p9_measure.capture": (
            lambda: measure.capture("fake-cyan", 0, {}, "ring-cyan"),
            [],
        ),
        "hil_flash.main": (
            hil_flash.main,
            ["hil_flash.py", "cyan", "tests/hil/ring-cyan.yaml"],
        ),
        "sd_check.main": (
            sd_check.main,
            ["sd_check.py", "--out", str(tmp_path / "out")],
        ),
        "sd_check.read": (sd_check.Console(tmp_path / "console.log").read, []),
        "sd_check.upload": (
            sd_check.Campaign(
                SimpleNamespace(out=tmp_path, host=None, ref_heap=None), None
            ).upload,
            [],
        ),
        "busoff_check.main": (
            busoff_check.main,
            ["busoff_check.py", "--out", str(tmp_path / "out")],
        ),
        "busoff_check.open": (
            lambda: busoff_check.Board.open(SimpleNamespace(port="fake-cyan")),
            [],
        ),
        "hil_flash.flash": (
            lambda: hil_flash.flash("cyan", "tests/hil/ring-cyan.yaml"),
            [],
        ),
    }
    function, argv = calls[entry]
    monkeypatch.setattr(sys, "argv", argv)
    return function


def hardware_spies(monkeypatch):
    spies = [
        Mock(side_effect=AssertionError("hardware must not be touched"))
        for _ in range(4)
    ]
    monkeypatch.setattr(verify.serial, "Serial", spies[0])
    monkeypatch.setattr(ports.subprocess, "run", spies[1])
    monkeypatch.setattr(selftest, "HardReset", spies[2])
    monkeypatch.setattr(selftest, "_pulse_en", spies[3])
    return spies


@pytest.mark.parametrize("entry", ENTRY_POINTS)
@pytest.mark.parametrize("state", ["other", "free", "invalid"])
def test_lock_refuses_before_hardware(entry, state, monkeypatch, tmp_path, capsys):
    fake_inventory(monkeypatch)
    if state == "other":
        lock.take(NAMES, owner="espcars/other", purpose="another session")
        monkeypatch.setenv(lock.TOKEN_ENV, "different-token")
    elif state == "invalid":
        lock.directory().mkdir()
        (lock.directory() / "bench.lock").write_text("broken JSON", encoding="utf-8")
    function = entry_call(entry, monkeypatch, tmp_path)
    spies = hardware_spies(monkeypatch)
    if entry.endswith(".main") or entry in ("ports.positional", "ports.confirm-purple"):
        assert function() == 3
        message = capsys.readouterr().err
        assert lock.RUN_HINT in message
    else:
        with pytest.raises(lock.LockError) as error:
            function()
        message = str(error.value)
    if state == "other":
        assert "espcars/other" in message
    elif state == "free":
        assert "not held by BENCH_LOCK_TOKEN" in message
    else:
        assert "bench.lock" in message and "Expecting value" in message
    for spy in spies:
        spy.assert_not_called()


@pytest.mark.parametrize(
    "entry",
    [
        "ports.positional",
        "ports.confirm-purple",
        "ports.mutation_board",
        "selftest.main",
        "selftest.flash",
        "selftest.board_port",
        "verify.main",
        "topology.main",
        "topo-watch.main",
        "hil_flash.main",
        "sd_check.main",
        "sd_check.read",
        "sd_check.upload",
    ],
)
def test_named_refusal_precedes_usb_enumeration(entry, monkeypatch, tmp_path):
    function = entry_call(entry, monkeypatch, tmp_path)
    enumerate_spy = Mock(side_effect=AssertionError("refuse before USB enumeration"))
    for module in (ports, selftest, verify, topology, watch, sd_check):
        monkeypatch.setattr(module, "enumerate_boards", enumerate_spy)
    try:
        result = function()
        assert result == 3
    except lock.LockError:
        pass
    enumerate_spy.assert_not_called()


@pytest.mark.parametrize(
    "entry",
    [
        "verify.main",
        "topology.main",
        "topo-watch.main",
        "selftest.main",
        "selftest.reset_all",
        "p9_measure.measure",
        "sd_check.main",
        "busoff_check.main",
    ],
)
def test_partial_hold_opens_nothing(entry, held, monkeypatch, tmp_path):
    held("cyan", "yellow")
    lock.take(["purple"], owner="espcars/other", purpose="occupied")
    fake_inventory(monkeypatch)
    function = entry_call(entry, monkeypatch, tmp_path)
    if entry == "p9_measure.measure":
        manifest, cyan = manifest_fixture(tmp_path)
        images = [{**cyan, "role": f"ring-{name}", "board": name} for name in NAMES]
        manifest.write_text(json.dumps({"images": images}), encoding="utf-8")

        def function():
            return measure.measure(manifest, ["ring"], 1, flash=True)

    spies = hardware_spies(monkeypatch)
    if entry.endswith(".main"):
        assert function() == 3
    else:
        with pytest.raises(lock.LockError, match="espcars/other"):
            function()
    for spy in spies:
        spy.assert_not_called()


def test_every_hardware_call_site_is_lock_covered():
    found = set()
    for path in SCRIPTS.glob("*.py"):
        tree = ast.parse(path.read_text(encoding="utf-8"))
        for function in (
            n
            for n in ast.walk(tree)
            if isinstance(n, (ast.FunctionDef, ast.AsyncFunctionDef))
        ):
            for call in (n for n in ast.walk(function) if isinstance(n, ast.Call)):
                callee = ast.unparse(call.func)
                hardware = callee in ("serial.Serial", "HardReset")
                if callee in (
                    "subprocess.run",
                    "subprocess.Popen",
                    "subprocess.check_call",
                    "subprocess.check_output",
                ):
                    arguments = list(ast.walk(call))
                    hardware |= any(
                        isinstance(n, ast.Constant)
                        and isinstance(n.value, str)
                        and n.value in ("esptool", "esphome")
                        for n in arguments
                    )
                    hardware |= any(
                        isinstance(n, ast.Name) and n.id == "ESPHOME" for n in arguments
                    )
                if hardware:
                    found.add(f"{path.stem}.{function.name}")
    pinned = {
        "ports.mutation_board",
        "hil_flash.flash",
        "selftest._pulse_en",
        "selftest.capture",
        "verify.capture",
        "topology.capture",
        "topo-watch.reader",
        "p9_measure.flash_image",
        "sd_check.read",
        "sd_check.upload",
        "busoff_check.open",
    }
    assert found == pinned
    assert found <= set(ENTRY_POINTS)


@pytest.mark.parametrize("flags", [[], ["--json"]])
def test_passive_ports_stays_lock_free(monkeypatch, flags):
    fake_inventory(monkeypatch)
    monkeypatch.setattr(sys, "argv", ["ports.py", *flags])
    assert ports.main() == 0
    assert not lock.directory().exists()


def test_flash_records_unknown_then_image(held, monkeypatch, capsys):
    held("cyan")
    fake_inventory(monkeypatch)
    seen = []

    def upload(command, **_kwargs):
        seen.append(lock.require_held("cyan")[lock.board_id("cyan")])
        assert "--no-logs" in command and command[1] == "run"
        return SimpleNamespace(returncode=0)

    monkeypatch.setattr(hil_flash.subprocess, "run", upload)
    monkeypatch.setattr(hil_flash, "commit_id", lambda: "ESPCars@12345678+dirty")
    monkeypatch.setattr(hil_flash, "factory_sha256", lambda *_args: "b" * 64)
    lock.record_flash("cyan", image="previous")
    assert selftest.flash("cyan", selftest.PROFILES["cyan"])
    assert (
        seen[0]["image"] == "unknown"
        and seen[0]["sha256"] is None
        and seen[0]["commit"] is None
    )
    record = lock.require_held("cyan")[lock.board_id("cyan")]
    assert record["image"] == "tests/hil/selftest-master.yaml"
    assert record["sha256"] == "b" * 64 and record["commit"] == "ESPCars@12345678+dirty"
    assert record["flashed_utc"]
    assert (
        "== Flashing cyan (tests/hil/selftest-master.yaml) on fake-cyan =="
        in capsys.readouterr().out
    )


def test_hil_flash_non_rig_board_exits_3(monkeypatch, capsys):
    monkeypatch.setattr(
        sys, "argv", ["hil_flash.py", "white", "tests/hil/ring-cyan.yaml"]
    )
    spies = hardware_spies(monkeypatch)
    assert hil_flash.main() == 3
    assert "Traceback" not in capsys.readouterr().err
    for spy in spies:
        spy.assert_not_called()


@pytest.mark.parametrize("failure", ["exit", "interrupt", "exception", "probe"])
def test_failed_flash_stays_unknown(held, monkeypatch, failure):
    held("cyan")
    fake_inventory(monkeypatch)
    lock.record_flash("cyan", image="previous")
    if failure == "probe":
        monkeypatch.setattr(
            hil_flash, "mutation_board", Mock(side_effect=ValueError("probe failed"))
        )
    else:
        result = Mock(return_value=SimpleNamespace(returncode=1))
        if failure != "exit":
            result.side_effect = (
                KeyboardInterrupt if failure == "interrupt" else OSError
            )
        monkeypatch.setattr(hil_flash.subprocess, "run", result)
    if failure == "exit":
        assert hil_flash.flash("cyan", "tests/hil/ring-cyan.yaml") == 1
    else:
        with pytest.raises((KeyboardInterrupt, OSError, ValueError)):
            hil_flash.flash("cyan", "tests/hil/ring-cyan.yaml")
    record = lock.require_held("cyan")[lock.board_id("cyan")]
    assert (
        record["image"] == "unknown"
        and record["sha256"] is None
        and record["commit"] is None
    )


@pytest.mark.parametrize(
    "kind", ["fresh", "stale", "ambiguous", "missing", "no-storage"]
)
def test_sha256_null_when_bin_stale_or_ambiguous(tmp_path, kind):
    config = tmp_path / "ring.yaml"
    storage = tmp_path / ".esphome/storage/ring.yaml.json"
    storage.parent.mkdir(parents=True)
    if kind != "no-storage":
        storage.write_text('{"name":"fictional-node"}', encoding="utf-8")
    build = tmp_path / ".esphome/build/fictional-node"
    build.mkdir(parents=True)
    started = time.time() - 10
    binary = build / "firmware.factory.bin"
    if kind != "missing":
        binary.write_bytes(b"fictional-firmware")
    if kind == "stale":
        os.utime(binary, (started - 10, started - 10))
    if kind == "ambiguous":
        (build / "other.factory.bin").write_bytes(b"different")
    # A fresh image for a different node must never be selected.
    other = tmp_path / ".esphome/build/other-node"
    other.mkdir()
    (other / "firmware.factory.bin").write_bytes(b"foreign")
    result = hil_flash.factory_sha256(config, started)
    assert result == (
        hashlib.sha256(b"fictional-firmware").hexdigest() if kind == "fresh" else None
    )


@pytest.mark.parametrize(
    "dirty,expected",
    [(0, "ESPCars@12345678"), (1, "ESPCars@12345678+dirty"), (128, None)],
)
def test_commit_record(monkeypatch, dirty, expected):
    run = Mock(
        side_effect=[
            SimpleNamespace(stdout="12345678\n"),
            SimpleNamespace(returncode=dirty),
        ]
    )
    monkeypatch.setattr(hil_flash.subprocess, "run", run)
    assert hil_flash.commit_id() == expected
    assert run.call_args_list[0].args[0] == ["git", "rev-parse", "--short=8", "HEAD"]
    assert run.call_args_list[1].args[0] == ["git", "diff", "--quiet", "HEAD", "--"]
    run.side_effect = OSError
    assert hil_flash.commit_id() is None


def test_p9_flash_records_manifest(held, monkeypatch, tmp_path):
    held("cyan")
    fake_inventory(monkeypatch)
    path, entry = manifest_fixture(tmp_path)
    records = []

    def upload(command, **_kwargs):
        records.append(lock.require_held("cyan")[lock.board_id("cyan")])
        assert "esptool" in command and "write-flash" in command
        return SimpleNamespace(returncode=0)

    monkeypatch.setattr(measure.subprocess, "run", upload)
    measure.flash_image(entry, path)
    assert records[0]["image"] == "unknown"
    record = lock.require_held("cyan")[lock.board_id("cyan")]
    assert record["image"] == entry["yaml"]
    assert (
        record["sha256"] == entry["flash_sha256"]
        and record["commit"] == "ESPCars@12345678"
    )


@pytest.mark.parametrize("script", ["flash.sh", "flash-perf.sh"])
def test_flash_sh_refuses_without_token(script):
    # Pin the interpreter: CI has no .venv, so the scripts' default would not exist.
    result = subprocess.run(
        ["bash", str(SCRIPTS / script)],
        capture_output=True,
        text=True,
        check=False,
        env={**os.environ, "ESPCARS_PYTHON": sys.executable},
    )
    assert result.returncode == 3
    assert (
        "not held by BENCH_LOCK_TOKEN" in result.stderr
        and lock.RUN_HINT in result.stderr
    )
    text = (SCRIPTS / script).read_text(encoding="utf-8")
    assert "script/hil/hil_flash.py" in text
    assert ".venv/bin/esphome run" not in text
    # The whole selection is checked before the first upload. The header comment
    # names hil_flash.py too, so compare the commands only.
    code = "\n".join(
        line for line in text.splitlines() if not line.lstrip().startswith("#")
    )
    assert code.index("bench_lock.py check") < code.index("hil_flash.py")


def ring_records(perf=False):
    for name in NAMES:
        lock.record_flash(
            name,
            image=f"tests/hil/ring{'-perf' if perf else ''}-{name}.yaml",
            commit="ESPCars@12345678",
            sha256="a" * 64,
        )


@pytest.mark.parametrize("records", ["none", "old-session", "one", "unknown", "wrong"])
def test_verify_requires_ring_images_this_session(held, monkeypatch, capsys, records):
    if records == "old-session":
        held(*NAMES)
        ring_records()
        lock.release()
        monkeypatch.delenv(lock.TOKEN_ENV)
    held(*NAMES)
    if records == "one":
        lock.record_flash("cyan", image="tests/hil/ring-cyan.yaml")
    elif records == "wrong":
        for name in NAMES:
            lock.record_flash(
                name, image="tests/hil/" + selftest.PROFILES[name]["config"]
            )
    elif records == "unknown":
        ring_records()
        lock.record_flash("yellow")
    monkeypatch.setattr(sys, "argv", ["verify.py"])
    spies = hardware_spies(monkeypatch)
    assert verify.main() == 3
    for spy in spies:
        spy.assert_not_called()
    # A refusal shows which record is wrong.
    output = capsys.readouterr().out
    records = lock.require_held(*NAMES)
    for name in NAMES:
        record = records[lock.board_id(name)]
        assert (
            f"Image {name}: image={record.get('image')} "
            f"commit={record.get('commit')} sha256={record.get('sha256')}"
        ) in output


def test_verify_refuses_mixed_perf(held, monkeypatch):
    held(*NAMES)
    ring_records()
    lock.record_flash("yellow", image="tests/hil/ring-perf-yellow.yaml")
    monkeypatch.setattr(sys, "argv", ["verify.py"])
    spies = hardware_spies(monkeypatch)
    assert verify.main() == 3
    for spy in spies:
        spy.assert_not_called()


@pytest.mark.parametrize("perf", [False, True])
def test_verify_prints_image_records(held, monkeypatch, capsys, perf):
    held(*NAMES)
    ring_records(perf)
    monkeypatch.setattr(verify, "enumerate_boards", list)
    monkeypatch.setattr(sys, "argv", ["verify.py"])
    # Reaches the absent-board gate only after accepting the current session's images.
    assert verify.main() == 2
    output = capsys.readouterr().out
    for name in NAMES:
        assert f"tests/hil/ring{'-perf' if perf else ''}-{name}.yaml" in output
    assert output.count("ESPCars@12345678") == 3 and output.count("a" * 64) == 3


@pytest.mark.parametrize("correct", [False, True])
def test_selftest_no_flash_requires_selftest_image(
    held, monkeypatch, tmp_path, correct
):
    held(*NAMES)
    if correct:
        for name in NAMES:
            lock.record_flash(
                name, image="tests/hil/" + selftest.PROFILES[name]["config"]
            )
    else:
        ring_records()
    monkeypatch.setattr(
        sys,
        "argv",
        ["selftest.py", "--no-flash", "--report", str(tmp_path / "report.md")],
    )
    monkeypatch.setattr(selftest, "enumerate_boards", list)
    spies = hardware_spies(monkeypatch)
    assert selftest.main() == (1 if correct else 3)
    assert (tmp_path / "report.md").exists() == correct
    for spy in spies:
        spy.assert_not_called()


@pytest.mark.parametrize("exists", [False, True])
def test_selftest_lock_refusal_leaves_report_untouched(
    monkeypatch, tmp_path, exists, capsys
):
    report = tmp_path / "BENCH-STATE.md"
    if exists:
        report.write_text("previous evidence", encoding="utf-8")
    fake_inventory(monkeypatch)
    lock.take(NAMES, owner="espcars/other", purpose="occupied")
    monkeypatch.setattr(sys, "argv", ["selftest.py", "--report", str(report)])
    spies = hardware_spies(monkeypatch)
    assert selftest.main() == 3
    if exists:
        assert report.read_text(encoding="utf-8") == "previous evidence"
    else:
        assert not report.exists()
    output = capsys.readouterr()
    assert "reach" not in output.out and "Unreachable" not in output.out
    for spy in spies:
        spy.assert_not_called()


@pytest.mark.parametrize(
    "entry",
    [
        "verify.main",
        "topology.main",
        "topo-watch.main",
        "selftest.main",
        "p9_measure.measure",
    ],
)
def test_worker_lock_refusal_reaches_cli_without_report(
    entry, held, monkeypatch, tmp_path
):
    held(*NAMES)
    ring_records()
    fake_inventory(monkeypatch)
    function = entry_call(entry, monkeypatch, tmp_path)
    if entry == "selftest.main":
        for name in NAMES:
            lock.record_flash(
                name, image="tests/hil/" + selftest.PROFILES[name]["config"]
            )
        report = tmp_path / "report.md"
        report.write_text("previous evidence", encoding="utf-8")
        monkeypatch.setattr(
            sys,
            "argv",
            ["selftest.py", "--no-flash", "--seconds", "0", "--report", str(report)],
        )
    monkeypatch.setattr(
        lock,
        "require_port",
        Mock(side_effect=lock.LockError("ownership changed before console open")),
    )
    spies = hardware_spies(monkeypatch)
    if entry.endswith(".main"):
        assert function() == 3
    else:
        with pytest.raises(lock.LockError, match="ownership changed"):
            function()
    if entry == "selftest.main":
        assert report.read_text(encoding="utf-8") == "previous evidence"
    for spy in spies:
        spy.assert_not_called()


def test_positional_ports_invalidates_flash_record(held, monkeypatch, capsys):
    held(*NAMES)
    ring_records()
    fake_inventory(monkeypatch)
    monkeypatch.setattr(sys, "argv", ["ports.py", "cyan"])
    assert ports.main() == 0
    assert capsys.readouterr().out.strip() == "fake-cyan"
    # A manual `esphome run ... --device fake-cyan` may follow: no ring proof survives.
    record = lock.require_held("cyan")[lock.board_id("cyan")]
    assert (
        record["image"] == "unknown"
        and record["sha256"] is None
        and record["commit"] is None
    )
    monkeypatch.setattr(sys, "argv", ["verify.py"])
    spies = hardware_spies(monkeypatch)
    assert verify.main() == 3
    for spy in spies:
        spy.assert_not_called()


def test_positional_ports_leaves_foreign_entry_untouched(monkeypatch, capsys):
    token = "0123456789abcdef"
    data = {
        "schema": lock.SCHEMA,
        "held": [
            {
                "token": token,
                "owner": "esp_timing/x",
                "purpose": "foreign session",
                "started_utc": lock.now(),
                "boards": [lock.board_id("cyan")],
                "host": "fictional-host",
                "pid": 4242,
            }
        ],
        "left": {},
    }
    lock.directory().mkdir(parents=True, exist_ok=True)
    (lock.directory() / "bench.lock").write_text(json.dumps(data), encoding="utf-8")
    monkeypatch.setenv(lock.TOKEN_ENV, token)
    fake_inventory(monkeypatch)
    monkeypatch.setattr(sys, "argv", ["ports.py", "cyan"])
    assert ports.main() == 0
    assert capsys.readouterr().out.strip() == "fake-cyan"
    assert lock.read() == data


@pytest.mark.filterwarnings("error::pytest.PytestUnhandledThreadExceptionWarning")
@pytest.mark.parametrize(
    "entry", ["verify.main", "topology.main", "selftest.main", "topo-watch.main"]
)
def test_worker_port_vanish_is_capture_failure(
    entry, held, monkeypatch, tmp_path, capsys
):
    held(*NAMES)
    ring_records()
    fake_inventory(monkeypatch)
    function = entry_call(entry, monkeypatch, tmp_path)
    report = tmp_path / "report.md"
    if entry == "selftest.main":
        for name in NAMES:
            lock.record_flash(
                name, image="tests/hil/" + selftest.PROFILES[name]["config"]
            )
        monkeypatch.setattr(
            sys,
            "argv",
            ["selftest.py", "--no-flash", "--seconds", "0", "--report", str(report)],
        )
    elif entry == "verify.main":
        # verify divides laps by --seconds; keep the capture short but nonzero.
        monkeypatch.setattr(sys, "argv", ["verify.py", "--seconds", "0.01"])
    elif entry == "topo-watch.main":
        # --seconds 0 means "forever"; one polling round prints the sink.
        monkeypatch.setattr(sys, "argv", ["topo-watch.py", "--seconds", "1"])

    # Purple renumbers away between the main thread's resolution and the
    # worker's own passive re-resolution in require_port.
    resolve = ports.resolve_board

    def vanishing(want, boards=None):
        if want == "fake-purple":
            raise ValueError(f"{want}: expected one identity, found 0")
        return resolve(want, boards)

    monkeypatch.setattr(ports, "resolve_board", vanishing)
    opened = []

    class QuietSerial:
        def __init__(self, *_args, **_kwargs):
            self.port = None

        def open(self):
            opened.append(self.port)

        def read(self, _size=1):
            time.sleep(0.01)
            return b""

        def readline(self):
            return b""

        def close(self):
            pass

    monkeypatch.setattr(verify.serial, "Serial", QuietSerial)
    code = function()
    output = capsys.readouterr()
    assert "fake-purple" not in opened and "fake-cyan" in opened
    if entry == "verify.main":
        assert code == 1
        assert "capture failed" in output.out
    elif entry == "topology.main":
        assert "WARNING purple" in output.err
    elif entry == "selftest.main":
        assert code == 1
        assert report.exists()
        monkeypatch.setattr(
            ports.subprocess,
            "run",
            Mock(
                return_value=SimpleNamespace(
                    returncode=0, stdout=f"MAC: {ports.PURPLE_MAC}"
                )
            ),
        )
        assert selftest.reset_all(["purple"]) == ["purple"]
    else:
        assert f"{watch.RED}!{watch.RESET} purple:" in output.out

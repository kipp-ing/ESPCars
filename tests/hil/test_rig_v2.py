"""Rig v2 host guards and evidence gates; no board, socket or reset required."""

import importlib.util
from pathlib import Path
import re
import sys
from types import SimpleNamespace
from unittest.mock import Mock

import pytest

SCRIPTS = Path(__file__).resolve().parents[2] / "script/hil"
sys.path.insert(0, str(SCRIPTS))
ports = __import__("ports")
selftest = __import__("selftest")
topology = __import__("topology")
verify = __import__("verify")


def board(name, mac="", port=None, location="5-1.2"):
    return {
        "name": name,
        "mac": mac,
        "port": port or f"fictional-{name}",
        "location": location,
        "vid_pid": "0x10c4:0xea60" if name == "purple" else "0x303a:0x1001",
        "usb_serial": "0001" if name == "purple" else mac,
    }


def test_descriptor_cast_and_foreign_boards_are_passive(monkeypatch):
    devices = [
        SimpleNamespace(
            device=f"fictional-{i}",
            vid=0x303A,
            pid=0x1001,
            serial_number=mac.lower(),
            location="rear",
            product="test",
        )
        for i, mac in enumerate(ports.KNOWN_MACS | ports.FOREIGN_MACS)
    ]
    monkeypatch.setattr(ports.list_ports, "comports", lambda: devices)
    reset = Mock(side_effect=AssertionError("enumeration must never reset"))
    monkeypatch.setattr(ports.subprocess, "run", reset)
    found = ports.enumerate_boards()
    assert {b["name"] for b in found} == {
        "cyan",
        "yellow",
        "purple",
        "white",
        "timing-c5",
        "timing-c6",
        "foreign-green",
        "foreign-orange",
    }
    assert sum(b["foreign"] for b in found) == 2
    reset.assert_not_called()


@pytest.mark.parametrize(
    "mac,name",
    list(ports.FOREIGN_MACS.items())
    + [
        ("DC:54:75:E1:B2:8C", "white"),
        ("14:C1:9F:8B:24:DC", "timing-c5"),
        ("AC:EB:E6:D4:00:CC", "timing-c6"),
    ],
)
@pytest.mark.parametrize("selector", ["name", "mac", "port"])
def test_forbidden_identity_never_reaches_probe(monkeypatch, mac, name, selector):
    item = board(name, mac)
    reset = Mock()
    monkeypatch.setattr(ports.subprocess, "run", reset)
    with pytest.raises(ValueError, match="never flash or reset"):
        ports.mutation_board(item[selector], [item])
    reset.assert_not_called()


def test_unknown_or_ambiguous_names_do_not_select_an_arbitrary_port():
    cyan = board("cyan", "A0:F2:62:45:E0:C0")
    for targets in ([], [cyan, cyan], [board(None)]):
        with pytest.raises(ValueError):
            ports.resolve_board("cyan", targets)


@pytest.mark.parametrize("location", ["", "8-4.1"])
def test_purple_hub_port_is_not_identity_the_chip_mac_is(monkeypatch, location, held):
    held("purple")
    probe = Mock(return_value=Mock(returncode=0, stdout="MAC: 94:b9:7e:e4:80:c0"))
    monkeypatch.setattr(ports.subprocess, "run", probe)
    got = ports.mutation_board("purple", [board("purple", location=location)])
    assert got["chip_confirmed"] and probe.call_count == 1


def test_duplicate_factory_serial_never_resets(monkeypatch, held):
    held("purple")
    probe = Mock()
    monkeypatch.setattr(ports.subprocess, "run", probe)
    with pytest.raises(ValueError):
        ports.mutation_board("purple", [board("purple"), board("purple", port="other")])
    probe.assert_not_called()


@pytest.mark.parametrize(
    "output,code,passes",
    [
        ("MAC: 94:b9:7e:e4:80:c0", 0, True),
        ("MAC: 02:00:00:00:00:01", 0, False),
        ("MAC: 94:b9:7e:e4:80:c0", 1, False),
        ("no MAC", 0, False),
    ],
)
def test_purple_targeted_chip_confirmation(monkeypatch, output, code, passes, held):
    held("purple")
    probe = Mock(return_value=SimpleNamespace(stdout=output, returncode=code))
    monkeypatch.setattr(ports.subprocess, "run", probe)
    purple = board("purple")
    attached = [purple, board("foreign-green", next(iter(ports.FOREIGN_MACS)))]
    if passes:
        confirmed = ports.mutation_board("purple", attached)
        assert confirmed["mac"] == ports.PURPLE_MAC
        assert confirmed["port"] == purple["port"]
        assert confirmed["chip_confirmed"]
    else:
        with pytest.raises(ValueError, match="MAC not confirmed"):
            ports.mutation_board("purple", attached)
    assert probe.call_count == 1
    command = probe.call_args.args[0]
    assert command[command.index("--port") + 1] == purple["port"]
    assert command[-1] == "read-mac"
    assert "write-flash" not in command


def test_slot_map_and_bidirectional_target():
    assert topology.PORT_BUS is selftest.PORT_BUS
    for name, a, b in (
        ("cyan", "can1", "can2"),
        ("yellow", "can1", "can2"),
        ("purple", "can0", "mcp2515"),
    ):
        assert topology.slot_of(name, a) == f"{name}.bus0"
        assert topology.slot_of(name, b) == f"{name}.bus1"
    reports = {}
    for spec in selftest.TARGET:
        a, b = spec.split("=")
        reports[a] = {"heard": [{"slot": b}]}
        reports[b] = {"heard": [{"slot": a}]}
    assert not topology.expect_problems(reports, selftest.TARGET)
    reports["purple.bus1"]["heard"] = []
    assert topology.expect_problems(reports, selftest.TARGET) == [
        "expected purple.bus1 to hear cyan.bus1, it does not"
    ]
    assert topology.expect_problems(reports, ["cyan.bus0=cyan.bus0", "invalid"])


def good_result(name):
    gates = dict.fromkeys(("rail", "bus", "lin", "sd"), ("PASS", "measured"))
    gates["sd"] = ("SKIP", "not_fitted")
    if name == "yellow":
        gates["rail"] = gates["lin"] = ("SKIP", "not_applicable")
    if name == "cyan":
        gates["lin.selftest"] = ("PASS", "schedule_on_time")
    topo = {}
    for (node, port), bus in topology.PORT_BUS.items():
        if node != name:
            continue
        gates[f"xcvr.{port}"] = ("PASS", "physical_echo")
        slot = f"{name}.bus{bus}"
        for spec in selftest.TARGET:
            a, b = spec.split("=")
            if slot in (a, b):
                topo[port] = {"heard": [b if slot == a else a], "flags": []}
    return gates, topo, ("PASS", "none")


def test_selftest_requires_missing_board_gates_verdict_and_topology():
    results = {name: good_result(name) for name in selftest.PROFILES}
    assert all(selftest.result_passes(name, result) for name, result in results.items())
    assert not selftest.wiring_problems(results)
    assert "| **yellow** | PASS | n/a" in selftest.render(results, [])
    assert selftest.wiring_problems({"cyan": results["cyan"]})
    gates, topo, verdict = results["purple"]
    assert not selftest.result_passes("purple", (gates, topo, None))
    del gates["bus"]
    assert not selftest.result_passes("purple", (gates, topo, verdict))


def test_failed_xcvr_and_unqualified_peer_never_get_wiring_verdict():
    results = {name: good_result(name) for name in selftest.PROFILES}
    results["purple"][0]["xcvr.mcp2515"] = ("FAIL", "no_echo")
    report = selftest.render(results, [])
    assert "`purple.bus1` (`mcp2515`) — xcvr gate FAIL" in report
    assert "| `purple.bus1` |" not in report
    cyan_line = next(
        line for line in report.splitlines() if line.startswith("| `cyan.bus1` |")
    )
    assert "purple.bus1" not in cyan_line
    assert selftest.wiring_problems(results)
    results["cyan"][0]["rail"] = ("FAIL", "5V")
    assert "| `cyan.bus0` |" not in selftest.render(results, [])


def lin_stats(**lifetime):
    """One linbus statistics line as the firmware logs it."""

    def count(key):
        return f"0|{lifetime.get(key, 0)}"

    return (
        f"[I][linbus:176]: LIN stats (window|lifetime): req {count('req')} ans {count('ans')}"
        f" rx_bytes {count('rx_bytes')} frames {count('frames')} bus_bytes 0 ids 0"
        f" csum {count('csum')} send_fail {count('send_fail')} no_resp {count('no_resp')}"
        f" framing {count('framing')} pid {count('pid')} coll {count('coll')} load 0.0% err 0.00%\n"
    )


GOOD_LIN = {
    # 400 requests, 12 lost: 3 % within budget, every one of them detected.
    "mr-cyan": lin_stats(
        req=100,
        frames=97,
        csum=1,
        no_resp=2,
        framing=0,
        pid=0,
    )
    + lin_stats(
        req=500,
        frames=485,
        csum=4,
        no_resp=10,
        framing=1,
        pid=0,
    ),
    "mr-purple": lin_stats(ans=100, frames=98, csum=2, framing=0, pid=0)
    + lin_stats(
        ans=490,
        frames=478,
        csum=14,
        framing=0,
        pid=0,
    ),
    "mr-yellow": "",
}


GOOD_RTT = (
    "RING rtt n=90 p50=2400us p99=5200us min=2000us max=9000us"
    " mean=2700us lost=0 over=0\n"
)


@pytest.mark.parametrize("name", list(verify.CRITERIA))
def test_verify_accepts_only_complete_new_cast_evidence(name):
    log = (
        "\n".join(verify.CRITERIA[name]["need"])
        + "\nRING lap 25 closed\nRING lap 100 closed\n"
        + GOOD_LIN[name]
        + "[E][ring:071]: LIN error: checksum\n"
    )
    if name == "mr-cyan":
        log += GOOD_RTT
    assert verify.assess(name, log, 75)[0] == (name != "mr-yellow")
    log = log.replace("[E][ring:071]: LIN error: checksum\n", "")
    assert verify.assess(name, log, 75)[0]
    assert not verify.assess(name, "", 75)[0]
    for problem in (
        "TOKEN LOST",
        "YELLOW degraded",
        "bus-off",
        "TEC 1",
        "REC=1",
        "Port 0 stats: bus_err 0\nPort 0 stats: bus_err 1",
        "__CAPTURE_ERROR__",
    ):
        bad = problem + "\n" + log if problem == "__CAPTURE_ERROR__" else log + problem
        assert not verify.assess(name, bad, 75)[0]


def cyan_log(first, last):
    return (
        "RING LIN echo 25\nRING lap 25 closed\nRING lap 100 closed\n"
        + lin_stats(**first)
        + lin_stats(**last)
        + GOOD_RTT
    )


BASE = {
    "req": 100,
    "frames": 100,
    "csum": 0,
    "no_resp": 0,
    "framing": 0,
    "pid": 0,
}


def test_verify_lin_budget_and_accounting():
    def later(**delta):
        return {k: v + delta.get(k, 0) for k, v in BASE.items()}

    # 2 of 400 still in flight at the window ends: tolerated.
    assert verify.assess("mr-cyan", cyan_log(BASE, later(req=400, frames=398)), 75)[0]
    # Within budget, but losses nobody counted: the receiver missed them.
    ok, note = verify.lin_gate("mr-cyan", cyan_log(BASE, later(req=400, frames=390)))
    assert not ok and "10 unaccounted" in note
    # Every loss detected, but over the 10 % budget: a real fault, not bench noise.
    assert not verify.assess(
        "mr-cyan",
        cyan_log(BASE, later(req=400, frames=350, no_resp=50)),
        75,
    )[0]
    # A dead slave: everything detected, nothing answered.
    assert not verify.assess(
        "mr-cyan", cyan_log(BASE, later(req=400, no_resp=400)), 75
    )[0]
    # One line is no window.
    assert not verify.lin_gate("mr-cyan", lin_stats(**BASE))[0]


def test_verify_lin_window_uses_complete_lifetime_samples():
    text = lin_stats(req=10, frames=9) + lin_stats(req=40, frames=38, no_resp=2)
    text += lin_stats(req=99, frames=99).split(" err ")[0]
    assert verify.lin_window(text) == {
        "req": 30,
        "ans": 0,
        "rx_bytes": 0,
        "frames": 29,
        "ids": 0,
        "csum": 0,
        "send_fail": 0,
        "no_resp": 2,
        "framing": 0,
        "pid": 0,
        "coll": 0,
    }


@pytest.mark.parametrize("name", ["mr-cyan", "mr-purple"])
def test_verify_legacy_lin_statistics_require_reflash(name):
    old = (
        "[I][linbus:176]: === LIN Bus Statistics (10s window | lifetime) ===\n"
        "[I][linbus:177]: Frames RX: 10 | 50\n"
        "[I][linbus:178]: No Responses: 0 | 0\n"
    )
    for text in (old + old, old + GOOD_LIN[name]):
        ok, note = verify.lin_gate(name, text)
        assert not ok and "reflash" in note


def test_verify_purple_lin_budget():
    first = {
        "ans": 100,
        "frames": 100,
        "csum": 0,
        "framing": 0,
        "pid": 0,
    }
    assert not verify.lin_gate(
        "mr-purple",
        lin_stats(**first) + lin_stats(**{**first, "ans": 500, "csum": 41}),
    )[0]
    assert not verify.lin_gate("mr-purple", lin_stats(**first) + lin_stats(**first))[0]


def test_verify_rejects_reset_or_insufficient_laps():
    for laps in ("25\n", "100\n25\n", "25\n50\n"):
        log = (
            GOOD_LIN["mr-cyan"]
            + GOOD_RTT
            + "RING LIN echo 25\n"
            + "\n".join(f"RING lap {n} closed" for n in laps.splitlines())
        )
        assert not verify.assess("mr-cyan", log, 75)[0]


def test_foreign_explicit_selftest_selector_does_not_fall_back(monkeypatch):
    item = board("foreign-green", "F0:F5:BD:0E:DD:50")
    monkeypatch.setattr(selftest, "enumerate_boards", lambda: [item])
    monkeypatch.setattr(sys, "argv", ["selftest.py", "--port", item["port"]])
    flash = Mock()
    monkeypatch.setattr(selftest, "flash", flash)
    with pytest.raises(SystemExit) as exc:
        selftest.main()
    assert exc.value.code == 2
    flash.assert_not_called()


def test_reset_authorizes_all_then_bursts_and_refuses_foreign(monkeypatch, held):
    held("cyan", "yellow", "purple")
    order = []
    monkeypatch.setattr(
        selftest, "mutation_board", lambda n: order.append(("auth", n)) or board(n)
    )
    pulse = Mock(side_effect=lambda port, uses_usb: order.append(("pulse", uses_usb)))
    monkeypatch.setattr(selftest, "_pulse_en", pulse)
    assert not selftest.reset_all(["cyan", "yellow", "purple"])
    # every identity is settled before the first pulse: the burst stays tight
    assert [o[0] for o in order] == ["auth"] * 3 + ["pulse"] * 3
    # native USB-JTAG for the C6/C5, the CP2102 EN line for the classic ESP32
    assert [o[1] for o in order[3:]] == [True, True, False]
    monkeypatch.setattr(selftest, "mutation_board", ports.mutation_board)
    monkeypatch.setattr(
        ports, "enumerate_boards", lambda: [board("foreign-green", "F0:F5:BD:0E:DD:50")]
    )
    pulse.reset_mock()
    assert selftest.reset_all(["foreign-green"]) == ["foreign-green"]
    pulse.assert_not_called()


def test_reset_failure_keeps_other_boards(monkeypatch, held):
    held("cyan", "yellow", "purple")
    monkeypatch.setattr(selftest, "mutation_board", board)

    def pulse(port, uses_usb):
        if not uses_usb:
            raise selftest.serial.SerialException("gone")

    monkeypatch.setattr(selftest, "_pulse_en", pulse)
    assert selftest.reset_all(["cyan", "yellow", "purple"]) == ["purple"]


def test_live_friendly_names_follow_current_cast():
    spec = importlib.util.spec_from_file_location(
        "topo_watch", SCRIPTS / "topo-watch.py"
    )
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    assert module.nice("A0:F2:62:45:E0:C0") == "cyan"
    assert module.nice("94:B9:7E:E4:80:C0") == "purple"
    assert module.nice("02:00:00:00:00:01") == "02:00:00:00:00:01"


def test_absent_cast_retains_all_reach_rows_and_writes_report(
    monkeypatch, tmp_path, held
):
    held("cyan", "yellow", "purple")
    path = tmp_path / "report.md"
    monkeypatch.setattr(selftest, "enumerate_boards", list)
    monkeypatch.setattr(sys, "argv", ["selftest.py", "--report", str(path)])
    flash = Mock()
    monkeypatch.setattr(selftest, "flash", flash)
    assert selftest.main() == 1
    flash.assert_not_called()
    report = path.read_text()
    for name in selftest.PROFILES:
        assert f"**{name}** | FAIL" in report
    assert "first broken: `reach`" in report


def test_purple_name_without_bridge_descriptor_never_probes(monkeypatch, held):
    held("purple")
    candidate = board("purple")
    candidate["vid_pid"] = "0x303a:0x1001"
    probe = Mock()
    monkeypatch.setattr(ports.subprocess, "run", probe)
    with pytest.raises(ValueError):
        ports.mutation_board("purple", [candidate])
    probe.assert_not_called()


def test_board_configs_keep_binding_power_pins_and_probe_order():
    # Inspect literal hardware assignments, independent of the unavailable C1 schema.
    import yaml

    class Loader(yaml.SafeLoader):
        pass

    def tagged(loader, node):
        if isinstance(node, yaml.MappingNode):
            return loader.construct_mapping(node, deep=True)
        return loader.construct_scalar(node)

    for tag in ("!include", "!lambda", "!extend"):
        Loader.add_constructor(tag, tagged)
    root = Path(__file__).parent

    def read(name):
        return yaml.load((root / name).read_text(), Loader=Loader)

    power = read("cyan_power.yaml")
    assert power["fusb302b"]["request_voltage"] == 12
    assert power["fusb302b"]["interrupt_pin"] == "GPIO0"
    # A pinned commit, never a local path or a moving branch (#95).
    (external,) = power["external_components"]
    assert external["source"]["type"] == "git"
    assert re.fullmatch(r"[0-9a-f]{40}", external["source"]["ref"])
    assert power["i2c"]["sda"] == "GPIO21" and power["i2c"]["scl"] == "GPIO22"
    for name in ("selftest.yaml", "ring-cyan.yaml"):
        config = read(name)
        assert config["packages"]["power"] == "cyan_power.yaml"
        assert config["substitutions"]["sd_expected"] == "false"
        assert "GPIO_NUM_21" not in (root / name).read_text()
        assert "GPIO_NUM_22" not in (root / name).read_text()
    yellow = read("yellow_common.yaml")
    assert yellow["logger"]["hardware_uart"] == "USB_SERIAL_JTAG"
    assert yellow["light"][0]["num_leds"] == 4
    assert yellow["light"][0]["chipset"] == "SM16703"
    awake = yellow["esphome"]["on_boot"][0]
    assert awake["priority"] > 850
    assert "GPIO_NUM_9" in awake["then"][0]["lambda"]
    assert "10000" in awake["then"][0]["lambda"]
    purple = read("selftest-purple.yaml")
    assert read("ring-yellow-sd.yaml")["sd_logger"]["clock"] == "20MHz"
    # Raw SPI probe must run BEFORE SPI bus setup (1000), not just MCP setup (800).
    assert purple["esphome"]["on_boot"][0]["priority"] > 1000
    assert "light" not in read("purple_common.yaml")
    for name in ("selftest-yellow.yaml", "ring-yellow.yaml"):
        assert "allow_unverified_hal" not in read(name)["can_gateway"]


def test_verify_lifetime_scars_are_not_current_faults():
    log = (
        GOOD_LIN["mr-cyan"]
        + GOOD_RTT
        + "RING LIN echo 25\nRING lap 25 closed\nRING lap 100 closed\n"
    )
    assert verify.assess(
        "mr-cyan",
        log + "Port 0 stats: bus_err 5 tx_fail 3\nPort 0 stats: bus_err 5 tx_fail 3",
        75,
    )[0]
    assert not verify.assess(
        "mr-cyan", log + "Port 0 stats: tx_fail 3\nPort 0 stats: tx_fail 4", 75
    )[0]


@pytest.mark.parametrize(
    "vid,pid,serial_number,expected",
    [
        (0x10C4, 0xEA60, "0001", ["purple"]),
        (0x10C4, 0xEA60, "0002", [None]),
        (0x10C4, 0xEA61, "0001", [None]),
        (0x1234, 0xEA60, "0001", []),
    ],
)
def test_bridge_matching_requires_vid_pid_and_factory_serial(
    monkeypatch, vid, pid, serial_number, expected
):
    device = SimpleNamespace(
        device="fictional-bridge",
        vid=vid,
        pid=pid,
        serial_number=serial_number,
        location="5-1.2",
        product="test",
    )
    monkeypatch.setattr(ports.list_ports, "comports", lambda: [device])
    assert [item["name"] for item in ports.enumerate_boards()] == expected


def test_topology_parser_uses_new_names_and_latest_window():
    parsed = topology.parse(
        "purple",
        "[I][topo:20]: can0 <- yellow.bus1 (500 ms)\n"
        "[W][topo:20]: can0 <- nothing\n"
        "[I][topo:20]: mcp2515 <- cyan.bus1 (400 ms)\n",
    )
    assert parsed["can0"]["slot"] == "purple.bus0"
    assert not parsed["can0"]["heard"]
    assert parsed["mcp2515"]["heard"] == [{"slot": "cyan.bus1", "age_ms": 400}]
    gates, _topo, verdict = selftest.parse(
        [
            "[I][bench:10]: gate=xcvr.mcp2515 state=PASS detail=bounded_fault_confinement",
            "[I][bench:11]: verdict=PASS first_broken=none",
        ]
    )
    assert gates["xcvr.mcp2515"][0] == "PASS" and verdict == ("PASS", "none")


def test_p9_factory_upload_cannot_bypass_foreign_guard(monkeypatch, tmp_path):
    measure = __import__("p9_measure")
    image = tmp_path / "firmware.bin"
    image.write_bytes(b"fictional-firmware")
    entry = {
        "role": "retired",
        "board": "foreign-green",
        "image": str(image),
        "sha256": measure.sha256(image),
        "flash_image": str(image),
        "flash_sha256": measure.sha256(image),
        "flash_offset": "0x0",
    }
    monkeypatch.setattr(
        ports, "enumerate_boards", lambda: [board("foreign-green", "F0:F5:BD:0E:DD:50")]
    )
    upload = Mock()
    monkeypatch.setattr(measure.subprocess, "run", upload)
    # A non-rig board is a lock refusal (CLI exit 3), not a reach failure.
    with pytest.raises(measure.bench_lock.LockError, match="never flash or reset"):
        measure.flash_image(entry, tmp_path / "manifest.json")
    upload.assert_not_called()


def test_ring_uses_priority_on_every_transmitting_port():
    import yaml

    # BaseLoader leaves ESPHome-specific tagged YAML as plain data.
    root = Path(__file__).parent
    for board in ("cyan", "yellow", "purple"):
        config = yaml.load(
            (root / f"ring-{board}.yaml").read_text(), Loader=yaml.BaseLoader
        )
        ports = config["can_gateway"]["ports"]
        assert ports
        assert all(
            port.get("tx_order") == "priority"
            for port in ports
            if port.get("listen_only") != "true"
        )


RTT_LINE = (
    "[I][ring:120]: RING rtt n={n} p50=2840us p99=3960us min=2210us max=51230us"
    " mean=2950us lost=1 over=0\n"
)


def test_verify_rtt_summary_takes_last_cumulative_line():
    assert verify.rtt_summary("RING lap 25 closed\n") is None
    assert "no 'RING rtt' line" in verify.format_rtt(None)
    text = RTT_LINE.format(n=0) + RTT_LINE.format(n=90) + RTT_LINE.format(n=180)
    summary = verify.rtt_summary(text)
    assert summary == {
        "n": 180,
        "p50": 2840,
        "p99": 3960,
        "min": 2210,
        "max": 51230,
        "mean": 2950,
        "lost": 1,
        "over": 0,
    }
    assert "p50=2840us p99=3960us" in verify.format_rtt(summary)
    assert verify.format_rtt(verify.rtt_summary(RTT_LINE.format(n=0))) == (
        "rtt: no samples yet"
    )
    # A truncated last line is not a sample.
    assert verify.rtt_summary(text + RTT_LINE.format(n=270)[:40])["n"] == 180


@pytest.mark.parametrize(
    "rtt, expected, reasons",
    [
        (
            GOOD_RTT.replace("mean=2700", f"mean={verify.RTT_MAX_MEAN_US}")
            .replace("p99=5200", f"p99={verify.RTT_MAX_P99_US}")
            .replace("lost=0", f"lost={verify.RTT_MAX_LOST}"),
            True,
            (),
        ),
        (
            GOOD_RTT.replace("mean=2700", f"mean={verify.RTT_MAX_MEAN_US + 1}"),
            False,
            (f"<< mean {verify.RTT_MAX_MEAN_US + 1}us > {verify.RTT_MAX_MEAN_US}us",),
        ),
        (
            GOOD_RTT.replace("p99=5200", f"p99={verify.RTT_MAX_P99_US + 1}"),
            False,
            (f"<< p99 {verify.RTT_MAX_P99_US + 1}us > {verify.RTT_MAX_P99_US}us",),
        ),
        (
            GOOD_RTT.replace("lost=0", f"lost={verify.RTT_MAX_LOST + 1}"),
            False,
            (f"<< lost {verify.RTT_MAX_LOST + 1} > {verify.RTT_MAX_LOST}",),
        ),
        ("", False, ("no 'RING rtt' line",)),
        (RTT_LINE.format(n=0), False, ("no samples yet",)),
        (
            GOOD_RTT
            + GOOD_RTT.replace(
                "mean=2700", f"mean={verify.RTT_MAX_MEAN_US + 100}"
            ).replace("lost=0", f"lost={verify.RTT_MAX_LOST + 2}"),
            False,
            (
                f"<< mean {verify.RTT_MAX_MEAN_US + 100}us > {verify.RTT_MAX_MEAN_US}us",
                f"<< lost {verify.RTT_MAX_LOST + 2} > {verify.RTT_MAX_LOST}",
            ),
        ),
    ],
    ids=["at-limits", "mean", "p99", "lost", "missing", "empty", "latest-multiple"],
)
def test_verify_rtt_gates_cyan(rtt, expected, reasons):
    log = (
        GOOD_LIN["mr-cyan"]
        + "RING LIN echo 25\nRING lap 25 closed\nRING lap 100 closed\n"
        + rtt
    )
    assert verify.assess("mr-cyan", log, 75)[0] is expected
    ok, note = verify.rtt_gate(log)
    assert ok is expected
    assert all(reason in note for reason in reasons)


@pytest.mark.parametrize(
    "variant, status, prefix, suffix",
    [
        ("ring", 1, "FAIL", "<< lost 1 > 0"),
        ("ring-yellow-sd", 1, "FAIL", "<< lost 1 > 0"),
        ("ring-yellow-sd-wifi", 1, "FAIL", "<< lost 1 > 0"),
        ("ring-yellow-e2e", 1, "FAIL", "<< lost 1 > 0"),
        ("ring-perf", 0, "info", "(ring-perf: not gated, #282)"),
    ],
)
def test_verify_rtt_policy_uses_flashed_images(
    monkeypatch, capsys, variant, status, prefix, suffix
):
    names = [name.removeprefix("mr-") for name in verify.CRITERIA]
    yellow_only = variant.startswith("ring-yellow-")
    ring_prefix = "ring" if yellow_only else variant
    records = {
        verify.bench_lock.board_id(name): {
            "image": f"tests/hil/{variant}.yaml"
            if yellow_only and name == "yellow"
            else f"tests/hil/{ring_prefix}-{name}.yaml",
            "commit": "fictional",
            "sha256": "fictional",
        }
        for name in names
    }

    def capture(_port, _seconds, logs, name, _stamps, _reopens):
        logs[name] = "\n".join(verify.CRITERIA[name]["need"]) + "\n" + GOOD_LIN[name]
        if name == "mr-cyan":
            logs[name] += "RING lap 25 closed\nRING lap 100 closed\n"
            logs[name] += GOOD_RTT.replace("lost=0", "lost=1")

    monkeypatch.setattr(verify.bench_lock, "require_held", lambda *_: records)
    monkeypatch.setattr(verify, "enumerate_boards", lambda: [board(n) for n in names])
    monkeypatch.setattr(verify, "capture", capture)
    monkeypatch.setattr(sys, "argv", ["verify.py"])

    assert verify.main() == status
    output = capsys.readouterr().out
    rtt_line = next(line for line in output.splitlines() if f"{prefix} rtt:" in line)
    assert "n=90" in rtt_line and rtt_line.endswith(suffix)


@pytest.mark.parametrize("seconds", ["0", "-1", "nan", "inf"])
def test_verify_rejects_nonpositive_or_nonfinite_seconds(monkeypatch, capsys, seconds):
    monkeypatch.setattr(sys, "argv", ["verify.py", "--seconds", seconds])
    with pytest.raises(SystemExit) as exc:
        verify.main()
    assert exc.value.code == 2
    assert "argument --seconds: must be a finite number greater than zero" in (
        capsys.readouterr().err
    )


def test_verify_steady_lap_rate_spans_first_to_last_logged_lap():
    stamped = [
        (0.0, "[I][rail:1]: rail_ok"),
        (5.0, "RING lap 25 closed"),
        (7.0, "RING LIN echo 50"),
        (15.0, "RING lap 100 closed"),
        (25.0, "RING lap 200 closed"),
        (30.0, "RING rtt n=3"),
    ]
    assert verify.steady_lap_rate(stamped) == (175, 20.0)
    assert verify.steady_lap_rate(stamped[:2]) is None
    assert verify.steady_lap_rate([]) is None


def test_verify_line_stamper_keeps_receive_time_and_partial_lines():
    stamper = verify.LineStamper()
    stamper.feed(b"\x1b[0;32mRING lap 25 cl", 1.0)
    assert stamper.lines == []
    stamper.feed(b"osed\x1b[0m\r\nRING lap 50 closed\nRING", 2.5)
    assert stamper.lines == [
        (2.5, "RING lap 25 closed\r"),
        (2.5, "RING lap 50 closed"),
    ]
    assert verify.steady_lap_rate(stamper.lines) is None  # same receive time


def test_verify_capture_stamps_lines(monkeypatch):
    chunks = [b"RING lap 25 closed\n", b"", b"RING lap 50 closed\n"]

    class FakeSerial:
        in_waiting = 0

        def open(self):
            pass

        def close(self):
            pass

        def read(self, _size):
            return chunks.pop(0) if chunks else b""

    calls = []

    def clock():  # +0.5 s per call: deadline, then (loop check, stamp) per read
        calls.append(None)
        return 0.5 * (len(calls) - 1)

    monkeypatch.setattr(verify.bench_lock, "require_port", lambda port: None)
    monkeypatch.setattr(verify.serial, "Serial", FakeSerial)
    monkeypatch.setattr(verify.time, "time", clock)
    out, stamps = {}, {}
    verify.capture("fictional-port", 3, out, "mr-cyan", stamps)
    assert out["mr-cyan"] == "RING lap 25 closed\nRING lap 50 closed\n"
    assert stamps["mr-cyan"] == [
        (1.0, "RING lap 25 closed"),
        (3.0, "RING lap 50 closed"),
    ]


def _fake_serial_factory(script):
    """Each opened port pops one list of read results; an Exception is raised."""

    class FakeSerial:
        in_waiting = 0

        def __init__(self):
            self.reads = script.pop(0)

        def open(self):
            pass

        def close(self):
            pass

        def read(self, _size):
            if not self.reads:
                return b""
            item = self.reads.pop(0)
            if isinstance(item, Exception):
                raise item
            return item

    return FakeSerial


def _ticking_clock(step=0.5):
    calls = []

    def clock():
        calls.append(None)
        return step * (len(calls) - 1)

    return clock


def test_verify_capture_reopens_a_dropped_port_and_reports_it(monkeypatch):
    drop = verify.serial.SerialException("read failed: [Errno 6] Device not configured")
    script = [[drop], [b"RING lap 25 closed\n"]]
    monkeypatch.setattr(verify.bench_lock, "require_port", lambda port: None)
    monkeypatch.setattr(verify.serial, "Serial", _fake_serial_factory(script))
    monkeypatch.setattr(verify.time, "time", _ticking_clock())
    monkeypatch.setattr(verify.time, "sleep", lambda _s: None)
    out, reopens = {}, {}
    verify.capture("fictional-port", 5, out, "mr-cyan", None, reopens)
    assert out["mr-cyan"] == "RING lap 25 closed\n"
    assert reopens["mr-cyan"] == ["read failed: [Errno 6] Device not configured"]


def test_verify_capture_fails_a_port_that_keeps_dropping(monkeypatch):
    drop = verify.serial.SerialException("read failed: [Errno 6] Device not configured")
    script = [[drop] for _ in range(verify.REOPEN_LIMIT + 1)]
    monkeypatch.setattr(verify.bench_lock, "require_port", lambda port: None)
    monkeypatch.setattr(verify.serial, "Serial", _fake_serial_factory(script))
    monkeypatch.setattr(verify.time, "time", _ticking_clock())
    monkeypatch.setattr(verify.time, "sleep", lambda _s: None)
    out, reopens = {}, {}
    verify.capture("fictional-port", 30, out, "mr-cyan", None, reopens)
    assert out["mr-cyan"].startswith("__CAPTURE_ERROR__ read failed")
    assert len(reopens["mr-cyan"]) == verify.REOPEN_LIMIT

"""S2 acceptance criteria against the production schemas and declarations."""

from pathlib import Path
import re

import pytest

from esphome import automation
import esphome.config_validation as cv
from esphome.core import CORE

from .common import LIN0, instance, setup_esp32, validate

ROOT = Path(__file__).resolve().parents[2]


def test_only_two_wire_write_callers():
    """LIN-TX-1: pin all callers, including future setup/action paths."""
    calls = []
    driver_calls = []
    for path in sorted((ROOT / "components/linbus").glob("*")):
        if path.suffix not in (".cpp", ".h"):
            continue
        text = re.sub(r"/\*.*?\*/|//[^\n]*", "", path.read_text(), flags=re.DOTALL)
        function = None
        for line in text.splitlines():
            if match := re.match(r"\w+ (\w+::\w+)\([^;]*\)\s*\{", line):
                function = match[1]
            calls.extend(
                (function, call)
                for call in re.findall(r"(?:->|\.)(send_break|write_bytes)\s*\(", line)
            )
            driver_calls.extend(
                (path.name, function, call)
                for call in re.findall(
                    r"\b(uart_write_bytes|uart_tx_chars|uart_write_bytes_with_break)\s*\(",
                    line,
                )
            )
    assert sorted(calls) == sorted(
        [
            ("LinProtocolHandler::on_id", "write_bytes"),
            ("LinProtocolHandler::commander_send", "send_break"),
            ("LinProtocolHandler::commander_send", "write_bytes"),
            ("LinProtocolHandler::commander_send", "write_bytes"),
        ]
    )
    assert sorted(driver_calls) == sorted(
        [
            ("lin_serial.cpp", "LinSerial::write_bytes", "uart_write_bytes"),
            ("lin_serial.cpp", "LinSerial::send_break", "uart_write_bytes"),
        ]
    )


def test_rx_id_requires_information(set_core_config):
    setup_esp32(set_core_config)
    with pytest.raises(cv.Invalid, match="needs at least one of"):
        validate(instance(LIN0, rx_ids=[{"lin_id": 4}]))
    for hint in ({"length": 1}, {"checksum": "classic"}):
        assert validate(instance(LIN0, rx_ids=[{"lin_id": 4, **hint}]))


def entry(key, identifier=4):
    result = {"lin_id": identifier}
    if key == "schedule":
        result["interval"] = "1ms"
    elif key == "responses":
        result["data"] = [1]
    elif key == "on_frame":
        result["then"] = []
        result["length"] = 1
    else:
        result["length"] = 1
    return result


@pytest.mark.parametrize(
    "key,limit", [("schedule", 16), ("responses", 16), ("rx_ids", 32)]
)
def test_table_limits_duplicates_and_id_range(set_core_config, key, limit):
    setup_esp32(set_core_config)
    valid = [entry(key, i) for i in range(limit)]
    assert validate(instance(LIN0, **{key: valid}))
    with pytest.raises(cv.Invalid, match=f"at most {limit}"):
        validate(instance(LIN0, **{key: [*valid, entry(key, limit)]}))
    with pytest.raises(cv.Invalid, match=f"duplicate lin_id 4 in {key}"):
        validate(instance(LIN0, **{key: [entry(key), entry(key)]}))
    with pytest.raises(cv.Invalid, match="at most 63"):
        validate(instance(LIN0, **{key: [entry(key, 64)]}))


@pytest.mark.parametrize(
    "interval,reason",
    [("0ms", "at least 1ms"), ("500us", "Maximum precision is milliseconds")],
)
def test_schedule_interval_floor(set_core_config, interval, reason):
    setup_esp32(set_core_config)
    with pytest.raises(cv.Invalid, match=reason):
        validate(instance(LIN0, schedule=[{"lin_id": 4, "interval": interval}]))


@pytest.mark.parametrize(("interval", "milliseconds"), [("1ms", 1), ("1s", 1000)])
def test_schedule_interval_keeps_millisecond_type(
    set_core_config, interval, milliseconds
):
    from esphome.core import TimePeriodMilliseconds

    setup_esp32(set_core_config)
    config = validate(instance(LIN0, schedule=[{"lin_id": 4, "interval": interval}]))
    period = config["schedule"][0]["interval"]
    assert isinstance(period, TimePeriodMilliseconds)
    assert period.total_milliseconds == milliseconds


@pytest.mark.parametrize("key", ["schedule", "rx_ids", "on_frame"])
@pytest.mark.parametrize("length,reason", [(0, "at least 1"), (9, "at most 8")])
def test_length_bounds(set_core_config, key, length, reason):
    setup_esp32(set_core_config)
    with pytest.raises(cv.Invalid, match=reason):
        validate(instance(LIN0, **{key: [{**entry(key), "length": length}]}))


def test_response_data_bound(set_core_config):
    setup_esp32(set_core_config)
    for size in (0, 8):
        assert validate(instance(LIN0, responses=[{"lin_id": 4, "data": [1] * size}]))
    with pytest.raises(cv.Invalid, match="at most 8"):
        validate(instance(LIN0, responses=[{"lin_id": 4, "data": [1] * 9}]))


def test_baud_bounds_and_default(set_core_config):
    setup_esp32(set_core_config)
    assert validate(LIN0)["baud_rate"] == 19200
    for baud in (1000, 20000):
        assert validate(instance(LIN0, baud_rate=baud))["baud_rate"] == baud
    for baud, reason in ((999, "at least 1000"), (20001, "at most 20000")):
        with pytest.raises(cv.Invalid, match=reason):
            validate(instance(LIN0, baud_rate=baud))


@pytest.mark.parametrize(
    "key,unit,decimals",
    [
        ("commander_requests", "requests", 0),
        ("id_requests_answered", "requests", 0),
        ("data_bytes_received", "bytes", 0),
        ("frames_received", "frames", 0),
        ("uart_breaks", "breaks", 0),
        ("checksum_errors", "errors", 0),
        ("checksum_fallback", "frames", 0),
        ("pid_errors", "errors", 0),
        ("framing_errors", "errors", 0),
        ("collisions", "collisions", 0),
        ("no_responses", "frames", 0),
        ("frames_coalesced", "frames", 0),
        ("send_failures", "failures", 0),
        ("bus_load", "%", 1),
        ("error_rate", "%", 2),
    ],
)
def test_sensor_metadata(set_core_config, key, unit, decimals):
    from esphome.components.linbus.sensor import CONFIG_SCHEMA

    setup_esp32(set_core_config)
    result = CONFIG_SCHEMA({"linbus_id": "lin0", key: {"name": key}})[key]
    assert result["unit_of_measurement"] == unit
    assert result["accuracy_decimals"] == decimals
    assert result["state_class"] == (
        "measurement" if key in ("bus_load", "error_rate") else "total_increasing"
    )


def test_actions_accept_listener_and_enforce_bounds(set_core_config):
    # Schema level only: final validation rejects a run_self_test aimed at a
    # listener (LIN-V8, tests/linbus/test_modes.py).
    setup_esp32(set_core_config)
    assert validate(instance(LIN0, mode="listener"))
    update = automation.ACTION_REGISTRY["linbus.update_response"].schema
    run = automation.ACTION_REGISTRY["linbus.run_self_test"].schema
    for size in (0, 8):
        assert update({"id": "lin0", "lin_id": 63, "data": [1] * size})
    assert run({"id": "lin0"})["enable"] is True
    assert run({"id": "lin0", "enable": False})["enable"] is False
    with pytest.raises(cv.Invalid, match="at most 8"):
        update({"id": "lin0", "lin_id": 4, "data": [1] * 9})
    with pytest.raises(cv.Invalid, match="at most 63"):
        update({"id": "lin0", "lin_id": 64, "data": [1]})


@pytest.mark.parametrize("key", ["rx_ids", "on_frame"])
@pytest.mark.parametrize("checksum,mode", [(None, -1), ("classic", 0), ("enhanced", 1)])
def test_rx_hint_codegen_tristate(set_core_config, key, checksum, mode):
    from esphome.components.linbus import to_code

    setup_esp32(set_core_config)
    hint = {**entry(key, 16), "length": 2}
    if checksum is not None:
        hint["checksum"] = checksum
    config = validate(
        instance(
            LIN0, **{key: [hint]}, schedule=[{**entry("schedule", 17), "length": 3}]
        )
    )
    for pin in ("tx_pin", "rx_pin", "cs_pin"):
        config[pin]["id"].id = f"lin0_{pin}"
    for i, trigger in enumerate(config.get("on_frame", [])):
        trigger["trigger_id"].id = f"frame_{i}"
    CORE.component_ids.add("lin0")
    CORE.add_job(to_code, config)
    CORE.flush_tasks()
    generated = CORE.cpp_global_section + CORE.cpp_main_section
    assert f"lin0->add_rx_hint(16, 2, {mode});" in generated
    assert "lin0->add_rx_hint(17, 3, -1);" in generated


@pytest.mark.parametrize(
    "checksum,enhanced", [(None, "true"), ("classic", "false"), ("enhanced", "true")]
)
def test_response_checksum_codegen_defaults_to_enhanced(
    set_core_config, checksum, enhanced
):
    """The schema leaves an omitted response checksum out; codegen applies enhanced."""
    from esphome.components.linbus import to_code

    setup_esp32(set_core_config)
    response = {"lin_id": 16, "data": [1, 2]}
    if checksum is not None:
        response["checksum"] = checksum
    config = validate(instance(LIN0, responses=[response]))
    assert ("checksum" in config["responses"][0]) == (checksum is not None)
    for pin in ("tx_pin", "rx_pin", "cs_pin"):
        config[pin]["id"].id = f"lin0_{pin}"
    CORE.component_ids.add("lin0")
    CORE.add_job(to_code, config)
    CORE.flush_tasks()
    generated = CORE.cpp_global_section + CORE.cpp_main_section
    assert f"lin0->add_response(16, {{0x01, 0x02}}, {enhanced});" in generated


def test_rx_checksum_only_codegen(set_core_config):
    from esphome.components.linbus import to_code

    setup_esp32(set_core_config)
    config = validate(instance(LIN0, rx_ids=[{"lin_id": 16, "checksum": "classic"}]))
    for pin in ("tx_pin", "rx_pin", "cs_pin"):
        config[pin]["id"].id = f"lin0_{pin}"
    for i, trigger in enumerate(config.get("on_frame", [])):
        trigger["trigger_id"].id = f"frame_{i}"
    CORE.component_ids.add("lin0")
    CORE.add_job(to_code, config)
    CORE.flush_tasks()
    assert "lin0->add_rx_hint(16, 0, 0);" in CORE.cpp_main_section


def test_unbounded_wait_inventory():
    """LIN-RES-4 pins the table waits and the idle UART event wait."""
    comm = (ROOT / "components/linbus/lin_communication.cpp").read_text()
    protocol = (ROOT / "components/linbus/lin_protocol_handler.cpp").read_text()
    header = (ROOT / "components/linbus/lin_protocol_handler.h").read_text()
    assert "bool lock_data_(TickType_t timeout) const;" in header

    def callers(text, call):
        function = None
        found = []
        for line in text.splitlines():
            if match := re.match(r"[\w :&*]+?\w+::(\w+)\(", line):
                function = match[1]
            if (
                call in line
                and "unlock_data_" not in line
                and not line.lstrip().startswith("//")
            ):
                found.append(function)
        return found

    assert callers(comm, "portMAX_DELAY") == []
    assert callers(comm, "!this->lock_loop_data_()") == [
        "commander_add_id_schedule",
        "set_response_data",
        "get_response_4id",
        "self_test_restore_",
        "self_test_tick_",
        "self_test_init_if_needed_",
    ]
    assert callers(protocol, "lock_data_()") == []
    assert callers(protocol, "portMAX_DELAY") == [
        "event_wait_ticks",
        "reset_statistics_",
    ]
    assert callers(protocol, "!this->lock_data_(0)") == [
        "event_wait_ticks",
        "commander_send",
    ]


def test_production_statistics_log_matches_verify_parser(monkeypatch):
    """Use component output, with only the serial logger envelope supplied here."""
    import importlib.util
    import subprocess

    monkeypatch.syspath_prepend(str(ROOT / "script/hil"))
    spec = importlib.util.spec_from_file_location(
        "s2_verify", ROOT / "script/hil/verify.py"
    )
    verify = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(verify)
    subprocess.run(
        ["make", "-C", str(ROOT / "tests/host"), "build/glue_linbus_runtime"],
        check=True,
        capture_output=True,
        text=True,
    )
    output = subprocess.run(
        [
            str(ROOT / "tests/host/build/glue_linbus_runtime"),
            "linbus_statistics_publication_and_window_getters",
        ],
        check=True,
        capture_output=True,
        text=True,
    ).stdout
    lines = [
        "[I][linbus:000]: " + line.removeprefix("S2_LOG ")
        for line in output.splitlines()
        if line.startswith("S2_LOG ")
    ]
    text = "\n".join(lines)
    expected = {
        "req": 100,
        "ans": 101,
        "rx_bytes": 102,
        "frames": 103,
        "ids": 0,
        "csum": 105,
        "send_fail": 112,
        "no_resp": 110,
        "framing": 108,
        "pid": 107,
        "coll": 109,
    }
    matches = list(verify.LIN_STAT_RE.finditer(text))
    assert len(matches) == 2
    assert [text[match.end() :].splitlines()[0] for match in matches] == [
        " lock_timeouts 0|0 rx_overflow 2|17 truncated_slots 3|29",
        " lock_timeouts 0|0 rx_overflow 0|17 truncated_slots 0|29",
    ]
    for match in matches:
        assert {key: int(match[key]) for key in expected} == expected
    assert verify.lin_window(text) == dict.fromkeys(expected, 0)


@pytest.mark.parametrize("options", [{}, {"statistics": {}}])
def test_statistics_log_defaults_to_60s(set_core_config, options):
    setup_esp32(set_core_config)
    config = validate(instance(LIN0, mode="listener", **options))
    assert config["statistics"]["log_interval"].total_milliseconds == 60_000


@pytest.mark.parametrize("interval", [0, "0s", "0"])
def test_statistics_log_disabled_accepted(set_core_config, interval):
    setup_esp32(set_core_config)
    config = validate(
        instance(LIN0, mode="listener", statistics={"log_interval": interval})
    )
    assert config["statistics"]["log_interval"].total_milliseconds == 0


def test_statistics_log_rejects_negative_interval(set_core_config):
    setup_esp32(set_core_config)
    with pytest.raises(cv.Invalid):
        validate(instance(LIN0, mode="listener", statistics={"log_interval": "-1s"}))


@pytest.mark.parametrize("mode", ["commander", "responder"])
def test_active_config_positive_modes(set_core_config, mode):
    setup_esp32(set_core_config)
    config = instance(LIN0, mode=mode, responses=[{"lin_id": 4, "data": [1]}])
    if mode == "commander":
        config.update(schedule=[entry("schedule")], self_test=True)
    assert validate(config)


@pytest.mark.parametrize("index", [0, 1])
@pytest.mark.parametrize("left_role", ["tx_pin", "rx_pin", "cs_pin"])
@pytest.mark.parametrize("right_role", ["tx_pin", "rx_pin", "cs_pin"])
def test_all_pin_role_conflicts_name_owner_and_path(
    set_core_config, set_component_config, index, left_role, right_role
):
    from .common import LIN1, final_validate

    setup_esp32(set_core_config)
    left = instance(LIN0, tx_pin="GPIO17", cs_pin={"number": 27, "inverted": True})
    pin = left[left_role]
    if isinstance(pin, dict):
        pin = pin["number"]
    # Same pin identity, different drive options when the left role is cs_pin.
    right = instance(LIN1, **{right_role: {"number": pin}})
    with pytest.raises(cv.Invalid) as exc:
        final_validate([left, right], set_component_config, index=index)
    their_role = right_role if index == 0 else left_role
    owner = "lin1" if index == 0 else "lin0"
    my_key = left_role if index == 0 else right_role
    assert f"already used as {their_role} by linbus '{owner}'" in str(exc.value)
    assert exc.value.path == [my_key]


def _hint(key, checksum, identifier=16):
    result = {"lin_id": identifier, "checksum": checksum}
    if key == "on_frame":
        result["then"] = []
    return result


@pytest.mark.parametrize(
    "first,second",
    [("rx_ids", "on_frame"), ("on_frame", "on_frame")],
)
def test_conflicting_checksum_declarations_rejected(set_core_config, first, second):
    """One ID, two different checksum declarations: rejected, both named (#175 D10)."""
    setup_esp32(set_core_config)
    hints = {first: [_hint(first, "classic")]}
    hints.setdefault(second, []).append(_hint(second, "enhanced"))
    second_index = len(hints[second]) - 1
    with pytest.raises(cv.Invalid) as err:
        validate(instance(LIN0, **hints))
    message = str(err.value)
    assert "conflicting checksum declarations for LIN ID 16" in message
    assert f"{first}[0] declares classic" in message
    assert f"{second}[{second_index}] declares enhanced" in message


@pytest.mark.parametrize(
    "response,hint,statement",
    [
        # The pair this test once accepted: a response and a hint disagree.
        ({"checksum": "enhanced"}, "classic", "responses[0] declares enhanced,"),
        ({"checksum": "classic"}, "enhanced", "responses[0] declares classic,"),
        # No checksum on the response: it transmits the default enhanced.
        ({}, "classic", "responses[0] declares enhanced by default,"),
    ],
)
@pytest.mark.parametrize("key", ["rx_ids", "on_frame"])
def test_response_checksum_conflicting_with_a_hint_rejected(
    set_core_config, key, response, hint, statement
):
    """Setup applies the response's checksum as the RX mode, then the hint (#175 D10)."""
    setup_esp32(set_core_config)
    with pytest.raises(cv.Invalid) as err:
        validate(
            instance(
                LIN0,
                responses=[{"lin_id": 16, "data": [1, 2], **response}],
                **{key: [_hint(key, hint)]},
            )
        )
    message = str(err.value)
    assert "conflicting checksum declarations for LIN ID 16" in message
    assert statement in message
    assert f"{key}[0] declares {hint}" in message
    assert err.value.path == [key, 0, "checksum"]


def test_identical_checksum_declarations_and_other_ids_stay_valid(set_core_config):
    setup_esp32(set_core_config)
    assert validate(
        instance(
            LIN0,
            schedule=[{"lin_id": 16, "interval": "100ms", "length": 2}],
            rx_ids=[
                _hint("rx_ids", "classic"),
                _hint("rx_ids", "enhanced", 17),
                _hint("rx_ids", "classic", 0x3C),  # vs on_frame enhanced 0x3C below
            ],
            on_frame=[
                _hint("on_frame", "classic"),
                {"lin_id": 16, "then": []},
                _hint("on_frame", "classic"),
                _hint("on_frame", "classic", 17) | {"checksum": "enhanced"},
                _hint("on_frame", "enhanced", 18),
                _hint("on_frame", "classic", 0x3D),
                _hint("on_frame", "enhanced", 0x3C),
            ],
            # A response's checksum is a declaration too: explicit or default, it
            # must match the hints for its ID.
            responses=[
                {"lin_id": 16, "data": [1, 2], "checksum": "classic"},
                {"lin_id": 18, "data": [3]},
                {"lin_id": 19, "data": [4], "checksum": "classic"},
                # 0x3C/0x3D always go classic on the wire, so their declarations
                # cannot disagree in effect and are not compared.
                {"lin_id": 0x3D, "data": [5]},
            ],
        )
    )

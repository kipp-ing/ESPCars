"""isotp schema tests (V4, V6, V10, plus general schema and defaults).

V4   max_message_size in 8-4095.
V6   block_size at least 1.
V10  st_min accepts 0-127 ms or 100-900 us, and rejects the reserved encodings.

V5 (block_size against the port's observe_queue_depth) lives in
FINAL_VALIDATE_SCHEMA and needs a full-config fixture; it is covered elsewhere.
"""

from __future__ import annotations

from importlib import import_module

import pytest

from esphome import config_validation as cv
from esphome.core import Lambda

from .common import isotp, setup_c6, validate

# ------------------------------------------------------------------------- V4


@pytest.mark.parametrize("size", [8, 64, 256, 4095])
def test_v4_max_message_size_accepted(set_core_config, size: int) -> None:
    setup_c6(set_core_config)
    assert validate(isotp(max_message_size=size))["max_message_size"] == size


@pytest.mark.parametrize("size", [7, 4096])
def test_v4_max_message_size_rejected(set_core_config, size: int) -> None:
    """Below one CAN frame is meaningless; above 4095 needs the 2016 escape."""
    setup_c6(set_core_config)
    with pytest.raises(
        cv.Invalid, match=r"value must be at (?:least|most).*max_message_size"
    ):
        validate(isotp(max_message_size=size))


# ------------------------------------------------------------------------- V6


def test_v6_block_size_zero_rejected(set_core_config) -> None:
    """Granting 0 invites the peer to send every remaining frame back to back."""
    setup_c6(set_core_config)
    with pytest.raises(cv.Invalid, match=r"value must be at least 1.*block_size"):
        validate(isotp(block_size=0))


@pytest.mark.parametrize("size", [1, 8, 255])
def test_v6_block_size_accepted(set_core_config, size: int) -> None:
    setup_c6(set_core_config)
    assert validate(isotp(block_size=size))["block_size"] == size


def test_v6_block_size_above_255_rejected(set_core_config) -> None:
    """The STmin/BS fields are single bytes on the wire."""
    setup_c6(set_core_config)
    with pytest.raises(cv.Invalid, match=r"value must be at most 255.*block_size"):
        validate(isotp(block_size=256))


# ------------------------------------------------------------------ V10 st_min

# ISO 15765-2 STmin encoding: 0x00-0x7F is whole milliseconds, 0xF1-0xF9 is
# 100-900 microseconds. Everything else is reserved and must not be emitted.


@pytest.mark.parametrize(
    ("value", "raw"),
    [
        ("0ms", 0x00),
        ("1ms", 0x01),
        ("20ms", 0x14),
        ("127ms", 0x7F),
        ("100us", 0xF1),
        ("500us", 0xF5),
        ("900us", 0xF9),
    ],
)
def test_v10_st_min_encoding(set_core_config, value: str, raw: int) -> None:
    setup_c6(set_core_config)
    assert validate(isotp(st_min=value))["st_min"] == raw


@pytest.mark.parametrize(
    "value",
    [
        "128ms",  # past the 0x7F millisecond range
        "150us",  # not a whole 100us step
        "1500us",  # neither a whole millisecond nor inside 100-900us
    ],
)
def test_v10_st_min_rejected(set_core_config, value: str) -> None:
    setup_c6(set_core_config)
    with pytest.raises(cv.Invalid, match="st_min"):
        validate(isotp(st_min=value))


# -------------------------------------------------------------- general schema


def test_port_id_is_required(set_core_config) -> None:
    setup_c6(set_core_config)
    with pytest.raises(cv.Invalid, match="required key not provided"):
        validate(isotp(port_id=None))


def test_padding_is_optional(set_core_config) -> None:
    setup_c6(set_core_config)
    assert "padding" not in validate(isotp())


def test_padding_accepts_a_byte(set_core_config) -> None:
    setup_c6(set_core_config)
    assert validate(isotp(padding=0xCC))["padding"] == 0xCC


def test_padding_rejects_values_above_a_byte(set_core_config) -> None:
    setup_c6(set_core_config)
    with pytest.raises(cv.Invalid, match=r"value must be at most 255.*padding"):
        validate(isotp(padding=0x100))


def test_unknown_key_rejected(set_core_config) -> None:
    setup_c6(set_core_config)
    with pytest.raises(cv.Invalid, match=r"extra keys not allowed.*not_a_real_key"):
        validate(isotp(not_a_real_key=1))


@pytest.mark.parametrize("mode", ["normal", "extended"])
def test_addressing_mode_accepted(set_core_config, mode: str) -> None:
    setup_c6(set_core_config)
    extra = (
        {"target_address": 0x13, "source_address": 0xF1} if mode == "extended" else {}
    )
    assert validate(isotp(addressing=mode, **extra))["addressing"] == mode


def test_unknown_addressing_mode_rejected(set_core_config) -> None:
    setup_c6(set_core_config)
    with pytest.raises(cv.Invalid):
        validate(isotp(addressing="mixed"))


# -------------------------------------------------------------------- defaults


def test_defaults(set_core_config) -> None:
    setup_c6(set_core_config)
    validated = validate(isotp())
    assert validated["max_message_size"] == 256
    assert validated["block_size"] == 8
    assert validated["max_wait_frames"] == 3
    assert validated["st_min"] == 0
    assert validated["use_extended_id"] is False


@pytest.mark.parametrize("key", ["n_bs_timeout", "n_cr_timeout", "tx_stall_timeout"])
def test_timeout_defaults_are_1000ms(set_core_config, key: str) -> None:
    setup_c6(set_core_config)
    assert validate(isotp())[key].total_milliseconds == 1000


@pytest.mark.parametrize("key", ["n_bs_timeout", "n_cr_timeout", "tx_stall_timeout"])
def test_timeouts_overridable(set_core_config, key: str) -> None:
    setup_c6(set_core_config)
    assert validate(isotp(**{key: "2500ms"}))[key].total_milliseconds == 2500


@pytest.mark.parametrize(
    "data",
    [[1] * 65537, "x" * 65537, "é" * 2048, [], ""],
    ids=[
        "list-overflow",
        "string-overflow",
        "utf8-overflow",
        "empty-list",
        "empty-string",
    ],
)
def test_b2_send_static_payload_rejects_wire_limit(set_core_config, data) -> None:
    from esphome.components.isotp import SEND_ACTION_SCHEMA

    setup_c6(set_core_config)
    with pytest.raises(cv.Invalid, match="1.*4095"):
        SEND_ACTION_SCHEMA({"id": "transport", "data": data})


@pytest.mark.parametrize(
    "data",
    [[1], [1] * 4095, "x" * 4095, "é" * 2047],
    ids=["one", "list-max", "string-max", "utf8-max"],
)
def test_b2_send_static_payload_wire_boundaries(set_core_config, data) -> None:
    from esphome.components.isotp import SEND_ACTION_SCHEMA

    setup_c6(set_core_config)
    assert SEND_ACTION_SCHEMA({"id": "transport", "data": data})["data"] == data


@pytest.mark.parametrize("size", [9, 257])
@pytest.mark.parametrize("as_string", [False, True])
def test_b2_send_static_payload_rejects_configured_capacity(
    set_core_config, size, as_string
) -> None:
    from esphome.components.isotp import SEND_ACTION_SCHEMA, _final_validate
    import esphome.final_validate as fv

    setup_c6(set_core_config)
    protocol = validate(isotp(id="transport", max_message_size=8))
    data = "é" * size if as_string else [1] * size
    action = SEND_ACTION_SCHEMA({"id": "transport", "data": data})
    token = fv.full_config.set(
        {"isotp": [protocol], "script": [{"then": [{"isotp.send": action}]}]}
    )
    try:
        with pytest.raises(cv.Invalid, match="max_message_size.*8"):
            _final_validate(protocol)
    finally:
        fv.full_config.reset(token)


def test_b2_send_final_validate_accepts_capacity_lambda_and_other_instance(
    set_core_config,
) -> None:
    from esphome.components.isotp import SEND_ACTION_SCHEMA, _final_validate
    from esphome.core import Lambda
    import esphome.final_validate as fv

    setup_c6(set_core_config)
    protocol = validate(isotp(id="transport", max_message_size=8))
    actions = [
        {"isotp.send": SEND_ACTION_SCHEMA({"id": hub_id, "data": data})}
        for hub_id, data in (
            ("transport", [1] * 8),
            ("transport", "é" * 4),
            ("transport", Lambda("return {1};")),
            ("other", [1] * 9),
        )
    ]
    token = fv.full_config.set({"script": [{"then": actions}]})
    try:
        assert _final_validate(protocol) is protocol
    finally:
        fv.full_config.reset(token)


def _run_listen_only_final(config, actions=(), *, listen_only=True):
    from esphome.components.isotp import _final_validate
    from esphome.core import ID
    import esphome.final_validate as fv

    token = fv.full_config.set(
        {
            "can_gateway": {
                "ports": [
                    {
                        "id": ID("diag_bus"),
                        "listen_only": listen_only,
                        "observe_queue_depth": 64,
                    }
                ]
            },
            "script": [{"then": list(actions)}],
        }
    )
    try:
        return _final_validate(config)
    finally:
        fv.full_config.reset(token)


@pytest.mark.parametrize("templated", [False, True], ids=["static", "lambda"])
def test_send_on_listen_only_port_rejected(set_core_config, templated):
    from esphome.components.isotp import SEND_ACTION_SCHEMA
    from esphome.core import Lambda

    setup_c6(set_core_config)
    config = validate(isotp(id="transport"))
    action = SEND_ACTION_SCHEMA(
        {"id": "transport", "data": Lambda("return {1};") if templated else [1]}
    )
    with pytest.raises(
        cv.Invalid, match="transport.*diag_bus.*transmits.*could never send"
    ) as err:
        _run_listen_only_final(config, [{"if": {"then": [{"isotp.send": action}]}}])
    assert "listen_only: false" not in str(err.value)
    assert "remov" in str(err.value).lower()
    assert "meant to transmit" in str(err.value)


def test_passive_instance_on_listen_only_port_accepted(set_core_config):
    setup_c6(set_core_config)
    config = validate(isotp(id="transport", tx_id=0x600, rx_id=0x601))
    assert _run_listen_only_final(config) is config


def test_send_on_transmitting_port_accepted(set_core_config):
    from esphome.components.isotp import SEND_ACTION_SCHEMA

    setup_c6(set_core_config)
    config = validate(isotp(id="transport"))
    action = SEND_ACTION_SCHEMA({"id": "transport", "data": [1]})
    assert (
        _run_listen_only_final(config, [{"isotp.send": action}], listen_only=False)
        is config
    )


def test_send_for_other_instance_on_listen_only_port_accepted(set_core_config):
    from esphome.components.isotp import SEND_ACTION_SCHEMA

    setup_c6(set_core_config)
    config = validate(isotp(id="transport"))
    action = SEND_ACTION_SCHEMA({"id": "other", "data": [1]})
    assert _run_listen_only_final(config, [{"isotp.send": action}]) is config


@pytest.mark.parametrize("key", ["n_bs_timeout", "n_cr_timeout", "tx_stall_timeout"])
def test_v14_zero_timeouts_rejected(set_core_config, key):
    # #183 D8: 0 ms expires in the pass that arms the timer, so V14 requires at least 1 ms.
    setup_c6(set_core_config)
    with pytest.raises(cv.Invalid, match=f"'{key}' must be at least 1ms") as err:
        validate(isotp(**{key: "0ms"}))
    assert err.value.path == [key]


@pytest.mark.parametrize("key", ["n_bs_timeout", "n_cr_timeout", "tx_stall_timeout"])
def test_v14_one_ms_timeouts_accepted(set_core_config, key):
    setup_c6(set_core_config)
    assert validate(isotp(**{key: "1ms"}))[key].total_milliseconds == 1


@pytest.mark.parametrize("key", ["n_bs_timeout", "n_cr_timeout", "tx_stall_timeout"])
def test_v14_timeout_keeps_its_type_for_the_language_schema(key):
    # The upstream dumper sees through cv.All, not through a closure: without the base validator in
    # front, the key dumps with no type (no 'extends: core.positive_time_period_milliseconds').
    from esphome.components.isotp import CONFIG_SCHEMA

    schema = next(v for v in CONFIG_SCHEMA.validators if isinstance(v, cv.Schema))
    validator = next(v for k, v in schema.schema.items() if str(k) == key)
    assert validator.validators[0] is cv.positive_time_period_milliseconds


@pytest.mark.parametrize("key", ["n_bs_timeout", "n_cr_timeout", "tx_stall_timeout"])
def test_v14_timeout_uint32_millisecond_boundary(set_core_config, key):
    setup_c6(set_core_config)
    maximum = 2**32 - 1
    assert validate(isotp(**{key: f"{maximum}ms"}))[key].total_milliseconds == maximum
    with pytest.raises(cv.Invalid, match=f"'{key}' must be at most {maximum}ms"):
        validate(isotp(**{key: f"{maximum + 1}ms"}))


@pytest.mark.parametrize("esp_timing_present", [True, False])
@pytest.mark.parametrize(
    ("esphome_config", "linbus_present", "conflict"),
    [
        ({"build_flags": ["-DESPCARS_ISOTP_LATENCY_RX"]}, True, True),
        ({"build_flags": ["-D", "ESPCARS_ISOTP_LATENCY_TX=1"]}, True, True),
        (
            {"platformio_options": {"build_flags": "-Os -DESPCARS_ISOTP_LATENCY_TX=1"}},
            True,
            True,
        ),
        (
            {"platformio_options": {"build_flags": ["-DESPCARS_ISOTP_LATENCY_RX"]}},
            True,
            True,
        ),
        ({"build_flags": ["-DESPCARS_ISOTP_LATENCY_RX"]}, False, False),
        ({"build_flags": ["-DESPCARS_ISOTP_LATENCY_RX_EXTRA"]}, True, False),
        ({}, True, False),
    ],
)
def test_latency_flags_conflict_with_linbus(
    set_core_config, esphome_config, linbus_present, conflict, esp_timing_present
):
    from esphome.components.isotp import _final_validate
    import esphome.final_validate as fv

    setup_c6(set_core_config)
    config = validate(isotp())
    full_config = {"esphome": esphome_config}
    if linbus_present:
        full_config["linbus"] = {}
    if esp_timing_present:
        full_config["esp_timing"] = {}
    token = fv.full_config.set(full_config)
    try:
        if conflict and esp_timing_present:
            with pytest.raises(cv.Invalid, match="linbus.*endpoints 2 and 3"):
                _final_validate(config)
        else:
            assert _final_validate(config) is config
    finally:
        fv.full_config.reset(token)


def test_v10_st_min_keeps_its_type_for_the_language_schema():
    from esphome.components.isotp import CONFIG_SCHEMA

    schema = next(v for v in CONFIG_SCHEMA.validators if isinstance(v, cv.Schema))
    validator = next(v for k, v in schema.schema.items() if str(k) == "st_min")
    assert validator.validators[0] is cv.positive_time_period_microseconds


@pytest.mark.parametrize("value", ["-1us", "invalid"])
def test_v10_st_min_preserves_base_validator_errors(set_core_config, value):
    setup_c6(set_core_config)
    with pytest.raises(cv.Invalid) as base_error:
        cv.positive_time_period_microseconds(value)
    with pytest.raises(cv.Invalid) as schema_error:
        validate(isotp(st_min=value))
    assert schema_error.value.msg == base_error.value.msg
    assert schema_error.value.path == ["st_min"]


@pytest.mark.parametrize(
    "action",
    [
        {"delay": "1ms"},
        {"wait_until": {"condition": {"lambda": Lambda("return true;")}}},
    ],
)
def test_on_message_warns_for_nested_deferred_actions(set_core_config, caplog, action):
    setup_c6(set_core_config)
    trigger = {
        "then": [
            {
                "if": {
                    "condition": {"lambda": Lambda("return true;")},
                    "else": [{"repeat": {"count": 2, "then": [action]}}],
                }
            }
        ]
    }
    validated = validate(isotp(id="transport", on_message=trigger))
    assert "on_message" in validated
    warnings = [
        record.message
        for record in caplog.records
        if record.name == "esphome.components.isotp" and record.levelname == "WARNING"
    ]
    assert len(warnings) == 1
    assert "isotp transport: on_message" in warnings[0]
    assert "script parameter or global" in warnings[0]


def test_sync_on_message_and_unrelated_delay_do_not_warn(set_core_config, caplog):
    setup_c6(set_core_config)
    validate(
        isotp(
            on_message={"then": [{"lambda": Lambda("(void) x.size;")}]},
            on_error={"then": [{"delay": "1ms"}]},
        )
    )
    assert "x.data" not in caplog.text


def test_on_message_can_copy_values_into_script_parameters_without_warning(
    set_core_config, caplog
):
    import_module("esphome.components.script")  # Registers script.execute.

    setup_c6(set_core_config)
    validate(
        isotp(
            on_message={
                "then": [
                    {
                        "script.execute": {
                            "id": "synthetic_script",
                            "message_size": Lambda("return x.size;"),
                        }
                    }
                ]
            }
        )
    )
    assert "x.data" not in caplog.text


def test_final_validate_requires_instance_id(set_core_config):
    setup_c6(set_core_config)
    config = validate(isotp(id="transport"))
    del config["id"]
    with pytest.raises(KeyError, match="id"):
        _run_listen_only_final(config)


def test_nested_oversized_send_keeps_path_and_precedes_listen_only_error(
    set_core_config,
):
    from esphome.components.isotp import SEND_ACTION_SCHEMA

    setup_c6(set_core_config)
    config = validate(isotp(id="transport", max_message_size=8))
    actions = [
        {"isotp.send": SEND_ACTION_SCHEMA({"id": "transport", "data": [1]})},
        {
            "if": {
                "else": [
                    {
                        "isotp.send": SEND_ACTION_SCHEMA(
                            {"id": "transport", "data": [1] * 9}
                        )
                    }
                ]
            }
        },
    ]
    with pytest.raises(cv.Invalid, match="max_message_size.*8") as err:
        _run_listen_only_final(config, actions)
    assert err.value.path == [
        "script",
        0,
        "then",
        1,
        "if",
        "else",
        0,
        "isotp.send",
        "data",
    ]


@pytest.mark.parametrize("count", [0, 1, 255])
def test_max_wait_frames_accepts_configured_limit(set_core_config, count: int) -> None:
    setup_c6(set_core_config)
    assert validate(isotp(max_wait_frames=count))["max_wait_frames"] == count


@pytest.mark.parametrize("count", [-1, 256, 1.5])
def test_max_wait_frames_rejects_invalid_limit(set_core_config, count: float) -> None:
    setup_c6(set_core_config)
    with pytest.raises(cv.Invalid, match="max_wait_frames"):
        validate(isotp(max_wait_frames=count))


@pytest.mark.parametrize("text", ["0x22", "22", "0b1", "0", "255"])
def test_v12_quoted_numeric_string_is_utf8_text_not_one_byte(
    set_core_config, text
) -> None:
    from esphome.components.isotp import SEND_ACTION_SCHEMA

    setup_c6(set_core_config)
    assert SEND_ACTION_SCHEMA({"id": "transport", "data": text})["data"] == text


@pytest.mark.parametrize(("data", "expected"), [(0x22, [0x22]), (["0x22"], [0x22])])
def test_v12_unquoted_number_and_list_elements_stay_bytes(
    set_core_config, data, expected
) -> None:
    from esphome.components.isotp import SEND_ACTION_SCHEMA

    setup_c6(set_core_config)
    assert SEND_ACTION_SCHEMA({"id": "transport", "data": data})["data"] == expected

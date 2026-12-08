"""Signal-decode schema tests (cfg-decode, cfg-v19/v20/v25/v29/v48).

Decode entries live on the sensor / binary_sensor / text_sensor platforms and
are told apart from the diagnostic entries by carrying a `can_id`.
"""

from __future__ import annotations

import pytest

from esphome import config_validation as cv

from .common import PORT_A, PORT_B, gateway, setup_c6


def _decode_gateway(set_core_config):
    """A validated single-port gateway registering port 'port_a'."""
    from esphome.components.can_gateway import CONFIG_SCHEMA

    setup_c6(set_core_config)
    CONFIG_SCHEMA(gateway(ports=[dict(PORT_A)], routes=[]))


def _sensor(config):
    from esphome.components.can_gateway.sensor import CONFIG_SCHEMA

    return CONFIG_SCHEMA(config)


def _binary_sensor(config):
    from esphome.components.can_gateway.binary_sensor import CONFIG_SCHEMA

    return CONFIG_SCHEMA(config)


def _text_sensor(config):
    from esphome.components.can_gateway.text_sensor import CONFIG_SCHEMA

    return CONFIG_SCHEMA(config)


_NAME_COUNTER = [0]


def _decode(**extra):
    # Unique name per call: ESPHome rejects duplicate entity names within a run.
    _NAME_COUNTER[0] += 1
    base = {"port_id": "port_a", "can_id": 0x2A0, "name": f"Signal {_NAME_COUNTER[0]}"}
    base.update(extra)
    return base


# ---------------------------------------------------------------- cfg-decode


def test_byte_aligned_accepted(set_core_config) -> None:
    _decode_gateway(set_core_config)
    validated = _sensor(_decode(offset=2, length=2, byte_order="big"))
    assert validated["offset"] == 2
    assert validated["length"] == 2
    assert validated["byte_order"] == "big"
    assert validated["signed"] is False


def test_bit_level_accepted(set_core_config) -> None:
    _decode_gateway(set_core_config)
    validated = _sensor(_decode(bit_offset=24, bit_length=4))
    assert validated["bit_offset"] == 24
    assert validated["bit_length"] == 4


def test_signed_accepted(set_core_config) -> None:
    _decode_gateway(set_core_config)
    validated = _sensor(_decode(offset=0, length=1, signed=True))
    assert validated["signed"] is True


def test_sna_absent_by_default(set_core_config) -> None:
    # No `sna:` key means no SNA value exists for the signal — the pre-SNA
    # behavior, where every raw value is a reading.
    _decode_gateway(set_core_config)
    validated = _sensor(_decode(offset=0, length=1))
    assert "sna" not in validated


def test_sna_all_ones_accepted(set_core_config) -> None:
    _decode_gateway(set_core_config)
    validated = _sensor(_decode(bit_offset=0, bit_length=10, sna="all_ones"))
    assert validated["sna"] == "all_ones"
    # Case-insensitive, like the other literal-valued decode keys (byte_order).
    assert _sensor(_decode(offset=0, length=1, sna="ALL_ONES"))["sna"] == "all_ones"


def test_sna_explicit_value_accepted(set_core_config) -> None:
    _decode_gateway(set_core_config)
    # The escape hatch: a DBC reserving something other than all-ones. 0x80 in
    # a signed byte is the raw pattern, not the -128 it sign-extends to.
    validated = _sensor(_decode(offset=0, length=1, signed=True, sna=0x80))
    assert validated["sna"] == 0x80
    # 0 is a legal marker and must not read as "no sna configured".
    assert _sensor(_decode(offset=0, length=1, sna=0))["sna"] == 0


def test_binary_sensor_bit_accepted(set_core_config) -> None:
    _decode_gateway(set_core_config)
    validated = _binary_sensor(
        {"port_id": "port_a", "can_id": 0x3C0, "bit": 5, "name": "Brake"}
    )
    assert validated["bit"] == 5


def test_text_sensor_map_accepted(set_core_config) -> None:
    _decode_gateway(set_core_config)
    validated = _text_sensor(
        {
            "port_id": "port_a",
            "can_id": 0x1A0,
            "offset": 0,
            "length": 1,
            "map": {0: "Park", 1: "Reverse"},
            "name": "Gear",
        }
    )
    assert validated["map"] == {0: "Park", 1: "Reverse"}


# ---------------------------------------------------------------- cfg-v19


def test_v19_can_id_fits_frame_type(set_core_config) -> None:
    _decode_gateway(set_core_config)
    with pytest.raises(cv.Invalid, match="0x7FF"):
        _sensor(_decode(can_id=0x800, offset=0, length=1))
    # Extended is fine when use_extended_id is set.
    _sensor(_decode(can_id=0x18DAF110, use_extended_id=True, offset=0, length=1))


# ---------------------------------------------------------------- cfg-v20


def test_v20_byte_signal_past_frame_rejected(set_core_config) -> None:
    _decode_gateway(set_core_config)
    with pytest.raises(cv.Invalid, match="past the 8-byte frame"):
        _sensor(_decode(offset=6, length=4))


def test_v20_byte_signal_over_32_bits_rejected(set_core_config) -> None:
    _decode_gateway(set_core_config)
    with pytest.raises(cv.Invalid, match="32 bits"):
        _sensor(_decode(offset=0, length=5))


def test_v20_bit_signal_past_frame_rejected(set_core_config) -> None:
    _decode_gateway(set_core_config)
    with pytest.raises(cv.Invalid, match="past the 64-bit frame"):
        _sensor(_decode(bit_offset=40, bit_length=32))


def test_v20_both_forms_rejected(set_core_config) -> None:
    _decode_gateway(set_core_config)
    with pytest.raises(cv.Invalid, match="not both"):
        _sensor(_decode(offset=0, length=2, bit_offset=0, bit_length=4))


def test_v20_no_position_rejected(set_core_config) -> None:
    _decode_gateway(set_core_config)
    with pytest.raises(cv.Invalid, match="needs a position"):
        _sensor(_decode())


def test_v20_partial_byte_form_rejected(set_core_config) -> None:
    _decode_gateway(set_core_config)
    with pytest.raises(cv.Invalid, match="both offset and length"):
        _sensor(_decode(offset=2))


def test_v20_motorola_bit_level_accepted(set_core_config) -> None:
    """A DBC Motorola signal as written: start bit = MSB (sawtooth numbering).
    13 bits from start bit 4 cover byte 0 bits 4..0 and all of byte 1."""
    _decode_gateway(set_core_config)
    validated = _sensor(_decode(bit_offset=4, bit_length=13, byte_order="big"))
    assert validated["byte_order"] == "big"
    assert validated["bit_offset"] == 4


def test_v20_motorola_in_last_byte_accepted(set_core_config) -> None:
    _decode_gateway(set_core_config)
    _sensor(_decode(bit_offset=63, bit_length=8, byte_order="big"))


@pytest.mark.parametrize(
    "start,length",
    [
        (60, 6),  # MSB at byte 7 bit 4: 5 bits in byte 7, the 6th would be in byte 8
        (56, 2),  # byte 7 bit 0, then byte 8
        (63, 9),  # all of byte 7, then byte 8
    ],
)
def test_v20_motorola_past_byte_7_rejected(set_core_config, start, length) -> None:
    _decode_gateway(set_core_config)
    with pytest.raises(cv.Invalid, match="past byte 7"):
        _sensor(_decode(bit_offset=start, bit_length=length, byte_order="big"))


def test_v20_motorola_32_bits_accepted(set_core_config) -> None:
    _decode_gateway(set_core_config)
    _sensor(_decode(bit_offset=7, bit_length=32, byte_order="big"))


# ---------------------------------------------------------------- cfg-v25


def test_v25_throttle_accepted(set_core_config) -> None:
    _decode_gateway(set_core_config)
    validated = _sensor(_decode(offset=0, length=2, throttle="500ms"))
    assert validated["throttle"].total_milliseconds == 500
    # A non-time value is rejected.
    with pytest.raises(cv.Invalid):
        _sensor(_decode(offset=0, length=2, throttle="soon"))


def test_v25_text_map_duplicate_keys_rejected(set_core_config) -> None:
    _decode_gateway(set_core_config)
    # Preserve the existing empty-map rejection; normalized duplicates are
    # exercised separately below with distinct integer and string dict keys.
    with pytest.raises(cv.Invalid):
        _text_sensor(
            {
                "port_id": "port_a",
                "can_id": 0x1A0,
                "offset": 0,
                "length": 1,
                "map": {},
                "name": "Gear",
            }
        )


@pytest.mark.parametrize("alias", ["1", "0x1"])
def test_v25_text_map_normalized_duplicate_keys_rejected(
    set_core_config, alias
) -> None:
    _decode_gateway(set_core_config)
    # Distinct dict keys become the same integer after schema normalization.
    with pytest.raises(cv.Invalid, match="duplicate map key"):
        _text_sensor(
            {
                "port_id": "port_a",
                "can_id": 0x1A0,
                "offset": 0,
                "length": 1,
                "map": {1: "First", alias: "Alias"},
                "name": "Gear",
            }
        )


# ---------------------------------------------------------------- cfg-v29


def test_v29_sna_wider_than_a_bit_signal_rejected(set_core_config) -> None:
    _decode_gateway(set_core_config)
    # 1023 is the widest raw value a 10-bit field can carry; 1024 never can, so
    # the marker would silently never match.
    with pytest.raises(cv.Invalid, match="does not fit this 10-bit signal"):
        _sensor(_decode(bit_offset=0, bit_length=10, sna=1024))
    _sensor(_decode(bit_offset=0, bit_length=10, sna=1023))


def test_v29_sna_wider_than_a_byte_signal_rejected(set_core_config) -> None:
    _decode_gateway(set_core_config)
    # Byte form: the width is 8 bits per byte of `length`.
    with pytest.raises(cv.Invalid, match="does not fit this 8-bit signal"):
        _sensor(_decode(offset=0, length=1, sna=0x100))
    with pytest.raises(cv.Invalid, match="does not fit this 16-bit signal"):
        _sensor(_decode(offset=0, length=2, sna=0x10000))
    _sensor(_decode(offset=0, length=2, sna=0xFFFF))


def test_v29_sna_all_ones_never_needs_a_width_check(set_core_config) -> None:
    # The literal is resolved at runtime from the signal's own width, so it is
    # valid on every width including the 32-bit edge.
    _decode_gateway(set_core_config)
    assert _sensor(_decode(offset=0, length=4, sna="all_ones"))["sna"] == "all_ones"
    assert _sensor(_decode(bit_offset=0, bit_length=1, sna="all_ones"))["sna"] == (
        "all_ones"
    )


def test_v29_sna_bad_literal_rejected(set_core_config) -> None:
    _decode_gateway(set_core_config)
    with pytest.raises(cv.Invalid, match="all_ones"):
        _sensor(_decode(offset=0, length=1, sna="all_one"))


def test_v29_sna_negative_rejected(set_core_config) -> None:
    _decode_gateway(set_core_config)
    with pytest.raises(cv.Invalid):
        _sensor(_decode(offset=0, length=1, sna=-1))


def test_v29_sna_boolean_rejected(set_core_config) -> None:
    # `sna: true` reads like a flag but a bool is an int in Python, so without
    # the guard it would configure the raw value 1.
    _decode_gateway(set_core_config)
    with pytest.raises(cv.Invalid, match="not a flag"):
        _sensor(_decode(offset=0, length=1, sna=True))


# ---------------------------------------------------------------- cfg-v48


def _two_port_gateway(set_core_config):
    """A validated route-less two-port gateway (port_a, port_b)."""
    from esphome.components.can_gateway import CONFIG_SCHEMA

    setup_c6(set_core_config)
    return CONFIG_SCHEMA(gateway(ports=[dict(PORT_A), dict(PORT_B)], routes=[]))


def _final_validate_decode(gateway_config, set_component_config, **platforms):
    """Plant the gateway and the decode platforms, then run final validation."""
    from esphome.components.can_gateway import FINAL_VALIDATE_SCHEMA

    set_component_config("can_gateway", gateway_config)
    for name, entries in platforms.items():
        set_component_config(name, entries)
    return FINAL_VALIDATE_SCHEMA(gateway_config)


def _numeric(can_id, **extra):
    return {
        "platform": "can_gateway",
        **_sensor(_decode(can_id=can_id, offset=0, length=1, **extra)),
    }


def _bit(can_id, **extra):
    return {
        "platform": "can_gateway",
        **_binary_sensor(_decode(can_id=can_id, bit=0, **extra)),
    }


def _enum(can_id, **extra):
    entry = _decode(can_id=can_id, offset=0, length=1, map={1: "on"}, **extra)
    return {"platform": "can_gateway", **_text_sensor(entry)}


def test_v48_128_distinct_ids_across_platforms_accepted(
    set_core_config, set_component_config
) -> None:
    # 126 + 1 + 1 = 128 distinct keys on one port: exactly the cap.
    config = _two_port_gateway(set_core_config)
    _final_validate_decode(
        config,
        set_component_config,
        sensor=[_numeric(0x100 + i) for i in range(126)],
        binary_sensor=[_bit(0x300)],
        text_sensor=[_enum(0x301)],
    )


def test_v48_129th_distinct_id_rejected_naming_port_and_entity(
    set_core_config, set_component_config
) -> None:
    # Before V48 this validated, warned once at boot and the 129th entity
    # never published (#171, D18).
    config = _two_port_gateway(set_core_config)
    with pytest.raises(cv.Invalid) as err:
        _final_validate_decode(
            config,
            set_component_config,
            sensor=[_numeric(0x100 + i) for i in range(128)],
            text_sensor=[_enum(0x18DAF110, use_extended_id=True, name="Late enum")],
        )
    message = err.value.msg
    assert "port 'port_a'" in message
    assert "129 distinct CAN IDs" in message
    assert "at most 128" in message
    assert "0x18DAF110 (extended): text_sensor 'Late enum'" in message
    assert list(err.value.path) == ["ports", 0]


def test_v48_shared_ids_do_not_consume_capacity(
    set_core_config, set_component_config
) -> None:
    # 200 entities on 128 IDs: two signals of one frame share its slot, and
    # standard 0x100 and extended 0x100 are two keys.
    config = _two_port_gateway(set_core_config)
    sensors = [_numeric(0x100 + i) for i in range(127)]
    sensors += [_numeric(0x100 + i) for i in range(72)]
    _final_validate_decode(
        config,
        set_component_config,
        sensor=sensors,
        binary_sensor=[_bit(0x100, use_extended_id=True)],
    )
    with pytest.raises(cv.Invalid, match="129 distinct CAN IDs"):
        _final_validate_decode(
            config,
            set_component_config,
            sensor=sensors,
            binary_sensor=[_bit(0x100, use_extended_id=True), _bit(0x7FF)],
        )


def test_v48_cap_is_per_port(set_core_config, set_component_config) -> None:
    config = _two_port_gateway(set_core_config)
    port_a = [_numeric(0x100 + i) for i in range(128)]
    port_b = [_numeric(0x100 + i, port_id="port_b") for i in range(128)]
    _final_validate_decode(config, set_component_config, sensor=port_a + port_b)
    with pytest.raises(cv.Invalid) as err:
        _final_validate_decode(
            config,
            set_component_config,
            sensor=port_a + port_b + [_numeric(0x7FF, port_id="port_b")],
        )
    assert "port 'port_b'" in str(err.value)
    assert list(err.value.path) == ["ports", 1]


def test_v48_long_surplus_list_is_truncated(
    set_core_config, set_component_config
) -> None:
    config = _two_port_gateway(set_core_config)
    with pytest.raises(cv.Invalid) as err:
        _final_validate_decode(
            config,
            set_component_config,
            sensor=[_numeric(0x100 + i) for i in range(138)],
        )
    # Ten over the cap: the first eight are named, the rest counted.
    assert "0x187: sensor" in err.value.msg
    assert "0x188" not in err.value.msg
    assert err.value.msg.endswith("; and 2 more")


def _isotp(rx_id, *, instance_id="tp", port_id="port_a", **extra):
    from esphome.components.isotp import CONFIG_SCHEMA

    return CONFIG_SCHEMA(
        {"id": instance_id, "port_id": port_id, "tx_id": 0x7E0, "rx_id": rx_id, **extra}
    )


def _ccp_hub(*, port_id="port_a", **extra):
    from esphome.components.ccp import CONFIG_SCHEMA

    return CONFIG_SCHEMA({"id": "ecu_ccp", "can_gateway_id": port_id, **extra})


def test_v48_decode_isotp_and_ccp_keys_share_the_cap(
    set_core_config, set_component_config
) -> None:
    # Every subscribe_consumer() on the port fills one set: 125 decode keys,
    # an isotp rx_id and the ccp hub's response_id plus one daq_id make 128.
    config = _two_port_gateway(set_core_config)
    common = {
        "sensor": [_numeric(0x100 + i) for i in range(125)],
        "isotp": [_isotp(0x7E8)],
    }
    _final_validate_decode(
        config, set_component_config, **common, ccp=[_ccp_hub(daq_ids=[0x710])]
    )
    # A second daq_id is the 129th key. Before #223 r1 V48 counted only the 125
    # decode keys, validated, and setup() dropped a key with one boot WARN.
    with pytest.raises(cv.Invalid) as err:
        _final_validate_decode(
            config,
            set_component_config,
            **common,
            ccp=[_ccp_hub(daq_ids=[0x710, 0x711])],
        )
    message = err.value.msg
    assert "port 'port_a' subscribes 129 distinct CAN IDs" in message
    assert "A surplus over the cap: 0x711: ccp hub 'ecu_ccp'" in message
    assert list(err.value.path) == ["ports", 0]


def test_v48_counts_a_literal_ccp_daq_read_dto_id_not_a_template(
    set_core_config, set_component_config
) -> None:
    # ccp.daq_read registers a literal dto_id on its hub at codegen; a templated
    # one is resolved at run time and registers nothing.
    config = _two_port_gateway(set_core_config)
    templated = {"ccp.daq_read": {"id": "ecu_ccp", "dto_id": cv.Lambda("return 1;")}}
    platforms = {
        "sensor": [_numeric(0x100 + i) for i in range(127)],
        "ccp": [_ccp_hub()],
    }
    set_component_config("script", [{"id": "poll", "then": [templated]}])
    _final_validate_decode(config, set_component_config, **platforms)
    literal = {"ccp.daq_read": {"id": "ecu_ccp", "dto_id": 0x702}}
    set_component_config("script", [{"id": "poll", "then": [templated, literal]}])
    with pytest.raises(cv.Invalid, match=r"0x702: ccp hub 'ecu_ccp'"):
        _final_validate_decode(config, set_component_config, **platforms)


def test_v48_on_frame_port_is_exempt(set_core_config, set_component_config) -> None:
    # on_frame sets observe_all_: the ISR skips the membership set and dispatch
    # matches every subscriber by its ID, so keys past the cap still deliver.
    from esphome.components.can_gateway import CONFIG_SCHEMA

    setup_c6(set_core_config)
    sniff = {"then": [{"lambda": cv.Lambda('ESP_LOGD("t", "%u", can_id);')}]}
    config = CONFIG_SCHEMA(
        gateway(ports=[{**PORT_A, "on_frame": sniff}, dict(PORT_B)], routes=[])
    )
    over = [_numeric(0x100 + i) for i in range(140)]
    _final_validate_decode(
        config, set_component_config, sensor=over, isotp=[_isotp(0x7E8)]
    )
    # port_b has no on_frame, so it is still capped.
    over_b = [_numeric(0x100 + i, port_id="port_b") for i in range(129)]
    with pytest.raises(cv.Invalid, match="port 'port_b'"):
        _final_validate_decode(config, set_component_config, sensor=over + over_b)


def test_v48_key_shared_by_decode_and_isotp_counts_once(
    set_core_config, set_component_config
) -> None:
    config = _two_port_gateway(set_core_config)
    sensors = [_numeric(0x100 + i) for i in range(127)]
    sensors.append(_numeric(0x7E8, name="Late"))
    _final_validate_decode(
        config, set_component_config, sensor=sensors, isotp=[_isotp(0x7E8)]
    )
    # One more distinct key: the shared 0x7E8 is the surplus, both owners named.
    sensors.insert(0, _numeric(0x0FF))
    with pytest.raises(cv.Invalid) as err:
        _final_validate_decode(
            config, set_component_config, sensor=sensors, isotp=[_isotp(0x7E8)]
        )
    assert "0x7E8: sensor 'Late', isotp 'tp'" in err.value.msg


def test_v48_key_shared_across_platforms_counts_once(
    set_core_config, set_component_config
) -> None:
    # One frame decoded by a sensor, a binary_sensor and a text_sensor is one
    # key. Entries without a can_id (diagnostics) and other platforms that
    # happen to carry a can_id take none.
    config = _two_port_gateway(set_core_config)
    _final_validate_decode(
        config,
        set_component_config,
        sensor=[
            *(_numeric(0x100 + i) for i in range(128)),
            {"platform": "can_gateway", "port_id": "port_a", "id": "load"},
            {"platform": "template", "port_id": "port_a", "can_id": 0x7FF, "id": "t"},
        ],
        binary_sensor=[_bit(0x100), _bit(0x17F)],
        text_sensor=[_enum(0x100)],
    )


@pytest.mark.parametrize(
    "label",
    ["first\nsecond", "tab\treturn\rcontrol\x01" + "7", '"quote"\\path', "Grüße"],
)
def test_enum_map_escapes_cpp_control_characters(set_core_config, label) -> None:
    from esphome import codegen as cg
    from esphome.components.can_gateway.text_sensor import _decode_to_code
    from esphome.core import CORE
    from esphome.helpers import cpp_string_escape

    _decode_gateway(set_core_config)
    config = _text_sensor(
        {
            "id": "enum_signal",
            "port_id": "port_a",
            "can_id": 0x100,
            "offset": 0,
            "length": 1,
            "map": {1: label},
            "name": "Enum signal",
        }
    )
    CORE.register_variable(config["port_id"], cg.MockObj("port_a", "->"))
    CORE.add_job(_decode_to_code, config)
    CORE.flush_tasks()
    generated = "\n".join(
        str(s) for s in [*CORE.global_statements, *CORE.main_statements]
    )
    assert cpp_string_escape(label) in generated

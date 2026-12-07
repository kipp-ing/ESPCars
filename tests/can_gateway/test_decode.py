"""Signal-decode schema tests (cfg-decode, cfg-v19/v20/v25/v29).

Decode entries live on the sensor / binary_sensor / text_sensor platforms and
are told apart from the diagnostic entries by carrying a `can_id`.
"""

from __future__ import annotations

import pytest

from esphome import config_validation as cv

from .common import PORT_A, gateway, setup_c6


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

"""S1 acceptance cases for the remaining CG-V host gaps."""

import asyncio
from unittest.mock import AsyncMock, MagicMock

import pytest

from esphome import config_validation as cv
from esphome.components.esp32.const import KEY_VARIANT
from esphome.const import KEY_FRAMEWORK_VERSION, PlatformFramework

from .common import PORT_A, PORT_B, gateway, port, route, setup_c6, validate
from .test_decode import _decode, _text_sensor


@pytest.mark.parametrize("mapping", [{}, [], "ON", 2])
def test_v25_text_map_requires_nonempty_mapping(set_core_config, mapping):
    setup_c6(set_core_config)
    with pytest.raises(cv.Invalid):
        _text_sensor(_decode(offset=0, length=1, map=mapping))


def test_v33_reversed_crc_range_rejected(set_core_config):
    setup_c6(set_core_config)
    with pytest.raises(cv.Invalid, match="first_byte"):
        validate(
            gateway(
                routes=[
                    route(
                        filters=[
                            {
                                "can_id": 0x100,
                                "modify": {
                                    "data": [{"index": 0, "value": 1}],
                                    "e2e": {
                                        "crc_byte": 7,
                                        "first_byte": 5,
                                        "last_byte": 3,
                                    },
                                },
                            }
                        ]
                    )
                ]
            )
        )


@pytest.mark.parametrize(
    "modify", [{"e2e": {"crc_byte": 7}}, {"data": []}, {"signals": []}]
)
def test_v39_modify_requires_payload_or_id(set_core_config, modify):
    setup_c6(set_core_config)
    with pytest.raises(cv.Invalid):
        validate(gateway(routes=[route(filters=[{"can_id": 0x100, "modify": modify}])]))


def test_v42_cyclic_enabled_by_default(set_core_config):
    setup_c6(set_core_config)
    config = validate(
        gateway(
            cyclic_sends=[
                {
                    "id": "periodic",
                    "port": "port_a",
                    "can_id": 0x100,
                    "interval": "1s",
                }
            ]
        )
    )
    assert config["cyclic_sends"][0]["enabled"] is True


@pytest.mark.parametrize(
    "framework,version",
    [
        (PlatformFramework.ESP32_ARDUINO, cv.Version(3, 3, 0)),
        (PlatformFramework.ESP32_IDF, cv.Version(5, 4, 0)),
        (PlatformFramework.ESP32_IDF, cv.Version(6, 0, 0)),
        (PlatformFramework.ESP32_IDF, cv.Version(6, 2, 0)),
    ],
)
def test_v43_framework_rejected(set_core_config, framework, version):
    setup_c6(set_core_config)
    set_core_config(framework, core_data={KEY_FRAMEWORK_VERSION: version})
    with pytest.raises(cv.Invalid, match="framework|ESP-IDF"):
        validate(gateway())


@pytest.mark.parametrize("version,legacy", [((5, 5, 6), True), ((6, 1, 1), False)])
def test_v43_errata_fixes_built_in(set_core_config, monkeypatch, version, legacy):
    """IDF 5.5 has the HAL's errata options in the legacy driver's Kconfig."""
    from esphome.components import can_gateway as module

    setup_c6(set_core_config)
    config = validate(gateway())
    set_core_config(
        PlatformFramework.ESP32_IDF,
        core_data={KEY_FRAMEWORK_VERSION: cv.Version(*version)},
        platform_data={KEY_VARIANT: "ESP32C6"},
    )
    included = []
    monkeypatch.setattr(module, "include_builtin_idf_component", included.append)
    monkeypatch.setattr(module, "add_idf_sdkconfig_option", MagicMock())
    for name in ("add_define", "add_build_flag", "new_Pvariable", "add"):
        monkeypatch.setattr(module.cg, name, MagicMock())
    monkeypatch.setattr(module.cg, "register_component", AsyncMock())
    monkeypatch.setattr(module.cg, "get_variable", AsyncMock())
    asyncio.run(module.to_code(config))
    assert ("driver" in included) is legacy


def test_v43_esp32_can_conflict(set_core_config):
    from esphome.config import Config, MetadataValidationStep
    from esphome.loader import get_component

    setup_c6(set_core_config)
    config = Config()
    config.update({"esp32": {}, "esp32_can": {}, "can_gateway": gateway()})
    MetadataValidationStep(
        ["can_gateway"],
        "can_gateway",
        config["can_gateway"],
        get_component("can_gateway"),
    ).run(config)
    assert len(config.errors) == 1
    assert "cannot be used together with component esp32_can" in str(config.errors[0])


def test_v44_listen_only_default(set_core_config):
    setup_c6(set_core_config)
    assert validate(gateway(routes=[]))["ports"][0]["listen_only"] is False


@pytest.mark.parametrize(
    "owner,key,low,high,default",
    [
        ("gateway", "interrupt_priority", 1, 3, 2),
        ("gateway", "log_tap_queue_depth", 64, 8192, None),
        ("port", "tx_queue_depth", 1, 64, 8),
        ("port", "observe_queue_depth", 4, 128, 32),
    ],
)
def test_v46_scalar_defaults_and_bounds(
    set_core_config, owner, key, low, high, default
):
    setup_c6(set_core_config)

    def config(value=None):
        options = {} if value is None else {key: value}
        return (
            gateway(**options)
            if owner == "gateway"
            else gateway(ports=[port(PORT_A, **options), dict(PORT_B)])
        )

    result = validate(config())
    # None: the default depends on PSRAM and is set in to_code
    assert (result if owner == "gateway" else result["ports"][0]).get(key) == default
    for value in (low, high):
        result = validate(config(value))
        assert (result if owner == "gateway" else result["ports"][0])[key] == value
    for value in (low - 1, high + 1):
        with pytest.raises(cv.Invalid):
            validate(config(value))


@pytest.mark.parametrize(
    "depths,observations", [((1, 1), (4, 8)), ((8, 64), (128, 32))]
)
def test_v47_codegen_pool_defines(set_core_config, monkeypatch, depths, observations):
    from esphome.components import can_gateway as module

    setup_c6(set_core_config)
    config = validate(
        gateway(
            ports=[
                port(base, tx_queue_depth=depth, observe_queue_depth=observe)
                for base, depth, observe in zip(
                    (PORT_A, PORT_B), depths, observations, strict=True
                )
            ]
        )
    )
    defines = {}
    monkeypatch.setattr(
        module.cg, "add_define", lambda name, value=None: defines.update({name: value})
    )
    monkeypatch.setattr(module.cg, "new_Pvariable", MagicMock())
    monkeypatch.setattr(module.cg, "register_component", AsyncMock())
    monkeypatch.setattr(module.cg, "get_variable", AsyncMock())
    monkeypatch.setattr(module.cg, "add", MagicMock())
    monkeypatch.setattr(module, "include_builtin_idf_component", MagicMock())
    monkeypatch.setattr(module, "add_idf_sdkconfig_option", MagicMock())
    asyncio.run(module.to_code(config))
    assert defines["CAN_GATEWAY_TX_SLOTS"] == max(depths) + 2
    assert defines["CAN_GATEWAY_OBSERVE_QUEUE_DEPTH"] == max(observations)
    assert defines["CAN_GATEWAY_MAX_OBSERVE_IDS"] == 128
    assert defines["CAN_GATEWAY_INJECT_SLOTS"] == max(4, max(depths) + 2)


@pytest.mark.parametrize(
    "guaranteed,value,expected",
    [(False, None, 1024), (True, None, 256), (False, 512, 512), (True, 1024, 1024)],
)
def test_v46_log_tap_depth_default_follows_psram(
    set_core_config, monkeypatch, guaranteed, value, expected
):
    from esphome.components import can_gateway as module

    setup_c6(set_core_config)
    config = validate(
        gateway(**({} if value is None else {"log_tap_queue_depth": value}))
    )
    defines = {}
    monkeypatch.setattr(module.psram, "is_guaranteed", lambda: guaranteed)
    monkeypatch.setattr(
        module.cg, "add_define", lambda name, value=None: defines.update({name: value})
    )
    monkeypatch.setattr(module.cg, "new_Pvariable", MagicMock())
    monkeypatch.setattr(module.cg, "register_component", AsyncMock())
    monkeypatch.setattr(module.cg, "get_variable", AsyncMock())
    monkeypatch.setattr(module.cg, "add", MagicMock())
    monkeypatch.setattr(module, "include_builtin_idf_component", MagicMock())
    monkeypatch.setattr(module, "add_idf_sdkconfig_option", MagicMock())
    asyncio.run(module.to_code(config))
    assert defines["CAN_GATEWAY_LOG_TAP_DEPTH"] == expected


def test_v46_port_flag_defaults(set_core_config):
    setup_c6(set_core_config)
    config = validate(gateway())
    for key in ("self_test", "open_drain_tx", "log_tap_tx"):
        assert config["ports"][0][key] is False

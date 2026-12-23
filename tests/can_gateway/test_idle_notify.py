"""Build and lifetime contracts for gateway-owned TWAI idle notifications.

The lifetime grep is a tripwire. Even a comment naming either API trips it,
which is intentional.
"""

from pathlib import Path

import pytest

from esphome.components.can_gateway import TWAI_CONTROLLERS, idle_notify_build_flags
from esphome.components.esp32.const import (
    KEY_VARIANT,
    VARIANT_ESP32C2,
    VARIANT_ESP32C3,
    VARIANT_ESP32C5,
    VARIANT_ESP32C6,
    VARIANT_ESP32H2,
    VARIANT_ESP32S2,
)
from esphome.config_validation import Version
from esphome.const import KEY_FRAMEWORK_VERSION, PlatformFramework


@pytest.mark.parametrize(
    "version",
    [
        (5, 5, 0),
        (5, 5, 6),
        (6, 1, 1),
        (5, 4, 9),
        (5, 6, 0),
        (6, 0, 0),
        (6, 2, 0),
    ],
)
@pytest.mark.parametrize("variant", [*TWAI_CONTROLLERS, VARIANT_ESP32C2])
def test_idle_notify_flags(set_core_config, variant, version):
    set_core_config(
        PlatformFramework.ESP32_IDF,
        core_data={KEY_FRAMEWORK_VERSION: Version(*version)},
        platform_data={KEY_VARIANT: variant},
    )
    flags = idle_notify_build_flags()
    if version[:2] in ((5, 5), (6, 1)) and variant in {
        VARIANT_ESP32C3,
        VARIANT_ESP32C5,
        VARIANT_ESP32C6,
        VARIANT_ESP32H2,
        VARIANT_ESP32S2,
    }:
        assert flags == (
            "-DUSE_CAN_GATEWAY_IDLE_NOTIFY",
            "-Wl,--wrap=xEventGroupCreateWithCaps",
            "-Wl,--wrap=xTimerPendFunctionCallFromISR",
            "-Wl,-u,__wrap_xEventGroupCreateWithCaps",
            "-Wl,-u,__wrap_xTimerPendFunctionCallFromISR",
        )
    else:
        assert flags == ()


def test_idle_notify_flags_require_idf(set_core_config):
    set_core_config(
        PlatformFramework.ESP32_ARDUINO,
        core_data={KEY_FRAMEWORK_VERSION: Version(5, 5, 6)},
        platform_data={KEY_VARIANT: VARIANT_ESP32C6},
    )
    assert idle_notify_build_flags() == ()


@pytest.mark.parametrize(
    "symbol", ["twai_node_transmit_wait_all_done", "twai_node_delete"]
)
def test_idle_notify_node_lifetime_contract(symbol):
    component = Path(__file__).resolve().parents[2] / "components" / "can_gateway"
    for source in component.rglob("*"):
        if source.is_file() and source.suffix in {".cpp", ".h", ".py", ".c", ".hpp"}:
            assert symbol not in source.read_text(encoding="utf-8"), (
                f"{source.name} mentions {symbol}. Gateway nodes have no TX-idle waiter "
                "and ownership must be cleared before adding node teardown."
            )

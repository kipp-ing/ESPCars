"""S1 runtime source and codegen acceptance contracts (no firmware build)."""

import asyncio
from pathlib import Path
import re
from unittest.mock import AsyncMock, MagicMock

import pytest

import esphome.config_validation as cv

from .common import PORT_A, PORT_B, gateway, port, setup_c6, validate
from .test_log_tap import _brace_block

ROOT = Path(__file__).resolve().parents[2]
SOURCE = ROOT / "components/can_gateway/can_gateway.cpp"
HEADER = SOURCE.with_suffix(".h")
ISR_METHODS = (
    "handle_rx_isr",
    "observe_frame_",
    "observe_tx_frame_",
    "wake_loop_from_isr_",
    "receive_into_staging_",
    "tap_shed_frame_",
    "handle_tx_done_isr",
    "reclaim_orphan_",
    "handle_state_change_isr",
    "handle_error_isr",
)
CALLBACKS = ("on_rx_done_cb", "on_tx_done_cb", "on_state_change_cb", "on_error_cb")


def uncomment(source: str) -> str:
    """Remove comments before inspecting code tokens (including multiline ones)."""
    return re.sub(r"/\*.*?\*/|//[^\n]*", "", source, flags=re.DOTALL)


def test_isr_entrypoints_and_reachable_helpers_have_iram_annotations() -> None:
    # Killed by deleting IRAM_ATTR from any callback or handler.
    source = uncomment(SOURCE.read_text())
    for name in CALLBACKS:
        assert re.search(rf"static bool IRAM_ATTR {name}\(", source), name
    for name in ISR_METHODS:
        assert re.search(rf"void IRAM_ATTR GatewayPort::{name}\(", source), name
    header = uncomment(HEADER.read_text())
    assert "void IRAM_ATTR GatewayPort::kick_held_(" in source
    assert "CAN_GATEWAY_CORE_INLINE bool submit_to_driver_(" in header
    assert "CAN_GATEWAY_CORE_INLINE bool submit_or_hold_(" in header
    for name in ("rx_taps_active_", "run_rx_taps_", "owns_slot_", "release_slot_"):
        assert re.search(rf"CAN_GATEWAY_CORE_INLINE (?:void|bool) {name}\(", header)


def test_isr_bodies_do_not_log_allocate_block_or_lock_and_shims_return_yield() -> None:
    # Killed by a log/allocation/critical-section call or return true in a shim.
    source = uncomment(SOURCE.read_text())
    header = uncomment(HEADER.read_text())
    bodies = [_brace_block(source, f"{name}(") for name in CALLBACKS]
    bodies += [_brace_block(source, f"GatewayPort::{name}(") for name in ISR_METHODS]
    bodies += [
        _brace_block(header, f"{name}(")
        for name in ("rx_taps_active_", "run_rx_taps_", "owns_slot_", "release_slot_")
    ]
    forbidden = r"\b(?:ESP_LOG\w*|new|delete|malloc|calloc|realloc|free|portENTER_CRITICAL\w*|vTaskDelay|delay|xSemaphoreTake|xQueueReceive|xQueueSend)\b"
    for body in bodies:
        assert not re.search(forbidden, body), body
    # RX and opt-in TX observation hand the loop-wake yield back to the driver.
    expected = {
        "on_rx_done_cb": ["port->take_rx_isr_yield()"],
        "on_tx_done_cb": ["port->take_tx_isr_yield()", "false"],
    }
    tx_cb = _brace_block(source, "on_tx_done_cb(")
    assert re.search(
        r"#ifdef USE_CAN_GATEWAY_OBSERVE_TX\n\s*return port->take_tx_isr_yield\(\);"
        r"\n#else\n\s*return false;",
        tx_cb,
    )
    for name in CALLBACKS:
        assert re.findall(
            r"\breturn\s+([^;]+);", _brace_block(source, f"{name}(")
        ) == expected.get(name, ["false"])
    # State-change is the only reaction-free ISR: relaxed stores of the state and of the
    # halted-frame mark (CG-ISR-3), nothing else.
    body = _brace_block(source, "GatewayPort::handle_state_change_isr(")
    # The classic ESP32 also starts a bus-off again that ended without a recovery (CG-HLT-12).
    body, esp32 = re.subn(
        r"#ifdef USE_ESP32_VARIANT_ESP32\n.*?#endif\n", "", body, flags=re.DOTALL
    )
    assert esp32 == 1
    assert body.count(";") == 2
    assert re.findall(r"this->(\w+)\.store\(", body) == [
        "bus_off_head_halted_",
        "state_",
    ]
    assert body.count("std::memory_order_relaxed") == 3


def test_recovery_starts_only_past_the_drop_and_the_orphan_reclaim() -> None:
    """A recovery outside this critical section can leave an orphan or a stale held frame (#298)."""
    body = _brace_block(uncomment(SOURCE.read_text()), "GatewayPort::loop_(")
    assert body.count("twai_node_recover(") == 1
    section = body.split("const bool attempt")[1]
    steps = [
        "portENTER_CRITICAL",
        "drop_held_(",
        "#ifndef CAN_GATEWAY_TWAI_FD",
        "reclaim_head(",
        "#endif",
        "twai_node_recover(",
        "portEXIT_CRITICAL",
    ]
    position = 0
    for step in steps:
        position = section.index(step, position) + len(step)


def test_rec_clear_is_esp32_only_and_inside_the_recovery_step() -> None:
    """CG-HLT-11: no other chip builds it, and nothing runs between it and the recovery (#328)."""
    source = uncomment(SOURCE.read_text())
    guarded = re.findall(
        r"#ifdef USE_ESP32_VARIANT_ESP32\n(.*?)#endif", source, re.DOTALL
    )
    for name in ("restart_bus_off", "twai_ll_", "hal/twai_ll.h"):
        assert source.count(name) == sum(block.count(name) for block in guarded) > 0
    v1 = _brace_block(source, "GatewayPort::loop_(").split("const bool attempt")[1]
    assert (
        v1.index("portENTER_CRITICAL")
        < v1.index("restart_bus_off()")
        < v1.index("twai_node_recover(")
        < v1.index("portEXIT_CRITICAL")
    )


def test_transmit_has_one_gateway_choke_point() -> None:
    calls = [
        path
        for path in (ROOT / "components").rglob("*")
        if path.suffix in {".h", ".cpp"}
        for _ in re.finditer(r"\btwai_node_transmit\s*\(", uncomment(path.read_text()))
    ]
    assert calls == [HEADER]
    assert "twai_node_transmit(" in _brace_block(
        uncomment(HEADER.read_text()), "submit_to_driver_(TxSlot"
    )
    source = uncomment(SOURCE.read_text())
    for method in ("inject_task_", "handle_rx_isr"):
        assert "submit_or_hold_(" in _brace_block(source, f"GatewayPort::{method}(")


def test_tx_order_schema_default_and_invalid(set_core_config) -> None:
    setup_c6(set_core_config)
    assert validate(gateway())["ports"][0]["tx_order"] == "fifo"
    with pytest.raises(cv.Invalid, match="tx_order"):
        validate(gateway(ports=[port(PORT_A, tx_order="lifo")], routes=[]))


def test_tx_order_priority_requires_a_transmit_capable_port(set_core_config) -> None:
    setup_c6(set_core_config)
    config = validate(gateway(ports=[port(PORT_A, listen_only=True)], routes=[]))
    assert config["ports"][0]["tx_order"] == "fifo"
    with pytest.raises(
        cv.Invalid, match="tx_order: priority requires a transmit-capable port"
    ):
        validate(
            gateway(
                ports=[port(PORT_A, listen_only=True, tx_order="priority")], routes=[]
            )
        )


@pytest.mark.parametrize("depths", [(1, 8), (64, 2)])
@pytest.mark.parametrize("order", ["fifo", "priority"])
def test_runtime_codegen_emits_cache_safety_and_route_pool_size(
    set_core_config, monkeypatch, depths, order
) -> None:
    # Killed by changing any sdkconfig value or omitting the route pool's +2.
    setup_c6(set_core_config)
    from esphome.components import can_gateway as module

    config = validate(
        gateway(
            ports=[
                port(PORT_A, tx_queue_depth=depths[0]),
                port(PORT_B, tx_queue_depth=depths[1], tx_order=order),
            ],
            routes=[],
        )
    )
    options = {}
    defines = {}
    monkeypatch.setattr(
        module,
        "add_idf_sdkconfig_option",
        lambda key, value: options.update({key: value}),
    )
    monkeypatch.setattr(module, "include_builtin_idf_component", lambda *_: None)
    monkeypatch.setattr(
        module.cg, "add_define", lambda key, value=None: defines.update({key: value})
    )
    monkeypatch.setattr(module.cg, "new_Pvariable", MagicMock())
    monkeypatch.setattr(module.cg, "register_component", AsyncMock())
    monkeypatch.setattr(module.cg, "add", lambda *_: None)
    asyncio.run(module.to_code(config))
    assert options == {
        "CONFIG_TWAI_ISR_CACHE_SAFE": True,
        "CONFIG_TWAI_IO_FUNC_IN_IRAM": True,
        "CONFIG_FREERTOS_PLACE_FUNCTIONS_INTO_FLASH": False,
        "CONFIG_FREERTOS_IN_IRAM": True,
    }
    assert defines["CAN_GATEWAY_TX_SLOTS"] == max(depths) + 2
    assert ("USE_CAN_GATEWAY_TX_PRIORITY" in defines) == (order == "priority")
    assert (module.cg.new_Pvariable.return_value.set_tx_priority.call_count) == (
        1 if order == "priority" else 0
    )

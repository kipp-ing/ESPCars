"""Codegen: every instance stamps its YAML id into its log lines.

`isotp:` is MULTI_CONF and the bench tester runs two instances as a matter of
course, so a bare `[W][isotp]: transfer failed` is attributed to whichever
instance the reader already suspects — the trap that cost the uds side a whole
diagnosis of a bug that was never a bug (HANDOVER-uds.md §6c). The C++ default
for the name is the component tag, which only codegen can improve on: the YAML
id exists nowhere else. This pins that `set_log_name("<id>")` is emitted for
each instance, not just the first.
"""

from __future__ import annotations

import pytest

import esphome.codegen as cg
from esphome.components import psram
from esphome.core import CORE
import esphome.final_validate as fv

from .common import PORT_ID, isotp, setup_c6, validate


def _generate(*configs) -> str:
    """Run the component's to_code for each validated instance and return main.cpp."""
    from esphome.components.isotp import to_code

    for config in configs:
        # register_component checks the id against the full-config component scan,
        # which calling to_code directly bypasses.
        CORE.component_ids.add(str(config["id"]))
        CORE.add_job(to_code, config)
    CORE.flush_tasks()
    return "\n".join(str(statement) for statement in CORE.main_statements)


def test_codegen_names_each_instance(set_core_config) -> None:
    setup_c6(set_core_config)
    bms = validate(isotp(id="bms_isotp"))
    charger = validate(
        isotp(id="charger_isotp", tx_id=0x7E1, rx_id=0x7E9, max_wait_frames=0)
    )
    # Stand in for the port variable the can_gateway block would have registered;
    # one port serves both instances, as on the bench tester.
    CORE.register_variable(bms["port_id"], cg.MockObj(PORT_ID, "->"))
    generated = _generate(bms, charger)
    assert 'bms_isotp->set_log_name("bms_isotp");' in generated
    assert 'charger_isotp->set_log_name("charger_isotp");' in generated
    assert "bms_isotp->set_max_wait_frames(3);" in generated
    assert "charger_isotp->set_max_wait_frames(0);" in generated


def test_codegen_configures_distinct_extended_receive_address(set_core_config) -> None:
    setup_c6(set_core_config)
    config = validate(
        isotp(addressing="extended", target_address=0x13, source_address=0xF1)
    )
    CORE.register_variable(config["port_id"], cg.MockObj(PORT_ID, "->"))
    generated = _generate(config)
    assert "set_address_extension(0x13);" in generated
    assert "set_receive_address(0xF1);" in generated


def test_codegen_subscribes_once_per_instance_with_id_and_ide(set_core_config):
    setup_c6(set_core_config)
    normal = validate(isotp(id="normal_transport"))
    extended = validate(
        isotp(
            id="extended_transport",
            tx_id=0x18DA0102,
            rx_id=0x18DA0201,
            use_extended_id=True,
        )
    )
    CORE.register_variable(normal["port_id"], cg.MockObj(PORT_ID, "->"))
    generated = _generate(normal, extended)
    subscriptions = [
        line for line in generated.splitlines() if "subscribe_consumer(" in line
    ]
    assert subscriptions == [
        "diag_bus->subscribe_consumer(2024, false, normal_transport);",
        "diag_bus->subscribe_consumer(416940545, true, extended_transport);",
    ]
    assert any(define.name == "USE_CAN_GATEWAY_OBSERVE" for define in CORE.defines)


@pytest.mark.parametrize(
    ("psram_config", "enabled"),
    [
        (None, False),
        ({"ignore_not_found": True}, False),
        ({"ignore_not_found": False}, True),
        ({"disabled": True, "ignore_not_found": False}, False),
    ],
)
def test_psram_transport_buffers_codegen(
    set_core_config, monkeypatch, psram_config, enabled
) -> None:
    setup_c6(set_core_config)
    config = validate(isotp())
    CORE.register_variable(config["port_id"], cg.MockObj(PORT_ID, "->"))
    full = {"esp32": {"framework": {}}}
    if psram_config is not None:
        full["psram"] = {
            "mode": "quad",
            "speed": "80MHZ",
            "enable_ecc": False,
            "disabled": False,
            **psram_config,
        }
        token = fv.full_config.set(full)
        try:
            psram.FINAL_VALIDATE_SCHEMA(full["psram"])
        finally:
            fv.full_config.reset(token)

    monkeypatch.setattr(CORE, "config", full)

    _generate(config)

    assert ("USE_ISOTP_PSRAM" in {define.name for define in CORE.defines}) is enabled

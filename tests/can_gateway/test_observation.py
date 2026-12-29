"""Schema and code generation for opt-in C++ observation."""

import asyncio
from unittest.mock import AsyncMock, MagicMock

import pytest

from esphome import config_validation as cv

from .common import PORT_A, gateway, port, setup_c6, validate


@pytest.mark.parametrize("option", ["observe_timestamps", "observe_tx"])
def test_observation_options_are_gateway_booleans(set_core_config, option):
    setup_c6(set_core_config)
    assert validate(gateway())[option] is False
    assert validate(gateway(**{option: True}))[option] is True
    assert validate(gateway(**{option: False}))[option] is False
    with pytest.raises(cv.Invalid, match=option):
        validate(gateway(**{option: "sometimes"}))
    with pytest.raises(cv.Invalid, match=option):
        validate(gateway(ports=[port(PORT_A, **{option: True})], routes=[]))


@pytest.mark.parametrize("timestamps", [False, True])
@pytest.mark.parametrize("tx", [False, True])
def test_observation_codegen_gates_each_option(
    set_core_config, monkeypatch, timestamps, tx
):
    setup_c6(set_core_config)
    from esphome.components import can_gateway as module

    config = validate(
        gateway(
            ports=[port(PORT_A)],
            routes=[],
            observe_timestamps=timestamps,
            observe_tx=tx,
        )
    )
    defines = MagicMock()
    flags = MagicMock()
    monkeypatch.setattr(module, "add_idf_sdkconfig_option", lambda *_: None)
    monkeypatch.setattr(module, "include_builtin_idf_component", lambda *_: None)
    monkeypatch.setattr(module.cg, "add_define", defines)
    monkeypatch.setattr(module.cg, "add_build_flag", flags)
    monkeypatch.setattr(module.cg, "new_Pvariable", MagicMock())
    monkeypatch.setattr(module.cg, "register_component", AsyncMock())
    monkeypatch.setattr(module.cg, "add", lambda *_: None)

    asyncio.run(module.to_code(config))

    names = {call.args[0] for call in defines.call_args_list}
    assert ("USE_CAN_GATEWAY_OBSERVE_TIMESTAMPS" in names) == timestamps
    assert ("USE_CAN_GATEWAY_OBSERVE_TX" in names) == tx
    assert "USE_CAN_GATEWAY_OBSERVE" not in names
    build_flags = {call.args[0] for call in flags.call_args_list}
    assert ("-DUSE_CAN_GATEWAY_OBSERVE_TIMESTAMPS=1" in build_flags) == timestamps

"""Response actions may only address IDs declared by their target (#155)."""

import pytest

from esphome import automation, final_validate as fv
from esphome.config import IDPassValidationStep
import esphome.config_validation as cv
from esphome.core import Lambda

from .common import LIN0, LIN1, instance, setup_esp32, validate
from .test_modes import HOSTS


def _final(set_component_config, configs, index, actions, host):
    from esphome.components.linbus import FINAL_VALIDATE_SCHEMA

    schema = automation.ACTION_REGISTRY["linbus.update_response"].schema
    validated = [validate(c) for c in configs]
    set_component_config("linbus", validated)
    set_component_config(
        *host([{"linbus.update_response": schema(action)} for action in actions])
    )
    return FINAL_VALIDATE_SCHEMA(validated[index])


@pytest.mark.parametrize("host", HOSTS)
@pytest.mark.parametrize("mode", ["commander", "responder", "listener"])
def test_constant_unconfigured_id_is_config_error(
    set_core_config, set_component_config, host, mode
):
    setup_esp32(set_core_config)
    build, path = HOSTS[host]
    # An RX hint or schedule does not authorize response TX.
    config = instance(LIN0, mode=mode, rx_ids=[{"lin_id": 4, "length": 1}])
    with pytest.raises(cv.Invalid, match="not configured under responses") as err:
        _final(
            set_component_config,
            [config],
            0,
            [{"id": "lin0", "lin_id": 4, "data": [1]}],
            build,
        )
    assert err.value.path == [
        cv.ROOT_CONFIG_PATH,
        *path,
        "linbus.update_response",
        "lin_id",
    ]


@pytest.mark.parametrize("host", HOSTS)
@pytest.mark.parametrize("mode", ["commander", "responder"])
@pytest.mark.parametrize("data", [[], [3, 4], Lambda("return {3, 4};")])
def test_configured_constant_and_templated_ids_validate_only_for_target(
    set_core_config, set_component_config, host, mode, data
):
    setup_esp32(set_core_config)
    build, _ = HOSTS[host]
    configs = [
        instance(LIN0, mode=mode, responses=[{"lin_id": 63, "data": [1, 2]}]),
        LIN1,
    ]
    actions = [
        {"id": "lin0", "lin_id": 63, "data": data},
        {"id": "lin0", "lin_id": Lambda("return 12;"), "data": data},
    ]
    for index in (0, 1):
        assert _final(set_component_config, configs, index, actions, build)
    with pytest.raises(cv.Invalid, match="not configured under responses"):
        _final(
            set_component_config,
            configs,
            1,
            [{"id": "lin1", "lin_id": 63, "data": data}],
            build,
        )


@pytest.mark.parametrize(
    ("name", "action", "mode", "error"),
    [
        ("linbus.update_response", {"lin_id": 4, "data": [1]}, "commander", None),
        (
            "linbus.update_response",
            {"lin_id": 5, "data": [1]},
            "commander",
            "not configured under responses",
        ),
        ("linbus.run_self_test", {"enable": True}, "commander", None),
        (
            "linbus.run_self_test",
            {"enable": True},
            "responder",
            "requires mode: commander",
        ),
    ],
)
def test_actions_without_explicit_id(
    set_core_config, set_component_config, name, action, mode, error
):
    from esphome.components.linbus import FINAL_VALIDATE_SCHEMA

    setup_esp32(set_core_config)
    config = validate(instance(LIN0, mode=mode, responses=[{"lin_id": 4, "data": [1]}]))
    action_config = automation.ACTION_REGISTRY[name].schema(action)
    assert action_config["id"].id is None
    build, action_path = HOSTS["script"]
    set_component_config("linbus", [config])
    set_component_config(*build([{name: action_config}]))

    full_config = fv.full_config.get()
    IDPassValidationStep().run(full_config)
    assert not full_config.errors
    assert action_config["id"] == config["id"]

    if error is None:
        assert FINAL_VALIDATE_SCHEMA(config) is config
    else:
        with pytest.raises(cv.Invalid, match=error) as err:
            FINAL_VALIDATE_SCHEMA(config)
        suffix = ["lin_id"] if name == "linbus.update_response" else []
        assert err.value.path == [cv.ROOT_CONFIG_PATH, *action_path, name, *suffix]

"""Regressions for unsafe polling and requests larger than the transport."""

from dataclasses import replace

import pytest

from esphome import core
from esphome.components import uds
import esphome.config_validation as cv

from .glue import (
    hub,
    isotp_entry,
    run_entity_final_validate,
    run_hub_final_validate,
    sensor_entry,
    setup_c6,
    validate,
    validate_sensor,
)


@pytest.mark.parametrize("active", [False, True])
@pytest.mark.parametrize("validator", ["entity", "hub"])
def test_unsafe_polled_binding_rejected(set_core_config, active, validator):
    setup_c6(set_core_config)
    config = validate(hub(allow_active_services=active))
    bound = validate_sensor(
        sensor_entry(field="PRES_Mini_Internal_1Byte", update_interval="60s")
    )
    with pytest.raises(cv.Invalid, match="SAFE_READ"):
        if validator == "entity":
            run_entity_final_validate(bound, config)
        else:
            run_hub_final_validate(config, sensors=[{**bound, "platform": "uds"}])


def test_unsafe_binding_without_polling_remains_valid(set_core_config):
    setup_c6(set_core_config)
    config = validate(hub())
    bound = validate_sensor(
        sensor_entry(field="PRES_Mini_Internal_1Byte", update_interval="never")
    )
    assert (
        run_entity_final_validate(bound, config)["resolved_group"]
        == "RT_Mini_Routine_Start"
    )
    assert (
        run_hub_final_validate(config, sensors=[{**bound, "platform": "uds"}]) is config
    )


@pytest.mark.parametrize("service", ["DT_Mini_VIN", "RT_Mini_Routine_Start"])
def test_polling_pause_preserves_safe_read_validation(set_core_config, service):
    setup_c6(set_core_config)
    config = validate(hub())
    actions = [
        {"uds.set_polling": {"id": config["id"], "enabled": False}},
        {"uds.read": {"id": config["id"], "service": service}},
    ]
    if service == "DT_Mini_VIN":
        assert run_hub_final_validate(config, extra={"on_boot": actions}) is config
    else:
        with pytest.raises(cv.Invalid, match="SAFE_READ"):
            run_hub_final_validate(config, extra={"on_boot": actions})


@pytest.mark.parametrize("size", [8, 9, 32])
def test_static_raw_request_capacity(set_core_config, size):
    setup_c6(set_core_config)
    config = validate(hub(allow_active_services=True))
    kwargs = {
        "isotp": [isotp_entry(max_message_size=8)],
        "extra": {
            "on_boot": [{"uds.raw": {"id": config["id"], "data": [0x31] * size}}]
        },
    }
    if size <= 8:
        assert run_hub_final_validate(config, **kwargs) is config
    else:
        with pytest.raises(cv.Invalid, match="request.*max_message_size"):
            run_hub_final_validate(config, **kwargs)


def test_template_raw_capacity_checked_at_runtime(set_core_config):
    setup_c6(set_core_config)
    config = validate(hub(allow_active_services=True))
    assert (
        run_hub_final_validate(
            config,
            isotp=[isotp_entry(max_message_size=8)],
            extra={
                "on_boot": [
                    {"uds.raw": {"id": config["id"], "data": core.Lambda("return {};")}}
                ]
            },
        )
        is config
    )


@pytest.mark.parametrize("source", ["binding", "read", "execute"])
@pytest.mark.parametrize("size", [8, 9])
def test_group_request_capacity(set_core_config, monkeypatch, source, size):
    setup_c6(set_core_config)
    config = validate(hub(allow_active_services=True))
    cat, ecu = uds.catalog_of(config)
    group = ecu.groups[0]
    # Extend the fictional mini group in memory; keep its response below capacity to isolate TX.
    group = replace(group, request=bytes([0x22] * size))
    ecu = replace(ecu, groups=(group, *ecu.groups[1:]))
    monkeypatch.setattr(uds, "catalog_of", lambda _config: (cat, ecu))
    kwargs = {"isotp": [isotp_entry(max_message_size=8)]}
    if source == "binding":
        bound = validate_sensor(
            sensor_entry(field=group.fields[0].name, update_interval="never")
        )
        kwargs["sensors"] = [{**bound, "platform": "uds"}]
    else:
        kwargs["extra"] = {
            "on_boot": [{f"uds.{source}": {"id": config["id"], "service": group.name}}]
        }
    if size <= 8:
        assert run_hub_final_validate(config, **kwargs) is config
    else:
        with pytest.raises(cv.Invalid, match="request.*max_message_size"):
            run_hub_final_validate(config, **kwargs)


def _listen_only_gateway():
    return {"can_gateway": {"ports": [{"id": "diag_bus", "listen_only": True}]}}


def test_polled_binding_on_listen_only_transport_rejected(set_core_config):
    setup_c6(set_core_config)
    config = validate(hub())
    bound = validate_sensor(
        sensor_entry(field="DT_Mini_Voltage_Maximum_Cell", update_interval="60s")
    )
    with pytest.raises(
        cv.Invalid,
        match="bms.*diag_bus.*DT_Mini_Voltage_Maximum_Cell.*transmits.*could never send",
    ):
        run_hub_final_validate(
            config, sensors=[{**bound, "platform": "uds"}], extra=_listen_only_gateway()
        )


@pytest.mark.parametrize("action", ["read", "execute", "raw"])
def test_request_actions_on_listen_only_transport_rejected(set_core_config, action):
    setup_c6(set_core_config)
    config = validate(hub(allow_active_services=True))
    args = {"id": config["id"]}
    args.update(
        {"data": [0x22, 0x12, 0x34]}
        if action == "raw"
        else {"service": "DT_Mini_Voltage"}
    )
    extra = {**_listen_only_gateway(), "on_boot": [{"then": [{f"uds.{action}": args}]}]}
    with pytest.raises(
        cv.Invalid, match="bms.*diag_bus.*transmits.*could never send"
    ) as err:
        run_hub_final_validate(config, extra=extra)
    assert "listen_only: false" not in str(err.value)
    assert "remov" in str(err.value).lower()
    assert "meant to transmit" in str(err.value)


def test_idle_hub_on_listen_only_transport_accepted(set_core_config):
    setup_c6(set_core_config)
    config = validate(hub())
    assert run_hub_final_validate(config, extra=_listen_only_gateway()) is config


def test_on_demand_binding_on_listen_only_transport_accepted(set_core_config):
    setup_c6(set_core_config)
    config = validate(hub())
    bound = validate_sensor(
        sensor_entry(field="DT_Mini_Voltage_Maximum_Cell", update_interval="never")
    )
    extra = {
        **_listen_only_gateway(),
        "on_boot": [{"uds.set_enabled": {"id": config["id"], "enabled": False}}],
    }
    assert (
        run_hub_final_validate(
            config, sensors=[{**bound, "platform": "uds"}], extra=extra
        )
        is config
    )


def test_request_for_other_hub_on_listen_only_transport_accepted(set_core_config):
    from esphome.core import ID

    setup_c6(set_core_config)
    config = validate(hub())
    extra = {
        **_listen_only_gateway(),
        "on_boot": [{"uds.raw": {"id": ID("other"), "data": [0x22]}}],
    }
    assert run_hub_final_validate(config, extra=extra) is config


@pytest.mark.parametrize(
    ("source", "poll", "active"),
    [
        ("entity", True, False),
        ("entity", False, False),
        ("binding", True, False),
        ("binding", False, False),
        ("read", True, False),
        ("execute", True, False),
        ("execute", True, True),
    ],
)
def test_guarded_mini_group_requires_access(set_core_config, source, poll, active):
    setup_c6(set_core_config)
    config = validate(hub(allow_active_services=active))
    group = "DT_Mini_Guarded_Block"
    if source in ("entity", "binding"):
        bound = validate_sensor(
            sensor_entry(
                field="PRES_Mini_Voltage_2Byte",
                service=group,
                update_interval="60s" if poll else "never",
            )
        )
        if source == "entity":

            def check():
                return run_entity_final_validate(bound, config)
        else:

            def check():
                return run_hub_final_validate(
                    config, sensors=[{**bound, "platform": "uds"}]
                )
    else:

        def check():
            return run_hub_final_validate(
                config,
                extra={
                    "on_boot": [
                        {f"uds.{source}": {"id": config["id"], "service": group}}
                    ]
                },
            )

    with pytest.raises(
        cv.Invalid, match=f"{group}.*diagnostic session and security access"
    ) as error:
        check()
    if source in ("read", "execute"):
        assert not error.value.path

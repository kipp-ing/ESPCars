"""Production CCP codegen: action modes and pre-setup receive registrations."""

import pytest

import esphome.codegen as cg
from esphome.core import CORE, ID, Lambda

from .common import hub, setup_c6, validate


def test_response_subscription_emitted_before_setup(set_core_config) -> None:
    from esphome.components.ccp import to_code

    setup_c6(set_core_config)
    config = validate(hub())
    CORE.register_variable(config["can_gateway_id"], cg.MockObj("diag_bus", "->"))
    CORE.component_ids.add(str(config["id"]))
    CORE.add_job(to_code, config)
    CORE.flush_tasks()
    generated = "\n".join(str(statement) for statement in CORE.main_statements)
    assert "bms_ccp->register_receive_id(0x701);" in generated


def test_static_daq_action_subscribes_dto_id_before_setup(set_core_config) -> None:
    from esphome import automation
    from esphome.components.ccp import CcpDaqReadAction, ccp_daq_read, to_code

    setup_c6(set_core_config)
    config = validate(hub())
    CORE.register_variable(config["can_gateway_id"], cg.MockObj("diag_bus", "->"))
    CORE.component_ids.add(str(config["id"]))
    CORE.add_job(to_code, config)
    action = automation.ACTION_REGISTRY["ccp.daq_read"].schema(
        {"id": "bms_ccp", "fields": [{"address": 0x1000, "size": 1}]}
    )
    CORE.add_job(
        ccp_daq_read,
        action,
        ID("daq_action", is_declaration=True, type=CcpDaqReadAction),
        cg.TemplateArguments(),
        [],
    )
    CORE.flush_tasks()
    generated = "\n".join(str(statement) for statement in CORE.main_statements)
    assert "bms_ccp->register_receive_id(0x702);" in generated


def test_dynamic_daq_uses_only_predeclared_receive_ids(set_core_config) -> None:
    from esphome import automation
    from esphome.components.ccp import CcpDaqReadAction, ccp_daq_read, to_code

    setup_c6(set_core_config)
    config = validate(hub(daq_ids=[0x704]))
    CORE.register_variable(config["can_gateway_id"], cg.MockObj("diag_bus", "->"))
    CORE.component_ids.add(str(config["id"]))
    CORE.add_job(to_code, config)
    action = automation.ACTION_REGISTRY["ccp.daq_read"].schema(
        {
            "id": "bms_ccp",
            "dto_id": Lambda("return 0x704;"),
            "fields": [{"address": 0x1000, "size": 1}],
        }
    )
    CORE.add_job(
        ccp_daq_read,
        action,
        ID("daq_action", is_declaration=True, type=CcpDaqReadAction),
        cg.TemplateArguments(),
        [],
    )
    CORE.flush_tasks()
    generated = "\n".join(str(statement) for statement in CORE.main_statements)
    assert generated.count("register_receive_id(0x704);") == 1
    assert generated.count("register_receive_id(") == 2  # response plus declared DAQ ID


# Mutation: swap the True/False values in ccp_start_daq/ccp_stop_daq.
def test_start_stop_daq_generated_modes(set_core_config) -> None:
    from esphome import automation
    from esphome.components.ccp import (
        CcpDaqAction,
        ccp_start_daq,
        ccp_stop_daq,
        to_code,
    )

    setup_c6(set_core_config)
    config = validate(hub())
    CORE.register_variable(config["can_gateway_id"], cg.MockObj("diag_bus", "->"))
    CORE.component_ids.add(str(config["id"]))
    CORE.add_job(to_code, config)
    for name, generator in (("start", ccp_start_daq), ("stop", ccp_stop_daq)):
        action = automation.ACTION_REGISTRY[f"ccp.{name}_daq"].schema({"id": "bms_ccp"})
        CORE.add_job(
            generator,
            action,
            ID(f"{name}_action", is_declaration=True, type=CcpDaqAction),
            cg.TemplateArguments(),
            [],
        )
    CORE.flush_tasks()
    generated = "\n".join(str(statement) for statement in CORE.main_statements)
    assert "start_action->set_start([]() -> bool {\n    return true;\n});" in generated
    assert "stop_action->set_start([]() -> bool {\n    return false;\n});" in generated


# D10 (fixed in #182): each receive ID is emitted once, whichever job runs first.
# Mutation: emit register_receive_id per source again (drop _register_receive_id's set).
@pytest.mark.parametrize("action_first", [False, True])
def test_duplicate_receive_registrations_emitted_once(
    set_core_config, action_first: bool
) -> None:
    from esphome import automation
    from esphome.components.ccp import CcpDaqReadAction, ccp_daq_read, to_code

    setup_c6(set_core_config)
    config = validate(hub(daq_ids=[0x701, 0x702, 0x702]))
    CORE.register_variable(config["can_gateway_id"], cg.MockObj("diag_bus", "->"))
    CORE.component_ids.add(str(config["id"]))
    action = automation.ACTION_REGISTRY["ccp.daq_read"].schema(
        {"id": "bms_ccp", "dto_id": 0x702, "fields": [{"address": 0x1000, "size": 1}]}
    )
    jobs = [
        (to_code, config),
        (
            ccp_daq_read,
            action,
            ID("daq_action", is_declaration=True, type=CcpDaqReadAction),
            cg.TemplateArguments(),
            [],
        ),
    ]
    for job in reversed(jobs) if action_first else jobs:
        CORE.add_job(*job)
    CORE.flush_tasks()
    generated = "\n".join(str(statement) for statement in CORE.main_statements)
    assert generated.count("bms_ccp->register_receive_id(0x701);") == 1
    assert generated.count("bms_ccp->register_receive_id(0x702);") == 1
    assert generated.count("register_receive_id(") == 2


# D10 (fixed in #182): the dedup is per hub, so two hubs that share a response ID (on
# two ports) each still register it once.
# Mutation: key _register_receive_id's set globally instead of by hub ID.
def test_two_hubs_sharing_a_receive_id_each_register_it(set_core_config) -> None:
    from esphome.components.ccp import to_code

    setup_c6(set_core_config)
    first = validate(hub(daq_ids=[0x702]))
    second = validate(hub(id="other_ccp", can_gateway_id="body_bus", daq_ids=[0x702]))
    for config, port in ((first, "diag_bus"), (second, "body_bus")):
        CORE.register_variable(config["can_gateway_id"], cg.MockObj(port, "->"))
        CORE.component_ids.add(str(config["id"]))
        CORE.add_job(to_code, config)
    CORE.flush_tasks()
    generated = "\n".join(str(statement) for statement in CORE.main_statements)
    for hub_id in ("bms_ccp", "other_ccp"):
        assert generated.count(f"{hub_id}->register_receive_id(0x701);") == 1
        assert generated.count(f"{hub_id}->register_receive_id(0x702);") == 1
    assert generated.count("register_receive_id(") == 4


# D8 (fixed in #182): a templated size/length keeps its full value until the runtime
# range check, so a lambda returning 261 is refused instead of narrowing to 5.
# Mutation: generate the size or length lambda as uint8_t/uint16_t again.
@pytest.mark.parametrize(
    ("name", "key", "extra"),
    [
        ("upload", "size", {}),
        ("short_upload", "size", {"ext": 0, "address": 0x1000}),
        ("read_memory", "length", {"ext": 0, "address": 0x1000}),
    ],
)
def test_templated_size_and_length_generate_wide_lambdas(
    set_core_config, name: str, key: str, extra: dict
) -> None:
    from esphome import automation
    from esphome.components import ccp

    setup_c6(set_core_config)
    config = validate(hub())
    CORE.register_variable(config["can_gateway_id"], cg.MockObj("diag_bus", "->"))
    CORE.component_ids.add(str(config["id"]))
    CORE.add_job(ccp.to_code, config)
    entry = automation.ACTION_REGISTRY[f"ccp.{name}"]
    action = entry.schema({"id": "bms_ccp", key: Lambda("return 261;"), **extra})
    CORE.add_job(
        entry.coroutine_fun,
        action,
        ID("sized_action", is_declaration=True, type=entry.type_id),
        cg.TemplateArguments(),
        [],
    )
    CORE.flush_tasks()
    generated = "\n".join(str(statement) for statement in CORE.main_statements)
    assert (
        f"sized_action->set_{key}([]() -> uint32_t {{\n    return 261;\n}});"
        in generated
    )


@pytest.mark.parametrize("key", ["list", "event", "prescaler", "samples"])
def test_daq_read_generates_wide_lambdas(set_core_config, key: str) -> None:
    from esphome import automation
    from esphome.components import ccp

    setup_c6(set_core_config)
    config = validate(hub())
    CORE.register_variable(config["can_gateway_id"], cg.MockObj("diag_bus", "->"))
    CORE.component_ids.add(str(config["id"]))
    CORE.add_job(ccp.to_code, config)
    entry = automation.ACTION_REGISTRY["ccp.daq_read"]
    action = entry.schema(
        {
            "id": "bms_ccp",
            key: Lambda("return 65536;"),
            "fields": [{"address": 0x1000, "size": 1}],
        }
    )
    CORE.add_job(
        entry.coroutine_fun,
        action,
        ID("daq_action", is_declaration=True, type=entry.type_id),
        cg.TemplateArguments(),
        [],
    )
    CORE.flush_tasks()
    generated = "\n".join(str(statement) for statement in CORE.main_statements)
    assert (
        f"daq_action->set_{key}([]() -> uint32_t {{\n    return 65536;\n}});"
        in generated
    )

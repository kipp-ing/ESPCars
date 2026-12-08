"""S3 acceptance checks over production schema, codegen and the TX call site."""

from pathlib import Path
import re

import pytest

from esphome import automation, codegen as cg, config_validation as cv
from esphome.core import CORE
import esphome.final_validate as fv

from .common import hub, setup_c6, validate

ROOT = Path(__file__).resolve().parents[2]


# Mutation: introduce an inject call anywhere outside CcpHub::send_.
def test_single_inject_choke_point() -> None:
    calls = []
    for path in (ROOT / "components/ccp").rglob("*"):
        if path.suffix not in (".cpp", ".h"):
            continue
        text = path.read_text()
        calls.extend(
            (path.name, match.start()) for match in re.finditer(r"\binject\s*\(", text)
        )
    source = (ROOT / "components/ccp/ccp.cpp").read_text()
    assert len(calls) == 1
    assert calls[0][0] == "ccp.cpp"
    assert (
        source.index("bool CcpHub::send_(")
        < calls[0][1]
        < source.index("void CcpHub::finish_(")
    )


# Mutation: emit USE_CCP_WRITE unconditionally, or omit either configured define.
@pytest.mark.parametrize("allow_write", [False, True])
def test_generated_write_define_requires_opt_in(set_core_config, allow_write) -> None:
    from esphome.components.ccp import to_code

    setup_c6(set_core_config)
    config = validate(hub(**({"allow_write": True} if allow_write else {})))
    CORE.register_variable(config["can_gateway_id"], cg.MockObj("diag_bus", "->"))
    CORE.component_ids.add(str(config["id"]))
    CORE.add_job(to_code, config)
    CORE.flush_tasks()
    defines = {define.name for define in CORE.defines}
    assert "USE_CAN_GATEWAY_OBSERVE" in defines
    assert ("USE_CCP_WRITE" in defines) == allow_write
    generated = "\n".join(str(statement) for statement in CORE.main_statements)
    assert (
        f"bms_ccp->set_allow_write({'true' if allow_write else 'false'});" in generated
    )


# Mutation: remove the duplicate-port rejection (a distinct second ID is essential).
def test_two_hubs_on_one_port_rejected_with_reason(set_core_config) -> None:
    from esphome.components.ccp import FINAL_VALIDATE_SCHEMA

    setup_c6(set_core_config)
    first = validate(hub())
    second = validate(hub(id="other_ccp"))
    token = fv.full_config.set({"ccp": [first, second]})
    try:
        with pytest.raises(cv.Invalid, match="already used by another CCP hub"):
            FINAL_VALIDATE_SCHEMA(first)
    finally:
        fv.full_config.reset(token)


# Mutation: raise the maximum expect length from 7 to 8, or lower it to 6.
def test_anchor_expect_seven_accepted_eight_rejected(set_core_config) -> None:
    setup_c6(set_core_config)
    assert (
        len(
            validate(hub(daq_anchor={"address": 0x1000, "expect": [1] * 7}))[
                "daq_anchor"
            ]["expect"]
        )
        == 7
    )
    with pytest.raises(cv.Invalid, match="length|7"):
        validate(hub(daq_anchor={"address": 0x1000, "expect": [1] * 8}))


# Mutation: widen/narrow the upload size, memory length, or samples limits.
@pytest.mark.parametrize(
    ("name", "key", "valid", "invalid", "extra"),
    [
        ("upload", "size", [1, 5], [0, 6], {}),
        ("short_upload", "size", [1, 5], [0, 6], {"ext": 0, "address": 0x1000}),
        (
            "read_memory",
            "length",
            [1, 65535],
            [0, 65536],
            {"ext": 0, "address": 0x1000},
        ),
        (
            "daq_read",
            "samples",
            [1, 65535],
            [0, 65536],
            {"fields": [{"size": 1, "address": 0x1000}]},
        ),
    ],
)
def test_action_numeric_boundaries(
    set_core_config, name, key, valid, invalid, extra
) -> None:
    setup_c6(set_core_config)
    schema = automation.ACTION_REGISTRY[f"ccp.{name}"].schema
    for value in valid:
        assert schema({"id": "bms_ccp", key: value, **extra})[key] == value
    for value in invalid:
        with pytest.raises(cv.Invalid, match="at least|at most"):
            schema({"id": "bms_ccp", key: value, **extra})


# Mutation: lower the 2048-ID limit, reject zero timeout, or change station width.
def test_hub_validation_edges(set_core_config) -> None:
    setup_c6(set_core_config)
    assert len(validate(hub(daq_ids=list(range(2048))))["daq_ids"]) == 2048
    assert (
        validate(hub(response_timeout="0ms"))["response_timeout"].total_milliseconds
        == 0
    )
    for value in (0, 65535):
        assert validate(hub(station_address=value))["station_address"] == value
    for value in (-1, 65536):
        with pytest.raises(cv.Invalid):
            validate(hub(station_address=value))


# Mutation: remove daq_read's defaults or change any action bound not exercised above.
def test_daq_action_defaults_and_layout_edges(set_core_config) -> None:
    setup_c6(set_core_config)
    schema = automation.ACTION_REGISTRY["ccp.daq_read"].schema
    config = schema({"id": "bms_ccp", "fields": [{"address": 0x1000, "size": 7}]})
    for key, value in {
        "dto_id": 0x702,
        "samples": 30,
        "collect_timeout": 5000,
        "prescaler": 10,
        "list": 0,
        "event": 0,
        "require_anchor": True,
    }.items():
        assert config[key] == value
    for dto_id in (-1, 0x800):
        with pytest.raises(cv.Invalid):
            schema(
                {
                    "id": "bms_ccp",
                    "dto_id": dto_id,
                    "fields": [{"address": 0x1000, "size": 1}],
                }
            )


# D9 (fixed in #182): CCP-V-10, an empty static write_memory data list is a config error.
# Mutation: drop the min=1 bound on write_memory data.
def test_empty_static_write_memory_rejected(set_core_config) -> None:
    from esphome.core import Lambda

    setup_c6(set_core_config)
    schema = automation.ACTION_REGISTRY["ccp.write_memory"].schema
    with pytest.raises(
        cv.Invalid, match="write_memory data must contain at least 1 byte"
    ) as err:
        schema({"id": "bms_ccp", "ext": 0, "address": 0x1000, "data": []})
    assert err.value.path == ["data"]
    for data in ([1], Lambda("return {};")):
        assert (
            schema({"id": "bms_ccp", "ext": 0, "address": 0x1000, "data": data})["data"]
            == data
        )

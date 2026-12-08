# CCP 2.1 single-frame master ESPHome codegen and automation registration.
"""CCP 2.1 single-frame master over a can_gateway observation port."""

from __future__ import annotations

from collections.abc import Callable
from typing import Any

from esphome import automation, core
import esphome.codegen as cg
from esphome.components.can_gateway import (
    CONF_LISTEN_ONLY,
    GatewayPort,
    find_port_config,
    walk_actions,
)
from esphome.components.const import CONF_BYTE_ORDER, CONF_ENABLED
import esphome.config_validation as cv
from esphome.const import (
    CONF_ADDRESS,
    CONF_DATA,
    CONF_EVENT,
    CONF_ID,
    CONF_LENGTH,
    CONF_ON_ERROR,
    CONF_ON_RESPONSE,
    CONF_SIZE,
)
import esphome.final_validate as fv
from esphome.types import ConfigType, TemplateArgsType

CODEOWNERS = ["@kipp-ing"]
DEPENDENCIES = ["can_gateway"]
DOMAIN = "ccp"
MULTI_CONF = True

ccp_ns = cg.esphome_ns.namespace("ccp")
CcpHub = ccp_ns.class_("CcpHub", cg.Component)
CcpConnectAction = ccp_ns.class_("CcpConnectAction", automation.Action)
CcpDisconnectAction = ccp_ns.class_("CcpDisconnectAction", automation.Action)
CcpGetVersionAction = ccp_ns.class_("CcpGetVersionAction", automation.Action)
CcpExchangeIdAction = ccp_ns.class_("CcpExchangeIdAction", automation.Action)
CcpSetMtaAction = ccp_ns.class_("CcpSetMtaAction", automation.Action)
CcpUploadAction = ccp_ns.class_("CcpUploadAction", automation.Action)
CcpShortUploadAction = ccp_ns.class_("CcpShortUploadAction", automation.Action)
CcpDownloadAction = ccp_ns.class_("CcpDownloadAction", automation.Action)
CcpSelectCalPageAction = ccp_ns.class_("CcpSelectCalPageAction", automation.Action)
CcpReadMemoryAction = ccp_ns.class_("CcpReadMemoryAction", automation.Action)
CcpWriteMemoryAction = ccp_ns.class_("CcpWriteMemoryAction", automation.Action)
CcpDaqAction = ccp_ns.class_("CcpDaqAction", automation.Action)
CcpDaqReadAction = ccp_ns.class_("CcpDaqReadAction", automation.Action)
CcpRawAction = ccp_ns.class_("CcpRawAction", automation.Action)
CcpSetEnabledAction = ccp_ns.class_("CcpSetEnabledAction", automation.Action)

CCP_ODT_PAYLOAD = 7
MAX_DEADLINE_TIMEOUT = 0x7FFFFFFF

CONF_CAN_GATEWAY_ID = "can_gateway_id"
CONF_COMMAND_ID = "command_id"
CONF_RESPONSE_ID = "response_id"
CONF_STATION_ADDRESS = "station_address"
CONF_RESPONSE_TIMEOUT = "response_timeout"
CONF_ALLOW_WRITE = "allow_write"
CONF_ON_CONNECTED = "on_connected"
CONF_ON_DAQ = "on_daq"
CONF_ON_DAQ_READ = "on_daq_read"
CONF_DAQ_ANCHOR = "daq_anchor"
CONF_END = "end"
CONF_MTA = "mta"
CONF_EXT = "ext"
CONF_EXPECT = "expect"
CONF_FIELDS = "fields"
CONF_LIST = "list"
CONF_DTO_ID = "dto_id"
CONF_DAQ_IDS = "daq_ids"
CONF_PRESCALER = "prescaler"
CONF_SAMPLES = "samples"
CONF_COLLECT_TIMEOUT = "collect_timeout"
CONF_REQUIRE_ANCHOR = "require_anchor"


def _can_id(value: Any) -> int:
    value = cv.hex_uint32_t(value)
    if value > 0x7FF:
        raise cv.Invalid("must be an 11-bit CAN identifier (0x000..0x7FF)")
    return value


def _byte_order(value: Any) -> str:
    return cv.one_of("little", "big", lower=True)(value)


def _response_timeout(value: Any) -> core.TimePeriodMilliseconds:
    value = cv.positive_time_period_milliseconds(value)
    if value.total_milliseconds > MAX_DEADLINE_TIMEOUT:
        raise cv.Invalid("response_timeout must be at most 2147483647 ms")
    return value


def _payload_bytes(limit: int) -> Callable[[Any], Any]:
    return cv.templatable(
        cv.All(
            cv.ensure_list(cv.hex_uint8_t),
            cv.Length(min=1, max=limit, msg=f"data must contain 1-{limit} bytes"),
        )
    )


DAQ_ANCHOR_SCHEMA = cv.Schema(
    {
        cv.Required(CONF_ADDRESS): cv.hex_uint32_t,
        cv.Optional(CONF_EXT, default=0): cv.hex_uint8_t,
        cv.Required(CONF_EXPECT): cv.All(
            cv.ensure_list(cv.hex_uint8_t), cv.Length(min=1, max=CCP_ODT_PAYLOAD)
        ),
    }
)


CONFIG_SCHEMA = cv.All(
    cv.only_on_esp32,
    cv.only_with_framework("esp-idf"),
    cv.Schema(
        {
            cv.Required(CONF_ID): cv.declare_id(CcpHub),
            cv.Required(CONF_CAN_GATEWAY_ID): cv.use_id(GatewayPort),
            cv.Optional(CONF_COMMAND_ID, default=0x700): _can_id,
            cv.Optional(CONF_RESPONSE_ID, default=0x701): _can_id,
            cv.Optional(CONF_DAQ_IDS, default=[]): cv.All(
                cv.ensure_list(_can_id), cv.Length(max=0x800)
            ),
            cv.Optional(CONF_STATION_ADDRESS, default=0x0001): cv.hex_uint16_t,
            cv.Optional(CONF_BYTE_ORDER, default="little"): _byte_order,
            cv.Optional(CONF_RESPONSE_TIMEOUT, default="100ms"): _response_timeout,
            cv.Optional(CONF_ALLOW_WRITE, default=False): cv.boolean,
            cv.Optional(CONF_DAQ_ANCHOR): DAQ_ANCHOR_SCHEMA,
            cv.Optional(CONF_ON_CONNECTED): automation.validate_automation(),
            cv.Optional(CONF_ON_RESPONSE): automation.validate_automation(),
            cv.Optional(CONF_ON_ERROR): automation.validate_automation(),
            cv.Optional(CONF_ON_DAQ): automation.validate_automation(),
            cv.Optional(CONF_ON_DAQ_READ): automation.validate_automation(),
        }
    ).extend(cv.COMPONENT_SCHEMA),
)


def _final_validate(config: ConfigType) -> ConfigType:
    """One CCP master owns a port, avoiding independent strict-response slots on it."""
    hubs = fv.full_config.get().get("ccp", [])
    this_id = str(config[CONF_ID])
    port = str(config[CONF_CAN_GATEWAY_ID])
    for hub in hubs:
        if str(hub[CONF_ID]) != this_id and str(hub[CONF_CAN_GATEWAY_ID]) == port:
            raise cv.Invalid(
                f"CCP hub port '{port}' is already used by another CCP hub"
            )
    port_config = find_port_config(fv.full_config.get(), config[CONF_CAN_GATEWAY_ID])
    if port_config is not None and port_config.get(CONF_LISTEN_ONLY):
        non_tx_actions = {"ccp.set_enabled"}
        tx_actions = tuple(
            name
            for name in automation.ACTION_REGISTRY
            if name.startswith("ccp.") and name not in non_tx_actions
        )
        for name, action in walk_actions(fv.full_config.get(), tx_actions):
            if action.get(CONF_ID) == config[CONF_ID]:
                raise cv.Invalid(
                    f"ccp {config[CONF_ID]} on port {port}: {name} transmits and could never "
                    "send on a listen_only port. Remove the action or use a port that is "
                    "meant to transmit."
                )
    return config


FINAL_VALIDATE_SCHEMA = _final_validate


def _register_receive_id(hub: cg.MockObj, hub_id: core.ID, can_id: int) -> None:
    """Emit one pre-setup registration per hub and CAN ID, whichever source names it."""
    registered = core.CORE.data.setdefault(DOMAIN, {}).setdefault(str(hub_id), set())
    if can_id in registered:
        return
    registered.add(can_id)
    cg.add(hub.register_receive_id(can_id))


async def to_code(config: ConfigType) -> None:
    port = await cg.get_variable(config[CONF_CAN_GATEWAY_ID])
    var = cg.new_Pvariable(config[CONF_ID], port)
    await cg.register_component(var, config)
    cg.add_define("USE_CAN_GATEWAY_OBSERVE")
    if config[CONF_ALLOW_WRITE]:
        cg.add_define("USE_CCP_WRITE")
    cg.add(var.set_command_id(config[CONF_COMMAND_ID]))
    cg.add(var.set_response_id(config[CONF_RESPONSE_ID]))
    # Gateway observation IDs freeze during setup; register in generated main first.
    for dto_id in (config[CONF_RESPONSE_ID], *config[CONF_DAQ_IDS]):
        _register_receive_id(var, config[CONF_ID], dto_id)
    cg.add(var.set_station_address(config[CONF_STATION_ADDRESS]))
    cg.add(
        var.set_byte_order(
            cg.RawExpression(
                "ccp::ByteOrder::LITTLE"
                if config[CONF_BYTE_ORDER] == "little"
                else "ccp::ByteOrder::BIG"
            )
        )
    )
    cg.add(var.set_response_timeout(config[CONF_RESPONSE_TIMEOUT].total_milliseconds))
    cg.add(var.set_allow_write(config[CONF_ALLOW_WRITE]))
    if CONF_DAQ_ANCHOR in config:
        anchor = config[CONF_DAQ_ANCHOR]
        cg.add(
            var.set_daq_anchor(
                anchor[CONF_EXT], anchor[CONF_ADDRESS], anchor[CONF_EXPECT]
            )
        )
    for conf in config.get(CONF_ON_CONNECTED, []):
        await automation.build_callback_automation(
            var, "add_on_connected_callback", [], conf
        )
    for conf in config.get(CONF_ON_RESPONSE, []):
        await automation.build_callback_automation(
            var,
            "add_on_response_callback",
            [
                (cg.uint8, "command"),
                (cg.uint8, "return_code"),
                (cg.std_vector.template(cg.uint8), "data"),
            ],
            conf,
        )
    for conf in config.get(CONF_ON_ERROR, []):
        await automation.build_callback_automation(
            var,
            "add_on_error_callback",
            [(cg.uint8, "command"), (cg.uint8, "return_code")],
            conf,
        )
    for conf in config.get(CONF_ON_DAQ, []):
        await automation.build_callback_automation(
            var,
            "add_on_daq_callback",
            [(cg.uint8, "pid"), (cg.std_vector.template(cg.uint8), "data")],
            conf,
        )
    for conf in config.get(CONF_ON_DAQ_READ, []):
        await automation.build_callback_automation(
            var,
            "add_on_daq_read_callback",
            [
                (cg.bool_, "ok"),
                (cg.uint16, "anchor_ok"),
                (cg.uint16, "frames_seen"),
                (cg.std_vector.template(cg.std_vector.template(cg.uint8)), "values"),
            ],
            conf,
        )


_HUB = {cv.Required(CONF_ID): cv.use_id(CcpHub)}
_WRITE_BYTES = cv.templatable(
    cv.All(
        cv.ensure_list(cv.hex_uint8_t),
        cv.Length(min=1, msg="ccp.write_memory data must contain at least 1 byte"),
    )
)


def _U8(default: Any = None) -> Callable[[Any], Any]:
    return cv.templatable(cv.int_range(min=0, max=0xFF))


def _U16() -> Callable[[Any], Any]:
    return cv.templatable(cv.int_range(min=0, max=0xFFFF))


def _U32() -> Callable[[Any], Any]:
    return cv.templatable(cv.int_range(min=0, max=0xFFFFFFFF))


DAQ_FIELD_SCHEMA = cv.Schema(
    {
        cv.Required(CONF_ADDRESS): cv.hex_uint32_t,
        cv.Optional(CONF_EXT, default=0): cv.hex_uint8_t,
        cv.Required(CONF_SIZE): cv.int_range(min=1, max=CCP_ODT_PAYLOAD),
    }
)


def _daq_fields_fit(fields: list[ConfigType]) -> list[ConfigType]:
    total = sum(field[CONF_SIZE] for field in fields)
    if total > CCP_ODT_PAYLOAD:
        raise cv.Invalid(
            f"ccp.daq_read fields total {total} bytes; one ODT carries {CCP_ODT_PAYLOAD}"
        )
    return fields


DAQ_READ_SCHEMA = cv.Schema(
    {
        **_HUB,
        cv.Required(CONF_FIELDS): cv.All(
            cv.ensure_list(DAQ_FIELD_SCHEMA), cv.Length(min=1), _daq_fields_fit
        ),
        cv.Optional(CONF_LIST, default=0): _U8(),
        cv.Optional(CONF_DTO_ID, default=0x702): cv.templatable(_can_id),
        cv.Optional(CONF_EVENT, default=0): _U8(),
        cv.Optional(CONF_PRESCALER, default=10): _U16(),
        cv.Optional(CONF_SAMPLES, default=30): cv.templatable(
            cv.int_range(min=1, max=0xFFFF)
        ),
        cv.Optional(CONF_COLLECT_TIMEOUT, default=5000): cv.templatable(
            cv.int_range(min=1, max=MAX_DEADLINE_TIMEOUT)
        ),
        cv.Optional(CONF_REQUIRE_ANCHOR, default=True): cv.templatable(cv.boolean),
    }
)


async def _action(
    config: ConfigType,
    action_id: core.ID,
    template_arg: cg.TemplateArguments,
    cls: cg.MockObjClass,
) -> cg.MockObj:
    var = cg.new_Pvariable(action_id, template_arg)
    await cg.register_parented(var, config[CONF_ID])
    return var


@automation.register_action(
    "ccp.connect", CcpConnectAction, cv.Schema(_HUB), synchronous=True
)
async def ccp_connect(
    config: ConfigType,
    action_id: core.ID,
    template_arg: cg.TemplateArguments,
    args: TemplateArgsType,
) -> cg.MockObj:
    return await _action(config, action_id, template_arg, CcpConnectAction)


@automation.register_action(
    "ccp.disconnect",
    CcpDisconnectAction,
    cv.Schema(
        {**_HUB, cv.Optional(CONF_END, default=False): cv.templatable(cv.boolean)}
    ),
    synchronous=True,
)
async def ccp_disconnect(
    config: ConfigType,
    action_id: core.ID,
    template_arg: cg.TemplateArguments,
    args: TemplateArgsType,
) -> cg.MockObj:
    var = await _action(config, action_id, template_arg, CcpDisconnectAction)
    cg.add(var.set_end(await cg.templatable(config[CONF_END], args, bool)))
    return var


@automation.register_action(
    "ccp.get_version", CcpGetVersionAction, cv.Schema(_HUB), synchronous=True
)
async def ccp_version(
    config: ConfigType,
    action_id: core.ID,
    template_arg: cg.TemplateArguments,
    args: TemplateArgsType,
) -> cg.MockObj:
    return await _action(config, action_id, template_arg, CcpGetVersionAction)


@automation.register_action(
    "ccp.exchange_id", CcpExchangeIdAction, cv.Schema(_HUB), synchronous=True
)
async def ccp_exchange_id(
    config: ConfigType,
    action_id: core.ID,
    template_arg: cg.TemplateArguments,
    args: TemplateArgsType,
) -> cg.MockObj:
    return await _action(config, action_id, template_arg, CcpExchangeIdAction)


@automation.register_action(
    "ccp.set_mta",
    CcpSetMtaAction,
    cv.Schema(
        {
            **_HUB,
            cv.Optional(CONF_MTA, default=0): _U8(),
            cv.Required(CONF_EXT): _U8(),
            cv.Required(CONF_ADDRESS): _U32(),
        }
    ),
    synchronous=True,
)
async def ccp_set_mta(
    config: ConfigType,
    action_id: core.ID,
    template_arg: cg.TemplateArguments,
    args: TemplateArgsType,
) -> cg.MockObj:
    var = await _action(config, action_id, template_arg, CcpSetMtaAction)
    cg.add(var.set_mta(await cg.templatable(config[CONF_MTA], args, cg.uint8)))
    cg.add(var.set_ext(await cg.templatable(config[CONF_EXT], args, cg.uint8)))
    cg.add(var.set_address(await cg.templatable(config[CONF_ADDRESS], args, cg.uint32)))
    return var


@automation.register_action(
    "ccp.upload",
    CcpUploadAction,
    cv.Schema(
        {**_HUB, cv.Required(CONF_SIZE): cv.templatable(cv.int_range(min=1, max=5))}
    ),
    synchronous=True,
)
async def ccp_upload(
    config: ConfigType,
    action_id: core.ID,
    template_arg: cg.TemplateArguments,
    args: TemplateArgsType,
) -> cg.MockObj:
    var = await _action(config, action_id, template_arg, CcpUploadAction)
    # Wide lambda type: the runtime range check sees 261, not 261 narrowed to 5.
    cg.add(var.set_size(await cg.templatable(config[CONF_SIZE], args, cg.uint32)))
    return var


@automation.register_action(
    "ccp.short_upload",
    CcpShortUploadAction,
    cv.Schema(
        {
            **_HUB,
            cv.Required(CONF_SIZE): cv.templatable(cv.int_range(min=1, max=5)),
            cv.Required(CONF_EXT): _U8(),
            cv.Required(CONF_ADDRESS): _U32(),
        }
    ),
    synchronous=True,
)
async def ccp_short_upload(
    config: ConfigType,
    action_id: core.ID,
    template_arg: cg.TemplateArguments,
    args: TemplateArgsType,
) -> cg.MockObj:
    var = await _action(config, action_id, template_arg, CcpShortUploadAction)
    cg.add(var.set_size(await cg.templatable(config[CONF_SIZE], args, cg.uint32)))
    cg.add(var.set_ext(await cg.templatable(config[CONF_EXT], args, cg.uint8)))
    cg.add(var.set_address(await cg.templatable(config[CONF_ADDRESS], args, cg.uint32)))
    return var


async def _data_action(
    config: ConfigType,
    action_id: core.ID,
    template_arg: cg.TemplateArguments,
    args: TemplateArgsType,
    cls: cg.MockObjClass,
) -> cg.MockObj:
    var = await _action(config, action_id, template_arg, cls)
    if cg.is_template(config[CONF_DATA]):
        cg.add(
            var.set_data_template(
                await cg.templatable(
                    config[CONF_DATA], args, cg.std_vector.template(cg.uint8)
                )
            )
        )
    else:
        cg.add(var.set_data_static(config[CONF_DATA]))
    return var


@automation.register_action(
    "ccp.download",
    CcpDownloadAction,
    cv.Schema({**_HUB, cv.Required(CONF_DATA): _payload_bytes(5)}),
    synchronous=True,
)
async def ccp_download(
    config: ConfigType,
    action_id: core.ID,
    template_arg: cg.TemplateArguments,
    args: TemplateArgsType,
) -> cg.MockObj:
    return await _data_action(config, action_id, template_arg, args, CcpDownloadAction)


@automation.register_action(
    "ccp.select_cal_page", CcpSelectCalPageAction, cv.Schema(_HUB), synchronous=True
)
async def ccp_select_page(
    config: ConfigType,
    action_id: core.ID,
    template_arg: cg.TemplateArguments,
    args: TemplateArgsType,
) -> cg.MockObj:
    return await _action(config, action_id, template_arg, CcpSelectCalPageAction)


@automation.register_action(
    "ccp.read_memory",
    CcpReadMemoryAction,
    cv.Schema(
        {
            **_HUB,
            cv.Required(CONF_EXT): _U8(),
            cv.Required(CONF_ADDRESS): _U32(),
            cv.Required(CONF_LENGTH): cv.templatable(cv.int_range(min=1, max=0xFFFF)),
        }
    ),
    synchronous=True,
)
async def ccp_read_memory(
    config: ConfigType,
    action_id: core.ID,
    template_arg: cg.TemplateArguments,
    args: TemplateArgsType,
) -> cg.MockObj:
    var = await _action(config, action_id, template_arg, CcpReadMemoryAction)
    cg.add(var.set_ext(await cg.templatable(config[CONF_EXT], args, cg.uint8)))
    cg.add(var.set_address(await cg.templatable(config[CONF_ADDRESS], args, cg.uint32)))
    cg.add(var.set_length(await cg.templatable(config[CONF_LENGTH], args, cg.uint32)))
    return var


@automation.register_action(
    "ccp.write_memory",
    CcpWriteMemoryAction,
    cv.Schema(
        {
            **_HUB,
            cv.Required(CONF_EXT): _U8(),
            cv.Required(CONF_ADDRESS): _U32(),
            cv.Required(CONF_DATA): _WRITE_BYTES,
        }
    ),
    synchronous=True,
)
async def ccp_write_memory(
    config: ConfigType,
    action_id: core.ID,
    template_arg: cg.TemplateArguments,
    args: TemplateArgsType,
) -> cg.MockObj:
    var = await _data_action(
        config, action_id, template_arg, args, CcpWriteMemoryAction
    )
    cg.add(var.set_ext(await cg.templatable(config[CONF_EXT], args, cg.uint8)))
    cg.add(var.set_address(await cg.templatable(config[CONF_ADDRESS], args, cg.uint32)))
    return var


@automation.register_action(
    "ccp.start_daq", CcpDaqAction, cv.Schema(_HUB), synchronous=True
)
async def ccp_start_daq(
    config: ConfigType,
    action_id: core.ID,
    template_arg: cg.TemplateArguments,
    args: TemplateArgsType,
) -> cg.MockObj:
    var = await _action(config, action_id, template_arg, CcpDaqAction)
    cg.add(var.set_start(await cg.templatable(True, args, bool)))
    return var


@automation.register_action(
    "ccp.stop_daq", CcpDaqAction, cv.Schema(_HUB), synchronous=True
)
async def ccp_stop_daq(
    config: ConfigType,
    action_id: core.ID,
    template_arg: cg.TemplateArguments,
    args: TemplateArgsType,
) -> cg.MockObj:
    var = await _action(config, action_id, template_arg, CcpDaqAction)
    cg.add(var.set_start(await cg.templatable(False, args, bool)))
    return var


@automation.register_action(
    "ccp.daq_read", CcpDaqReadAction, DAQ_READ_SCHEMA, synchronous=True
)
async def ccp_daq_read(
    config: ConfigType,
    action_id: core.ID,
    template_arg: cg.TemplateArguments,
    args: TemplateArgsType,
) -> cg.MockObj:
    var = await _action(config, action_id, template_arg, CcpDaqReadAction)
    if not cg.is_template(config[CONF_DTO_ID]):
        parent = await cg.get_variable(config[CONF_ID])
        _register_receive_id(parent, config[CONF_ID], config[CONF_DTO_ID])
    for field in config[CONF_FIELDS]:
        cg.add(var.add_field(field[CONF_SIZE], field[CONF_EXT], field[CONF_ADDRESS]))
    cg.add(var.set_list(await cg.templatable(config[CONF_LIST], args, cg.uint32)))
    cg.add(var.set_dto_id(await cg.templatable(config[CONF_DTO_ID], args, cg.uint32)))
    cg.add(var.set_event(await cg.templatable(config[CONF_EVENT], args, cg.uint32)))
    cg.add(
        var.set_prescaler(await cg.templatable(config[CONF_PRESCALER], args, cg.uint32))
    )
    cg.add(var.set_samples(await cg.templatable(config[CONF_SAMPLES], args, cg.uint32)))
    cg.add(
        var.set_collect_timeout(
            await cg.templatable(config[CONF_COLLECT_TIMEOUT], args, cg.uint32)
        )
    )
    cg.add(
        var.set_require_anchor(
            await cg.templatable(config[CONF_REQUIRE_ANCHOR], args, bool)
        )
    )
    return var


@automation.register_action(
    "ccp.raw",
    CcpRawAction,
    cv.Schema({**_HUB, cv.Required(CONF_DATA): _payload_bytes(8)}),
    synchronous=True,
)
async def ccp_raw(
    config: ConfigType,
    action_id: core.ID,
    template_arg: cg.TemplateArguments,
    args: TemplateArgsType,
) -> cg.MockObj:
    return await _data_action(config, action_id, template_arg, args, CcpRawAction)


@automation.register_action(
    "ccp.set_enabled",
    CcpSetEnabledAction,
    cv.Schema({**_HUB, cv.Required(CONF_ENABLED): cv.templatable(cv.boolean)}),
    synchronous=True,
)
async def ccp_enabled(
    config: ConfigType,
    action_id: core.ID,
    template_arg: cg.TemplateArguments,
    args: TemplateArgsType,
) -> cg.MockObj:
    var = await _action(config, action_id, template_arg, CcpSetEnabledAction)
    cg.add(var.set_enabled(await cg.templatable(config[CONF_ENABLED], args, bool)))
    return var

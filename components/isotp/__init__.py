"""ISO 15765-2 (ISO-TP) transport, layered on a can_gateway port.

Validation rules referenced as V1-V10 and V14 are ITP-V<n> in docs/isotp-spec.md section 7 (V2 and
V7 are unassigned); the numbering is kept stable so test names and error messages stay traceable.
"""

from __future__ import annotations

from collections.abc import Callable
import logging
import re
from typing import Any

from esphome import automation, core
import esphome.codegen as cg
from esphome.components import psram
from esphome.components.can_gateway import (
    CONF_LISTEN_ONLY,
    CONF_OBSERVE_QUEUE_DEPTH,
    GatewayPort,
    find_port_config,
    request_health_listener,
    walk_action_paths,
)
import esphome.config_validation as cv
from esphome.const import (
    CONF_BUILD_FLAGS,
    CONF_DATA,
    CONF_ESPHOME,
    CONF_ID,
    CONF_ON_ERROR,
    CONF_ON_MESSAGE,
    CONF_PLATFORMIO_OPTIONS,
    CONF_SOURCE,
    CONF_TARGET,
    CONF_THEN,
)
import esphome.final_validate as fv
from esphome.types import ConfigType, TemplateArgsType

_LOGGER = logging.getLogger(__name__)

CODEOWNERS = ["@swifty99"]
DEPENDENCIES = ["can_gateway"]
DOMAIN = "isotp"
MULTI_CONF = True

isotp_ns = cg.esphome_ns.namespace("isotp")
IsoTpProtocol = isotp_ns.class_("IsoTpProtocol", cg.Component)
MessageView = isotp_ns.struct("MessageView")
IsoTpError = isotp_ns.enum("IsoTpError", is_class=True)
SendAction = isotp_ns.class_("SendAction", automation.Action)

CONF_PORT_ID = "port_id"
CONF_USE_EXTENDED_ID = "use_extended_id"
CONF_ADDRESSING = "addressing"
CONF_TX_ID = "tx_id"
CONF_RX_ID = "rx_id"
CONF_TARGET_ADDRESS = "target_address"
CONF_SOURCE_ADDRESS = "source_address"
CONF_MAX_MESSAGE_SIZE = "max_message_size"
CONF_BLOCK_SIZE = "block_size"
CONF_ST_MIN = "st_min"
CONF_PADDING = "padding"
CONF_MAX_WAIT_FRAMES = "max_wait_frames"
CONF_N_BS_TIMEOUT = "n_bs_timeout"
CONF_N_CR_TIMEOUT = "n_cr_timeout"
CONF_TX_STALL_TIMEOUT = "tx_stall_timeout"

ADDRESSING_NORMAL = "normal"
ADDRESSING_NORMAL_FIXED = "normal_fixed"
ADDRESSING_EXTENDED = "extended"
ADDRESSING_MODES = [ADDRESSING_NORMAL, ADDRESSING_NORMAL_FIXED, ADDRESSING_EXTENDED]

STANDARD_ID_MAX = 0x7FF
EXTENDED_ID_MAX = 0x1FFFFFFF

# ISO 15765-2 caps a classic-CAN message at the 12-bit FirstFrame length field. Longer messages
# need the 2016 escape sequence, which is deferred (V4).
MAX_MESSAGE_SIZE_LIMIT = 4095
MIN_MESSAGE_SIZE = 8

# A granted block arrives as one burst well inside a loop period, and every instance on the port
# can receive one in the same pass, so the port's ring has to hold the sum of their blocks with
# room to spare for whatever else that port carries (V5).
BLOCK_SIZE_RING_MARGIN = 4

# can_gateway's ceiling for a port's 'observe_queue_depth' (its cv.int_range max).
OBSERVE_QUEUE_DEPTH_MAX = 128

# Normal-fixed addressing builds 29-bit identifiers as 0x18DA<target><source> (ISO 15765-2).
NORMAL_FIXED_BASE = 0x18DA0000


def _validate_timeout(key: str) -> Callable[[Any], core.TimePeriodMilliseconds]:
    """V14: a nonzero timeout that fits the uint32_t C++ setter.

    0 ms expires in the loop pass that starts the timer, so every transfer that waits on it fails,
    or works only by accident of when frames are drained. cv.All keeps the base validator visible
    to the language-schema dump.
    """

    def check(period: core.TimePeriodMilliseconds) -> core.TimePeriodMilliseconds:
        if period.total_milliseconds < 1:
            raise cv.Invalid(
                f"'{key}' must be at least 1ms (it is {period}): a 0 ms timeout expires in the "
                "loop pass that starts it, so the transfers it guards fail"
            )
        if period.total_milliseconds > 2**32 - 1:
            raise cv.Invalid(f"'{key}' must be at most {2**32 - 1}ms (it is {period})")
        return period

    return cv.All(cv.positive_time_period_milliseconds, check)


def _encode_st_min(period: core.TimePeriodMicroseconds) -> int:
    """Encode an STmin duration into its raw ISO byte (V10).

    0x00-0x7F are whole milliseconds. 0xF1-0xF9 are 100-900 microseconds. Nothing else is
    expressible, and reserved encodings are never emitted.
    """
    microseconds = period.total_microseconds
    if microseconds % 1000 == 0 and microseconds // 1000 <= 0x7F:
        return microseconds // 1000
    if 100 <= microseconds <= 900 and microseconds % 100 == 0:
        return 0xF0 + microseconds // 100
    raise cv.Invalid(
        f"st_min must be a whole number of milliseconds up to 127ms, or 100-900us in 100us "
        f"steps; got {microseconds}us"
    )


_validate_st_min = cv.All(cv.positive_time_period_microseconds, _encode_st_min)


def _validate_addressing(config: ConfigType) -> ConfigType:
    """Enforce that the identifier keys match the addressing mode (V3, V9)."""
    mode = config[CONF_ADDRESSING]
    raw_keys = [CONF_TX_ID, CONF_RX_ID]
    fixed_keys = [CONF_SOURCE, CONF_TARGET]

    if mode == ADDRESSING_NORMAL_FIXED:
        for key in raw_keys:
            if key in config:
                raise cv.Invalid(
                    f"'{key}' is not used with addressing '{mode}'; the identifiers are derived "
                    f"from '{CONF_SOURCE}' and '{CONF_TARGET}'",
                    path=[key],
                )
        for key in fixed_keys:
            if key not in config:
                raise cv.Invalid(
                    f"'{key}' is required with addressing '{mode}'", path=[key]
                )
        source = config[CONF_SOURCE]
        target = config[CONF_TARGET]
        config[CONF_TX_ID] = NORMAL_FIXED_BASE | (target << 8) | source
        config[CONF_RX_ID] = NORMAL_FIXED_BASE | (source << 8) | target
        config[CONF_USE_EXTENDED_ID] = True
    else:
        for key in fixed_keys:
            if key in config:
                raise cv.Invalid(
                    f"'{key}' is only used with addressing '{ADDRESSING_NORMAL_FIXED}'",
                    path=[key],
                )
        for key in raw_keys:
            if key not in config:
                raise cv.Invalid(
                    f"'{key}' is required with addressing '{mode}'", path=[key]
                )
        extended = config[CONF_USE_EXTENDED_ID]
        limit = EXTENDED_ID_MAX if extended else STANDARD_ID_MAX
        for key in raw_keys:
            if config[key] > limit:
                raise cv.Invalid(
                    f"'{key}' 0x{config[key]:X} does not fit a "
                    f"{'29' if extended else '11'}-bit identifier",
                    path=[key],
                )

    for key in (CONF_TARGET_ADDRESS, CONF_SOURCE_ADDRESS):
        if mode == ADDRESSING_EXTENDED and key not in config:
            raise cv.Invalid(
                f"'{key}' is required with addressing '{mode}'",
                path=[key],
            )
        if mode != ADDRESSING_EXTENDED and key in config:
            raise cv.Invalid(
                f"'{key}' is only used with addressing '{ADDRESSING_EXTENDED}'",
                path=[key],
            )

    # V1: an instance that talks to itself would reassemble its own requests.
    if config[CONF_TX_ID] == config[CONF_RX_ID]:
        raise cv.Invalid(
            f"'{CONF_TX_ID}' and '{CONF_RX_ID}' must differ (both are 0x{config[CONF_TX_ID]:X})"
        )
    return config


def _warn_deferred_on_message(config: ConfigType) -> ConfigType:
    for trigger in config.get(CONF_ON_MESSAGE, []):
        actions = trigger[CONF_THEN]
        if automation.has_non_synchronous_actions(actions):
            _LOGGER.warning(
                "isotp %s: on_message contains a deferred action. "
                "x.data is valid only until the automation first returns. "
                "Copy what you need into a script parameter or global before deferring.",
                config[CONF_ID],
            )
    return config


CONFIG_SCHEMA = cv.All(
    cv.only_on_esp32,
    cv.only_with_framework("esp-idf"),
    cv.Schema(
        {
            cv.GenerateID(): cv.declare_id(IsoTpProtocol),
            cv.Required(CONF_PORT_ID): cv.use_id(GatewayPort),
            cv.Optional(CONF_ADDRESSING, default=ADDRESSING_NORMAL): cv.one_of(
                *ADDRESSING_MODES, lower=True
            ),
            cv.Optional(CONF_TX_ID): cv.int_range(min=0, max=EXTENDED_ID_MAX),
            cv.Optional(CONF_RX_ID): cv.int_range(min=0, max=EXTENDED_ID_MAX),
            cv.Optional(CONF_USE_EXTENDED_ID, default=False): cv.boolean,
            cv.Optional(CONF_SOURCE): cv.hex_uint8_t,
            cv.Optional(CONF_TARGET): cv.hex_uint8_t,
            cv.Optional(CONF_TARGET_ADDRESS): cv.hex_uint8_t,
            cv.Optional(CONF_SOURCE_ADDRESS): cv.hex_uint8_t,
            cv.Optional(CONF_MAX_MESSAGE_SIZE, default=256): cv.int_range(
                min=MIN_MESSAGE_SIZE, max=MAX_MESSAGE_SIZE_LIMIT
            ),
            # V6: granting block size 0 would invite the peer to send every remaining frame back
            # to back, which is exactly the burst the ring cannot absorb.
            cv.Optional(CONF_BLOCK_SIZE, default=8): cv.int_range(min=1, max=255),
            cv.Optional(CONF_ST_MIN, default="0ms"): _validate_st_min,
            cv.Optional(CONF_PADDING): cv.hex_uint8_t,
            cv.Optional(CONF_MAX_WAIT_FRAMES, default=3): cv.int_range(min=0, max=255),
            cv.Optional(CONF_N_BS_TIMEOUT, default="1000ms"): _validate_timeout(
                CONF_N_BS_TIMEOUT
            ),
            cv.Optional(CONF_N_CR_TIMEOUT, default="1000ms"): _validate_timeout(
                CONF_N_CR_TIMEOUT
            ),
            cv.Optional(CONF_TX_STALL_TIMEOUT, default="1000ms"): _validate_timeout(
                CONF_TX_STALL_TIMEOUT
            ),
            cv.Optional(CONF_ON_MESSAGE): automation.validate_automation(),
            cv.Optional(CONF_ON_ERROR): automation.validate_automation(),
        }
    ).extend(cv.COMPONENT_SCHEMA),
    _validate_addressing,
    _warn_deferred_on_message,
)


def _payload_size(data: str | list[int]) -> int:
    return len(data.encode()) if isinstance(data, str) else len(data)


def _send_data(value: Any) -> str | list[int]:
    # A string is text even when it looks like a number: the byte list must not see it first.
    if not isinstance(value, str):
        value = cv.Any(cv.ensure_list(cv.hex_uint8_t), cv.string)(value)
    if not 1 <= _payload_size(value) <= MAX_MESSAGE_SIZE_LIMIT:
        raise cv.Invalid("data must contain 1-4095 bytes (strings are UTF-8)")
    return value


def _validate_send_actions(
    full_config: ConfigType, config: ConfigType, *, listen_only: bool
) -> None:
    """Actions have no final-validation hook; check their parent and static sizes here."""
    hub_id = config[CONF_ID]
    has_send = False
    for _name, action, path in walk_action_paths(full_config, ("isotp.send",)):
        if str(action.get(CONF_ID)) != str(hub_id):
            continue
        has_send = True
        data = action[CONF_DATA]
        if (
            not isinstance(data, core.Lambda)
            and _payload_size(data) > config[CONF_MAX_MESSAGE_SIZE]
        ):
            raise cv.Invalid(
                f"isotp.send data exceeds max_message_size limit "
                f"{config[CONF_MAX_MESSAGE_SIZE]} bytes for {hub_id}",
                path=[*path, CONF_DATA],
            )
    if listen_only and has_send:
        raise cv.Invalid(
            f"isotp {hub_id} on port {config[CONF_PORT_ID]}: "
            "isotp.send transmits and could never send on a listen_only port. "
            "Remove the action or use a port that is meant to transmit."
        )


def _final_validate(config: ConfigType) -> ConfigType:
    """V5: the port's observation ring must hold a whole granted block from every instance on it.

    A config error rather than a warning on purpose. The failure this prevents is silently
    dropped consecutive frames, which surfaces as intermittent N_Cr timeouts a long way from
    the cause.
    """
    full_config = fv.full_config.get()
    _validate_latency_endpoints(full_config)
    port = find_port_config(full_config, config[CONF_PORT_ID])
    _validate_send_actions(
        full_config,
        config,
        listen_only=port is not None and port.get(CONF_LISTEN_ONLY, False),
    )
    if port is None:
        # The port id resolved at schema time, so a miss here means an unexpected config shape
        # rather than a user error; leave it to can_gateway's own validation to report.
        return config
    depth = port[CONF_OBSERVE_QUEUE_DEPTH]
    # V5: every isotp instance on this port, in config order.
    sharing = [
        other
        for other in full_config.get(DOMAIN, [])
        if str(other.get(CONF_PORT_ID)) == str(config[CONF_PORT_ID])
    ]
    # Match by id, not identity: an equal copy of this config must not count twice.
    own = str(config.get(CONF_ID, ""))
    if not own or not any(str(other.get(CONF_ID)) == own for other in sharing):
        sharing.insert(0, config)
    required = sum(c[CONF_BLOCK_SIZE] for c in sharing) + BLOCK_SIZE_RING_MARGIN
    if depth < required:
        blocks = " + ".join(
            f"{c.get(CONF_ID, DOMAIN)} {c[CONF_BLOCK_SIZE]}" for c in sharing
        )
        fix = (
            f"Raise '{CONF_OBSERVE_QUEUE_DEPTH}' on the port, or lower '{CONF_BLOCK_SIZE}'."
            if required <= OBSERVE_QUEUE_DEPTH_MAX
            else f"'{CONF_OBSERVE_QUEUE_DEPTH}' cannot exceed {OBSERVE_QUEUE_DEPTH_MAX}, so lower "
            f"'{CONF_BLOCK_SIZE}' or split the instances across ports."
        )
        raise cv.Invalid(
            f"'{CONF_BLOCK_SIZE}' of the isotp instances on port {config[CONF_PORT_ID]} "
            f"({blocks}) plus {BLOCK_SIZE_RING_MARGIN} needs the port's "
            f"'{CONF_OBSERVE_QUEUE_DEPTH}' to be at least {required} (it is {depth}). Each "
            f"granted block arrives as one burst, and every instance can receive one in the "
            f"same loop pass, so a smaller ring drops consecutive frames and transfers fail "
            f"with an N_Cr timeout. {fix}",
            path=[CONF_BLOCK_SIZE],
        )
    return config


def _validate_latency_endpoints(full_config: ConfigType) -> None:
    if "linbus" not in full_config or "esp_timing" not in full_config:
        return
    esphome_config = full_config.get(CONF_ESPHOME, {})
    platformio_flags = esphome_config.get(CONF_PLATFORMIO_OPTIONS, {}).get(
        CONF_BUILD_FLAGS, []
    )
    if isinstance(platformio_flags, str):
        platformio_flags = [platformio_flags]
    flags = " ".join((*esphome_config.get(CONF_BUILD_FLAGS, []), *platformio_flags))
    if re.search(r"(?:^|\s)-D\s*ESPCARS_ISOTP_LATENCY_(?:RX|TX)(?=$|[\s=])", flags):
        raise cv.Invalid(
            "ISO-TP latency profiling conflicts with linbus: both use esp_timing endpoints 2 and 3. "
            "Remove linbus or the ESPCARS_ISOTP_LATENCY_RX/TX build flag."
        )


FINAL_VALIDATE_SCHEMA = _final_validate


async def to_code(config: ConfigType) -> None:
    # V8: can_gateway emits this only from its decode platforms, so an isotp-only config would
    # otherwise compile the observation path out and receive nothing at all, silently.
    cg.add_define("USE_CAN_GATEWAY_OBSERVE")
    if psram.is_guaranteed():
        cg.add_define("USE_ISOTP_PSRAM")

    # setup() registers for port health edges, so the loop may stay disabled between transfers.
    request_health_listener(str(config[CONF_PORT_ID]))
    port = await cg.get_variable(config[CONF_PORT_ID])
    var = cg.new_Pvariable(
        config[CONF_ID],
        port,
        config[CONF_TX_ID],
        config[CONF_RX_ID],
        config[CONF_USE_EXTENDED_ID],
    )
    # The instance's id, so every line it logs says which instance said it. The component is
    # MULTI_CONF, and an unnamed "transfer failed" cannot be attributed to an instance.
    cg.add(var.set_log_name(str(config[CONF_ID])))
    await cg.register_component(var, config)

    cg.add(var.set_max_message_size(config[CONF_MAX_MESSAGE_SIZE]))
    cg.add(var.set_block_size(config[CONF_BLOCK_SIZE]))
    cg.add(var.set_st_min_raw(config[CONF_ST_MIN]))
    cg.add(var.set_max_wait_frames(config[CONF_MAX_WAIT_FRAMES]))
    cg.add(var.set_n_bs_timeout(config[CONF_N_BS_TIMEOUT]))
    cg.add(var.set_n_cr_timeout(config[CONF_N_CR_TIMEOUT]))
    cg.add(var.set_tx_stall_timeout(config[CONF_TX_STALL_TIMEOUT]))
    if (padding := config.get(CONF_PADDING)) is not None:
        cg.add(var.set_padding(padding))
    if (target_address := config.get(CONF_TARGET_ADDRESS)) is not None:
        cg.add(var.set_address_extension(target_address))
        cg.add(var.set_receive_address(config[CONF_SOURCE_ADDRESS]))

    # Registration must land before App.setup(), which is where can_gateway freezes the
    # subscriber registry. Codegen statements run in main.cpp ahead of setup(), so this is safe.
    cg.add(
        port.subscribe_consumer(config[CONF_RX_ID], config[CONF_USE_EXTENDED_ID], var)
    )

    for conf in config.get(CONF_ON_MESSAGE, []):
        await automation.build_callback_automation(
            var, "add_on_message_callback", [(MessageView, "x")], conf
        )
    for conf in config.get(CONF_ON_ERROR, []):
        await automation.build_callback_automation(
            var, "add_on_error_callback", [(IsoTpError, "x")], conf
        )


SEND_ACTION_SCHEMA = cv.Schema(
    {
        cv.Required(CONF_ID): cv.use_id(IsoTpProtocol),
        cv.Required(CONF_DATA): cv.templatable(_send_data),
    }
)


@automation.register_action(
    "isotp.send", SendAction, SEND_ACTION_SCHEMA, synchronous=True
)
async def isotp_send_to_code(
    config: ConfigType,
    action_id: core.ID,
    template_arg: cg.TemplateArguments,
    args: TemplateArgsType,
) -> cg.MockObj:
    var = cg.new_Pvariable(action_id, template_arg)
    await cg.register_parented(var, config[CONF_ID])
    data = config[CONF_DATA]
    if isinstance(data, str):
        data = list(data.encode())
    if isinstance(data, core.Lambda):
        templ = await cg.templatable(data, args, cg.std_vector.template(cg.uint8))
        cg.add(var.set_data_template(templ))
    else:
        cg.add(var.set_data_static(data))
    return var

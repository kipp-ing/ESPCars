"""LIN Bus component for ESPHome."""

from collections.abc import Callable, Iterator
import logging
from typing import Any

from esphome import automation, final_validate as fv, pins
import esphome.codegen as cg
from esphome.components.esp32 import get_esp32_variant
from esphome.components.esp32.const import (
    VARIANT_ESP32,
    VARIANT_ESP32C61,
    VARIANT_ESP32P4,
    VARIANT_ESP32S3,
    VARIANT_ESP32S31,
)
import esphome.config_validation as cv
from esphome.const import (
    CONF_BAUD_RATE,
    CONF_CS_PIN,
    CONF_DATA,
    CONF_HARDWARE_UART,
    CONF_ID,
    CONF_INTERVAL,
    CONF_INVERTED,
    CONF_LENGTH,
    CONF_LOGGER,
    CONF_MODE,
    CONF_NUMBER,
    CONF_ON_ERROR,
    CONF_RX_PIN,
    CONF_TRIGGER_ID,
    CONF_TX_PIN,
)
from esphome.core import ID, TimePeriodMilliseconds
from esphome.schema_extractors import SCHEMA_EXTRACT, schema_extractor
from esphome.types import ConfigType, TemplateArgsType

CONF_UART = "uart"

DOMAIN = "linbus"
DEPENDENCIES = ["esp32"]
AUTO_LOAD = ["sensor", "binary_sensor"]
CODEOWNERS = ["@swifty99"]

_LOGGER = logging.getLogger(__name__)

# A board can carry more than one LIN segment (the CAN_LIN_ESP32 reference board
# has two), and each segment needs its own UART. Instances are independent: the
# C++ side keeps no per-process state, and to_code() emits nothing global.
# The practical ceiling is enforced by _final_validate below — every instance
# must own a distinct uart_port, so a chip cannot host more segments than it has
# spare UARTs.
MULTI_CONF = True

# Namespace
linbus_ns = cg.esphome_ns.namespace("linbus")
LinBusComponent = linbus_ns.class_("LinBusComponent", cg.Component)
LinFrameTrigger = linbus_ns.class_(
    "LinFrameTrigger",
    automation.Trigger.template(cg.std_vector.template(cg.uint8), cg.uint8),
)
LinErrorTrigger = linbus_ns.class_(
    "LinErrorTrigger", automation.Trigger.template(cg.std_string)
)
UpdateResponseAction = linbus_ns.class_("UpdateResponseAction", automation.Action)
RunSelfTestAction = linbus_ns.class_("RunSelfTestAction", automation.Action)

# Configuration constants
CONF_SCHEDULE = "schedule"
CONF_RESPONSES = "responses"
CONF_RX_IDS = "rx_ids"
CONF_LIN_ID = "lin_id"
CONF_CHECKSUM = "checksum"
CONF_SELF_TEST = "self_test"
CONF_ENABLE = "enable"
CONF_UART_PORT = "uart_port"
# In components.const from ESPHome 2026.12; local so that 2026.11 still imports.
CONF_ON_FRAME = "on_frame"  # NOLINT
CONF_LINBUS_ID = "linbus_id"
CONF_STATISTICS = "statistics"
CONF_LOG_INTERVAL = "log_interval"

# A LIN data frame carries 1..8 data bytes (LIN 2.1 §2.2.3). The `length` hint is that data
# length; the decoder finalizes the frame after length+1 bytes (payload + checksum). 0 is not a
# valid LIN frame and doubles as the C++ "unknown length" sentinel, so it is rejected here.
CHECKSUM_ENUM = {"classic": False, "enhanced": True}
RESPONSE_DEFAULT_CHECKSUM = "enhanced"

# Mode constants
MODE_COMMANDER = "commander"
MODE_RESPONDER = "responder"
MODE_LISTENER = "listener"

# Released YAML spellings remain aliases for one release cycle.
_DEPRECATED_MODES = {
    "master": MODE_COMMANDER,
    "slave": MODE_RESPONDER,  # NOLINT: released YAML alias, removed after one release cycle.
}
_MODE_ENUM = cv.enum(
    {MODE_COMMANDER: 0, MODE_RESPONDER: 1, MODE_LISTENER: 2}, lower=True
)


@schema_extractor("enum")
def _validate_mode(value: Any) -> str:
    if value is SCHEMA_EXTRACT:
        return _MODE_ENUM(SCHEMA_EXTRACT)
    value = cv.string(value).lower()
    if replacement := _DEPRECATED_MODES.get(value):
        _LOGGER.warning(
            "linbus mode: %s is deprecated; use mode: %s. "
            "The old spelling is supported for one release cycle.",
            value,
            replacement,
        )
        value = replacement
    # Only canonical values appear in validation errors and validated configs.
    return _MODE_ENUM(value)


# LIN 2.1 caps the bus at 20 kbit/s; 0 would divide-by-zero in the driver.
UARTPort = cg.global_ns.enum("uart_port_t")
UART_PORTS = ["UART_NUM_0", "UART_NUM_1", "UART_NUM_2"]
# Source: ESP-IDF v5.5.6 components/soc/<variant>/include/soc/soc_caps.h,
# the IDF this repo's configs pin. S31 is absent there; verified
# against cached IDF v6.1.1's esp32s31 header instead. SOC_UART_HP_NUM is 3 for
# ESP32/S3/C61, 5 for P4, 4 for S31, and 2 for S2/C2/C3/C5/C6/H2/H4/H21.
# Stock uart's IDF allocator checks SOC_UART_NUM in C++. LIN uses HP UARTs
# (arbitrary GPIO routing), so LP UARTs must not count toward UART2 availability.
# Keep this allowlist in sync with those per-variant SOC_UART_HP_NUM definitions.
_UART2_VARIANTS = {
    VARIANT_ESP32,
    VARIANT_ESP32C61,
    VARIANT_ESP32P4,
    VARIANT_ESP32S3,
    VARIANT_ESP32S31,
}


def _validate_uart_port(value: str) -> str:
    value = cv.one_of(*UART_PORTS, upper=True)(value)
    variant = get_esp32_variant()
    if value == "UART_NUM_2" and variant not in _UART2_VARIANTS:
        raise cv.Invalid(
            f"UART_NUM_2 is not available as an HP UART on {variant}; "
            "choose UART_NUM_0 or UART_NUM_1"
        )
    return value


def _check_interval_floor(period: TimePeriodMilliseconds) -> TimePeriodMilliseconds:
    # 0 ms is the "free slot" sentinel in the C++ scheduler, so an entry with interval: 0ms
    # would silently never be scheduled. Reject it here.
    if period.total_milliseconds < 1:
        raise cv.Invalid("interval must be at least 1ms")
    return period


# Validation schemas
SCHEDULE_SCHEMA = cv.Schema(
    {
        cv.Required(CONF_LIN_ID): cv.int_range(min=0, max=63),
        cv.Required(CONF_INTERVAL): cv.All(
            cv.positive_time_period_milliseconds, _check_interval_floor
        ),
        cv.Optional(CONF_LENGTH): cv.int_range(min=1, max=8),
    }
)

RESPONSE_SCHEMA = cv.Schema(
    {
        cv.Required(CONF_LIN_ID): cv.int_range(min=0, max=63),
        cv.Required(CONF_DATA): cv.All([cv.hex_uint8_t], cv.Length(min=0, max=8)),
        # Absent means RESPONSE_DEFAULT_CHECKSUM, applied in codegen, so a checksum
        # conflict can say that the response's value is the default.
        cv.Optional(CONF_CHECKSUM): cv.enum(CHECKSUM_ENUM, lower=True),
    }
)


def _validate_rx_id_entry(conf: ConfigType) -> ConfigType:
    # An rx_ids entry with neither length nor checksum would carry no information (V5).
    if CONF_LENGTH not in conf and CONF_CHECKSUM not in conf:
        raise cv.Invalid(
            "each rx_ids entry needs at least one of 'length' or 'checksum'"
        )
    return conf


# rx_ids: per-received-ID framing/checksum hints for IDs this node does NOT publish (sniffer /
# listener). checksum has no default here — absence means "let the decoder infer / fall back".
RX_ID_SCHEMA = cv.All(
    cv.Schema(
        {
            cv.Required(CONF_LIN_ID): cv.int_range(min=0, max=63),
            cv.Optional(CONF_LENGTH): cv.int_range(min=1, max=8),
            cv.Optional(CONF_CHECKSUM): cv.enum(CHECKSUM_ENUM, lower=True),
        }
    ),
    _validate_rx_id_entry,
)


def _no_duplicate_lin_ids(
    key: str,
) -> Callable[[list[ConfigType]], list[ConfigType]]:
    # Each table must contain at most one entry per lin_id (M9).
    def validator(value: list[ConfigType]) -> list[ConfigType]:
        seen = set()
        for item in value:
            lin_id = item[CONF_LIN_ID]
            if lin_id in seen:
                raise cv.Invalid(f"duplicate lin_id {lin_id} in {key}")
            seen.add(lin_id)
        return value

    return validator


def _validate_mode_config(config: ConfigType) -> ConfigType:
    mode = config.get(CONF_MODE, MODE_COMMANDER)
    if CONF_SCHEDULE in config and mode != MODE_COMMANDER:
        raise cv.Invalid("linbus schedule is only valid with mode: commander")
    if CONF_RESPONSES in config and mode == MODE_LISTENER:
        raise cv.Invalid("linbus responses are not valid with mode: listener")
    # The self-test drives the bus against its own looped-back frames, so it needs a commander.
    if config.get(CONF_SELF_TEST) and mode != MODE_COMMANDER:
        raise cv.Invalid("linbus self_test requires mode: commander")
    return config


def _validate_uart_pin(
    schema: Callable[[Any], ConfigType],
) -> Callable[[Any], ConfigType]:
    def validator(value: Any) -> ConfigType:
        if isinstance(value, dict) and any(
            key in value for key in pins.PIN_SCHEMA_REGISTRY if key != "esp32"
        ):
            raise cv.Invalid(
                "LIN TX/RX require internal ESP32 GPIO pins; expanders are not supported"
            )
        value = schema(value)
        if value[CONF_INVERTED]:
            raise cv.Invalid("LIN TX/RX pins do not support inverted: true")
        return value

    return validator


def _validate_lengths(config: ConfigType) -> ConfigType:
    lengths = {}
    for key in (CONF_SCHEDULE, CONF_RX_IDS, CONF_ON_FRAME):
        for item in config.get(key, []):
            if CONF_LENGTH not in item:
                continue
            lin_id, length = item[CONF_LIN_ID], item[CONF_LENGTH]
            if lin_id in lengths and lengths[lin_id] != length:
                raise cv.Invalid(f"conflicting length hints for LIN ID {lin_id}")
            lengths[lin_id] = length
    for response in config.get(CONF_RESPONSES, []):
        lin_id, data = response[CONF_LIN_ID], response[CONF_DATA]
        if data and lin_id in lengths and len(data) != lengths[lin_id]:
            raise cv.Invalid(
                f"response length for LIN ID {lin_id} conflicts with explicit length hint"
            )
    return config


def _validate_checksums(config: ConfigType) -> ConfigType:
    # Setup applies each response's checksum as the RX mode first, then the hints in
    # order, so the later of two different declarations would silently win: they must
    # agree. 0x3C/0x3D are exempt: the wire is always classic (calculate_checksum).
    declared = {}

    def declare(lin_id: int, checksum: str, statement: str, path: list) -> None:
        first = declared.setdefault(lin_id, (checksum, statement))
        if first[0] != checksum and lin_id not in (0x3C, 0x3D):
            raise cv.Invalid(
                f"conflicting checksum declarations for LIN ID {lin_id}: "
                f"{first[1]}, {statement}",
                path=path,
            )

    for index, item in enumerate(config.get(CONF_RESPONSES, [])):
        checksum = str(item.get(CONF_CHECKSUM, RESPONSE_DEFAULT_CHECKSUM))
        default = "" if CONF_CHECKSUM in item else " by default"
        statement = f"{CONF_RESPONSES}[{index}] declares {checksum}{default}"
        declare(item[CONF_LIN_ID], checksum, statement, [CONF_RESPONSES, index])
    for key in (CONF_RX_IDS, CONF_ON_FRAME):
        for index, item in enumerate(config.get(key, [])):
            if CONF_CHECKSUM in item:
                checksum = str(item[CONF_CHECKSUM])
                statement = f"{key}[{index}] declares {checksum}"
                declare(
                    item[CONF_LIN_ID], checksum, statement, [key, index, CONF_CHECKSUM]
                )
    return config


STATISTICS_SCHEMA = cv.Schema(
    {
        cv.Optional(CONF_LOG_INTERVAL, default="60s"): cv.Any(
            cv.positive_time_period_milliseconds,
            cv.All(
                cv.one_of("0", string=True),
                lambda _: TimePeriodMilliseconds(milliseconds=0),
            ),
        ),
    }
)


# Main configuration schema
CONFIG_SCHEMA = cv.All(
    cv.only_on_esp32,
    # LIN owns the ESP-IDF UART driver event queue and runs a dedicated FreeRTOS task.
    cv.only_with_framework("esp-idf"),
    cv.Schema(
        {
            cv.GenerateID(): cv.declare_id(LinBusComponent),
            cv.Required(CONF_TX_PIN): _validate_uart_pin(
                pins.internal_gpio_output_pin_schema
            ),
            cv.Required(CONF_RX_PIN): _validate_uart_pin(
                pins.internal_gpio_input_pin_schema
            ),
            cv.Optional(CONF_CS_PIN): pins.gpio_output_pin_schema,
            cv.Optional(CONF_BAUD_RATE, default=19200): cv.int_range(
                min=1000, max=20000
            ),
            cv.Optional(CONF_UART_PORT, default="UART_NUM_1"): _validate_uart_port,
            cv.Optional(CONF_MODE, default=MODE_COMMANDER): _validate_mode,
            cv.Optional(CONF_STATISTICS, default=dict): STATISTICS_SCHEMA,
            cv.Optional(CONF_SCHEDULE): cv.All(
                cv.ensure_list(SCHEDULE_SCHEMA),
                cv.Length(max=16),
                _no_duplicate_lin_ids(CONF_SCHEDULE),
            ),
            cv.Optional(CONF_RESPONSES): cv.All(
                cv.ensure_list(RESPONSE_SCHEMA),
                cv.Length(max=16),
                _no_duplicate_lin_ids(CONF_RESPONSES),
            ),
            cv.Optional(CONF_RX_IDS): cv.All(
                cv.ensure_list(RX_ID_SCHEMA),
                cv.Length(max=32),
                _no_duplicate_lin_ids(CONF_RX_IDS),
            ),
            cv.Optional(CONF_SELF_TEST, default=False): cv.boolean,
            cv.Optional(CONF_ON_FRAME): automation.validate_automation(
                {
                    cv.GenerateID(CONF_TRIGGER_ID): cv.declare_id(LinFrameTrigger),
                    cv.Required(CONF_LIN_ID): cv.int_range(min=0, max=63),
                    cv.Optional(CONF_LENGTH): cv.int_range(min=1, max=8),
                    cv.Optional(CONF_CHECKSUM): cv.enum(CHECKSUM_ENUM, lower=True),
                }
            ),
            cv.Optional(CONF_ON_ERROR): automation.validate_automation(
                {
                    cv.GenerateID(CONF_TRIGGER_ID): cv.declare_id(LinErrorTrigger),
                }
            ),
        }
    ).extend(cv.COMPONENT_SCHEMA),
    _validate_mode_config,
    _validate_lengths,
    _validate_checksums,
)


# Keys of a validated pin that describe how it is *driven* rather than which
# physical pin it is. Everything else is identity: the number, plus — for a pin
# on an I/O expander — the key naming that expander, so pin 3 of two different
# expanders never looks like a collision. CONF_ID must be in here: the pin
# schema generates a unique id per pin, and leaving it in identity would make
# every pin distinct and quietly disable this check entirely.
_PIN_ROLE_KEYS = frozenset(
    {
        CONF_ID,
        CONF_MODE,
        CONF_INVERTED,
        "ignore_pin_validation_error",
        "ignore_strapping_warning",
        "drive_strength",
    }
)


def _pin_identity(pin_conf: Any) -> tuple[tuple[str, str], ...] | None:
    """Hashable identity of a pin, or None if it carries no comparable number.

    Built by *subtraction* so an unknown future key counts as identity: a new
    esphome pin option can then only ever cause a false collision report, which
    is loud, never a missed one, which would be silent.
    """
    if not isinstance(pin_conf, dict) or CONF_NUMBER not in pin_conf:
        return None
    return tuple(
        sorted((str(k), str(v)) for k, v in pin_conf.items() if k not in _PIN_ROLE_KEYS)
    )


def _pin_identities(config: ConfigType) -> dict[tuple[tuple[str, str], ...], str]:
    """{pin identity: config key} for this instance's declared pins."""
    result = {}
    for key in (CONF_TX_PIN, CONF_RX_PIN, CONF_CS_PIN):
        if key not in config:
            continue
        identity = _pin_identity(config[key])
        if identity is not None:
            result[identity] = key
    return result


def _linbus_actions(
    node: Any, path: list[str | int], action_name: str
) -> Iterator[tuple[list[str | int], ConfigType]]:
    """Yield (path, config) of each named validated action, at any depth.

    Actions have no final-validate hook of their own, and the gate they need is the
    target instance's mode or configured response IDs, so each instance checks them.
    """
    if isinstance(node, dict):
        for key, value in node.items():
            if key == action_name and isinstance(value, dict):
                yield [*path, key], value
            yield from _linbus_actions(value, [*path, key], action_name)
    elif isinstance(node, list):
        for index, item in enumerate(node):
            yield from _linbus_actions(item, [*path, index], action_name)


def _final_validate(config: ConfigType) -> ConfigType:
    """Cross-instance checks for multi-segment boards.

    Two linbus instances that share a UART or a GPIO break *both* channels, and
    the symptom on the bench is indistinguishable from dead hardware — silence
    on a bus that looks correctly wired. Catch it at validation instead.

    Runs once per instance and compares that instance against every other, so a
    conflicting pair is reported from whichever side the user reads first; the
    message always names the other instance.
    """
    full_config = fv.full_config.get()
    logger = full_config.get(CONF_LOGGER) or {}
    hardware_uart = logger.get(CONF_HARDWARE_UART, "UART0")
    logger_port = None
    if (
        logger
        and logger.get(CONF_BAUD_RATE, 115200) > 0
        and hardware_uart in ("UART0", "UART1", "UART2")
    ):
        logger_port = int(hardware_uart[-1])
    port = int(config[CONF_UART_PORT][-1])
    if port == logger_port:
        raise cv.Invalid(
            f"uart_port {config[CONF_UART_PORT]} is already used by logger hardware_uart: {hardware_uart}",
            path=[CONF_UART_PORT],
        )

    # Stock IDFUARTComponent::setup() allocates sequential ports, skipping an
    # active hardware logger. Pins do not select the port on ESP-IDF. Mirror
    # that allocator (ESPHome 2026.12) rather than guessing from GPIO numbers.
    next_port = 0
    for uart in full_config.get(CONF_UART, []):
        if next_port == logger_port:
            next_port += 1
        if next_port == port:
            raise cv.Invalid(
                f"uart_port {config[CONF_UART_PORT]} is allocated to uart '{uart[CONF_ID]}'; each bus needs its own UART",
                path=[CONF_UART_PORT],
            )
        next_port += 1

    instances = full_config.get(DOMAIN) or []
    if not isinstance(instances, list):
        instances = [instances]

    my_id = config[CONF_ID]
    my_pins = _pin_identities(config)

    for other in instances:
        if other[CONF_ID] == my_id:
            continue

        if other[CONF_UART_PORT] == config[CONF_UART_PORT]:
            raise cv.Invalid(
                f"uart_port {config[CONF_UART_PORT]} is already used by linbus "
                f"'{other[CONF_ID]}'. Each LIN segment needs its own UART — "
                "sharing one silently breaks both.",
                path=[CONF_UART_PORT],
            )

        for identity, key in _pin_identities(other).items():
            if identity in my_pins:
                number = dict(identity).get(CONF_NUMBER, "?")
                raise cv.Invalid(
                    f"GPIO{number} is already used as {key} by linbus "
                    f"'{other[CONF_ID]}'.",
                    path=[my_pins[identity]],
                )

    # The self_test key is gated in _validate_mode_config; the action needs the
    # full config to find its target. Off commander it could only be a silent no-op.
    if config[CONF_MODE] != MODE_COMMANDER:
        for path, action in _linbus_actions(full_config, [], "linbus.run_self_test"):
            if action.get(CONF_ID) == my_id:
                # ROOT_CONFIG_PATH makes the path absolute, so the error lands on the action.
                raise cv.Invalid(
                    f"linbus.run_self_test targets linbus '{my_id}' in mode: "
                    f"{config[CONF_MODE]}; the self-test requires mode: commander",
                    path=[cv.ROOT_CONFIG_PATH, *path],
                )

    configured_ids = {item[CONF_LIN_ID] for item in config.get(CONF_RESPONSES, [])}
    for path, action in _linbus_actions(full_config, [], "linbus.update_response"):
        lin_id = action[CONF_LIN_ID]
        if (
            action.get(CONF_ID) == my_id
            and not cg.is_template(lin_id)
            and lin_id not in configured_ids
        ):
            raise cv.Invalid(
                f"linbus.update_response targets LIN ID {lin_id} on linbus '{my_id}': "
                "not configured under responses",
                path=[cv.ROOT_CONFIG_PATH, *path, CONF_LIN_ID],
            )

    return config


FINAL_VALIDATE_SCHEMA = _final_validate


async def to_code(config: ConfigType) -> None:
    """Generate C++ code for the LIN bus component."""
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)
    cg.add(
        var.set_stats_log_interval(
            config[CONF_STATISTICS][CONF_LOG_INTERVAL].total_milliseconds
        )
    )

    # Pin configuration
    tx_pin = await cg.gpio_pin_expression(config[CONF_TX_PIN])
    cg.add(var.set_tx_pin(tx_pin))

    rx_pin = await cg.gpio_pin_expression(config[CONF_RX_PIN])
    cg.add(var.set_rx_pin(rx_pin))

    if CONF_CS_PIN in config:
        cs_pin = await cg.gpio_pin_expression(config[CONF_CS_PIN])
        cg.add(var.set_cs_pin(cs_pin))

    # UART port and baud rate
    cg.add(var.set_uart_port(getattr(UARTPort, config[CONF_UART_PORT])))
    cg.add(var.set_baud_rate(config[CONF_BAUD_RATE]))

    # Mode
    cg.add(var.set_mode(config[CONF_MODE]))

    # Encode an optional checksum enum as the C++ tri-state: -1 undeclared, 0 classic, 1 enhanced.
    # cv.enum does NOT replace the config value with the mapping result — it returns a
    # string-like object carrying the mapped bool in .enum_value (applied only when the value
    # is rendered by codegen). Read .enum_value because both "classic" and "enhanced"
    # are non-empty strings and therefore truthy (HW-4).
    def _checksum_mode(conf: ConfigType) -> int:
        if CONF_CHECKSUM not in conf:
            return -1
        enhanced = conf[CONF_CHECKSUM]
        enhanced = getattr(enhanced, "enum_value", enhanced)
        return 1 if enhanced else 0

    # Schedule (commander mode)
    if CONF_SCHEDULE in config:
        for item in config[CONF_SCHEDULE]:
            cg.add(
                var.add_schedule_item(
                    item[CONF_LIN_ID], item[CONF_INTERVAL].total_milliseconds
                )
            )
            if CONF_LENGTH in item:
                cg.add(var.add_rx_hint(item[CONF_LIN_ID], item[CONF_LENGTH], -1))

    # Responses
    if CONF_RESPONSES in config:
        for resp in config[CONF_RESPONSES]:
            cg.add(
                var.add_response(
                    resp[CONF_LIN_ID],
                    resp[CONF_DATA],
                    CHECKSUM_ENUM[
                        str(resp.get(CONF_CHECKSUM, RESPONSE_DEFAULT_CHECKSUM))
                    ],
                )
            )

    # Per-received-ID hints (sniffer/listener IDs this node does not publish)
    for rx in config.get(CONF_RX_IDS, []):
        cg.add(
            var.add_rx_hint(rx[CONF_LIN_ID], rx.get(CONF_LENGTH, 0), _checksum_mode(rx))
        )

    # Self-test
    cg.add(var.set_self_test(config[CONF_SELF_TEST]))

    # on_frame triggers
    for conf in config.get(CONF_ON_FRAME, []):
        trigger = cg.new_Pvariable(conf[CONF_TRIGGER_ID], var, conf[CONF_LIN_ID])
        cg.add(var.register_frame_trigger(trigger))
        if CONF_LENGTH in conf or CONF_CHECKSUM in conf:
            cg.add(
                var.add_rx_hint(
                    conf[CONF_LIN_ID], conf.get(CONF_LENGTH, 0), _checksum_mode(conf)
                )
            )
        await automation.build_automation(
            trigger,
            [(cg.std_vector.template(cg.uint8), "data"), (cg.uint8, "data_length")],
            conf,
        )

    # on_error triggers (fault class passed as std::string `x`)
    for conf in config.get(CONF_ON_ERROR, []):
        trigger = cg.new_Pvariable(conf[CONF_TRIGGER_ID])
        cg.add(var.register_error_trigger(trigger))
        await automation.build_automation(trigger, [(cg.std_string, "x")], conf)


# Action: update_response
@automation.register_action(
    "linbus.update_response",
    UpdateResponseAction,
    cv.Schema(
        {
            cv.GenerateID(): cv.use_id(LinBusComponent),
            cv.Required(CONF_LIN_ID): cv.templatable(cv.int_range(min=0, max=63)),
            cv.Required(CONF_DATA): cv.templatable(
                cv.All([cv.hex_uint8_t], cv.Length(min=0, max=8))
            ),
        }
    ),
    synchronous=True,
)
async def update_response_to_code(
    config: ConfigType,
    action_id: ID,
    template_arg: cg.TemplateArguments,
    args: TemplateArgsType,
) -> cg.MockObj:
    """Generate code for update_response action."""
    parent = await cg.get_variable(config[CONF_ID])
    var = cg.new_Pvariable(action_id, template_arg, parent)

    # Handle templatable lin_id
    template_ = await cg.templatable(config[CONF_LIN_ID], args, cg.uint8)
    cg.add(var.set_lin_id(template_))

    # Handle templatable or static data
    data = config[CONF_DATA]
    if cg.is_template(data):
        template_ = await cg.templatable(data, args, cg.std_vector.template(cg.uint8))
        cg.add(var.set_data_template(template_))
    else:
        cg.add(var.set_data_static(data))

    return var


# Action: run_self_test — start/stop the built-in single-node loopback exerciser (S6).
@automation.register_action(
    "linbus.run_self_test",
    RunSelfTestAction,
    cv.Schema(
        {
            cv.GenerateID(): cv.use_id(LinBusComponent),
            cv.Optional(CONF_ENABLE, default=True): cv.templatable(cv.boolean),
        }
    ),
    # play() flips a flag on the component inline — nothing deferred.
    synchronous=True,
)
async def run_self_test_to_code(
    config: ConfigType,
    action_id: ID,
    template_arg: cg.TemplateArguments,
    args: TemplateArgsType,
) -> cg.MockObj:
    """Generate code for the run_self_test action."""
    parent = await cg.get_variable(config[CONF_ID])
    var = cg.new_Pvariable(action_id, template_arg, parent)
    template_ = await cg.templatable(config[CONF_ENABLE], args, bool)
    cg.add(var.set_enable(template_))
    return var

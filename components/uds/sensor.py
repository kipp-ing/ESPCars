"""Two shapes share `platform: uds` under `sensor:`.

A **value sensor** names a catalog field and gets its unit, scaling and "not available" sentinels
from the catalog — nothing numeric is ever written in YAML (user guide §1). A **diagnostics** entry
names counters instead and reports on the hub itself.

They are told apart by `field:`, the way can_gateway's text_sensor platform tells its two shapes
apart by `can_id:`. One `platform:` key rather than two because both belong to the same component
and ESPHome has no sub-platform concept; dispatching explicitly keeps the error message precise
when an entry is neither.
"""

from __future__ import annotations

import esphome.codegen as cg
from esphome.components import sensor
import esphome.config_validation as cv
from esphome.const import (
    CONF_ID,
    CONF_UNIT_OF_MEASUREMENT,
    CONF_UPDATE_INTERVAL,
    ENTITY_CATEGORY_DIAGNOSTIC,
    STATE_CLASS_MEASUREMENT,
    STATE_CLASS_TOTAL_INCREASING,
)
from esphome.schema_extractors import SCHEMA_EXTRACT, schema_extractor
from esphome.types import ConfigType

from . import (
    BINDING_SCHEMA,
    CONF_FIELD,
    CONF_RESOLVED_UNIT,
    CONF_UDS_ID,
    UdsHub,
    binding_final_validate,
    polling_interval,
    register_binding,
    uds_ns,
)

DEPENDENCIES = ["uds"]

UdsDiagnostics = uds_ns.class_("UdsDiagnostics", cg.PollingComponent)

CONF_REQUESTS_SENT = "requests_sent"
CONF_RESPONSES_ACCEPTED = "responses_accepted"
CONF_TIMEOUTS = "timeouts"
CONF_NEGATIVE_RESPONSES = "negative_responses"
CONF_DECODE_UNMATCHED = "decode_unmatched"
CONF_GROUPS_SUSPENDED = "groups_suspended"
CONF_PARTIAL_RESPONSES = "partial_responses"
CONF_FIELDS_UNCOVERED = "fields_uncovered"
CONF_FOREIGN_RESPONSES = "foreign_responses"
CONF_SHORT_RESPONSES = "short_responses"
CONF_LAST_NRC = "last_nrc"

COUNTERS = (
    CONF_REQUESTS_SENT,
    CONF_RESPONSES_ACCEPTED,
    CONF_TIMEOUTS,
    CONF_NEGATIVE_RESPONSES,
    CONF_DECODE_UNMATCHED,
    CONF_GROUPS_SUSPENDED,
    # A response shorter than the group's resp_min_len is a success, not an error
    # — but "some fields never decode" has to be visible without a debugger, so
    # these two are the pair to read when an entity is unexpectedly unavailable.
    CONF_PARTIAL_RESPONSES,
    CONF_FIELDS_UNCOVERED,
    # Responses dropped before decode: a stale or foreign answer, and a runt. The request then
    # ends as a timeout, so without these a wrong-request answer reads as a silent ECU.
    CONF_FOREIGN_RESPONSES,
    CONF_SHORT_RESPONSES,
)


def _counter_schema() -> cv.Schema:
    """Monotonic totals, so they all share one entity shape."""
    return sensor.sensor_schema(
        accuracy_decimals=0,
        state_class=STATE_CLASS_TOTAL_INCREASING,
        entity_category=ENTITY_CATEGORY_DIAGNOSTIC,
    )


VALUE_SCHEMA = (
    sensor.sensor_schema(state_class=STATE_CLASS_MEASUREMENT)
    .extend(BINDING_SCHEMA)
    .extend(
        # `never` is a first-class choice, not a mistake: identity DIDs and a wide capacity block are
        # read on demand through `uds.read` and must not be polled (UDS-SCHED-1).
        cv.Schema({cv.Optional(CONF_UPDATE_INTERVAL, default="60s"): polling_interval})
    )
)

DIAGNOSTICS_SCHEMA = cv.All(
    cv.Schema(
        {
            cv.GenerateID(): cv.declare_id(UdsDiagnostics),
            cv.GenerateID(CONF_UDS_ID): cv.use_id(UdsHub),
            cv.Optional(CONF_LAST_NRC): sensor.sensor_schema(
                accuracy_decimals=0,
                entity_category=ENTITY_CATEGORY_DIAGNOSTIC,
            ),
            **{cv.Optional(counter): _counter_schema() for counter in COUNTERS},
        }
    ).extend(cv.polling_component_schema("60s")),
    # An entry declaring no counter would create a polling component that publishes nothing, which
    # reads as a working config that does not work.
    cv.has_at_least_one_key(*COUNTERS, CONF_LAST_NRC),
)


@schema_extractor("schema")
def CONFIG_SCHEMA(config: ConfigType) -> ConfigType:  # ESPHome's platform entry point.
    if config is SCHEMA_EXTRACT:
        return cv.Any(VALUE_SCHEMA, DIAGNOSTICS_SCHEMA)
    if isinstance(config, dict) and CONF_FIELD in config:
        return VALUE_SCHEMA(config)
    if isinstance(config, dict) and any(
        key in config for key in (*COUNTERS, CONF_LAST_NRC)
    ):
        return DIAGNOSTICS_SCHEMA(config)
    raise cv.Invalid(
        "a 'platform: uds' sensor is either a decoded value — which needs 'field:' — or a block of "
        "hub diagnostics, which needs at least one of: "
        + ", ".join((*COUNTERS, CONF_LAST_NRC))
    )


def _final_validate(config: ConfigType) -> ConfigType:
    if CONF_FIELD not in config:
        return config
    binding_final_validate(config, want_text=False)
    # The catalog owns the unit (user guide §1), so YAML does not have to restate it — and when YAML
    # does state one, it wins, because a corrected unit must not need a catalog rebuild.
    if CONF_UNIT_OF_MEASUREMENT not in config and config[CONF_RESOLVED_UNIT]:
        config[CONF_UNIT_OF_MEASUREMENT] = config[CONF_RESOLVED_UNIT]
    return config


FINAL_VALIDATE_SCHEMA = _final_validate


async def to_code(config: ConfigType) -> None:
    if CONF_FIELD in config:
        sens = await sensor.new_sensor(config)
        await register_binding(config, sens, adder="add_sensor_binding")
        return

    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)
    await cg.register_parented(var, config[CONF_UDS_ID])
    sensors = sensor.sub_sensors(config)
    await sensors(CONF_REQUESTS_SENT, var.set_requests_sent_sensor)
    await sensors(CONF_RESPONSES_ACCEPTED, var.set_responses_accepted_sensor)
    await sensors(CONF_TIMEOUTS, var.set_timeouts_sensor)
    await sensors(CONF_NEGATIVE_RESPONSES, var.set_negative_responses_sensor)
    await sensors(CONF_DECODE_UNMATCHED, var.set_decode_unmatched_sensor)
    await sensors(CONF_GROUPS_SUSPENDED, var.set_groups_suspended_sensor)
    await sensors(CONF_PARTIAL_RESPONSES, var.set_partial_responses_sensor)
    await sensors(CONF_FIELDS_UNCOVERED, var.set_fields_uncovered_sensor)
    await sensors(CONF_FOREIGN_RESPONSES, var.set_foreign_responses_sensor)
    await sensors(CONF_SHORT_RESPONSES, var.set_short_responses_sensor)
    await sensors(CONF_LAST_NRC, var.set_last_nrc_sensor)

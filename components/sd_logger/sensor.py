"""sd_logger sensors: card fill, lost records and files not collected yet."""

from __future__ import annotations

import esphome.codegen as cg
from esphome.components import sensor
import esphome.config_validation as cv
from esphome.const import (
    ENTITY_CATEGORY_DIAGNOSTIC,
    STATE_CLASS_MEASUREMENT,
    STATE_CLASS_TOTAL_INCREASING,
    UNIT_PERCENT,
)
import esphome.final_validate as fv
from esphome.types import ConfigType

from . import CONF_COLLECTION, CONF_SD_LOGGER_ID, CONF_SERVE, DOMAIN, SdLogger

CONF_CARD_FILL = "card_fill"
CONF_LOST_RECORDS = "lost_records"
CONF_UNCOLLECTED_FILES = "uncollected_files"

SENSORS = (CONF_CARD_FILL, CONF_LOST_RECORDS, CONF_UNCOLLECTED_FILES)

CONFIG_SCHEMA = cv.All(
    cv.Schema(
        {
            cv.GenerateID(CONF_SD_LOGGER_ID): cv.use_id(SdLogger),
            cv.Optional(CONF_CARD_FILL): sensor.sensor_schema(
                unit_of_measurement=UNIT_PERCENT,
                accuracy_decimals=0,
                state_class=STATE_CLASS_MEASUREMENT,
                entity_category=ENTITY_CATEGORY_DIAGNOSTIC,
                icon="mdi:sd",
            ),
            cv.Optional(CONF_LOST_RECORDS): sensor.sensor_schema(
                accuracy_decimals=0,
                state_class=STATE_CLASS_TOTAL_INCREASING,
                entity_category=ENTITY_CATEGORY_DIAGNOSTIC,
                icon="mdi:alert-circle-outline",
            ),
            cv.Optional(CONF_UNCOLLECTED_FILES): sensor.sensor_schema(
                accuracy_decimals=0,
                state_class=STATE_CLASS_MEASUREMENT,
                entity_category=ENTITY_CATEGORY_DIAGNOSTIC,
                icon="mdi:file-clock-outline",
            ),
        }
    ),
    cv.has_at_least_one_key(*SENSORS),
)


def _final_validate(config: ConfigType) -> ConfigType:
    """V37: without a collection server no file is ever collected."""
    if CONF_UNCOLLECTED_FILES not in config:
        return config
    collection = fv.full_config.get()[DOMAIN].get(CONF_COLLECTION)
    if collection is None or not collection[CONF_SERVE]:
        raise cv.Invalid(
            f"'{CONF_UNCOLLECTED_FILES}' needs '{DOMAIN}: {CONF_COLLECTION}:' with "
            f"'{CONF_SERVE}: true'. Without the server no file is ever marked as "
            f"collected, so the count would only grow.",
            path=[CONF_UNCOLLECTED_FILES],
        )
    return config


FINAL_VALIDATE_SCHEMA = _final_validate


async def to_code(config: ConfigType) -> None:
    cg.add_define("USE_SD_LOGGER_ENTITIES")
    parent = await cg.get_variable(config[CONF_SD_LOGGER_ID])
    if (conf := config.get(CONF_CARD_FILL)) is not None:
        # Makes the writer read the fill in builds that otherwise would not.
        cg.add_define("USE_SD_LOGGER_CARD_FILL")
        cg.add(parent.set_card_fill_sensor(await sensor.new_sensor(conf)))
    if (conf := config.get(CONF_LOST_RECORDS)) is not None:
        cg.add(parent.set_lost_records_sensor(await sensor.new_sensor(conf)))
    if (conf := config.get(CONF_UNCOLLECTED_FILES)) is not None:
        cg.add_define("USE_SD_LOGGER_UNCOLLECTED")
        cg.add(parent.set_uncollected_files_sensor(await sensor.new_sensor(conf)))

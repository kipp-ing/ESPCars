"""sd_logger text sensor: the state of the log in one word."""

from __future__ import annotations

import esphome.codegen as cg
from esphome.components import text_sensor
import esphome.config_validation as cv
from esphome.const import CONF_STATE, ENTITY_CATEGORY_DIAGNOSTIC
from esphome.types import ConfigType

from . import CONF_SD_LOGGER_ID, SdLogger

CONFIG_SCHEMA = cv.Schema(
    {
        cv.GenerateID(CONF_SD_LOGGER_ID): cv.use_id(SdLogger),
        cv.Required(CONF_STATE): text_sensor.text_sensor_schema(
            entity_category=ENTITY_CATEGORY_DIAGNOSTIC,
            icon="mdi:sd",
        ),
    }
)


async def to_code(config: ConfigType) -> None:
    cg.add_define("USE_SD_LOGGER_ENTITIES")
    parent = await cg.get_variable(config[CONF_SD_LOGGER_ID])
    var = await text_sensor.new_text_sensor(config[CONF_STATE])
    cg.add(parent.set_state_text_sensor(var))

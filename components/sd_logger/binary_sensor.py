"""sd_logger binary sensor: is the log being written right now?"""

from __future__ import annotations

import esphome.codegen as cg
from esphome.components import binary_sensor
import esphome.config_validation as cv
from esphome.const import DEVICE_CLASS_RUNNING, ENTITY_CATEGORY_DIAGNOSTIC
from esphome.types import ConfigType

from . import CONF_SD_LOGGER_ID, SdLogger

CONF_LOGGING = "logging"

CONFIG_SCHEMA = cv.Schema(
    {
        cv.GenerateID(CONF_SD_LOGGER_ID): cv.use_id(SdLogger),
        cv.Required(CONF_LOGGING): binary_sensor.binary_sensor_schema(
            device_class=DEVICE_CLASS_RUNNING,
            entity_category=ENTITY_CATEGORY_DIAGNOSTIC,
        ),
    }
)


async def to_code(config: ConfigType) -> None:
    cg.add_define("USE_SD_LOGGER_ENTITIES")
    parent = await cg.get_variable(config[CONF_SD_LOGGER_ID])
    var = await binary_sensor.new_binary_sensor(config[CONF_LOGGING])
    cg.add(parent.set_logging_binary_sensor(var))

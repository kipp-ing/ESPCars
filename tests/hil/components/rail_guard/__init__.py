"""Hold bench setup before CAN starts until the measured rail is ready."""

import esphome.codegen as cg
import esphome.config_validation as cv
from esphome.const import CONF_ID

RailGuard = cg.esphome_ns.namespace("hil").class_("RailGuard", cg.Component)
CONF_READY = "ready"

CONFIG_SCHEMA = cv.Schema(
    {
        cv.GenerateID(): cv.declare_id(RailGuard),
        cv.Required(CONF_READY): cv.lambda_,
    }
).extend(cv.COMPONENT_SCHEMA)


async def to_code(config):
    ready = await cg.process_lambda(config[CONF_READY], [], return_type=cg.bool_)
    var = cg.new_Pvariable(config[CONF_ID], ready)
    await cg.register_component(var, config)

"""Bench measurement consumer (#295): stamps the ring token's return in Cyan's RX ISR.

Owns the opt-in USE_CAN_GATEWAY_ISR_HOOK define, as a can_gateway consumer must.
Used only through tests/hil/rtt_split.yaml (Cyan) and rtt_echo_purple.yaml; never in a ring
image. The board package defines hil::rtt_isr_stamp().
"""

import esphome.codegen as cg
from esphome.components import can_gateway
import esphome.config_validation as cv
from esphome.types import ConfigType

DEPENDENCIES = ["can_gateway"]
CONF_PORT = "port"
CONF_CAN_ID = "can_id"

CONFIG_SCHEMA = cv.Schema(
    {
        cv.Required(CONF_PORT): cv.use_id(can_gateway.GatewayPort),
        cv.Required(CONF_CAN_ID): cv.int_range(min=0, max=0x7FF),
    }
)


async def to_code(config: ConfigType) -> None:
    cg.add_define("USE_CAN_GATEWAY_ISR_HOOK")
    cg.add_define("RTT_SPLIT_CAN_ID", config[CONF_CAN_ID])
    port = await cg.get_variable(config[CONF_PORT])
    cg.add(
        port.set_isr_frame_hook(
            cg.RawExpression("esphome::rtt_split::on_frame"),
            cg.RawExpression("nullptr"),
        )
    )

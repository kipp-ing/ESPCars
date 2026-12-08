import esphome.codegen as cg
from esphome.components import can_gateway
import esphome.config_validation as cv
from esphome.types import ConfigType

DEPENDENCIES = ["can_gateway"]

CONFIG_SCHEMA = cv.Schema(
    {
        cv.Required("port"): cv.use_id(can_gateway.GatewayPort),
    }
)


async def to_code(config: ConfigType) -> None:
    # This test-only consumer owns the opt-in define, exactly as a real
    # consumer must. can_gateway itself never emits it.
    cg.add_define("USE_CAN_GATEWAY_ISR_HOOK")
    port = await cg.get_variable(config["port"])
    cg.add(
        port.set_isr_frame_hook(
            cg.RawExpression("esphome::isr_hook_compile::on_frame"),
            cg.RawExpression("&esphome::isr_hook_compile::last_can_id"),
        )
    )

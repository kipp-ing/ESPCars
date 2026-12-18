#include "rtt_split.h"

#include "esp_attr.h"
#include "esphome/core/defines.h"
// ring_rtt.h is the ring's own header (tests/hil), copied into src/ by `esphome: includes:`.
#include "ring_rtt.h"

namespace esphome::rtt_split {

// RX ISR context, IRAM: stamp only, the same big-endian lap the token_return sensor decodes.
void IRAM_ATTR on_frame(void * /*ctx*/, uint32_t t_us, uint32_t can_id, bool extended, bool rtr, uint8_t dlc,
                        const uint8_t *data) {
  if (extended || rtr || can_id != RTT_SPLIT_CAN_ID || dlc < 2)
    return;
  hil::ring_rtt.on_return_isr(static_cast<uint16_t>((data[0] << 8) | data[1]), t_us);
}

}  // namespace esphome::rtt_split

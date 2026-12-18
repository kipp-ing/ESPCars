#include "rtt_split.h"

#include "esp_attr.h"
#include "esphome/core/defines.h"

namespace esphome::rtt_split {

// RX ISR context, IRAM: stamp only, the same big-endian lap the decode sensors read.
void IRAM_ATTR on_frame(void * /*ctx*/, uint32_t t_us, uint32_t can_id, bool extended, bool rtr, uint8_t dlc,
                        const uint8_t *data) {
  if (extended || rtr || can_id != RTT_SPLIT_CAN_ID || dlc < 2)
    return;
  hil::rtt_isr_stamp(static_cast<uint16_t>((data[0] << 8) | data[1]), t_us);
}

}  // namespace esphome::rtt_split

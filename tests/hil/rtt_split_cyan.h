#pragma once
// See rtt_split.yaml. Cyan: the RX-ISR stamp of the token's return goes to ring_rtt.
#include "esp_attr.h"
#include "ring_rtt.h"

namespace hil {
IRAM_ATTR void rtt_isr_stamp(uint16_t value, uint32_t t_us) { ring_rtt.on_return_isr(value, t_us); }
}  // namespace hil

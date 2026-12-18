#pragma once
// See __init__.py. Bench measurement only.
#include <cstdint>

namespace esphome::rtt_split {

void on_frame(void *ctx, uint32_t t_us, uint32_t can_id, bool extended, bool rtr, uint8_t dlc, const uint8_t *data);

}  // namespace esphome::rtt_split

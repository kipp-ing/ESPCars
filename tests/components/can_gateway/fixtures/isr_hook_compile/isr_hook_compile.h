#pragma once

#include <cstdint>

namespace esphome::isr_hook_compile {

extern uint32_t last_can_id;

void on_frame(void *ctx, uint32_t t_us, uint32_t can_id, bool extended, bool rtr, uint8_t dlc, const uint8_t *data);

}  // namespace esphome::isr_hook_compile

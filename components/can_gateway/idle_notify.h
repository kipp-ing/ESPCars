#pragma once

#ifdef USE_CAN_GATEWAY_IDLE_NOTIFY
#include <cstdint>

namespace esphome::can_gateway {
bool idle_notify_begin(unsigned port);
bool idle_notify_end(bool node_created);
unsigned idle_notify_captured(unsigned port);
bool idle_notify_enabled(unsigned port);
uint32_t idle_notify_suppressed(unsigned port);
}  // namespace esphome::can_gateway
#endif

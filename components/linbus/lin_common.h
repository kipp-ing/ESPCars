#pragma once

#include <cstdint>

namespace esphome::linbus {

// Shared constants for LIN communication
static constexpr uint8_t LIN_MAX_DATA_SIZE = 8;
static constexpr uint8_t LIN_MAX_DISCOVERED_PIDS = 32;
static constexpr uint8_t LIN_MAX_ID_RQ_COUNT = 16;
static constexpr uint8_t LIN_MAX_RESPONSES = 16;

#ifdef ESPT_LATENCY
#ifdef ESPCARS_SD_LATENCY
#error "SD and LIN latency profiling share esp_timing slots 2 and 3"
#endif
// Indices 0 and 1 belong to can_gateway (cg_fwd and cg_obs).
inline constexpr uint8_t RESPONSE_LATENCY_ENDPOINT = 2;  // lin_rsp
inline constexpr uint8_t OBSERVE_LATENCY_ENDPOINT = 3;   // lin_obs

inline constexpr uint32_t frame_latency_key(uint8_t id, uint32_t update_count) {
  return (static_cast<uint32_t>(id) << 24) | update_count;
}
#endif

enum LinMode { LIN_MODE_COMMANDER, LIN_MODE_RESPONDER, LIN_MODE_LISTENER };

}  // namespace esphome::linbus

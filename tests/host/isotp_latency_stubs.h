#pragma once

#include <cstdint>
#include <vector>

namespace esphome::loop_metrics {
struct LatencyEvent {
  uint8_t endpoint;
  uint32_t key;
  bool start;
};
inline std::vector<LatencyEvent> events;
inline std::vector<const char *> marks;
inline void latency_start(uint8_t endpoint, uint32_t key) { events.push_back({endpoint, key, true}); }
inline void latency_end(uint8_t endpoint, uint32_t key) { events.push_back({endpoint, key, false}); }
inline void memory_mark(const char *name) { marks.push_back(name); }
}  // namespace esphome::loop_metrics

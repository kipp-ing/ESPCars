#pragma once

#include <cstdint>
#include <vector>

namespace esphome::loop_metrics {

inline std::vector<uint32_t> starts[4];
inline std::vector<uint32_t> ends[4];

inline void latency_start(uint8_t endpoint, uint32_t key) { starts[endpoint].push_back(key); }
inline void latency_end(uint8_t endpoint, uint32_t key) { ends[endpoint].push_back(key); }

}  // namespace esphome::loop_metrics

#pragma once
#include <atomic>

namespace esphome {
inline std::atomic<unsigned> wake_requests{0};
inline void wake_loop_threadsafe() { ++wake_requests; }
}  // namespace esphome

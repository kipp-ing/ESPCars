#pragma once

#include <cstdint>
#include <memory>

using esp_err_t = int;
constexpr esp_err_t ESP_OK = 0;
constexpr esp_err_t ESP_ERR_INVALID_STATE = 0x103;
enum esp_timer_dispatch_t { ESP_TIMER_TASK };

struct esp_timer_create_args_t {
  void (*callback)(void *);
  void *arg;
  esp_timer_dispatch_t dispatch_method;
  const char *name;
  bool skip_unhandled_events;
};

struct TransportTimer {
  void (*callback)(void *);
  void *arg;
  uint64_t delay_us{0};
  unsigned start_once_calls{0};
  bool active{false};
  bool reject_start{false};
  uint64_t due_us{0};  // only meaningful with transport_timer_now_us set

  void expire() {
    if (!this->active)
      return;
    this->active = false;
    this->callback(this->arg);
  }
};
// Set by a test whose harness lets one-shots expire on time.
inline uint64_t (*transport_timer_now_us)() = nullptr;
using esp_timer_handle_t = std::unique_ptr<TransportTimer>;
inline bool reject_create = false;
inline unsigned transport_timer_arm_attempts = 0;
inline esp_err_t esp_timer_create(const esp_timer_create_args_t *args, esp_timer_handle_t *handle) {
  if (reject_create)
    return ESP_ERR_INVALID_STATE;
  *handle = std::make_unique<TransportTimer>(TransportTimer{args->callback, args->arg});
  return ESP_OK;
}
inline esp_err_t esp_timer_start_once(const esp_timer_handle_t &timer, uint64_t delay_us) {
  ++transport_timer_arm_attempts;
  ++timer->start_once_calls;
  if (timer->active || timer->reject_start)
    return ESP_ERR_INVALID_STATE;
  timer->delay_us = delay_us;
  if (transport_timer_now_us != nullptr)
    timer->due_us = transport_timer_now_us() + delay_us;
  timer->active = true;
  return ESP_OK;
}
inline bool esp_timer_is_active(const esp_timer_handle_t &timer) { return timer->active; }
inline esp_err_t esp_timer_stop(const esp_timer_handle_t &timer) {
  if (!timer->active)
    return ESP_ERR_INVALID_STATE;
  timer->active = false;
  return ESP_OK;
}

namespace esphome {
// Loop wake requests (core wake.h on device).
inline uint32_t transport_loop_wakes = 0;
inline void wake_loop_threadsafe() { transport_loop_wakes++; }
}  // namespace esphome

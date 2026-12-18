#pragma once

// Only platform IO is faked. transport_runtime.h contains the production methods.
#include "gateway_core.h"

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <string>
#include <functional>
#include <memory>
#include <utility>
#include <vector>

#define ESPHOME_LOG_TAG(name, value) static constexpr const char *name = value
#define ESP_LOGW(...) esphome::transport_log_level('W', __VA_ARGS__)
#define ESP_LOGD(...) esphome::transport_log_level('D', __VA_ARGS__)
#define ESP_LOGI(...) esphome::transport_log_level('I', __VA_ARGS__)
#define ESP_LOGV(...) esphome::transport_log_level('V', __VA_ARGS__)
#define ESP_LOGCONFIG(...) esphome::transport_log_level('C', __VA_ARGS__)
#define LOG_STR_LITERAL(value) value

constexpr unsigned MALLOC_CAP_DEFAULT = 1;
inline size_t transport_largest_block = SIZE_MAX;
inline size_t heap_caps_get_largest_free_block(unsigned caps) {
  return caps == MALLOC_CAP_DEFAULT ? transport_largest_block : SIZE_MAX;
}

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

  void expire() {
    if (!this->active)
      return;
    this->active = false;
    this->callback(this->arg);
  }
};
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
  timer->active = true;
  return ESP_OK;
}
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
inline std::vector<std::string> transport_logs;
inline bool transport_capture_logs = true;
template<typename... Args> void transport_log(const char *, const char *format, const Args &...args) {
  if constexpr (sizeof...(args) == 0) {
    transport_logs.emplace_back(format);
  } else {
    char message[512];
    std::snprintf(message, sizeof(message), format, args...);
    transport_logs.emplace_back(message);
  }
}
inline std::vector<char> transport_log_levels;
template<typename... Args>
void transport_log_level(char level, const char *tag, const char *format, const Args &...args) {
  if (!transport_capture_logs)
    return;
  transport_log_levels.push_back(level);
  transport_log(tag, format, args...);
}
inline uint32_t transport_now = 0;
// Opt in when a callback advances millis() within a component loop pass.
inline bool transport_snapshot = false;
inline uint32_t transport_loop_start = 0;
inline uint32_t millis() { return transport_now; }
// The sub-millisecond part of the clock: micros() follows millis(), wrapping at 2^32 like the target.
// Reset it to 0 after a test that moves it.
inline uint32_t transport_now_us = 0;
inline uint32_t micros() { return transport_now * 1000u + transport_now_us; }
struct Application {
  uint32_t get_loop_component_start_time() const { return transport_snapshot ? transport_loop_start : transport_now; }
};
inline Application App;
template<typename T> class Parented {
 public:
  void set_parent(T *parent) { this->parent_ = parent; }

 protected:
  T *parent_{nullptr};
};
template<typename... Ts> class Action {
 public:
  virtual ~Action() = default;
  virtual void play(const Ts &...) = 0;
};
template<typename T, typename... Ts> class TemplatableValue {
 public:
  void set(T value) { this->value_ = value; }
  T value(const Ts &...) const { return this->value_; }

 protected:
  T value_{};
};
#define TEMPLATABLE_VALUE(type, name) \
 protected: \
  TemplatableValue<type, Ts...> name##_; \
\
 public: \
  void set_##name(type value) { this->name##_.set(value); }

namespace setup_priority {
static constexpr float DATA = 600.0f;
}
class Component {
 public:
  virtual ~Component() = default;
  virtual void setup() {}
  virtual void loop() {}
  virtual void dump_config() {}
  virtual float get_setup_priority() const { return setup_priority::DATA; }
  void status_set_warning() { warning = true; }
  void status_clear_warning() { warning = false; }
  bool warning{false};
};
class PollingComponent : public Component {
 public:
  virtual void update() {}
};
namespace sensor {
class Sensor {
 public:
  std::vector<float> samples;
  void publish_state(float value) { this->samples.push_back(value); }
};
}  // namespace sensor
template<typename Signature> class LazyCallbackManager;
template<typename... Args> class LazyCallbackManager<void(Args...)> {
 public:
  template<typename F> void add(F &&callback) { this->callbacks_.emplace_back(std::forward<F>(callback)); }
  bool empty() const { return this->callbacks_.empty(); }
  void call(Args... args) {
    for (const auto &callback : this->callbacks_)
      callback(args...);
  }

 protected:
  std::vector<std::function<void(Args...)>> callbacks_;
};
namespace can_gateway {
class CanGatewayFrameConsumer {
 public:
  virtual ~CanGatewayFrameConsumer() = default;
  virtual void on_frame(const FrameView &frame) = 0;
};
class GatewayPort {
 public:
  struct Subscriber {
    uint32_t id;
    bool extended;
    CanGatewayFrameConsumer *consumer;
  };
  struct Sent {
    uint32_t id;
    uint8_t data[8];
    uint8_t dlc;
    bool extended;
    bool rtr;
  };
  PortHealth health_value{PortHealth::UP};
  PortHealth health() const { return this->health_value; }
  bool tx_enabled{true};
  bool listen_only{false};
  bool is_listen_only() const { return this->listen_only; }
  // The hook fires after the read, so a test can flip health between a gate and its use.
  PortHealth tx_state() const {
    const PortHealth state = can_gateway::port_tx_state(this->health(), this->listen_only, this->tx_enabled);
    if (this->after_operational_check)
      this->after_operational_check();
    return state;
  }
  bool tx_ready() const { return this->tx_state() == PortHealth::UP; }
  // 0 leaves isotp's CF wire-time term out (frame_wire_us); a test that pins it sets a real rate.
  uint32_t bit_rate_value{0};
  uint32_t bit_rate() const { return this->bit_rate_value; }
  std::function<void()> after_operational_check;
  bool operational() const {
    const bool up = this->health() == PortHealth::UP;
    if (this->after_operational_check)
      this->after_operational_check();
    return up;
  }
  unsigned inject_calls{0};
  bool accept{true};
  std::vector<Sent> sent;
  std::vector<Sent> offered;
  std::vector<Subscriber> subscribers;
  std::vector<uint32_t> frozen_ids;
  void subscribe_consumer(uint32_t id, bool extended, CanGatewayFrameConsumer *consumer) {
    this->subscribers.push_back({id, extended, consumer});
  }
  void freeze() {
    for (const auto &subscriber : this->subscribers)
      this->frozen_ids.push_back(subscriber.id);
  }
  void receive(const FrameView &view) {
    if (std::find(this->frozen_ids.begin(), this->frozen_ids.end(), view.can_id) == this->frozen_ids.end())
      return;
    for (const auto &subscriber : this->subscribers) {
      if (subscriber.id == view.can_id && subscriber.extended == view.extended)
        subscriber.consumer->on_frame(view);
    }
  }
  // The S3 context case feeds the production gateway drain with a real ring.
  std::vector<FrameSubscriber> subscribers_;
  ObserveRing<16> observation_ring;
  using ObservationRecord = FrameRecord;
  ObserveRing<16> *observe_ring_{&observation_ring};
  uint8_t max_frames_per_loop_{16};
  std::atomic<uint8_t> observe_wake_pending_{0};
  void drain_observations_();
  bool inject(uint32_t id, bool extended, bool rtr, const uint8_t *data, uint8_t dlc) {
    this->inject_calls++;
    Sent frame{id, {}, dlc, extended, rtr};
    std::copy(data, data + dlc, frame.data);
    this->offered.push_back(frame);
    if (!this->accept || this->listen_only)  // production inject: CANNOT_TRANSMIT
      return false;
    this->sent.push_back(frame);
    return true;
  }
};
}  // namespace can_gateway
}  // namespace esphome

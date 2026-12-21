#pragma once

// Only platform IO is faked. transport_runtime.h contains the production methods.
#include "gateway_core.h"
#include "transport_timer_stubs.h"

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <string>
#include <functional>
#include <memory>
#include <utility>
#include <vector>

#define ESPHOME_LOG_TAG(name, value) static constexpr const char *name = value
#define ESP_LOGE(...) esphome::transport_log_level('E', __VA_ARGS__)
#define ESP_LOGW(...) esphome::transport_log_level('W', __VA_ARGS__)
#define ESP_LOGD(...) esphome::transport_log_level('D', __VA_ARGS__)
#define ESP_LOGI(...) esphome::transport_log_level('I', __VA_ARGS__)
#define ESP_LOGV(...) esphome::transport_log_level('V', __VA_ARGS__)
#define ESP_LOGCONFIG(...) esphome::transport_log_level('C', __VA_ARGS__)
#define LOG_STR_LITERAL(value) value
#define LOG_STR(value) value

constexpr unsigned MALLOC_CAP_DEFAULT = 1;
inline size_t transport_largest_block = SIZE_MAX;
inline size_t heap_caps_get_largest_free_block(unsigned caps) {
  return caps == MALLOC_CAP_DEFAULT ? transport_largest_block : SIZE_MAX;
}

#ifdef USE_ISOTP_PSRAM
#include <cstdlib>
constexpr unsigned MALLOC_CAP_SPIRAM = 2;
constexpr unsigned MALLOC_CAP_8BIT = 4;
inline unsigned transport_psram_allocations_left = ~0U;  // then heap_caps_calloc() fails
inline int transport_psram_live = 0;                     // allocations not yet freed
inline void *heap_caps_calloc(size_t count, size_t size, unsigned /*caps*/) {
  if (transport_psram_allocations_left == 0)
    return nullptr;
  --transport_psram_allocations_left;
  ++transport_psram_live;
  return std::calloc(count, size);
}
inline void heap_caps_free(void *ptr) {
  if (ptr != nullptr)
    --transport_psram_live;
  std::free(ptr);
}
inline bool esp_ptr_external_ram(const void * /*ptr*/) { return true; }
#endif

namespace esphome {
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
void transport_gateway_pass();
class Component {
 public:
  virtual ~Component() = default;
  virtual void setup() {}
  virtual void loop() {}
  virtual void dump_config() {}
  virtual float get_setup_priority() const { return setup_priority::DATA; }
  void mark_failed(const char * /*reason*/) { failed = true; }
  bool failed{false};
  // ESPHome's loop partition: a disabled or failed component's loop() is not called.
  void enable_loop() { this->loop_enabled = true; }
  void disable_loop() { this->loop_enabled = false; }
  void enable_loop_soon_any_context() {
    this->enable_pending = true;
    transport_loop_wakes++;
  }
  // One main-loop pass for this component: the gateway's loop first, then this loop() if enabled.
  void call_loop() {
    transport_gateway_pass();
    if (this->enable_pending)
      this->loop_enabled = true;
    this->enable_pending = false;
    if (this->loop_enabled && !this->failed)
      this->loop();
  }
  bool loop_enabled{true};
  bool enable_pending{false};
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
class GatewayPort;
inline std::vector<GatewayPort *> transport_ports;
class GatewayPort {
 public:
  GatewayPort() { transport_ports.push_back(this); }
  GatewayPort(const GatewayPort &) = delete;
  ~GatewayPort() { transport_ports.erase(std::find(transport_ports.begin(), transport_ports.end(), this)); }
  PortHealthNotifier<16> health_notifier;
  void add_health_listener(PortHealthListener *listener) { this->health_notifier.add(listener); }
  bool reported_up() const { return this->health_notifier.reported_up(); }
  // The production detection, without the test hook that fires on a consumer's read.
  void health_pass() {
    this->health_notifier.update(can_gateway::port_tx_state(this->health(), this->listen_only, this->tx_enabled));
  }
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
inline void transport_gateway_pass() {
  for (auto *port : can_gateway::transport_ports)
    port->health_pass();
}
}  // namespace esphome

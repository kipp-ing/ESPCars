#pragma once
// Test-only ESPHome boundary: the production UdsHub and catalog/scheduler code run unchanged.
#include "gateway_core.h"
#include <cmath>
#include <cinttypes>
#include <cstdarg>
#include <cstdio>
#include <algorithm>
#include <cstring>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "transport_timer_stubs.h"
namespace esphome {
inline void uds_loop_wakes_any_context() { transport_loop_wakes++; }
inline uint32_t uds_test_now = 0;
inline std::vector<std::string> uds_test_logs;
inline std::vector<char> uds_test_log_levels;
inline uint32_t millis() { return uds_test_now; }
inline void uds_test_log(char level, const char *, const char *fmt, ...) {
  uds_test_log_levels.push_back(level);
  char buf[512];
  va_list args;
  va_start(args, fmt);
  std::vsnprintf(buf, sizeof(buf), fmt, args);
  va_end(args);
  uds_test_logs.emplace_back(buf);
}
namespace setup_priority {
inline constexpr float DATA = 600;
}
void uds_gateway_pass();
class Component {
 public:
  virtual ~Component() = default;
  virtual void setup() {}
  virtual void loop() {}
  virtual void dump_config() {}
  virtual float get_setup_priority() const { return setup_priority::DATA; }
  // ESPHome's loop partition: a disabled component's loop() is not called.
  void enable_loop() { this->loop_enabled = !this->failed || this->loop_enabled; }
  void disable_loop() { this->loop_enabled = false; }
  void enable_loop_soon_any_context() {
    this->enable_pending = true;
    uds_loop_wakes_any_context();
  }
  // One main-loop pass for this component: the gateway's loop first, then this loop() if enabled.
  void call_loop() {
    uds_gateway_pass();
    if (this->enable_pending)
      this->enable_loop();
    this->enable_pending = false;
    if (this->loop_enabled)
      this->loop();
  }
  bool loop_enabled{true};
  bool enable_pending{false};
  void mark_failed(const char *) { failed = true; }
  void status_set_error(const char *) { error = true; }
  void status_set_warning() {
    if (!warning)
      warning_sets++;
    warning = true;
  }
  void status_clear_warning() {
    if (warning)
      warning_clears++;
    warning = false;
  }
  unsigned warning_sets{0};
  unsigned warning_clears{0};
  bool is_failed() const { return failed; }
  bool error{false};
  bool failed{false};
  bool warning{false};
};
class PollingComponent : public Component {
 public:
  virtual void update() {}
};
template<typename T> class Parented {
 public:
  void set_parent(T *parent) { this->parent_ = parent; }

 protected:
  T *parent_{nullptr};
};
template<typename... Ts> class Action {
 public:
  virtual void play(const Ts &...x) = 0;
};
template<typename Signature> class LazyCallbackManager {
 public:
  template<typename F> void add(F &&f) { callbacks.emplace_back(std::forward<F>(f)); }
  bool empty() const { return callbacks.empty(); }
  template<typename... Ts> void call(Ts... x) {
    for (auto &f : callbacks)
      f(x...);
  }
  std::vector<std::function<Signature>> callbacks;
};
struct TestApplication {
  uint32_t get_loop_component_start_time() const { return uds_test_now; }
};
inline TestApplication App;
namespace sensor {
struct Sensor {
  float state{NAN};
  unsigned publishes{0};
  void publish_state(float value) {
    state = value;
    publishes++;
  }
};
}  // namespace sensor
namespace text_sensor {
struct TextSensor {
  std::string state;
  void publish_state(const char *value) { state = value; }
};
}  // namespace text_sensor
namespace isotp {
enum class IsoTpError {
  TIMEOUT_FC,
  TIMEOUT_CF,
  WRONG_SEQUENCE,
  OVERFLOW_LOCAL,
  OVERFLOW_REMOTE,
  TX_STALLED,
  PORT_DOWN,
  RX_SUPERSEDED
};
struct MessageView {
  const uint8_t *data;
  uint16_t size;
};
class IsoTpConsumer {
 public:
  virtual void on_message(const MessageView &) = 0;
  virtual void on_error(IsoTpError) = 0;
  virtual void on_sent() {}
};
class IsoTpProtocol;
inline std::vector<IsoTpProtocol *> test_transports;
// The transport and, behind it, the gateway's per-port detection.
class IsoTpProtocol {
 public:
  IsoTpProtocol() { test_transports.push_back(this); }
  IsoTpProtocol(const IsoTpProtocol &) = delete;
  ~IsoTpProtocol() { test_transports.erase(std::find(test_transports.begin(), test_transports.end(), this)); }
  can_gateway::PortHealthNotifier<1> notifier;
  void set_port_edge_listener(can_gateway::PortHealthListener *l) { this->notifier.add(l); }
  bool reported_port_up() const { return this->notifier.reported_up(); }
  void gateway_pass() { this->notifier.update(this->port_health()); }
  can_gateway::PortHealth health{can_gateway::PortHealth::UP};
  bool tx_enabled{true};
  bool listen_only{false};
  can_gateway::PortHealth port_health() const {
    return can_gateway::port_tx_state(this->health, this->listen_only, this->tx_enabled);
  }
  bool can_transmit() const { return !this->listen_only; }
  unsigned sends_refused() const { return this->sends_refused_; }
  void set_consumer(IsoTpConsumer *c) { consumer = c; }
  uint16_t get_max_message_size() const { return capacity; }
  bool receiving() const { return rx_busy; }
  bool tx_started() const { return first_frame_accepted; }
  void complete_send() {
    busy = false;
    if (consumer != nullptr)
      consumer->on_sent();
  }
  bool send(const uint8_t *data, uint16_t size) {
    attempts++;
    if (listen_only || busy || size > capacity) {
      this->sends_refused_++;
      return false;
    }
    sent.emplace_back(data, data + size);
    first_frame_accepted = accept_first_frame;
    return true;
  }
  uint16_t capacity{512};
  bool busy{false};
  bool rx_busy{false};
  bool accept_first_frame{true};
  bool first_frame_accepted{false};
  unsigned attempts{0};
  unsigned sends_refused_{0};
  IsoTpConsumer *consumer{nullptr};
  std::vector<std::vector<uint8_t>> sent;
};
}  // namespace isotp
inline void uds_gateway_pass() {
  for (auto *tp : isotp::test_transports)
    tp->gateway_pass();
}
}  // namespace esphome
#define ESPHOME_LOG_TAG(name, value) static constexpr const char *name = value
#define ESP_LOGE(...) esphome::uds_test_log('E', __VA_ARGS__)
#define ESP_LOGW(...) esphome::uds_test_log('W', __VA_ARGS__)
#define ESP_LOGI(...) esphome::uds_test_log('I', __VA_ARGS__)
#define ESP_LOGD(...) esphome::uds_test_log('D', __VA_ARGS__)
#define ESP_LOGD_HEX(tag, data, len, max_bytes, format, ...) \
  do { \
    char hex[(max_bytes) * 3]; \
    for (size_t i = 0; i < (len); i++) \
      std::snprintf(hex + i * 3, 3, "%02X", (data)[i]); \
    for (size_t i = 1; i < (len); i++) \
      hex[i * 3 - 1] = ':'; \
    ESP_LOGD(tag, format, __VA_ARGS__, hex); \
  } while (0)
#define SUB_SENSOR(name) \
 protected: \
  ::esphome::sensor::Sensor *name##_sensor_{nullptr}; \
\
 public: \
  void set_##name##_sensor(::esphome::sensor::Sensor *s) { this->name##_sensor_ = s; }
#define ESP_LOGCONFIG(...) esphome::uds_test_log('C', __VA_ARGS__)
#define LOG_STR_LITERAL(x) x
#define LOG_STR(x) x
#define LOG_SENSOR(...) ((void) 0)
#define LOG_UPDATE_INTERVAL(...) ((void) 0)
#define TEMPLATABLE_VALUE(type, name) \
  struct { \
    template<typename... Args> type value(Args...) { return {}; } \
  } name##_;

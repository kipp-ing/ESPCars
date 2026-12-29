// S1 acceptance: execute production diagnostics with a recording driver boundary.
#include "gateway_core.h"
#include "harness.h"
#include <cinttypes>
#include <cstdlib>
#include <cmath>
#include <cstring>
#include <functional>
#ifdef USE_CAN_GATEWAY_TX_PRIORITY
#include <mutex>
#endif
#include <string>
#include <vector>

#define USE_SENSOR
#define USE_BINARY_SENSOR
#define USE_TEXT_SENSOR
#define USE_CAN_GATEWAY_OBSERVE
#define USE_CAN_GATEWAY_SNAPSHOT
#define USE_CAN_GATEWAY_LOG_TAP
#define CAN_GATEWAY_HAS_RX_TAPS
#define CAN_GATEWAY_INJECT_SLOTS 4
#define CAN_GATEWAY_TX_SLOTS 4
#define CAN_GATEWAY_MAX_OBSERVE_IDS 128
#define CAN_GATEWAY_OBSERVE_QUEUE_DEPTH 16
#define CAN_GATEWAY_LOG_TAP_DEPTH 4
#define CAN_GATEWAY_LOG_TAP_TX_DEPTH 4
#define CAN_GATEWAY_ID_STATS_MAX 16
#define ESP_LOGD(...) log_line(__VA_ARGS__)
#define ESP_LOGE(...) log_line(__VA_ARGS__)
#define ESP_LOGI(...) log_line(__VA_ARGS__)
#define ESP_LOGW(...) log_line(__VA_ARGS__)
#define LOG_STR_LITERAL(x) x
#define IRAM_ATTR
#ifdef USE_CAN_GATEWAY_TX_PRIORITY
#define portENTER_CRITICAL(x) (x)->lock()
#define portEXIT_CRITICAL(x) (x)->unlock()
#define portMUX_INITIALIZER_UNLOCKED \
  { \
  }
#else
#define portENTER_CRITICAL(x) ((void) (x))
#define portEXIT_CRITICAL(x) ((void) (x))
#define portMUX_INITIALIZER_UNLOCKED 0
#endif

namespace gateway_diagnostics_test {
using namespace esphome::can_gateway;
static constexpr const char *TAG = "gateway-test";
static uint32_t now_ms = 0;
static uint32_t millis() { return now_ms; }
#ifdef USE_CAN_GATEWAY_OBSERVE_TIMESTAMPS
static int64_t timer_us = 1234;
static unsigned timer_reads = 0;
static int64_t esp_timer_get_time() {
  timer_reads++;
  return timer_us++;
}
#else
static int64_t esp_timer_get_time() { return 1234; }
#endif
static std::vector<std::string> logs;
template<typename... Ts> void log_line(const char *, const char *format, Ts... args) {
  char text[512];
  if constexpr (sizeof...(args) == 0)
    std::snprintf(text, sizeof(text), "%s", format);
  else
    std::snprintf(text, sizeof(text), format, args...);
  logs.emplace_back(text);
}
[[maybe_unused]] static size_t matching(const std::string &text) {
  size_t found = 0;
  for (const auto &line : logs)
    found += line.find(text) != std::string::npos;
  return found;
}
namespace setup_priority {
constexpr float HARDWARE = 800;
}
struct Component {
  virtual void setup() {}
  virtual void loop() {}
  virtual void dump_config() {}
  virtual float get_setup_priority() const { return 0; }
};
struct PollingComponent : Component {
  virtual void update() {}
};
template<typename T> struct Entity {
  std::vector<T> samples;
  void publish_state(T value) { samples.push_back(value); }
};
namespace sensor {
using Sensor = Entity<float>;
}
namespace binary_sensor {
using BinarySensor = Entity<bool>;
}
namespace text_sensor {
using TextSensor = Entity<std::string>;
}
template<typename T> struct FixedVector : std::vector<T> {
  void init(size_t n) { this->reserve(n); }
};
template<typename T, size_t N> using StaticVector = std::vector<T>;
template<typename T> struct LazyCallbackManager;
template<> struct LazyCallbackManager<void()> {
  std::vector<std::function<void()>> callbacks;
  template<typename F> void add(F &&fn) { callbacks.emplace_back(std::forward<F>(fn)); }
  void call() {
    for (auto &fn : callbacks)
      fn();
  }
};
template<typename... Ts> struct Trigger {
  std::function<void(Ts...)> fired;  // a test may record what the automation would get
  void trigger(Ts... args) {
    if (this->fired)
      this->fired(args...);
  }
};
using TaskHandle_t = void *;
#ifdef USE_CAN_GATEWAY_TX_PRIORITY
using portMUX_TYPE = std::mutex;
#else
using portMUX_TYPE = int;
#endif
static TaskHandle_t current_task = nullptr;
static bool in_isr = false;
static TaskHandle_t xTaskGetCurrentTaskHandle() { return current_task; }
static bool xPortInIsrContext() { return in_isr; }
static constexpr int ESP_OK = 0, TWAI_ERROR_ACTIVE = 0, TWAI_ERROR_BUS_OFF = 1, TWAI_ERROR_PASSIVE = 2;
static constexpr int GPIO_NUM_NC = -1, GPIO_MODE_INPUT_OUTPUT_OD = 1;
using gpio_num_t = int;
static void gpio_set_direction(int, int) {}
using twai_node_handle_t = void *;
struct twai_frame_t {
  struct {
    uint32_t id = 0, trigger_time = 0;
    uint8_t dlc = 0;
    bool ide = false, rtr = false;
  } header;
  uint8_t *buffer = nullptr;
  uint8_t buffer_len = 0;
};
struct twai_tx_done_event_data_t {
  bool is_tx_success;
  const twai_frame_t *done_tx_frame;
};
struct twai_state_change_event_data_t {
  int new_sta;
};
using twai_error_flags_t = unsigned;
struct twai_onchip_node_config_t {
  struct {
    int tx, rx, quanta_clk_out, bus_off_indicator;
  } io_cfg;
  struct {
    uint32_t bitrate;
  } bit_timing;
  struct {
    bool enable_listen_only, enable_self_test;
  } flags;
  int fail_retry_cnt, tx_queue_depth, intr_priority;
};
static bool IRAM_ATTR on_tx_done_cb(twai_node_handle_t, const twai_tx_done_event_data_t *, void *);
struct twai_event_callbacks_t {
  int on_rx_done;
  decltype(&on_tx_done_cb) on_tx_done;
  int on_state_change, on_error;
};
static constexpr int on_rx_done_cb = 1, on_state_change_cb = 3, on_error_cb = 4;
struct twai_mask_filter_config_t {
  uint32_t id, mask;
  bool is_ext;
};
static std::function<void()> at_enable;
static int twai_new_node_onchip(twai_onchip_node_config_t *, void **out) {
  *out = reinterpret_cast<void *>(1);
  return ESP_OK;
}
static int twai_node_register_event_callbacks(void *, twai_event_callbacks_t *, void *) { return ESP_OK; }
static int twai_node_enable(void *) {
  if (at_enable)
    at_enable();
  return ESP_OK;
}
#ifdef USE_CAN_GATEWAY_TX_PRIORITY
static std::function<void()> recover_node;
#endif
static int twai_node_recover(void *) {
#ifdef USE_CAN_GATEWAY_TX_PRIORITY
  if (recover_node)
    recover_node();
#endif
  return ESP_OK;
}
static unsigned filter_calls = 0;
[[maybe_unused]] static int twai_node_config_mask_filter(void *, int, twai_mask_filter_config_t *) {
  ++filter_calls;
  return ESP_OK;
}
static int transmit_result = ESP_OK;
#ifdef USE_CAN_GATEWAY_TX_PRIORITY
static std::function<int(void *, twai_frame_t *)> submit_frame;
#endif
static int twai_node_transmit(void *node, twai_frame_t *frame, int) {
#ifdef USE_CAN_GATEWAY_TX_PRIORITY
  if (submit_frame)
    return submit_frame(node, frame);
#else
  (void) node;
  (void) frame;
#endif
  return transmit_result;
}
static uint8_t wire_data[8]{};
static uint8_t wire_dlc = 1;
static uint32_t wire_id = 0x100;
static bool wire_rtr = false;
#ifdef USE_CAN_GATEWAY_TX_PRIORITY
static std::function<void()> before_receive;
#endif
static int receive_result = ESP_OK;
static int twai_node_receive_from_isr(void *, twai_frame_t *out) {
  if (receive_result != ESP_OK)
    return receive_result;
#ifdef USE_CAN_GATEWAY_TX_PRIORITY
  if (before_receive)
    before_receive();
#endif
  out->header.id = wire_id;
  out->header.dlc = wire_dlc;
  out->header.rtr = wire_rtr;
  std::memcpy(out->buffer, wire_data, wire_dlc);
  return ESP_OK;
}
static void format_hex_pretty_to(char *out, size_t size, const uint8_t *data, size_t length, char) {
  for (size_t i = 0; i < length && size > 3; i++) {
    int n = std::snprintf(out, size, i + 1 == length ? "%02X" : "%02X ", data[i]);
    out += n;
    size -= n;
  }
}
class GatewayRoute;
class GatewayPort;
class CanGateway;
// Make fixture state accessible; the executed declarations and bodies are unchanged.
#ifdef USE_CAN_GATEWAY_OBSERVE_TX
static constexpr unsigned MALLOC_CAP_INTERNAL = 1, MALLOC_CAP_8BIT = 2;
static bool fail_tx_ring_allocation = false;
static void *heap_caps_malloc(size_t size, unsigned caps) {
  CHECK_EQ(caps, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  return fail_tx_ring_allocation ? nullptr : std::malloc(size);
}

using BaseType_t = int;
static constexpr BaseType_t pdFALSE = 0;
static unsigned tx_isr_wakes = 0, loop_wakes = 0;
static void wake_loop_isrsafe(BaseType_t *woken) {
  tx_isr_wakes++;
  *woken = 1;
}
#endif
#define protected public
#include "gateway_diagnostics_declarations.inc"
#include "gateway_patch_context.inc"
#undef protected
static bool counters_ok = true;
static uint16_t tec = 0, rec = 0;
bool GatewayPort::read_error_counters(uint16_t &t, uint16_t &r) const {
  t = tec;
  r = rec;
  return counters_ok;
}
// Unused virtuals need definitions because the real class vtables are emitted.
void CanGateway::setup() {}
void CanGateway::dump_config() {}
void CanGatewaySensorHub::dump_config() {}
#include "gateway_route_constructor.inc"
#include "gateway_port_start.inc"
#include "gateway_offload.inc"
#include "gateway_port_loop.inc"
#include "gateway_subscribe_qualified.inc"
#include "gateway_subscribe_all_qualified.inc"
#include "gateway_build_observation_.inc"
static void wake_loop_threadsafe() {
#ifdef USE_CAN_GATEWAY_OBSERVE_TX
  loop_wakes++;
#endif
}
void GatewayPort::wake_loop_from_isr_() {}  // ISR wake is covered in the forward fixture
#include "gateway_drain_observations_.inc"
#include "gateway_observe_frame.inc"
#include "gateway_rx.inc"
#include "gateway_receive_staging.inc"
#include "gateway_tap_shed.inc"
#ifdef USE_CAN_GATEWAY_OBSERVE_TX
#include "gateway_subscribe_tx.inc"
#include "gateway_drain_tx_observations.inc"
#include "gateway_observe_tx_frame.inc"
#endif
#include "gateway_tx_done.inc"
#include "gateway_tx_done_cb.inc"
#include "gateway_reclaim.inc"
#ifdef USE_CAN_GATEWAY_TX_PRIORITY
#include "gateway_inject.inc"
#include "gateway_state_change.inc"
#include "gateway_tx_kick.inc"
#include "gateway_tx_drop.inc"
#endif
#include "gateway_sensor_update.inc"
#include "gateway_decode_sensor.inc"
#include "gateway_decode_binary.inc"
#include "gateway_decode_text.inc"
#ifdef USE_CAN_GATEWAY_STATS
#include "gateway_log_statistics.inc"
#include "gateway_log_id_arm.inc"
#include "gateway_log_id_step.inc"
#endif
#include "gateway_gateway_loop.inc"

// Production has no teardown (firmware lifetime). The fixture releases boot allocations.
struct Port : GatewayPort {
  Port() : GatewayPort(0, 3, 2, 125000) {}
  ~Port() {
    delete observe_ring_;
    delete subscribed_set_;
    delete snapshot_ring_;
    delete log_tap_ring_;
    delete log_tap_tx_ring_;
#ifdef USE_CAN_GATEWAY_OBSERVE_TX
    if (observe_tx_ring_ != nullptr) {
      observe_tx_ring_->~TxObservationRing();
      std::free(observe_tx_ring_);
    }
#endif
#ifdef USE_CAN_GATEWAY_ID_STATS
    delete id_timing_;
#endif
  }
};

}  // namespace gateway_diagnostics_test

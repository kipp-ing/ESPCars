// Production setup/control methods against a small TWAI/FreeRTOS boundary.
#include "gateway_core.h"
#include "harness.h"
#include <functional>
#include <atomic>
#include <cinttypes>
#include <cstring>
#include <thread>
#include <cstdio>
#include <string>
#include <vector>

#define USE_BINARY_SENSOR
#define USE_CAN_GATEWAY_ISR_HOOK
#define USE_CAN_GATEWAY_SNAPSHOT
#define IRAM_ATTR
#define CAN_GATEWAY_INJECT_SLOTS 4
#define ESP_LOGD(...) debug(__VA_ARGS__)
#define ESP_LOGE(...) log_error(__VA_ARGS__)
#define ESP_LOGI(...) info(__VA_ARGS__)
#define ESP_LOGW(...) warn(__VA_ARGS__)
#define LOG_STR(reason) reason
#define portENTER_CRITICAL(mux) enter_critical(mux)
#define portEXIT_CRITICAL(mux) ((void) (mux))

#ifdef CAN_GATEWAY_TWAI_FD
#define CAN_GATEWAY_ENABLE_WAITS_FOR_BUS
#endif

namespace gateway_port_test {
using namespace esphome::can_gateway;
static unsigned warnings = 0, debug_logs = 0;
static std::atomic<uint8_t> *switch_off_on_enter = nullptr;
static unsigned critical_entries = 0;
static std::atomic<uint8_t> *bus_off_on_enter = nullptr;
static void enter_critical(int *) {
  ++critical_entries;
  if (bus_off_on_enter)
    bus_off_on_enter->store(1, std::memory_order_relaxed);
  if (switch_off_on_enter) {
    // Real other-core writer completes before admission's critical-section re-read.
    std::thread writer([] { switch_off_on_enter->store(false, std::memory_order_relaxed); });
    writer.join();
  }
}
template<typename... Ts> void debug(const char *, const char *, Ts...) { ++debug_logs; }
static constexpr const char *TAG = "gateway-test";
static std::vector<std::string> warning_text, info_text, error_text;
template<typename... Ts> void capture(std::vector<std::string> &target, const char *format, Ts... args) {
  char text[256];
  std::snprintf(text, sizeof(text), format, args...);
  target.emplace_back(text);
}
template<typename... Ts> void warn(const char *, const char *format, Ts... args) {
  ++warnings;
  capture(warning_text, format, args...);
}
template<typename... Ts> void log_error(const char *, const char *format, Ts... args) {
  capture(error_text, format, args...);
}
template<typename... Ts> void info(const char *, const char *format, Ts... args) {
  capture(info_text, format, args...);
}
static uint32_t now_ms = 2000;
static uint32_t millis() { return now_ms; }
using TaskHandle_t = std::thread::id;
static TaskHandle_t xTaskGetCurrentTaskHandle() { return std::this_thread::get_id(); }
static bool xPortInIsrContext() { return false; }
static constexpr int ESP_OK = 0;
static constexpr int TWAI_ERROR_ACTIVE = 0;
static constexpr int TWAI_ERROR_BUS_OFF = 1;
static constexpr int TWAI_ERROR_WARNING = 2, TWAI_ERROR_PASSIVE = 3;
static constexpr int GPIO_NUM_NC = -1;
static constexpr int GPIO_MODE_INPUT_OUTPUT_OD = 1;
using gpio_num_t = int;
static void gpio_set_direction(int, int) {}
struct Node {
  unsigned index = 0;
};
using twai_node_handle_t = Node *;
struct twai_frame_t {
  struct {
    uint32_t id = 0;
    bool ide = false, rtr = false;
    uint8_t dlc = 0;
  } header;
  uint8_t *buffer = nullptr;
  uint8_t buffer_len = 0;
};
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
struct twai_event_callbacks_t {
  int on_rx_done, on_tx_done, on_state_change, on_error;
};
static constexpr int on_rx_done_cb = 1, on_tx_done_cb = 2, on_state_change_cb = 3, on_error_cb = 4;
struct twai_mask_filter_config_t {
  uint32_t id = 0, mask = 0;
  bool is_ext = false;
};
static Node nodes[2] = {{0}, {1}};
static unsigned nodes_created = 0;
static int fail_step = 0;
static unsigned enable_calls = 0;
static unsigned fail_enable_at = 1;
static unsigned submissions = 0, disabled = 0, filter_calls = 0;
static twai_mask_filter_config_t installed_filter;
static twai_onchip_node_config_t node_config;
static twai_frame_t submitted_header;
static uint8_t submitted_payload[8]{};
static unsigned recovery_calls = 0;
#ifdef CAN_GATEWAY_ENABLE_WAITS_FOR_BUS
#include "gateway_twaifd_stub.inc"
#endif
static int twai_new_node_onchip(twai_onchip_node_config_t *config, twai_node_handle_t *out) {
  if (fail_step == 1)
    return -1;
  node_config = *config;
  *out = &nodes[nodes_created++ % 2];
  return ESP_OK;
}
static int twai_node_register_event_callbacks(Node *, twai_event_callbacks_t *, void *) {
  return fail_step == 2 ? -1 : ESP_OK;
}
static int twai_node_enable(Node *node) {
#ifdef CAN_GATEWAY_ENABLE_WAITS_FOR_BUS
  driver_enable(node->index);
#else
  (void) node;
#endif
  return fail_step == 3 && ++enable_calls == fail_enable_at ? -1 : ESP_OK;
}
static int twai_node_disable(Node *) {
  disabled++;
  return ESP_OK;
}
static int twai_node_recover(Node *) {
  ++recovery_calls;
  return ESP_OK;
}
static int transmit_result = ESP_OK;
static int twai_node_transmit(Node *, twai_frame_t *frame, int timeout) {
  CHECK_EQ(timeout, 0);
  submitted_header = *frame;
  std::memcpy(submitted_payload, frame->buffer, frame->buffer_len);
  submissions++;
  return transmit_result;
}
static int twai_node_config_mask_filter(Node *, int, twai_mask_filter_config_t *filter) {
  filter_calls++;
  installed_filter = *filter;
  return ESP_OK;
}
namespace binary_sensor {
struct BinarySensor {
  std::vector<bool> samples;
  std::function<void()> on_publish;
  void publish_state(bool value) {
    this->samples.push_back(value);
    if (this->on_publish)
      this->on_publish();
  }
};
}  // namespace binary_sensor
struct Callback {
  unsigned calls = 0;
  void call() { ++calls; }
};
struct twai_state_change_event_data_t {
  uint8_t new_sta;
};
struct GatewayPort;
struct GatewayRoute {
  GatewayPort *from_ = nullptr;
  GatewayPort *to_ = nullptr;
  RouteTable table_{};
  std::vector<RuleEntry> rules_;
  bool observed_ = false;
};
struct TxSlot {
  twai_frame_t frame{};
  uint8_t payload[8]{};
  GatewayPort *port = nullptr;
  uint8_t index = 0;
};
using IsrFrameHook = void (*)(void *, uint32_t, uint32_t, bool, bool, uint8_t, const uint8_t *);
struct GatewayPort {
  bool start_(GatewayRoute *, const std::atomic<uint8_t> *, uint8_t);
  bool enable_();
#ifdef CAN_GATEWAY_ENABLE_WAITS_FOR_BUS
#include "gateway_join_limits.inc"
  bool join_bus_();
  bool retry_start_();
  bool waiting_for_bus_ = false;
#endif
  void try_hw_filter_offload_(const GatewayRoute *);
  bool inject(uint32_t, bool, bool, const uint8_t *, uint8_t);
  bool inject_task_(uint32_t, bool, bool, const uint8_t *, uint8_t, bool * = nullptr);
  void loop_(uint32_t);
  void handle_state_change_isr(const twai_state_change_event_data_t *);
  SnapshotRing<4> *snapshot_ring_ = nullptr;
  std::atomic<uint8_t> running_{0};
#include "gateway_health.inc"
  bool is_bus_off() const { return this->state_.load() == TWAI_ERROR_BUS_OFF; }
  bool read_error_counters(uint16_t &, uint16_t &) const { return false; }
  bool owns_slot_(const TxSlot *slot) const {
    return slot->port == this && slot->index < 4 && &inject_slots_[slot->index] == slot &&
           inject_pool_.is_used(slot->index);
  }
  void reclaim_orphan_(TxSlot *slot) { this->inject_pool_.release(slot->index); }
  uint8_t index_ = 0, tx_queue_depth_ = 8;
  int8_t rx_pin_ = 1, tx_pin_ = 2;
  uint32_t bit_rate_ = 500000;
  bool listen_only_ = false, self_test_ = false, open_drain_tx_ = false, hw_filter_engaged_ = false;
  Node *node_ = nullptr;
  TaskHandle_t loop_task_{};
  const std::atomic<uint8_t> *gateway_enabled_ = nullptr;
  std::atomic<uint8_t> state_{TWAI_ERROR_ACTIVE};
  uint8_t last_loop_state_ = TWAI_ERROR_ACTIVE;
  RecoveryBackoff backoff_;
  Callback bus_off_callback_, recovered_callback_;
  binary_sensor::BinarySensor *bus_off_sensor_ = nullptr;
  std::atomic<bool> bus_off_head_halted_{false};
  GatewayRoute *route_out_ = nullptr;
  SlotPool<4> inject_pool_;
  TxSlot inject_slots_[4];
  OutstandingTracker<TxSlot *, 16> outstanding_;
  int mux_ = 0;
#include "gateway_tx_pending.inc"
#include "gateway_tx_submit.inc"
#include "gateway_tx_admit.inc"
  PortCounters counters_;
  std::atomic<uint32_t> last_inject_warn_ms_{0};
  std::atomic<uint32_t> last_inject_off_ms_{0};
  uint32_t last_err_poll_ms_ = 0;
  static constexpr uint32_t ERR_POLL_INTERVAL_MS = 500;
  bool err_counters_seeded_ = false;
  uint16_t last_tec_ = 0, last_rec_ = 0;
  IsrFrameHook isr_frame_hook_ = nullptr;
  void *isr_frame_hook_ctx_ = nullptr;
};
struct CanGateway {
  void setup();
  void publish_ports_();
#ifdef CAN_GATEWAY_ENABLE_WAITS_FOR_BUS
  void retry_waiting_ports_(uint32_t);
  uint32_t last_join_ms_ = 0;
  const char *error = nullptr;
  void status_set_error(const char *reason) { this->error = reason; }
  void status_clear_error() { this->error = nullptr; }
#endif
  void mark_failed(const char *reason = nullptr) {
    this->failed = true;
    this->failure_reason = reason;
  }
  std::vector<GatewayPort *> ports_;
  std::vector<GatewayRoute *> routes_;
  std::atomic<uint8_t> enabled_{1};
  uint8_t interrupt_priority_ = 2;
  bool failed = false;
  const char *failure_reason = nullptr;
};
#include "gateway_port_start.inc"
#include "gateway_offload.inc"
#include "gateway_inject.inc"
#include "gateway_port_loop.inc"
#include "gateway_state_change.inc"
#include "gateway_setup.inc"
#ifdef CAN_GATEWAY_ENABLE_WAITS_FOR_BUS
#include "gateway_port_join.inc"
#include "gateway_retry_waiting.inc"
#endif

TEST(gateway_inject_pool_exhaustion_preserves_submissions) {
  GatewayPort port;
  CanGateway gateway;
  gateway.ports_ = {&port};
  gateway.setup();
  port.tx_queue_depth_ = 8;
  submissions = 0;
  warning_text.clear();
  for (unsigned i = 0; i < 4; ++i)
    CHECK(port.inject(0x123, false, false, nullptr, 0));
  bool backpressure = false;
  CHECK(!port.inject_task_(0x124, false, false, nullptr, 0, &backpressure));
  CHECK(backpressure);
  CHECK_EQ(port.counters_.inject_refused.load(), 1u);
  CHECK_EQ(submissions, 4u);
  CHECK_EQ(port.outstanding_.size(), 4);
  CHECK_EQ(port.counters_.injected.load(), 4u);
  CHECK(warning_text.size() == 1 && warning_text.front().find("no inject slot free") != std::string::npos);
}

TEST(gateway_inject_rejects_other_task_before_touching_tracker) {
  fail_step = 0;
  submissions = 0;
  warnings = 0;
  GatewayPort port;
  CanGateway gateway;
  gateway.ports_ = {&port};
  gateway.setup();
  // Real thread stands in for a task on the other core. Even with spare
  // slots/queue capacity it must fail before driver/tracker mutation.
  bool accepted = true;
  std::thread other([&]() { accepted = port.inject(0x100, false, false, nullptr, 0); });
  other.join();
  CHECK(!accepted);
  CHECK_EQ(submissions, 0u);
  CHECK_EQ(port.outstanding_.size(), 0u);
  for (uint8_t i = 0; i < 4; i++)
    CHECK(!port.inject_pool_.is_used(i));
  CHECK_EQ(warnings, 1u);
  CHECK(port.inject(0x100, false, false, nullptr, 0));
  CHECK_EQ(submissions, 1u);
  CHECK_EQ(port.outstanding_.size(), 1u);
}

TEST(gateway_hook_disables_offload_for_route_rejected_id) {
  GatewayPort port;
  GatewayRoute route;
  route.table_.default_drop = true;
  route.rules_.push_back({0x100, MAX_STANDARD_ID, 0});
  filter_calls = 0;
  port.try_hw_filter_offload_(&route);
  CHECK_EQ(filter_calls, 1u);  // no hook: existing offload still works
  port.hw_filter_engaged_ = false;
  unsigned received = 0;
  port.isr_frame_hook_ = [](void *ctx, uint32_t, uint32_t id, bool, bool, uint8_t, const uint8_t *) {
    if (id == 0x200)
      ++*static_cast<unsigned *>(ctx);
  };
  port.isr_frame_hook_ctx_ = &received;
  filter_calls = 0;
  port.try_hw_filter_offload_(&route);
  CHECK_EQ(filter_calls, 0u);
  // Model the hardware admission in front of the existing tested RX hook:
  // an installed filter would prevent the callback from ever seeing 0x200.
  if (!port.hw_filter_engaged_ || (0x200 & installed_filter.mask) == installed_filter.id)
    port.isr_frame_hook_(port.isr_frame_hook_ctx_, 0, 0x200, false, false, 0, nullptr);
  CHECK_EQ(received, 1u);
}

TEST(gateway_bus_off_initial_state_and_recovery_are_published) {
  fail_step = 0;
  GatewayPort port;
  binary_sensor::BinarySensor sensor;
  port.bus_off_sensor_ = &sensor;
  std::atomic<uint8_t> enabled{true};
  CHECK(port.start_(nullptr, &enabled, 2));
  CHECK(!port.waiting_for_bus());
  CHECK_EQ(sensor.samples.size(), 1u);
  if (!sensor.samples.empty())
    CHECK_EQ(sensor.samples.front(), false);
  port.state_.store(TWAI_ERROR_BUS_OFF);
  port.loop_(1);
  port.state_.store(TWAI_ERROR_ACTIVE);
  port.loop_(2);
  CHECK_EQ(sensor.samples.size(), 3u);
  if (sensor.samples.size() == 3) {
    CHECK_EQ(sensor.samples[1], true);
    CHECK_EQ(sensor.samples[2], false);
  }
}

TEST(gateway_start_failure_persists_reason_and_never_wires_routes) {
  CanGateway empty;
  empty.setup();
  CHECK(empty.failed);
  GatewayPort first, second;
  second.index_ = 1;
  GatewayRoute a, b;
  a.from_ = b.from_ = &first;
  CanGateway duplicate;
  duplicate.ports_ = {&first, &second};
  duplicate.routes_ = {&a, &b};
  duplicate.setup();
  CHECK(duplicate.failed);
  CHECK_EQ(first.health(), PortHealth::NOT_RUNNING);
  CHECK_EQ(second.health(), PortHealth::NOT_RUNNING);
  CHECK(first.route_out_ == nullptr);
  CHECK(second.route_out_ == nullptr);
  for (int step : {1, 2, 3}) {
    fail_step = step;
    enable_calls = 0;
    disabled = 0;
    fail_enable_at = 2;
    GatewayPort port, first;
    first.index_ = 0;
    port.index_ = 1;
    binary_sensor::BinarySensor sensor;
    port.bus_off_sensor_ = &sensor;
    CanGateway gateway;
    gateway.ports_ = {&first, &port};
    GatewayRoute route;
    route.from_ = &first;
    route.to_ = &port;
    gateway.routes_ = {&route};
    gateway.setup();
    CHECK(gateway.failed);
    CHECK(gateway.failure_reason != nullptr);
    CHECK(port.route_out_ == nullptr);
    CHECK(first.route_out_ == nullptr);
    CHECK_EQ(port.health(), PortHealth::NOT_RUNNING);
    CHECK_EQ(first.health(), PortHealth::NOT_RUNNING);
    if (step == 3) {
      CHECK(first.node_ != nullptr);
      CHECK_EQ(disabled, 1u);
    }
    CHECK(sensor.samples.empty());
  }
  fail_step = 0;
}
}  // namespace gateway_port_test

namespace gateway_port_test {
TEST(gateway_admission_counts_mounted_and_queued_together) {
  fail_step = 0;
  submissions = 0;
  warning_text.clear();
  GatewayPort port;
  CanGateway gateway;
  gateway.ports_ = {&port};
  gateway.setup();
  port.tx_queue_depth_ = 3;
  TxSlot forwarded;
  CHECK(port.outstanding_.push(&forwarded));  // already mounted by the driver
  CHECK(port.inject(0x100, false, false, nullptr, 0));
  CHECK(port.inject(0x101, false, false, nullptr, 0));
  bool backpressure = false;
  CHECK(!port.inject_task_(0x102, false, false, nullptr, 0, &backpressure));
  CHECK(backpressure);
  CHECK_EQ(port.counters_.inject_refused.load(), 1u);
  CHECK_EQ(port.outstanding_.size(), 3);
  CHECK_EQ(port.inject_pool_.in_use(), 2);
  CHECK_EQ(submissions, 2);
  // The occupancy gate refused before the driver was called: the queue is full.
  CHECK_EQ(warning_text.size(), 1u);
  if (!warning_text.empty())
    CHECK(warning_text.back().find("inject failed (tx queue full)") != std::string::npos);
}

// #171 (D9): the occupancy gate passed and the driver itself refused. The cause may
// be a full driver queue or a node that is not ready, so the log names the
// driver, not the queue.
TEST(gateway_inject_driver_refusal_logs_driver_not_queue) {
  fail_step = 0;
  submissions = 0;
  warning_text.clear();
  GatewayPort port;
  CanGateway gateway;
  gateway.ports_ = {&port};
  gateway.setup();
  transmit_result = -1;
  for (int i = 0; i < 3; i++) {
    bool backpressure = true;
    CHECK(!port.inject_task_(0x100, false, false, nullptr, 0, &backpressure));
    CHECK(!backpressure);
  }
  transmit_result = ESP_OK;
  CHECK_EQ(submissions, 3u);
  CHECK_EQ(port.counters_.inject_refused.load(), 3u);
  CHECK_EQ(port.inject_pool_.in_use(), 0u);
  CHECK_EQ(port.outstanding_.size(), 0u);
  CHECK_EQ(port.counters_.injected.load(), 0u);
  CHECK_EQ(warning_text.size(), 1u);
  if (!warning_text.empty()) {
    CHECK(warning_text.back().find("driver refused: queue full or not ready") != std::string::npos);
    CHECK(warning_text.back().find("tx queue full") == std::string::npos);
  }
}
}  // namespace gateway_port_test

namespace gateway_port_test {
TEST(gateway_health_follows_setup_and_bus_off) {
  fail_step = 0;
  GatewayPort port;
  CanGateway gateway;
  gateway.ports_ = {&port};
  CHECK_EQ(port.health(), PortHealth::NOT_RUNNING);
  gateway.setup();
  CHECK_EQ(port.health(), PortHealth::UP);
  CHECK(port.operational());
  port.state_.store(TWAI_ERROR_BUS_OFF);
  CHECK_EQ(port.health(), PortHealth::BUS_OFF);
  CHECK(!port.operational());
  port.state_.store(TWAI_ERROR_ACTIVE);
  CHECK_EQ(port.health(), PortHealth::UP);
  gateway.enabled_.store(false);
  CHECK(port.operational());
  port.listen_only_ = true;
  CHECK(port.operational());
}
TEST(gateway_inject_refused_before_running) {
  for (int step : {0, 3}) {
    fail_step = step;
    enable_calls = 0;
    fail_enable_at = 2;
    submissions = 0;
    GatewayPort first, second;
    second.index_ = 1;
    first.loop_task_ = xTaskGetCurrentTaskHandle();
    CHECK(!first.inject(0x100, false, false, nullptr, 0));
    CHECK_EQ(submissions, 0u);
    CHECK_EQ(first.outstanding_.size(), 0u);
    CanGateway gateway;
    gateway.ports_ = {&first, &second};
    gateway.setup();
    CHECK_EQ(first.inject(0x100, false, false, nullptr, 0), step == 0);
    CHECK_EQ(submissions, step == 0 ? 1u : 0u);
    CHECK_EQ(first.outstanding_.size(), step == 0 ? 1u : 0u);
  }
  fail_step = 0;
}

TEST(gateway_inject_before_start_reports_wrong_task_after_start_not_running) {
  fail_step = 3;
  enable_calls = 0;
  fail_enable_at = 2;
  submissions = 0;
  GatewayPort first, second;
  second.index_ = 1;
  warning_text.clear();
  CHECK(!first.inject(0x100, false, false, nullptr, 0));
  CHECK_EQ(warning_text.size(), 1u);
  if (!warning_text.empty())
    CHECK(warning_text.back().find(inject_refusal_str(InjectRefusal::WRONG_TASK)) != std::string::npos);
  CHECK_EQ(submissions, 0u);
  CanGateway gateway;
  gateway.ports_ = {&first, &second};
  gateway.setup();
  CHECK(gateway.failed);
  // start_ ran, so the task gate now passes; failed setup keeps running_ false.
  first.last_inject_warn_ms_.store(0);
  warning_text.clear();
  CHECK(!first.inject(0x100, false, false, nullptr, 0));
  CHECK_EQ(warning_text.size(), 1u);
  if (!warning_text.empty())
    CHECK(warning_text.back().find("port not running") != std::string::npos);
  CHECK_EQ(submissions, 0u);
  CHECK_EQ(first.outstanding_.size(), 0u);
  fail_step = 0;
}
}  // namespace gateway_port_test

namespace gateway_port_test {
TEST(gateway_inject_refused_while_switch_off) {
  fail_step = 0;
  submissions = warnings = debug_logs = 0;
  GatewayPort port;
  CanGateway gateway;
  gateway.ports_ = {&port};
  gateway.setup();
  gateway.enabled_.store(false);
  CHECK(!port.inject(0x100, false, false, nullptr, 0));
  CHECK_EQ(submissions, 0u);
  CHECK_EQ(port.outstanding_.size(), 0u);
  CHECK_EQ(port.inject_pool_.in_use(), 0u);
  CHECK_EQ(port.counters_.injected.load(), 0u);
  CHECK_EQ(warnings, 0u);
  CHECK_EQ(debug_logs, 1u);
  // Same 1 s throttle applies to the operator-state DEBUG line.
  CHECK(!port.inject(0x100, false, false, nullptr, 0));
  CHECK_EQ(debug_logs, 1u);
  gateway.enabled_.store(true);
  CHECK(port.inject(0x100, false, false, nullptr, 0));
  CHECK_EQ(submissions, 1u);
}
TEST(gateway_inject_switch_rechecked_in_critical_section) {
  fail_step = 0;
  submissions = warnings = debug_logs = 0;
  GatewayPort port;
  CanGateway gateway;
  gateway.ports_ = {&port};
  gateway.setup();
  switch_off_on_enter = &gateway.enabled_;
  CHECK(!port.inject(0x100, false, false, nullptr, 0));
  switch_off_on_enter = nullptr;
  CHECK_EQ(submissions, 0u);
  CHECK_EQ(port.outstanding_.size(), 0u);
  CHECK_EQ(port.inject_pool_.in_use(), 0u);
  CHECK_EQ(port.counters_.injected.load(), 0u);
  CHECK_EQ(warnings, 0u);
  CHECK_EQ(debug_logs, 1u);
}
TEST(gateway_inject_null_switch_is_off) {
  fail_step = 0;
  submissions = warnings = 0;
  GatewayPort port;
  CHECK(port.start_(nullptr, nullptr, 2));  // Deliberate fail-closed fault injection.
  port.running_.store(1);                   // setup() would; isolate the switch gate from NOT_RUNNING.
  CHECK(!port.inject(0x100, false, false, nullptr, 0));
  CHECK_EQ(submissions, 0u);
  CHECK_EQ(port.inject_pool_.in_use(), 0u);
  CHECK_EQ(port.outstanding_.size(), 0u);
  CHECK_EQ(warnings, 0u);
  CHECK_EQ(port.tx_state(), PortHealth::TX_OFF);
}
TEST(gateway_tx_state_follows_switch_health_unchanged) {
  fail_step = 0;
  GatewayPort port;
  CanGateway gateway;
  gateway.ports_ = {&port};
  gateway.setup();
  CHECK(port.tx_ready());
  gateway.enabled_.store(false);
  CHECK_EQ(port.health(), PortHealth::UP);
  CHECK(port.operational());
  CHECK_EQ(port.tx_state(), PortHealth::TX_OFF);
  CHECK(!port.tx_ready());
  port.state_.store(TWAI_ERROR_BUS_OFF);
  CHECK_EQ(port.health(), PortHealth::BUS_OFF);
  CHECK_EQ(port.tx_state(), PortHealth::BUS_OFF);
  port.running_.store(0);
  CHECK_EQ(port.tx_state(), PortHealth::NOT_RUNNING);
}
TEST(gateway_tx_state_listen_only_ignores_switch) {
  fail_step = 0;
  submissions = 0;
  GatewayPort port;
  port.listen_only_ = true;
  CanGateway gateway;
  gateway.ports_ = {&port};
  gateway.setup();
  gateway.enabled_.store(false);
  // A listen-only port never transmits: the switch must not pause its passive consumers.
  CHECK_EQ(port.tx_state(), PortHealth::UP);
  CHECK(port.tx_ready());
  port.state_.store(TWAI_ERROR_BUS_OFF);
  CHECK_EQ(port.tx_state(), PortHealth::BUS_OFF);
  port.state_.store(TWAI_ERROR_ACTIVE);
  // inject still refuses it, before the switch gate.
  CHECK(!port.inject(0x100, false, false, nullptr, 0));
  gateway.enabled_.store(true);
  CHECK(!port.inject(0x100, false, false, nullptr, 0));
  CHECK_EQ(submissions, 0u);
}
TEST(gateway_inject_switch_off_refused_before_slot_acquisition) {
  fail_step = 0;
  submissions = 0;
  GatewayPort port;
  CanGateway gateway;
  gateway.ports_ = {&port};
  gateway.setup();
  gateway.enabled_.store(false);
  critical_entries = 0;
  // The early gate refuses: no slot is acquired, so the critical section is never entered.
  for (int i = 0; i < 3; i++)
    CHECK(!port.inject(0x100, false, false, nullptr, 0));
  CHECK_EQ(critical_entries, 0u);
  CHECK_EQ(submissions, 0u);
  gateway.enabled_.store(true);
  CHECK(port.inject(0x100, false, false, nullptr, 0));
  CHECK_EQ(critical_entries, 1u);
}
TEST(gateway_inject_switch_off_debug_does_not_mask_warn) {
  fail_step = 0;
  submissions = warnings = debug_logs = 0;
  GatewayPort port;
  CanGateway gateway;
  gateway.ports_ = {&port};
  gateway.setup();
  gateway.enabled_.store(false);
  // Cyclic-style refusals while off: one DEBUG line per second.
  for (int i = 0; i < 5; i++)
    CHECK(!port.inject(0x100, false, false, nullptr, 0));
  CHECK_EQ(debug_logs, 1u);
  CHECK_EQ(warnings, 0u);
  CHECK_EQ(port.counters_.inject_refused.load(), 0u);
  // A WRONG_TASK refusal in the same second still warns.
  bool accepted = true;
  std::thread other([&]() { accepted = port.inject(0x100, false, false, nullptr, 0); });
  other.join();
  CHECK(!accepted);
  CHECK_EQ(warnings, 1u);
  CHECK(!port.inject(0x100, false, false, nullptr, 0));
  CHECK_EQ(debug_logs, 1u);
  CHECK_EQ(port.counters_.inject_refused.load(), 1u);
}
TEST(gateway_inject_warn_does_not_mask_switch_off_debug) {
  fail_step = 0;
  warnings = debug_logs = 0;
  GatewayPort port;
  CanGateway gateway;
  gateway.ports_ = {&port};
  gateway.setup();
  // A WARN-class refusal (WRONG_TASK) first, then a switch-off refusal in the same second.
  bool accepted = true;
  std::thread other([&]() { accepted = port.inject(0x100, false, false, nullptr, 0); });
  other.join();
  CHECK(!accepted);
  CHECK_EQ(warnings, 1u);
  gateway.enabled_.store(false);
  CHECK(!port.inject(0x100, false, false, nullptr, 0));
  CHECK_EQ(debug_logs, 1u);
  CHECK_EQ(warnings, 1u);
}
TEST(gateway_inject_switch_off_debug_does_not_mask_cannot_transmit) {
  fail_step = 0;
  warnings = debug_logs = 0;
  GatewayPort port;
  CanGateway gateway;
  gateway.ports_ = {&port};
  gateway.setup();
  gateway.enabled_.store(false);
  CHECK(!port.inject(0x100, false, false, nullptr, 0));
  CHECK_EQ(debug_logs, 1u);
  port.listen_only_ = true;  // CANNOT_TRANSMIT outranks the switch.
  CHECK(!port.inject(0x100, false, false, nullptr, 0));
  CHECK_EQ(warnings, 1u);
}
}  // namespace gateway_port_test

namespace gateway_port_test {
TEST(gateway_inject_header_masks_clamps_and_zeroes_rtr_payload) {
  for (bool extended : {false, true}) {
    for (bool rtr : {false, true}) {
      fail_step = 0;
      submissions = 0;
      GatewayPort port;
      CanGateway gateway;
      gateway.ports_ = {&port};
      gateway.setup();
      uint8_t data[9]{1, 2, 3, 4, 5, 6, 7, 8, 9};
      CHECK(port.inject(0xFFFFFFFF, extended, rtr, data, 9));
      CHECK_EQ(submissions, 1u);
      CHECK_EQ(submitted_header.header.id, extended ? MAX_EXTENDED_ID : MAX_STANDARD_ID);
      CHECK_EQ(submitted_header.header.ide, extended);
      CHECK_EQ(submitted_header.header.rtr, rtr);
      CHECK_EQ(submitted_header.header.dlc, rtr ? 0u : 8u);
      CHECK_EQ(submitted_header.buffer_len, rtr ? 0u : 8u);
      if (!rtr)
        CHECK_BYTES(submitted_payload, data, 8);
      CHECK_EQ(port.counters_.injected.load(), 1u);
    }
  }
}

TEST(gateway_inject_bus_off_rechecked_inside_critical_section) {
  fail_step = 0;
  submissions = 0;
  warning_text.clear();
  GatewayPort port;
  CanGateway gateway;
  gateway.ports_ = {&port};
  gateway.setup();
  bus_off_on_enter = &port.state_;
  CHECK(!port.inject(0x100, false, false, nullptr, 0));
  bus_off_on_enter = nullptr;
  CHECK_EQ(submissions, 0u);
  CHECK_EQ(port.inject_pool_.in_use(), 0u);
  CHECK_EQ(port.outstanding_.size(), 0u);
  CHECK_EQ(port.counters_.injected.load(), 0u);
  CHECK_EQ(warning_text.size(), 1u);
  if (!warning_text.empty())
    CHECK(warning_text.back().find("bus off") != std::string::npos);
}

TEST(gateway_start_config_preserves_retry_and_controller_modes) {
  fail_step = 0;
  for (int mode = 0; mode < 3; ++mode) {
    GatewayPort port;
    std::atomic<uint8_t> enabled{true};
    port.listen_only_ = mode == 1;
    port.self_test_ = mode == 2;
    CHECK(port.start_(nullptr, &enabled, 2));
    CHECK_EQ(node_config.fail_retry_cnt, -1);
    CHECK_EQ(node_config.flags.enable_listen_only, mode == 1);
    CHECK_EQ(node_config.flags.enable_self_test, mode == 2);
    CHECK_EQ(node_config.intr_priority, 2);
  }
}

TEST(gateway_offload_each_runtime_disqualifier_blocks_filter) {
  for (int reason = 0; reason < 8; ++reason) {
    GatewayPort port;
    GatewayRoute route;
    SnapshotRing<4> snapshots;
    route.table_.default_drop = true;
    route.rules_.push_back({0x100, MAX_STANDARD_ID, 0});
    if (reason == 0)
      port.snapshot_ring_ = &snapshots;
    if (reason == 1)
      route.observed_ = true;
    if (reason == 2)
      route.table_.default_drop = false;
    if (reason == 3)
      route.rules_.clear();
    if (reason == 4)
      route.rules_.push_back({0x200, MAX_STANDARD_ID, 0});
    if (reason == 5)
      route.rules_[0].flags = RULE_FLAG_DROP;
    if (reason == 6)
      route.rules_[0].flags = RULE_FLAG_CHECK_RTR;
    filter_calls = 0;
    port.try_hw_filter_offload_(reason == 7 ? nullptr : &route);
    CHECK_EQ(filter_calls, 0u);
    CHECK(!port.hw_filter_engaged_);
  }
}

TEST(gateway_state_isr_defers_bus_off_and_recovery_effects_to_loop) {
  fail_step = 0;
  warning_text.clear();
  info_text.clear();
  GatewayPort port;
  port.index_ = 7;
  binary_sensor::BinarySensor sensor;
  port.bus_off_sensor_ = &sensor;
  std::atomic<uint8_t> enabled{false};  // Recovery is independent of the TX switch.
  CHECK(port.start_(nullptr, &enabled, 2));
  twai_state_change_event_data_t event{TWAI_ERROR_BUS_OFF};
  port.handle_state_change_isr(&event);
  CHECK_EQ(port.state_.load(), TWAI_ERROR_BUS_OFF);
  CHECK_EQ(port.bus_off_callback_.calls, 0u);
  CHECK_EQ(sensor.samples.size(), 1u);
  CHECK(warning_text.empty());
  CHECK(!port.backoff_.pending());
  port.loop_(1);
  port.loop_(2);
  CHECK_EQ(port.bus_off_callback_.calls, 1u);
  CHECK_EQ(warning_text.size(), 1u);
  if (!warning_text.empty())
    CHECK_EQ(warning_text[0], std::string("Port 7: bus-off, starting recovery"));
  CHECK_EQ(sensor.samples.size(), 2u);
  CHECK(port.backoff_.pending());
  event.new_sta = TWAI_ERROR_ACTIVE;
  port.handle_state_change_isr(&event);
  CHECK_EQ(port.recovered_callback_.calls, 0u);
  CHECK_EQ(port.counters_.recoveries.load(), 0u);
  CHECK_EQ(sensor.samples.size(), 2u);
  CHECK(info_text.empty());
  port.loop_(3);
  port.loop_(4);
  CHECK_EQ(port.recovered_callback_.calls, 1u);
  CHECK_EQ(port.counters_.recoveries.load(), 1u);
  CHECK_EQ(info_text.size(), 1u);
  if (!info_text.empty())
    CHECK_EQ(info_text[0], std::string("Port 7: recovered"));
  CHECK(sensor.samples == (std::vector<bool>{false, true, false}));
  CHECK(!port.backoff_.pending());
}

TEST(gateway_loop_attempts_recovery_only_when_bus_off_and_due) {
  GatewayPort port;
  recovery_calls = 0;
  port.state_.store(TWAI_ERROR_BUS_OFF);
  port.loop_(0);
  for (uint32_t due : {100, 300, 700, 1500, 3100, 6300, 9500}) {
    unsigned before = recovery_calls;
    port.loop_(due - 1);
    CHECK_EQ(recovery_calls, before);
    port.loop_(due);
    CHECK_EQ(recovery_calls, before + 1);
    port.loop_(due);
    CHECK_EQ(recovery_calls, before + 1);
  }
  port.state_.store(TWAI_ERROR_ACTIVE);
  port.loop_(9501);
  port.loop_(19500);
  CHECK_EQ(port.backoff_.current_delay_ms(), 3200u);
  port.loop_(19501);
  CHECK_EQ(port.backoff_.current_delay_ms(), 100u);
  CHECK_EQ(recovery_calls, 7u);
  port.state_.store(TWAI_ERROR_BUS_OFF);
  port.loop_(20000);
  port.state_.store(2);  // ERROR_WARNING remains UP, but must not attempt recovery.
  port.loop_(20100);
  CHECK_EQ(recovery_calls, 7u);
  port.state_.store(3);  // ERROR_PASSIVE too.
  port.loop_(20200);
  CHECK_EQ(recovery_calls, 7u);
}
}  // namespace gateway_port_test

namespace gateway_port_test {
TEST(gateway_recovers_once_via_warning_or_passive) {
  for (uint8_t intermediate : {TWAI_ERROR_WARNING, TWAI_ERROR_PASSIVE}) {
    fail_step = 0;
    GatewayPort port;
    binary_sensor::BinarySensor sensor;
    port.bus_off_sensor_ = &sensor;
    std::atomic<uint8_t> enabled{false};
    CHECK(port.start_(nullptr, &enabled, 2));
    port.running_.store(1);
    twai_state_change_event_data_t event{TWAI_ERROR_BUS_OFF};
    port.handle_state_change_isr(&event);
    port.loop_(0);
    port.loop_(100);  // Escalate backoff, so its reset window is observable.
    CHECK_EQ(port.backoff_.current_delay_ms(), 200u);
    event.new_sta = intermediate;
    port.handle_state_change_isr(&event);
    CHECK_EQ(port.health(), PortHealth::UP);
    CHECK_EQ(port.recovered_callback_.calls, 0u);  // ISR only publishes state.
    port.loop_(101);
    CHECK_EQ(port.recovered_callback_.calls, 1u);
    CHECK_EQ(port.counters_.recoveries.load(), 1u);
    CHECK(sensor.samples == (std::vector<bool>{false, true, false}));
    event.new_sta = intermediate == TWAI_ERROR_WARNING ? TWAI_ERROR_PASSIVE : TWAI_ERROR_WARNING;
    port.handle_state_change_isr(&event);
    port.loop_(102);
    event.new_sta = TWAI_ERROR_ACTIVE;
    port.handle_state_change_isr(&event);
    port.loop_(103);
    CHECK_EQ(port.recovered_callback_.calls, 1u);
    CHECK_EQ(port.counters_.recoveries.load(), 1u);
    CHECK_EQ(sensor.samples.size(), 3u);
    port.loop_(10100);
    CHECK_EQ(port.backoff_.current_delay_ms(), 200u);
    port.loop_(10101);
    CHECK_EQ(port.backoff_.current_delay_ms(), 100u);
  }
}
}  // namespace gateway_port_test

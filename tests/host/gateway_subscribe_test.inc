// Full production start_/observation/registration against a no-fail TWAI boundary.
#define CAN_GATEWAY_INJECT_SLOTS 4
#define CAN_GATEWAY_MAX_OBSERVE_IDS 16
#define CAN_GATEWAY_OBSERVE_QUEUE_DEPTH 16
#define ESP_LOGE(...) capture_error(__VA_ARGS__)
#define ESP_LOGW(...) ((void) 0)
namespace subscribe_test {
using namespace esphome::can_gateway;
static constexpr const char *TAG = "gateway-test";
static std::vector<std::string> errors;
template<typename... Ts> void capture_error(const char *, const char *format, Ts... args) {
  char text[256];
  std::snprintf(text, sizeof(text), format, args...);
  errors.emplace_back(text);
}
static int xTaskGetCurrentTaskHandle() { return 1; }
static constexpr int ESP_OK = 0, GPIO_NUM_NC = -1, GPIO_MODE_INPUT_OUTPUT_OD = 1;
using gpio_num_t = int;
static void gpio_set_direction(int, int) {}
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
static int twai_new_node_onchip(twai_onchip_node_config_t *, int *) { return ESP_OK; }
static int twai_node_register_event_callbacks(int, twai_event_callbacks_t *, void *) { return ESP_OK; }
static int twai_node_enable(int) { return ESP_OK; }
struct twai_mask_filter_config_t {
  uint32_t id = 0, mask = 0;
  bool is_ext = false;
};
static unsigned filter_calls = 0;
static int twai_node_config_mask_filter(int, int, twai_mask_filter_config_t *) {
  ++filter_calls;
  return ESP_OK;
}
struct GatewayRoute {
  RouteTable table_{};
  std::vector<RuleEntry> rules_;
  bool observed_ = false;
#include "gateway_mark_observed.inc"
};
#include "gateway_consumer.inc"
struct GatewayPort {
  bool start_(GatewayRoute *, const std::atomic<uint8_t> *, uint8_t);
  bool enable_();
  void try_hw_filter_offload_(const GatewayRoute *);
  bool hw_filter_engaged_ = false;
  void build_observation_(GatewayRoute *);
  void drain_observations_();
#include "gateway_subscribe.inc"
#include "gateway_subscribe_all.inc"
#include "gateway_subscribe_consumer.inc"
#include "gateway_observation_state.inc"
  bool observation_built_{false};
  ~GatewayPort() {
    delete subscribed_set_;
    delete observe_ring_;
  }
  struct Slot {
    GatewayPort *port = nullptr;
    uint8_t index = 0;
  } inject_slots_[4];
  struct {
    uint8_t *buffer = nullptr;
  } rx_staging_frame_;
  uint8_t rx_staging_payload_[8]{};
  int loop_task_ = 0, node_ = 0, tx_pin_ = 1, rx_pin_ = 2;
  const std::atomic<uint8_t> *gateway_enabled_ = nullptr;
  uint32_t bit_rate_ = 500000;
  uint8_t index_ = 3, tx_queue_depth_ = 8, max_frames_per_loop_ = 16;
  bool listen_only_ = true, self_test_ = false, open_drain_tx_ = false;
};
#include "gateway_port_start.inc"
#include "gateway_offload.inc"
#include "gateway_build_observation_.inc"
static void wake_loop_threadsafe() {}  // core wake.h on device
#include "gateway_drain_observations_.inc"

}  // namespace subscribe_test
#undef ESP_LOGE
#undef ESP_LOGW
#undef CAN_GATEWAY_INJECT_SLOTS
#undef CAN_GATEWAY_MAX_OBSERVE_IDS
#undef CAN_GATEWAY_OBSERVE_QUEUE_DEPTH

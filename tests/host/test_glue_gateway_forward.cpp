// S1 acceptance criteria: real RX/observation/TX glue, fake nonblocking driver.
#include "gateway_core.h"
#include "harness.h"
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

#define ESPT_LATENCY
#define IRAM_ATTR
#define CAN_GATEWAY_HAS_RX_TAPS
#define USE_CAN_GATEWAY_STATS
#define USE_CAN_GATEWAY_SNAPSHOT
#define USE_CAN_GATEWAY_OBSERVE
#define USE_CAN_GATEWAY_ISR_HOOK
#define USE_CAN_GATEWAY_LOG_TAP
#define CAN_GATEWAY_TX_SLOTS 4
#define CAN_GATEWAY_INJECT_SLOTS 4
#define CAN_GATEWAY_MAX_OBSERVE_IDS 4
#define CAN_GATEWAY_OBSERVE_QUEUE_DEPTH 4
#define ESP_LOGE(...) ((void) 0)
#define ESP_LOGW(...) capture_warning(__VA_ARGS__)
#define ESP_LOGD(...) ((void) 0)
#define LOG_STR(x) x
#define portENTER_CRITICAL(mux) ((void) (mux))
#define portEXIT_CRITICAL(mux) ((void) (mux))

namespace esphome::loop_metrics {
struct Stamp {
  uint8_t endpoint;
  uint32_t key;
  bool start;
};
static std::vector<Stamp> stamps;
static void latency_start(uint8_t endpoint, uint32_t key) { stamps.push_back({endpoint, key, true}); }
static void latency_end(uint8_t endpoint, uint32_t key) { stamps.push_back({endpoint, key, false}); }
}  // namespace esphome::loop_metrics

namespace gateway_forward_test {
namespace loop_metrics = esphome::loop_metrics;
using namespace esphome::can_gateway;
static constexpr uint8_t FORWARD_LATENCY_ENDPOINT = 0, OBSERVE_LATENCY_ENDPOINT = 1;
static uint32_t forward_latency_sequence = 0, observe_latency_sequence = 0;
static constexpr const char *TAG = "gateway-test";
static constexpr int ESP_OK = 0, TWAI_ERROR_ACTIVE = 0, TWAI_ERROR_BUS_OFF = 1;
static uint32_t millis() { return 2000; }
static uint32_t esp_timer_get_time() { return 1234; }
static unsigned task_queries = 0;
static int xTaskGetCurrentTaskHandle() {
  ++task_queries;
  return 1;
}
static unsigned loop_wakes = 0;  // loop-context re-arm (core wake_loop_threadsafe on device)
static void wake_loop_threadsafe() { ++loop_wakes; }
static bool in_isr = false;
static bool xPortInIsrContext() { return in_isr; }
static std::vector<std::string> warnings;
template<typename... Ts> void capture_warning(const char *, const char *format, Ts... args) {
  char text[256];
  std::snprintf(text, sizeof(text), format, args...);
  warnings.emplace_back(text);
}
struct Node {};
struct twai_frame_t {
  struct Header {
    uint32_t id = 0, trigger_time = 0;
    bool ide = false, rtr = false;
    uint8_t dlc = 0;
  } header;
  uint8_t *buffer = nullptr;
  uint8_t buffer_len = 0;
};
struct twai_tx_done_event_data_t {
  bool is_tx_success;
  const twai_frame_t *done_tx_frame;
};
struct GatewayPort;
struct GatewayRoute;
struct TxSlot {
  twai_frame_t frame;
  uint8_t payload[8]{};
  GatewayRoute *route = nullptr;
  GatewayPort *port = nullptr;
  uint8_t index = 0;
  uint32_t latency_key = 0;
};
struct GatewayRoute {
  GatewayPort *to_ = nullptr;
  RouteTable table_{};
  std::vector<RuleEntry> rules_;
  RouteCounters counters_;
  SlotPool<4> pool_;
  TxSlot slots_[4];
  bool observed_ = false;
#include "gateway_mark_observed.inc"
};
static twai_frame_t::Header incoming;
static const uint8_t payload[8]{0x12, 0x34, 0x56, 0x78, 0x9A, 0xBC, 0xDE, 0xF0};
static unsigned receives = 0, submissions = 0;
static int receive_result = ESP_OK, transmit_result = ESP_OK;
static Node *submitted_node = nullptr;
static twai_frame_t *submitted_frame = nullptr;
static std::function<void()> before_receive;
struct twai_mask_filter_config_t {
  uint32_t id = 0, mask = 0;
  bool is_ext = false;
};
[[maybe_unused]] static int twai_node_config_mask_filter(Node *, int, twai_mask_filter_config_t *) { return ESP_OK; }
static int twai_node_receive_from_isr(Node *, twai_frame_t *frame) {
  ++receives;
  if (before_receive)
    before_receive();
  if (receive_result != ESP_OK)
    return receive_result;
  CHECK_EQ(frame->buffer_len, 8u);
  frame->header = incoming;
  std::memcpy(frame->buffer, payload, 8);
  return ESP_OK;
}
static int twai_node_transmit(Node *node, twai_frame_t *frame, int timeout) {
  ++submissions;
  submitted_node = node;
  submitted_frame = frame;
  CHECK_EQ(timeout, 0);
  return transmit_result;
}
struct GatewayPort {
  Node node;
  Node *node_ = &node;
  GatewayRoute *route_out_ = nullptr;
  const std::atomic<uint8_t> *gateway_enabled_ = nullptr;
  std::atomic<uint8_t> state_{TWAI_ERROR_ACTIVE}, running_{1};
  uint8_t index_ = 2, tx_queue_depth_ = 3, max_frames_per_loop_ = 2;
  bool listen_only_ = false;
  bool hw_filter_engaged_ = false;
  void try_hw_filter_offload_(const GatewayRoute *);
  int loop_task_ = 1, mux_ = 0;
#include "gateway_tx_pending.inc"
#include "gateway_tx_submit.inc"
#include "gateway_tx_admit.inc"
  PortCounters counters_;
  OutstandingTracker<TxSlot *, 16> outstanding_;
  std::atomic<bool> bus_off_head_halted_{false};
  SlotPool<4> inject_pool_;
  TxSlot inject_slots_[4];
  std::atomic<uint32_t> last_inject_warn_ms_{0}, last_inject_off_ms_{0};
  std::atomic<uint32_t> rx_bits_{0}, tx_bits_{0}, log_tap_rx_accepted_{0}, log_tap_tx_accepted_{0}, log_tap_dropped_{0};
  SnapshotRing<4> *snapshot_ring_ = nullptr;
  ObserveRing<4, TapRecord> *log_tap_ring_ = nullptr, *log_tap_tx_ring_ = nullptr;
  void (*isr_frame_hook_)(void *, uint32_t, uint32_t, bool, bool, uint8_t, const uint8_t *) = nullptr;
  void *isr_frame_hook_ctx_ = nullptr;
  twai_frame_t rx_staging_frame_;
  uint8_t rx_staging_payload_[8]{};
#include "gateway_observation_state.inc"
  bool observation_built_{false};
#include "gateway_subscribe.inc"
#include "gateway_subscribe_all.inc"
#include "gateway_rx_taps_active_.inc"
#include "gateway_run_rx_taps_.inc"
#include "gateway_owns_slot_.inc"
#include "gateway_release_slot.inc"
  bool is_bus_off() const { return state_.load() == TWAI_ERROR_BUS_OFF; }
  void build_observation_(GatewayRoute *);
  void drain_observations_();
  void observe_frame_(uint32_t, bool, bool, uint8_t, const uint8_t *);
  unsigned isr_wakes = 0;
  void wake_loop_from_isr_() { ++isr_wakes; }
  void receive_into_staging_(bool shed = false);
  void tap_shed_frame_();
  void handle_rx_isr();
  void handle_tx_done_isr(const twai_tx_done_event_data_t *);
  void reclaim_orphan_(TxSlot *);
  bool inject(uint32_t, bool, bool, const uint8_t *, uint8_t);
  bool inject_task_(uint32_t, bool, bool, const uint8_t *, uint8_t, bool * = nullptr);
  ~GatewayPort() {
    delete observe_ring_;
    delete subscribed_set_;
  }
};
#include "gateway_rx.inc"
#include "gateway_observe_frame.inc"
#include "gateway_receive_staging.inc"
#include "gateway_tap_shed.inc"
#include "gateway_build_observation_.inc"
#include "gateway_drain_observations_.inc"
#include "gateway_tx_done.inc"
#include "gateway_reclaim.inc"
#include "gateway_inject.inc"
#include "gateway_offload.inc"

struct Fixture {
  std::atomic<uint8_t> enabled{true};
  GatewayPort source, dest;
  GatewayRoute route;
  SnapshotRing<4> snapshots;
  ObserveRing<4, TapRecord> logs, tx_logs;
  unsigned hooks = 0;
  Fixture() {
    esphome::loop_metrics::stamps.clear();
    receives = submissions = 0;
    receive_result = transmit_result = ESP_OK;
    before_receive = nullptr;
    incoming = {0x123, 999, false, false, 2};
    submitted_node = nullptr;
    submitted_frame = nullptr;
    warnings.clear();
    source.gateway_enabled_ = dest.gateway_enabled_ = &enabled;
    source.route_out_ = &route;
    route.to_ = &dest;
    for (uint8_t i = 0; i < 4; ++i) {
      route.slots_[i].route = &route;
      route.slots_[i].index = i;
      dest.inject_slots_[i].port = &dest;
      dest.inject_slots_[i].index = i;
    }
    source.subscribe_all([](void *, const FrameView &) {}, nullptr);
    source.build_observation_(&route);
    source.snapshot_ring_ = &snapshots;
    source.log_tap_ring_ = &logs;
    dest.log_tap_tx_ring_ = &tx_logs;
    source.isr_frame_hook_ctx_ = this;
    source.isr_frame_hook_ = [](void *ctx, uint32_t time, uint32_t id, bool, bool, uint8_t dlc, const uint8_t *data) {
      auto &f = *static_cast<Fixture *>(ctx);
      CHECK_EQ(time, 1234u);
      CHECK_EQ(id, incoming.id);
      CHECK_EQ(dlc, incoming.dlc > 8 ? 8 : incoming.dlc);
      CHECK_EQ(data[0], payload[0]);
      // The hook precedes every diagnostic tap, including statistics.
      CHECK_EQ(f.source.rx_bits_.load(), 0u);
      CHECK_EQ(f.source.counters_.observed.load(), 0u);
      FrameSnapshot snapshot;
      CHECK(!f.snapshots.read_latest(snapshot));
      TapRecord tap;
      CHECK(!f.logs.pop(tap));
      ++f.hooks;
    };
  }
  ~Fixture() { before_receive = nullptr; }
  uint32_t dispositions() const {
    return route.counters_.disabled.load() + route.counters_.bus_off.load() + route.counters_.tx_full.load() +
           route.counters_.filtered.load() + route.counters_.forwarded.load();
  }
  void check_taps(bool shed) {
    CHECK_EQ(receives, 1u);
    CHECK_EQ(hooks, 1u);
    CHECK_EQ(source.rx_bits_.load(),
             estimate_frame_bits(incoming.ide, incoming.rtr, incoming.dlc > 8 ? 8 : incoming.dlc));
    CHECK_EQ(source.counters_.observed.load(), 1u);
    GatewayPort::ObservationRecord observed{};
    CHECK(source.observe_ring_->pop(observed));
    CHECK_EQ(observed.can_id, incoming.id);
    CHECK_EQ(observed.data[0], payload[0]);
    FrameSnapshot snapshot{};
    CHECK(snapshots.read_latest(snapshot));
    CHECK_EQ(snapshot.can_id, incoming.id);
    CHECK_EQ(snapshot.data[0], payload[0]);
    TapRecord tap{};
    CHECK(logs.pop(tap));
    CHECK_EQ(tap.can_id, incoming.id);
    CHECK_EQ(tap.data[0], payload[0]);
    CHECK_EQ(tap.source, source.index_);
    if (shed)
      CHECK(tap.flags & TAP_FLAG_SHED);
    CHECK_EQ(source.log_tap_rx_accepted_.load(), 1u);
  }
};

TEST(gateway_forward_shed_gates_are_ordered_and_keep_all_rx_taps) {
  for (int gate = 0; gate < 3; ++gate) {
    Fixture f;
    // All subsequent gates fail too, making precedence observable.
    if (gate == 0)
      f.enabled.store(false);
    if (gate <= 1)
      f.dest.state_.store(TWAI_ERROR_BUS_OFF);
    if (gate <= 2)
      for (int i = 0; i < 4; ++i)
        CHECK(f.route.pool_.acquire() != SLOT_NONE);
    before_receive = [&] {
      CHECK_EQ(f.route.counters_.disabled.load(), gate == 0 ? 1u : 0u);
      CHECK_EQ(f.route.counters_.bus_off.load(), gate == 1 ? 1u : 0u);
      CHECK_EQ(f.route.counters_.tx_full.load(), gate == 2 ? 1u : 0u);
    };
    f.source.handle_rx_isr();
    CHECK_EQ(f.dispositions(), 1u);
    CHECK_EQ(f.route.counters_.tx_full.load(), gate >= 2 ? 1u : 0u);
    CHECK_EQ(submissions, 0u);
    CHECK_EQ(f.route.pool_.in_use(), gate <= 2 ? 4u : 0u);
    f.check_taps(true);
  }
}

TEST(gateway_forward_full_destination_keeps_rx_consumers) {
  Fixture f;
  for (int i = 0; i < 3; ++i)
    CHECK(f.dest.outstanding_.push(&f.dest.inject_slots_[i]));
  f.source.handle_rx_isr();
  CHECK_EQ(submissions, 0u);
  CHECK_EQ(f.route.counters_.tx_full.load(), 1u);
  CHECK_EQ(f.route.pool_.in_use(), 0u);
  CHECK_EQ(f.dispositions(), 1u);
  // CG-RX-7: every RX consumer still receives the wire frame. The independent
  // CG-ISR-5 SHED-flag criterion for this late refusal is reported out of tree.
  f.check_taps(false);
}

TEST(gateway_forward_taps_see_wire_before_patch_and_filter) {
  for (bool drop : {false, true}) {
    Fixture f;
    PatchData patch;
    patch.replace_id = true;
    patch.new_can_id = 0x456;
    patch.and_mask[0] = 0;
    patch.or_value[0] = 0xAB;
    RuleEntry rule{0x123, MAX_STANDARD_ID, static_cast<uint8_t>(drop ? RULE_FLAG_DROP : RULE_FLAG_HAS_PATCH), patch};
    f.route.table_ = {&rule, 1, false};
    f.source.handle_rx_isr();
    f.check_taps(false);
    const auto &stamps = loop_metrics::stamps;
    CHECK_EQ(stamps.size(), drop ? 1u : 2u);
    CHECK_EQ(stamps.back().endpoint, drop ? OBSERVE_LATENCY_ENDPOINT : FORWARD_LATENCY_ENDPOINT);
    CHECK_EQ(f.route.counters_.filtered.load(), drop ? 1u : 0u);
    CHECK_EQ(f.route.counters_.forwarded.load(), drop ? 0u : 1u);
    CHECK_EQ(f.dispositions(), 1u);
    CHECK_EQ(submissions, drop ? 0u : 1u);
    if (!drop)
      CHECK(submitted_frame != nullptr);
    CHECK_EQ(f.route.pool_.in_use(), drop ? 0u : 1u);
    if (!drop && submitted_frame) {
      CHECK_EQ(submitted_frame->header.id, 0x456u);
      CHECK_EQ(submitted_frame->buffer[0], 0xABu);
    }
  }
}

TEST(gateway_forward_normalizes_data_dlc_but_preserves_rtr_dlc) {
  for (bool rtr : {false, true}) {
    for (uint8_t dlc : {2, 8, 15}) {
      Fixture f;
      incoming.dlc = dlc;
      incoming.rtr = rtr;
      f.source.handle_rx_isr();
      CHECK_EQ(submissions, 1u);
      CHECK(submitted_node == f.dest.node_);
      CHECK(submitted_frame != nullptr);
      if (submitted_frame) {
        CHECK_EQ(submitted_frame->header.dlc, rtr ? dlc : (dlc > 8 ? 8 : dlc));
        CHECK_EQ(submitted_frame->buffer_len, rtr ? 0 : (dlc > 8 ? 8 : dlc));
        CHECK_EQ(submitted_frame->header.trigger_time, 0u);
      }
      CHECK_EQ(f.dest.outstanding_.size(), 1u);
      CHECK_EQ(f.route.counters_.forwarded.load(), 1u);
    }
  }
}

// #171 (D19): the driver leaves an RTR frame's buffer untouched, so the receive
// buffer still holds an earlier frame's bytes (the stub writes all 8 to stand
// in for them). The observation record (on_frame's source) and the RX log tap
// must carry zeros for an RTR frame and keep its DLC, on the forward, shed and
// route-less receive paths alike.
TEST(gateway_rtr_observation_and_log_tap_carry_no_stale_bytes) {
  for (int path = 0; path < 3; ++path) {
    for (uint8_t dlc : {2, 8, 15}) {
      Fixture f;
      incoming.dlc = dlc;
      incoming.rtr = true;
      if (path == 1)
        f.enabled.store(false);  // shed: retrieved into the staging frame
      if (path == 2)
        f.source.route_out_ = nullptr;  // route-less port
      f.source.handle_rx_isr();
      CHECK_EQ(f.route.counters_.forwarded.load(), path == 0 ? 1u : 0u);
      const uint8_t clamped = dlc > 8 ? 8 : dlc;
      GatewayPort::ObservationRecord observed{};
      CHECK(f.source.observe_ring_->pop(observed));
      CHECK(observed.rtr);
      CHECK_EQ(observed.dlc, clamped);
      TapRecord tap{};
      CHECK(f.logs.pop(tap));
      CHECK(tap.flags & TAP_FLAG_RTR);
      CHECK_EQ(tap.dlc, clamped);
      for (int byte = 0; byte < 8; ++byte) {
        CHECK_EQ(observed.data[byte], 0u);
        CHECK_EQ(tap.data[byte], 0u);
      }
    }
  }
}

TEST(gateway_forward_refusal_filter_and_failed_retrieve_release_slot) {
  for (int mode = 0; mode < 3; ++mode) {
    Fixture f;
    if (mode == 0)
      transmit_result = -1;
    if (mode == 1)
      f.route.table_.default_drop = true;
    if (mode == 2)
      receive_result = -1;
    f.source.handle_rx_isr();
    CHECK_EQ(receives, 1u);
    CHECK_EQ(submissions, mode == 0 ? 1u : 0u);
    CHECK_EQ(f.route.pool_.in_use(), 0u);
    CHECK_EQ(f.dest.outstanding_.size(), 0u);
    CHECK_EQ(f.route.counters_.tx_full.load(), mode == 0 ? 1u : 0u);
    CHECK_EQ(f.route.counters_.filtered.load(), mode == 1 ? 1u : 0u);
    CHECK_EQ(f.dispositions(), mode == 2 ? 0u : 1u);
    if (mode != 2)
      f.check_taps(false);
    else {
      CHECK_EQ(f.hooks, 0u);
      CHECK_EQ(f.source.counters_.observed.load(), 0u);
    }
  }
}

TEST(gateway_forward_and_inject_share_destination_admission_limit) {
  Fixture f;
  f.source.handle_rx_isr();
  CHECK(f.dest.inject(0x200, false, false, nullptr, 0));
  CHECK(f.dest.inject(0x201, false, false, nullptr, 0));
  CHECK(!f.dest.inject(0x202, false, false, nullptr, 0));
  CHECK_EQ(submissions, 3u);
  CHECK_EQ(f.dest.outstanding_.size(), 3u);
  // Inverse direction: inject fills the queue, then the ISR must not call the driver.
  f.source.isr_frame_hook_ = nullptr;
  f.source.handle_rx_isr();
  CHECK_EQ(submissions, 3u);
  CHECK_EQ(f.route.counters_.forwarded.load(), 1u);
  CHECK_EQ(f.route.counters_.tx_full.load(), 1u);
  CHECK_EQ(f.route.pool_.in_use(), 1u);
}

TEST(gateway_tx_done_taps_success_only) {
  for (bool success : {false, true}) {
    Fixture f;
    f.source.handle_rx_isr();
    CHECK(submitted_frame != nullptr);
    twai_tx_done_event_data_t event{success, submitted_frame};
    f.dest.handle_tx_done_isr(&event);
    CHECK_EQ(f.dest.counters_.tx_fail.load(), success ? 0u : 1u);
    CHECK_EQ(f.route.pool_.in_use(), 0u);
    CHECK_EQ(f.dest.outstanding_.size(), 0u);
    TapRecord tap{};
    CHECK_EQ(f.tx_logs.pop(tap), success);
    CHECK_EQ(f.dest.log_tap_tx_accepted_.load(), success ? 1u : 0u);
    if (success) {
      CHECK_EQ(tap.can_id, 0x123u);
      CHECK_EQ(tap.data[0], payload[0]);
      CHECK(tap.flags & TAP_FLAG_TX);
    }
  }
}

TEST(gateway_hook_inject_is_refused_with_loop_task_handle) {
  Fixture f;
  f.source.isr_frame_hook_ = [](void *ctx, uint32_t, uint32_t, bool, bool, uint8_t, const uint8_t *) {
    auto &f = *static_cast<Fixture *>(ctx);
    // The host driver invokes the hook through the real RX ISR body. Its
    // current-task boundary deliberately returns the recorded loop task, as a
    // hardware ISR interrupting that task can. The ISR gate must run first.
    CHECK(xPortInIsrContext());
    unsigned queries_before = task_queries;
    CHECK(!f.dest.inject(0x456, false, false, nullptr, 0));
    CHECK_EQ(task_queries, queries_before);
  };
  in_isr = true;
  f.source.handle_rx_isr();
  in_isr = false;
  CHECK_EQ(f.dest.counters_.injected.load(), 0u);
  CHECK_EQ(f.dest.counters_.inject_isr_refusals.load(), 1u);
  CHECK_EQ(f.dest.inject_pool_.in_use(), 0u);
  CHECK_EQ(f.dest.outstanding_.size(), 1u);  // only the legitimate forward
  CHECK_EQ(f.route.counters_.forwarded.load(), 1u);
  CHECK_EQ(submissions, 1u);
  CHECK(warnings.empty());
}

TEST(gateway_statistics_build_never_offloads_a_filter) {
  GatewayPort port;
  GatewayRoute route;
  route.table_.default_drop = true;
  route.rules_.push_back({0x123, MAX_STANDARD_ID, 0});
  port.try_hw_filter_offload_(&route);
  CHECK(!port.hw_filter_engaged_);
}

TEST(gateway_observe_membership_padding_and_overflow_are_applied_in_isr) {
  GatewayPort port;
  port.subscribe(0x123, false, [](void *, const FrameView &) {}, nullptr);
  port.build_observation_(nullptr);
  port.observe_frame_(0x123, true, false, 2, payload);
  port.observe_frame_(0x456, false, false, 2, payload);
  CHECK_EQ(port.counters_.observed.load(), 0u);
  for (unsigned i = 0; i < 6; ++i)
    port.observe_frame_(0x123, false, false, 2, payload);
  CHECK_EQ(port.counters_.observed.load(), 4u);
  CHECK_EQ(port.counters_.observe_overflow.load(), 2u);
  GatewayPort::ObservationRecord record{};
  for (int i = 0; i < 4; ++i) {
    CHECK(port.observe_ring_->pop(record));
    CHECK_EQ(record.can_id, 0x123u);
    CHECK_EQ(record.dlc, 2u);
    CHECK_EQ(record.data[1], 0x34u);
    for (int byte = 2; byte < 8; ++byte)
      CHECK_EQ(record.data[byte], 0u);
  }
  CHECK(!port.observe_ring_->pop(record));
}

TEST(gateway_observe_drain_is_bounded_in_frames_and_preserves_order) {
  GatewayPort port;
  std::vector<uint32_t> calls;
  auto callback = [](void *ctx, const FrameView &frame) {
    static_cast<std::vector<uint32_t> *>(ctx)->push_back(frame.can_id);
  };
  port.subscribe_all(callback, &calls);
  port.subscribe_all(callback, &calls);
  port.build_observation_(nullptr);
  for (uint32_t id : {1, 2, 3})
    port.observe_frame_(id, false, false, 0, payload);
  port.drain_observations_();
  CHECK(calls == (std::vector<uint32_t>{1, 1, 2, 2}));
  port.drain_observations_();
  CHECK(calls == (std::vector<uint32_t>{1, 1, 2, 2, 3, 3}));
}

TEST(gateway_observe_wakes_the_loop_once_per_drain_and_rearms_a_bounded_drain) {
  // #243: a staged record wakes the loop at once; a burst costs one wake; the
  // drain clears the coalescing flag; a drain cut short by the bound re-arms.
  GatewayPort port;
  port.subscribe_all([](void *, const FrameView &) {}, nullptr);
  port.build_observation_(nullptr);
  loop_wakes = 0;
  for (uint32_t id : {1, 2, 3})
    port.observe_frame_(id, false, false, 0, payload);
  CHECK_EQ(port.isr_wakes, 1u);
  port.drain_observations_();  // bound 2: one record left behind
  CHECK_EQ(loop_wakes, 1u);
  port.observe_frame_(4, false, false, 0, payload);
  CHECK_EQ(port.isr_wakes, 1u);  // re-armed wake still pending: coalesced
  port.drain_observations_();    // drains 3 and 4, ring empty: no re-arm
  CHECK_EQ(loop_wakes, 1u);
  port.observe_frame_(5, false, false, 0, payload);
  CHECK_EQ(port.isr_wakes, 2u);  // flag cleared by the drain: wakes again
  port.drain_observations_();
  CHECK_EQ(loop_wakes, 1u);
  CHECK(port.observe_ring_->empty());
}

TEST(gateway_observe_setup_warns_for_surplus_and_never_dispatches_it) {
  warnings.clear();
  GatewayPort port;
  unsigned calls = 0;
  for (uint32_t id = 1; id <= 5; ++id)
    port.subscribe(id, false, [](void *ctx, const FrameView &) { ++*static_cast<unsigned *>(ctx); }, &calls);
  port.build_observation_(nullptr);
  CHECK_EQ(warnings.size(), 1u);
  if (!warnings.empty())
    CHECK(warnings[0].find("extra IDs will not be observed") != std::string::npos);
  port.observe_frame_(5, false, false, 1, payload);
  port.drain_observations_();
  CHECK_EQ(calls, 0u);
  port.observe_frame_(4, false, false, 1, payload);
  port.drain_observations_();
  CHECK_EQ(calls, 1u);
}
TEST(gateway_latency_pairs_by_slot_and_omits_failed_or_injected_tx) {
  Fixture f;
  auto &stamps = esphome::loop_metrics::stamps;
  f.source.isr_frame_hook_ = nullptr;
  f.source.handle_rx_isr();
  const auto *failed = submitted_frame;
  f.source.handle_rx_isr();
  const auto *sent = submitted_frame;
  CHECK(failed != sent);
  CHECK_EQ(stamps.size(), 4u);
  CHECK_EQ(stamps[1].endpoint, FORWARD_LATENCY_ENDPOINT);
  CHECK_EQ(stamps[3].endpoint, FORWARD_LATENCY_ENDPOINT);
  const uint32_t sent_key = stamps[3].key;
  CHECK(stamps[1].key != sent_key);

  const twai_tx_done_event_data_t failed_event{false, failed};
  f.dest.handle_tx_done_isr(&failed_event);
  CHECK_EQ(stamps.size(), 4u);
  const twai_tx_done_event_data_t sent_event{true, sent};
  f.dest.handle_tx_done_isr(&sent_event);
  CHECK_EQ(stamps.size(), 5u);
  CHECK_EQ(stamps.back().endpoint, FORWARD_LATENCY_ENDPOINT);
  CHECK_EQ(stamps.back().key, sent_key);
  CHECK(!stamps.back().start);

  CHECK(f.dest.inject(0x123, false, false, payload, 2));
  const twai_tx_done_event_data_t inject_event{true, submitted_frame};
  f.dest.handle_tx_done_isr(&inject_event);
  CHECK_EQ(stamps.size(), 5u);
}

TEST(gateway_latency_observation_pairs_only_fifo_records_consumed_by_loop) {
  Fixture f;
  auto &stamps = esphome::loop_metrics::stamps;
  f.source.isr_frame_hook_ = nullptr;
  f.source.route_out_ = nullptr;
  for (uint32_t i = 0; i < CAN_GATEWAY_OBSERVE_QUEUE_DEPTH + 1; ++i)
    f.source.handle_rx_isr();
  CHECK_EQ(stamps.size(), 5u);
  CHECK_EQ(f.source.counters_.observe_overflow.load(), 1u);

  f.source.drain_observations_();
  f.source.drain_observations_();
  CHECK_EQ(stamps.size(), 9u);
  for (uint32_t i = 0; i < 4; ++i) {
    CHECK(stamps[i].start);
    CHECK(!stamps[5 + i].start);
    CHECK_EQ(stamps[5 + i].endpoint, OBSERVE_LATENCY_ENDPOINT);
    CHECK_EQ(stamps[5 + i].key, stamps[i].key);
    CHECK(stamps[5 + i].key != stamps[4].key);
  }
}

}  // namespace gateway_forward_test

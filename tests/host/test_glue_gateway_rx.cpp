#include "gateway_core.h"
#include "harness.h"
#include <cinttypes>
#include <cstdio>
#include <string>
#include <vector>

static uint64_t esp_timer_get_time() { return 1234; }

#define CAN_GATEWAY_HAS_RX_TAPS
#define USE_CAN_GATEWAY_STATS
#define RX_TEST_NAME gateway_route_less_statistics_only_receives
namespace statistics_only {
#include "gateway_rx_test.inc"
}
#undef RX_TEST_NAME
#undef USE_CAN_GATEWAY_STATS

#define USE_CAN_GATEWAY_SNAPSHOT
#define RX_TEST_NAME gateway_route_less_snapshot_only_receives
namespace snapshot_only {
#include "gateway_rx_test.inc"
}
#undef RX_TEST_NAME
#undef USE_CAN_GATEWAY_SNAPSHOT

#define USE_CAN_GATEWAY_OBSERVE
#define RX_TEST_NAME gateway_route_less_observe_only_receives
namespace observe_only {
#include "gateway_rx_test.inc"
}
#undef RX_TEST_NAME
#include "gateway_subscribe_test.inc"
namespace subscribe_test {
TEST(gateway_registered_consumer_receives_only_matching_frames) {
  struct Consumer : CanGatewayFrameConsumer {
    std::vector<uint32_t> ids;
    void on_frame(const FrameView &view) override { ids.push_back(view.can_id); }
  } consumer;
  GatewayPort port;
  port.subscribe_consumer(0x123, false, &consumer);
  CHECK(port.start_(nullptr, nullptr, 2));
  for (uint32_t id : {0x123, 0x124}) {
    FrameRecord record{};
    record.can_id = id;
    CHECK(port.observe_ring_->push(record));
  }
  port.drain_observations_();
  CHECK(consumer.ids == std::vector<uint32_t>{0x123});
}

TEST(gateway_observed_forwarding_start_marks_route_and_disables_offload) {
  GatewayPort port;
  GatewayRoute route;
  route.table_.default_drop = true;
  route.rules_.push_back({0x123, MAX_STANDARD_ID, 0});
  port.subscribe(0x123, false, [](void *, const FrameView &) {}, nullptr);
  filter_calls = 0;
  CHECK(port.start_(&route, nullptr, 2));
  CHECK(port.observe_ring_ != nullptr);
  CHECK(port.subscribed_set_ != nullptr);
  CHECK(route.observed_);
  CHECK(!port.hw_filter_engaged_);
  CHECK_EQ(filter_calls, 0u);
}

TEST(gateway_subscribe_after_start_is_refused) {
  errors.clear();
  GatewayPort port;
  unsigned early = 0, late = 0;
  auto callback = [](void *ctx, const FrameView &) { ++*static_cast<unsigned *>(ctx); };
  port.subscribe(0x123, false, callback, &early);
  CHECK(port.start_(nullptr, nullptr, 2));
  FrameRecord record{};
  record.can_id = 0x123;
  CHECK(port.observe_ring_->push(record));
  port.drain_observations_();
  CHECK_EQ(early, 1u);
  port.subscribe(0x123, false, callback, &late);
  CHECK_EQ(port.subscribers_.size(), 1u);
  CHECK_EQ(errors.size(), 1u);
  if (!errors.empty()) {
    CHECK(errors.back().find("Port 3") != std::string::npos);
    CHECK(errors.back().find("123") != std::string::npos);
    CHECK(errors.back().find("subscriptions must be registered at codegen, before setup") != std::string::npos);
  }
  port.subscribe_all(callback, &late);
  CHECK_EQ(port.subscribers_.size(), 1u);
  CHECK(!port.observe_all_);
  CHECK(port.observed_);
  CHECK_EQ(errors.size(), 2u);
  struct Consumer : CanGatewayFrameConsumer {
    unsigned calls = 0;
    void on_frame(const FrameView &) override { calls++; }
  } consumer;
  port.subscribe_consumer(0x123, false, &consumer);
  CHECK_EQ(port.subscribers_.size(), 1u);
  CHECK_EQ(errors.size(), 3u);
  CHECK(port.observe_ring_->push(record));
  port.drain_observations_();
  CHECK_EQ(early, 2u);
  CHECK_EQ(late, 0u);
  CHECK_EQ(consumer.calls, 0u);
  // Refusal must not arm a previously unobserved port either.
  GatewayPort idle;
  CHECK(idle.start_(nullptr, nullptr, 2));
  idle.subscribe_all(callback, &late);
  idle.subscribe(0x123, false, callback, &late);
  idle.subscribe_consumer(0x123, false, &consumer);
  CHECK(idle.subscribers_.empty());
  CHECK(!idle.observed_);
  CHECK(!idle.observe_all_);
  CHECK(idle.observe_ring_ == nullptr);
  CHECK(idle.subscribed_set_ == nullptr);
  CHECK_EQ(errors.size(), 6u);
}
}  // namespace subscribe_test
#undef USE_CAN_GATEWAY_OBSERVE

#define USE_CAN_GATEWAY_LOG_TAP
#define RX_TEST_NAME gateway_route_less_log_tap_only_receives
namespace log_tap_only {
#include "gateway_rx_test.inc"
}
#undef RX_TEST_NAME
#undef USE_CAN_GATEWAY_LOG_TAP

#define USE_CAN_GATEWAY_ISR_HOOK
#define RX_TEST_NAME gateway_route_less_hook_only_receives
namespace hook_only {
#include "gateway_rx_test.inc"
}
#undef RX_TEST_NAME
#undef USE_CAN_GATEWAY_ISR_HOOK
#undef CAN_GATEWAY_HAS_RX_TAPS

#define RX_TEST_NAME gateway_route_less_without_consumers_discards
namespace no_consumers {
#include "gateway_rx_test.inc"
}
#undef RX_TEST_NAME

// Real cyclic/action bodies with a fake clock and scheduler and a recording
// inject boundary. The automation adapter models synchronous play -> next.
#include "gateway_core.h"
#include "harness.h"
#include <algorithm>
#include <functional>
#include <list>
#include <utility>
#include <vector>

namespace gateway_sender_test {
using namespace esphome::can_gateway;
struct CanGateway {
  bool failed = false;
  bool is_failed() const { return failed; }
};
struct GatewayPort {
  unsigned calls = 0;
  unsigned sent = 0;
  bool running = true;
  bool tx_enabled = true;
  bool bus_off = false;
  bool full = false;
  std::function<void()> on_refusal;
  InjectRefusal refusal = InjectRefusal::NONE;
  uint32_t last_id = 0;
  std::vector<uint8_t> last_data;
  bool inject(uint32_t id, bool, bool, const uint8_t *data, uint8_t len) {
    return inject_task_(id, false, false, data, len, nullptr);
  }
  bool inject_task_(uint32_t id, bool, bool, const uint8_t *data, uint8_t len, bool *backpressure) {
    ++calls;
    last_id = id;
    last_data.clear();
    if (len != 0)
      last_data.assign(data, data + len);
    refusal = inject_gate(true, true, running, tx_enabled, bus_off);
    const bool capacity_refused = refusal == InjectRefusal::NONE && full;
    if (backpressure != nullptr)
      *backpressure = capacity_refused;
    if (refusal != InjectRefusal::NONE || capacity_refused) {
      if (on_refusal)
        on_refusal();
      return false;
    }
    ++sent;
    return true;
  }
};
constexpr uint32_t SCHEDULER_DONT_RUN = UINT32_MAX;
struct FakeScheduler {
  struct Timeout {
    const void *self;
    uint64_t due;
    std::function<void()> callback;
    bool removed = false;
  };

  uint64_t now = 0;
  std::list<Timeout> pending;
  unsigned arms = 0;

  void set_timeout(const void *self, uint32_t delay, std::function<void()> &&callback) {
    cancel_timeout(self);
    pending.push_back({self, now + delay, std::move(callback)});
    ++arms;
  }
  void cancel_timeout(const void *self) {
    for (auto &item : pending)
      if (item.self == self && !item.removed)
        item.removed = true;
  }
  size_t pending_count() const {
    return std::count_if(pending.begin(), pending.end(), [](const auto &item) { return !item.removed; });
  }

  // Keep the executing item alive and visible to cancel_timeout(), like ESPHome.
  // Timeouts armed by a callback are eligible on a subsequent wake.
  void wake_at(uint64_t time) {
    now = time;
    const size_t count = pending.size();
    auto it = pending.begin();
    for (size_t i = 0; i < count; ++i) {
      auto current = it++;
      if (!current->removed && current->due <= now) {
        current->callback();
        pending.erase(current);
      }
    }
    pending.remove_if([](const auto &item) { return item.removed; });
  }
};
struct {
  FakeScheduler scheduler;
} App;
uint32_t millis() { return static_cast<uint32_t>(App.scheduler.now); }

#include "gateway_cyclic.inc"
#include "gateway_data_payload.inc"
template<typename T> struct Parented {
  T *parent_ = nullptr;
};
template<typename... Ts> struct Action {
  virtual void play(const Ts &...) = 0;
  std::function<void()> next;
  void play_complex(const Ts &...args) {
    play(args...);
    if (next)
      next();
  }
};
template<typename T, typename... Ts> struct TemplatableValue {
  T constant{};
  T (*function)(Ts...) = nullptr;
  TemplatableValue() = default;
  explicit TemplatableValue(T value) : constant(value) {}
  explicit TemplatableValue(T (*fn)(Ts...)) : function(fn) {}
  T value(Ts... args) { return function ? function(args...) : constant; }
};
#include "gateway_inject_action.inc"

TEST(gateway_cyclic_cadence_tracks_phase_with_jitter) {
  for (uint32_t interval : {4u, 10u}) {
    GatewayPort port;
    CanGateway gateway;
    CyclicSend cyclic(&port, 0x123, false, false, interval, true);
    // Start near the 32-bit millis rollover to exercise wraparound as well.
    const uint64_t start = UINT32_MAX - 20;
    auto &scheduler = App.scheduler;
    scheduler = {};
    scheduler.wake_at(start);
    CHECK(scheduler.pending_count() == 0);
    cyclic.setup(&gateway);
    for (uint32_t tick = 1; tick <= 100; ++tick) {
      const uint64_t due = start + tick * interval;
      CHECK_EQ(scheduler.pending_count(), 1u);
      CHECK_EQ(scheduler.pending.back().due, due);
      scheduler.wake_at(due - 1);
      CHECK_EQ(port.calls, tick - 1);
      const uint64_t wake = due + tick % 3;
      scheduler.wake_at(wake);
      scheduler.wake_at(wake);
      CHECK_EQ(port.calls, tick);
    }
    cyclic.stop();
  }
}

TEST(gateway_sender_payload_limits) {
  GatewayPort port;
  CanGateway gateway;
  CyclicSend cyclic(&port, 0x123, false, false, 10, true);
  uint8_t bytes[]{1, 2, 3, 4, 5, 6, 7, 8, 9};
  cyclic.set_data(bytes, sizeof(bytes));
  App.scheduler = {};
  cyclic.setup(&gateway);
  App.scheduler.wake_at(10);
  cyclic.stop();
  CHECK(port.last_data == std::vector<uint8_t>(bytes, bytes + 8));
  InjectAction<unsigned> action;
  action.parent_ = &port;
  action.set_can_id(0x321);
  action.set_data_template([](unsigned size) { return std::vector<uint8_t>(size, 0xAB); });
  action.play(256);
  CHECK(port.last_data == std::vector<uint8_t>(8, 0xAB));
  action.play(0);
  CHECK(port.last_data.empty());
  CHECK_EQ(port.calls, 3u);
}

TEST(gateway_cyclic_refused_ticks_and_stall_do_not_burst_or_retry) {
  GatewayPort port;
  CanGateway gateway;
  CyclicSend cyclic(&port, 0x321, false, false, 10, true);
  auto &scheduler = App.scheduler;
  scheduler = {};
  cyclic.setup(&gateway);
  port.tx_enabled = false;
  scheduler.wake_at(10);
  CHECK(port.refusal == InjectRefusal::TX_OFF);
  for (uint32_t now = 11; now < 20; ++now)
    scheduler.wake_at(now);
  CHECK_EQ(port.calls, 1u);
  port.tx_enabled = true;
  port.running = false;
  scheduler.wake_at(20);
  CHECK(port.refusal == InjectRefusal::NOT_RUNNING);
  port.running = true;
  port.bus_off = true;
  scheduler.wake_at(30);
  CHECK(port.refusal == InjectRefusal::BUS_OFF);
  CHECK_EQ(port.calls, 3u);
  CHECK_EQ(port.sent, 0u);
  port.bus_off = false;
  scheduler.wake_at(39);
  CHECK_EQ(port.calls, 3u);
  scheduler.wake_at(40);
  CHECK_EQ(port.sent, 1u);
  scheduler.wake_at(107);  // Missed multiple deadlines. Restart the phase here.
  scheduler.wake_at(107);
  scheduler.wake_at(116);
  CHECK_EQ(port.calls, 5u);
  CHECK_EQ(port.sent, 2u);
  scheduler.wake_at(117);
  CHECK_EQ(port.calls, 6u);
  CHECK_EQ(port.sent, 3u);
  cyclic.stop();
}

TEST(gateway_cyclic_retries_backpressure_once_then_keeps_phase) {
  GatewayPort port;
  CanGateway gateway;
  CyclicSend cyclic(&port, 0x321, false, false, 4, true);
  auto &scheduler = App.scheduler;
  scheduler = {};
  cyclic.setup(&gateway);
  port.full = true;
  scheduler.wake_at(4);
  CHECK_EQ(port.calls, 1u);
  CHECK_EQ(port.sent, 0u);
  port.full = false;
  scheduler.wake_at(5);
  CHECK_EQ(port.calls, 2u);
  CHECK_EQ(port.sent, 1u);
  scheduler.wake_at(7);
  CHECK_EQ(port.calls, 2u);
  scheduler.wake_at(8);
  CHECK_EQ(port.sent, 2u);
  cyclic.stop();
}

TEST(gateway_cyclic_retries_at_most_once_per_ms_until_next_period) {
  GatewayPort port;
  CanGateway gateway;
  CyclicSend cyclic(&port, 0x321, false, false, 4, true);
  auto &scheduler = App.scheduler;
  scheduler = {};
  cyclic.setup(&gateway);
  port.full = true;
  for (uint32_t now = 4; now < 8; ++now) {
    scheduler.wake_at(now);
    scheduler.wake_at(now);
    CHECK_EQ(port.calls, now - 3);
    CHECK_EQ(port.sent, 0u);
  }
  port.full = false;
  scheduler.wake_at(8);
  scheduler.wake_at(8);
  CHECK_EQ(port.calls, 5u);
  CHECK_EQ(port.sent, 1u);
  scheduler.wake_at(11);
  CHECK_EQ(port.calls, 5u);
  scheduler.wake_at(12);
  CHECK_EQ(port.sent, 2u);
  cyclic.stop();
}

TEST(gateway_cyclic_stop_inside_inject_cancels_the_executing_timeout) {
  GatewayPort port;
  CanGateway gateway;
  CyclicSend cyclic(&port, 0x321, false, false, 4, true);
  auto &scheduler = App.scheduler;
  scheduler = {};
  cyclic.setup(&gateway);
  port.full = true;
  port.on_refusal = [&] { cyclic.stop(); };
  scheduler.wake_at(4);
  CHECK_EQ(port.calls, 1u);
  CHECK_EQ(scheduler.pending_count(), 0u);
  CHECK_EQ(scheduler.arms, 1u);
  port.full = false;
  scheduler.wake_at(20);
  CHECK_EQ(port.sent, 0u);
  CHECK_EQ(port.calls, 1u);
}

TEST(gateway_cyclic_restart_inside_inject_leaves_only_the_restart_timer) {
  GatewayPort port;
  CanGateway gateway;
  CyclicSend cyclic(&port, 0x321, false, false, 4, true);
  auto &scheduler = App.scheduler;
  scheduler = {};
  cyclic.setup(&gateway);
  port.full = true;
  port.on_refusal = [&] {
    cyclic.stop();
    cyclic.start();
  };
  scheduler.wake_at(5);
  CHECK_EQ(scheduler.pending_count(), 1u);
  CHECK_EQ(scheduler.arms, 2u);
  port.full = false;
  scheduler.wake_at(8);
  CHECK_EQ(port.calls, 1u);
  CHECK_EQ(port.sent, 0u);
  scheduler.wake_at(9);
  CHECK_EQ(port.sent, 1u);
  CHECK_EQ(scheduler.pending_count(), 1u);
  cyclic.stop();
}

TEST(gateway_cyclic_failed_gateway_does_not_send_or_rearm) {
  GatewayPort port;
  CanGateway gateway;
  CyclicSend cyclic(&port, 0x321, false, false, 4, true);
  auto &scheduler = App.scheduler;
  scheduler = {};
  cyclic.setup(&gateway);
  gateway.failed = true;
  scheduler.wake_at(4);
  CHECK_EQ(port.calls, 0u);
  CHECK_EQ(scheduler.pending_count(), 0u);
  CHECK_EQ(scheduler.arms, 1u);
}

TEST(gateway_cyclic_disabled_setup_and_stop_leave_no_timer) {
  GatewayPort port;
  CanGateway gateway;
  CyclicSend cyclic(&port, 0x321, false, false, 4, false);
  auto &scheduler = App.scheduler;
  scheduler = {};
  cyclic.start();
  CHECK(scheduler.pending_count() == 0);  // An early action must wait for setup.
  cyclic.stop();
  cyclic.setup(&gateway);
  CHECK(!cyclic.is_running());
  CHECK(scheduler.pending_count() == 0);
  scheduler.wake_at(30);
  CHECK_EQ(port.calls, 0u);
  cyclic.start();
  CHECK(cyclic.is_running());
  scheduler.wake_at(32);
  cyclic.start();  // A redundant start must preserve phase.
  scheduler.wake_at(34);
  CHECK_EQ(port.calls, 1u);
  cyclic.stop();
  CHECK(!cyclic.is_running());
  CHECK(scheduler.pending_count() == 0);
  scheduler.wake_at(70);
  CHECK_EQ(port.calls, 1u);
  cyclic.start();
  scheduler.wake_at(73);
  CHECK_EQ(port.calls, 1u);
  scheduler.wake_at(74);
  CHECK_EQ(port.calls, 2u);
  cyclic.stop();
}

TEST(gateway_send_action_calls_inject_once_with_id_and_data) {
  GatewayPort port;
  port.tx_enabled = false;
  InjectAction<> action;
  action.parent_ = &port;
  action.set_can_id(0x456);
  uint8_t data[]{0xAA, 0x55};
  action.set_data_static(data, 2);
  unsigned continued = 0;
  action.next = [&] { ++continued; };
  // Continuation on refusal is structural: production play() returns void.
  // The host play_complex adapter models that continuation, not ESPHome's scheduler.
  action.play_complex();
  CHECK_EQ(port.calls, 1u);
  CHECK_EQ(continued, 1u);
  CHECK_EQ(port.last_id, 0x456u);
  CHECK(port.last_data == (std::vector<uint8_t>{0xAA, 0x55}));
}
}  // namespace gateway_sender_test

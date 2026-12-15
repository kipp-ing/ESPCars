// Real cyclic/action bodies with a recording inject boundary. The automation
// adapter models stock synchronous play -> next; ESPHome scheduling is not run.
#include "gateway_core.h"
#include "harness.h"
#include <functional>
#include <vector>

namespace gateway_sender_test {
using namespace esphome::can_gateway;
struct GatewayPort {
  unsigned calls = 0;
  bool accepted = false;
  uint32_t last_id = 0;
  std::vector<uint8_t> last_data;
  bool inject(uint32_t id, bool, bool, const uint8_t *data, uint8_t len) {
    ++calls;
    last_id = id;
    last_data.clear();
    if (len != 0)
      last_data.assign(data, data + len);
    return accepted;
  }
};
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

TEST(gateway_sender_payload_limits) {
  GatewayPort port;
  CyclicSend cyclic(&port, 0x123, false, false, 10, true);
  uint8_t bytes[]{1, 2, 3, 4, 5, 6, 7, 8, 9};
  cyclic.set_data(bytes, sizeof(bytes));
  cyclic.loop(10);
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
  CyclicSend cyclic(&port, 0x321, false, false, 100, true);
  uint8_t data[]{0x12, 0x34};
  cyclic.set_data(data, 2);
  cyclic.loop(99);
  CHECK_EQ(port.calls, 0u);
  for (uint32_t due : {100, 200, 300}) {
    cyclic.loop(due);
    cyclic.loop(due);
  }
  CHECK_EQ(port.calls, 3u);  // Refusals consumed their ticks too.
  port.accepted = true;
  cyclic.loop(301);
  CHECK_EQ(port.calls, 3u);
  cyclic.loop(400);
  CHECK_EQ(port.calls, 4u);
  cyclic.loop(1050);  // Stall resyncs the schedule to 1050.
  cyclic.loop(1050);
  cyclic.loop(1051);
  cyclic.loop(1149);
  CHECK_EQ(port.calls, 5u);
  cyclic.loop(1150);
  CHECK_EQ(port.calls, 6u);
  CHECK_EQ(port.last_id, 0x321u);
  CHECK(port.last_data == (std::vector<uint8_t>{0x12, 0x34}));
  cyclic.stop();
  CHECK(!cyclic.is_running());
  cyclic.loop(1250);
  CHECK_EQ(port.calls, 6u);
  cyclic.start();
  CHECK(cyclic.is_running());
  CHECK_EQ(port.calls, 6u);  // start/stop themselves send nothing.
  cyclic.loop(1250);
  CHECK_EQ(port.calls, 7u);
  GatewayPort phase;
  CyclicSend paced(&phase, 0x321, false, false, 100, true);
  paced.set_data(data, 2);
  paced.loop(110);  // Ten ms late: the next deadline remains 200, not 210.
  paced.loop(199);
  CHECK_EQ(phase.calls, 1u);
  paced.loop(200);
  CHECK_EQ(phase.calls, 2u);
}

TEST(gateway_send_action_calls_inject_once_with_id_and_data) {
  GatewayPort port;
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

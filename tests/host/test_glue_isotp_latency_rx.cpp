#include "harness.h"
#include "isotp_latency_stubs.h"

#define ESPT_LATENCY
#define ESPT_MEMORY_GAUGE
#define ESPCARS_ISOTP_LATENCY_RX
#include "transport_runtime.h"

using namespace esphome;
using namespace esphome::isotp;
using loop_metrics::events;

namespace {
void receive(IsoTpProtocol &tp, std::initializer_list<uint8_t> bytes) {
  tp.on_frame({0x708, bytes.begin(), static_cast<uint8_t>(bytes.size()), false, false});
}
}  // namespace

TEST(isotp_latency_rx_initial_fc_retry_and_message_dispatch_share_key) {
  can_gateway::GatewayPort port;
  IsoTpProtocol tp(&port, 0x700, 0x708, false);
  loop_metrics::marks.clear();
  bool delivered = false;
  tp.add_on_message_callback([&](MessageView msg) {
    CHECK_EQ(events.size(), 4u);
    CHECK(!events.at(3).start);
    CHECK_EQ(msg.size, 14u);
    delivered = true;
  });
  tp.setup();
  CHECK_EQ(loop_metrics::marks.size(), 2u);
  CHECK(std::string(loop_metrics::marks.at(0)) == "itp_setup_begin");
  CHECK(std::string(loop_metrics::marks.at(1)) == "itp_buffers_ready");
  events.clear();
  tp.set_block_size(1);
  port.accept = false;
  receive(tp, {0x10, 14, 1, 2, 3, 4, 5, 6});
  tp.call_loop();
  CHECK_EQ(events.size(), 1u);
  CHECK(events.at(0).start);
  CHECK_EQ(events.at(0).endpoint, 2u);
  port.accept = true;
  tp.call_loop();
  CHECK_EQ(events.size(), 2u);
  CHECK(!events.at(1).start);
  CHECK_EQ(events.at(1).endpoint, 2u);
  CHECK_EQ(events.at(0).key, events.at(1).key);

  receive(tp, {0x21, 7, 8, 9, 10, 11, 12, 13});
  CHECK_EQ(events.size(), 2u);  // block FC is not an initial FC
  receive(tp, {0x22, 14});
  CHECK(!delivered);
  CHECK_EQ(events.size(), 3u);
  tp.call_loop();
  CHECK(delivered);
  CHECK(events.at(2).start);
  CHECK_EQ(events.at(2).endpoint, 3u);
  CHECK_EQ(events.at(3).endpoint, 3u);
  CHECK_EQ(events.at(2).key, events.at(0).key);
  CHECK_EQ(events.at(3).key, events.at(0).key);
}

TEST(isotp_latency_rx_replacement_and_counter_wrap_keep_keys_scoped) {
  can_gateway::GatewayPort port;
  IsoTpProtocol first(&port, 0x700, 0x708, false);
  IsoTpProtocol second(&port, 0x701, 0x709, false);
  first.setup();
  second.setup();
  events.clear();
  port.accept = false;
  receive(first, {0x10, 14, 1, 2, 3, 4, 5, 6});
  receive(first, {0x01, 42});
  receive(second, {0x01, 43});
  port.accept = true;
  first.call_loop();
  CHECK_EQ(events.size(), 5u);  // old FC never ends
  const auto original = events.at(0).key;
  CHECK_EQ(events.at(1).key, original + 1);
  CHECK_EQ(events.at(1).key, events.at(2).key);
  CHECK_EQ(events.at(3).key, events.at(4).key);
  CHECK(events.at(3).key != original);
  for (uint32_t i = 0; i < 65535; ++i) {
    events.clear();
    receive(first, {0x01, 42});
  }
  CHECK_EQ(events.at(0).key, original);
  CHECK_EQ(events.at(1).key, original);
}

TEST(isotp_latency_rx_back_to_back_messages_end_with_their_own_keys) {
  can_gateway::GatewayPort port;
  IsoTpProtocol tp(&port, 0x700, 0x708, false);
  tp.add_on_message_callback([](MessageView) {});
  tp.setup();
  events.clear();

  receive(tp, {0x01, 42});
  receive(tp, {0x01, 43});
  CHECK_EQ(events.size(), 3u);
  CHECK(events.at(0).start);
  CHECK(events.at(1).start);
  CHECK(!events.at(2).start);
  CHECK_EQ(events.at(2).key, events.at(0).key);
  CHECK(events.at(0).key != events.at(1).key);

  tp.call_loop();
  CHECK_EQ(events.size(), 4u);
  CHECK(!events.at(3).start);
  CHECK_EQ(events.at(3).key, events.at(1).key);
}

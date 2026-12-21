#include "harness.h"
#include "isotp_latency_stubs.h"

#define ESPT_LATENCY
#define ESPCARS_ISOTP_LATENCY_TX
#include "transport_runtime.h"

using namespace esphome;
using namespace esphome::isotp;
using loop_metrics::events;

namespace {
void flow_control(IsoTpProtocol &tp, uint8_t pci) {
  const uint8_t data[] = {pci, 1, 0};
  tp.on_frame({0x708, data, sizeof(data), false, false});
}
}  // namespace

TEST(isotp_latency_tx_one_sample_per_accepted_cts_and_transfer) {
  can_gateway::GatewayPort port;
  IsoTpProtocol tp(&port, 0x700, 0x708, false);
  tp.setup();
  events.clear();
  const uint8_t payload[14]{};
  CHECK(tp.send(payload, sizeof(payload)));
  CHECK(!tp.send(payload, sizeof(payload)));
  flow_control(tp, 0x30);  // still offering FF
  tp.call_loop();
  flow_control(tp, 0x31);  // WAIT
  CHECK_EQ(events.size(), 1u);
  CHECK(events.at(0).start);
  CHECK_EQ(events.at(0).endpoint, 3u);
  flow_control(tp, 0x30);
  flow_control(tp, 0x30);  // duplicate CTS cannot re-arm
  port.accept = false;
  tp.call_loop();
  CHECK_EQ(events.size(), 2u);
  port.accept = true;
  tp.call_loop();
  CHECK_EQ(events.size(), 3u);
  flow_control(tp, 0x30);
  tp.call_loop();
  CHECK_EQ(events.size(), 6u);
  CHECK_EQ(tp.messages_sent(), 1u);
  for (unsigned i = 1; i < 5; ++i) {
    CHECK_EQ(events.at(i).endpoint, 2u);
    CHECK_EQ(events.at(i).start, i % 2 == 1);
    CHECK_EQ(events.at(i).key, events.at(0).key);
  }
  CHECK_EQ(events.at(5).endpoint, 3u);
  CHECK(!events.at(5).start);
  CHECK_EQ(events.at(5).key, events.at(0).key);
}

TEST(isotp_latency_tx_stalled_block_does_not_end_on_next_send) {
  transport_now = 0;
  can_gateway::GatewayPort port;
  IsoTpProtocol tp(&port, 0x700, 0x708, false);
  tp.setup();
  events.clear();
  const uint8_t payload[14]{};
  CHECK(tp.send(payload, sizeof(payload)));
  tp.call_loop();
  flow_control(tp, 0x30);
  port.accept = false;
  tp.call_loop();
  transport_now = 1000;
  tp.call_loop();
  CHECK_EQ(tp.transfers_failed(), 1u);
  port.accept = true;
  CHECK(tp.send(payload, 1));
  tp.call_loop();
  CHECK_EQ(events.size(), 4u);
  CHECK_EQ(events.at(2).endpoint, 3u);
  CHECK_EQ(events.at(3).endpoint, 3u);
  CHECK(events.at(2).start);
  CHECK(!events.at(3).start);
  CHECK_EQ(events.at(2).key, events.at(0).key + 1);
  CHECK_EQ(events.at(3).key, events.at(2).key);
  transport_now = 0;
}

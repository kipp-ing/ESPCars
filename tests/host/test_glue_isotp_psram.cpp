// isotp built with USE_ISOTP_PSRAM: what is left of the instance when PSRAM cannot supply its buffers.
#include "harness.h"
#define USE_SENSOR
#define LOG_UPDATE_INTERVAL(...) ((void) 0)
#define LOG_SENSOR(...) ((void) 0)
#include "transport_runtime.h"

#include <initializer_list>

using namespace esphome;
using namespace esphome::isotp;
namespace {
struct Consumer : IsoTpConsumer {
  unsigned errors{0}, messages{0}, sent{0};
  void on_message(const MessageView & /*msg*/) override { ++messages; }
  void on_error(IsoTpError /*error*/) override { ++errors; }
  void on_sent() override { ++sent; }
};

void receive(IsoTpProtocol &tp, std::initializer_list<uint8_t> bytes) {
  tp.on_frame({0x708, bytes.begin(), static_cast<uint8_t>(bytes.size()), false, false});
}
}  // namespace

TEST(isotp_psram_buffers_allow_a_transfer_when_allocation_succeeds) {
  transport_psram_allocations_left = ~0U;
  can_gateway::GatewayPort port;
  IsoTpProtocol tp(&port, 0x700, 0x708, false);
  Consumer consumer;
  tp.set_consumer(&consumer);
  tp.setup();
  CHECK(!tp.failed);
  CHECK(tp.port_health() == can_gateway::PortHealth::UP);
  port.health_pass();
  CHECK(tp.reported_port_up());
  const uint8_t payload[1]{0x3E};
  CHECK(tp.send(payload, sizeof(payload)));
  tp.loop();
  CHECK_EQ(port.sent.size(), 1u);
}

TEST(isotp_psram_allocation_failure_fails_the_instance_and_stays_inert) {
  // Fail the TX, RX and delivery allocation in turn.
  for (unsigned succeeding = 0; succeeding < 3; ++succeeding) {
    transport_logs.clear();
    transport_log_levels.clear();
    transport_psram_allocations_left = succeeding;
    can_gateway::GatewayPort port;
    IsoTpProtocol tp(&port, 0x700, 0x708, false);
    Consumer consumer;
    tp.set_consumer(&consumer);
    unsigned callbacks = 0;
    tp.add_on_message_callback([&](const MessageView &) { ++callbacks; });
    tp.setup();

    CHECK(tp.failed);
    CHECK(tp.port_health() == can_gateway::PortHealth::NOT_RUNNING);  // what uds sees, though the port is up
    CHECK_EQ(std::count(transport_log_levels.begin(), transport_log_levels.end(), 'E'), 1);
    CHECK_EQ(transport_psram_live, 0);  // the buffers that did allocate are released
    port.health_pass();
    CHECK(port.reported_up());
    CHECK(!tp.reported_port_up());

    transport_logs.clear();
    transport_log_levels.clear();
    const uint8_t payload[20]{};
    CHECK(!tp.send(payload, 1));
    CHECK(!tp.send(payload, sizeof(payload)));
    CHECK_EQ(tp.sends_refused(), 2u);
    // One WARN names the reason; a cyclic sender adds nothing.
    CHECK_EQ(transport_log_levels.size(), 1u);
    CHECK(!transport_log_levels.empty() && transport_log_levels.front() == 'W');
    CHECK(!transport_logs.empty() && transport_logs.front().find("send refused: PSRAM") != std::string::npos);
    CHECK(!tp.is_busy());
    receive(tp, {0x01, 0x7E});                    // Single Frame
    receive(tp, {0x10, 0x14, 1, 2, 3, 4, 5, 6});  // First Frame: would be answered with flow control
    receive(tp, {0x30, 0x00, 0x00});
    tp.loop();
    tp.loop();
    CHECK(!tp.receiving());
    CHECK_EQ(port.sent.size(), 0u);
    CHECK_EQ(consumer.messages + consumer.errors + consumer.sent + callbacks, 0u);

    transport_logs.clear();
    tp.dump_config();
    bool unavailable = false;
    for (const auto &line : transport_logs)
      unavailable |= line.find("unavailable (PSRAM allocation failed)") != std::string::npos;
    CHECK(unavailable);
  }
  transport_psram_allocations_left = ~0U;
}

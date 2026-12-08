// A separate executable is essential: this production build has no USE_CCP_WRITE.
#include "harness.h"
#include "transport_runtime.h"
using namespace esphome;

// Mutation: make write_allowed_ honor allow_write_ even without USE_CCP_WRITE.
TEST(ccp_s3_binary_without_write_support_refuses_all_write_opcodes) {
  can_gateway::GatewayPort port;
  ccp::CcpHub hub(&port);
  hub.set_allow_write(true);
  for (uint8_t opcode : {0x03, 0x23, 0x16, 0x19, 0x10, 0x18, 0x22, 0x11, 0x0C, 0x21, 0x20, 0x13, 0x12, 0x05}) {
    transport_logs.clear();
    CHECK(!hub.raw(&opcode, 1));
    CHECK_EQ(transport_logs.size(), 1u);
    if (!transport_logs.empty())
      CHECK(transport_logs.back().find("built without CCP writes") != std::string::npos);
    CHECK_EQ(port.inject_calls, 0u);
  }
  CHECK(port.sent.empty());
  CHECK(hub.connect());  // The build still supports non-write CROs.
}

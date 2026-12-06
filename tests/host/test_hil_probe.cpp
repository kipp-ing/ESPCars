#include "harness.h"
#include "../hil/hil_gate_logic.h"

TEST(hil_mcp_echo_ack_and_stable_passive_plateau) {
  CHECK(hil::mcp_echo_verdict(true, 0, 0, 0, 0, false) == 1);
  CHECK(hil::mcp_echo_verdict(true, 128, 128, 0x15, 0x18, false) == 1);
}

TEST(hil_mcp_echo_faults_are_not_passes) {
  CHECK(hil::mcp_echo_verdict(true, 128, 255, 0x35, 0x18, true) == 2);
  CHECK(hil::mcp_echo_verdict(true, 128, 0, 0, 0x08, true) == 2);  // recovered TXBO still fails
  CHECK(hil::mcp_echo_verdict(true, 0, 0, 0, 0x08, false) == 2);   // stuck dominant
  CHECK(hil::mcp_echo_verdict(false, 128, 128, 0x15, 0x18, false) == 3);
  CHECK(hil::mcp_echo_verdict(true, 120, 128, 0x15, 0x18, false) == 3);  // crossing != plateau
  CHECK(hil::mcp_echo_verdict(true, 0, 0, 0, 0x40, false) == 3);         // aborted != ACK
  CHECK(hil::mcp_echo_verdict(true, 128, 128, 0x15, 0, false) == 3);
}

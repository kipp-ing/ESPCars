#include "harness.h"
#include "../hil/diag_rtt.h"

namespace {
bool respond(hil::DiagRtt &rtt, uint16_t did, size_t size, uint32_t now_us) {
  uint8_t bytes[4000] = {0x62, static_cast<uint8_t>(did >> 8), static_cast<uint8_t>(did)};
  return rtt.on_response(bytes, size, now_us);
}
}  // namespace

TEST(diag_rtt_gaps_and_cumulative_sizes) {
  hil::DiagRtt rtt;
  CHECK(rtt.ready(0));
  CHECK_EQ(rtt.next_did(), 0x0101u);
  rtt.on_accept(100);
  CHECK(!rtt.ready(101));
  CHECK(!respond(rtt, 0x0101, 8, 200));
  CHECK(respond(rtt, 0x0101, 7, 300));
  CHECK(!respond(rtt, 0x0101, 7, 301));
  CHECK(!rtt.ready(20299));
  CHECK(rtt.ready(20300));
  rtt.on_accept(20301);
  CHECK(respond(rtt, 0x0102, 7, 20401));
  CHECK_EQ(rtt.size7.count, 2u);
  CHECK_EQ(rtt.size7.min_or_zero(), 100u);
  CHECK_EQ(rtt.size7.mean_us(), 150u);
  CHECK_EQ(rtt.size7.max_us, 200u);
  CHECK_EQ(rtt.size62.min_or_zero(), 0u);
  rtt.on_accept(50000);
  CHECK(respond(rtt, 0x0103, 62, 50050));
  rtt.on_accept(80000);
  CHECK(respond(rtt, 0x0104, 180, 81000));
  rtt.on_accept(101000);
  CHECK(respond(rtt, 0x0105, 4000, 900000));
  CHECK_EQ(rtt.size62.mean_us(), 50u);
  CHECK_EQ(rtt.size180.mean_us(), 1000u);
  CHECK_EQ(rtt.size4000.mean_us(), 799000u);
  CHECK_EQ(rtt.unanswered, 0u);
}

TEST(diag_rtt_timeout_wrap_and_late_did_never_count_as_next_response) {
  hil::DiagRtt rtt;
  constexpr uint32_t start = UINT32_MAX - 100;
  constexpr uint32_t deadline = start + hil::DiagRtt::REPLY_TIMEOUT_US;
  rtt.on_accept(start);
  CHECK(!rtt.ready(deadline - 1));
  CHECK(!respond(rtt, 0x0101, 7, deadline));
  CHECK(rtt.ready(deadline));
  CHECK_EQ(rtt.unanswered, 1u);
  rtt.on_accept(deadline);
  CHECK(!respond(rtt, 0x0101, 7, deadline + 1));
  CHECK(respond(rtt, 0x0102, 7, deadline + 2));
  CHECK_EQ(rtt.size7.count, 1u);
  CHECK_EQ(rtt.size7.mean_us(), 2u);
  CHECK_EQ(rtt.unanswered, 1u);

  const uint32_t next = deadline + 2 + hil::DiagRtt::REPLY_GAP_US;
  CHECK(rtt.ready(next));
  rtt.on_accept(next);
  CHECK(rtt.ready(next + hil::DiagRtt::REPLY_TIMEOUT_US));
  CHECK(rtt.ready(next + hil::DiagRtt::REPLY_TIMEOUT_US + 1));
  CHECK_EQ(rtt.unanswered, 2u);
}

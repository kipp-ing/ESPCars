// The write-failure split in sd_logger is deliberately tiny and host-tested:
// recovery may retry a card that was actually asked something, but it must stop
// when write() failed before the SD layer saw a single command.

#include "harness.h"
#include "sd_diagnostics.h"

using esphome::sd_logger::card_full_action;
using esphome::sd_logger::CardFullAction;
using esphome::sd_logger::classify_write_failure;
using esphome::sd_logger::SdSpiTraceEntry;
using esphome::sd_logger::SdSpiTraceRing;
using esphome::sd_logger::WriteFailureAction;

namespace {
constexpr bool BUFFER = true;  // the bounce buffer exists
}

TEST(write_failure_without_spi_traffic_stops_recovery) {
  CHECK(classify_write_failure(EIO, 0, BUFFER) == WriteFailureAction::WRITE_FAILURE_ACTION_STOP_NO_BUS_TRAFFIC);
}

TEST(write_failure_with_any_spi_traffic_keeps_the_ladder) {
  CHECK(classify_write_failure(EIO, 1, BUFFER) == WriteFailureAction::WRITE_FAILURE_ACTION_RETRY_RECOVERY);
  CHECK(classify_write_failure(EIO, 3, BUFFER) == WriteFailureAction::WRITE_FAILURE_ACTION_RETRY_RECOVERY);
}

TEST(write_failure_without_a_bounce_buffer_keeps_the_ladder) {
  CHECK(classify_write_failure(EIO, 0, false) == WriteFailureAction::WRITE_FAILURE_ACTION_RETRY_RECOVERY);
  CHECK(classify_write_failure(ENOSPC, 0, false) == WriteFailureAction::WRITE_FAILURE_ACTION_CARD_FULL);
}

TEST(write_failure_enospc_takes_precedence_over_spi_traffic) {
  const auto full = WriteFailureAction::WRITE_FAILURE_ACTION_CARD_FULL;
  CHECK(classify_write_failure(ENOSPC, 0, BUFFER) == full);
  CHECK(classify_write_failure(ENOSPC, 3, BUFFER) == full);
}

TEST(card_full_action_requires_retention_and_an_available_victim_to_retry) {
  for (bool retaining : {false, true}) {
    for (bool reclaimed : {false, true}) {
      const auto failure = classify_write_failure(ENOSPC, 0, BUFFER);
      const auto action = card_full_action(failure, retaining, reclaimed);
      const auto expected =
          !retaining ? CardFullAction::CARD_FULL_ACTION_STOP
                     : (reclaimed ? CardFullAction::CARD_FULL_ACTION_RETRY : CardFullAction::CARD_FULL_ACTION_HOLD);
      CHECK(action == expected);
      CHECK(card_full_action(classify_write_failure(EIO, 0, BUFFER), retaining, reclaimed) ==
            CardFullAction::CARD_FULL_ACTION_STOP);
      CHECK(card_full_action(classify_write_failure(EIO, 1, BUFFER), retaining, reclaimed) ==
            CardFullAction::CARD_FULL_ACTION_STOP);
    }
  }
}

TEST(write_failure_trace_summary_pins_the_failing_span) {
  SdSpiTraceRing trace;

  SdSpiTraceEntry cmd13{};
  cmd13.opcode = 13;
  cmd13.err = 0;
  cmd13.response_raw = 0x00000101u;
  cmd13.response = 0x00000100u;
  trace.append(cmd13);

  SdSpiTraceEntry cmd24{};
  cmd24.opcode = 24;
  cmd24.err = -123;
  trace.append(cmd24);

  const auto summary = trace.summarize(0, trace.write_index());
  CHECK_EQ(summary.commands, 2u);
  CHECK_EQ(summary.available, 2u);
  CHECK_EQ(summary.missing, 0u);
  CHECK_EQ(summary.worst_err, -123);

  const SdSpiTraceEntry first = trace.read(0);
  CHECK_EQ(first.response_raw, 0x00000101u);
  CHECK_EQ(first.response, 0x00000100u);
}

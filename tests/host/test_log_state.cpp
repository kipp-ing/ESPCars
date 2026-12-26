// The word behind the `state` text sensor and the `logging` binary sensor (components/sd_logger/log_state.h).

#include "harness.h"
#include "log_state.h"

#include <string>

using esphome::sd_logger::log_state;
using esphome::sd_logger::LogStateFacts;

namespace {

LogStateFacts healthy() {
  LogStateFacts facts{};
  facts.mounted = true;
  facts.recovery_state = "mounted";
  return facts;
}

LogStateFacts unmounted(const char *recovery_state) {
  LogStateFacts facts{};
  facts.recovery_state = recovery_state;
  return facts;
}

}  // namespace

TEST(log_state_logging_only_with_a_file_that_takes_writes) {
  auto facts = healthy();
  CHECK_EQ(std::string(log_state(facts)), "logging");
  facts.card_full_hold = true;
  CHECK_EQ(std::string(log_state(facts)), "card_full");
}

TEST(log_state_a_requested_close_counts_once_the_file_is_down) {
  auto facts = healthy();
  facts.closing = true;
  CHECK_EQ(std::string(log_state(facts)), "logging");
  facts.mounted = false;
  facts.recovery_state = "off";
  CHECK_EQ(std::string(log_state(facts)), "closed");
}

TEST(log_state_recovery_words_pass_through) {
  for (const char *word :
       {"retrying", "exhausted", "stopped_no_bus_traffic", "card_full", "scan_failed", "format_failed"}) {
    auto facts = unmounted(word);
    CHECK_EQ(std::string(log_state(facts)), word);
    // An old capacity verdict must not hide a failure that came after it.
    facts.read_only = true;
    CHECK_EQ(std::string(log_state(facts)), word);
  }
}

TEST(log_state_without_a_retry_is_read_only_or_failed) {
  for (const char *word : {"idle", "off"}) {
    auto facts = unmounted(word);
    CHECK_EQ(std::string(log_state(facts)), "failed");
    facts.read_only = true;
    CHECK_EQ(std::string(log_state(facts)), "read_only");
  }
}

TEST(log_state_failed_setup_and_debug_freeze) {
  auto facts = healthy();
  facts.failed = true;
  CHECK_EQ(std::string(log_state(facts)), "failed");
  // A freeze keeps the file mounted (seen on the bench), and a close ends it.
  facts = healthy();
  facts.frozen = true;
  CHECK_EQ(std::string(log_state(facts)), "frozen");
  facts.mounted = false;
  facts.closing = true;
  CHECK_EQ(std::string(log_state(facts)), "closed");
}

TEST(log_state_file_opened_between_the_two_reads) { CHECK_EQ(std::string(log_state(unmounted("mounted"))), "logging"); }

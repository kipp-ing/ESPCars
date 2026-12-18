#include "harness.h"

#define ESPT_LATENCY
#define ESPCARS_SD_LATENCY
#include "log_format.h"
#include "tap_translate.h"

#include <vector>

using esphome::can_gateway::tap_latency_key;
using esphome::can_gateway::TapLatencySampler;
using esphome::can_gateway::TapRecord;
using esphome::sd_logger::LogRecord;
using esphome::sd_logger::RecordLatencyTracker;
using esphome::sd_logger::tap_to_log_record;

namespace {
std::vector<uint32_t> completed;
void record_written(uint32_t key) { completed.push_back(key); }
}  // namespace

TEST(sd_latency_tap_tags_survive_translation_and_rotate_through_all_slots) {
  TapLatencySampler sampler;
  // Include the tag wrap and the tap timestamp wrap.
  for (uint32_t i = 1; i <= 256 * 16; ++i) {
    TapRecord tap;
    tap.t_us = 0xFFFFFC00u + i * 31;
    tap.reserved = sampler.next_tag();
    LogRecord rec;
    rec.espt_tag = 0xFF;
    tap_to_log_record(tap, 1, rec);
    CHECK_EQ(rec.espt_tag, tap.reserved);
    if (i % 16 != 0) {
      CHECK_EQ(rec.espt_tag, 0u);
      continue;
    }
    CHECK(rec.espt_tag != 0);
    const auto key = tap_latency_key(tap.t_us, tap.reserved);
    CHECK_EQ(tap_latency_key(rec.t_us, rec.espt_tag), key);
    CHECK_EQ(key & 15, (i / 16 - 1) & 15);
  }
  CHECK(tap_latency_key(123, 16) != tap_latency_key(124, 16));
}

TEST(sd_latency_completes_only_records_whose_last_byte_was_written) {
  completed.clear();
  RecordLatencyTracker tracker;
  tracker.commit(1012, 16);
  tracker.commit(1042, 17);  // Other lines occupy the space between samples.
  tracker.commit(1056, 18);

  tracker.complete(1011, record_written);
  CHECK(completed.empty());
  tracker.complete(1041, record_written);
  CHECK(completed == std::vector<uint32_t>{16});
  tracker.complete(1042, record_written);
  CHECK((completed == std::vector<uint32_t>{16, 17}));

  // A failed write discards the unwritten tail. The next file starts fresh.
  tracker.reset();
  tracker.commit(9, 19);
  tracker.complete(1100, record_written);
  CHECK((completed == std::vector<uint32_t>{16, 17, 19}));
}

TEST(sd_latency_pending_samples_keep_the_latest_sixteen) {
  completed.clear();
  RecordLatencyTracker tracker;
  for (uint32_t i = 0; i < 17; ++i)
    tracker.commit(100 + i, 16 + i);
  tracker.complete(100, record_written);
  CHECK(completed.empty());
  tracker.complete(116, record_written);
  CHECK_EQ(completed.size(), 16u);
  CHECK_EQ(completed.front(), 17u);
  CHECK_EQ(completed.back(), 32u);
}

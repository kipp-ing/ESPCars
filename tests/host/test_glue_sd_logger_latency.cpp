#include "harness.h"

#define ESPT_LATENCY
#define ESPCARS_SD_LATENCY
#include "log_format.h"

#include <vector>

using esphome::sd_logger::UnflushedRecordTracker;

namespace {
std::vector<uint32_t> completed;
void record_written(uint32_t key) { completed.push_back(key); }
}  // namespace

TEST(sd_latency_completes_only_records_whose_last_byte_was_written) {
  completed.clear();
  UnflushedRecordTracker tracker;
  tracker.commit_record(12, 0);
  tracker.commit_text(28);
  tracker.commit_record(42, 1);
  tracker.commit_record(56, 2);

  tracker.consume(11, record_written);
  CHECK(completed.empty());
  tracker.consume(30, record_written);
  CHECK(completed == std::vector<uint32_t>{0});
  CHECK_EQ(tracker.text_count(), 0u);
  CHECK_EQ(tracker.count(), 2u);
  tracker.consume(1, record_written);
  CHECK((completed == std::vector<uint32_t>{0, 1}));

  // A failed write discards the unwritten tail. The next file starts fresh.
  tracker.reset();
  tracker.commit_record(9, 3);
  tracker.consume(9, record_written);
  CHECK((completed == std::vector<uint32_t>{0, 1, 3}));
}

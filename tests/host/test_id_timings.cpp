#include "gateway_core.h"
#include "harness.h"

using namespace esphome::can_gateway;

TEST(id_timings_compact_entry_preserves_defaults) {
  CHECK_EQ(sizeof(IdTimingEntry), 24u);
  IdTimingEntry entry;
  CHECK_EQ(entry.sum_period_us, 0u);
  CHECK_EQ(entry.can_id, 0u);
  CHECK_EQ(entry.count, 0u);
  CHECK_EQ(entry.last_us, 0u);
  CHECK(!entry.extended);
}

TEST(id_timings_wrap_and_sum_beyond_32_bits) {
  IdTimingTable<2> table;
  CHECK_EQ(table.size(), 0u);
  CHECK_EQ(table.overflow(), 0u);
  table.record(0x123, false, 0xFFFFFFF0u);
  table.record(0x123, false, 0x10u);
  CHECK_EQ(table.entry(0).sum_period_us, 32u);
  table.record(0x123, false, 0xFFFFFFF0u);
  table.record(0x123, false, 0x10u);
  const auto &entry = table.entry(0);
  CHECK_EQ(table.size(), 1u);
  CHECK_EQ(entry.can_id, 0x123u);
  CHECK_EQ(entry.count, 4u);
  CHECK_EQ(entry.last_us, 0x10u);
  CHECK_EQ(entry.sum_period_us, 0x100000020ULL);
  CHECK(!entry.extended);
}

TEST(id_timings_full_table_keeps_frame_types_distinct_and_updates_existing_ids) {
  IdTimingTable<2> table;
  table.record(0x123, false, 100);
  table.record(0x123, true, 200);
  table.record(0x456, false, 300);
  CHECK_EQ(table.size(), 2u);
  CHECK_EQ(table.overflow(), 1u);
  table.record(0x123, true, 500);
  table.record(0x123, false, 600);
  CHECK_EQ(table.size(), 2u);
  CHECK_EQ(table.overflow(), 1u);
  CHECK_EQ(table.entry(0).count, 2u);
  CHECK_EQ(table.entry(0).last_us, 600u);
  CHECK_EQ(table.entry(0).sum_period_us, 500u);
  CHECK(!table.entry(0).extended);
  CHECK_EQ(table.entry(1).can_id, 0x123u);
  CHECK_EQ(table.entry(1).count, 2u);
  CHECK_EQ(table.entry(1).last_us, 500u);
  CHECK_EQ(table.entry(1).sum_period_us, 300u);
  CHECK(table.entry(1).extended);
}

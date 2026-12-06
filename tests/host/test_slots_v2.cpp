// Exhaustive batch callback orders; the driver's queued suffix must stay owned.
#include "gateway_core.h"
#include "harness.h"
#include <algorithm>
#include <numeric>
#include <vector>
using namespace esphome::can_gateway;

TEST(v2_tracker_all_batch_orders_keep_other_owners) {
  for (uint8_t batch = 1; batch <= 8; ++batch) {
    std::vector<uint8_t> order(batch);
    std::iota(order.begin(), order.end(), 0);
    do {
      OutstandingTracker<uint8_t, 16, true> tracker;
      for (uint8_t i = 0; i < batch + 2; ++i)
        CHECK(tracker.push(i));
      uint8_t expected = batch + 2;
      for (auto done : order) {
        CHECK_EQ(tracker.complete(done, [](uint8_t) { CHECK(false); }), 0);
        CHECK_EQ(tracker.size(), --expected);
      }
      uint8_t candidate = SLOT_NONE;
      CHECK(tracker.peek_head(candidate));
      CHECK_EQ(candidate, batch);
      CHECK(!tracker.reclaim_head(candidate));  // v2 cannot eagerly reclaim
      tracker.complete(batch, [](uint8_t) { CHECK(false); });
      tracker.complete(batch + 1, [](uint8_t) { CHECK(false); });
      CHECK_EQ(tracker.size(), 0);
    } while (std::next_permutation(order.begin(), order.end()));
  }
}

TEST(v2_tracker_max_pool_capacity_wrap_and_unknown) {
  // Codegen max: route 64+2, inject 64+2; all fit the uint8_t tracker count.
  OutstandingTracker<uint8_t, 132, true> tracker;
  for (unsigned cycle = 0; cycle < 4; ++cycle) {
    for (uint8_t i = 0; i < 132; ++i)
      CHECK(tracker.push(i));
    CHECK(!tracker.push(200));
    CHECK_EQ(tracker.complete(200, [](uint8_t) { CHECK(false); }), 0);
    CHECK_EQ(tracker.size(), 132);
    // Reverse each eight-slot batch, retaining all other entries throughout.
    for (unsigned start = 0; start < 132; start += 8) {
      unsigned end = std::min(start + 8, 132u);
      for (unsigned i = end; i > start; --i) {
        tracker.complete(i - 1, [](uint8_t) { CHECK(false); });
        CHECK_EQ(tracker.size(), 132 - (start + end - i + 1));
      }
    }
    CHECK_EQ(tracker.size(), 0);
  }
}

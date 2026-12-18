#include "harness.h"
#include "../hil/ring_rtt.h"

TEST(ring_rtt_first_return_arms_without_a_sample) {
  hil::RingRtt r;
  r.on_send(1, 1000);
  CHECK(!r.on_return(1, 900000));  // boot transient
  CHECK(r.armed && r.n == 0);
  r.on_send(2, 2000000);
  CHECK(r.on_return(2, 2003000));
  CHECK(r.n == 1 && r.min_us == 3000 && r.max_us == 3000);
}

TEST(ring_rtt_counts_only_the_matching_first_return) {
  hil::RingRtt r;
  r.armed = true;
  r.on_send(7, 0);
  CHECK(!r.on_return(6, 100));  // stale echo of the previous lap
  CHECK(r.on_return(7, 2500));
  CHECK(!r.on_return(7, 2600));  // repeated echo: no second sample
  r.on_send(7, 50000);           // resend while waiting for LIN: not a loss
  CHECK(r.n == 1 && r.lost == 0 && r.mean_us() == 2500);
}

TEST(ring_rtt_resend_before_return_is_lost_and_timed_from_first_submit) {
  hil::RingRtt r;
  r.armed = true;
  r.on_send(9, 100);
  r.on_send(9, 50100);
  CHECK(r.on_return(9, 52100));
  CHECK(r.n == 1 && r.lost == 1 && r.max_us == 52000);
}

static uint32_t fake_counter;
static uint32_t read_fake_counter() { return fake_counter; }

TEST(ring_rtt_probe_sums_the_counter_over_counted_samples_only) {
  hil::RingRtt r;
  r.probe[1] = read_fake_counter;
  fake_counter = 0xFFFFFFF0u;
  r.on_send(1, 0);
  fake_counter = 5;
  CHECK(!r.on_return(1, 100));  // arming return: no sample, no probe sum
  fake_counter = 0xFFFFFFF0u;
  r.on_send(2, 1000);
  fake_counter = 0x10u;  // wrapped: delta 0x20
  CHECK(r.on_return(2, 4000));
  CHECK(r.probe_sum[0] == 0 && r.probe_sum[1] == 0x20 && r.probe_mean(1) == 0x20);
}

TEST(ring_rtt_isr_stamp_splits_wire_and_wait) {
  hil::RingRtt r;
  r.armed = true;
  r.on_send(4, 1000);
  r.on_return_isr(3, 1500);  // stale lap: ignored
  r.on_return_isr(4, 3000);
  r.on_return_isr(4, 3400);  // repeated echo: the first frame counts
  CHECK(r.on_return(4, 3700));
  CHECK(r.split_n == 1 && r.sum_wire_us == 2000 && r.sum_wait_us == 700);
  CHECK(r.min_wire_us == 2000 && r.max_wire_us == 2000 && r.max_wait_us == 700);
  r.on_send(5, 10000);  // no ISR stamp for lap 5: sample counts, split does not
  CHECK(r.on_return(5, 13000));
  CHECK(r.n == 2 && r.split_n == 1);
}

TEST(ring_rtt_micros_wrap_is_harmless) {
  hil::RingRtt r;
  r.armed = true;
  r.on_send(3, 0xFFFFFF00u);
  CHECK(r.on_return(3, 0x00000100u));
  CHECK(r.max_us == 0x200);
}

TEST(ring_rtt_percentiles_use_upper_bucket_edges) {
  hil::RingRtt r;
  for (uint32_t i = 0; i < 99; i++)
    r.add(3001);  // bucket [3000, 3020)
  r.add(25500);   // coarse bucket [25000, 26000)
  CHECK(r.percentile(500) == 3020);
  CHECK(r.percentile(990) == 3020);
  CHECK(r.percentile(1000) == 25500);  // clamped to the exact max
  CHECK(r.over == 0 && r.min_or_zero() == 3001);
}

TEST(ring_rtt_overflow_reports_exact_max) {
  hil::RingRtt r;
  CHECK(r.percentile(500) == 0 && r.min_or_zero() == 0 && r.mean_us() == 0);
  r.add(5);
  r.add(200000);
  CHECK(r.over == 1);
  CHECK(r.percentile(500) == 20);  // upper edge of [0, 20)
  CHECK(r.percentile(990) == 200000);
  CHECK(hil::RingRtt::upper_edge(0) == 20);
  CHECK(hil::RingRtt::upper_edge(hil::RingRtt::FINE_N) == 11000);
  CHECK(hil::RingRtt::upper_edge(hil::RingRtt::BUCKETS - 1) == hil::RingRtt::COARSE_END_US);
}

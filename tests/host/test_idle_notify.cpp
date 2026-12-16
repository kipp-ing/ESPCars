#include "harness.h"
#include "idle_notify_state.h"

#include <thread>

using esphome::can_gateway::IdleNotifyState;

TEST(idle_notify_matches_only_owned_bit_zero_set_and_counts_by_port) {
  IdleNotifyState state;
  int setup_task, group_a, group_b, foreign_group;
  CHECK(state.begin(0, &setup_task));
  state.record(&setup_task, &group_a);
  CHECK(state.end(true));
  CHECK(state.begin(1, &setup_task));
  state.record(&setup_task, &group_b);
  CHECK(state.end(true));

  CHECK(!state.suppress(false, &group_a, 1));
  CHECK(!state.suppress(true, &group_a, 0));
  CHECK(!state.suppress(true, &group_a, 3));
  CHECK(!state.suppress(true, &foreign_group, 1));
  CHECK(!state.suppress(true, nullptr, 1));
  CHECK(state.suppress(true, &group_a, 1));
  CHECK(state.suppress(true, &group_b, 1));
  CHECK(state.suppress(true, &group_b, 1));
  CHECK_EQ(state.suppressed(0), 1u);
  CHECK_EQ(state.suppressed(1), 2u);
}

TEST(idle_notify_refuses_missing_multiple_or_failed_captures) {
  IdleNotifyState state;
  int setup_task, group_a, group_b;
  CHECK(!state.begin(0, nullptr));
  CHECK(state.begin(0, &setup_task));
  CHECK(!state.end(true));
  CHECK(state.begin(0, &setup_task));
  state.record(&setup_task, &group_a);
  state.record(&setup_task, &group_b);
  CHECK(!state.end(true));
  CHECK(state.begin(0, &setup_task));
  state.record(&setup_task, &group_a);
  CHECK(!state.end(false));
  CHECK(state.begin(0, &setup_task));
  state.record(&setup_task, nullptr);
  CHECK(!state.end(true));
  CHECK(!state.suppress(true, &group_a, 1));
  CHECK(!state.suppress(true, &group_b, 1));
}

TEST(idle_notify_multiple_captures_leave_that_port_inert) {
  IdleNotifyState state;
  int setup_task, group_a, group_b, owned_group;
  CHECK(state.begin(0, &setup_task));
  state.record(&setup_task, &group_a);
  state.record(&setup_task, &group_b);
  CHECK(!state.end(true));
  CHECK(!state.enabled(0));
  CHECK_EQ(state.captured(0), 2u);
  CHECK(!state.suppress(true, &group_a, 1));
  CHECK(!state.suppress(true, &group_b, 1));

  CHECK(state.begin(1, &setup_task));
  state.record(&setup_task, &owned_group);
  CHECK(state.end(true));
  CHECK(state.enabled(1));
  CHECK_EQ(state.captured(1), 1u);
  CHECK(state.suppress(true, &owned_group, 1));
  CHECK_EQ(state.captured(0), 2u);
  CHECK_EQ(state.suppressed(0), 0u);
}

TEST(idle_notify_captures_event_groups_by_task_identity) {
  IdleNotifyState state;
  int setup_task, own_group, foreign_group;
  CHECK(state.begin(0, &setup_task));
  std::thread other([&] {
    int other_task;
    state.record(&other_task, &foreign_group);
  });
  state.record(&setup_task, &own_group);
  other.join();
  CHECK(state.end(true));
  CHECK(!state.suppress(true, &foreign_group, 1));
  CHECK(state.suppress(true, &own_group, 1));
}

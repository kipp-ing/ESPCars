#include "gateway_core.h"
#include "harness.h"
using namespace esphome::can_gateway;
TEST(port_health_mapping) {
  CHECK_EQ(port_health(false, false), PortHealth::NOT_RUNNING);
  CHECK_EQ(port_health(false, true), PortHealth::NOT_RUNNING);
  CHECK_EQ(port_health(true, false), PortHealth::UP);
  CHECK_EQ(port_health(true, true), PortHealth::BUS_OFF);
  CHECK_EQ(std::string(port_health_str(PortHealth::UP)), std::string("up"));
  CHECK_EQ(std::string(port_health_str(PortHealth::BUS_OFF)), std::string("bus-off"));
  CHECK_EQ(std::string(port_health_str(PortHealth::NOT_RUNNING)),
           std::string("not running (can_gateway port not started)"));
}
TEST(health_watch_initial_up_no_edge) {
  HealthWatch watch;
  for (int i = 0; i < 20; i++)
    CHECK_EQ(watch.update(PortHealth::UP), HealthWatch::NONE);
}
TEST(health_watch_one_edge_per_transition) {
  HealthWatch watch;
  for (int flap = 0; flap < 3; flap++) {
    CHECK_EQ(watch.update(PortHealth::BUS_OFF), HealthWatch::WENT_DOWN);
    for (int i = 0; i < 20; i++)
      CHECK_EQ(watch.update(PortHealth::BUS_OFF), HealthWatch::NONE);
    CHECK_EQ(watch.update(PortHealth::UP), HealthWatch::CAME_UP);
    CHECK_EQ(watch.update(PortHealth::UP), HealthWatch::NONE);
  }
}
TEST(health_watch_down_to_down_no_edge) {
  HealthWatch watch;
  CHECK_EQ(watch.update(PortHealth::NOT_RUNNING), HealthWatch::WENT_DOWN);
  CHECK_EQ(watch.update(PortHealth::BUS_OFF), HealthWatch::NONE);
  CHECK_EQ(watch.update(PortHealth::NOT_RUNNING), HealthWatch::NONE);
  CHECK_EQ(watch.update(PortHealth::UP), HealthWatch::CAME_UP);
}
TEST(port_health_notifier_tells_listeners_edges_only_and_ignores_overflow) {
  struct Listener : PortHealthListener {
    unsigned edges{0};
    void on_port_health_edge() override { edges++; }
  } first, second;
  PortHealthNotifier<1> notifier;
  notifier.add(&first);
  notifier.add(&second);  // beyond the codegen size
  notifier.update(PortHealth::UP);
  CHECK_EQ(first.edges, 0u);
  notifier.update(PortHealth::BUS_OFF);
  notifier.update(PortHealth::TX_OFF);  // down to down
  CHECK_EQ(first.edges, 1u);
  CHECK(!notifier.reported_up());
  notifier.update(PortHealth::UP);
  CHECK_EQ(first.edges, 2u);
  CHECK(notifier.reported_up());
  CHECK_EQ(second.edges, 0u);
}

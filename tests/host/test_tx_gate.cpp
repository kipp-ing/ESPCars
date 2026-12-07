#include "gateway_core.h"
#include "harness.h"

using namespace esphome::can_gateway;

TEST(tx_state_mapping) {
  static_assert(static_cast<uint8_t>(PortHealth::UP) == 0);
  static_assert(static_cast<uint8_t>(PortHealth::BUS_OFF) == 1);
  static_assert(static_cast<uint8_t>(PortHealth::NOT_RUNNING) == 2);
  for (auto health : {PortHealth::UP, PortHealth::BUS_OFF, PortHealth::NOT_RUNNING, PortHealth::TX_OFF}) {
    for (bool enabled : {false, true}) {
      CHECK_EQ(tx_state(health, enabled), health == PortHealth::UP && !enabled ? PortHealth::TX_OFF : health);
    }
  }
  CHECK_EQ(std::string(port_health_str(PortHealth::TX_OFF)), std::string("transmit switched off"));
}

TEST(port_tx_state_listen_only_ignores_switch) {
  for (auto health : {PortHealth::UP, PortHealth::BUS_OFF, PortHealth::NOT_RUNNING}) {
    for (bool enabled : {false, true}) {
      // A listen-only port never transmits, so its TX state is its controller health.
      CHECK_EQ(port_tx_state(health, true, enabled), health);
      CHECK_EQ(port_tx_state(health, false, enabled), tx_state(health, enabled));
    }
  }
}

TEST(inject_gate_order) {
  for (unsigned bits = 0; bits < 32; ++bits) {
    const bool loop = bits & 1, capable = bits & 2, running = bits & 4, enabled = bits & 8, bus_off = bits & 16;
    InjectRefusal expected;
    // A4's NOT_RUNNING follows WRONG_TASK, preserving the deployed refusal order.
    if (!loop)
      expected = InjectRefusal::WRONG_TASK;
    else if (!running)
      expected = InjectRefusal::NOT_RUNNING;
    else if (!capable)
      expected = InjectRefusal::CANNOT_TRANSMIT;
    else if (!enabled)
      expected = InjectRefusal::TX_OFF;
    else if (bus_off)
      expected = InjectRefusal::BUS_OFF;
    else
      expected = InjectRefusal::NONE;
    CHECK_EQ(inject_gate(loop, capable, running, enabled, bus_off), expected);
  }
}

TEST(inject_refusal_strings_stable) {
  CHECK_EQ(std::string(inject_refusal_str(InjectRefusal::NONE)), std::string("none"));
  CHECK_EQ(std::string(inject_refusal_str(InjectRefusal::WRONG_TASK)),
           std::string("inject requires ESPHome main-loop task"));
  CHECK_EQ(std::string(inject_refusal_str(InjectRefusal::CANNOT_TRANSMIT)), std::string("port cannot transmit"));
  CHECK_EQ(std::string(inject_refusal_str(InjectRefusal::NOT_RUNNING)), std::string("port not running"));
  CHECK_EQ(std::string(inject_refusal_str(InjectRefusal::TX_OFF)), std::string("transmit switched off"));
  CHECK_EQ(std::string(inject_refusal_str(InjectRefusal::BUS_OFF)), std::string("bus off"));
}

TEST(health_watch_tx_off_edges) {
  HealthWatch watch;
  CHECK_EQ(watch.update(PortHealth::UP), HealthWatch::NONE);
  CHECK_EQ(watch.update(PortHealth::TX_OFF), HealthWatch::WENT_DOWN);
  CHECK_EQ(watch.update(PortHealth::BUS_OFF), HealthWatch::NONE);
  CHECK_EQ(watch.update(PortHealth::TX_OFF), HealthWatch::NONE);
  CHECK_EQ(watch.update(PortHealth::BUS_OFF), HealthWatch::NONE);
  CHECK_EQ(watch.update(PortHealth::UP), HealthWatch::CAME_UP);
}

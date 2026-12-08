// Same production fixture with statistics compiled in: offload must stay off.
#define USE_CAN_GATEWAY_STATS
#define USE_CAN_GATEWAY_ID_STATS
#include "gateway_diagnostics_test.inc"

namespace gateway_diagnostics_test {
TEST(gateway_statistics_build_disables_offload) {
  Port port;
  GatewayRoute route(&port, &port, 1, false);
  route.rules_.push_back({0x100, MAX_STANDARD_ID, 0});
  filter_calls = 0;
  port.try_hw_filter_offload_(&route);
  CHECK(!port.hw_filter_engaged_);
  CHECK_EQ(filter_calls, 0u);
}

TEST(gateway_statistics_bus_load_seeds_then_combines_rx_tx) {
  Port port;
  sensor::Sensor load;
  CanGatewaySensorHub hub;
  hub.set_port(&port);
  hub.set_counter_sensor(CanGatewaySensorHub::KIND_BUS_LOAD, &load);
  now_ms = 1000;
  port.rx_bits_ = 1000;
  port.tx_bits_ = 2000;
  hub.update();
  CHECK(load.samples.empty());
  now_ms = 2000;
  port.rx_bits_ += 50000;
  port.tx_bits_ += 12500;
  hub.update();
  CHECK_EQ(load.samples.size(), 1u);
  if (!load.samples.empty())
    CHECK_EQ(load.samples.back(), 50.0f);
}

TEST(gateway_statistics_periodic_lines_seed_and_interval) {
  Port port, dest;
  GatewayRoute route(&port, &dest, 0, true);
  CanGateway gateway(2);
  gateway.add_port(&port);
  gateway.add_route(&route);
  gateway.set_stats_log_interval(10000);
  logs.clear();
  now_ms = 9999;
  gateway.loop();
  CHECK_EQ(matching("TX ownership"), 0u);
  now_ms = 10000;
  gateway.loop();
  CHECK_EQ(matching("TX ownership"), 2u);
  CHECK_EQ(matching("bus load"), 0u);
  now_ms = 19999;
  gateway.loop();
  CHECK_EQ(matching("TX ownership"), 2u);
  port.rx_bits_ = 50000;
  port.tx_bits_ = 12500;
  tec = 6;
  rec = 7;
  port.counters_.inject_isr_refusals.store(3);
  now_ms = 20000;
  gateway.loop();
  CHECK_EQ(matching("TX ownership"), 4u);
  CHECK_EQ(matching("bus load 5.0% (rx 4.0% / tx 1.0%)"), 1u);
  CHECK_EQ(matching("bus_err"), 1u);
  CHECK_EQ(matching("err_events"), 1u);
  CHECK_EQ(matching("tx_fail"), 1u);
  CHECK_EQ(matching("TEC 6, REC 7"), 1u);
  CHECK_EQ(matching("inject_isr_refusals 3"), 1u);  // #157: the ISR refusal count is visible
  gateway.set_stats_log_interval(0);
  now_ms = 40000;
  gateway.loop();
  CHECK_EQ(matching("TX ownership"), 4u);
}

TEST(gateway_statistics_id_mean_overflow_and_one_line_per_pass) {
  Port port;
  port.id_timing_ = new IdTimingTable<16>();
  for (uint32_t id = 0; id < 16; id++) {
    port.id_timing_->record(id, false, 1000);
    port.id_timing_->record(id, false, 1200);
    port.id_timing_->record(id, false, 1600);
  }
  port.id_timing_->record(16, false, 1800);
  port.id_timing_->record(17, false, 1900);
  CHECK_EQ(port.id_timing_->size(), 16u);
  CHECK_EQ(port.id_timing_->overflow(), 2u);
  const auto &entry = port.id_timing_->entry(0);
  CHECK_EQ(entry.count, 3u);
  CHECK_EQ(entry.sum_period_us / (entry.count - 1), 300u);
  logs.clear();
  port.log_statistics_(10000);
  CHECK_EQ(matching("avg"), 0u);
  port.log_id_timings_step_();
  CHECK_EQ(matching("avg 300 us, n 3"), 1u);
  port.log_statistics_(20000);
  CHECK_EQ(matching("cut short after 1 of 16 entries"), 1u);
  for (unsigned pass = 0; pass < 16; pass++) {
    size_t before = matching("avg");
    port.log_id_timings_step_();
    CHECK_EQ(matching("avg"), before + 1);
  }
  CHECK_EQ(matching("ID table full: 2 frames untracked"), 1u);
  port.log_id_timings_step_();
  CHECK_EQ(matching("avg"), 17u);
}
}  // namespace gateway_diagnostics_test

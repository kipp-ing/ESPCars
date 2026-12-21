// Same production fixture with statistics compiled in: offload must stay off.
#define USE_CAN_GATEWAY_STATS
#define USE_CAN_GATEWAY_TX_PRIORITY
#define USE_CAN_GATEWAY_ID_STATS
#define CAN_GATEWAY_HEALTH_LISTENER_COUNT 2
#include "gateway_diagnostics_test.inc"

namespace gateway_diagnostics_test {
TEST(gateway_loop_reports_port_health_edges_to_listeners) {
  struct Listener : PortHealthListener {
    unsigned edges{0};
    void on_port_health_edge() override { edges++; }
  } first, second;
  Port port;
  CanGateway gateway(2);
  gateway.add_port(&port);
  port.running_.store(1);
  port.gateway_enabled_ = &gateway.enabled_;
  port.add_health_listener(&first);
  port.add_health_listener(&second);
  gateway.loop();
  CHECK(port.reported_up());
  CHECK_EQ(first.edges, 0u);
  gateway.set_enabled(false);
  CHECK_EQ(first.edges, 0u);  // the setter only writes the switch
  CHECK(port.reported_up());
  gateway.loop();
  gateway.loop();
  CHECK(!port.reported_up());
  CHECK_EQ(first.edges, 1u);
  CHECK_EQ(second.edges, 1u);
  gateway.set_enabled(true);
  gateway.loop();
  CHECK(port.reported_up());
  CHECK_EQ(first.edges, 2u);
  CHECK_EQ(second.edges, 2u);
}

TEST(gateway_switch_drop_sensor_publishes_held_losses) {
  Port port;
  sensor::Sensor drops;
  CanGatewaySensorHub hub;
  hub.set_port(&port);
  hub.set_counter_sensor(CanGatewaySensorHub::KIND_TX_SWITCH_DROPS, &drops);
  port.tx_switch_drops_.store(7);
  hub.update();
  CHECK_EQ(drops.samples.size(), 1u);
  if (!drops.samples.empty())
    CHECK_EQ(drops.samples.back(), 7.0f);
}

TEST(gateway_single_sample_has_no_period) {
  Port port;
  port.id_timing_ = new IdTimingTable<16>();
  port.id_timing_->record(0x123, true, 1000);
  logs.clear();
  port.arm_id_timings_log_();
  port.log_id_timings_step_();
  port.log_id_timings_step_();
  CHECK_EQ(matching("ID 0x123 X: n 1"), 1u);
  CHECK_EQ(matching("avg"), 0u);
}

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
  dest.index_ = 1;
  GatewayRoute route(&port, &dest, 0, true);
  CanGateway gateway(2);
  gateway.add_port(&port);
  gateway.add_port(&dest);
  gateway.add_route(&route);
  gateway.set_stats_log_interval(10000);
  logs.clear();
  now_ms = 9999;
  gateway.loop();
  CHECK_EQ(matching("TX ownership"), 0u);
  now_ms = 10000;
  gateway.loop();
  CHECK_EQ(matching("TX ownership"), 1u);
  CHECK_EQ(matching("Port 0 stats: TX ownership"), 1u);
  now_ms = 10001;
  gateway.loop();
  CHECK_EQ(matching("TX ownership"), 2u);
  CHECK_EQ(matching("Port 1 stats: TX ownership"), 1u);
  now_ms = 10002;
  gateway.loop();
  CHECK_EQ(matching("TX ownership"), 3u);
  CHECK_EQ(matching("Route 0->1 TX ownership: forward_pool_used 0"), 1u);
  CHECK_EQ(matching("bus load"), 0u);
  now_ms = 19999;
  gateway.loop();
  CHECK_EQ(matching("TX ownership"), 3u);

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
  CHECK_EQ(matching("TEC 6, REC 7; TX ownership"), 1u);
  CHECK_EQ(matching("inject_isr_refusals 3"), 1u);

  // The second port samples traffic that arrived after the interval tick.
  dest.rx_bits_ = 625000;
  now_ms = 20001;
  gateway.loop();
  CHECK_EQ(matching("TX ownership"), 5u);
  CHECK_EQ(matching("Port 1 stats: bus load 50.0%"), 1u);
  now_ms = 20002;
  gateway.loop();
  CHECK_EQ(matching("TX ownership"), 6u);

  gateway.set_stats_log_interval(0);
  now_ms = 40000;
  gateway.loop();
  CHECK_EQ(matching("TX ownership"), 6u);
  tec = rec = 0;
}

TEST(gateway_statistics_pending_set_warns_and_restarts_at_first_port) {
  Port port, dest;
  dest.index_ = 1;
  GatewayRoute route(&port, &dest, 0, true);
  CanGateway gateway(2);
  gateway.add_port(&port);
  gateway.add_port(&dest);
  gateway.add_route(&route);
  gateway.set_stats_log_interval(10000);
  logs.clear();
  now_ms = 10000;
  gateway.loop();
  now_ms = 20000;
  gateway.loop();
  CHECK_EQ(matching("Statistics: previous set cut short after 1 of 3 lines"), 1u);
  CHECK_EQ(matching("Port 0 stats:"), 2u);
  CHECK_EQ(matching("Port 1 stats:"), 0u);
  CHECK_EQ(matching("Route 0->1"), 0u);
  gateway.set_stats_log_interval(0);
  gateway.loop();
  CHECK_EQ(matching("TX ownership"), 2u);
}

TEST(gateway_statistics_merged_port_line_fits_budget_at_max_counters) {
  Port port;
  port.index_ = UINT8_MAX;
  port.bit_rate_ = 1;
  port.log_statistics_(10000);
  port.rx_bits_ = port.tx_bits_ = UINT32_MAX;
  port.counters_.bus_err.store(UINT32_MAX);
  port.counters_.err_events.store(UINT32_MAX);
  port.counters_.tx_fail.store(UINT32_MAX);
  port.counters_.untracked_completions.store(UINT32_MAX);
  port.counters_.double_release_refusals.store(UINT32_MAX);
  port.counters_.inject_isr_refusals.store(UINT32_MAX);
  port.tx_switch_drops_.store(UINT32_MAX);
  tec = rec = UINT16_MAX;
  // The smallest positive bitrate and elapsed time bound the load field widths.
  logs.clear();
  port.log_statistics_(10001);
  CHECK_EQ(logs.size(), 1u);
  CHECK_EQ(matching("bus_err 4294967295, err_events 4294967295, tx_fail 4294967295, TEC 65535, REC 65535; "
                    "TX ownership: untracked_completions 4294967295, double_release_refusals 4294967295, "
                    "outstanding 0, inject_pool_used 0, inject_isr_refusals 4294967295, tx_switch_drops 4294967295"),
           1u);
  // Each uint8_t occupancy may use two more digits than the zero in this fixture.
  if (!logs.empty())
    CHECK(logs.front().size() + 4u <= 400u);
  tec = rec = 0;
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
  port.arm_id_timings_log_();
  CHECK_EQ(matching("avg"), 0u);
  port.log_id_timings_step_();
  CHECK_EQ(matching("avg 300 us, n 3"), 1u);
  port.arm_id_timings_log_();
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

#include "gateway_diagnostics_test.inc"

namespace gateway_diagnostics_test {

TEST(gateway_yield_request_consumed_once) {
  Port port;
  CHECK(!port.take_rx_isr_yield());
  port.rx_isr_yield_ = true;
  CHECK(port.take_rx_isr_yield());
  CHECK(!port.take_rx_isr_yield());
}

TEST(gateway_failed_completion_refuses_foreign_slot) {
  Port owner, other;
  CHECK_EQ(owner.inject_pool_.acquire(), 0);
  auto &slot = owner.inject_slots_[0];
  slot.port = &owner;
  slot.index = 0;
  CHECK(other.outstanding_.push(&slot));
  twai_tx_done_event_data_t failed{false, &slot.frame};
  other.handle_tx_done_isr(&failed);
  CHECK_EQ(other.counters().tx_fail.load(), 1u);
  CHECK_EQ(other.counters().double_release_refusals.load(), 1u);
  CHECK_EQ(owner.inject_pool_.in_use(), 1);
  CHECK_EQ(other.outstanding_.size(), 0);
}

TEST(gateway_patch_writer_guard_preserves_pending_edit) {
  RulePatch patch;
  PatchData initial{};
  initial.and_mask[0] = 0;
  patch.init_(initial, 0xFF, 0x123);
  patch.set_byte(0, 42);
  logs.clear();
  in_isr = true;
  patch.set_byte(0, 1);
  patch.commit();
  in_isr = false;
  CHECK(logs.empty());
  CHECK_EQ(patch.banks_ptr_()->active_patch().or_value[0], 0);
  current_task = &patch;
  const auto saved = now_ms;
  now_ms = 10;
  CHECK(!patch.set_signal(0, 8, false, 2, true));
  patch.commit();
  CHECK_EQ(matching("rewrite requires"), 1u);
  now_ms += 1000;
  patch.set_byte(0, 3);
  CHECK_EQ(matching("rewrite requires"), 2u);
  current_task = nullptr;
  now_ms = saved;
  CHECK_EQ(patch.banks_ptr_()->active_patch().or_value[0], 0);
  patch.commit();
  CHECK_EQ(patch.banks_ptr_()->active_patch().or_value[0], 42);
  CHECK(!patch.set_signal(7, 2, false, 3, true));  // crosses into undeclared byte 1
  patch.commit();
  CHECK_EQ(patch.banks_ptr_()->active_patch().or_value[0], 0xAA);  // declared bit 7 still applies
  CHECK_EQ(patch.banks_ptr_()->active_patch().and_mask[1], 0xFF);
}

TEST(gateway_failed_poll_keeps_last_good_baseline) {
  Port port;
  tec = 8;
  rec = 1;
  port.loop_(500);
  counters_ok = false;
  tec = rec = 100;
  port.loop_(1000);
  CHECK_EQ(port.counters().bus_err.load(), 0u);
  counters_ok = true;
  tec = 16;
  rec = 2;
  port.loop_(1500);
  CHECK_EQ(port.counters().bus_err.load(), 9u);
  tec = rec = 0;
}

TEST(gateway_late_subscriptions_and_staging_failure) {
  Port port;
  port.snapshot_ring_ = new SnapshotRing<4>();
  CanGatewayDecodeSensor early, late;
  port.subscribe_consumer(wire_id, false, &early);
  CHECK(port.start_(nullptr, nullptr, 2));
  logs.clear();
  port.subscribe_consumer(wire_id, false, &late);
  port.subscribe_all(&can_gateway_consumer_trampoline, &late);
  CHECK_EQ(matching("before setup"), 2u);
  CHECK(!port.observe_all_);
  CHECK_EQ(port.subscribers_.size(), 1u);
  FrameSnapshot snapshot{};
  port.handle_rx_isr();
  CHECK(port.snapshot_ring_->read_latest(snapshot));
  port.drain_observations_();
  CHECK_EQ(early.samples.size(), 1u);
  receive_result = -1;
  port.handle_rx_isr();
  receive_result = ESP_OK;
  CHECK(!port.snapshot_ring_->read_latest(snapshot));
  CHECK_EQ(port.counters().observed.load(), 1u);
  wire_data[0] ^= 1;
  port.handle_rx_isr();
  port.drain_observations_();
  wire_data[0] ^= 1;
  CHECK_EQ(early.samples.size(), 2u);
  CHECK(late.samples.empty());
}

TEST(gateway_diagnostics_real_gateway_default_is_enabled) {
  CanGateway gateway(2);
  CHECK(gateway.is_enabled());
}

TEST(gateway_fifo_loss_sensors_without_statistics) {
  Port port;
  CanGatewaySensorHub hub;
  sensor::Sensor refused, drops;
  hub.set_port(&port);
  hub.set_counter_sensor(CanGatewaySensorHub::KIND_INJECT_REFUSED, &refused);
  hub.set_counter_sensor(CanGatewaySensorHub::KIND_TX_SWITCH_DROPS, &drops);
  port.counters_.inject_refused = 9;
  hub.update();
  CHECK_EQ(refused.samples.size(), 1u);
  CHECK_EQ(drops.samples.size(), 1u);
  if (!refused.samples.empty() && !drops.samples.empty()) {
    CHECK_EQ(refused.samples.back(), 9.0f);
    CHECK_EQ(drops.samples.back(), 0.0f);
  }
}

TEST(gateway_diagnostics_hub_publishes_matching_counters) {
  Port port;
  GatewayRoute route(&port, &port, 0, true);
  CanGatewaySensorHub route_hub, port_hub;
  sensor::Sensor sensors[14];
  route.counters_.forwarded = 11;
  route.counters_.filtered = 12;
  route.counters_.tx_full = 13;
  route.counters_.bus_off = 14;
  route.counters_.disabled = 15;
  port.counters_.injected = 16;
  port.counters_.tx_fail = 17;
  port.counters_.bus_err = 18;
  port.counters_.recoveries = 19;
  port.counters_.observed = 23;
  port.counters_.observe_overflow = 24;
  counters_ok = true;
  tec = 20;
  rec = 21;
  route_hub.set_route(&route);
  port_hub.set_port(&port);
  for (uint8_t kind = 0; kind < 14; kind++) {
    if (kind == CanGatewaySensorHub::KIND_BUS_LOAD)
      continue;
    (kind <= 4 ? route_hub : port_hub).set_counter_sensor(kind, &sensors[kind]);
  }
  route_hub.update();
  port_hub.update();
  for (uint8_t kind = 0; kind < 14; kind++) {
    if (kind == CanGatewaySensorHub::KIND_BUS_LOAD)
      continue;
    CHECK_EQ(sensors[kind].samples.size(), 1u);
    if (!sensors[kind].samples.empty())
      CHECK_EQ(sensors[kind].samples.back(), 11 + kind);
  }
}

#ifndef USE_CAN_GATEWAY_STATS
TEST(gateway_diagnostics_observed_route_and_snapshot_disable_offload) {
  Port port;
  GatewayRoute route(&port, &port, 1, false);
  route.rules_.push_back({0x100, MAX_STANDARD_ID, 0});
  filter_calls = 0;
  port.try_hw_filter_offload_(&route);
  CHECK(port.hw_filter_engaged_);
  CHECK_EQ(filter_calls, 1u);
  port.hw_filter_engaged_ = false;
  CanGatewaySensorHub hub;
  hub.set_route(&route);
  CHECK(route.observed_);
  port.try_hw_filter_offload_(&route);
  CHECK(!port.hw_filter_engaged_);
  CHECK_EQ(filter_calls, 1u);
  route.observed_ = false;
  port.snapshot_ring_ = new SnapshotRing<4>();
  port.try_hw_filter_offload_(&route);
  CHECK(!port.hw_filter_engaged_);
  CHECK_EQ(filter_calls, 1u);
}
#endif

TEST(gateway_diagnostics_last_frame_throttle_and_format) {
  Port port;
  port.snapshot_ring_ = new SnapshotRing<4>();
  text_sensor::TextSensor text;
  port.last_frame_sensor_ = &text;
  FrameSnapshot a{};
  a.can_id = 0x100;
  a.dlc = 1;
  a.data[0] = 0xAB;
  port.snapshot_ring_->push(a);
  port.loop_(500);
  CHECK(text.samples.empty());
  FrameSnapshot b = a;
  b.can_id = 0x101;
  b.data[0] = 0xCD;
  port.snapshot_ring_->push(b);
  port.loop_(1000);
  CHECK_EQ(text.samples.size(), 1u);
  if (!text.samples.empty())
    CHECK_EQ(text.samples.back(), std::string("0x101 [1] CD"));
  port.loop_(2000);
  CHECK_EQ(text.samples.size(), 1u);
  b.can_id = 0x18DAF110;
  b.extended = true;
  b.rtr = true;
  b.dlc = 0;
  port.snapshot_ring_->push(b);
  port.loop_(2001);
  CHECK_EQ(text.samples.size(), 2u);
  if (text.samples.size() == 2)
    CHECK_EQ(text.samples.back(), std::string("0x18DAF110 X [0] RTR"));
  b.extended = false;
  b.rtr = false;
  b.can_id = 0x102;
  port.snapshot_ring_->push(b);
  port.loop_(3001);
  CHECK_EQ(text.samples.back(), std::string("0x102 [0]"));
}

// #171 / CG-V48: with on_frame (subscribe_all) the ISR skips the set, so the
// surplus is observed; the boot WARN must not claim otherwise.
TEST(gateway_diagnostics_subscription_overflow_on_frame_port_is_silent_and_dispatches) {
  Port port;
  unsigned accepted = 0, surplus = 0, all = 0;
  auto callback = [](void *ctx, const FrameView &) { ++*static_cast<unsigned *>(ctx); };
  for (uint32_t id = 0; id < 128; id++)
    port.subscribe(id, false, callback, &accepted);
  port.subscribe(128, false, callback, &surplus);
  port.subscribe_all(callback, &all);
  logs.clear();
  port.build_observation_(nullptr);
  CHECK_EQ(matching("extra IDs will not be observed"), 0u);
  uint8_t data[8]{};
  port.observe_frame_(128, false, false, 1, data);
  port.drain_observations_();
  CHECK_EQ(surplus, 1u);
  CHECK_EQ(all, 1u);
}

TEST(gateway_diagnostics_subscription_overflow_warns_and_never_dispatches) {
  Port port;
  unsigned accepted = 0, surplus = 0;
  auto callback = [](void *ctx, const FrameView &) { ++*static_cast<unsigned *>(ctx); };
  for (uint32_t id = 0; id < 128; id++)
    port.subscribe(id, false, callback, &accepted);
  port.subscribe(128, false, callback, &surplus);
  logs.clear();
  port.build_observation_(nullptr);
  CHECK_EQ(matching("over 128 subscribed IDs; extra IDs will not be observed"), 1u);
  uint8_t data[8]{};
  port.observe_frame_(127, false, false, 1, data);
  port.observe_frame_(128, false, false, 1, data);
  port.drain_observations_();
  CHECK_EQ(accepted, 1u);
  CHECK_EQ(surplus, 0u);
}

TEST(gateway_diagnostics_trigger_observes_route_and_drain_is_bounded) {
  Port port;
  GatewayRoute route(&port, &port, 0, true);
  CanGatewayFrameTrigger trigger(&port);
  CHECK(port.observe_all_);
  port.build_observation_(&route);
  CHECK(route.observed_);
  port.set_max_frames_per_loop(2);
  unsigned calls = 0;
  // Register before building on a separate port, exactly as codegen does.
  Port drained;
  drained.subscribe_all([](void *ctx, const FrameView &) { ++*static_cast<unsigned *>(ctx); }, &calls);
  drained.build_observation_(nullptr);
  drained.set_max_frames_per_loop(2);
  uint8_t data[8]{};
  for (uint32_t id = 0; id < 5; id++)
    drained.observe_frame_(id, false, false, 1, data);
  drained.drain_observations_();
  CHECK_EQ(calls, 2u);
  drained.drain_observations_();
  CHECK_EQ(calls, 4u);
  drained.drain_observations_();
  CHECK_EQ(calls, 5u);
  drained.drain_observations_();
  CHECK_EQ(calls, 5u);
}

// #171 (D19): an RTR frame's receive buffer holds stale bytes from an earlier frame.
// on_frame gets zeros for them, with the RTR flag and the DLC kept; a data
// frame still gets its bytes and zero padding.
TEST(gateway_diagnostics_on_frame_rtr_gets_zero_data_and_keeps_dlc) {
  Port port;
  CanGatewayFrameTrigger trigger(&port);
  port.build_observation_(nullptr);
  struct Fired {
    uint32_t id;
    CanGatewayFrameData data;
    uint8_t dlc;
    bool extended, rtr;
  };
  std::vector<Fired> fired;
  trigger.fired = [&](uint32_t id, CanGatewayFrameData data, uint8_t dlc, bool extended, bool rtr) {
    fired.push_back({id, data, dlc, extended, rtr});
  };
  const uint8_t stale[8]{0xDE, 0xAD, 0xBE, 0xEF, 0x11, 0x22, 0x33, 0x44};
  port.observe_frame_(0x7DF, false, true, 8, stale);
  port.observe_frame_(0x18DAF110, true, true, 3, stale);
  port.observe_frame_(0x100, false, false, 2, stale);
  port.drain_observations_();
  CHECK_EQ(fired.size(), 3u);
  if (fired.size() == 3) {
    CHECK(fired[0].rtr);
    CHECK_EQ(fired[0].dlc, 8u);
    CHECK(fired[1].rtr && fired[1].extended);
    CHECK_EQ(fired[1].dlc, 3u);
    for (int frame = 0; frame < 2; ++frame)
      for (int byte = 0; byte < 8; ++byte)
        CHECK_EQ(fired[frame].data.bytes[byte], 0u);
    CHECK(!fired[2].rtr);
    CHECK_EQ(fired[2].dlc, 2u);
    CHECK_EQ(fired[2].data.bytes[0], 0xDEu);
    CHECK_EQ(fired[2].data.bytes[1], 0xADu);
    for (int byte = 2; byte < 8; ++byte)
      CHECK_EQ(fired[2].data.bytes[byte], 0u);
  }
}

TEST(gateway_diagnostics_bus_off_callbacks_once_per_edge) {
  Port port;
  unsigned off = 0, recovered = 0;
  port.add_on_bus_off_callback([&]() { ++off; });
  port.add_on_recovered_callback([&]() { ++recovered; });
  port.loop_(0);
  CHECK_EQ(off, 0u);
  CHECK_EQ(recovered, 0u);
  port.state_ = TWAI_ERROR_BUS_OFF;
  port.loop_(1);
  port.loop_(2);
  CHECK_EQ(off, 1u);
  CHECK_EQ(recovered, 0u);
  port.state_ = TWAI_ERROR_ACTIVE;
  port.loop_(3);
  port.loop_(4);
  CHECK_EQ(off, 1u);
  CHECK_EQ(recovered, 1u);
}

static void check_route_counts(const GatewayRoute &route, uint32_t fwd, uint32_t filtered, uint32_t full, uint32_t off,
                               uint32_t disabled) {
  CHECK_EQ(route.counters().forwarded.load(), fwd);
  CHECK_EQ(route.counters().filtered.load(), filtered);
  CHECK_EQ(route.counters().tx_full.load(), full);
  CHECK_EQ(route.counters().bus_off.load(), off);
  CHECK_EQ(route.counters().disabled.load(), disabled);
}
TEST(gateway_diagnostics_rx_counts_each_outcome_once) {
  Port source, dest;
  GatewayRoute route(&source, &dest, 0, true);
  source.route_out_ = &route;
  std::atomic<uint8_t> enabled{false};
  source.gateway_enabled_ = &enabled;
  for (int i = 0; i < 3; i++)
    source.handle_rx_isr();
  check_route_counts(route, 0, 0, 0, 0, 3);
  enabled = true;
  dest.state_ = TWAI_ERROR_BUS_OFF;
  source.handle_rx_isr();
  check_route_counts(route, 0, 0, 0, 1, 3);
  dest.state_ = TWAI_ERROR_ACTIVE;
  for (unsigned i = 0; i < 4; i++)
    CHECK(route.pool_.acquire() != SLOT_NONE);
  source.handle_rx_isr();
  check_route_counts(route, 0, 0, 1, 1, 3);
  for (unsigned i = 0; i < 4; i++)
    route.pool_.release(i);
  route.table_.default_drop = true;
  source.handle_rx_isr();
  check_route_counts(route, 0, 1, 1, 1, 3);
  route.table_.default_drop = false;
  dest.tx_queue_depth_ = 0;
  source.handle_rx_isr();
  check_route_counts(route, 0, 1, 2, 1, 3);
  dest.tx_queue_depth_ = 8;
  transmit_result = -1;
  source.handle_rx_isr();
  check_route_counts(route, 0, 1, 3, 1, 3);
  transmit_result = ESP_OK;
  source.handle_rx_isr();
  check_route_counts(route, 1, 1, 3, 1, 3);
  CHECK_EQ(route.counters().total(), 9u);
}

TEST(gateway_diagnostics_decode_sees_pre_patch_bytes) {
  Port source, dest;
  GatewayRoute route(&source, &dest, 1, true);
  PatchData patch{};
  patch.and_mask[0] = 0;
  patch.or_value[0] = 0x77;
  PatchBanks banks;
  banks.init(patch);
  RuleEntry rule{0x100, MAX_STANDARD_ID, RULE_FLAG_HAS_PATCH};
  rule.banks = &banks;
  route.rules_.push_back(rule);
  route.table_.rules = route.rules_.data();
  route.table_.rule_count = 1;
  std::atomic<uint8_t> enabled{true};
  source.gateway_enabled_ = &enabled;
  source.route_out_ = &route;
  CanGatewayDecodeSensor numeric;
  numeric.set_signal(0, 1, false, false, false);
  source.subscribe_consumer(0x100, false, &numeric);
  source.build_observation_(&route);
  wire_id = 0x100;
  wire_data[0] = 0x12;
  source.handle_rx_isr();
  source.drain_observations_();
  CHECK_EQ(numeric.samples.size(), 1u);
  if (!numeric.samples.empty())
    CHECK_EQ(numeric.samples.back(), 0x12);
  CHECK_EQ(route.slots_[0].payload[0], 0x77);
}

TEST(gateway_diagnostics_error_deltas_ignore_falls_and_count_failures) {
  Port port;
  counters_ok = true;
  tec = rec = 0;
  port.loop_(500);
  tec = 16;
  rec = 3;
  port.loop_(1000);
  CHECK_EQ(port.counters().bus_err.load(), 19u);
  tec = 0;
  rec = 1;
  port.loop_(1500);
  CHECK_EQ(port.counters().bus_err.load(), 19u);
  tec = 8;
  rec = 2;
  port.loop_(2000);
  CHECK_EQ(port.counters().bus_err.load(), 28u);
  TxSlot &slot = port.inject_slots_[0];
  slot.port = &port;
  slot.index = 0;
  CHECK_EQ(port.inject_pool_.acquire(), 0);
  CHECK(port.outstanding_.push(&slot));
  twai_tx_done_event_data_t failed{false, &slot.frame};
  port.handle_tx_done_isr(&failed);
  CHECK_EQ(port.counters().tx_fail.load(), 1u);
  CHECK_EQ(port.inject_pool_.acquire(), 0);
  port.reclaim_orphan_(&slot);
  CHECK_EQ(port.counters().tx_fail.load(), 2u);
}

TEST(gateway_diagnostics_failed_error_read_publishes_neither_gauge) {
  Port port;
  CanGatewaySensorHub hub;
  sensor::Sensor t, r;
  hub.set_port(&port);
  hub.set_counter_sensor(CanGatewaySensorHub::KIND_TEC, &t);
  hub.set_counter_sensor(CanGatewaySensorHub::KIND_REC, &r);
  counters_ok = false;
  hub.update();
  CHECK(t.samples.empty());
  CHECK(r.samples.empty());
  counters_ok = true;
  tec = 6;
  rec = 7;
  hub.update();
  CHECK_EQ(t.samples.size(), 1u);
  CHECK_EQ(r.samples.size(), 1u);
}

TEST(gateway_diagnostics_observation_counts_overflow_and_keeps_order) {
  Port port, idle;
  std::vector<uint32_t> ids;
  port.subscribe_all(
      [](void *ctx, const FrameView &v) { static_cast<std::vector<uint32_t> *>(ctx)->push_back(v.can_id); }, &ids);
  port.build_observation_(nullptr);
  uint8_t data[8]{};
  for (uint32_t id = 0; id < 19; id++) {
    port.observe_frame_(id, false, false, 1, data);
    idle.observe_frame_(id, false, false, 1, data);
  }
  CHECK_EQ(port.counters().observed.load(), 16u);
  CHECK_EQ(port.counters().observe_overflow.load(), 3u);
  CHECK_EQ(idle.counters().observed.load(), 0u);
  CHECK_EQ(idle.counters().observe_overflow.load(), 0u);
  port.drain_observations_();
  CHECK_EQ(ids.size(), 16u);
  for (size_t i = 0; i < ids.size(); i++)
    CHECK_EQ(ids[i], i);
}

TEST(gateway_diagnostics_tap_exists_at_enable_and_observes_route) {
  Port port, idle;
  port.set_log_tap(true);
  port.set_log_tap_tx(true);
  GatewayRoute route(&port, &idle, 0, true);
  std::atomic<uint8_t> enabled{false};
  bool saw_ring = false;
  at_enable = [&]() {
    saw_ring = port.log_tap_ring() != nullptr && port.log_tap_tx_ring_ != nullptr;
    // The real route-less ISR is live at node enable, before routes are wired.
    port.handle_rx_isr();
  };
  CHECK(port.start_(&route, &enabled, 2));
  at_enable = {};
  CHECK(saw_ring);
  CHECK(route.observed_);
  CHECK(idle.log_tap_ring() == nullptr);
  TapRecord record{};
  CHECK(port.log_tap_ring()->pop(record));
}

TEST(gateway_diagnostics_shed_tap_flags_source_and_rx_overflow) {
  Port source, dest;
  source.index_ = 1;
  source.log_tap_ring_ = new ObserveRing<4, TapRecord>();
  GatewayRoute route(&source, &dest, 0, true);
  source.route_out_ = &route;
  std::atomic<uint8_t> enabled{false};
  source.gateway_enabled_ = &enabled;
  for (uint32_t i = 0; i < 7; i++) {
    wire_id = 0x100 + i;
    source.handle_rx_isr();
  }
  CHECK_EQ(source.log_tap_rx_accepted(), 4u);
  CHECK_EQ(source.log_tap_dropped(), 3u);
  for (uint32_t i = 0; i < 4; i++) {
    TapRecord record{};
    CHECK(source.log_tap_ring()->pop(record));
    CHECK_EQ(record.can_id, 0x100 + i);
    CHECK_EQ(record.source, 1);
    CHECK_EQ(record.flags, TAP_FLAG_SHED);
    CHECK_EQ(record.t_us, 1234u);
  }
  source.log_tap_tx_ring_ = new ObserveRing<4, TapRecord>();
  TxSlot tx;
  twai_tx_done_event_data_t success{true, &tx.frame};
  for (unsigned i = 0; i < 7; i++)
    source.handle_tx_done_isr(&success);
  CHECK_EQ(source.log_tap_tx_accepted(), 4u);
  CHECK_EQ(source.log_tap_rx_accepted(), 4u);
  CHECK_EQ(source.log_tap_dropped(), 6u);  // Three RX plus three TX drops.
  wire_id = 0x100;
}

TEST(gateway_diagnostics_tx_tap_success_failure_rtr_and_overflow) {
  Port port;
  port.index_ = 1;
  port.log_tap_tx_ring_ = new ObserveRing<4, TapRecord>();
  TxSlot slot;
  uint8_t data[]{0xAB};
  slot.frame.buffer = data;
  slot.frame.header.id = 0x123;
  slot.frame.header.dlc = 1;
  twai_tx_done_event_data_t event{false, &slot.frame};
  port.handle_tx_done_isr(&event);
  TapRecord record{};
  CHECK(!port.log_tap_tx_ring()->pop(record));
  CHECK_EQ(port.counters().tx_fail.load(), 1u);
  event.is_tx_success = true;
  port.handle_tx_done_isr(&event);
  CHECK(port.log_tap_tx_ring()->pop(record));
  CHECK_EQ(record.flags, TAP_FLAG_TX);
  CHECK_EQ(record.data[0], 0xAB);
  CHECK_EQ(record.source, 1);
  slot.frame.header.rtr = true;
  port.handle_tx_done_isr(&event);
  CHECK(port.log_tap_tx_ring()->pop(record));
  CHECK_EQ(record.flags, TAP_FLAG_TX | TAP_FLAG_RTR);
  for (uint8_t byte : record.data)
    CHECK_EQ(byte, 0);
  for (unsigned i = 0; i < 7; i++)
    port.handle_tx_done_isr(&event);
  CHECK_EQ(port.log_tap_tx_accepted(), 6u);
  CHECK_EQ(port.log_tap_dropped(), 3u);
  CHECK_EQ(port.log_tap_rx_accepted(), 0u);
}
}  // namespace gateway_diagnostics_test

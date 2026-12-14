// Exercise production TX glue against both HAL ownership contracts.
#define USE_CAN_GATEWAY_TX_PRIORITY
#include "gateway_diagnostics_test.inc"
#include <thread>

namespace gateway_diagnostics_test {

struct PriorityFixture {
  CanGateway gateway{2};
  Port source, dest;
  GatewayRoute route{&source, &dest, 0, true};
  const twai_frame_t *mounted = nullptr;
  unsigned attempts = 0;
  bool refuse = false;

  PriorityFixture() {
    gateway.add_port(&source);
    gateway.add_port(&dest);
    source.route_out_ = &route;
    for (auto *port : {&source, &dest}) {
      port->set_tx_priority();
      port->set_tx_queue_depth(4);
      port->gateway_enabled_ = &gateway.enabled_;
      port->node_ = port;
      port->running_.store(1);
      for (uint8_t i = 0; i < CAN_GATEWAY_INJECT_SLOTS; i++) {
        port->inject_slots_[i].port = port;
        port->inject_slots_[i].index = i;
      }
    }
    submit_frame = [this](void *node, twai_frame_t *frame) {
      CHECK(node == &dest);
      CHECK(!dest.is_bus_off());
      CHECK(gateway.is_enabled());
      CHECK(mounted == nullptr);
      attempts++;
      if (refuse)
        return -1;
      mounted = frame;
      return ESP_OK;
    };
    wire_dlc = 1;
    wire_data[0] = 0xA1;
  }
  ~PriorityFixture() {
    submit_frame = nullptr;
    before_receive = nullptr;
  }

  void forward(uint32_t id) {
    wire_id = id;
    source.handle_rx_isr();
  }
  bool inject(uint32_t id, uint8_t payload = 0xB2) { return dest.inject(id, false, false, &payload, 1); }
  void complete(bool success = true) {
    CHECK(mounted != nullptr);
    if (mounted == nullptr)
      return;
    const twai_tx_done_event_data_t event{success, mounted};
    mounted = nullptr;
    dest.handle_tx_done_isr(&event);
  }
  void check_mounted(uint32_t id, uint8_t payload) {
    CHECK_EQ(dest.outstanding_.size(), 1);
    CHECK(mounted != nullptr);
    if (mounted != nullptr) {
      CHECK_EQ(mounted->header.id, id);
      CHECK_EQ(mounted->buffer[0], payload);
    }
  }
  void state(int state) {
    const twai_state_change_event_data_t event{state};
    dest.handle_state_change_isr(&event);
  }
};

TEST(gateway_priority_can_arbitration_rank) {
  constexpr uint32_t base = 0x123;
  constexpr uint32_t ext = base << 18;
  CHECK(tx_arbitration_rank(base - 1, false, true) < tx_arbitration_rank(base, false, false));
  CHECK(tx_arbitration_rank(base, false, false) < tx_arbitration_rank(base, false, true));
  CHECK(tx_arbitration_rank(base, false, true) < tx_arbitration_rank(ext, true, false));
  CHECK(tx_arbitration_rank(base, false, true) < tx_arbitration_rank(ext, true, true));
  CHECK(tx_arbitration_rank(ext, true, false) < tx_arbitration_rank(ext, true, true));
  CHECK(tx_arbitration_rank(ext, true, true) < tx_arbitration_rank(ext + 1, true, false));
  CHECK(tx_arbitration_rank(ext + 0x3FFFF, true, true) < tx_arbitration_rank(base + 1, false, false));
  CHECK(tx_arbitration_rank(ext + 0x3FFFF, true, true) < tx_arbitration_rank(ext + 0x40000, true, false));
  CHECK(tx_arbitration_rank(MAX_STANDARD_ID, false, true) < tx_arbitration_rank(MAX_EXTENDED_ID, true, false));
}

TEST(gateway_priority_interleaves_forward_and_inject_and_preserves_equal_rank_fifo) {
  PriorityFixture f;
  f.forward(0x700);
  CHECK(f.inject(0x200));
  f.forward(0x200);
  CHECK(f.inject(0x100));
  CHECK(!f.inject(0x001));
  f.forward(0x001);
  CHECK_EQ(f.attempts, 1u);
  CHECK_EQ(f.dest.counters_.injected.load(), 2u);
  CHECK_EQ(f.route.counters_.forwarded.load(), 2u);
  CHECK_EQ(f.route.counters_.tx_full.load(), 1u);
  f.check_mounted(0x700, 0xA1);
  f.complete();
  f.check_mounted(0x100, 0xB2);
  f.complete();
  f.check_mounted(0x200, 0xB2);
  f.complete();
  f.check_mounted(0x200, 0xA1);
  f.complete();
  CHECK_EQ(f.attempts, 4u);
  CHECK_EQ(f.dest.tx_pending_(), 0);
  CHECK_EQ(f.route.pool_.in_use(), 0);
  CHECK_EQ(f.dest.inject_pool_.in_use(), 0);
}

TEST(gateway_priority_switch_off_blocks_kick_until_loop_drops_held_frames) {
  PriorityFixture f;
  CHECK(f.inject(0x700));
  f.forward(0x200);
  CHECK(f.inject(0x100));
  f.gateway.set_enabled(false);
  CHECK_EQ(f.dest.held_count_, 2);
  CHECK_EQ(f.dest.tx_switch_drops_.load(), 0u);

  f.complete();
  CHECK_EQ(f.attempts, 1u);
  CHECK_EQ(f.dest.outstanding_.size(), 0);
  CHECK_EQ(f.dest.held_count_, 2);
  CHECK(!f.inject(0x001));

  f.dest.loop_(1);
  CHECK_EQ(f.dest.held_count_, 0);
  CHECK_EQ(f.dest.tx_switch_drops_.load(), 2u);
  CHECK_EQ(f.dest.counters_.tx_fail.load(), 0u);
  CHECK_EQ(f.route.pool_.in_use(), 0);
  CHECK_EQ(f.dest.inject_pool_.in_use(), 0);
  f.gateway.set_enabled(true);
  f.dest.loop_(2);
  CHECK_EQ(f.attempts, 1u);
}

TEST(gateway_fifo_port_in_priority_build_submits_in_arrival_order) {
  PriorityFixture f;
  f.dest.tx_priority_ = false;
  std::vector<uint32_t> submitted_ids;
  submit_frame = [&](void *node, twai_frame_t *frame) {
    CHECK(node == &f.dest);
    submitted_ids.push_back(frame->header.id);
    return ESP_OK;
  };
  f.forward(0x700);
  CHECK(f.inject(0x200));
  f.forward(0x100);
  CHECK(f.inject(0x050));
  CHECK(!f.inject(0x001));
  f.forward(0x002);
  CHECK(submitted_ids == (std::vector<uint32_t>{0x700, 0x200, 0x100, 0x050}));
  CHECK_EQ(f.dest.outstanding_.size(), 4);
  CHECK_EQ(f.dest.held_count_, 0);
  CHECK_EQ(f.route.counters_.tx_full.load(), 1u);
}

TEST(gateway_priority_loop_drops_a_late_forward_while_disabled) {
  PriorityFixture f;
  CHECK(f.inject(0x700));
  // The other task can complete its switch write while the RX ISR is
  // already past the switch gate. The ISR takes no task-side mutex.
  before_receive = [&] {
    std::thread switch_task([&] { f.gateway.set_enabled(false); });
    switch_task.join();
  };
  f.forward(0x100);
  CHECK_EQ(f.dest.held_count_, 1);
  f.complete();
  CHECK_EQ(f.attempts, 1u);
  f.dest.loop_(1);
  CHECK_EQ(f.dest.tx_switch_drops_.load(), 1u);
  CHECK_EQ(f.dest.held_count_, 0);
  CHECK_EQ(f.route.pool_.in_use(), 0);
  CHECK_EQ(f.attempts, 1u);
}

TEST(gateway_priority_kick_refusal_keeps_the_best_frame_for_loop_retry) {
  PriorityFixture f;
  CHECK(f.inject(0x700));
  f.forward(0x300);
  CHECK(f.inject(0x100));
  f.refuse = true;
  f.complete();
  CHECK_EQ(f.attempts, 2u);
  CHECK_EQ(f.dest.outstanding_.size(), 0);
  CHECK_EQ(f.dest.held_count_, 2);
  CHECK_EQ(f.dest.inject_pool_.in_use(), 1);
  f.refuse = false;
  f.dest.loop_(1);
  f.check_mounted(0x100, 0xB2);
  f.complete();
  f.check_mounted(0x300, 0xA1);
  f.complete();
  CHECK_EQ(f.dest.tx_pending_(), 0);
}

TEST(gateway_priority_bus_off_discards_held_and_recovers_cleanly) {
  PriorityFixture f;
  CHECK(f.inject(0x700));
  f.forward(0x200);
  CHECK(f.inject(0x100));
  f.state(TWAI_ERROR_BUS_OFF);
#if SOC_TWAI_SUPPORT_FD
  f.complete(false);
#else
  f.mounted = nullptr;  // HAL v1 abandons the head without a completion.
#endif
  CHECK_EQ(f.attempts, 1u);
  f.dest.loop_(1);
  CHECK_EQ(f.dest.counters_.tx_fail.load(), 3u);
  CHECK_EQ(f.route.pool_.in_use(), 0);
  CHECK_EQ(f.dest.inject_pool_.in_use(), 0);
  CHECK_EQ(f.dest.tx_pending_(), 0);
  f.dest.loop_(2);
  CHECK_EQ(f.dest.counters_.tx_fail.load(), 3u);
  f.state(TWAI_ERROR_ACTIVE);
  f.dest.loop_(3);
  CHECK_EQ(f.attempts, 1u);
  CHECK(f.inject(0x400));
  f.check_mounted(0x400, 0xB2);
  f.complete();
  CHECK_EQ(f.dest.tx_pending_(), 0);
}

}  // namespace gateway_diagnostics_test

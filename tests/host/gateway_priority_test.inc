// Exercise production TX glue against both HAL ownership contracts.
#define USE_CAN_GATEWAY_TX_PRIORITY
#define USE_CAN_GATEWAY_OBSERVE_TX
#define USE_CAN_GATEWAY_OBSERVE_TIMESTAMPS
#include "gateway_diagnostics_test.inc"
#include <deque>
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
  bool complete(bool success = true) {
    CHECK(mounted != nullptr);
    if (mounted == nullptr)
      return false;
    const twai_tx_done_event_data_t event{success, mounted};
    mounted = nullptr;
    return on_tx_done_cb(nullptr, &event, &dest);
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
#ifdef CAN_GATEWAY_TWAI_FD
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
  f.dest.loop_(101);  // the recovery: without one the classic ESP32 refuses the end of a bus-off (#331)
  f.state(TWAI_ERROR_ACTIVE);
  f.dest.loop_(102);
  CHECK_EQ(f.attempts, 1u);
  CHECK(f.inject(0x400));
  f.check_mounted(0x400, 0xB2);
  f.complete();
  CHECK_EQ(f.dest.tx_pending_(), 0);
}

// IDF 5.5.6 driver ownership (esp_twai_onchip.c) with one hardware buffer. The buffer holds a
// COPY taken at mount time; the queue holds bare pointers. `fails_mounted` selects what bus-off
// does to the mounted frame: false = HAL v1 on the C6 (no completion, ever), true = classic
// ESP32 (CONFIG_TWAI_ERRATA_FIX_TX_INTR_LOST reports it failed in the same interrupt) and HAL v2.
struct DriverModel {
  struct Wire {
    uint32_t id;
    uint8_t payload;
    bool operator==(const Wire &o) const { return id == o.id && payload == o.payload; }
  };
  PriorityFixture &f;
  bool fails_mounted;
  std::deque<const twai_frame_t *> queue;
  const twai_frame_t *mounted = nullptr;
  Wire buffer{};
  bool busy = false, bus_off = false, recovering = false;
  unsigned recovers = 0;
  std::vector<Wire> wire;

  DriverModel(PriorityFixture &fixture, bool fails) : f(fixture), fails_mounted(fails) {
    submit_frame = [this](void *, twai_frame_t *frame) {
      CHECK(!bus_off);
      if (busy) {
        queue.push_back(frame);
      } else {
        busy = true;
        mount_(frame);
      }
      return ESP_OK;
    };
    recover_node = [this] {
      CHECK(bus_off);
      recovers++;
      recovering = true;
      // Recovery remounts from the queue: an orphan still tracked here stays for good.
      this->check_ownership();
      // A frame held from before this bus-off must not survive into the recovery.
      CHECK_EQ(f.dest.held_count_, 0);
    };
  }
  ~DriverModel() { recover_node = nullptr; }

  size_t owned() const { return queue.size() + (mounted != nullptr); }
  void check_ownership() {
    CHECK_EQ(f.dest.outstanding_.size(), owned());
    for (const auto *frame : queue)
      CHECK(f.dest.owns_slot_(reinterpret_cast<const TxSlot *>(frame)));
  }
  void sent() {
    CHECK(mounted != nullptr && !bus_off);
    if (mounted == nullptr)
      return;
    wire.push_back(buffer);
    done_(true);
    start_();
  }
  void enter_bus_off() {
    CHECK(mounted != nullptr);
    bus_off = true;
    f.state(TWAI_ERROR_BUS_OFF);
    if (fails_mounted) {
      done_(false);
    } else {
      mounted = nullptr;
    }
  }
  void recovered() {
    CHECK(recovering);
    bus_off = recovering = false;
    f.state(TWAI_ERROR_ACTIVE);
    start_();
  }

 private:
  void mount_(const twai_frame_t *frame) {
    mounted = frame;
    buffer = {frame->header.id, frame->buffer[0]};
  }
  void start_() {
    if (queue.empty()) {
      busy = false;
      return;
    }
    const auto *frame = queue.front();
    queue.pop_front();
    mount_(frame);
  }
  void done_(bool success) {
    const twai_tx_done_event_data_t event{success, mounted};
    f.dest.handle_tx_done_isr(&event);
    mounted = nullptr;
  }
};

#ifdef CAN_GATEWAY_TWAI_FD
static constexpr bool BUS_OFF_VARIANTS[] = {true};
#else
static constexpr bool BUS_OFF_VARIANTS[] = {false, true};
#endif

// CG-TX-11 / CG-HLT-10: `hidden` further bus-offs start and are still running when the loop looks again.
static void check_hidden_bus_offs(bool priority, bool fails_mounted, unsigned hidden) {
  PriorityFixture f;
  f.dest.tx_priority_ = priority;
  DriverModel driver(f, fails_mounted);
  unsigned went_off = 0, came_back = 0;
  binary_sensor::BinarySensor sensor;
  f.dest.bus_off_sensor_ = &sensor;
  f.dest.add_on_bus_off_callback([&] { went_off++; });
  f.dest.add_on_recovered_callback([&] { came_back++; });
  logs.clear();
  uint32_t now = 1, delay = 100;
  CHECK(f.inject(0x700));
  driver.enter_bus_off();
  f.dest.loop_(now);
  driver.check_ownership();
  for (unsigned i = 1; i <= hidden; i++) {
    now += delay;
    delay *= 2;
    f.dest.loop_(now);
    CHECK_EQ(driver.recovers, i);
    driver.recovered();
    CHECK(f.inject(0x500 + i));  // before the next loop pass
    CHECK(f.inject(0x400 + i));  // priority: held; fifo: queued in the driver
    driver.enter_bus_off();
    f.dest.loop_(now + 1);
    driver.check_ownership();
    CHECK_EQ(f.dest.held_count_, 0);
  }
  CHECK_EQ(f.dest.counters_.tx_fail.load(), priority ? 1 + 2 * hidden : 1 + hidden);
  // One outage for the application: nothing repeated, nothing "recovered".
  CHECK_EQ(went_off, 1u);
  CHECK_EQ(came_back, 0u);
  CHECK_EQ(f.dest.counters_.recoveries.load(), 0u);
  CHECK_EQ(logs.size(), 1u);
  // Only frames the driver still queues may replay, once each (CG-TX-10); priority leaves none.
  std::vector<DriverModel::Wire> expected;
  for (const auto *frame : driver.queue)
    expected.push_back({frame->header.id, 0xB2});
  CHECK_EQ(expected.size(), priority ? 0 : hidden);
  now += delay;
  f.dest.loop_(now);
  CHECK_EQ(driver.recovers, hidden + 1);
  driver.recovered();
  f.dest.loop_(now + 1);
  CHECK_EQ(came_back, 1u);
  CHECK_EQ(f.dest.counters_.recoveries.load(), 1u);
  CHECK(sensor.samples == (std::vector<bool>{true, false}));
  while (driver.mounted != nullptr)
    driver.sent();
  CHECK(f.inject(0x300, 0xC3));
  CHECK(f.inject(0x200, 0xC2));
  while (driver.mounted != nullptr)
    driver.sent();
  expected.push_back({0x300, 0xC3});
  expected.push_back({0x200, 0xC2});
  CHECK(driver.wire == expected);
  CHECK_EQ(f.dest.tx_pending_(), 0);
  CHECK_EQ(f.dest.inject_pool_.in_use(), 0);
  CHECK_EQ(f.dest.counters_.untracked_completions.load(), 0u);
  CHECK_EQ(f.dest.counters_.double_release_refusals.load(), 0u);
}

TEST(gateway_bus_off_hidden_second_priority) {
  for (bool fails_mounted : BUS_OFF_VARIANTS)
    check_hidden_bus_offs(true, fails_mounted, 1);
}

TEST(gateway_bus_off_hidden_second_fifo) {
  for (bool fails_mounted : BUS_OFF_VARIANTS)
    check_hidden_bus_offs(false, fails_mounted, 1);
}

TEST(gateway_bus_off_hidden_three_in_a_row) {
  for (bool fails_mounted : BUS_OFF_VARIANTS) {
    check_hidden_bus_offs(true, fails_mounted, 3);
    check_hidden_bus_offs(false, fails_mounted, 3);
  }
}

TEST(gateway_bus_off_hidden_does_not_mute_a_one_deep_fifo) {
  for (bool fails_mounted : BUS_OFF_VARIANTS) {
    PriorityFixture f;
    f.dest.tx_priority_ = false;
    f.dest.set_tx_queue_depth(1);
    DriverModel driver(f, fails_mounted);
    CHECK(f.inject(0x700));
    driver.enter_bus_off();
    f.dest.loop_(1);
    f.dest.loop_(101);
    driver.recovered();
    CHECK(f.inject(0x500));
    driver.enter_bus_off();
    f.dest.loop_(102);
    f.dest.loop_(301);
    driver.recovered();
    f.dest.loop_(302);
    CHECK(f.inject(0x100));
    driver.sent();
    CHECK(driver.wire == (std::vector<DriverModel::Wire>{{0x100, 0xB2}}));
  }
}

TEST(gateway_bus_off_recovery_between_two_passes_keeps_the_new_frame) {
  for (bool priority : {true, false}) {
    for (bool fails_mounted : BUS_OFF_VARIANTS) {
      PriorityFixture f;
      f.dest.tx_priority_ = priority;
      DriverModel driver(f, fails_mounted);
      CHECK(f.inject(0x700));
      driver.enter_bus_off();
      f.dest.loop_(1);
      f.dest.loop_(101);
      driver.recovered();
      CHECK(f.inject(0x500));
      CHECK(f.inject(0x400));
      f.dest.loop_(102);
      f.dest.loop_(103);
      CHECK_EQ(f.dest.counters_.recoveries.load(), 1u);
      CHECK_EQ(f.dest.counters_.tx_fail.load(), 1u);
      driver.check_ownership();
      driver.sent();
      driver.sent();
      CHECK(driver.wire == (std::vector<DriverModel::Wire>{{0x500, 0xB2}, {0x400, 0xB2}}));
      CHECK_EQ(f.dest.tx_pending_(), 0);
      CHECK_EQ(driver.recovers, 1u);
    }
  }
}

// The driver may report the mounted frame at bus-off (classic ESP32, always on HAL v2). The loop
// must then leave the next frame alone: the driver still queues its pointer.
TEST(gateway_bus_off_reported_head_keeps_queued_slots_owned) {
  PriorityFixture f;
  f.dest.tx_priority_ = false;
  DriverModel driver(f, true);
  CHECK(f.inject(0x700, 0xA0));
  CHECK(f.inject(0x500, 0xA1));
  CHECK(f.inject(0x400, 0xA2));
  driver.enter_bus_off();
  f.dest.loop_(1);
  driver.check_ownership();
  f.dest.loop_(101);
  driver.recovered();  // mounts 0x500, 0x400 stays queued
  // New frames while 0x500 is on the wire: they must not take the slot of a frame the driver owns.
  CHECK(f.inject(0x301, 0xB1));
  CHECK(f.inject(0x302, 0xB2));
  driver.sent();
  CHECK(f.inject(0x303, 0xB3));
  while (driver.mounted != nullptr)
    driver.sent();
  CHECK(driver.wire ==
        (std::vector<DriverModel::Wire>{{0x500, 0xA1}, {0x400, 0xA2}, {0x301, 0xB1}, {0x302, 0xB2}, {0x303, 0xB3}}));
  CHECK_EQ(f.dest.counters_.tx_fail.load(), 1u);
  CHECK_EQ(f.dest.counters_.untracked_completions.load(), 0u);
  CHECK_EQ(f.dest.tx_pending_(), 0);
}

// Interrupts against the loop at any point between two critical sections. The model checks in
// twai_node_recover() that no orphan is left in the tracker when a recovery starts.
TEST(gateway_bus_off_interrupts_race_the_loop_thread) {
  for (bool priority : {true, false}) {
    for (bool fails_mounted : BUS_OFF_VARIANTS) {
      PriorityFixture f;
      f.dest.tx_priority_ = priority;
      DriverModel driver(f, fails_mounted);
      std::atomic<bool> finished{false};
      std::thread isr([&] {
        for (unsigned step = 0, outages = 0; outages < 300; step++) {
          {
            std::lock_guard<std::mutex> masked(f.dest.mux_);
            if (driver.recovering) {
              driver.recovered();
            } else if (!driver.bus_off) {
              f.forward(0x100 + step % 0x400);
              f.forward(0x100 + step % 0x3FF);
              if (step % 3 != 0) {
                driver.sent();
              } else {
                driver.enter_bus_off();
                outages++;
              }
            }
          }
          std::this_thread::yield();
        }
        finished.store(true);
      });
      uint32_t now = 1;
      while (!finished.load()) {
        f.dest.loop_(now);
        now += 4000;  // every attempt is due at once
      }
      isr.join();
      f.dest.loop_(now);
      driver.check_ownership();
      CHECK_EQ(f.dest.counters_.untracked_completions.load(), 0u);
      CHECK_EQ(f.dest.counters_.double_release_refusals.load(), 0u);
    }
  }
}

}  // namespace gateway_diagnostics_test

#include "gateway_observe_test.inc"

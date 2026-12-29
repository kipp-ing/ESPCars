// Observation glue runs in both HAL variants of the priority fixture.
namespace gateway_diagnostics_test {

struct TxCapture {
  struct Frame {
    uint32_t can_id, t_us;
    uint8_t dlc;
    bool extended, rtr, injected;
    std::array<uint8_t, MAX_FRAME_DATA_LEN> data;
  };
  std::vector<Frame> frames;
  std::vector<const TxCapture *> *delivery_order = nullptr;

  void subscribe(GatewayPort &port) { port.subscribe_tx(&TxCapture::receive, this); }

  static void receive(void *ctx, const TxFrameView &view) {
    auto &capture = *static_cast<TxCapture *>(ctx);
    Frame frame{view.can_id, view.t_us, view.dlc, view.extended, view.rtr, view.injected, {}};
    std::memcpy(frame.data.data(), view.data, frame.data.size());
    capture.frames.push_back(frame);
    if (capture.delivery_order != nullptr)
      capture.delivery_order->push_back(&capture);
  }
};

static void start_tx_observer(PriorityFixture &f, TxCapture &capture) {
  capture.subscribe(f.dest);
  CHECK(f.dest.start_(nullptr, &f.gateway.enabled_, 2));
  f.dest.node_ = &f.dest;
  CHECK(f.dest.observe_tx_ring_ != nullptr);
  CHECK(f.dest.observe_ring_ == nullptr);
  CHECK(f.source.observe_tx_ring_ == nullptr);
}

TEST(gateway_observe_timestamps_shares_rx_time_with_tap_and_stamps_only_consumed_frames) {
  static_assert(sizeof(FrameRecord) == 20);
  CanGateway gateway{2};
  Port port;
  std::vector<uint32_t> timestamps;
  port.subscribe(
      0x123, false,
      [](void *ctx, const FrameView &view) { static_cast<std::vector<uint32_t> *>(ctx)->push_back(view.t_us); },
      &timestamps);
  port.set_log_tap(true);
  CHECK(port.start_(nullptr, &gateway.enabled_, 2));
  timer_us = int64_t{1} << 32;
  timer_reads = 0;
  wire_id = 0x123;
  wire_dlc = 1;
  port.handle_rx_isr();
  CHECK_EQ(timer_reads, 1u);
  wire_id = 0x124;
  port.handle_rx_isr();
  CHECK_EQ(timer_reads, 2u);
  CHECK(timestamps.empty());

  TapRecord record;
  CHECK(port.log_tap_ring()->pop(record));
  CHECK_EQ(record.t_us, 0u);
  CHECK(port.log_tap_ring()->pop(record));
  CHECK_EQ(record.t_us, 1u);
  port.loop_(0);
  CHECK(timestamps == std::vector<uint32_t>{0});

  Port untapped;
  untapped.subscribe_all(
      [](void *ctx, const FrameView &view) { static_cast<std::vector<uint32_t> *>(ctx)->push_back(view.t_us); },
      &timestamps);
  CHECK(untapped.start_(nullptr, &gateway.enabled_, 2));
  untapped.handle_rx_isr();
  CHECK_EQ(timer_reads, 3u);
  untapped.loop_(0);
  CHECK(timestamps == (std::vector<uint32_t>{0, 2}));
}

TEST(gateway_observe_tx_is_pre_setup_only_and_keeps_offload) {
  CanGateway gateway{2};
  Port port, destination;
  GatewayRoute route{&port, &destination, 1, false};
  route.rules_.push_back({0x100, MAX_STANDARD_ID, 0});
  TxCapture capture;
  CHECK(port.observe_tx_ring_ == nullptr);
  capture.subscribe(port);
  CHECK(port.observe_tx_ring_ == nullptr);
  filter_calls = 0;
  CHECK(port.start_(&route, &gateway.enabled_, 2));
  CHECK_EQ(filter_calls, 1u);
  CHECK(port.hw_filter_engaged_);
  CHECK(port.observe_tx_ring_ != nullptr);
  CHECK(port.observe_ring_ == nullptr);
  CHECK(!route.observed_);
  CHECK(destination.start_(nullptr, &gateway.enabled_, 2));
  CHECK(destination.observe_tx_ring_ == nullptr);

  logs.clear();
  capture.subscribe(port);
  capture.subscribe(destination);
  CHECK_EQ(matching("subscriptions must be registered before setup"), 2u);
  CHECK_EQ(port.tx_subscribers_.size(), 1u);
  CHECK(destination.tx_subscribers_.empty());
}

TEST(gateway_observe_tx_setup_reports_internal_allocation_failure) {
  CanGateway gateway{2};
  Port port;
  TxCapture capture;
  capture.subscribe(port);
  fail_tx_ring_allocation = true;
  logs.clear();
  CHECK(!port.start_(nullptr, &gateway.enabled_, 2));
  fail_tx_ring_allocation = false;
  CHECK_EQ(matching("could not allocate TX observation ring"), 1u);
  CHECK(port.node_ == nullptr);
  CHECK(port.observe_tx_ring_ == nullptr);
}

TEST(gateway_observe_tx_delivers_priority_completions_in_loop_with_shared_time) {
  PriorityFixture f;
  std::vector<const TxCapture *> delivery_order;
  TxCapture capture, first;
  capture.delivery_order = first.delivery_order = &delivery_order;
  first.subscribe(f.dest);
  f.dest.set_log_tap(true);
  f.dest.set_log_tap_tx(true);
  start_tx_observer(f, capture);
  f.forward(0x700);
  CHECK(f.inject(0x200));
  CHECK(f.dest.inject(0x100, true, true, nullptr, 0));
  f.gateway.loop();
  CHECK(capture.frames.empty());
  timer_us = (int64_t{1} << 32) + 32;
  timer_reads = tx_isr_wakes = 0;
  CHECK(f.complete());
  CHECK(!f.complete());
  CHECK(!f.complete());
  CHECK_EQ(timer_reads, 3u);
  CHECK_EQ(tx_isr_wakes, 1u);
  CHECK(capture.frames.empty());

  f.gateway.loop();
  CHECK_EQ(capture.frames.size(), 3u);
  CHECK_EQ(first.frames.size(), 3u);
  CHECK(delivery_order == (std::vector<const TxCapture *>{&first, &capture, &first, &capture, &first, &capture}));
  if (capture.frames.size() != 3)
    return;
  const auto &forwarded = capture.frames[0];
  const auto &injected_rtr = capture.frames[1];
  const auto &injected = capture.frames[2];
  CHECK(!forwarded.injected);
  CHECK_EQ(forwarded.can_id, 0x700u);
  CHECK_EQ(forwarded.dlc, 1);
  CHECK_EQ(forwarded.data[0], 0xA1);
  CHECK(!forwarded.extended && !forwarded.rtr);
  CHECK(injected_rtr.injected && injected_rtr.extended && injected_rtr.rtr);
  CHECK_EQ(injected_rtr.can_id, 0x100u);
  CHECK_EQ(injected_rtr.dlc, 0);
  CHECK(injected_rtr.data == (std::array<uint8_t, MAX_FRAME_DATA_LEN>{}));
  CHECK(injected.injected);
  CHECK_EQ(injected.can_id, 0x200u);
  CHECK_EQ(injected.data[0], 0xB2);
  CHECK_EQ(injected.data[1], 0);
  TapRecord tapped;
  for (size_t i = 0; i < capture.frames.size(); i++) {
    CHECK(f.dest.log_tap_tx_ring()->pop(tapped));
    CHECK_EQ(capture.frames[i].can_id, tapped.can_id);
    CHECK_EQ(capture.frames[i].t_us, 32u + i);
    CHECK_EQ(capture.frames[i].t_us, tapped.t_us);
  }
}

TEST(gateway_observe_tx_skips_failed_flushed_and_untracked_completions) {
  PriorityFixture f;
  TxCapture capture;
  start_tx_observer(f, capture);
  timer_reads = tx_isr_wakes = 0;
  f.dest.tx_priority_ = false;
  f.refuse = true;
  CHECK(!f.inject(0x555));
  f.refuse = false;
  f.dest.tx_priority_ = true;
  CHECK(f.inject(0x700));
  CHECK(f.inject(0x250));
  f.gateway.set_enabled(false);
  CHECK(!f.complete(false));
  f.gateway.loop();
  CHECK_EQ(f.dest.tx_switch_drops(), 1u);
  f.gateway.set_enabled(true);

  CHECK(f.inject(0x700));
  const twai_frame_t *halted = f.mounted;
  f.forward(0x200);
  f.state(TWAI_ERROR_BUS_OFF);
#ifdef CAN_GATEWAY_TWAI_FD
  CHECK(!f.complete(false));
#else
  f.mounted = nullptr;  // HAL v1 reclaims the halted head in the loop.
#endif
  f.gateway.loop();
  const twai_tx_done_event_data_t stale{true, halted};
  CHECK(!on_tx_done_cb(nullptr, &stale, &f.dest));

  // This pointer has frame storage only, so reading beyond it is an ASan error.
  const twai_frame_t foreign{};
  const twai_tx_done_event_data_t untracked{true, &foreign};
  CHECK(!on_tx_done_cb(nullptr, &untracked, &f.dest));
  CHECK_EQ(f.dest.counters().untracked_completions.load(), 2u);
  CHECK_EQ(timer_reads, 0u);
  CHECK_EQ(tx_isr_wakes, 0u);
  f.gateway.loop();
  CHECK(capture.frames.empty());

  f.state(TWAI_ERROR_ACTIVE);
  CHECK(f.inject(0x300));
  CHECK(f.complete());
  f.gateway.loop();
  CHECK_EQ(capture.frames.size(), 1u);
  if (!capture.frames.empty())
    CHECK_EQ(capture.frames.front().can_id, 0x300u);
}

TEST(gateway_observe_tx_reports_fifo_driver_completion_order) {
  PriorityFixture f;
  TxCapture capture;
  start_tx_observer(f, capture);
  f.dest.tx_priority_ = false;
  std::vector<const twai_frame_t *> submitted;
  submit_frame = [&](void *, twai_frame_t *frame) {
    submitted.push_back(frame);
    return ESP_OK;
  };
  wire_rtr = true;
  wire_dlc = 8;
  f.forward(0x700);
  wire_rtr = false;
  CHECK(f.inject(0x100));
  if (submitted.size() != 2) {
    CHECK_EQ(submitted.size(), 2u);
    return;
  }
#ifdef CAN_GATEWAY_TWAI_FD
  // The driver can report mounted batch members out of order.
  std::swap(submitted[0], submitted[1]);
  const std::vector<uint32_t> expected{0x100, 0x700};
#else
  const std::vector<uint32_t> expected{0x700, 0x100};
#endif
  for (auto *frame : submitted) {
    const twai_tx_done_event_data_t event{true, frame};
    on_tx_done_cb(nullptr, &event, &f.dest);
  }
  f.gateway.loop();
  std::vector<uint32_t> actual;
  for (const auto &frame : capture.frames) {
    actual.push_back(frame.can_id);
    CHECK_EQ(frame.injected, frame.can_id == 0x100);
    if (frame.can_id == 0x700) {
      CHECK(frame.rtr);
      CHECK_EQ(frame.dlc, 8);
      CHECK(frame.data == (std::array<uint8_t, MAX_FRAME_DATA_LEN>{}));
    }
  }
  CHECK(actual == expected);
  CHECK_EQ(f.dest.outstanding_.size(), 0);
}

TEST(gateway_observe_tx_drops_newest_and_rearms_a_bounded_drain) {
  PriorityFixture f;
  TxCapture capture;
  start_tx_observer(f, capture);
  f.dest.set_max_frames_per_loop(2);
  tx_isr_wakes = loop_wakes = 0;

  const uint32_t depth = CAN_GATEWAY_OBSERVE_QUEUE_DEPTH;
  for (uint32_t id = 0; id <= depth; id++) {
    CHECK(f.inject(id));
    CHECK_EQ(f.complete(), id == 0);
  }
  CHECK_EQ(f.dest.observe_tx_overflow(), 1u);
  CHECK_EQ(f.source.observe_tx_overflow(), 0u);
  CHECK_EQ(tx_isr_wakes, 1u);
  f.gateway.loop();
  CHECK_EQ(capture.frames.size(), 2u);
  CHECK_EQ(loop_wakes, 1u);
  for (uint32_t i = 2; i < depth; i += 2)
    f.gateway.loop();
  CHECK_EQ(capture.frames.size(), depth);
  for (uint32_t i = 0; i < capture.frames.size(); i++)
    CHECK_EQ(capture.frames[i].can_id, i);
  CHECK(f.inject(0x123));
  CHECK(f.complete());
  CHECK_EQ(tx_isr_wakes, 2u);
}

TEST(gateway_observe_tx_spsc_delivers_intact_records_from_a_thread) {
  PriorityFixture f;
  TxCapture capture;
  start_tx_observer(f, capture);
  constexpr uint32_t frames = 1024;
  constexpr uint32_t start_us = 100;
  timer_us = start_us;
  std::atomic<bool> done{false};
  std::atomic<bool> accepted{true};
  std::thread producer([&] {
    for (uint32_t i = 0; i < frames; i++) {
      if (!f.inject(i, static_cast<uint8_t>(i))) {
        accepted.store(false);
        break;
      }
      f.complete();
    }
    done.store(true, std::memory_order_release);
  });
  while (!done.load(std::memory_order_acquire)) {
    f.dest.drain_tx_observations_();
    std::this_thread::yield();
  }
  producer.join();
  f.dest.drain_tx_observations_();
  CHECK(accepted.load());
  CHECK(!capture.frames.empty());
  CHECK_EQ(capture.frames.size() + f.dest.observe_tx_overflow(), frames);
  uint32_t previous = 0;
  for (const auto &frame : capture.frames) {
    CHECK_EQ(frame.t_us, start_us + frame.can_id);
    CHECK_EQ(frame.data[0], static_cast<uint8_t>(frame.can_id));
    CHECK(frame.injected);
    CHECK(frame.can_id >= previous);
    previous = frame.can_id + 1;
  }
}

}  // namespace gateway_diagnostics_test

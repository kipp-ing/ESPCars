// IDF 5.5.6 v2 event model at the production loop/TX callback boundary.
// A mutex models same-core interrupt exclusion, not lock-free tracker access.
#include "gateway_core.h"
#include "harness.h"
#include <mutex>
#include <thread>

#ifndef SOC_TWAI_SUPPORT_FD
#define SOC_TWAI_SUPPORT_FD 1
#endif
#define CAN_GATEWAY_TX_SLOTS 16
#define CAN_GATEWAY_INJECT_SLOTS 16
#define IRAM_ATTR
#define ESP_LOGW(...) ((void) 0)
#define ESP_LOGI(...) ((void) 0)
#define portENTER_CRITICAL(mux) (mux)->lock()
#define portEXIT_CRITICAL(mux) (mux)->unlock()

namespace gateway_hal_test {
using namespace esphome::can_gateway;
static constexpr uint8_t TWAI_ERROR_ACTIVE = 0, TWAI_ERROR_BUS_OFF = 1;
struct Frame {
  uint32_t sequence = 0;
};
using twai_frame_t = Frame;
struct twai_tx_done_event_data_t {
  bool is_tx_success;
  const Frame *done_tx_frame;
};
struct twai_state_change_event_data_t {
  uint8_t new_sta;
};
struct GatewayRoute;
struct GatewayPort;
struct TxSlot {
  Frame frame;
  uint8_t index = 0;
  GatewayRoute *route = nullptr;
  GatewayPort *port = nullptr;
};
struct GatewayRoute {
  GatewayPort *to_ = nullptr;
  SlotPool<16> pool_;
  TxSlot slots_[16];
};
struct Callback {
  void call() {}
};
struct GatewayPort {
  void loop_(uint32_t);
  void handle_tx_done_isr(const twai_tx_done_event_data_t *);
  void handle_state_change_isr(const twai_state_change_event_data_t *);
  void reclaim_orphan_(TxSlot *);
#include "gateway_owns_slot_.inc"
#include "gateway_release_slot.inc"
  bool read_error_counters(uint16_t &, uint16_t &) const { return false; }
  std::atomic<uint8_t> state_{TWAI_ERROR_ACTIVE};
  uint8_t last_loop_state_ = TWAI_ERROR_ACTIVE;
  RecoveryBackoff backoff_;
  Callback bus_off_callback_, recovered_callback_;
  std::atomic<bool> bus_off_head_halted_{false};
#if SOC_TWAI_SUPPORT_FD
  OutstandingTracker<TxSlot *, 16, true> outstanding_;
#else
  OutstandingTracker<TxSlot *, 16> outstanding_;
#endif
  std::mutex mux_;
  PortCounters counters_;
  uint32_t last_err_poll_ms_ = 0;
  static constexpr uint32_t ERR_POLL_INTERVAL_MS = 500;
  bool err_counters_seeded_ = false;
  uint16_t last_tec_ = 0, last_rec_ = 0;
  int node_ = 0;
  SlotPool<16> inject_pool_;
  TxSlot inject_slots_[16];
  void submit(uint8_t n) {
    for (uint8_t i = 0; i < n; ++i) {
      uint8_t idx = inject_pool_.acquire();
      CHECK(idx != SLOT_NONE);
      if (idx == SLOT_NONE)
        return;
      inject_slots_[idx].index = idx;
      inject_slots_[idx].port = this;
      inject_slots_[idx].frame.sequence = i;
      CHECK(outstanding_.push(&inject_slots_[idx]));
    }
  }
  void enter_bus_off() {
    std::lock_guard<std::mutex> lock(mux_);
    twai_state_change_event_data_t event{TWAI_ERROR_BUS_OFF};
    handle_state_change_isr(&event);
  }
  void done(uint8_t i, bool success = false) {
    std::lock_guard<std::mutex> lock(mux_);
    twai_tx_done_event_data_t event{success, &inject_slots_[i].frame};
    handle_tx_done_isr(&event);
  }
};
static void twai_node_recover(int) {}
#include "gateway_port_loop.inc"
#include "gateway_tx_done.inc"
#include "gateway_reclaim.inc"
#include "gateway_state_change.inc"

#if SOC_TWAI_SUPPORT_FD
TEST(gateway_null_release_preserves_live_slot) {
  GatewayPort port;
  port.submit(1);
  port.release_slot_(nullptr);
  CHECK_EQ(port.counters_.double_release_refusals.load(), 1u);
  CHECK_EQ(port.inject_pool_.in_use(), 1);
  port.done(0);
  CHECK_EQ(port.counters_.tx_fail.load(), 1u);
  CHECK_EQ(port.inject_pool_.in_use(), 0);
  CHECK_EQ(port.outstanding_.size(), 0);
}

TEST(v2_bus_off_mounted_batch_and_queued) {
  for (uint8_t batch = 1; batch <= 8; ++batch) {
    GatewayPort p;
    p.submit(batch + 2);
    p.state_.store(TWAI_ERROR_BUS_OFF);
    for (uint8_t i = 0; i < batch; ++i)
      p.done(i);
    p.loop_(1);
    CHECK_EQ(p.outstanding_.size(), 2);
    CHECK_EQ(p.inject_pool_.in_use(), 2);
    CHECK(p.inject_pool_.is_used(batch));
    CHECK(p.inject_pool_.is_used(batch + 1));
  }
}

TEST(v2_completion_before_loop_reclaim_thread) {
  GatewayPort p;
  p.submit(5);
  std::thread isr([&] {
    p.state_.store(TWAI_ERROR_BUS_OFF);
    p.done(0);
    p.done(1);
  });
  isr.join();
  p.loop_(1);
  CHECK_EQ(p.outstanding_.size(), 3);
  CHECK_EQ(p.inject_pool_.in_use(), 3);
  CHECK(p.inject_pool_.is_used(2));
}

TEST(v2_completion_after_loop_reclaim_thread) {
  GatewayPort p;
  p.submit(5);
  p.state_.store(TWAI_ERROR_BUS_OFF);
  p.loop_(1);
  CHECK_EQ(p.outstanding_.size(), 5);
  CHECK_EQ(p.inject_pool_.in_use(), 5);
  std::thread isr([&] {
    p.done(1);
    p.done(0);
  });
  isr.join();
  CHECK_EQ(p.outstanding_.size(), 3);
  CHECK_EQ(p.inject_pool_.in_use(), 3);
}

TEST(v2_out_of_order_batch_preserves_other_driver_owners) {
  GatewayPort p;
  p.submit(10);  // eight mounted, two queued
  for (uint8_t i : {7, 3, 5, 0, 6, 1, 4, 2}) {
    p.done(i, true);
    for (uint8_t j = 0; j < 10; ++j)
      if (j != i && p.inject_pool_.is_used(j))
        CHECK_EQ(p.inject_slots_[j].frame.sequence, j);
    // In particular, completing 7 must not release any of 0..6.
    if (i == 7) {
      CHECK_EQ(p.outstanding_.size(), 9);
      CHECK_EQ(p.inject_pool_.in_use(), 9);
      for (uint8_t j = 0; j < 7; ++j)
        CHECK(p.inject_pool_.is_used(j));
    }
  }
  CHECK_EQ(p.outstanding_.size(), 2);
  CHECK_EQ(p.inject_pool_.in_use(), 2);
}

TEST(v2_recovery_replay_keeps_payload_and_drains_pool) {
  GatewayPort p;
  p.submit(10);
  p.state_.store(TWAI_ERROR_BUS_OFF);
  for (uint8_t i = 0; i < 8; ++i)
    p.done(i);
  p.loop_(1);
  // The driver retains these exact pointers in its software queue.
  const Frame *queued[] = {&p.inject_slots_[8].frame, &p.inject_slots_[9].frame};
  // Reuse ALL available slots. Premature reclaim of queued 8 would overwrite
  // the retained pointer's payload, reproducing a stale frame after recovery.
  std::vector<uint8_t> reused;
  for (;;) {
    auto idx = p.inject_pool_.acquire();
    if (idx == SLOT_NONE)
      break;
    reused.push_back(idx);
    p.inject_slots_[idx].frame.sequence = 99;
  }
  CHECK_EQ(reused.size(), 14);  // 16 pool entries minus the two queued driver owners
  CHECK(p.inject_pool_.is_used(8));
  p.state_.store(TWAI_ERROR_ACTIVE);
  p.loop_(2);
  // Witness reads the replayed driver pointers, not the tracker's copy.
  CHECK_EQ(queued[0]->sequence, 8);
  CHECK_EQ(queued[1]->sequence, 9);
  p.done(9, true);
  p.done(8, true);
  for (auto idx : reused)
    p.inject_pool_.release(idx);
  CHECK_EQ(p.outstanding_.size(), 0);
  CHECK_EQ(p.inject_pool_.in_use(), 0);
  CHECK_EQ(p.counters_.tx_fail.load(), 8);
}
TEST(v2_loop_and_batch_callbacks_overlap_on_real_threads) {
  GatewayPort p;
  p.submit(10);
  p.state_.store(TWAI_ERROR_BUS_OFF);
  std::atomic<bool> ready{false}, go{false}, finished{false};
  std::thread isr([&] {
    ready.store(true, std::memory_order_release);
    while (!go.load(std::memory_order_acquire))
      std::this_thread::yield();
    for (uint8_t i : {7, 3, 5, 0, 6, 1, 4, 2}) {
      p.done(i);
      std::this_thread::yield();
    }
    finished.store(true, std::memory_order_release);
  });
  while (!ready.load(std::memory_order_acquire))
    std::this_thread::yield();
  go.store(true, std::memory_order_release);
  do {
    p.loop_(1);
    // Host exclusion models the device's masked-interrupt ownership snapshot.
    std::lock_guard<std::mutex> lock(p.mux_);
    CHECK_EQ(p.outstanding_.size(), p.inject_pool_.in_use());
    CHECK(p.inject_pool_.is_used(8));
    CHECK(p.inject_pool_.is_used(9));
  } while (!finished.load(std::memory_order_acquire));
  isr.join();
  CHECK_EQ(p.outstanding_.size(), 2);
  CHECK_EQ(p.counters_.tx_fail.load(), 8);
}

TEST(v2_untracked_completion_refuses_release_and_counts) {
  GatewayPort p;
  p.submit(2);
  p.done(0, true);
  auto idx = p.inject_pool_.acquire();
  CHECK_EQ(idx, 0);
  p.inject_slots_[idx].frame.sequence = 99;
  // Duplicate callback arrives before the replacement is submitted: do not free it.
  p.done(0, true);
  CHECK(p.inject_pool_.is_used(0));
  CHECK(p.inject_pool_.is_used(1));
  CHECK_EQ(p.outstanding_.size(), 1);
  CHECK_EQ(p.counters_.untracked_completions.load(), 1);
  CHECK_EQ(p.counters_.double_release_refusals.load(), 1);
}
#else
TEST(v1_bus_off_reclaims_one_and_lazy_completion_self_heals) {
  GatewayPort p;
  p.submit(4);
  p.enter_bus_off();
  p.loop_(1);
  p.loop_(2);
  CHECK_EQ(p.outstanding_.size(), 3);
  CHECK(!p.inject_pool_.is_used(0));
  CHECK_EQ(p.counters_.tx_fail.load(), 1);
  // A repeated report without a mounted frame must not take a queued one.
  p.enter_bus_off();
  p.loop_(3);
  CHECK_EQ(p.outstanding_.size(), 3);
  // A completion of a later frame reclaims the older ones (v1 lazy reclaim).
  p.state_.store(TWAI_ERROR_ACTIVE);
  p.done(2, true);
  CHECK(!p.inject_pool_.is_used(1));
  CHECK_EQ(p.outstanding_.size(), 1);
  p.done(3, true);
  CHECK_EQ(p.inject_pool_.in_use(), 0);
  CHECK_EQ(p.counters_.tx_fail.load(), 2);
  CHECK_EQ(p.counters_.untracked_completions.load(), 0);
  CHECK_EQ(p.counters_.double_release_refusals.load(), 0);
}

TEST(v1_eager_reclaim_checks_pool_owner_before_pop) {
  GatewayPort p;
  p.submit(2);
  p.inject_slots_[0].index = 1;  // head no longer identifies its pool entry
  p.enter_bus_off();
  p.loop_(1);
  CHECK_EQ(p.outstanding_.size(), 2);
  CHECK_EQ(p.inject_pool_.in_use(), 2);
  CHECK_EQ(p.counters_.double_release_refusals.load(), 1);
}
#endif

TEST(hal_forward_completion_returns_only_its_original_route_slot) {
  GatewayPort p;
  GatewayRoute route;
  route.to_ = &p;
  auto idx = route.pool_.acquire();
  auto &slot = route.slots_[idx];
  slot.index = idx;
  slot.route = &route;
  CHECK(p.outstanding_.push(&slot));
  p.submit(1);
  twai_tx_done_event_data_t event{true, &slot.frame};
  p.handle_tx_done_isr(&event);
  CHECK_EQ(route.pool_.in_use(), 0);
  CHECK_EQ(p.inject_pool_.in_use(), 1);
  CHECK_EQ(p.outstanding_.size(), 1);
  CHECK_EQ(p.counters_.double_release_refusals.load(), 0);
  p.done(0, true);
  CHECK_EQ(p.inject_pool_.in_use(), 0);
}

TEST(hal_completion_checks_original_owner_before_pool_release) {
  GatewayPort p;
  p.submit(1);
  p.inject_slots_[0].index = 1;
  p.done(0, true);
  CHECK(p.inject_pool_.is_used(0));
  CHECK_EQ(p.counters_.double_release_refusals.load(), 1);
}

TEST(hal_completion_refuses_foreign_route_destination) {
  GatewayPort owner, foreign;
  GatewayRoute route;
  route.to_ = &owner;
  auto idx = route.pool_.acquire();
  CHECK(idx != SLOT_NONE);
  auto &slot = route.slots_[idx];
  slot.index = idx;
  slot.route = &route;
  // Completion on a foreign destination must not free the owner's route slot,
  // even when that destination's tracker contains the exact slot pointer.
  CHECK(foreign.outstanding_.push(&slot));
  foreign.submit(1);
  twai_tx_done_event_data_t event{true, &slot.frame};
  foreign.handle_tx_done_isr(&event);
  CHECK(route.pool_.is_used(idx));
  CHECK_EQ(route.pool_.in_use(), 1u);
  CHECK_EQ(foreign.inject_pool_.in_use(), 1u);
  CHECK_EQ(owner.inject_pool_.in_use(), 0u);
  CHECK_EQ(foreign.outstanding_.size(), 1u);
  CHECK_EQ(foreign.counters_.double_release_refusals.load(), 1u);
}
}  // namespace gateway_hal_test

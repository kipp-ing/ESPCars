// Compile the actual component, protocol, lifecycle and serial code against host boundaries.
#include "harness.h"
#include "esphome/core/log.h"
#include <atomic>
#include <chrono>
#include <future>
#include <thread>
#include "esphome/core/automation.h"
#include "esphome/core/component.h"
#include "esphome/core/gpio.h"
#include "esphome/core/wake.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#define private public
#define protected public
#include "linbus.h"
#undef protected
#undef private
#include "lin_serial.h"
#include "../../components/linbus/espcars_task_priorities.h"
// Count C++ heap calls only while a measured production path runs. UART recording
// uses fixed arrays; suppress the host log collector's vector/string allocations.
namespace {
thread_local bool count_allocations = false;
thread_local size_t allocation_count = 0;
}  // namespace
void *operator new(size_t size) {
  if (count_allocations)
    ++allocation_count;
  if (void *ptr = std::malloc(size ? size : 1))
    return ptr;
  throw std::bad_alloc();
}
void *operator new[](size_t size) { return ::operator new(size); }
void operator delete(void *ptr) noexcept { std::free(ptr); }
void operator delete[](void *ptr) noexcept { std::free(ptr); }
// GCC (-fsized-deallocation, the default in C++14 and later) calls the sized
// forms; without them they reach the sanitizer's own delete for memory our
// operator new took from malloc, and ASan aborts with alloc-dealloc-mismatch.
void operator delete(void *ptr, size_t) noexcept { std::free(ptr); }
void operator delete[](void *ptr, size_t) noexcept { std::free(ptr); }

using namespace esphome::linbus;
using TableResult = LINCommunication::TableResult;

namespace {
void reset() {
  linbus_test::installed = linbus_test::fail_write = linbus_test::fail_task = linbus_test::fail_mutex = false;
  linbus_test::param_calls = linbus_test::pin_calls = linbus_test::deletes = 0;
  linbus_test::fail_init_at = 0;
  linbus_test::raw_gpio_writes = 0;
  linbus_test::task_created = {};
  linbus_test::now_us = 1'000'000;
  linbus_test::logs.clear();
  linbus_test::write_count = linbus_test::flush_count = linbus_test::queue_resets = 0;
  linbus_test::task_creations = linbus_test::task_deletions = 0;
  linbus_test::fail_baud = false;
  linbus_test::refused_baud = 0;
  linbus_test::fail_timed_take = false;
  linbus_test::fail_write_at = UINT32_MAX;
  linbus_test::fail_wait = linbus_test::busy_tx = false;
  linbus_test::read = {};
  linbus_test::buffered_data_len = 0;
  linbus_test::flush = {};
  linbus_test::queue_receive = {};
  linbus_test::queue_send = {};
  linbus_test::taking = {};
  linbus_test::mutex_deletions = 0;
  linbus_test::capture_logs = true;
  esphome::wake_requests = 0;
}
unsigned log_count(const char *text) {
  unsigned n = 0;
  for (const auto &line : linbus_test::logs)
    n += line.find(text) != std::string::npos;
  return n;
}
struct Bus : LinBusComponent {
  ~Bus() { delete this->lin_comm_; }
};
class HeldTableLock {
 public:
  explicit HeldTableLock(SemaphoreHandle_t mutex)
      : worker_([this, mutex] {
          xSemaphoreTake(mutex, portMAX_DELAY);
          locked_.set_value();
          release_.get_future().wait();
          xSemaphoreGive(mutex);
        }) {
    locked_.get_future().wait();
  }

  ~HeldTableLock() {
    release_.set_value();
    worker_.join();
  }

 private:
  std::promise<void> locked_;
  std::promise<void> release_;
  std::thread worker_;
};

void header(LinProtocolHandler &h, uint8_t id) {
  h.receive_decode(0, 0);
  h.receive_decode(0x55, 0);
  h.receive_decode(h.calculate_pid_(id), 0);
}
void frame(LinProtocolHandler &h, uint8_t id, std::initializer_list<uint8_t> data) {
  header(h, id);
  for (auto b : data)
    h.receive_decode(b, 0);
  std::vector<uint8_t> payload(data);
  h.receive_decode(h.calculate_checksum(id, payload.data(), payload.size()), 0);
  h.on_inter_byte_timeout();
}
}  // namespace

TEST(linbus_uart_owner_refused_before_reconfiguration) {
  reset();
  linbus_test::installed = true;
  {
    LinSerial serial(UART_NUM_1, 4, 5, 19200);
    CHECK_EQ(serial.init(), ESP_ERR_INVALID_STATE);
    CHECK_EQ(linbus_test::param_calls, 0);
    CHECK_EQ(linbus_test::pin_calls, 0);
  }
  CHECK(linbus_test::installed);
  CHECK_EQ(linbus_test::deletes, 0);
}

TEST(linbus_all_matching_frame_triggers_fire_once_and_coalescing_is_per_id) {
  reset();
  Bus bus;
  LinFrameTrigger a(&bus, 0x12), b(&bus, 0x12);
  unsigned ac = 0, bc = 0;
  a.callback = [&](auto data, auto len) {
    CHECK_EQ(len, 2);
    CHECK_EQ(data[0], 0x12);
    CHECK_EQ(data[1], 0x34);
    ++ac;
  };
  b.callback = [&](auto data, auto len) {
    CHECK_EQ(len, 2);
    CHECK_EQ(data[0], 0x12);
    CHECK_EQ(data[1], 0x34);
    ++bc;
  };
  bus.register_frame_trigger(&a);
  bus.register_frame_trigger(&b);
  bus.setup();
  auto &h = *bus.lin_comm_->lin_protocol_handler_;
  frame(h, 0x13, {0x12, 0x34});
  uint8_t bad[] = {0x12, 0x34, 0};
  h.on_data(h.calculate_pid_(0x12), bad, sizeof(bad));
  CHECK_EQ(esphome::wake_requests.load(), 0);
  unsigned idle_locks = 0;
  linbus_test::taking = [&](TickType_t) { ++idle_locks; };
  bus.loop();
  linbus_test::taking = {};
  CHECK_EQ(idle_locks, 1);
  CHECK_EQ(ac, 0);
  CHECK_EQ(bc, 0);

  std::thread worker([&] {
    for (unsigned i = 0; i < 3; ++i)
      frame(h, 0x12, {0x12, static_cast<uint8_t>(0x32 + i)});
  });
  worker.join();
  CHECK_EQ(esphome::wake_requests.load(), 1);
  CHECK_EQ(ac, 0);
  bus.loop();
  CHECK_EQ(ac, 1);
  CHECK_EQ(bc, 1);
  bus.loop();
  CHECK_EQ(ac, 1);
  CHECK_EQ(bc, 1);
  CHECK_EQ(h.get_statistics().frames_coalesced_total, 2);
  frame(h, 0x12, {0x12, 0x34});
  CHECK_EQ(esphome::wake_requests.load(), 2);
  bus.loop();
  CHECK_EQ(ac, 2);
  CHECK_EQ(bc, 2);
}

TEST(linbus_worker_requests_another_pass_during_dispatch) {
  reset();
  Bus bus;
  LinFrameTrigger trigger(&bus, 0x3F);
  bus.register_frame_trigger(&trigger);
  bus.setup();
  auto &h = *bus.lin_comm_->lin_protocol_handler_;
  std::promise<void> dispatching, published;
  auto dispatch_started = dispatching.get_future();
  auto frame_published = published.get_future();
  unsigned fires = 0;
  uint8_t last_value = 0;
  trigger.callback = [&](auto data, auto) {
    last_value = data[0];
    ++fires;
    if (fires == 1) {
      dispatching.set_value();
      frame_published.wait();
    }
  };

  frame(h, 0x3F, {1});
  CHECK_EQ(esphome::wake_requests.load(), 1);
  std::thread worker([&] {
    if (dispatch_started.wait_for(std::chrono::seconds(2)) == std::future_status::ready)
      frame(h, 0x3F, {2});
    published.set_value();
  });
  bus.loop();
  worker.join();
  CHECK_EQ(fires, 1);
  CHECK_EQ(last_value, 1);
  CHECK_EQ(esphome::wake_requests.load(), 2);
  bus.loop();
  CHECK_EQ(fires, 2);
  CHECK_EQ(last_value, 2);
  bus.loop();
  CHECK_EQ(fires, 2);
}

TEST(linbus_unique_ids_cover_all_bitmap_bits_until_statistics_reset) {
  reset();
  Bus bus;
  bus.set_mode(LIN_MODE_LISTENER);
  bus.setup();
  auto &h = *bus.lin_comm_->lin_protocol_handler_;
  for (uint8_t id = 0; id < 64; ++id) {
    frame(h, id, {0x42});
    CHECK_EQ(h.get_statistics().unique_ids_seen, id + 1u);
    frame(h, id, {0x42});
    CHECK_EQ(h.get_statistics().unique_ids_seen, id + 1u);
  }

  linbus_test::now_us += 10'000'000;
  h.update_statistics();
  for (uint8_t id = 0; id < 64; ++id)
    frame(h, id, {0x42});
  CHECK_EQ(h.get_statistics().unique_ids_seen, 64u);

  h.reset_statistics_();
  CHECK_EQ(h.get_statistics().unique_ids_seen, 0u);
  for (uint8_t id = 0; id < 64; ++id) {
    frame(h, id, {0x42});
    CHECK_EQ(h.get_statistics().unique_ids_seen, id + 1u);
  }
}

TEST(linbus_updated_response_length_decodes_complete_echo) {
  reset();
  Bus bus;
  bus.add_response(0x12, {1, 2}, true);
  bus.setup();
  bus.update_response(0x12, {1, 2, 3, 4});
  auto &h = *bus.lin_comm_->lin_protocol_handler_;
  frame(h, 0x12, {1, 2, 3, 4});
  LinDiscoveredId got{};
  CHECK(bus.lin_comm_->get_response_4id(0x12, &got) == LINCommunication::FrameLookup::FOUND);
  CHECK_EQ(got.data_length, 4);
}

TEST(linbus_explicit_length_refuses_incompatible_response_update) {
  reset();
  Bus bus;
  bus.add_response(0x12, {1, 2}, true);
  bus.add_rx_hint(0x12, 2, -1);
  bus.setup();
  const auto original = bus.lin_comm_->responses_[0];
  bus.update_response(0x12, {1, 2, 3, 4});
  CHECK_BYTES(reinterpret_cast<const uint8_t *>(&bus.lin_comm_->responses_[0]),
              reinterpret_cast<const uint8_t *>(&original), sizeof(original));
  CHECK_EQ(bus.lin_comm_->responses_[0].data_length, 3);
  bus.loop();
  CHECK(bus.warning);
  CHECK_EQ(log_count("conflicts with explicit RX length"), 1);
}

TEST(linbus_hints_present_at_worker_start) {
  reset();
  Bus bus;
  bus.add_rx_hint(0x12, 4, 0);
  linbus_test::task_created = [&](void *arg) {
    auto &h = *static_cast<LINCommunication *>(arg)->lin_protocol_handler_;
    CHECK_EQ(h.expected_frame_bytes_(0x12), 5);
    CHECK_EQ(h.rx_checksum_mode_[0x12], 0);
  };
  bus.setup();
  linbus_test::task_created = {};
}

TEST(linbus_mutex_failure_marks_setup_failed_without_uart) {
  reset();
  linbus_test::fail_mutex = true;
  Bus bus;
  bus.setup();
  CHECK(bus.is_failed());
  CHECK(!bus.failure_reason.empty());
  CHECK(!linbus_test::installed);
  linbus_test::fail_mutex = false;
}

TEST(linbus_failed_response_has_no_answer_or_echo_and_warns_in_loop) {
  reset();
  Bus bus;
  bus.add_response(0x12, {1, 2}, true);
  bus.setup();
  linbus_test::fail_write = true;
  auto &h = *bus.lin_comm_->lin_protocol_handler_;
  h.on_id(0x12);
  CHECK_EQ(h.get_statistics().id_requests_answered_total, 0);
  CHECK_EQ(h.get_statistics().commander_send_failures_total, 1);
  CHECK_EQ(h.echo_count_, 0);
  bus.loop();
  CHECK(!bus.warning);
  CHECK_EQ(log_count("LIN UART transmission failed"), 1u);
  linbus_test::now_us += 10'000'000;
  bus.loop();
  CHECK(bus.warning);
}

TEST(linbus_cs_inversion_survives_setup) {
  reset();
  esphome::InternalGPIOPin cs;
  cs.inverted = true;
  Bus bus;
  bus.set_cs_pin(&cs);
  bus.setup();
  CHECK(!cs.physical);
  // Raw GPIO writes would bypass the GPIOPin inversion even though its cached value looks correct.
  CHECK_EQ(linbus_test::raw_gpio_writes, 0);
}

TEST(linbus_listener_error_rate_uses_observed_frames) {
  reset();
  LINCommunication comm(UART_NUM_1, 4, 5);
  CHECK_EQ(comm.init(LIN_MODE_LISTENER, 19200), ESP_OK);
  auto &h = *comm.lin_protocol_handler_;
  frame(h, 0x12, {1, 2});
  uint8_t bad[] = {1, 2, 0};
  h.on_data(0x12, bad, 3);
  linbus_test::now_us += 10'000'000;
  h.update_statistics();
  CHECK_EQ(h.get_statistics().error_rate_percent, 50.0f);
}

TEST(linbus_bus_load_counts_foreign_header_and_own_echo_once) {
  reset();
  for (auto mode : {LIN_MODE_LISTENER, LIN_MODE_RESPONDER, LIN_MODE_COMMANDER}) {
    LINCommunication comm(UART_NUM_1, 4, 5);
    CHECK_EQ(comm.init(mode, 19200), ESP_OK);
    uint8_t data[] = {1, 2};
    if (mode != LIN_MODE_LISTENER)
      CHECK(comm.set_response_data(0x12, data, 2) == TableResult::OK);
    auto &h = *comm.lin_protocol_handler_;
    if (mode == LIN_MODE_COMMANDER) {
      CHECK(comm.commander_add_id_schedule(0x12, 100) == TableResult::OK);
      h.commander_send();
    }
    frame(h, 0x12, {1, 2});
    CHECK_EQ(h.get_statistics().frames_received_total, 1);
    linbus_test::now_us += 10'000'000;
    h.update_statistics();
    CHECK_EQ(h.get_statistics().total_bus_bytes, 6);
    CHECK_EQ(h.get_statistics().estimated_bus_load_percent, 0.03125f);
    CHECK_EQ(h.get_statistics().error_rate_percent, 0.0f);
    uint8_t bad[] = {1, 2, 0};
    h.on_data(0x12, bad, 3);
    frame(h, 0x12, {1, 2});
    linbus_test::now_us += 10'000'000;
    h.update_statistics();
    CHECK_EQ(h.get_statistics().error_rate_percent, 50.0f);
  }
}

TEST(linbus_contended_worker_faults_are_retained_exactly_once) {
  reset();
  LINCommunication comm(UART_NUM_1, 4, 5);
  CHECK_EQ(comm.init(LIN_MODE_LISTENER, 19200), ESP_OK);
  auto &h = *comm.lin_protocol_handler_;
  std::promise<void> locked, release;
  auto ready = release.get_future();
  std::thread holder([&] {
    xSemaphoreTake(comm.data_mutex_, portMAX_DELAY);
    locked.set_value();
    ready.wait();
    xSemaphoreGive(comm.data_mutex_);
  });
  locked.get_future().wait();
  h.echo_count_collision_();
  h.on_frame_error();
  h.on_uart_break();
  h.note_coalesced(7);
  h.receive_decode(0x55, 0);
  h.receive_decode(0x12, 0);  // bad PID parity
  release.set_value();
  holder.join();
  const auto stats = h.get_statistics();
  CHECK_EQ(stats.collisions_total, 1);
  CHECK_EQ(stats.frame_errors_total, 1);
  CHECK_EQ(stats.uart_breaks_total, 1);
  CHECK_EQ(stats.pid_errors_total, 1);
  CHECK_EQ(stats.frames_coalesced_total, 7);
  CHECK_EQ(h.get_statistics().pid_errors_total, 1);
  const auto again = h.get_statistics();
  CHECK_EQ(again.collisions_total, 1);
  CHECK_EQ(again.frame_errors_total, 1);
  CHECK_EQ(again.uart_breaks_total, 1);
  CHECK_EQ(again.frames_coalesced_total, 7);
}

TEST(linbus_task_failure_unwinds_resources_and_retains_reason) {
  reset();
  linbus_test::fail_task = true;
  Bus bus;
  bus.setup();
  CHECK(bus.is_failed());
  CHECK(!bus.failure_reason.empty());
  CHECK(!linbus_test::installed);
  CHECK_EQ(linbus_test::deletes, 1);
  CHECK_EQ(linbus_test::mutex_deletions, 1);
  CHECK(bus.lin_comm_ == nullptr);
}

TEST(linbus_response_update_and_header_snapshot_share_tx_lock) {
  reset();
  Bus bus;
  bus.add_response(0x12, {1, 2}, true);
  bus.setup();
  auto &h = *bus.lin_comm_->lin_protocol_handler_;
  std::promise<void> reached_lock, allow_lock;
  auto allowed = allow_lock.get_future();
  const auto main_thread = std::this_thread::get_id();
  linbus_test::before_take = [&] {
    if (std::this_thread::get_id() != main_thread) {
      reached_lock.set_value();
      allowed.wait();
    }
  };
  std::thread worker([&] { header(h, 0x12); });
  reached_lock.get_future().wait();
  bus.update_response(0x12, {1, 2, 3, 4});
  allow_lock.set_value();
  worker.join();
  linbus_test::before_take = {};
  // The response actually sent was the new four-byte one, so its checksum
  // must be the fifth DATA byte, irrespective of when the header arrived.
  CHECK_EQ(h.current_frame_bytes_, 5);
  CHECK_EQ(linbus_test::write_count, 1);
  const uint8_t expected[] = {1, 2, 3, 4, 0x63};
  CHECK_EQ(linbus_test::writes[0].len, 5);
  CHECK_BYTES(linbus_test::writes[0].bytes.data(), expected, 5);
}

TEST(linbus_response_length_change_keeps_inflight_frame_boundary) {
  reset();
  Bus bus;
  bus.add_response(0x12, {1, 2}, true);
  bus.setup();
  auto &h = *bus.lin_comm_->lin_protocol_handler_;
  header(h, 0x12);
  // The two-byte response has been sent. Updating the next response cannot
  // change how the queued echo of this one is finalized.
  bus.update_response(0x12, {1, 2, 3, 4});
  uint8_t old[] = {1, 2};
  h.receive_decode(1, 0);
  h.receive_decode(2, 0);
  h.receive_decode(h.calculate_checksum(0x12, old, 2), 0);
  CHECK_EQ(h.state_, LIN_DECODE_AWAIT_BREAK);
  CHECK_EQ(h.get_statistics().frames_received_total, 1);
  frame(h, 0x12, {1, 2, 3, 4});
  CHECK_EQ(h.get_statistics().frames_received_total, 2);
}

TEST(linbus_response_clear_removes_derived_length_but_keeps_explicit_hint) {
  reset();
  Bus bus;
  bus.add_response(0x12, {1, 2}, false);
  bus.add_response(0x13, {1, 2}, true);
  bus.add_rx_hint(0x13, 2, -1);
  bus.setup();
  auto &h = *bus.lin_comm_->lin_protocol_handler_;
  bus.update_response(0x12, {3, 4});
  CHECK(!bus.lin_comm_->responses_[0].enhanced_checksum);
  bus.update_response(0x12, {});
  bus.update_response(0x13, {});
  CHECK_EQ(h.expected_frame_bytes_(0x12), -1);
  CHECK_EQ(h.expected_frame_bytes_(0x13), 3);
  CHECK(!bus.warning);
}

TEST(linbus_declared_checksum_survives_clear_and_empty_declaration) {
  for (bool enhanced : {false, true}) {
    for (bool declared_empty : {false, true}) {
      reset();
      Bus bus;
      bus.set_mode(LIN_MODE_RESPONDER);
      bus.add_response(0x12, declared_empty ? std::vector<uint8_t>{} : std::vector<uint8_t>{1, 2}, enhanced);
      bus.setup();
      auto &h = *bus.lin_comm_->lin_protocol_handler_;
      bus.update_response(0x12, {});
      bus.update_response(0x12, {3, 4});
      header(h, 0x12);
      const auto &wire = linbus_test::writes[linbus_test::write_count - 1].bytes;
      const uint8_t data[] = {3, 4};
      CHECK_EQ(wire[0], 3);
      CHECK_EQ(wire[2], h.calculate_checksum(0x12, data, 2, enhanced));
      CHECK(h.calculate_checksum(0x12, data, 2, true) != h.calculate_checksum(0x12, data, 2, false));
    }
  }
}

TEST(linbus_late_hint_is_refused_and_initial_tables_precede_worker) {
  reset();
  Bus bus;
  bus.add_response(0x12, {1, 2}, true);
  bus.add_schedule_item(0x12, 777);
  linbus_test::task_created = [&](void *arg) {
    const auto &comm = *static_cast<LINCommunication *>(arg);
    CHECK_EQ(comm.responses_[0].data_length, 3);
    CHECK_EQ(comm.schedule_[0].update_interval, 777);
  };
  bus.setup();
  linbus_test::task_created = {};
  bus.lin_comm_->configure_rx_hint(0x12, 4, 0);
  auto &h = *bus.lin_comm_->lin_protocol_handler_;
  CHECK_EQ(h.expected_frame_bytes_(0x12), 3);
  CHECK_EQ(h.rx_checksum_mode_[0x12], 1);
  CHECK_EQ(log_count("RX hints must be configured before starting the UART task"), 1);
}

TEST(linbus_fault_event_rate_includes_all_wire_faults_but_not_fallback_or_coalescing) {
  reset();
  LINCommunication comm(UART_NUM_1, 4, 5);
  CHECK_EQ(comm.init(LIN_MODE_LISTENER, 19200), ESP_OK);
  auto &h = *comm.lin_protocol_handler_;
  frame(h, 0x12, {1, 2});
  h.echo_count_collision_();
  h.on_frame_error();
  header(h, 0x12);
  h.on_frame_error();  // discard partial frame
  uint8_t bad[] = {1, 2, 0};
  h.on_data(0x12, bad, 3);
  h.note_coalesced(100);
  linbus_test::now_us += 10'000'000;
  h.update_statistics();
  CHECK_EQ(h.get_statistics().error_rate_percent, 80.0f);
}

TEST(linbus_contended_fault_deltas_survive_repeated_statistics_windows) {
  reset();
  LINCommunication comm(UART_NUM_1, 4, 5);
  CHECK_EQ(comm.init(LIN_MODE_LISTENER, 19200), ESP_OK);
  auto &h = *comm.lin_protocol_handler_;
  std::atomic<bool> finished{false};
  std::thread worker([&] {
    for (unsigned i = 0; i < 10000; ++i) {
      h.on_frame_error();
      h.echo_count_collision_();
    }
    finished.store(true);
  });
  while (!finished.load()) {
    const auto snapshot = h.get_statistics();
    CHECK(snapshot.frame_errors_total <= 10000);
    CHECK(snapshot.collisions_total <= 10000);
    linbus_test::now_us += 10'000'000;
    h.update_statistics();
  }
  worker.join();
  linbus_test::now_us += 10'000'000;
  h.update_statistics();
  CHECK_EQ(h.get_statistics().frame_errors_total, 10000);
  CHECK_EQ(h.get_statistics().collisions_total, 10000);
  CHECK_EQ(h.statistics_.frame_errors, 0);
}

TEST(linbus_self_test_restores_derived_lengths_after_temporary_action) {
  reset();
  Bus bus;
  bus.add_response(0x12, {1, 2}, false);
  bus.setup();
  bus.run_self_test(true);
  bus.loop();
  bus.update_response(0x12, {1, 2, 3, 4});
  bus.run_self_test(false);
  auto &h = *bus.lin_comm_->lin_protocol_handler_;
  CHECK_EQ(h.expected_frame_bytes_(0x12), 3);
  CHECK_EQ(bus.lin_comm_->responses_[0].data_length, 3);
  CHECK(!bus.lin_comm_->responses_[0].enhanced_checksum);
  // Self-test-only IDs retain their original unknown-length timeout behavior.
  CHECK_EQ(h.expected_frame_bytes_(0x01), -1);
}

TEST(linbus_self_test_preserves_initial_classic_rx_preference) {
  reset();
  Bus bus;
  bus.add_response(0x00, {1, 2}, false);
  bus.setup();
  bus.run_self_test(true);
  bus.loop();
  auto &h = *bus.lin_comm_->lin_protocol_handler_;
  CHECK_EQ(h.rx_checksum_mode_[0], 0);
  const auto &response = bus.lin_comm_->responses_[0];
  h.on_data(response.id, response.response_data, response.data_length);
  CHECK_EQ(h.get_statistics().checksum_fallback_total, 1);
}

// A commander's header that closes with nothing decodable behind it (0 or 1 byte) is a
// missed response. Until 2026-12-06 it vanished: requests != frames + faults, on_error stayed
// silent and the error rate read 0.51 % on a bench whose scope showed ~3 % silent slaves.
TEST(linbus_commander_counts_every_unanswered_header_once) {
  reset();
  LINCommunication comm(UART_NUM_1, 4, 5);
  CHECK_EQ(comm.init(LIN_MODE_COMMANDER, 19200), ESP_OK);
  auto &h = *comm.lin_protocol_handler_;
  header(h, 0x12);
  h.on_inter_byte_timeout();  // silent slave
  header(h, 0x12);
  h.receive_decode(0x07, 0);
  h.on_inter_byte_timeout();  // a lone byte is not a response either
  header(h, 0x12);
  h.on_uart_break();          // the next break closes an empty slot too
  h.on_inter_byte_timeout();  // ...and the idle gap after it must not count it again
  frame(h, 0x12, {1, 2});     // answered
  h.on_inter_byte_timeout();  // idle bus, no header in flight
  const auto &s = h.get_statistics();
  CHECK_EQ(s.no_responses_total, 3);
  CHECK_EQ(s.frames_received_total, 1);
  linbus_test::now_us += 10'000'000;
  h.update_statistics();
  CHECK_EQ(h.get_statistics().error_rate_percent, 75.0f);
  CHECK_EQ(h.get_statistics().no_responses, 3);
  CHECK_EQ(h.statistics_.no_responses, 0);
  CHECK_EQ(h.get_statistics().no_responses_total, 3);
}

// Only the commander knows a response was owed. A listener or responder sees headers for
// IDs another node may legitimately leave unanswered (sporadic / event-triggered frames).
TEST(linbus_listener_and_responder_never_count_no_response) {
  reset();
  for (auto mode : {LIN_MODE_LISTENER, LIN_MODE_RESPONDER}) {
    LINCommunication comm(UART_NUM_1, 4, 5);
    CHECK_EQ(comm.init(mode, 19200), ESP_OK);
    auto &h = *comm.lin_protocol_handler_;
    header(h, 0x12);
    h.on_inter_byte_timeout();
    header(h, 0x12);
    h.receive_decode(0x42, 0);
    h.on_uart_break();
    h.on_inter_byte_timeout();
    CHECK_EQ(h.get_statistics().truncated_slots, 0u);
    CHECK_EQ(h.get_statistics().truncated_slots_total, 2u);
    CHECK_EQ(h.get_statistics().no_responses_total, 0);
    linbus_test::now_us += 10'000'000;
    h.update_statistics();
    CHECK_EQ(h.get_statistics().truncated_slots, 2u);
    CHECK_EQ(h.get_statistics().truncated_slots_total, 2u);
    CHECK_EQ(h.get_statistics().error_rate_percent, 0.0f);
  }
}

TEST(linbus_no_response_fires_on_error_once_per_new_count) {
  reset();
  Bus bus;
  bus.setup();
  LinErrorTrigger trigger;
  std::vector<std::string> kinds;
  trigger.callback = [&](std::string kind) { kinds.push_back(kind); };
  bus.register_error_trigger(&trigger);
  auto &h = *bus.lin_comm_->lin_protocol_handler_;
  bus.loop();
  CHECK_EQ(kinds.size(), 0u);
  header(h, 0x12);
  h.on_inter_byte_timeout();
  bus.loop();
  CHECK_EQ(kinds.size(), 1u);
  CHECK(kinds[0] == "no_response");
  bus.loop();
  CHECK_EQ(kinds.size(), 1u);
}

// N6: a response this commander failed to write is one send failure, not also a no-response.
TEST(linbus_own_failed_response_is_not_also_a_no_response) {
  reset();
  Bus bus;
  bus.add_response(0x12, {1, 2}, true);
  bus.setup();
  auto &h = *bus.lin_comm_->lin_protocol_handler_;
  linbus_test::fail_write = true;
  header(h, 0x12);
  h.on_inter_byte_timeout();
  linbus_test::fail_write = false;
  CHECK_EQ(h.get_statistics().commander_send_failures_total, 1);
  CHECK_EQ(h.get_statistics().no_responses_total, 0);
  header(h, 0x34);  // the next empty slot counts again: the flag is per header
  h.on_inter_byte_timeout();
  CHECK_EQ(h.get_statistics().no_responses_total, 1);
}

namespace {
void raw_frame(LinProtocolHandler &h, uint8_t id, std::initializer_list<uint8_t> bytes) {
  header(h, id);
  for (auto byte : bytes)
    h.receive_decode(byte, 0);
  h.on_inter_byte_timeout();
}
}  // namespace

TEST(linbus_listener_with_action_entries_never_transmits) {
  reset();
  Bus bus;
  bus.set_mode(LIN_MODE_LISTENER);
  // Deliberately seed a response despite listener YAML rejecting responses.
  // The listener's TX gate must also protect a stored entry reached through C++.
  bus.add_response(0x12, {9, 8}, true);
  // Configure a schedule too: commander_send's refusal must not be vacuous.
  bus.add_schedule_item(0x12, 1);
  bus.setup();
  UpdateResponseAction<> update(&bus);
  update.lin_id_.stored = 0x12;
  update.set_data_static({1, 2});
  update.play();
  CHECK_EQ(bus.lin_comm_->responses_[0].data_length, 3);
  RunSelfTestAction<> selftest(&bus);
  selftest.enable_.stored = true;
  selftest.play();
  bus.loop();
  auto &h = *bus.lin_comm_->lin_protocol_handler_;
  frame(h, 0x12, {1, 2});
  linbus_test::now_us += 1000;  // Make the scheduled header eligible on an idle bus.
  CHECK_EQ(h.commander_send(), 0);
  CHECK_EQ(linbus_test::write_count, 0);  // Includes the break write at half baud.
  h.on_uart_break();
  h.on_frame_error();
  h.on_inter_byte_timeout();
  bus.loop();
  CHECK_EQ(linbus_test::write_count, 0);
}

TEST(linbus_scheduler_preserves_due_slots_on_busy_and_locked_wakes) {
  reset();
  Bus bus;
  bus.add_schedule_item(0x12, 1);
  bus.add_schedule_item(0x13, 100);
  bus.setup();
  auto &comm = *bus.lin_comm_;
  auto &h = *comm.lin_protocol_handler_;
  // A free slot with ID 0x14 must never be attempted.
  comm.schedule_[2].id = 0x14;
  for (unsigned reason = 0; reason < 4; ++reason) {
    std::promise<void> locked, release;
    auto ready = release.get_future();
    std::thread holder;
    if (reason == 0)
      header(h, 0x30);  // in a slot
    if (reason == 1)
      h.receive_decode(0x77, 0);  // less than 3 bit times of silence
    if (reason == 2)
      linbus_test::busy_tx = true;
    if (reason == 3) {
      holder = std::thread([&] {
        xSemaphoreTake(comm.data_mutex_, portMAX_DELAY);
        locked.set_value();
        ready.wait();
        xSemaphoreGive(comm.data_mutex_);
      });
      locked.get_future().wait();
    }
    h.commander_send();
    CHECK_EQ(linbus_test::write_count, 0);
    CHECK(!comm.schedule_[0].sent_once);
    CHECK_EQ(h.schedule_scan_next_, 0);
    if (reason == 3) {
      release.set_value();
      holder.join();
      CHECK_EQ(h.event_wait_ticks(2), 1u);
    }
    linbus_test::busy_tx = false;
    h.on_inter_byte_timeout();
    linbus_test::now_us += 1000;
  }
  CHECK_EQ(h.commander_send(), 0x12);
  CHECK_EQ(linbus_test::write_count, 3);
  linbus_test::now_us += 1000;  // slot 0 is due again, but its echo is still pending
  CHECK_EQ(h.commander_send(), 0);
  h.on_inter_byte_timeout();
  CHECK_EQ(h.commander_send(), 0x13);  // the other due slot wins after echo recovery
  CHECK_EQ(linbus_test::write_count, 6);
  h.on_inter_byte_timeout();
  CHECK_EQ(h.commander_send(), 0x12);
  CHECK_EQ(linbus_test::write_count, 9);
  h.on_inter_byte_timeout();
  h.commander_send();
  CHECK_EQ(linbus_test::write_count, 9);
  linbus_test::now_us += 100'000;
  CHECK_EQ(h.commander_send(), 0x13);
  CHECK_EQ(linbus_test::write_count, 12);
}

TEST(linbus_header_vectors_and_failed_attempts_consume_due_without_echo) {
  reset();
  Bus bus;
  // ID 0 sits in slot 1, so the first failed pass (slot 0, ID 0x3C) tells a failure's 0 from an ID.
  bus.add_schedule_item(0x3C, 100);
  bus.add_schedule_item(0x00, 100);
  bus.add_schedule_item(0x3D, 100);
  bus.setup();
  auto &h = *bus.lin_comm_->lin_protocol_handler_;
  for (auto pid : {0x3C, 0x80, 0x7D}) {
    unsigned n = linbus_test::write_count;
    h.commander_send();
    CHECK_EQ(linbus_test::write_count, n + 3);
    CHECK_EQ(linbus_test::writes[n].bytes[0], 0);
    CHECK_EQ(linbus_test::writes[n].baud, 9600);
    CHECK_EQ(linbus_test::writes[n + 1].bytes[0], 0x55);
    CHECK_EQ(linbus_test::writes[n + 2].bytes[0], pid);
    CHECK_EQ(linbus_test::writes[n + 2].baud, 19200);
    CHECK_EQ(h.echo_count_, 3);
    h.on_inter_byte_timeout();
  }
  for (bool break_failure : {true, false}) {
    linbus_test::now_us += 100'000;
    linbus_test::fail_wait = break_failure;
    linbus_test::fail_write_at = break_failure ? UINT32_MAX : linbus_test::write_count + 1;
    const auto failures = h.get_statistics().commander_send_failures_total;
    const auto n = linbus_test::write_count;
    CHECK_EQ(h.commander_send(), 0);
    if (!break_failure) {
      // A failed sync write aborts the header: break and sync were attempted, no PID byte follows.
      CHECK_EQ(linbus_test::write_count, n + 2);
      CHECK_EQ(linbus_test::writes[n].bytes[0], 0);
      CHECK_EQ(linbus_test::writes[n + 1].bytes[0], 0x55);
    }
    CHECK_EQ(linbus_test::baud, 19200);
    CHECK_EQ(linbus_test::last_tx_wait, 20);
    CHECK_EQ(h.echo_count_, 0);
    CHECK_EQ(h.get_statistics().commander_send_failures_total, failures + 1);
    // The failed slot is not immediately retried, and the next due slot wins.
    unsigned slot = break_failure ? 0 : 1;
    CHECK_EQ(bus.lin_comm_->schedule_[slot].last_send_time_ms, linbus_test::now_us / 1000);
    CHECK(bus.lin_comm_->schedule_[slot].sent_once);
    CHECK_EQ(h.schedule_scan_next_, slot + 1);
  }
  // After the aborted header the next due slot sends a whole header, counted once as a request.
  linbus_test::fail_write_at = UINT32_MAX;
  const auto stats = h.get_statistics();
  const auto n = linbus_test::write_count;
  CHECK_EQ(h.commander_send(), 0x3D);
  CHECK_EQ(linbus_test::write_count, n + 3);
  CHECK_EQ(linbus_test::writes[n + 1].bytes[0], 0x55);
  CHECK_EQ(linbus_test::writes[n + 2].bytes[0], 0x7D);
  CHECK_EQ(h.echo_count_, 3);
  CHECK_EQ(h.get_statistics().commander_requests_total, stats.commander_requests_total + 1);
  CHECK_EQ(h.get_statistics().commander_send_failures_total, stats.commander_send_failures_total);
  CHECK_EQ(h.schedule_scan_next_, 3u);
}

TEST(linbus_responder_refuses_unconfigured_action_id_and_ignores_absent_id) {
  reset();
  Bus bus;
  bus.set_mode(LIN_MODE_RESPONDER);
  bus.setup();
  LinRespondData before[LIN_MAX_RESPONSES];
  memcpy(before, bus.lin_comm_->responses_, sizeof(before));
  bus.update_response(0x12, {1, 2});
  auto &h = *bus.lin_comm_->lin_protocol_handler_;
  header(h, 0x12);
  h.on_inter_byte_timeout();
  header(h, 0x13);
  CHECK_EQ(linbus_test::write_count, 0);
  CHECK_EQ(h.echo_count_, 0);
  CHECK_EQ(h.get_statistics().id_requests_answered_total, 0);
  bus.loop();
  CHECK(bus.warning);
  CHECK_EQ(log_count("not configured under responses"), 1);
  CHECK_BYTES(reinterpret_cast<const uint8_t *>(before), reinterpret_cast<const uint8_t *>(bus.lin_comm_->responses_),
              sizeof(before));
}

TEST(linbus_refused_out_of_range_and_unconfigured_ids_preserve_publications) {
  reset();
  Bus bus;
  bus.set_mode(LIN_MODE_RESPONDER);
  for (uint8_t id = 0; id < 16; ++id)
    bus.add_response(id, {id, 0x22}, true);
  bus.setup();
  LinRespondData before[LIN_MAX_RESPONSES];
  memcpy(before, bus.lin_comm_->responses_, sizeof(before));
  for (uint8_t id : {0x40, 0x20}) {
    bus.warning = false;
    bus.update_response(id, {7, 8});
    bus.loop();
    CHECK(bus.warning);
    char reason[80];
    snprintf(reason, sizeof(reason), "Cannot update response for ID 0x%02X: not configured under responses", id);
    CHECK_EQ(log_count(reason), 1);
    CHECK_BYTES(reinterpret_cast<const uint8_t *>(before), reinterpret_cast<const uint8_t *>(bus.lin_comm_->responses_),
                sizeof(before));
    header(*bus.lin_comm_->lin_protocol_handler_, 0);
    CHECK_EQ(linbus_test::writes[linbus_test::write_count - 1].bytes[1], 0x22);
    bus.lin_comm_->lin_protocol_handler_->on_inter_byte_timeout();
  }
}

TEST(linbus_oversized_update_logs_and_sets_component_warning) {
  reset();
  Bus bus;
  bus.set_mode(LIN_MODE_RESPONDER);
  bus.add_response(0x12, {1, 2}, true);
  bus.setup();
  const auto before = bus.lin_comm_->responses_[0];
  bus.warning = false;
  bus.update_response(0x12, std::vector<uint8_t>(9, 7));
  CHECK_EQ(log_count("data too long (9 bytes, max 8)"), 1);
  bus.loop();
  CHECK(bus.warning);
  CHECK_BYTES(reinterpret_cast<const uint8_t *>(&bus.lin_comm_->responses_[0]),
              reinterpret_cast<const uint8_t *>(&before), sizeof(before));
  auto &h = *bus.lin_comm_->lin_protocol_handler_;
  header(h, 0x12);
  CHECK_EQ(linbus_test::write_count, 1);
  CHECK_EQ(linbus_test::writes[0].len, 3);
  const uint8_t expected[] = {1, 2, 0x6A};
  CHECK_BYTES(linbus_test::writes[0].bytes.data(), expected, 3);
}

TEST(linbus_incomplete_self_test_warns_in_component_loop) {
  for (unsigned failure = 0; failure < 3; ++failure) {
    reset();
    Bus bus;
    for (uint8_t id = 2; id < 18; ++id) {
      if (failure == 0)
        bus.add_schedule_item(id, 888);
      else if (failure == 1)
        bus.add_response(id, {0x42}, true);
    }
    if (failure == 2)
      bus.add_response(0x12, {0x42}, true);
    bus.setup();
    auto &comm = *bus.lin_comm_;
    LinScheduleItem schedule[LIN_MAX_ID_RQ_COUNT];
    LinRespondData responses[LIN_MAX_RESPONSES];
    memcpy(schedule, comm.schedule_, sizeof(schedule));
    memcpy(responses, comm.responses_, sizeof(responses));
    bus.run_self_test(true);
    CHECK(!bus.warning);
    const auto mutex = comm.data_mutex_;
    if (failure == 2)
      comm.data_mutex_ = nullptr;  // Exercise the specified no-table-lock installation refusal.
    bus.loop();
    if (failure == 2) {
      CHECK(!comm.self_test_incomplete());
      bus.loop();
      CHECK(!comm.self_test_incomplete());
      bus.loop();
    }
    comm.data_mutex_ = mutex;
    CHECK(comm.self_test_incomplete());
    CHECK(!comm.self_test_passed());
    CHECK(bus.warning);
    CHECK_EQ(log_count(failure == 2 ? "INCOMPLETE: no TX table lock; test traffic refused"
                                    : "INCOMPLETE: tables full at ID 0x00; test traffic refused"),
             1);
    CHECK_BYTES(reinterpret_cast<const uint8_t *>(comm.schedule_), reinterpret_cast<const uint8_t *>(schedule),
                sizeof(schedule));
    CHECK_BYTES(reinterpret_cast<const uint8_t *>(comm.responses_), reinterpret_cast<const uint8_t *>(responses),
                sizeof(responses));
    // The failed install must not leave a diagnostic response available to send.
    comm.lin_protocol_handler_->on_id(0x3C);
    CHECK_EQ(linbus_test::write_count, 0);
    bus.loop();
    CHECK(bus.warning);
  }
}

TEST(linbus_self_test_overrides_stale_lengths_and_restores_on_stop) {
  // No-hint control, then shorter derived and explicit payload lengths for ID 0.
  for (unsigned hint = 0; hint < 5; ++hint) {
    reset();
    Bus bus;
    const uint8_t length = hint <= 2 ? hint : hint - 2;
    if (hint == 1 || hint == 2)
      bus.add_response(0, std::vector<uint8_t>(length, 0x42), true);
    if (hint == 3 || hint == 4)
      bus.add_rx_hint(0, length, -1);
    bus.setup();
    bus.run_self_test(true);
    bus.loop();
    auto &comm = *bus.lin_comm_;
    auto &h = *comm.lin_protocol_handler_;
    CHECK(!comm.self_test_incomplete());
    CHECK_EQ(comm.self_test_count_, 9);
    for (unsigned lap = 0; lap < 2; ++lap) {
      linbus_test::now_us += 3'000'000;
      for (const auto &response : comm.responses_) {
        if (response.data_length == 0)
          continue;
        header(h, response.id);
        for (unsigned i = 0; i < response.data_length; ++i)
          h.receive_decode(response.response_data[i], 0);
        h.on_inter_byte_timeout();
      }
      bus.loop();
    }
    LinDiscoveredId got{};
    CHECK(comm.get_response_4id(0, &got) == LINCommunication::FrameLookup::FOUND);
    CHECK_EQ(h.get_statistics().checksum_errors_total, 0);
    CHECK_EQ(h.get_statistics().frames_received_total, 18);
    CHECK_EQ(comm.self_test_stats_[0].seen_updates, 2);
    CHECK_EQ(h.expected_frame_bytes_(0), 4);
    CHECK(comm.self_test_passed());
    bus.run_self_test(false);
    CHECK(!comm.self_test_passed());
    CHECK_EQ(h.expected_frame_bytes_(0), hint == 0 ? -1 : length + 1);
    CHECK_EQ(h.get_response_length(0), hint == 1 || hint == 2 ? length : 0);
    CHECK_EQ(h.rx_expected_len_[0], hint == 3 || hint == 4 ? length : 0);
    // Restored boundaries must actually decode the user's short frames again.
    if (hint != 0) {
      header(h, 0);
      uint8_t data[] = {0x42, 0x42};
      for (uint8_t i = 0; i < length; ++i)
        h.receive_decode(data[i], 0);
      h.receive_decode(h.calculate_checksum(0, data, length), 0);
      CHECK_EQ(h.state_, LIN_DECODE_AWAIT_BREAK);
      CHECK_EQ(h.get_statistics().frames_received_total, 19);
    }
  }
}

TEST(linbus_noncommander_self_test_installs_nothing) {
  for (auto mode : {LIN_MODE_LISTENER, LIN_MODE_RESPONDER}) {
    reset();
    Bus bus;
    bus.set_mode(mode);
    bus.add_response(0x12, {1}, false);
    bus.setup();
    auto &comm = *bus.lin_comm_;
    LinRespondData before[LIN_MAX_RESPONSES];
    memcpy(before, comm.responses_, sizeof(before));
    bus.run_self_test(true);
    bus.loop();
    CHECK(!bus.warning);  // Config rejects the action here (#175); the runtime gate stays a quiet no-op.
    CHECK(!comm.self_test_initialized_);
    CHECK(!comm.self_test_passed());
    CHECK_EQ(comm.self_test_count_, 0);
    CHECK_BYTES(reinterpret_cast<const uint8_t *>(before), reinterpret_cast<const uint8_t *>(comm.responses_),
                sizeof(before));
    for (const auto &slot : comm.schedule_)
      CHECK_EQ(slot.update_interval, 0);
    comm.lin_protocol_handler_->on_id(0x3C);
    CHECK_EQ(linbus_test::write_count, 0);
  }
}

TEST(linbus_cs_is_unchanged_across_loops_and_actions) {
  reset();
  esphome::InternalGPIOPin cs;
  cs.inverted = true;
  Bus bus;
  bus.set_cs_pin(&cs);
  bus.add_schedule_item(0x12, 100);
  bus.add_response(0x12, {1, 2}, true);
  bus.setup();
  CHECK_EQ(linbus_test::write_count, 0);
  // Setup writes disabled (before and after pin setup), then enabled; nothing after setup touches CS.
  const unsigned setup_writes = cs.writes;
  CHECK_EQ(setup_writes, 3);
  bus.update_response(0x12, {3, 4});
  bus.run_self_test(true);
  for (unsigned i = 0; i < 10; ++i)
    bus.loop();
  bus.run_self_test(false);
  CHECK_EQ(cs.writes, setup_writes);
  CHECK(!cs.physical);
  CHECK_EQ(linbus_test::write_count, 0);
}

TEST(linbus_sync_noise_and_invalid_pid_cannot_answer) {
  reset();
  Bus bus;
  bus.set_mode(LIN_MODE_RESPONDER);
  bus.add_response(0x12, {1}, true);
  bus.setup();
  auto &h = *bus.lin_comm_->lin_protocol_handler_;
  for (uint8_t b : {0, 0, 0x55, 0x92})
    h.receive_decode(b, 0);
  CHECK_EQ(h.state_, LIN_DECODE_RESPONSE);
  CHECK_EQ(linbus_test::write_count, 1);
  linbus_test::now_us += 2'000;
  h.on_inter_byte_timeout();
  for (uint8_t b : {0, 0x99, 0x55, 0x92})
    h.receive_decode(b, 0);
  CHECK_EQ(h.state_, LIN_DECODE_AWAIT_BREAK);
  CHECK_EQ(linbus_test::write_count, 1);
  for (uint8_t b : {0, 0x55, 0x12})
    h.receive_decode(b, 0);
  CHECK_EQ(h.state_, LIN_DECODE_AWAIT_BREAK);
  CHECK_EQ(h.get_statistics().pid_errors_total, 1);
  CHECK_EQ(h.statistics_.total_bus_bytes, 6);
  CHECK_EQ(linbus_test::write_count, 1);
}

TEST(linbus_unknown_length_overflow_drops_tenth_and_idle_splits_slot) {
  reset();
  Bus bus;
  bus.set_mode(LIN_MODE_LISTENER);
  bus.setup();
  auto &h = *bus.lin_comm_->lin_protocol_handler_;
  header(h, 0x12);
  // 8 payload bytes + enhanced checksum (0x92 + 36 = 0xB6).
  for (uint8_t b : {1, 2, 3, 4, 5, 6, 7, 8, 0x49})
    h.receive_decode(b, 0);
  CHECK_EQ(h.get_statistics().frames_received_total, 0);
  h.receive_decode(0x55, 0);
  LinDiscoveredId got{};
  CHECK(bus.lin_comm_->get_response_4id(0x12, &got) == LINCommunication::FrameLookup::FOUND);
  CHECK_EQ(got.data_length, 8);
  CHECK_EQ(got.data[7], 8);
  CHECK_EQ(h.state_, LIN_DECODE_AWAIT_BREAK);
  // linbus-spec §5 counter table, data_bytes_received: the checksum byte counts too
  CHECK_EQ(h.get_statistics().data_bytes_received_total, 9);
  header(h, 0x13);
  h.receive_decode(1, 0);
  h.receive_decode(2, 0);
  h.on_inter_byte_timeout();
  h.receive_decode(3, 0);
  h.receive_decode(0x20, 0);
  CHECK_EQ(h.get_statistics().checksum_errors_total, 1);
  CHECK(bus.lin_comm_->get_response_4id(0x13, &got) != LINCommunication::FrameLookup::FOUND);
  CHECK_EQ(h.get_statistics().frames_received_total, 1);
}

TEST(linbus_framing_error_keeps_sync_but_drops_partial_and_echo) {
  reset();
  Bus bus;
  bus.add_response(0x12, {1, 2}, true);
  bus.setup();
  auto &h = *bus.lin_comm_->lin_protocol_handler_;
  h.on_uart_break();
  h.on_frame_error();
  h.receive_decode(0x55, 0);
  h.receive_decode(0x92, 0);
  CHECK_EQ(h.state_, LIN_DECODE_RESPONSE);
  CHECK_EQ(linbus_test::write_count, 1);
  h.receive_decode(1, 0);
  CHECK(h.echo_count_ > 0);
  h.on_frame_error();
  h.on_inter_byte_timeout();
  const auto stats = h.get_statistics();
  CHECK_EQ(stats.frame_errors_total, 2);
  CHECK_EQ(stats.collisions_total, 0);
  CHECK_EQ(stats.checksum_errors_total, 0);
  CHECK_EQ(stats.frames_received_total, 0);
  CHECK_EQ(h.echo_count_, 0);
  CHECK_EQ(h.state_, LIN_DECODE_AWAIT_BREAK);
}

TEST(linbus_checksum_vectors_fallback_and_rejected_frame_storage) {
  reset();
  Bus bus;
  bus.set_mode(LIN_MODE_LISTENER);
  bus.add_response(0x12, {0xFF, 2}, false);
  bus.add_rx_hint(0x12, 0, 0);
  bus.add_rx_hint(0x12, 0, 1);  // runtime: later hint wins; config rejects two different hints (#175)
  bus.setup();
  auto &h = *bus.lin_comm_->lin_protocol_handler_;
  uint8_t data[] = {0xFF, 0x02};  // forces end-around carry
  CHECK_EQ(h.calculate_checksum(0x12, data, 2, false), 0xFD);
  CHECK_EQ(h.calculate_checksum(0x12, data, 2, true), 0x6B);
  for (uint8_t id : {0x3C, 0x3D}) {
    CHECK_EQ(h.calculate_checksum(id, data, 2, false), 0xFD);
    CHECK_EQ(h.calculate_checksum(id, data, 2, true), 0xFD);
    raw_frame(h, id, {0xFF, 2, 0xFD});
  }
  raw_frame(h, 0x12, {0xFF, 2, 0xFD});
  CHECK_EQ(h.get_statistics().checksum_fallback_total, 1);
  raw_frame(h, 0x12, {0xFF, 2, 0x6B});
  CHECK_EQ(h.get_statistics().checksum_fallback_total, 1);
  raw_frame(h, 0x13, {0xFF, 2, 0x00});
  CHECK_EQ(h.get_statistics().frames_received_total, 4);
  CHECK_EQ(h.get_statistics().checksum_errors_total, 1);
  LinDiscoveredId got{};
  CHECK(bus.lin_comm_->get_response_4id(0x13, &got) != LINCommunication::FrameLookup::FOUND);
  CHECK(bus.lin_comm_->get_response_4id(0x12, &got) == LINCommunication::FrameLookup::FOUND);
  CHECK_EQ(got.update_count, 2);
}

TEST(linbus_lru_refresh_eviction_and_rediscovery_dispatch) {
  reset();
  Bus bus;
  bus.set_mode(LIN_MODE_LISTENER);
  LinFrameTrigger a(&bus, 1), b(&bus, 1);
  unsigned calls = 0;
  a.callback = b.callback = [&](auto data, auto len) {
    CHECK_EQ(len, 2);
    CHECK_EQ(data[1], 0x34);
    ++calls;
  };
  bus.register_frame_trigger(&a);
  bus.register_frame_trigger(&b);
  bus.setup();
  auto &h = *bus.lin_comm_->lin_protocol_handler_;
  for (unsigned id = 0; id < 32; ++id) {
    ++linbus_test::now_us;
    frame(h, id, {0x12, 0x34});
  }
  // Refresh ID 0 (oldest insertion) so the next eviction must choose ID 1.
  ++linbus_test::now_us;
  frame(h, 0, {0x56, 0x78});
  LinDiscoveredId refreshed{};
  CHECK(bus.lin_comm_->get_response_4id(0, &refreshed) == LINCommunication::FrameLookup::FOUND);
  CHECK_EQ(refreshed.data[0], 0x56);
  CHECK_EQ(refreshed.data[1], 0x78);
  CHECK_EQ(refreshed.update_count, 2);
  CHECK_EQ(refreshed.last_update_time, linbus_test::now_us.load());
  frame(h, 1, {0x12, 0x34});
  bus.loop();
  CHECK_EQ(calls, 2);
  // Make ID 1 least recently updated, preserving its last observed count of 2.
  for (unsigned id = 0; id < 32; ++id) {
    if (id == 1)
      continue;
    ++linbus_test::now_us;
    frame(h, id, {0x12, 0x34});
  }
  ++linbus_test::now_us;
  frame(h, 32, {0x12, 0x34});
  LinDiscoveredId got{};
  CHECK(bus.lin_comm_->get_response_4id(1, &got) != LINCommunication::FrameLookup::FOUND);
  CHECK(bus.lin_comm_->get_response_4id(0, &got) == LINCommunication::FrameLookup::FOUND);
  CHECK(bus.lin_comm_->get_response_4id(32, &got) == LINCommunication::FrameLookup::FOUND);
  CHECK_EQ(got.update_count, 1);
  CHECK_EQ(got.last_update_time, linbus_test::now_us.load());
  const auto coalesced = h.get_statistics().frames_coalesced_total;
  ++linbus_test::now_us;
  frame(h, 1, {0x12, 0x34});
  bus.loop();
  bus.loop();
  CHECK_EQ(calls, 4);
  CHECK_EQ(h.get_statistics().frames_coalesced_total, coalesced);
  CHECK(bus.lin_comm_->get_response_4id(1, &got) == LINCommunication::FrameLookup::FOUND);
  CHECK_EQ(got.update_count, 1);
}

TEST(linbus_echo_mismatch_decodes_and_missing_echo_counts_once) {
  reset();
  Bus bus;
  bus.set_mode(LIN_MODE_RESPONDER);
  bus.add_response(0x12, {1, 2}, true);
  bus.setup();
  auto &h = *bus.lin_comm_->lin_protocol_handler_;
  // Only the checksum differs from the enhanced echo; classic fallback is still decodable.
  raw_frame(h, 0x12, {1, 2, 0xFC});
  CHECK_EQ(h.get_statistics().collisions_total, 1);
  CHECK_EQ(h.get_statistics().frames_received_total, 1);
  header(h, 0x12);
  h.on_inter_byte_timeout();
  h.on_inter_byte_timeout();
  CHECK_EQ(h.get_statistics().collisions_total, 2);
  header(h, 0x12);
  h.on_frame_error();
  h.on_inter_byte_timeout();
  CHECK_EQ(h.get_statistics().collisions_total, 2);
  h.on_id(0x12);
  h.on_id(0x12);  // next TX discovers the missing previous echo
  CHECK_EQ(h.get_statistics().collisions_total, 3);
  CHECK_EQ(h.echo_count_, 3);
  h.on_frame_error();
}

TEST(linbus_failed_header_warning_logs_only_on_total_change) {
  reset();
  Bus bus;
  bus.add_schedule_item(0x12, 100);
  bus.setup();
  auto &h = *bus.lin_comm_->lin_protocol_handler_;
  linbus_test::fail_wait = true;
  h.commander_send();
  CHECK_EQ(h.get_statistics().commander_send_failures_total, 1);
  CHECK_EQ(h.echo_count_, 0);
  bus.loop();
  bus.loop();
  CHECK(!bus.warning);
  CHECK_EQ(log_count("LIN UART transmission failed"), 1);
  linbus_test::now_us += 100'000;
  h.commander_send();
  bus.loop();
  CHECK_EQ(log_count("LIN UART transmission failed"), 2);
  bus.run_self_test(false);
  bus.loop();
  CHECK(!bus.warning);
  linbus_test::now_us += 10'000'000;
  bus.loop();
  CHECK(bus.warning);
  linbus_test::now_us += 10'000'000;
  bus.loop();
  CHECK(!bus.warning);
}

TEST(linbus_all_error_classes_fire_once_per_pass_for_every_trigger) {
  reset();
  Bus bus;
  bus.add_response(0x13, {1}, true);
  bus.setup();
  LinErrorTrigger a, b;
  std::vector<std::string> first, second;
  a.callback = [&](auto kind) { first.push_back(kind); };
  b.callback = [&](auto kind) { second.push_back(kind); };
  bus.register_error_trigger(&a);
  bus.register_error_trigger(&b);
  auto &h = *bus.lin_comm_->lin_protocol_handler_;
  for (unsigned i = 0; i < 2; ++i) {
    raw_frame(h, 0x12, {1, 2, 0});
    h.on_frame_error();
    h.receive_decode(0, 0);
    h.receive_decode(0x55, 0);
    h.receive_decode(0x12, 0);
    h.echo_count_collision_();
    header(h, 0x12);
    h.on_inter_byte_timeout();
    bus.update_response(0x13, {1});
    linbus_test::fail_write = true;
    header(h, 0x13);
    h.on_inter_byte_timeout();
    linbus_test::fail_write = false;
  }
  bus.loop();
  // LIN-FLT-9
  const std::vector<std::string> expected = {"checksum", "framing", "pid", "collision", "send", "no_response"};
  CHECK(first == expected);
  CHECK(second == expected);
  bus.loop();
  CHECK(first == expected);
  CHECK(second == expected);
}

TEST(linbus_task_and_uart_parameters_are_observed_at_setup) {
  reset();
  Bus bus;
  bus.setup();
  CHECK_EQ(linbus_test::task_creations, 1);
  CHECK_EQ(std::string(linbus_test::task_name), "lin_uart_evt");
  CHECK_EQ(linbus_test::task_stack, 4096);
  CHECK_EQ(linbus_test::task_core, tskNO_AFFINITY);
  CHECK_EQ(linbus_test::task_priority, LIN_UART_EVT_PRIORITY);
  CHECK_EQ(linbus_test::rx_buffer, 512);
  CHECK_EQ(linbus_test::tx_buffer, 0);
  CHECK_EQ(linbus_test::queue_size, 20);
  CHECK_EQ(linbus_test::threshold, 1);
  CHECK_EQ(linbus_test::rx_timeout, 1);
}

TEST(linbus_event_task_drains_before_resync_and_flushes_overflow) {
  // Run the actual infinite task; a scripted queue throws only after all wakes.
  struct EndScript {};
  for (int event : std::array<int, 7>{UART_BREAK, UART_FRAME_ERR, UART_PARITY_ERR, UART_FIFO_OVF, UART_BUFFER_FULL, -1,
                                      UART_DATA}) {
    reset();
    Bus bus;
    bus.set_mode(LIN_MODE_LISTENER);
    if (event == UART_FRAME_ERR || event == UART_PARITY_ERR)
      bus.add_rx_hint(0x12, 2, 1);
    bus.setup();
    auto &h = *bus.lin_comm_->lin_protocol_handler_;
    std::vector<uint8_t> unread = {0xDE, 0xAD};  // discarded at startup
    size_t cursor = 0;
    linbus_test::flush = [&] {
      unread.clear();
      cursor = 0;
      linbus_test::buffered_data_len = 0;
    };
    linbus_test::read = [&](void *buf, size_t count) {
      size_t n = std::min(count, unread.size() - cursor);
      memcpy(buf, unread.data() + cursor, n);
      cursor += n;
      linbus_test::buffered_data_len -= n;
      return int(n);
    };
    unsigned wake = 0;
    linbus_test::queue_receive = [&](void *ptr, TickType_t wait) {
      CHECK_EQ(wait, h.state_ == LIN_DECODE_RESPONSE ? 2u : portMAX_DELAY);
      auto &evt = *static_cast<uart_event_t *>(ptr);
      if (wake++ == 0) {
        CHECK_EQ(linbus_test::flush_count, 1);
        CHECK_EQ(linbus_test::queue_resets, 1);
        CHECK(unread.empty());
        unread = {0, 0x55, 0x92};
        if (event == -1)
          unread.insert(unread.end(), {1, 2, 0x6A});
        linbus_test::buffered_data_len = unread.size();
        evt = {UART_DATA, unread.size()};
        return pdTRUE;
      }
      if (wake == 2) {
        if (event == -1) {
          // Timeout closes the slot whose bytes the preceding DATA event fed.
          return 0;
        }
        unread.insert(unread.end(), {1, 2, 0x6A});
        linbus_test::buffered_data_len = 3;
        evt = {event, 3};
        return pdTRUE;
      }
      if (wake == 3 && event == UART_DATA)
        return 0;
      throw EndScript{};
    };
    try {
      linbus_test::task_entry(bus.lin_comm_);
      CHECK(false);
    } catch (const EndScript &) {
    }
    linbus_test::queue_receive = {};
    linbus_test::read = {};
    linbus_test::flush = {};
    const auto stats = h.get_statistics();
    bool overflow = event == UART_FIFO_OVF || event == UART_BUFFER_FULL;
    bool error = overflow || event == UART_FRAME_ERR || event == UART_PARITY_ERR;
    CHECK_EQ(stats.frames_received_total, overflow ? 0 : 1);
    CHECK_EQ(stats.frame_errors_total, error ? 1 : 0);
    CHECK_EQ(stats.rx_overflow, 0u);
    CHECK_EQ(stats.rx_overflow_total, unsigned(overflow));
    linbus_test::now_us += 10'000'000;
    h.update_statistics();
    CHECK_EQ(h.get_statistics().rx_overflow, unsigned(overflow));
    CHECK_EQ(h.get_statistics().rx_overflow_total, unsigned(overflow));
    CHECK_EQ(stats.uart_breaks_total, event == UART_BREAK ? 1 : 0);
    CHECK_EQ(linbus_test::flush_count, overflow ? 2 : 1);
    CHECK_EQ(stats.checksum_errors_total, 0);
  }
}

TEST(linbus_statistics_publication_and_window_getters) {
  reset();
  Bus bus;
  bus.set_stats_log_interval(10000);
  esphome::sensor::Sensor sensors[15];
  esphome::binary_sensor::BinarySensor pass;
  bus.set_commander_requests_sensor(&sensors[0]);
  bus.set_id_requests_answered_sensor(&sensors[1]);
  bus.set_data_bytes_received_sensor(&sensors[2]);
  bus.set_frames_received_sensor(&sensors[3]);
  bus.set_uart_breaks_sensor(&sensors[4]);
  bus.set_checksum_errors_sensor(&sensors[5]);
  bus.set_checksum_fallback_sensor(&sensors[6]);
  bus.set_pid_errors_sensor(&sensors[7]);
  bus.set_framing_errors_sensor(&sensors[8]);
  bus.set_collisions_sensor(&sensors[9]);
  bus.set_no_responses_sensor(&sensors[10]);
  bus.set_frames_coalesced_sensor(&sensors[11]);
  bus.set_send_failures_sensor(&sensors[12]);
  bus.set_bus_load_sensor(&sensors[13]);
  bus.set_error_rate_sensor(&sensors[14]);
  bus.set_self_test_pass_binary_sensor(&pass);
  bus.setup();
  bus.run_scheduler();
  auto &h = *bus.lin_comm_->lin_protocol_handler_;
  auto &s = h.statistics_;
  // Distinct values expose crossed setters, window publication and lifetime resets.
  uint32_t LinStatistics::*windows[] = {&LinStatistics::commander_requests_sent,
                                        &LinStatistics::id_requests_answered,
                                        &LinStatistics::data_bytes_received,
                                        &LinStatistics::frames_received,
                                        &LinStatistics::uart_breaks,
                                        &LinStatistics::checksum_errors,
                                        &LinStatistics::checksum_fallback,
                                        &LinStatistics::pid_errors,
                                        &LinStatistics::frame_errors,
                                        &LinStatistics::collisions,
                                        &LinStatistics::no_responses,
                                        &LinStatistics::frames_coalesced,
                                        &LinStatistics::commander_send_failures};
  uint32_t LinStatistics::*totals[] = {&LinStatistics::commander_requests_total,
                                       &LinStatistics::id_requests_answered_total,
                                       &LinStatistics::data_bytes_received_total,
                                       &LinStatistics::frames_received_total,
                                       &LinStatistics::uart_breaks_total,
                                       &LinStatistics::checksum_errors_total,
                                       &LinStatistics::checksum_fallback_total,
                                       &LinStatistics::pid_errors_total,
                                       &LinStatistics::frame_errors_total,
                                       &LinStatistics::collisions_total,
                                       &LinStatistics::no_responses_total,
                                       &LinStatistics::frames_coalesced_total,
                                       &LinStatistics::commander_send_failures_total};
  for (unsigned i = 0; i < 13; ++i) {
    s.*windows[i] = i + 1;
    s.*totals[i] = 100 + i;
  }
  s.total_bus_bytes = 1920;
  s.rx_overflow = 2;
  s.rx_overflow_total = 17;
  s.truncated_slots = 3;
  s.truncated_slots_total = 29;
  CHECK_EQ(bus.get_commander_requests_sent(), 0);
  CHECK_EQ(bus.get_id_requests_answered(), 0);
  CHECK_EQ(bus.get_data_bytes_received(), 0);
  CHECK_EQ(bus.get_checksum_errors(), 0);
  CHECK_EQ(bus.get_commander_send_failures(), 0);
  bus.lin_comm_->self_test_passed_ = true;
  linbus_test::now_us += 10'001'000;
  bus.run_scheduler();
  bus.loop();
  for (unsigned i = 0; i < 13; ++i) {
    CHECK_EQ(sensors[i].state, float(100 + i));
    CHECK_EQ(sensors[i].publications, 1);
    CHECK_EQ(h.get_statistics().*windows[i], i + 1);
    CHECK_EQ(h.statistics_.*windows[i], 0);
    CHECK_EQ(h.get_statistics().*totals[i], 100 + i);
  }
  CHECK_EQ(bus.get_commander_requests_sent(), 1);
  CHECK_EQ(bus.get_id_requests_answered(), 2);
  CHECK_EQ(bus.get_data_bytes_received(), 3);
  CHECK_EQ(bus.get_checksum_errors(), 6);
  CHECK_EQ(bus.get_commander_send_failures(), 13);
  CHECK(std::abs(sensors[13].state - 9.999f) < 0.001f);
  // faults = 13+8+6+9+10+11 = 57, accepted = 4.
  CHECK(std::abs(sensors[14].state - 100.0f * 57 / 61) < 0.001f);
  CHECK_EQ(bus.get_bus_load_percent(), sensors[13].state);
  CHECK_EQ(bus.get_error_rate_percent(), sensors[14].state);
  CHECK_EQ(pass.state, 1);
  // The Python bridge parses these actual production log lines with verify.lin_window.
  for (const auto &line : linbus_test::logs)
    printf("S2_LOG %s\n", line.c_str());
  linbus_test::logs.clear();
  linbus_test::now_us += 10'001'000;
  bus.lin_comm_->self_test_passed_ = false;
  bus.run_scheduler();
  bus.loop();
  for (unsigned i = 0; i < 13; ++i) {
    CHECK_EQ(sensors[i].state, float(100 + i));
    CHECK_EQ(sensors[i].publications, 2);
  }
  CHECK_EQ(sensors[13].state, 0);
  CHECK_EQ(sensors[14].state, 0);
  CHECK_EQ(pass.state, 0);
  for (const auto &line : linbus_test::logs)
    printf("S2_LOG %s\n", line.c_str());
}

TEST(linbus_statistics_log_format_fits_budget_at_max_counters) {
  reset();
  Bus bus;
  LinStatistics stats{};
  stats.commander_requests_sent = stats.commander_requests_total = UINT32_MAX;
  stats.id_requests_answered = stats.id_requests_answered_total = UINT32_MAX;
  stats.data_bytes_received = stats.data_bytes_received_total = UINT32_MAX;
  stats.frames_received = stats.frames_received_total = UINT32_MAX;
  stats.total_bus_bytes = stats.unique_ids_seen = UINT32_MAX;
  stats.checksum_errors = stats.checksum_errors_total = UINT32_MAX;
  stats.commander_send_failures = stats.commander_send_failures_total = UINT32_MAX;
  stats.no_responses = stats.no_responses_total = UINT32_MAX;
  stats.frame_errors = stats.frame_errors_total = UINT32_MAX;
  stats.pid_errors = stats.pid_errors_total = UINT32_MAX;
  stats.collisions = stats.collisions_total = UINT32_MAX;
  stats.lock_timeouts = stats.lock_timeouts_total = UINT32_MAX;
  stats.rx_overflow = stats.rx_overflow_total = UINT32_MAX;
  stats.truncated_slots = stats.truncated_slots_total = UINT32_MAX;
  stats.estimated_bus_load_percent = stats.error_rate_percent = 100.0f;
  bus.log_statistics_(stats);
  CHECK_EQ(linbus_test::logs.size(), 1u);
  if (linbus_test::logs.empty())
    return;
  const auto &line = linbus_test::logs.front();
  CHECK_EQ(line, "LIN stats (window|lifetime): req 4294967295|4294967295 ans 4294967295|4294967295"
                 " rx_bytes 4294967295|4294967295 frames 4294967295|4294967295 bus_bytes 4294967295 ids 4294967295"
                 " csum 4294967295|4294967295 send_fail 4294967295|4294967295 no_resp 4294967295|4294967295"
                 " framing 4294967295|4294967295 pid 4294967295|4294967295 coll 4294967295|4294967295"
                 " load 100.0% err 100.00% lock_timeouts 4294967295|4294967295"
                 " rx_overflow 4294967295|4294967295 truncated_slots 4294967295|4294967295");
  CHECK(line.size() <= 480u);  // Leaves 32 bytes for ESPHome logger framing in its default buffer.
}

TEST(linbus_statistics_log_keeps_completed_window_after_loop_rollover) {
  reset();
  Bus bus;
  bus.add_schedule_item(0x12, 50);
  bus.set_stats_log_interval(10300);
  bus.setup();
  bus.run_scheduler();
  auto &h = *bus.lin_comm_->lin_protocol_handler_;
  const auto start = linbus_test::now_us.load();
  for (int request = 0; request < 206; ++request) {
    linbus_test::now_us = start + 25'000 + request * 50'000;
    CHECK_EQ(h.commander_send(), 0x12);
    frame(h, 0x12, {1, 2});
    bus.loop();
    if (request == 199) {
      linbus_test::now_us = start + 10'007'000;
      bus.loop();
    }
  }
  linbus_test::now_us = start + 10'300'000;
  bus.run_scheduler();
  CHECK_EQ(log_count("LIN stats (window|lifetime): req 200|206 "), 1u);
}

TEST(linbus_statistics_log_interval_is_independent_of_publication) {
  for (const uint32_t interval : {0u, 10000u, 60000u}) {
    reset();
    Bus bus;
    esphome::sensor::Sensor sensor;
    bus.set_frames_received_sensor(&sensor);
    if (interval != 60000u)
      bus.set_stats_log_interval(interval);
    bus.setup();
    bus.run_scheduler();
    CHECK_EQ(sensor.publications, 0);
    CHECK_EQ(log_count("LIN stats"), 0);
    const auto start = linbus_test::now_us.load();
    for (uint32_t seconds = 10; seconds <= 60; seconds += 10) {
      linbus_test::now_us = start + seconds * 1'000'000 - 1000;
      bus.run_scheduler();
      CHECK_EQ(sensor.publications, seconds / 10 - 1);
      const uint32_t log_count_due = interval == 0 ? 0u : (seconds * 1000) / interval;
      linbus_test::now_us += 1000;
      bus.loop();
      CHECK_EQ(sensor.publications, seconds / 10 - 1);
      bus.run_scheduler();
      CHECK_EQ(sensor.publications, seconds / 10);
      CHECK_EQ(log_count("LIN stats"), log_count_due);
    }
  }
}

TEST(linbus_local_requests_reconcile_with_all_slot_outcomes) {
  reset();
  Bus bus;
  bus.add_schedule_item(0x12, 1);
  bus.setup();
  auto &h = *bus.lin_comm_->lin_protocol_handler_;
  for (unsigned outcome = 0; outcome < 5; ++outcome) {
    linbus_test::now_us += 10'000;
    CHECK_EQ(h.commander_send(), 0x12);
    // Feed the real header echo, then silent/one byte/break/valid/invalid response.
    header(h, 0x12);
    if (outcome == 1)
      h.receive_decode(7, 0);
    if (outcome == 2)
      h.on_uart_break();
    if (outcome >= 3) {
      h.receive_decode(1, 0);
      h.receive_decode(2, 0);
      h.receive_decode(outcome == 3 ? 0x6A : 0x00, 0);
    }
    h.on_inter_byte_timeout();
  }
  const auto s = h.get_statistics();
  CHECK_EQ(s.commander_requests_total, 5);
  CHECK_EQ(s.frames_received_total, 1);
  CHECK_EQ(s.checksum_errors_total, 1);
  CHECK_EQ(s.no_responses_total, 3);
  CHECK_EQ(s.commander_requests_total, s.frames_received_total + s.checksum_errors_total + s.no_responses_total);
}

TEST(linbus_setup_failures_explain_reason_and_create_no_worker) {
  for (unsigned failure = 0; failure < 3; ++failure) {
    reset();
    Bus bus;
    if (failure == 0)
      linbus_test::installed = true;
    if (failure == 1)
      linbus_test::fail_mutex = true;
    if (failure == 2)
      linbus_test::fail_task = true;
    bus.setup();
    CHECK(bus.is_failed());
    CHECK(bus.lin_comm_ == nullptr);
    CHECK_EQ(bus.failure_reason,
             failure == 2 ? "LIN UART task creation failed" : "LIN communication initialization failed");
    if (failure == 0) {
      CHECK_EQ(log_count("already has a driver; refusing to reconfigure it"), 1);
      CHECK_EQ(linbus_test::param_calls, 0);
      CHECK_EQ(linbus_test::task_creations, 0);
      CHECK(linbus_test::installed);
    } else if (failure == 1) {
      CHECK_EQ(log_count("mutex allocation failed"), 1);
      CHECK_EQ(linbus_test::task_creations, 0);
      CHECK(!linbus_test::installed);
    } else {
      CHECK_EQ(log_count("Failed to create UART event task"), 1);
      CHECK(!linbus_test::installed);
      CHECK_EQ(linbus_test::deletes, 1);
    }
  }
}

TEST(linbus_update_response_reuses_static_data_and_evaluates_templates_each_play) {
  reset();
  Bus bus;
  bus.add_response(0x12, {9, 8}, true);
  bus.setup();
  UpdateResponseAction<> update(&bus);
  update.lin_id_.stored = 0x12;
  update.set_data_static({1, 2});
  linbus_test::capture_logs = false;
  allocation_count = 0;
  count_allocations = true;
  update.play();
  update.play();
  count_allocations = false;
  linbus_test::capture_logs = true;
  CHECK_EQ(allocation_count, 0);
  const auto &response = bus.lin_comm_->responses_[0];
  CHECK_EQ(response.response_data[0], 1);
  CHECK_EQ(response.response_data[1], 2);

  uint8_t value = 2;
  update.set_data_template([&]() { return std::vector<uint8_t>{++value, 5}; });
  update.play();
  CHECK_EQ(response.response_data[0], 3);
  update.play();
  CHECK_EQ(response.response_data[0], 4);
}

TEST(linbus_worker_paths_allocate_zero_and_frame_dispatch_allocates) {
  reset();
  Bus bus;
  bus.add_schedule_item(0x12, 100);
  bus.add_response(0x12, {1, 2}, true);
  LinFrameTrigger trigger(&bus, 0x12);
  unsigned fires = 0;
  trigger.callback = [&](auto, auto) { ++fires; };
  bus.register_frame_trigger(&trigger);
  bus.setup();
  auto &h = *bus.lin_comm_->lin_protocol_handler_;
  linbus_test::capture_logs = false;
  allocation_count = 0;
  count_allocations = true;
  h.commander_send();
  auto commander_allocations = allocation_count;
  allocation_count = 0;
  header(h, 0x12);  // on_id sends a real configured response.
  auto header_allocations = allocation_count;
  allocation_count = 0;
  for (uint8_t b : {1, 2, 0x6A})
    h.receive_decode(b, 0);
  h.on_inter_byte_timeout();
  auto decoder_allocations = allocation_count;
  allocation_count = 0;
  bus.loop();
  auto first_dispatch = allocation_count;
  count_allocations = false;
  // The first and later dispatches only need the existing trigger payload allocations.
  frame(h, 0x12, {1, 2});
  allocation_count = 0;
  count_allocations = true;
  bus.loop();
  auto second_dispatch = allocation_count;
  count_allocations = false;
  linbus_test::capture_logs = true;
  CHECK_EQ(commander_allocations, 0);
  CHECK_EQ(header_allocations, 0);
  CHECK_EQ(decoder_allocations, 0);
  CHECK_EQ(first_dispatch, second_dispatch);
  CHECK(second_dispatch > 0);
  CHECK_EQ(fires, 2);
  CHECK_EQ(h.get_statistics().frames_received_total, 2);
  CHECK_EQ(sizeof(bus.lin_comm_->schedule_) / sizeof(LinScheduleItem), 16);
  CHECK_EQ(sizeof(bus.lin_comm_->responses_) / sizeof(LinRespondData), 16);
  CHECK_EQ(sizeof(bus.lin_comm_->discovered_ids_) / sizeof(LinDiscoveredId), 32);
  CHECK_EQ(h.ECHO_FIFO_SIZE, 16);
}

TEST(linbus_runtime_mutex_wait_contract) {
  reset();
  Bus bus;
  bus.add_schedule_item(0x12, 100);
  bus.add_response(0x12, {1, 2}, true);
  bus.setup();
  auto &comm = *bus.lin_comm_;
  auto &h = *comm.lin_protocol_handler_;
  std::vector<TickType_t> waits;
  linbus_test::taking = [&](TickType_t timeout) { waits.push_back(timeout); };
  h.commander_send();
  CHECK(waits == std::vector<TickType_t>{0});
  waits.clear();
  h.on_id(0x12);
  uint8_t bytes[] = {1, 2, 0x6A};
  h.on_data(0x12, bytes, 3);
  h.reset_statistics_();
  h.update_statistics();
  h.get_statistics();
  CHECK(waits == (std::vector<TickType_t>{1, 5, portMAX_DELAY, LIN_LOOP_LOCK_TICKS, LIN_LOOP_LOCK_TICKS}));
  waits.clear();
  comm.commander_add_id_schedule(0x13, 100);
  comm.set_response_data(0x13, bytes, 2);
  LinDiscoveredId got{};
  comm.get_response_4id(0x12, &got);
  comm.enable_self_test(true);
  comm.self_test_init_if_needed_();
  comm.self_test_tick_();
  comm.self_test_restore_();
  CHECK(waits == std::vector<TickType_t>(6, LIN_LOOP_LOCK_TICKS));
  linbus_test::taking = {};
}

TEST(linbus_cs_first_driven_level_is_disabled) {
  for (bool inverted : {false, true}) {
    for (bool held : {false, true}) {
      reset();
      struct CS : esphome::InternalGPIOPin {
        bool set_up = false;
        std::vector<std::pair<bool, bool>> writes_seen;  // {after setup(), physical level}
        void setup() override { set_up = true; }
        void digital_write(bool value) override {
          esphome::InternalGPIOPin::digital_write(value);
          writes_seen.emplace_back(set_up, physical);
        }
      } cs;
      cs.inverted = inverted;
      cs.held = held;
      Bus bus;
      bus.set_cs_pin(&cs);
      bus.setup();
      CHECK(!bus.is_failed());
      CHECK(cs.writes_seen.size() >= 2);
      // A free pad is written before setup() makes it an output; a held pad keeps its latch until setup().
      CHECK_EQ(cs.writes_seen[0].first, held);
      CHECK_EQ(cs.writes_seen[0].second, inverted);  // physical level of the disabled state
      // Every write up to the final enable keeps the transceiver disabled.
      for (size_t i = 0; i + 1 < cs.writes_seen.size(); ++i)
        CHECK_EQ(cs.writes_seen[i].second, inverted);
      CHECK_EQ(cs.writes_seen.back().second, !inverted);
    }
  }
}

TEST(linbus_cs_enables_after_uart_claim_before_worker_and_ends_disabled_on_failure) {
  for (bool inverted : {false, true}) {
    for (unsigned failure = 0; failure < 7; ++failure) {
      reset();
      struct CS : esphome::InternalGPIOPin {
        unsigned enables = 0;
        void digital_write(bool value) override {
          if (value) {
            CHECK(linbus_test::installed);
            CHECK_EQ(linbus_test::pin_calls, 1);
            // Enabled before the worker exists, so its first header never meets a disabled transceiver.
            CHECK_EQ(linbus_test::task_creations, 0);
            ++enables;
          }
          esphome::InternalGPIOPin::digital_write(value);
        }
      } cs;
      linbus_test::task_created = [&cs](void *) { CHECK_EQ(cs.physical, !cs.inverted); };
      cs.inverted = inverted;
      // Begin enabled: even an init failure must explicitly disable the transceiver.
      cs.physical = !inverted;
      struct TX : esphome::InternalGPIOPin {
        CS *cs = nullptr;
        void setup() override { CHECK_EQ(cs->physical, cs->inverted); }
      } tx;
      tx.cs = &cs;
      linbus_test::installed = failure == 1;
      linbus_test::fail_mutex = failure == 2;
      linbus_test::fail_init_at = failure >= 3 && failure <= 5 ? failure - 2 : 0;
      linbus_test::fail_task = failure == 6;
      Bus bus;
      bus.set_cs_pin(&cs);
      bus.set_tx_pin(&tx);
      bus.setup();
      CHECK_EQ(bus.is_failed(), failure != 0);
      CHECK_EQ(cs.physical, failure == 0 ? !inverted : inverted);
      if (failure != 0)
        CHECK(bus.lin_comm_ == nullptr);
      if (failure >= 1 && failure <= 5)
        CHECK_EQ(cs.enables, 0);
      // A worker start failure enabled CS once and disabled it again; success enables it once.
      if (failure == 0 || failure == 6)
        CHECK_EQ(cs.enables, 1);
    }
  }
}

TEST(linbus_configured_response_can_clear_and_reenable_without_authorizing_test_ids) {
  for (auto mode : {LIN_MODE_COMMANDER, LIN_MODE_RESPONDER, LIN_MODE_LISTENER}) {
    reset();
    Bus bus;
    bus.set_mode(mode);
    bus.add_response(0x3F, {1, 2}, true);
    bus.setup();
    bus.update_response(0x3F, {});
    bus.update_response(0x3F, {3, 4});
    CHECK(!bus.warning);
    auto &h = *bus.lin_comm_->lin_protocol_handler_;
    header(h, 0x3F);
    CHECK_EQ(linbus_test::write_count, mode == LIN_MODE_LISTENER ? 0 : 1);
    h.on_inter_byte_timeout();
    bus.run_self_test(true);
    bus.loop();
    LinRespondData before[LIN_MAX_RESPONSES];
    memcpy(before, bus.lin_comm_->responses_, sizeof(before));
    bus.update_response(0x3C, {9});  // A test response is not a configured response.
    bus.loop();
    CHECK(bus.warning);
    CHECK_EQ(log_count("not configured under responses"), 1);
    CHECK_BYTES(reinterpret_cast<const uint8_t *>(before), reinterpret_cast<const uint8_t *>(bus.lin_comm_->responses_),
                sizeof(before));
    bus.run_self_test(false);
    bus.warning = false;
    bus.update_response(0x3C, {9});
    bus.loop();
    CHECK(bus.warning);
  }
}

TEST(linbus_self_test_length_install_serializes_with_header) {
  reset();
  Bus bus;
  bus.add_response(0, {0x42}, true);
  bus.add_rx_hint(0, 1, -1);
  bus.setup();
  auto &h = *bus.lin_comm_->lin_protocol_handler_;
  std::promise<void> reached_lock, allow_lock;
  auto allowed = allow_lock.get_future();
  const auto main_thread = std::this_thread::get_id();
  linbus_test::before_take = [&] {
    if (std::this_thread::get_id() != main_thread) {
      reached_lock.set_value();
      allowed.wait();
    }
  };
  std::thread worker([&] { header(h, 0); });
  reached_lock.get_future().wait();
  bus.run_self_test(true);
  bus.loop();
  allow_lock.set_value();
  worker.join();
  linbus_test::before_take = {};
  CHECK_EQ(linbus_test::write_count, 1);
  CHECK_EQ(linbus_test::writes[0].len, 4);
  CHECK_EQ(h.current_frame_bytes_, 4);
  bus.run_self_test(false);
  CHECK_EQ(h.expected_frame_bytes_(0), 2);
}

TEST(linbus_invalid_start_and_duplicate_init_preserve_worker) {
  reset();
  {
    LINCommunication c(UART_NUM_1, 4, 5);
    CHECK_EQ(c.start(), ESP_ERR_INVALID_STATE);
    CHECK(!c.lin_process());
    CHECK_EQ(c.get_statistics().frames_received_total, 0u);
    CHECK_EQ(c.init(LIN_MODE_COMMANDER, 0, true), ESP_ERR_INVALID_ARG);
    CHECK_EQ(linbus_test::param_calls, 0);
    CHECK_EQ(c.init(LIN_MODE_LISTENER, 19200, true), ESP_OK);
    CHECK_EQ(c.init(LIN_MODE_COMMANDER, 9600, true), ESP_ERR_INVALID_STATE);
    CHECK_EQ(c.start(), ESP_ERR_INVALID_STATE);
    CHECK_EQ(linbus_test::task_creations, 1u);
    CHECK_EQ(linbus_test::baud, 19200);
    CHECK_EQ(c.mode_, LIN_MODE_LISTENER);
  }
  CHECK_EQ(linbus_test::task_deletions, 1u);
  CHECK_EQ(linbus_test::deletes, 1);
}

TEST(linbus_failed_setup_actions_remain_inert) {
  reset();
  linbus_test::fail_mutex = true;
  Bus bus;
  bus.setup();
  bus.run_self_test(true);
  bus.update_response(1, {1});
  bus.loop();
  CHECK_EQ(log_count("LIN communication not initialized"), 2u);
  CHECK_EQ(linbus_test::write_count, 0u);
  CHECK_EQ(bus.get_commander_requests_sent(), 0u);
  CHECK_EQ(bus.get_id_requests_answered(), 0u);
  CHECK_EQ(bus.get_data_bytes_received(), 0u);
  CHECK_EQ(bus.get_checksum_errors(), 0u);
  CHECK_EQ(bus.get_commander_send_failures(), 0u);
  CHECK_EQ(bus.get_bus_load_percent(), 0.0f);
  CHECK_EQ(bus.get_error_rate_percent(), 0.0f);
  LINCommunication c(UART_NUM_1, 4, 5);
  LinDiscoveredId entry{};
  uint8_t byte = 1;
  CHECK(c.commander_add_id_schedule(1, 10) != TableResult::OK);
  CHECK(c.set_response_data(1, &byte, 1) != TableResult::OK);
  CHECK(c.get_response_4id(1, &entry) != LINCommunication::FrameLookup::FOUND);
}

TEST(linbus_full_tables_reject_without_eviction_and_reuse_holes) {
  reset();
  Bus bus;
  bus.setup();
  auto &c = *bus.lin_comm_;
  for (uint8_t i = 0; i < LIN_MAX_ID_RQ_COUNT; ++i)
    CHECK(c.commander_add_id_schedule(i, 100) == TableResult::OK);
  CHECK(c.commander_add_id_schedule(42, 100) == TableResult::FULL);
  c.lin_protocol_handler_->commander_send();
  CHECK(c.schedule_[0].sent_once);
  CHECK(c.commander_add_id_schedule(0, 200) == TableResult::OK);
  CHECK(!c.schedule_[0].sent_once);
  CHECK_EQ(c.schedule_[0].update_interval, 200u);

  uint8_t data[9]{1, 2, 3, 4, 5, 6, 7, 8, 9};
  CHECK(c.set_response_data(64, data, 1) != TableResult::OK);
  for (uint8_t i = 0; i < LIN_MAX_RESPONSES; ++i)
    CHECK(c.set_response_data(i, data, 1) == TableResult::OK);
  CHECK(c.set_response_data(42, data, 1) != TableResult::OK);
  CHECK(c.set_response_data(42, nullptr, 0) == TableResult::OK);
  for (uint8_t i = 0; i < LIN_MAX_RESPONSES; ++i)
    CHECK_EQ(c.responses_[i].id, i);
  CHECK(c.set_response_data(0, nullptr, 0) == TableResult::OK);
  CHECK(c.set_response_data(42, data, 9) == TableResult::OK);
  CHECK_EQ(c.responses_[0].data_length, 9);
  CHECK_BYTES(c.responses_[0].response_data, data, 8);
  CHECK_EQ(c.responses_[0].response_data[8], c.lin_protocol_handler_->calculate_checksum(42, data, 8));
}

TEST(linbus_break_baud_refusal_then_hardware_echo_and_collision) {
  reset();
  Bus bus;
  bus.add_schedule_item(0x12, 100);
  bus.setup();
  auto &c = *bus.lin_comm_;
  auto &h = *c.lin_protocol_handler_;
  linbus_test::fail_baud = true;
  CHECK_EQ(h.commander_send(), 0);
  CHECK_EQ(linbus_test::write_count, 0u);
  CHECK_EQ(h.echo_count_, 0);
  CHECK_EQ(c.get_statistics().commander_send_failures_total, 1u);
  linbus_test::fail_baud = false;
  linbus_test::now_us += 100000;
  h.commander_send();
  CHECK_EQ(linbus_test::write_count, 3u);
  h.on_uart_break();
  h.receive_decode(0, 0);  // trailing break byte must not consume sync
  h.receive_decode(0x55, 0);
  h.receive_decode(0x92, 0);
  h.on_inter_byte_timeout();
  CHECK_EQ(c.get_statistics().collisions_total, 0u);
  CHECK_EQ(c.get_statistics().no_responses_total, 1u);
  CHECK_EQ(c.get_statistics().uart_breaks_total, 1u);
  linbus_test::now_us += 100000;
  h.commander_send();
  h.receive_decode(1, 0);
  h.receive_decode(0x55, 0);
  h.receive_decode(0x92, 0);
  h.on_inter_byte_timeout();
  CHECK_EQ(c.get_statistics().collisions_total, 1u);
  h.reset_statistics_();
  CHECK_EQ(c.get_statistics().collisions_total, 0u);
  CHECK_EQ(c.get_statistics().no_responses_total, 0u);
}

TEST(linbus_short_uart_read_does_not_spin_or_block_commander) {
  reset();
  Bus bus;
  bus.set_baud_rate(38400);
  bus.set_uart_port(UART_NUM_1);
  bus.add_schedule_item(1, 100);
  bus.setup();
  struct End {};
  linbus_test::buffered_data_len = 3;
  unsigned wakes = 0, reads = 0;
  linbus_test::queue_receive = [&](void *ptr, TickType_t wait) {
    CHECK_EQ(wait, wakes == 0 ? 1u : 2u);
    if (++wakes > 2)
      throw End{};
    *static_cast<uart_event_t *>(ptr) = {wakes == 1 ? UART_DATA : 99, 3};
    return pdTRUE;
  };
  linbus_test::read = [&](void *, size_t) {
    if (++reads > 1)
      throw End{};
    return -1;
  };
  try {
    linbus_test::task_entry(bus.lin_comm_);
  } catch (const End &) {
  }
  linbus_test::queue_receive = {};
  linbus_test::read = {};
  CHECK_EQ(wakes, 3u);
  CHECK_EQ(reads, 1u);
  CHECK_EQ(linbus_test::write_count, 3u);
  CHECK_EQ(bus.lin_comm_->get_statistics().commander_requests_total, 1u);
  CHECK_EQ(bus.lin_comm_->get_statistics().frames_received_total, 0u);
}

TEST(linbus_bad_hints_and_invalid_lengths_leave_last_frame_intact) {
  reset();
  Bus bus;
  bus.set_mode(LIN_MODE_LISTENER);
  bus.setup();
  auto &c = *bus.lin_comm_;
  auto &h = *c.lin_protocol_handler_;
  uint8_t bytes[17]{0xAA};
  LinDiscoveredId received{};
  CHECK(c.get_response_4id(0, &received) != LINCommunication::FrameLookup::FOUND);
  CHECK(c.get_response_4id(0, nullptr) != LINCommunication::FrameLookup::FOUND);
  h.set_rx_expected_length(0, 9);
  h.set_rx_checksum_mode(0, true);
  h.set_rx_expected_length(64, 1);
  h.set_rx_checksum_mode(64, false);
  CHECK_EQ(h.expected_frame_bytes_(0), 9);
  CHECK_EQ(h.rx_checksum_mode_[0], 1);
  frame(h, 0, {1, 2, 3, 4, 5, 6, 7, 8});
  h.on_data(0x80, bytes, 0);
  h.on_data(0x80, bytes, sizeof(bytes));
  CHECK_EQ(h.get_statistics().frames_received_total, 1u);
  CHECK_EQ(h.get_statistics().checksum_errors_total, 0u);
  CHECK(c.get_response_4id(0, &received) == LINCommunication::FrameLookup::FOUND);
  CHECK_EQ(received.data_length, 8u);
  for (unsigned i = 0; i < 8; ++i)
    CHECK_EQ(received.data[i], i + 1);
}

TEST(linbus_stop_retries_and_pauses_tx_until_exact_restore) {
  reset();
  Bus bus;
  bus.add_schedule_item(0, 500);
  bus.add_response(0, {0x42}, false);
  bus.setup();
  auto &c = *bus.lin_comm_;
  auto &h = *c.lin_protocol_handler_;
  decltype(c.schedule_) schedule;
  decltype(c.responses_) responses;
  memcpy(schedule, c.schedule_, sizeof(schedule));
  memcpy(responses, c.responses_, sizeof(responses));
  bus.run_self_test(true);
  bus.loop();
  CHECK(c.self_test_initialized_);
  {
    HeldTableLock lock(c.data_mutex_);
    bus.run_self_test(false);  // One restore timeout.
    CHECK(c.self_test_stop_pending());
    CHECK(c.self_test_initialized_);
    CHECK_EQ(h.event_wait_ticks(2), portMAX_DELAY);
    const auto starts = log_count("Starting LIN self-test");
    bus.run_self_test(true);
    CHECK_EQ(log_count("Cannot start LIN self-test: previous stop is pending"), 1u);
    CHECK_EQ(log_count("Starting LIN self-test"), starts);
    CHECK(c.self_test_stop_pending());
    bus.loop();  // A restore and a statistics timeout on each pass.
    bus.loop();
    CHECK(bus.warning);
    CHECK_EQ(std::string(bus.warning_reason), "LIN self-test stop pending");
    CHECK(c.self_test_stop_pending());
    CHECK_EQ(log_count("stop pending"), 1u);
  }
  // Even with the mutex free, no temporary TX can start before loop restores the tables.
  h.commander_send();
  h.on_id(0);
  CHECK_EQ(linbus_test::write_count, 0u);
  bus.loop();
  CHECK(!c.self_test_stop_pending());
  CHECK(!c.self_test_initialized_);
  CHECK(!bus.warning);  // The window with the lock timeouts is still open.
  CHECK_EQ(c.get_statistics().lock_timeouts_total, 5u);
  CHECK_BYTES(reinterpret_cast<const uint8_t *>(c.schedule_), reinterpret_cast<const uint8_t *>(schedule),
              sizeof(schedule));
  CHECK_BYTES(reinterpret_cast<const uint8_t *>(c.responses_), reinterpret_cast<const uint8_t *>(responses),
              sizeof(responses));
  CHECK_EQ(h.expected_frame_bytes_(0), 2);
  h.on_id(0);
  CHECK_EQ(linbus_test::write_count, 1u);
  CHECK_EQ(linbus_test::writes[0].bytes[0], 0x42);
  linbus_test::now_us += 10'000'000;
  bus.loop();
  CHECK(bus.warning);
  linbus_test::now_us += 10'000'000;
  bus.loop();
  CHECK(!bus.warning);
}

TEST(linbus_each_bounded_table_wait_counts_and_rx_drop_affects_error_rate) {
  reset();
  Bus bus;
  bus.add_schedule_item(0x12, 100);
  bus.add_response(0x12, {1, 2}, true);
  bus.setup();
  auto &c = *bus.lin_comm_;
  auto &h = *c.lin_protocol_handler_;
  uint8_t bytes[]{0x42, 0};
  bytes[1] = h.calculate_checksum(1, bytes, 1);
  const auto expect_timeout = [&](auto call, uint32_t expected) {
    {
      HeldTableLock lock(c.data_mutex_);
      call();
    }
    const auto stats = c.get_statistics();
    CHECK_EQ(stats.lock_timeouts, 0u);
    CHECK_EQ(stats.lock_timeouts_total, expected);
  };
  expect_timeout([&] { header(h, 0x12); }, 1);
  CHECK_EQ(linbus_test::write_count, 0u);
  CHECK(!h.response_send_failed_);
  h.on_inter_byte_timeout();
  CHECK_EQ(c.get_statistics().no_responses_total, 1u);
  expect_timeout([&] { h.on_data(h.calculate_pid_(1), bytes, sizeof(bytes)); }, 2);
  CHECK_EQ(h.statistics_.rx_lock_drops, 1u);
  LinStatistics snapshot{};
  snapshot.lock_timeouts = 42;
  expect_timeout([&] { CHECK(!c.update_statistics(&snapshot)); }, 3);
  CHECK_EQ(snapshot.lock_timeouts, 42u);
  expect_timeout([&] { CHECK_EQ(c.get_statistics().lock_timeouts_total, 3u); }, 4);
  expect_timeout([&] { CHECK(c.commander_add_id_schedule(1, 100) == TableResult::LOCK_BUSY); }, 5);
  expect_timeout([&] { CHECK(c.set_response_data(0x12, bytes, 1) == TableResult::LOCK_BUSY); }, 6);
  LinDiscoveredId observed{};
  expect_timeout([&] { CHECK(c.get_response_4id(1, &observed) == LINCommunication::FrameLookup::LOCK_BUSY); }, 7);
  CHECK(c.take_observe_pending());
  c.enable_self_test(true);
  expect_timeout([&] { c.self_test_init_if_needed_(); }, 8);
  CHECK(!c.self_test_incomplete());
  CHECK(!c.self_test_initialized_);
  c.lin_process();
  CHECK(c.self_test_initialized_);
  expect_timeout([&] { c.self_test_tick_(); }, 9);
  c.lin_process();
  CHECK(!c.self_test_passed());
  for (size_t i = 0; i < c.self_test_count_; ++i)
    CHECK_EQ(c.self_test_stats_[i].missed_windows, 0u);
  c.enable_self_test(false);
  h.on_data(h.calculate_pid_(1), bytes, sizeof(bytes));  // One valid frame.
  linbus_test::now_us += 10'000'000;
  CHECK(c.update_statistics(&snapshot));
  CHECK_EQ(snapshot.lock_timeouts, 9u);
  CHECK_EQ(snapshot.lock_timeouts_total, 9u);
  CHECK(snapshot.error_rate_percent > 66.6f && snapshot.error_rate_percent < 66.7f);
}

TEST(linbus_self_test_observation_gap_does_not_count_as_missed_windows) {
  reset();
  Bus bus;
  bus.set_self_test(true);
  bus.setup();
  bus.loop();
  auto &c = *bus.lin_comm_;
  auto &h = *c.lin_protocol_handler_;
  const auto &response = c.responses_[0];
  const auto observe = [&] {
    h.on_data(h.calculate_pid_(response.id), response.response_data, response.data_length);
    bus.loop();
  };
  observe();
  CHECK_EQ(c.self_test_stats_[0].seen_updates, 1u);
  {
    HeldTableLock lock(c.data_mutex_);
    bus.loop();
  }
  CHECK(c.self_test_stats_[0].interval_unknown);
  bus.loop();  // No new timestamp yet. Keep the gap marked until a new observation arrives.
  linbus_test::now_us += 1'000'000;
  observe();
  CHECK_EQ(c.self_test_stats_[0].seen_updates, 2u);
  CHECK_EQ(c.self_test_stats_[0].missed_windows, 0u);
  CHECK(!c.self_test_stats_[0].interval_unknown);
  linbus_test::now_us += 1'000'000;
  observe();
  CHECK_EQ(c.self_test_stats_[0].missed_windows, 1u);
  CHECK_EQ(c.get_statistics().lock_timeouts_total, 2u);  // Tick and statistics update.
}

TEST(linbus_lock_acquired_after_response_slack_still_writes_nothing) {
  reset();
  Bus bus;
  bus.add_response(0x12, {1, 2}, true);
  bus.setup();
  auto &h = *bus.lin_comm_->lin_protocol_handler_;
  linbus_test::before_take = [] { linbus_test::now_us += 800; };
  header(h, 0x12);
  linbus_test::before_take = {};
  CHECK_EQ(linbus_test::write_count, 0u);
  CHECK(!h.response_send_failed_);
  CHECK_EQ(h.get_statistics().lock_timeouts_total, 1u);
}

TEST(linbus_uart_data_uses_event_time_and_refuses_a_pid_with_trailing_bytes) {
  enum Scenario { FRESH, AGED, TRAILING_BATCH, TRAILING_CHUNK, TRAILING_RING };
  struct EndScript {};
  for (auto scenario : {FRESH, AGED, TRAILING_BATCH, TRAILING_CHUNK, TRAILING_RING}) {
    reset();
    Bus bus;
    bus.set_mode(LIN_MODE_RESPONDER);
    bus.add_response(0x12, {1, 2}, true);
    bus.setup();
    auto &h = *bus.lin_comm_->lin_protocol_handler_;
    std::vector<uint8_t> input(scenario == TRAILING_CHUNK ? 29 : 0, 0xFF);
    input.insert(input.end(), {0, 0x55, h.calculate_pid_(0x12)});
    const size_t notified = input.size();
    if (scenario == TRAILING_BATCH || scenario == TRAILING_CHUNK)
      input.push_back(0);
    linbus_test::buffered_data_len = input.size();
    size_t cursor = 0;
    bool delivered = false;
    linbus_test::queue_receive = [&](void *out, TickType_t) {
      if (delivered)
        throw EndScript{};
      delivered = true;
      *static_cast<uart_event_t *>(out) = {UART_DATA, notified};
      return pdTRUE;
    };
    linbus_test::read = [&](void *out, size_t size) {
      const size_t count = std::min(size, input.size() - cursor);
      memcpy(out, input.data() + cursor, count);
      cursor += count;
      // In TRAILING_RING a byte arrived after the drain took its snapshot.
      linbus_test::buffered_data_len = input.size() - cursor + (scenario == TRAILING_RING ? 1 : 0);
      if (scenario == AGED)
        linbus_test::now_us += 5'000;  // After event dequeue, before PID decode.
      return static_cast<int>(count);
    };
    try {
      linbus_test::task_entry(bus.lin_comm_);
      CHECK(false);
    } catch (const EndScript &) {
    }
    linbus_test::queue_receive = {};
    linbus_test::read = {};
    CHECK_EQ(cursor, input.size());
    CHECK_EQ(linbus_test::write_count, scenario == FRESH ? 1u : 0u);
    CHECK_EQ(h.get_statistics().lock_timeouts_total, scenario == FRESH ? 0u : 1u);
    CHECK(!h.response_send_failed_);
  }
}

TEST(linbus_contended_pid_without_publication_does_not_count_as_response_skip) {
  reset();
  Bus bus;
  bus.add_response(0x12, {1, 2}, true);
  bus.setup();
  auto &c = *bus.lin_comm_;
  auto &h = *c.lin_protocol_handler_;
  {
    HeldTableLock lock(c.data_mutex_);
    header(h, 0x13);
  }
  CHECK_EQ(linbus_test::write_count, 0u);
  CHECK_EQ(h.get_statistics().lock_timeouts_total, 0u);
}

TEST(linbus_observer_retries_timed_out_read_without_fresh_traffic) {
  reset();
  Bus bus;
  bus.set_mode(LIN_MODE_LISTENER);
  LinFrameTrigger trigger(&bus, 0x12);
  bus.register_frame_trigger(&trigger);
  unsigned calls = 0;
  trigger.callback = [&](auto, auto) { ++calls; };
  bus.setup();
  auto &c = *bus.lin_comm_;
  frame(*c.lin_protocol_handler_, 0x12, {0x42});
  {
    HeldTableLock lock(c.data_mutex_);
    bus.dispatch_events_(LinStatistics{});
    CHECK_EQ(calls, 0u);
    CHECK_EQ(trigger.last_update_count_, 0u);
  }
  bus.loop();
  bus.loop();
  CHECK_EQ(calls, 1u);
  CHECK_EQ(c.get_statistics().lock_timeouts_total, 1u);
}

TEST(linbus_setup_table_failures_mark_failed_before_uart_task) {
  for (unsigned failure : {0, 1, 2, 3}) {
    reset();
    Bus bus;
    if (failure == 0) {
      for (uint8_t id = 0; id <= LIN_MAX_ID_RQ_COUNT; ++id)
        bus.add_schedule_item(id, 100);
    } else if (failure == 1) {
      bus.add_schedule_item(1, 100);
    } else if (failure == 2) {
      bus.add_response(1, {0x42}, true);
    } else {
      bus.add_rx_hint(64, 1, 0);
    }
    linbus_test::fail_timed_take = failure == 1 || failure == 2;
    bus.setup();
    CHECK(bus.is_failed());
    CHECK(bus.lin_comm_ == nullptr);
    CHECK_EQ(linbus_test::task_creations, 0u);
    CHECK(!linbus_test::installed);
    const char *reasons[] = {"LIN schedule full", "LIN schedule lock busy", "LIN response lock busy",
                             "LIN RX hint refused"};
    CHECK_EQ(bus.failure_reason, reasons[failure]);
  }
}

TEST(linbus_baud_restore_failure_aborts_header_and_blocks_wrong_baud_responses) {
  reset();
  Bus bus;
  bus.add_schedule_item(0x12, 100);
  bus.add_response(0x12, {1, 2}, true);
  bus.setup();
  auto &c = *bus.lin_comm_;
  auto &h = *c.lin_protocol_handler_;
  linbus_test::refused_baud = linbus_test::baud;
  CHECK(!c.lin_serial_->send_break());
  CHECK_EQ(linbus_test::write_count, 1u);
  h.commander_send();
  CHECK_EQ(linbus_test::write_count, 2u);
  CHECK_EQ(linbus_test::writes[1].bytes[0], 0);
  CHECK_EQ(h.echo_count_, 0u);
  CHECK_EQ(c.get_statistics().commander_send_failures_total, 1u);
  h.on_id(0x12);
  CHECK_EQ(linbus_test::write_count, 2u);
  CHECK_EQ(c.get_statistics().commander_send_failures_total, 2u);
  linbus_test::refused_baud = 0;
  linbus_test::now_us += 100'000;
  h.commander_send();
  CHECK_EQ(linbus_test::write_count, 5u);
  CHECK_EQ(linbus_test::writes[3].bytes[0], 0x55);
  CHECK_EQ(linbus_test::writes[4].bytes[0], h.calculate_pid_(0x12));
}

TEST(linbus_response_warning_tracks_last_result_and_lock_window) {
  reset();
  Bus bus;
  bus.add_response(0x12, {1, 2}, true);
  bus.setup();
  bus.update_response(0x13, {3});
  bus.loop();
  CHECK(bus.warning);
  bus.update_response(0x12, {3});
  bus.loop();
  CHECK(!bus.warning);
  {
    HeldTableLock lock(bus.lin_comm_->data_mutex_);
    bus.update_response(0x12, {4});
  }
  CHECK_EQ(log_count("lock busy"), 1u);
  bus.update_response(0x12, {5});
  bus.loop();
  CHECK(!bus.warning);
  linbus_test::now_us += 10'000'000;
  bus.loop();
  CHECK(bus.warning);
  linbus_test::now_us += 10'000'000;
  bus.loop();
  CHECK(!bus.warning);
}

TEST(linbus_missing_protocol_lock_preserves_pending_faults) {
  reset();
  Bus bus;
  bus.setup();
  auto &h = *bus.lin_comm_->lin_protocol_handler_;
  frame(h, 1, {7});
  h.on_frame_error();
  auto mutex = h.data_mutex_;
  h.data_mutex_ = nullptr;
  uint8_t data[]{0xAA, 0};
  h.on_id(1);
  h.on_data(h.calculate_pid_(1), data, 2);
  h.update_statistics();
  CHECK_EQ(data[0], 0xAA);
  CHECK_EQ(linbus_test::write_count, 0u);
  h.data_mutex_ = mutex;
  CHECK_EQ(h.get_statistics().frames_received_total, 1u);
  CHECK_EQ(h.get_statistics().frame_errors_total, 1u);
  CHECK_EQ(h.get_statistics().checksum_errors_total, 0u);
  LinDiscoveredId received{};
  CHECK(bus.lin_comm_->get_response_4id(1, &received) == LINCommunication::FrameLookup::FOUND);
  CHECK_EQ(received.data_length, 1u);
  CHECK_EQ(received.data[0], 7);
}

TEST(linbus_serial_empty_and_failed_reads_do_not_supply_bytes) {
  reset();
  LinSerial serial(UART_NUM_1, 4, 5, 19200);
  CHECK_EQ(serial.init(), ESP_OK);
  uint8_t byte = 0xAA;
  CHECK(!serial.available());
  CHECK(!serial.read_byte(byte));
  linbus_test::read = [](void *, size_t) { return -1; };
  CHECK(!serial.read_byte(byte));
  CHECK_EQ(byte, 0xAA);
  serial.flush();
  CHECK_EQ(linbus_test::flush_count, 1u);
  linbus_test::read = [](void *out, size_t count) {
    CHECK_EQ(count, 1u);
    *static_cast<uint8_t *>(out) = 0x55;
    return 1;
  };
  CHECK(serial.read_byte(byte));
  CHECK_EQ(byte, 0x55);
  linbus_test::read = {};
}

TEST(linbus_idle_guard_and_echo_fifo_recover) {
  reset();
  Bus bus;
  bus.setup();
  auto &h = *bus.lin_comm_->lin_protocol_handler_;
  h.receive_decode(0x33, 0);
  linbus_test::now_us += 155;
  CHECK(!h.is_bus_idle(0));
  ++linbus_test::now_us;
  CHECK(h.is_bus_idle(0));
  for (unsigned i = 0; i < h.ECHO_FIFO_SIZE; ++i)
    h.echo_push_(0x22);
  h.echo_push_(0x44);
  CHECK_EQ(h.get_statistics().collisions_total, 1u);
  CHECK_EQ(h.echo_count_, 1);
  h.receive_decode(0x44, 0);
  h.on_inter_byte_timeout();
  CHECK_EQ(h.echo_count_, 0);
  CHECK_EQ(h.get_statistics().collisions_total, 1u);
  frame(h, 1, {7});
  CHECK_EQ(h.get_statistics().frames_received_total, 1u);
}

TEST(linbus_event_wait_follows_role_frame_and_earliest_slot) {
  for (auto mode : {LIN_MODE_COMMANDER, LIN_MODE_RESPONDER, LIN_MODE_LISTENER}) {
    reset();
    Bus bus;
    bus.set_mode(mode);
    if (mode == LIN_MODE_COMMANDER) {
      bus.add_schedule_item(1, 2000);
      bus.add_schedule_item(2, 50);
    }
    bus.setup();
    auto &c = *bus.lin_comm_;
    auto &h = *c.lin_protocol_handler_;
    const TickType_t idle_wait = mode == LIN_MODE_COMMANDER ? 47 : portMAX_DELAY;
    if (mode == LIN_MODE_COMMANDER) {
      CHECK_EQ(h.event_wait_ticks(2), 1u);  // never attempted
      CHECK_EQ(h.commander_send(), 1);
      CHECK_EQ(h.event_wait_ticks(2), 2u);  // header echo pending
      h.on_inter_byte_timeout();
      c.schedule_[1].sent_once = true;
      c.schedule_[1].last_send_time_ms = 997;
    }
    CHECK_EQ(h.event_wait_ticks(2), idle_wait);
    h.receive_decode(0, 0);
    CHECK_EQ(h.event_wait_ticks(2), idle_wait);  // waiting for sync, no slot
    h.receive_decode(0x55, 0);
    CHECK_EQ(h.event_wait_ticks(2), idle_wait);  // waiting for PID, no slot
    h.receive_decode(h.calculate_pid_(3), 0);
    CHECK_EQ(h.event_wait_ticks(2), 2u);
    h.on_inter_byte_timeout();
    CHECK_EQ(h.event_wait_ticks(2), idle_wait);
    if (mode == LIN_MODE_COMMANDER) {
      c.schedule_[1].update_interval = 0;  // Leave only the 2000 ms slot.
      CHECK_EQ(h.event_wait_ticks(2), 1000u);
    }
  }
}

TEST(linbus_schedule_preserves_phase_through_late_wakes_and_wrap) {
  reset();
  Bus bus;
  bus.add_schedule_item(1, 50);
  bus.setup();
  auto &c = *bus.lin_comm_;
  auto &h = *c.lin_protocol_handler_;
  const int64_t start_ms = UINT32_MAX - 100;
  for (int cycle = 0; cycle < 30; ++cycle) {
    const int64_t due_ms = start_ms + 50 * cycle;
    if (cycle > 0) {
      linbus_test::now_us = (due_ms - 1) * 1000;
      CHECK_EQ(h.commander_send(), 0);
    }
    linbus_test::now_us = (due_ms + cycle % 3) * 1000;
    CHECK_EQ(h.commander_send(), 1);
    CHECK_EQ(c.schedule_[0].last_send_time_ms, static_cast<uint32_t>(due_ms));
    h.on_inter_byte_timeout();
  }

  int64_t previous_deadline_ms = start_ms + 29 * 50;
  for (const int64_t lateness_ms : {24, 25, 26, 49, 1000}) {
    const int64_t due_ms = previous_deadline_ms + 50;
    const int64_t attempt_ms = due_ms + lateness_ms;
    linbus_test::now_us = attempt_ms * 1000;
    const auto writes_before = linbus_test::write_count;
    CHECK_EQ(h.commander_send(), 1);
    CHECK_EQ(linbus_test::write_count, writes_before + 3);
    const int64_t anchor_ms = lateness_ms < 25 ? due_ms : attempt_ms;
    CHECK_EQ(c.schedule_[0].last_send_time_ms, static_cast<uint32_t>(anchor_ms));
    h.on_inter_byte_timeout();

    const auto next_wait = h.event_wait_ticks(2);
    CHECK(next_wait >= 25);
    CHECK_EQ(next_wait, anchor_ms + 50 - attempt_ms);
    linbus_test::now_us = (anchor_ms + 49) * 1000;
    CHECK_EQ(h.commander_send(), 0);
    CHECK_EQ(linbus_test::write_count, writes_before + 3);
    linbus_test::now_us += 1000;
    CHECK_EQ(h.commander_send(), 1);
    CHECK_EQ(linbus_test::write_count, writes_before + 6);
    h.on_inter_byte_timeout();
    previous_deadline_ms = anchor_ms + 50;
  }
}

TEST(linbus_loop_schedule_change_wakes_blocked_commander) {
  reset();
  Bus bus;
  bus.setup();
  auto &c = *bus.lin_comm_;
  struct EndScript {};
  std::promise<void> blocked;
  std::promise<uart_event_t> queued;
  auto event = queued.get_future();
  linbus_test::queue_send = [&](const void *ptr) {
    queued.set_value(*static_cast<const uart_event_t *>(ptr));
    return pdTRUE;
  };
  unsigned waits = 0;
  linbus_test::queue_receive = [&](void *ptr, TickType_t wait) {
    if (waits++ == 0) {
      CHECK_EQ(wait, 1000u);
      blocked.set_value();
      if (event.wait_for(std::chrono::seconds(1)) != std::future_status::ready)
        throw EndScript{};
      *static_cast<uart_event_t *>(ptr) = event.get();
      return pdTRUE;
    }
    if (waits == 2) {
      CHECK_EQ(wait, 1u);
      CHECK_EQ(linbus_test::write_count, 0u);  // marker itself did not send
      linbus_test::now_us += 1000;
      return 0;
    }
    if (waits == 3) {
      CHECK_EQ(wait, 2u);
      linbus_test::now_us += 1000;
      *static_cast<uart_event_t *>(ptr) = {UART_EVENT_MAX, 0};
      return pdTRUE;
    }
    CHECK_EQ(wait, 1u);  // active marker preserves the elapsed gap
    throw EndScript{};
  };
  std::thread worker([&] {
    try {
      linbus_test::task_entry(&c);
    } catch (const EndScript &) {
    }
  });
  blocked.get_future().wait();
  CHECK(c.commander_add_id_schedule(1, 50) == TableResult::OK);
  worker.join();
  CHECK_EQ(waits, 4u);
  CHECK_EQ(linbus_test::write_count, 3u);
  linbus_test::queue_receive = {};
  linbus_test::queue_send = {};
}

TEST(linbus_known_response_budget_expires_on_timeout) {
  for (bool known : {true, false}) {
    reset();
    Bus bus;
    bus.set_mode(LIN_MODE_LISTENER);
    if (known)
      bus.add_rx_hint(0x12, 8, 1);
    bus.setup();
    auto &h = *bus.lin_comm_->lin_protocol_handler_;
    const uint8_t payload[] = {1, 2, 3, 4, 5, 6, 7, 8};
    for (const bool late : {false, true}) {
      header(h, 0x12);
      linbus_test::now_us += 600;
      h.receive_decode(payload[0], 0);
      linbus_test::now_us += 500;
      h.receive_decode(payload[1], 0);
      linbus_test::now_us += 2000;
      h.on_inter_byte_timeout();
      CHECK_EQ(h.state_, known ? LIN_DECODE_RESPONSE : LIN_DECODE_AWAIT_BREAK);
      if (late)
        linbus_test::now_us += 3500;  // 6.6 ms from the PID, past 6.563 ms at 19200 baud
      else
        linbus_test::now_us += 3400;  // 6.5 ms from the PID, still inside the budget
      if (late)
        h.on_inter_byte_timeout();
      for (size_t i = 2; i < sizeof(payload); ++i)
        h.receive_decode(payload[i], 0);
      h.receive_decode(h.calculate_checksum(0x12, payload, sizeof(payload)), 0);
      CHECK_EQ(h.state_, LIN_DECODE_AWAIT_BREAK);
      const auto stats = h.get_statistics();
      CHECK_EQ(stats.frames_received_total, known ? 1u : 0u);
      CHECK_EQ(stats.checksum_errors_total, known ? unsigned(late) : 1u + unsigned(late));
    }
  }
}

TEST(linbus_late_task_reads_keep_response_bytes_in_the_open_slot) {
  reset();
  Bus bus;
  bus.set_mode(LIN_MODE_RESPONDER);
  bus.add_rx_hint(0x12, 3, 1);
  bus.add_response(0x13, {0xA1}, true);
  bus.setup();
  auto &h = *bus.lin_comm_->lin_protocol_handler_;

  header(h, 0x12);
  linbus_test::now_us += 10'000;  // the task resumes with buffered bytes and no timeout
  const uint8_t payload[] = {0, 0x55, h.calculate_pid_(0x13)};
  for (auto byte : payload)
    h.receive_decode(byte, 0);
  h.receive_decode(h.calculate_checksum(0x12, payload, sizeof(payload)), 0);

  LinDiscoveredId received{};
  CHECK(bus.lin_comm_->get_response_4id(0x12, &received) == LINCommunication::FrameLookup::FOUND);
  CHECK_EQ(received.data_length, sizeof(payload));
  CHECK_BYTES(received.data, payload, sizeof(payload));
  CHECK_EQ(h.get_statistics().frames_received_total, 1u);
  CHECK_EQ(linbus_test::write_count, 0u);  // the payload did not open a second header
}

TEST(linbus_responder_decodes_next_header_after_hinted_silent_slot) {
  reset();
  Bus bus;
  bus.set_mode(LIN_MODE_RESPONDER);
  bus.add_rx_hint(0x12, 8, 1);
  bus.add_response(0x13, {0xA1}, true);
  bus.setup();
  auto &h = *bus.lin_comm_->lin_protocol_handler_;

  header(h, 0x12);
  CHECK_EQ(linbus_test::write_count, 0u);
  linbus_test::now_us += 2000;  // one gap, still within the 8-byte response budget
  h.on_inter_byte_timeout();
  CHECK_EQ(h.state_, LIN_DECODE_AWAIT_BREAK);

  header(h, 0x13);
  CHECK_EQ(h.get_statistics().id_requests_answered_total, 1u);
  CHECK_EQ(linbus_test::write_count, 1u);
  CHECK_EQ(linbus_test::writes[0].bytes[0], 0xA1);
}

TEST(linbus_silent_commander_slot_counts_after_one_gap_with_or_without_hint) {
  for (bool known : {true, false}) {
    reset();
    Bus bus;
    bus.add_schedule_item(0x12, 50);
    if (known)
      bus.add_rx_hint(0x12, 8, 1);
    bus.setup();
    auto &h = *bus.lin_comm_->lin_protocol_handler_;
    CHECK_EQ(h.commander_send(), 0x12);
    header(h, 0x12);
    CHECK_EQ(h.event_wait_ticks(2), 2u);
    CHECK_EQ(h.get_statistics().no_responses_total, 0u);
    linbus_test::now_us += 2000;
    h.on_inter_byte_timeout();
    CHECK_EQ(h.get_statistics().no_responses_total, 1u);
    h.on_inter_byte_timeout();
    CHECK_EQ(h.get_statistics().no_responses_total, 1u);
  }
}

TEST(linbus_l5_data_event_drains_bytes_from_dropped_event) {
  reset();
  Bus bus;
  bus.set_mode(LIN_MODE_LISTENER);
  bus.add_rx_hint(0x12, 2, 1);
  bus.setup();
  auto &h = *bus.lin_comm_->lin_protocol_handler_;
  const uint8_t input[] = {0, 0x55, h.calculate_pid_(0x12), 1, 2, 0x6A};
  struct EndScript {};
  bool delivered = false;
  size_t cursor = 0;
  linbus_test::queue_receive = [&](void *out, TickType_t) {
    if (delivered)
      throw EndScript{};
    delivered = true;
    linbus_test::buffered_data_len = sizeof(input);
    // Only the header's notification survived. Both parts reached the ring.
    *static_cast<uart_event_t *>(out) = {UART_DATA, 3};
    return pdTRUE;
  };
  linbus_test::read = [&](void *out, size_t count) {
    const auto n = std::min(count, linbus_test::buffered_data_len);
    memcpy(out, input + cursor, n);
    cursor += n;
    linbus_test::buffered_data_len -= n;
    return static_cast<int>(n);
  };
  try {
    linbus_test::task_entry(bus.lin_comm_);
  } catch (const EndScript &) {
  }
  linbus_test::queue_receive = {};
  linbus_test::read = {};
  CHECK_EQ(linbus_test::buffered_data_len, 0u);
  CHECK_EQ(h.get_statistics().frames_received_total, 1u);
}

TEST(linbus_l13_full_unknown_slot_preserves_next_in_band_break) {
  reset();
  Bus bus;
  bus.set_mode(LIN_MODE_LISTENER);
  bus.add_rx_hint(0x13, 1, 1);
  bus.setup();
  auto &h = *bus.lin_comm_->lin_protocol_handler_;
  const uint8_t payload[] = {1, 2, 3, 4, 5, 6, 7, 8};
  header(h, 0x12);
  for (auto byte : payload)
    h.receive_decode(byte, 0);
  h.receive_decode(h.calculate_checksum(0x12, payload, sizeof(payload)), 0);
  CHECK_EQ(h.response_byte_count_, sizeof(payload) + 1);
  frame(h, 0x13, {0x42});
  CHECK_EQ(h.get_statistics().frames_received_total, 2u);
}

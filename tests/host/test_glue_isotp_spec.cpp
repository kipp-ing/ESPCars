// S3: acceptance criteria from docs/isotp-spec.md, executed against production glue.
#include "harness.h"
#define USE_SENSOR
#define LOG_UPDATE_INTERVAL(...) ((void) 0)
#define LOG_SENSOR(...) ((void) 0)
#include "transport_runtime.h"

namespace esphome::can_gateway {
#include "transport_observe_drain.inc"
}  // namespace esphome::can_gateway

#include <array>
#include <cstdlib>
#include <new>
#include <vector>

namespace {
bool count_allocations = false;
size_t allocation_count = 0;
size_t allocated_bytes = 0;
}  // namespace
void *operator new(size_t size) {
  if (count_allocations) {
    ++allocation_count;
    allocated_bytes += size;
  }
  if (void *ptr = std::malloc(size ? size : 1))
    return ptr;
  throw std::bad_alloc();
}
void *operator new[](size_t size) { return ::operator new(size); }
void operator delete(void *ptr) noexcept { std::free(ptr); }
void operator delete[](void *ptr) noexcept { std::free(ptr); }
void operator delete(void *ptr, size_t) noexcept { std::free(ptr); }
void operator delete[](void *ptr, size_t) noexcept { std::free(ptr); }

using namespace esphome;
using namespace esphome::isotp;
namespace {
struct PacingProtocol : IsoTpProtocol {
  using IsoTpProtocol::IsoTpProtocol;
  TransportTimer *timer() const { return this->pacing_timer_.get(); }
};

struct Consumer : IsoTpConsumer {
  unsigned errors{0}, messages{0}, sent{0};
  IsoTpError error{IsoTpError::NONE};
  std::array<uint8_t, 430> bytes{};
  uint16_t size{0};
  void on_message(const MessageView &msg) override {
    ++messages;
    size = msg.size;
    CHECK(msg.size <= bytes.size());
    if (msg.size <= bytes.size())
      std::copy(msg.data, msg.data + msg.size, bytes.begin());
  }
  void on_error(IsoTpError value) override {
    ++errors;
    error = value;
  }
  void on_sent() override { ++sent; }
};
void receive(IsoTpProtocol &tp, std::initializer_list<uint8_t> bytes, bool rtr = false) {
  tp.on_frame({0x708, bytes.begin(), static_cast<uint8_t>(bytes.size()), false, rtr});
}
void clear_logs() {
  transport_logs.clear();
  transport_log_levels.clear();
}
size_t logs(char level, const char *text) {
  size_t count = 0;
  for (size_t i = 0; i < transport_logs.size(); ++i)
    count += transport_log_levels[i] == level && transport_logs[i].find(text) != std::string::npos;
  return count;
}
void same_frame(const can_gateway::GatewayPort::Sent &a, const can_gateway::GatewayPort::Sent &b) {
  CHECK_EQ(a.id, b.id);
  CHECK_EQ(a.extended, b.extended);
  CHECK_EQ(a.rtr, b.rtr);
  CHECK_EQ(a.dlc, b.dlc);
  CHECK_BYTES(a.data, b.data, a.dlc);
}
}  // namespace

TEST(isotp_spec_tx_started_tracks_port_acceptance_of_sf_and_ff) {
  transport_now = 0;
  transport_now_us = 0;
  can_gateway::GatewayPort port;
  IsoTpProtocol tp(&port, 0x700, 0x708, false);
  Consumer consumer;
  tp.set_consumer(&consumer);
  tp.setup();
  CHECK(!tp.tx_started());

  const uint8_t payload[8]{};
  for (size_t size : {size_t{3}, sizeof(payload)}) {
    port.accept = false;
    CHECK(tp.send(payload, size));
    CHECK(!tp.tx_started());
    tp.call_loop();
    CHECK(!tp.tx_started());

    const unsigned sent = consumer.sent;
    port.accept = true;
    tp.call_loop();
    CHECK(tp.tx_started());
    if (size == sizeof(payload)) {
      CHECK_EQ(consumer.sent, sent);
      CHECK(!tp.send(payload, size));
      CHECK(tp.tx_started());
      receive(tp, {0x30, 0, 0});
      tp.call_loop();
    }
    CHECK_EQ(consumer.sent, sent + 1);
    CHECK(tp.tx_started());
  }
}

TEST(isotp_spec_due_cfs_wake_after_full_budget_only) {
  for (uint8_t block_size : {0, 8, 24}) {
    transport_now = 0;
    transport_now_us = 0;
    can_gateway::GatewayPort port;
    IsoTpProtocol tp(&port, 0x700, 0x708, false);
    tp.setup();
    const uint8_t payload[6 + 23 * 7]{};
    CHECK(tp.send(payload, sizeof(payload)));
    tp.call_loop();
    receive(tp, {0x30, block_size, 0});
    const auto wakes = transport_loop_wakes;
    tp.call_loop();
    CHECK_EQ(port.sent.size(), 9u);
    CHECK_EQ(transport_loop_wakes, wakes + (block_size == 8 ? 0u : 1u));
    if (block_size == 8)
      continue;

    tp.call_loop();
    CHECK_EQ(port.sent.size(), 17u);
    CHECK_EQ(transport_loop_wakes, wakes + 2);
    port.accept = false;
    tp.call_loop();
    CHECK_EQ(port.sent.size(), 17u);
    CHECK_EQ(transport_loop_wakes, wakes + 2);
    port.accept = true;
    tp.call_loop();
    CHECK_EQ(port.sent.size(), 24u);
    CHECK_EQ(tp.messages_sent(), 1u);
    CHECK_EQ(transport_loop_wakes, wakes + 2);
  }
}

TEST(isotp_spec_stmin_timer_arms_once_per_hold_and_leaves_sending_to_loop) {
  transport_now = 0;
  transport_now_us = 0;
  transport_loop_wakes = 0;
  can_gateway::GatewayPort port;
  port.bit_rate_value = 125000;
  PacingProtocol tp(&port, 0x700, 0x708, false);
  tp.setup();
  CHECK(tp.timer() != nullptr);
  if (tp.timer() == nullptr)
    return;
  auto &timer = *tp.timer();
  constexpr uint32_t hold_us = 2056;  // 1 ms + 132 bit times at 125 kbit/s.
  const uint8_t payload[28]{};        // FF and four CFs.

  tp.call_loop();  // Idle.
  CHECK(!timer.active);
  CHECK(tp.send(payload, sizeof(payload)));
  tp.call_loop();  // WAIT_FC.
  CHECK(!timer.active);
  receive(tp, {0x30, 0, 1});
  port.accept = false;
  tp.call_loop();  // First CF refused.
  CHECK(!timer.active);
  CHECK_EQ(timer.start_once_calls, 0u);
  port.accept = true;
  clear_logs();
  timer.reject_start = true;
  tp.call_loop();  // First CF accepted at 0 us. A failed arm falls back to loop polling.
  CHECK(!timer.active);
  CHECK_EQ(port.sent.size(), 2u);
  tp.call_loop();  // A second arm failure still leaves the transfer on normal loop polling.
  CHECK_EQ(timer.start_once_calls, 2u);
  CHECK_EQ(logs('W', "could not arm STmin wake timer"), 1u);
  timer.reject_start = false;
  transport_now_us = 200;
  tp.call_loop();
  CHECK(timer.active);
  CHECK_EQ(timer.delay_us, hold_us - 200);
  CHECK_EQ(timer.start_once_calls, 3u);

  transport_now = 2;
  transport_now_us = 55;
  tp.call_loop();  // An unrelated wake one microsecond early.
  CHECK_EQ(port.sent.size(), 2u);
  CHECK(timer.active);
  CHECK_EQ(timer.delay_us, hold_us - 200);
  CHECK_EQ(timer.start_once_calls, 3u);

  transport_now_us = 56;
  const auto wakes = transport_loop_wakes;
  timer.expire();
  CHECK_EQ(transport_loop_wakes, wakes + 1);
  CHECK_EQ(port.sent.size(), 2u);
  port.accept = false;
  tp.call_loop();  // A refusal after the hold expires leaves the timer inactive.
  CHECK_EQ(port.sent.size(), 2u);
  CHECK(!timer.active);
  port.accept = true;
  tp.call_loop();
  CHECK_EQ(port.sent.size(), 3u);
  CHECK(timer.active);
  CHECK_EQ(timer.delay_us, hold_us);
  CHECK_EQ(timer.start_once_calls, 4u);
  tp.call_loop();  // An unrelated wake during the second hold.
  CHECK_EQ(timer.start_once_calls, 4u);

  transport_now = 4;
  transport_now_us = 112;
  timer.expire();
  tp.call_loop();  // CF 3 starts a third hold.
  CHECK_EQ(port.sent.size(), 4u);
  CHECK(timer.active);
  CHECK_EQ(timer.delay_us, hold_us);
  CHECK_EQ(timer.start_once_calls, 5u);
  tp.call_loop();
  CHECK_EQ(timer.start_once_calls, 5u);

  transport_now = 6;
  transport_now_us = 168;
  timer.expire();
  tp.call_loop();  // CF 4 completes the transfer.
  CHECK_EQ(port.sent.size(), 5u);
  CHECK_EQ(timer.start_once_calls, 5u);
  CHECK_EQ(tp.messages_sent(), 1u);
  CHECK(!timer.active);

  CHECK(tp.send(payload, sizeof(payload)));
  tp.call_loop();
  receive(tp, {0x30, 1, 1});
  tp.call_loop();  // Block of one CF, immediately back to WAIT_FC.
  CHECK(tp.is_busy());
  CHECK(!timer.active);
  receive(tp, {0x30, 0, 0});
  tp.call_loop();
  CHECK_EQ(tp.messages_sent(), 2u);
  CHECK_EQ(timer.start_once_calls, 5u);
  CHECK(!timer.active);

  transport_now = transport_now_us = 0;
}

TEST(isotp_spec_stmin_timer_create_failure_uses_loop_cadence) {
  transport_now = 0;
  transport_now_us = 0;
  clear_logs();
  can_gateway::GatewayPort port;
  PacingProtocol tp(&port, 0x700, 0x708, false);
  reject_create = true;
  tp.setup();
  reject_create = false;
  CHECK(tp.timer() == nullptr);
  const auto arm_attempts = transport_timer_arm_attempts;
  const uint8_t payload[28]{};
  CHECK(tp.send(payload, sizeof(payload)));
  tp.call_loop();
  receive(tp, {0x30, 0, 1});
  const auto wakes = transport_loop_wakes;
  for (uint32_t tick = 0; tick < 4; ++tick) {
    transport_now = tick * 16;
    tp.call_loop();
    CHECK_EQ(port.sent.size(), tick + 2);
    tp.call_loop();  // A second pass at the same time cannot send the next CF early.
    CHECK_EQ(port.sent.size(), tick + 2);
  }
  CHECK_EQ(tp.messages_sent(), 1u);
  CHECK_EQ(transport_timer_arm_attempts, arm_attempts);
  CHECK_EQ(transport_loop_wakes, wakes);
  CHECK_EQ(logs('W', "could not create STmin wake timer"), 1u);
  CHECK_EQ(logs('W', "could not arm STmin wake timer"), 0u);
}

TEST(isotp_spec_stmin_timer_stops_on_abort) {
  transport_now = 0;
  transport_now_us = 0;
  transport_loop_wakes = 0;
  can_gateway::GatewayPort port;
  PacingProtocol tp(&port, 0x700, 0x708, false);
  tp.setup();
  CHECK(tp.timer() != nullptr);
  if (tp.timer() == nullptr)
    return;
  auto &timer = *tp.timer();
  const uint8_t payload[20]{};
  CHECK(tp.send(payload, sizeof(payload)));
  tp.call_loop();
  receive(tp, {0x30, 0, 1});
  tp.call_loop();
  CHECK(timer.active);

  port.health_value = can_gateway::PortHealth::BUS_OFF;
  tp.call_loop();
  CHECK(!timer.active);
  CHECK(!tp.is_busy());
  CHECK_EQ(tp.transfers_failed(), 1u);
  const auto wakes = transport_loop_wakes;
  timer.expire();
  CHECK_EQ(transport_loop_wakes, wakes);
}

TEST(isotp_spec_send_wakes_only_on_acceptance) {
  transport_now = 0;
  transport_loop_wakes = 0;
  can_gateway::GatewayPort port;
  IsoTpProtocol tp(&port, 0x700, 0x708, false);
  tp.setup();
  const uint8_t payload[]{1};

  tp.call_loop();
  CHECK(!tp.send(nullptr, 1));
  CHECK_EQ(transport_loop_wakes, 0u);
  CHECK(tp.send(payload, sizeof(payload)));
  CHECK_EQ(transport_loop_wakes, 1u);
  CHECK(port.offered.empty());
  CHECK(!tp.send(payload, sizeof(payload)));
  CHECK_EQ(transport_loop_wakes, 1u);

  port.accept = false;
  for (int pass = 0; pass < 3; ++pass)
    tp.call_loop();
  CHECK_EQ(port.offered.size(), 3u);
  CHECK_EQ(transport_loop_wakes, 1u);

  port.accept = true;
  tp.call_loop();
  tp.call_loop();
  CHECK_EQ(port.sent.size(), 1u);
  CHECK_EQ(transport_loop_wakes, 1u);
}

TEST(isotp_spec_send_does_not_wake_when_port_down_or_tx_off) {
  transport_now = 0;
  transport_loop_wakes = 0;
  can_gateway::GatewayPort port;
  IsoTpProtocol tp(&port, 0x700, 0x708, false);
  tp.setup();
  const uint8_t payload[]{1};

  port.health_value = can_gateway::PortHealth::BUS_OFF;
  CHECK(!tp.send(payload, sizeof(payload)));
  CHECK_EQ(transport_loop_wakes, 0u);

  port.health_value = can_gateway::PortHealth::UP;
  port.tx_enabled = false;
  CHECK(!tp.send(payload, sizeof(payload)));
  CHECK_EQ(transport_loop_wakes, 0u);
}

TEST(isotp_spec_cts_wakes_only_when_it_releases_tx) {
  transport_now = 0;
  transport_loop_wakes = 0;
  can_gateway::GatewayPort port;
  IsoTpProtocol tp(&port, 0x700, 0x708, false);
  tp.setup();
  const uint8_t payload[8]{};

  receive(tp, {0x30, 0, 0});
  CHECK_EQ(transport_loop_wakes, 0u);
  CHECK(tp.send(payload, sizeof(payload)));
  tp.call_loop();
  const auto wakes_before_cts = transport_loop_wakes;
  receive(tp, {0x31, 0, 0});
  receive(tp, {0x30, 0});  // Truncated CTS.
  CHECK_EQ(transport_loop_wakes, wakes_before_cts);
  receive(tp, {0x30, 0, 0});
  CHECK_EQ(transport_loop_wakes, wakes_before_cts + 1);
  CHECK_EQ(port.sent.size(), 1u);
  receive(tp, {0x30, 0, 0});
  tp.call_loop();
  tp.call_loop();
  CHECK_EQ(port.sent.size(), 2u);
  CHECK_EQ(transport_loop_wakes, wakes_before_cts + 1);
}

TEST(isotp_spec_refused_receiver_fc_does_not_wake) {
  transport_now = 0;
  transport_loop_wakes = 0;
  can_gateway::GatewayPort port;
  port.accept = false;
  IsoTpProtocol tp(&port, 0x700, 0x708, false);
  tp.setup();

  receive(tp, {0x10, 8, 1, 2, 3, 4, 5, 6});
  CHECK_EQ(port.offered.size(), 1u);
  CHECK_EQ(transport_loop_wakes, 0u);
  for (int pass = 0; pass < 3; ++pass)
    tp.call_loop();
  CHECK_EQ(port.offered.size(), 4u);
  CHECK_EQ(transport_loop_wakes, 0u);
}

TEST(isotp_spec_dump_config_omits_refusal_counter_value) {
  can_gateway::GatewayPort port;
  IsoTpProtocol tp(&port, 0x700, 0x708, false);
  tp.setup();
  CHECK(!tp.send(nullptr, 0));
  CHECK_EQ(tp.sends_refused(), 1u);
  clear_logs();
  tp.dump_config();
  CHECK_EQ(logs('C', "Sends refused"), 0u);
}

TEST(isotp_spec_send_rejections_preserve_copy_and_counters) {
  transport_now = 0;
  can_gateway::GatewayPort port;
  IsoTpProtocol tp(&port, 0x700, 0x708, false);
  tp.set_max_message_size(8);
  Consumer consumer;
  tp.set_consumer(&consumer);
  unsigned errors = 0;
  tp.add_on_error_callback([&](IsoTpError) { ++errors; });
  tp.setup();
  uint8_t data[]{1, 2, 3, 4, 5, 6, 7, 8};
  CHECK(tp.send(data, sizeof(data)));
  data[0] = 99;  // The accepted message belongs to the instance now.
  clear_logs();
  CHECK(!tp.send(data, 1));
  CHECK_EQ(tp.sends_refused(), 1u);
  CHECK_EQ(logs('W', "a transfer is already in flight"), 1u);
  uint32_t refusals = 1;
  for (size_t size : {0u, 9u, 65537u}) {
    clear_logs();
    CHECK(!tp.send(data, size));
    CHECK_EQ(tp.sends_refused(), ++refusals);
    CHECK_EQ(logs('W', "1-8 bytes (max_message_size)"), 1u);
  }
  CHECK(!tp.send(nullptr, 1));
  tp.call_loop();
  const uint8_t ff[]{0x10, 8, 1, 2, 3, 4, 5, 6};
  CHECK_EQ(port.sent.size(), 1u);
  if (!port.sent.empty())
    CHECK_BYTES(port.sent[0].data, ff, 8);
  CHECK_EQ(errors, 0u);
  CHECK_EQ(consumer.errors, 0u);
  CHECK_EQ(tp.transfers_failed(), 0u);
  CHECK_EQ(tp.frames_ignored(), 0u);
  CHECK_EQ(tp.messages_sent(), 0u);
  CHECK_EQ(tp.messages_received(), 0u);
  CHECK_EQ(tp.deliveries_inline(), 0u);
  CHECK_EQ(tp.errors_inline(), 0u);
  CHECK_EQ(consumer.messages, 0u);
  CHECK_EQ(consumer.sent, 0u);
  CHECK_EQ(tp.sends_refused(), 5u);
  receive(tp, {0x30, 0, 0});
  tp.call_loop();
  CHECK_EQ(consumer.sent, 1u);
}

TEST(isotp_spec_wire_bytes_address_padding_and_flags) {
  for (bool ae : {false, true})
    for (bool padded : {false, true})
      for (bool ide : {false, true}) {
        transport_now = 0;
        can_gateway::GatewayPort port;
        const uint32_t tx_id = ide ? 0x18DA0102 : 0x700;
        IsoTpProtocol tp(&port, tx_id, 0x708, ide);
        if (ae) {
          tp.set_address_extension(0x13);
          tp.set_receive_address(0xF1);
        }
        if (padded)
          tp.set_padding(0xCC);
        tp.setup();
        const uint8_t data[]{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
        const auto check = [&](size_t index, std::initializer_list<uint8_t> content) {
          CHECK(port.sent.size() > index);
          if (port.sent.size() <= index)
            return;
          const auto &f = port.sent[index];
          CHECK_EQ(f.id, tx_id);
          CHECK_EQ(f.extended, ide);
          CHECK(!f.rtr);
          CHECK_EQ(f.dlc, padded ? 8u : content.size());
          CHECK_BYTES(f.data, content.begin(), content.size());
          if (padded)
            for (size_t i = content.size(); i < 8; ++i)
              CHECK_EQ(f.data[i], 0xCC);
        };
        CHECK(tp.send(data, 1));
        tp.call_loop();
        if (ae)
          check(0, {0x13, 1, 1});
        else
          check(0, {1, 1});
        // Exact SF capacity, then one above: AE capacities SF/FF/CF = 6/5/6.
        CHECK(tp.send(data, ae ? 6 : 7));
        tp.call_loop();
        if (ae)
          check(1, {0x13, 6, 1, 2, 3, 4, 5, 6});
        else
          check(1, {7, 1, 2, 3, 4, 5, 6, 7});
        CHECK(tp.send(data, sizeof(data)));
        tp.call_loop();
        if (ae) {
          check(2, {0x13, 0x10, 12, 1, 2, 3, 4, 5});
          receive(tp, {0xF1, 0x30, 0, 0});
          tp.call_loop();
          check(3, {0x13, 0x21, 6, 7, 8, 9, 10, 11});
          check(4, {0x13, 0x22, 12});
          receive(tp, {0xF1, 0x10, 8, 1, 2, 3, 4, 5});
          check(5, {0x13, 0x30, 8, 0});
        } else {
          check(2, {0x10, 12, 1, 2, 3, 4, 5, 6});
          receive(tp, {0x30, 0, 0});
          tp.call_loop();
          check(3, {0x21, 7, 8, 9, 10, 11, 12});
          receive(tp, {0x10, 8, 1, 2, 3, 4, 5, 6});
          check(4, {0x30, 8, 0});
        }
      }
}

TEST(isotp_spec_wait_restarts_n_bs_and_remote_overflow_is_deferred) {
  for (bool overflow : {false, true}) {
    transport_now = 0;
    can_gateway::GatewayPort port;
    IsoTpProtocol tp(&port, 0x700, 0x708, false);
    Consumer consumer;
    tp.set_consumer(&consumer);
    unsigned errors = 0;
    const auto expected = overflow ? IsoTpError::OVERFLOW_REMOTE : IsoTpError::TIMEOUT_FC;
    tp.add_on_error_callback([&](IsoTpError e) {
      CHECK_EQ(e, expected);
      ++errors;
    });
    tp.setup();
    uint8_t data[8]{};
    CHECK(tp.send(data, 8));
    tp.call_loop();
    transport_now = 900;
    receive(tp, {0x31, 0, 0});
    transport_now = 1899;
    tp.call_loop();
    CHECK(tp.is_busy());
    CHECK_EQ(errors, 0u);
    if (overflow) {
      const auto wakes_before_overflow = transport_loop_wakes;
      receive(tp, {0x32, 0, 0});
      CHECK_EQ(transport_loop_wakes, wakes_before_overflow);
    }
    CHECK_EQ(errors, 0u);
    CHECK_EQ(consumer.errors, 0u);
    transport_now = 1900;
    tp.call_loop();
    CHECK(!tp.is_busy());
    CHECK_EQ(errors, 1u);
    CHECK_EQ(consumer.errors, 1u);
    CHECK_EQ(consumer.error, expected);
    CHECK_EQ(tp.transfers_failed(), 1u);
    CHECK_EQ(port.sent.size(), 1u);
    tp.call_loop();
    CHECK_EQ(errors, 1u);
  }
}

TEST(isotp_spec_fc_outside_wait_changes_nothing) {
  transport_now = 0;
  can_gateway::GatewayPort port;
  IsoTpProtocol tp(&port, 0x700, 0x708, false);
  Consumer consumer;
  tp.set_consumer(&consumer);
  tp.setup();
  const auto noise = [&]() {
    for (uint8_t status : {0x30, 0x31, 0x32})
      receive(tp, {status, 1, 127});
  };
  noise();  // IDLE
  uint8_t data[24]{};
  CHECK(tp.send(data, 24));
  noise();
  tp.call_loop();  // SEND_FIRST
  CHECK_EQ(port.sent.size(), 1u);
  receive(tp, {0x30, 0, 20});
  tp.call_loop();
  CHECK_EQ(port.sent.size(), 2u);
  noise();  // SEND_CF: must not change pacing, block size, timer or failure.
  transport_now = 19;
  tp.call_loop();
  CHECK_EQ(port.sent.size(), 2u);
  transport_now = 20;
  tp.call_loop();
  CHECK_EQ(port.sent.size(), 3u);
  transport_now = 40;
  tp.call_loop();
  CHECK_EQ(port.sent.size(), 4u);
  CHECK_EQ(consumer.sent, 1u);
  noise();
  tp.call_loop();
  CHECK_EQ(consumer.errors, 0u);
  CHECK_EQ(tp.transfers_failed(), 0u);
  CHECK_EQ(tp.frames_ignored(), 0u);
  CHECK_EQ(tp.messages_received(), 0u);
  CHECK_EQ(tp.messages_sent(), 1u);
}

TEST(isotp_spec_stmin_never_early_and_eight_frame_cap) {
  // ITP-TX-6 (#183, D3): STmin runs in microseconds from CF n's end, held from its accept plus its
  // worst-case wire time, not on loop-start ticks.
  for (unsigned raw = 0; raw <= 255; ++raw) {
    const unsigned expected = raw <= 127 ? raw * 1000 : (raw >= 0xF1 && raw <= 0xF9 ? (raw - 0xF0) * 100 : 127000);
    CHECK_EQ(st_min_to_us(static_cast<uint8_t>(raw)), expected);
  }
  // Worst case with stuffing: 132 bits standard, 157 extended, for 8 data bytes.
  CHECK_EQ(frame_wire_us(false, 8, 125000), 1056u);
  const uint32_t unpadded_fc = frame_wire_us(false, 3, 125000);
  CHECK_EQ(unpadded_fc, 656u);
  CHECK_EQ(frame_wire_us(false, 8, 125000) - unpadded_fc, 400u);
  CHECK_EQ(frame_wire_us(true, 8, 125000), 1256u);
  CHECK_EQ(frame_wire_us(false, 8, 500000), 264u);
  CHECK_EQ(frame_wire_us(false, 8, 1000000), 132u);
  CHECK_EQ(frame_wire_us(false, 0, 125000), 416u);  // 34 + 8 stuff + 10 = 52 bits
  CHECK_EQ(frame_wire_us(false, 8, 0), 0u);
  CHECK_EQ(frame_wire_us(false, 8, 33333), 3961u);  // 3960.04 us rounds up, never down
  // One loop pass whose snapshot reads start_ms while the clock reads now_ms + now_us.
  auto pass_at = [](IsoTpProtocol &tp, uint32_t start_ms, uint32_t now_ms, uint32_t now_us) {
    transport_snapshot = true;
    transport_loop_start = start_ms;
    transport_now = now_ms;
    transport_now_us = now_us;
    tp.call_loop();
  };
  auto pass_at_us = [&](IsoTpProtocol &tp, uint32_t us) { pass_at(tp, us / 1000, us / 1000, us % 1000); };
  // (raw, port rate, CF 1 accepted at ms + us, loop start of that pass). The tick clock let CF 2 go on
  // the pass whose start read STmin ticks (at least 1) after CF 1's: 1 us after CF 1 at 0xF5 (500 us),
  // 999 us early at 0x14 and 0x80, and 15 ms early when CF 1's pass started 15 ms before isotp ran.
  // Timing from the accept alone let CF 2 go before CF 1 had even left the wire at 0xF5 / 125 kbit/s.
  struct Case {
    uint8_t raw;
    uint32_t bit_rate, cf1_ms, cf1_us, cf1_start_ms;
    bool extended;  // a 29-bit CF is 25 bit times longer on the wire
  };
  for (const Case &c : {Case{0xF5, 125000, 0, 999, 0, false}, Case{0xF5, 500000, 0, 999, 0, false},
                        Case{0x14, 125000, 0, 999, 0, false}, Case{0x14, 500000, 0, 999, 0, false},
                        Case{0x80, 125000, 0, 999, 0, false}, Case{0x14, 125000, 15, 0, 0, false},
                        Case{0xF5, 125000, 0, 999, 0, true}}) {
    transport_now = 0;
    transport_now_us = 0;
    can_gateway::GatewayPort port;
    port.bit_rate_value = c.bit_rate;
    IsoTpProtocol tp(&port, 0x700, 0x708, c.extended);
    tp.setup();
    uint8_t data[100]{};
    CHECK(tp.send(data, sizeof(data)));
    pass_at(tp, 0, 0, 0);
    CHECK_EQ(port.sent.size(), 1u);
    receive(tp, {0x30, 0, c.raw});
    pass_at(tp, c.cf1_start_ms, c.cf1_ms, c.cf1_us);
    CHECK_EQ(port.sent.size(), 2u);  // the first CF after CTS is unpaced, the second waits
    const uint32_t st = st_min_to_us(c.raw);
    const uint32_t accepted = c.cf1_ms * 1000 + c.cf1_us;
    const uint32_t tick = c.cf1_start_ms + (st + 999) / 1000;
    // CF 1's latest end if it went straight to the wire, plus STmin.
    const uint32_t due = accepted + frame_wire_us(c.extended, 8, c.bit_rate) + st;
    pass_at(tp, tick, tick, 0);  // the old tick clock sent CF 2 here
    CHECK_EQ(port.sent.size(), 2u);
    pass_at_us(tp, accepted + st);  // STmin from the accept: CF 1 may still be on the wire
    CHECK_EQ(port.sent.size(), 2u);
    pass_at_us(tp, due - 1);
    CHECK_EQ(port.sent.size(), 2u);
    pass_at_us(tp, due);
    CHECK_EQ(port.sent.size(), 3u);
  }
  transport_snapshot = false;
  transport_now_us = 0;
  // STmin 0: no wire hold (the controller's FIFO keeps CFs in order); the eight-frame cap per loop
  // pass is what bounds a CF burst.
  transport_now = 0;
  can_gateway::GatewayPort port;
  port.bit_rate_value = 125000;
  IsoTpProtocol tp(&port, 0x700, 0x708, false);
  tp.setup();
  uint8_t data[100]{};
  CHECK(tp.send(data, sizeof(data)));
  tp.call_loop();
  receive(tp, {0x30, 0, 0});
  tp.call_loop();
  CHECK_EQ(port.sent.size(), 9u);
  tp.call_loop();
  CHECK_EQ(port.sent.size(), 15u);
  CHECK_EQ(tp.messages_sent(), 1u);
}

TEST(isotp_spec_first_cf_after_each_cts_is_unpaced) {
  // ITP-TX-6: the first CF after every CTS leaves at once, also when the FC arrives in the very
  // pass that sent the last CF of the previous block, and in a second transfer on the same instance.
  transport_now = 0;
  transport_now_us = 0;
  can_gateway::GatewayPort port;
  port.bit_rate_value = 125000;
  IsoTpProtocol tp(&port, 0x700, 0x708, false);
  tp.setup();
  uint8_t data[27]{};  // FF 6 + CF 7 + CF 7 | CF 7: two blocks at BS 2
  CHECK(tp.send(data, sizeof(data)));
  tp.call_loop();
  CHECK_EQ(port.sent.size(), 1u);
  receive(tp, {0x30, 2, 0x14});  // BS 2, STmin 20 ms
  tp.call_loop();
  CHECK_EQ(port.sent.size(), 2u);  // CF 1 unpaced, CF 2 held
  transport_now = 30;
  tp.call_loop();
  CHECK_EQ(port.sent.size(), 3u);  // CF 2 ends block 1
  receive(tp, {0x30, 2, 0x14});    // the block-end FC, same clock as CF 2's accept
  tp.call_loop();
  CHECK_EQ(port.sent.size(), 4u);  // CF 3 leaves in that pass
  CHECK_EQ(tp.messages_sent(), 1u);
  // Transfer 2, still at the clock of transfer 1's last CF.
  CHECK(tp.send(data, sizeof(data)));
  tp.call_loop();
  CHECK_EQ(port.sent.size(), 5u);
  receive(tp, {0x30, 2, 0x14});
  tp.call_loop();
  CHECK_EQ(port.sent.size(), 6u);  // its first CF is unpaced too
  if (port.sent.size() == 6u)
    CHECK_EQ(port.sent[5].data[0], 0x21);
}

TEST(isotp_spec_refused_cf_retries_identically_and_stall_deadline) {
  for (bool recover : {false, true}) {
    transport_now = 0;
    can_gateway::GatewayPort port;
    IsoTpProtocol tp(&port, 0x700, 0x708, false);
    tp.set_tx_stall_timeout(100);
    Consumer consumer;
    tp.set_consumer(&consumer);
    unsigned errors = 0;
    tp.add_on_error_callback([&](IsoTpError e) {
      CHECK_EQ(e, IsoTpError::TX_STALLED);
      ++errors;
    });
    tp.setup();
    uint8_t data[24];
    for (unsigned i = 0; i < 24; ++i)
      data[i] = i;
    CHECK(tp.send(data, sizeof(data)));
    tp.call_loop();
    receive(tp, {0x30, 0, 0});
    port.accept = false;
    tp.call_loop();
    CHECK_EQ(port.offered.size(), 2u);
    const auto refused = port.offered.back();
    CHECK_EQ(refused.data[0], 0x21);
    transport_now = 99;
    tp.call_loop();
    same_frame(refused, port.offered.back());
    CHECK_EQ(port.sent.size(), 1u);
    CHECK_EQ(errors, 0u);
    if (recover) {
      port.accept = true;
      tp.call_loop();
      CHECK_EQ(port.sent.size(), 4u);
      if (port.sent.size() > 1)
        same_frame(refused, port.sent[1]);
      CHECK_EQ(consumer.sent, 1u);
      CHECK_EQ(errors, 0u);
    } else {
      const auto calls = port.inject_calls;
      transport_now = 100;
      tp.call_loop();
      CHECK_EQ(port.inject_calls, calls);
      CHECK_EQ(errors, 1u);
      CHECK_EQ(consumer.errors, 1u);
      CHECK_EQ(consumer.error, IsoTpError::TX_STALLED);
      CHECK_EQ(tp.transfers_failed(), 1u);
      CHECK_EQ(consumer.sent, 0u);
      tp.call_loop();
      CHECK_EQ(errors, 1u);
    }
  }
}

TEST(isotp_spec_long_wait_without_refusal_is_not_stalled) {
  transport_now = 0;
  can_gateway::GatewayPort port;
  IsoTpProtocol tp(&port, 0x700, 0x708, false);
  tp.set_tx_stall_timeout(100);
  tp.set_n_bs_timeout(2000);
  tp.setup();
  Consumer consumer;
  tp.set_consumer(&consumer);
  uint8_t data[24]{};
  CHECK(tp.send(data, sizeof(data)));
  tp.call_loop();
  transport_now = 900;
  receive(tp, {0x31, 0, 0});
  transport_now = 2500;
  tp.call_loop();
  CHECK(tp.is_busy());
  receive(tp, {0x30, 0, 0});
  tp.call_loop();
  CHECK_EQ(consumer.sent, 1u);
  CHECK_EQ(consumer.errors, 0u);
  CHECK_EQ(tp.transfers_failed(), 0u);
}

TEST(isotp_spec_overflow_fc_zero_fields_and_inline_cts) {
  transport_now = 0;
  can_gateway::GatewayPort port;
  IsoTpProtocol tp(&port, 0x700, 0x708, false);
  tp.set_max_message_size(8);
  tp.set_block_size(3);
  tp.set_st_min_raw(0xF5);
  tp.setup();
  receive(tp, {0x10, 9, 1, 2, 3, 4, 5, 6});
  CHECK_EQ(port.sent.size(), 1u);
  const uint8_t overflow[]{0x32, 0, 0};
  if (!port.sent.empty()) {
    CHECK_EQ(port.sent[0].dlc, 3);
    CHECK_BYTES(port.sent[0].data, overflow, 3);
  }
  receive(tp, {0x10, 8, 1, 2, 3, 4, 5, 6});
  CHECK_EQ(port.sent.size(), 2u);
  const uint8_t cts[]{0x30, 3, 0xF5};
  if (port.sent.size() > 1)
    CHECK_BYTES(port.sent[1].data, cts, 3);
}

TEST(isotp_spec_malformed_pci_vectors_count_once) {
  for (bool ae : {false, true}) {
    transport_now = 0;
    can_gateway::GatewayPort port;
    IsoTpProtocol tp(&port, 0x700, 0x708, false);
    IsoTpConfig cfg;
    if (ae) {
      tp.set_address_extension(0x13);
      tp.set_receive_address(0xF1);
      cfg.address_extension_len = 1;
      cfg.receive_address = 0xF1;
    }
    Consumer consumer;
    tp.set_consumer(&consumer);
    tp.setup();
    const std::vector<std::vector<uint8_t>> invalid{{},
                                                    {0x40},
                                                    {0},
                                                    {8, 1, 2, 3, 4, 5, 6, 7},
                                                    {1},
                                                    {0x10},
                                                    {0x10, 8, 1, 2, 3, 4},
                                                    {0x10, 6, 1, 2, 3, 4, 5, 6},
                                                    {0x10, 0, 1, 2, 3, 4, 5, 6},
                                                    {0x21},
                                                    {0x30},
                                                    {0x30, 1},
                                                    {0x33, 0, 0}};
    unsigned ignored = 0;
    for (auto bytes : invalid) {
      if (ae)
        bytes.insert(bytes.begin(), 0xF1);
      // AE capacity is 6, so length 7 is also malformed even at full DLC.
      if (ae && bytes.size() > 8)
        bytes.resize(8);
      CHECK_EQ(decode_pci(cfg, bytes.data(), bytes.size()).type, PciType::PCI_TYPE_INVALID);
      tp.on_frame({0x708, bytes.data(), static_cast<uint8_t>(bytes.size()), false, false});
      CHECK_EQ(tp.frames_ignored(), ++ignored);
      CHECK(!tp.receiving());
      CHECK_EQ(consumer.messages, 0u);
      CHECK_EQ(consumer.errors, 0u);
      CHECK_EQ(port.inject_calls, 0u);
    }
  }
}

TEST(isotp_spec_replacement_reports_interrupted_reassembly) {
  for (bool single : {true, false}) {
    transport_now = 0;
    can_gateway::GatewayPort port;
    IsoTpProtocol tp(&port, 0x700, 0x708, false);
    Consumer consumer;
    tp.set_consumer(&consumer);
    unsigned errors = 0;
    unsigned messages = 0;
    tp.add_on_error_callback([&](IsoTpError) { ++errors; });
    tp.add_on_message_callback([&](const MessageView &) {
      CHECK_EQ(errors, 1u);
      ++messages;
    });
    tp.setup();
    receive(tp, {0x10, 9, 1, 2, 3, 4, 5, 6});
    CHECK(tp.receiving());
    if (single) {
      receive(tp, {3, 0x62, 1, 2});
    } else {
      receive(tp, {0x10, 8, 0x62, 1, 2, 3, 4, 5});
      CHECK(tp.receiving());
      CHECK_EQ(port.sent.size(), 2u);
      receive(tp, {0x21, 6, 7});
    }
    CHECK(!tp.receiving());
    CHECK_EQ(consumer.messages, 1u);
    const uint8_t expected[]{0x62, 1, 2, 3, 4, 5, 6, 7};
    CHECK_EQ(consumer.size, single ? 3 : 8);
    CHECK_BYTES(consumer.bytes.data(), expected, consumer.size);
    transport_now = 1000;
    tp.call_loop();
    CHECK_EQ(errors, 1u);
    CHECK_EQ(messages, 1u);
    CHECK_EQ(consumer.errors, 1u);
    CHECK_EQ(consumer.error, IsoTpError::RX_SUPERSEDED);
    CHECK_EQ(tp.transfers_failed(), 1u);
  }
}

TEST(isotp_spec_oversized_replacement_reports_both_failed_receptions) {
  transport_now = 0;
  can_gateway::GatewayPort port;
  IsoTpProtocol tp(&port, 0x700, 0x708, false);
  tp.set_max_message_size(16);
  std::vector<IsoTpError> seen;
  tp.add_on_error_callback([&](IsoTpError e) { seen.push_back(e); });
  tp.setup();
  receive(tp, {0x10, 9, 1, 2, 3, 4, 5, 6});
  CHECK(tp.receiving());
  receive(tp, {0x10, 17, 1, 2, 3, 4, 5, 6});  // one byte over max_message_size
  CHECK(!tp.receiving());
  CHECK(seen.empty());
  tp.call_loop();
  CHECK_EQ(seen.size(), 2u);
  if (seen.size() == 2) {
    CHECK_EQ(seen[0], IsoTpError::RX_SUPERSEDED);
    CHECK_EQ(seen[1], IsoTpError::OVERFLOW_LOCAL);
  }
  CHECK_EQ(tp.transfers_failed(), 2u);
  // A malformed SF (SF_DL 0) mid-transfer is ignored and leaves the reassembly alone.
  receive(tp, {0x10, 9, 1, 2, 3, 4, 5, 6});
  receive(tp, {0x00, 1, 2});
  CHECK(tp.receiving());
  CHECK_EQ(tp.transfers_failed(), 2u);
}

TEST(isotp_spec_wrong_sequence_reports_reason_and_stray_cf_counts) {
  transport_now = 0;
  can_gateway::GatewayPort port;
  IsoTpProtocol tp(&port, 0x700, 0x708, false);
  Consumer consumer;
  tp.set_consumer(&consumer);
  unsigned errors = 0;
  tp.add_on_error_callback([&](IsoTpError e) {
    CHECK_EQ(e, IsoTpError::WRONG_SEQUENCE);
    ++errors;
  });
  tp.setup();
  receive(tp, {0x10, 9, 1, 2, 3, 4, 5, 6});
  receive(tp, {0x22, 7, 8, 9});
  CHECK_EQ(errors, 0u);
  CHECK_EQ(consumer.errors, 1u);
  CHECK_EQ(consumer.error, IsoTpError::WRONG_SEQUENCE);
  CHECK(!tp.receiving());
  CHECK_EQ(tp.transfers_failed(), 1u);
  receive(tp, {0x21, 7, 8, 9});
  CHECK_EQ(tp.frames_ignored(), 1u);
  tp.call_loop();
  CHECK_EQ(errors, 1u);
  CHECK_EQ(consumer.messages, 0u);
}

TEST(isotp_spec_consumer_precedes_automation_and_view_uses_rx_buffer) {
  transport_now = 0;
  can_gateway::GatewayPort port;
  IsoTpProtocol tp(&port, 0x700, 0x708, false);
  Consumer consumer;
  tp.set_consumer(&consumer);
  uint8_t data[]{3, 0x62, 1, 2};
  unsigned calls = 0;
  tp.add_on_message_callback([&](MessageView msg) {
    CHECK_EQ(consumer.messages, 1u);
    CHECK_EQ(tp.messages_received(), 1u);
    CHECK_EQ(msg.size, 3);
    CHECK_BYTES(msg.data, data + 1, 3);
    CHECK(msg.data != data + 1);
    ++calls;
  });
  tp.setup();
  transport_loop_wakes = 0;
  tp.on_frame({0x708, data, 4, false, false});
  CHECK_EQ(consumer.messages, 1u);
  CHECK_EQ(calls, 0u);
  CHECK_EQ(transport_loop_wakes, 1u);
  tp.call_loop();
  CHECK_EQ(calls, 1u);
  CHECK_EQ(tp.messages_received(), 1u);
}

TEST(isotp_spec_late_yaml_message_hook_delivers_inline_and_warns_once) {
  transport_now = 0;
  can_gateway::GatewayPort port;
  IsoTpProtocol tp(&port, 0x700, 0x708, false);
  tp.setup();
  std::vector<uint8_t> seen;
  tp.add_on_message_callback([&](MessageView msg) { seen.push_back(msg.data[0]); });
  clear_logs();
  receive(tp, {1, 42});
  receive(tp, {1, 43});
  CHECK((seen == std::vector<uint8_t>{42, 43}));
  CHECK_EQ(tp.deliveries_inline(), 0u);
  CHECK_EQ(logs('W', "on_message registered after setup"), 1u);
  tp.call_loop();
  CHECK_EQ(seen.size(), 2u);
}

TEST(isotp_spec_yaml_message_and_error_delivery_share_one_order) {
  for (bool overflow : {false, true}) {
    transport_now = 0;
    can_gateway::GatewayPort port;
    IsoTpProtocol tp(&port, 0x700, 0x708, false);
    std::vector<int> seen;
    tp.add_on_message_callback([&](MessageView msg) { seen.push_back(msg.data[0]); });
    tp.add_on_error_callback([&](IsoTpError error) { seen.push_back(-static_cast<int>(error)); });
    tp.setup();
    const int wrong_sequence = -static_cast<int>(IsoTpError::WRONG_SEQUENCE);
    const int superseded = -static_cast<int>(IsoTpError::RX_SUPERSEDED);
    receive(tp, {0x10, 9, 1, 2, 3, 4, 5, 6});
    receive(tp, {0x22, 7, 8, 9});
    receive(tp, {1, 42});
    receive(tp, {0x10, 9, 1, 2, 3, 4, 5, 6});
    receive(tp, {0x10, 9, 1, 2, 3, 4, 5, 6});
    CHECK(seen.empty());
    if (overflow) {
      receive(tp, {1, 43});
      CHECK((seen == std::vector<int>{wrong_sequence, 42}));
    }
    tp.call_loop();
    if (overflow)
      CHECK((seen == std::vector<int>{wrong_sequence, 42, superseded, superseded, 43}));
    else
      CHECK((seen == std::vector<int>{wrong_sequence, 42, superseded}));
  }
}

TEST(isotp_spec_yaml_parked_message_survives_port_down) {
  transport_now = 0;
  can_gateway::GatewayPort port;
  IsoTpProtocol tp(&port, 0x700, 0x708, false);
  std::vector<int> seen;
  tp.add_on_message_callback([&](MessageView msg) { seen.push_back(msg.data[0]); });
  tp.add_on_error_callback([&](IsoTpError error) { seen.push_back(-static_cast<int>(error)); });
  tp.setup();
  tp.call_loop();  // Observe UP before the down edge.
  receive(tp, {1, 42});
  receive(tp, {0x10, 9, 1, 2, 3, 4, 5, 6});
  CHECK(tp.receiving());
  CHECK(seen.empty());
  port.health_value = can_gateway::PortHealth::BUS_OFF;
  tp.call_loop();
  CHECK(!tp.receiving());
  CHECK((seen == std::vector<int>{42, -static_cast<int>(IsoTpError::PORT_DOWN)}));
  tp.call_loop();
  CHECK_EQ(seen.size(), 2u);
}

TEST(isotp_spec_yaml_buffers_swap_during_extended_address_reception) {
  transport_now = 0;
  can_gateway::GatewayPort port;
  IsoTpProtocol tp(&port, 0x700, 0x708, false);
  tp.set_address_extension(0x13);
  tp.set_receive_address(0xF1);
  std::vector<std::vector<uint8_t>> received;
  tp.add_on_message_callback([&](MessageView msg) { received.emplace_back(msg.data, msg.data + msg.size); });
  tp.setup();

  port.subscribers_.push_back(
      {0x708, false, false,
       [](void *ctx, const can_gateway::FrameView &view) { static_cast<IsoTpProtocol *>(ctx)->on_frame(view); }, &tp});
  const auto stage = [&](std::initializer_list<uint8_t> bytes) {
    can_gateway::FrameRecord record{};
    record.can_id = 0x708;
    record.dlc = bytes.size();
    std::copy(bytes.begin(), bytes.end(), record.data);
    CHECK(port.observation_ring.push(record));
  };
  stage({0xF1, 2, 42, 43});
  stage({0xF1, 0x10, 8, 1, 2, 3, 4, 5});
  stage({0xF1, 0x21, 6, 7, 8});
  port.drain_observations_();
  CHECK((received == std::vector<std::vector<uint8_t>>{{42, 43}}));
  CHECK_EQ(tp.deliveries_inline(), 1u);
  // Start writing into the freed buffer before the loop delivers the parked reassembly.
  receive(tp, {0xF1, 0x10, 8, 11, 12, 13, 14, 15});
  tp.call_loop();
  CHECK((received == std::vector<std::vector<uint8_t>>{{42, 43}, {1, 2, 3, 4, 5, 6, 7, 8}}));
  CHECK(tp.receiving());
  receive(tp, {0xF1, 0x21, 16, 17, 18});
  tp.call_loop();
  CHECK((received ==
         std::vector<std::vector<uint8_t>>{{42, 43}, {1, 2, 3, 4, 5, 6, 7, 8}, {11, 12, 13, 14, 15, 16, 17, 18}}));
  CHECK_EQ(tp.deliveries_inline(), 1u);
}

TEST(isotp_spec_yaml_error_overflow_dispatches_oldest_and_preserves_fifo) {
  transport_now = 0;
  can_gateway::GatewayPort port;
  IsoTpProtocol tp(&port, 0x700, 0x708, false);
  tp.set_max_message_size(16);
  std::vector<IsoTpError> errors;
  tp.add_on_error_callback([&](IsoTpError error) { errors.push_back(error); });
  tp.setup();

  receive(tp, {0x10, 9, 1, 2, 3, 4, 5, 6});
  receive(tp, {0x22, 7, 8, 9});
  for (int i = 0; i < 2; i++) {
    receive(tp, {0x10, 9, 1, 2, 3, 4, 5, 6});
    receive(tp, {0x10, 17, 1, 2, 3, 4, 5, 6});
    if (i == 0)
      CHECK(errors.empty());
  }
  CHECK((errors == std::vector<IsoTpError>{IsoTpError::WRONG_SEQUENCE}));
  CHECK_EQ(tp.errors_inline(), 1u);
  port.tx_enabled = false;
  tp.call_loop();
  CHECK((errors == std::vector<IsoTpError>{IsoTpError::WRONG_SEQUENCE, IsoTpError::RX_SUPERSEDED,
                                           IsoTpError::OVERFLOW_LOCAL, IsoTpError::RX_SUPERSEDED,
                                           IsoTpError::OVERFLOW_LOCAL}));
  CHECK_EQ(tp.transfers_failed(), errors.size());
  tp.call_loop();
  CHECK_EQ(errors.size(), 5u);
}

TEST(isotp_spec_rtr_frames_are_ignored) {
  // ITP-RX-9 (#183, D5): a remote frame on rx_id carries no payload, whatever its DLC, so no PCI
  // type acts on it.
  transport_now = 0;
  can_gateway::GatewayPort port;
  IsoTpProtocol tp(&port, 0x700, 0x708, false);
  Consumer consumer;
  tp.set_consumer(&consumer);
  tp.setup();
  receive(tp, {0x10, 9, 1, 2, 3, 4, 5, 6}, true);
  CHECK(!tp.receiving());
  CHECK(port.sent.empty());
  receive(tp, {0x03, 0x62, 1, 2}, true);
  CHECK_EQ(consumer.messages, 0u);
  // An RTR CTS does not release a waiting sender.
  const uint8_t data[20]{};
  CHECK(tp.send(data, sizeof(data)));
  tp.call_loop();
  CHECK_EQ(port.sent.size(), 1u);
  receive(tp, {0x30, 0, 0}, true);
  tp.call_loop();
  CHECK_EQ(port.sent.size(), 1u);
  // An RTR CF does not feed a reassembly that a data FF started.
  receive(tp, {0x10, 9, 1, 2, 3, 4, 5, 6});
  CHECK(tp.receiving());
  CHECK_EQ(port.sent.size(), 2u);
  receive(tp, {0x21, 7, 8, 9}, true);
  CHECK(tp.receiving());
  CHECK_EQ(consumer.messages, 0u);
  // The same frames as data frames still work, and nothing was counted or reported.
  receive(tp, {0x30, 0, 0});
  tp.call_loop();
  CHECK_EQ(port.sent.size(), 4u);
  CHECK_EQ(consumer.sent, 1u);
  receive(tp, {0x21, 7, 8, 9});
  CHECK_EQ(consumer.messages, 1u);
  CHECK_EQ(consumer.size, 9u);
  CHECK_EQ(tp.frames_ignored(), 0u);
  CHECK_EQ(tp.messages_received(), 1u);
  CHECK_EQ(consumer.errors, 0u);
  CHECK_EQ(tp.transfers_failed(), 0u);
}

TEST(isotp_spec_dispatch_filters_id_and_ide) {
  can_gateway::GatewayPort port;
  IsoTpProtocol tp(&port, 0x700, 0x708, false);
  tp.setup();
  // Real gateway dispatcher, not the transport stub's simplified subscriber implementation.
  can_gateway::FrameSubscriber sub{
      0x708, false, false,
      [](void *ctx, const can_gateway::FrameView &v) { static_cast<IsoTpProtocol *>(ctx)->on_frame(v); }, &tp};
  can_gateway::FrameRecord record{};
  record.can_id = 0x708;
  record.extended = true;
  record.dlc = 2;
  record.data[0] = 1;
  record.data[1] = 42;
  can_gateway::dispatch_record(&sub, 1, record);
  CHECK_EQ(tp.messages_received(), 0u);
  record.can_id = 0x709;
  record.extended = false;
  can_gateway::dispatch_record(&sub, 1, record);
  CHECK_EQ(tp.messages_received(), 0u);
  record.can_id = 0x708;
  can_gateway::dispatch_record(&sub, 1, record);
  CHECK_EQ(tp.messages_received(), 1u);
}

TEST(isotp_spec_diagnostics_first_zero_then_changed_only) {
  transport_now = 0;
  can_gateway::GatewayPort port;
  IsoTpProtocol tp(&port, 0x700, 0x708, false);
  tp.set_max_message_size(8);
  tp.add_on_message_callback([](MessageView) {});
  tp.add_on_error_callback([](IsoTpError) {});
  tp.setup();
  sensor::Sensor sent, received, failed, refused, ignored, deliveries_inline, errors_inline;
  IsoTpDiagnostics diag;
  diag.set_parent(&tp);
  diag.set_messages_sent_sensor(&sent);
  diag.set_messages_received_sensor(&received);
  diag.set_transfers_failed_sensor(&failed);
  diag.set_sends_refused_sensor(&refused);
  diag.set_frames_ignored_sensor(&ignored);
  diag.set_deliveries_inline_sensor(&deliveries_inline);
  diag.set_errors_inline_sensor(&errors_inline);
  diag.update();
  diag.update();
  for (auto *s : {&sent, &received, &failed, &refused, &ignored, &deliveries_inline, &errors_inline}) {
    CHECK_EQ(s->samples.size(), 1u);
    if (!s->samples.empty())
      CHECK_EQ(s->samples[0], 0.0f);
  }
  const uint8_t data[]{42};
  CHECK(tp.send(data, 1));
  CHECK(!tp.send(data, 1));
  tp.call_loop();
  receive(tp, {1, 42});
  receive(tp, {0x21, 42});
  receive(tp, {0x10, 9, 1, 2, 3, 4, 5, 6});
  diag.update();
  diag.update();
  for (auto *s : {&sent, &received, &failed, &refused, &ignored}) {
    CHECK_EQ(s->samples.size(), 2u);
    if (!s->samples.empty())
      CHECK_EQ(s->samples.back(), 1.0f);
  }
  clear_logs();
  receive(tp, {1, 42});
  diag.update();
  CHECK_EQ(received.samples.size(), 3u);
  CHECK_EQ(received.samples.back(), 2.0f);
  for (auto *s : {&sent, &failed, &refused, &ignored})
    CHECK_EQ(s->samples.size(), 2u);
  CHECK((deliveries_inline.samples == std::vector<float>{0, 1}));
  CHECK((errors_inline.samples == std::vector<float>{0}));
  // A full error FIFO dispatches the older parked message before an error.
  for (int i = 0; i < 6; i++)
    receive(tp, {0x10, 9, 1, 2, 3, 4, 5, 6});
  diag.update();
  diag.update();
  CHECK((deliveries_inline.samples == std::vector<float>{0, 1, 2}));
  CHECK((errors_inline.samples == std::vector<float>{0, 3}));
  CHECK_EQ(logs('D', "first inline on_message"), 1u);
  CHECK_EQ(logs('D', "first inline on_error"), 1u);
  IsoTpDiagnostics absent;
  absent.set_parent(&tp);
  absent.update();
}

TEST(isotp_spec_transfer_warn_names_instance_and_reason) {
  transport_now = 0;
  can_gateway::GatewayPort port;
  IsoTpProtocol tp(&port, 0x700, 0x708, false);
  tp.set_log_name("synthetic_transport");
  tp.setup();
  clear_logs();
  receive(tp, {0x10, 9, 1, 2, 3, 4, 5, 6});
  receive(tp, {0x22, 7, 8, 9});
  CHECK_EQ(logs('W', "synthetic_transport: transfer failed: wrong sequence number"), 1u);
}

TEST(isotp_spec_yaml_message_buffer_allocates_only_in_setup) {
  transport_now = 0;
  can_gateway::GatewayPort port;
  IsoTpProtocol tp(&port, 0x700, 0x708, false);
  tp.set_max_message_size(430);
  unsigned calls = 0;
  tp.add_on_message_callback([&](MessageView) { ++calls; });
  tp.add_on_error_callback([](IsoTpError) {});
  transport_capture_logs = false;
  allocation_count = allocated_bytes = 0;
  count_allocations = true;
  tp.setup();
  count_allocations = false;
  CHECK_EQ(allocation_count, 4u);  // Three buffers and the stub timer.
  CHECK_EQ(allocated_bytes, 1290u + sizeof(TransportTimer));
  allocation_count = 0;
  count_allocations = true;
  receive(tp, {1, 42});
  receive(tp, {1, 43});
  tp.call_loop();
  count_allocations = false;
  transport_capture_logs = true;
  CHECK_EQ(allocation_count, 0u);
  CHECK_EQ(calls, 2u);
}

TEST(isotp_spec_buffers_allocate_once_and_430_byte_paths_allocate_nothing) {
  transport_now = 0;
  can_gateway::GatewayPort port;
  port.sent.reserve(128);
  port.offered.reserve(128);
  IsoTpProtocol tp(&port, 0x700, 0x708, false);
  tp.set_max_message_size(430);
  Consumer consumer;
  tp.set_consumer(&consumer);
  transport_capture_logs = false;  // Host log recording is not production allocation.
  allocation_count = allocated_bytes = 0;
  count_allocations = true;
  tp.setup();
  count_allocations = false;
  CHECK_EQ(allocation_count, 3u);  // Two buffers and the stub timer.
  CHECK_EQ(allocated_bytes, 860u + sizeof(TransportTimer));
  std::array<uint8_t, 430> payload;
  for (unsigned i = 0; i < payload.size(); ++i)
    payload[i] = i * 11 + 5;
  allocation_count = allocated_bytes = 0;
  count_allocations = true;
  const bool accepted = tp.send(payload.data(), payload.size());
  tp.call_loop();
  receive(tp, {0x30, 0, 0});
  for (unsigned i = 0; i < 9; ++i)
    tp.call_loop();
  const uint8_t ff[]{0x11, 0xAE, payload[0], payload[1], payload[2], payload[3], payload[4], payload[5]};
  tp.on_frame({0x708, ff, 8, false, false});
  size_t offset = 6;
  unsigned sn = 1;
  while (offset < payload.size()) {
    uint8_t cf[8]{static_cast<uint8_t>(0x20 | (sn++ & 15))};
    const size_t n = std::min(size_t(7), payload.size() - offset);
    std::copy_n(payload.data() + offset, n, cf + 1);
    offset += n;
    tp.on_frame({0x708, cf, static_cast<uint8_t>(n + 1), false, false});
    tp.call_loop();
  }
  count_allocations = false;
  CHECK(accepted);
  CHECK_EQ(allocation_count, 0u);
  CHECK_EQ(allocated_bytes, 0u);
  CHECK_EQ(consumer.sent, 1u);
  CHECK_EQ(consumer.messages, 1u);
  CHECK_EQ(consumer.size, 430);
  CHECK_BYTES(consumer.bytes.data(), payload.data(), payload.size());
  // Production SendAction creates the lambda's vector on each play; setup is outside the measurement.
  SendAction<> action;
  action.set_parent(&tp);
  action.set_data_template([]() { return std::vector<uint8_t>{42}; });
  for (unsigned i = 0; i < 2; ++i) {
    allocation_count = 0;
    count_allocations = true;
    action.play();
    tp.call_loop();
    count_allocations = false;
    CHECK_EQ(allocation_count, 1u);
  }
  transport_capture_logs = true;
}

TEST(isotp_spec_foreign_frames_count_and_timeout_reason) {
  transport_now = 0;
  can_gateway::GatewayPort port;
  IsoTpProtocol tp(&port, 0x700, 0x708, false);
  tp.set_address_extension(0x13);
  tp.set_receive_address(0xF1);
  Consumer consumer;
  tp.set_consumer(&consumer);
  tp.setup();
  receive(tp, {0x14, 1, 42});
  receive(tp, {0x14, 0x10, 8, 1, 2, 3, 4, 5});
  CHECK_EQ(tp.frames_ignored(), 2u);
  CHECK_EQ(port.inject_calls, 0u);
  receive(tp, {0xF1, 0x10, 8, 1, 2, 3, 4, 5});
  transport_now = 900;
  receive(tp, {0x14, 0x21, 6, 7, 8});
  receive(tp, {0x14, 0x30, 0, 0});
  CHECK_EQ(tp.frames_ignored(), 4u);
  CHECK_EQ(consumer.messages, 0u);
  transport_now = 999;
  tp.call_loop();
  CHECK(tp.receiving());
  transport_now = 1000;
  tp.call_loop();
  CHECK(!tp.receiving());
  CHECK_EQ(consumer.errors, 1u);
  CHECK_EQ(consumer.error, IsoTpError::TIMEOUT_CF);
}

TEST(isotp_spec_n_cr_boundary_and_wrap_reports_once) {
  for (uint32_t start : {0u, 0xFFFFFFF0u}) {
    transport_now = start;
    can_gateway::GatewayPort port;
    IsoTpProtocol tp(&port, 0x700, 0x708, false);
    Consumer consumer;
    tp.set_consumer(&consumer);
    unsigned errors = 0;
    tp.add_on_error_callback([&](IsoTpError e) {
      CHECK_EQ(e, IsoTpError::TIMEOUT_CF);
      ++errors;
    });
    tp.setup();
    receive(tp, {0x10, 24, 1, 2, 3, 4, 5, 6});
    transport_now = start + 500;
    receive(tp, {0x21, 7, 8, 9});  // Partial CF restarts N_Cr.
    transport_now = start + 1499;
    tp.call_loop();
    CHECK(tp.receiving());
    CHECK_EQ(errors, 0u);
    transport_now = start + 1500;
    tp.call_loop();
    CHECK(!tp.receiving());
    CHECK_EQ(errors, 1u);
    CHECK_EQ(consumer.error, IsoTpError::TIMEOUT_CF);
    tp.call_loop();
    CHECK_EQ(consumer.errors, 1u);
    CHECK_EQ(tp.transfers_failed(), 1u);
  }
}

TEST(isotp_spec_down_frames_leave_machines_counters_and_port_untouched) {
  for (auto health : {can_gateway::PortHealth::BUS_OFF, can_gateway::PortHealth::NOT_RUNNING})
    for (bool enabled : {false, true}) {
      transport_now = 0;
      can_gateway::GatewayPort port;
      IsoTpProtocol tp(&port, 0x700, 0x708, false);
      tp.setup();
      Consumer consumer;
      tp.set_consumer(&consumer);
      port.health_value = health;
      port.tx_enabled = enabled;
      receive(tp, {3, 0x62, 1, 2});
      receive(tp, {0x10, 9, 1, 2, 3, 4, 5, 6});
      receive(tp, {0x21, 7, 8, 9});
      receive(tp, {0x32, 0, 0});
      CHECK(!tp.receiving());
      CHECK(!tp.is_busy());
      CHECK_EQ(port.inject_calls, 0u);
      CHECK_EQ(consumer.messages, 0u);
      CHECK_EQ(consumer.errors, 0u);
      CHECK_EQ(tp.frames_ignored(), 0u);
      CHECK_EQ(tp.transfers_failed(), 0u);
      CHECK_EQ(tp.messages_received(), 0u);
      CHECK_EQ(tp.messages_sent(), 0u);
    }

  // Exercise an FC with a sender actually waiting for it. No down loop pass observes
  // the edge, so health recovery cannot hide a leaked FC by aborting the sender.
  for (auto health : {can_gateway::PortHealth::BUS_OFF, can_gateway::PortHealth::NOT_RUNNING}) {
    transport_now = 0;
    can_gateway::GatewayPort port;
    IsoTpProtocol tp(&port, 0x700, 0x708, false);
    Consumer consumer;
    tp.set_consumer(&consumer);
    tp.setup();
    const uint8_t data[9]{};
    CHECK(tp.send(data, sizeof(data)));
    tp.call_loop();
    CHECK_EQ(port.sent.size(), 1u);
    CHECK(tp.is_busy());
    port.health_value = health;
    receive(tp, {0x32, 0, 0});
    CHECK_EQ(consumer.errors, 0u);
    CHECK_EQ(tp.transfers_failed(), 0u);
    port.health_value = can_gateway::PortHealth::UP;
    tp.call_loop();
    CHECK(tp.is_busy());
    CHECK_EQ(port.sent.size(), 1u);
    CHECK_EQ(consumer.errors, 0u);
    CHECK_EQ(tp.transfers_failed(), 0u);
    receive(tp, {0x30, 0, 0});
    tp.call_loop();
    CHECK_EQ(consumer.sent, 1u);
    CHECK_EQ(consumer.errors, 0u);
    CHECK_EQ(port.sent.size(), 2u);
  }
}

TEST(isotp_spec_switch_off_fc_cannot_release_waiting_sender) {
  transport_now = 0;
  can_gateway::GatewayPort port;
  IsoTpProtocol tp(&port, 0x700, 0x708, false);
  tp.setup();
  uint8_t data[8]{};
  CHECK(tp.send(data, 8));
  tp.call_loop();
  port.tx_enabled = false;
  const auto wakes_before_cts = transport_loop_wakes;
  receive(tp, {0x30, 0, 0});
  CHECK_EQ(transport_loop_wakes, wakes_before_cts);
  port.tx_enabled = true;
  tp.call_loop();
  CHECK_EQ(port.sent.size(), 1u);
  CHECK(tp.is_busy());
  CHECK_EQ(tp.frames_ignored(), 0u);
  receive(tp, {0x30, 0, 0});
  tp.call_loop();
  CHECK_EQ(port.sent.size(), 2u);
  CHECK_EQ(tp.messages_sent(), 1u);
}

TEST(isotp_spec_down_edge_parks_both_before_callbacks_as_is) {
  // D2, kept and documented (#184): a behavior change must invert this assertion, do not delete
  for (bool switched : {false, true}) {
    transport_now = 0;
    can_gateway::GatewayPort port;
    IsoTpProtocol tp(&port, 0x700, 0x708, false);
    tp.setup();
    Consumer consumer;
    tp.set_consumer(&consumer);
    uint8_t data[8]{};
    CHECK(tp.send(data, 8));
    tp.call_loop();
    port.accept = false;
    receive(tp, {0x10, 9, 1, 2, 3, 4, 5, 6});
    CHECK(tp.is_busy());
    CHECK(tp.receiving());
    unsigned errors = 0;
    tp.add_on_error_callback([&](IsoTpError e) {
      CHECK_EQ(e, IsoTpError::PORT_DOWN);
      CHECK(!tp.is_busy());
      CHECK(!tp.receiving());
      ++errors;
    });
    if (switched)
      port.tx_enabled = false;
    else
      port.health_value = can_gateway::PortHealth::BUS_OFF;
    const auto calls = port.inject_calls;
    tp.call_loop();
    tp.call_loop();
    CHECK_EQ(errors, 2u);
    CHECK_EQ(consumer.errors, 2u);
    CHECK_EQ(consumer.error, IsoTpError::PORT_DOWN);
    CHECK_EQ(tp.transfers_failed(), 2u);
    CHECK_EQ(port.inject_calls, calls);
    port.accept = true;
    port.tx_enabled = true;
    port.health_value = can_gateway::PortHealth::UP;
    tp.call_loop();
    CHECK_EQ(port.inject_calls, calls);
    CHECK_EQ(errors, 2u);
  }
}

// ITP-HLT-4: a burst of refusals before one loop() is delivered in that pass, on both delivery paths.
TEST(isotp_spec_port_down_refusal_burst) {
  transport_now = 0;
  can_gateway::GatewayPort port;
  IsoTpProtocol tp(&port, 0x700, 0x708, false);
  Consumer consumer;
  tp.set_consumer(&consumer);
  unsigned errors = 0;
  tp.add_on_error_callback([&](IsoTpError e) {
    CHECK_EQ(e, IsoTpError::PORT_DOWN);
    ++errors;
  });
  tp.setup();
  port.health_value = can_gateway::PortHealth::NOT_RUNNING;
  const uint8_t data[]{1};
  for (unsigned i = 0; i < 5; ++i)
    CHECK(!tp.send(data, sizeof(data)));
  CHECK_EQ(errors, 0u);
  CHECK_EQ(consumer.errors, 0u);
  CHECK_EQ(tp.transfers_failed(), 0u);
  CHECK_EQ(tp.sends_refused(), 5u);
  tp.call_loop();
  CHECK_EQ(errors, 5u);
  CHECK_EQ(consumer.errors, 5u);
  CHECK_EQ(consumer.error, IsoTpError::PORT_DOWN);
  tp.call_loop();
  CHECK_EQ(errors, 5u);
  CHECK_EQ(consumer.errors, 5u);
  CHECK_EQ(port.inject_calls, 0u);
}

TEST(isotp_spec_eighth_frame_completion_same_pass) {
  // D11: the frame budget limits sends, not completion delivery.
  transport_now = 0;
  can_gateway::GatewayPort port;
  IsoTpProtocol tp(&port, 0x700, 0x708, false);
  Consumer consumer;
  tp.set_consumer(&consumer);
  tp.setup();
  const uint8_t data[62]{};
  CHECK(tp.send(data, sizeof(data)));
  tp.call_loop();
  CHECK_EQ(port.sent.size(), 1u);
  receive(tp, {0x30, 0, 0});
  tp.call_loop();
  CHECK_EQ(port.sent.size(), 9u);
  CHECK_EQ(consumer.sent, 1u);
  CHECK_EQ(tp.messages_sent(), 1u);
  CHECK(!tp.is_busy());
  tp.call_loop();
  CHECK_EQ(consumer.sent, 1u);
  CHECK_EQ(tp.messages_sent(), 1u);
  tp.call_loop();
  CHECK_EQ(consumer.sent, 1u);
  CHECK_EQ(tp.messages_sent(), 1u);
  CHECK_EQ(consumer.errors, 0u);
  CHECK_EQ(port.sent.size(), 9u);
}

TEST(isotp_spec_eighth_frame_completion_callback_resend_obeys_budget) {
  transport_now = 0;
  can_gateway::GatewayPort port;
  IsoTpProtocol tp(&port, 0x700, 0x708, false);
  struct Resender : Consumer {
    IsoTpProtocol *protocol{nullptr};
    void on_sent() override {
      Consumer::on_sent();
      CHECK(!protocol->is_busy());
      if (sent == 1) {
        const uint8_t next[]{0x3E, 0};
        CHECK(protocol->send(next, sizeof(next)));
      }
    }
  } consumer;
  consumer.protocol = &tp;
  tp.set_consumer(&consumer);
  tp.setup();
  const uint8_t data[62]{};
  CHECK(tp.send(data, sizeof(data)));
  tp.call_loop();
  receive(tp, {0x30, 0, 0});
  tp.call_loop();
  CHECK_EQ(consumer.sent, 1u);
  CHECK_EQ(tp.messages_sent(), 1u);
  CHECK(tp.is_busy());
  CHECK_EQ(port.offered.size(), 9u);  // FF + eight CFs; no offer of the callback's SF yet.
  tp.call_loop();
  CHECK_EQ(consumer.sent, 2u);
  CHECK_EQ(tp.messages_sent(), 2u);
  CHECK(!tp.is_busy());
  CHECK_EQ(port.sent.size(), 10u);
  CHECK_EQ(consumer.errors, 0u);
}

TEST(isotp_spec_zero_n_bs_below_config_floor_fails_in_ff_pass) {
  // #183 D8: ITP-V14 rejects 0 ms at config time; this pins what a C++ caller that sets 0 still gets.
  transport_now = 0;
  can_gateway::GatewayPort port;
  IsoTpProtocol tp(&port, 0x700, 0x708, false);
  tp.set_n_bs_timeout(0);
  Consumer consumer;
  tp.set_consumer(&consumer);
  tp.setup();
  const uint8_t data[20]{};
  CHECK(tp.send(data, sizeof(data)));
  tp.call_loop();
  CHECK_EQ(port.sent.size(), 1u);
  CHECK_EQ(consumer.errors, 1u);
  CHECK_EQ(consumer.error, IsoTpError::TIMEOUT_FC);
  CHECK_EQ(tp.transfers_failed(), 1u);
  CHECK(!tp.is_busy());
  tp.call_loop();
  CHECK_EQ(consumer.errors, 1u);
}

TEST(isotp_spec_zero_stall_below_config_floor_fails_after_refusal) {
  // #183 D8: ITP-V14 rejects 0 ms at config time; this pins what a C++ caller that sets 0 still gets.
  for (bool refuse : {false, true}) {
    transport_now = 0;
    can_gateway::GatewayPort port;
    IsoTpProtocol tp(&port, 0x700, 0x708, false);
    tp.set_tx_stall_timeout(0);
    Consumer consumer;
    tp.set_consumer(&consumer);
    tp.setup();
    const uint8_t data[20]{};
    CHECK(tp.send(data, sizeof(data)));
    port.accept = !refuse;
    tp.call_loop();
    CHECK_EQ(port.offered.size(), 1u);
    CHECK_EQ(consumer.errors, 0u);
    port.accept = true;
    // Same clock tick: the next poll after a refusal already reaches the deadline.
    tp.call_loop();
    if (refuse) {
      CHECK_EQ(consumer.errors, 1u);
      CHECK_EQ(consumer.error, IsoTpError::TX_STALLED);
      CHECK_EQ(port.offered.size(), 1u);
      CHECK(port.sent.empty());
    } else {
      receive(tp, {0x30, 0, 0});
      tp.call_loop();
      CHECK_EQ(consumer.sent, 1u);
      CHECK_EQ(consumer.errors, 0u);
      CHECK_EQ(port.sent.size(), 3u);
    }
    tp.call_loop();
    CHECK_EQ(consumer.errors, refuse ? 1u : 0u);
    CHECK_EQ(tp.transfers_failed(), refuse ? 1u : 0u);
    CHECK_EQ(tp.messages_sent(), refuse ? 0u : 1u);
  }
}

TEST(isotp_spec_zero_n_cr_below_config_floor_needs_all_cfs_before_loop) {
  // #183 D8: ITP-V14 rejects 0 ms at config time; this pins what a C++ caller that sets 0 still gets.
  transport_now = 0;
  can_gateway::GatewayPort port;
  IsoTpProtocol tp(&port, 0x700, 0x708, false);
  tp.set_n_cr_timeout(0);
  Consumer consumer;
  tp.set_consumer(&consumer);
  tp.setup();
  receive(tp, {0x10, 9, 1, 2, 3, 4, 5, 6});
  receive(tp, {0x21, 7, 8, 9});
  tp.call_loop();
  CHECK_EQ(consumer.messages, 1u);
  CHECK_EQ(consumer.errors, 0u);
  receive(tp, {0x10, 9, 1, 2, 3, 4, 5, 6});
  tp.call_loop();
  CHECK_EQ(consumer.errors, 1u);
  CHECK_EQ(consumer.error, IsoTpError::TIMEOUT_CF);
  receive(tp, {0x21, 7, 8, 9});
  tp.call_loop();
  CHECK_EQ(consumer.messages, 1u);
  CHECK_EQ(consumer.errors, 1u);
  CHECK_EQ(tp.transfers_failed(), 1u);
}

TEST(isotp_spec_parked_outcome_aborted_at_down_edge) {
  // D12: park DONE by driving the TX machine directly, since the normal loop reports
  // completion in the pass that accepts the eighth CF. An overflow FC parks FAILED.
  struct Protocol : IsoTpProtocol {
    using IsoTpProtocol::IsoTpProtocol;
    using IsoTpProtocol::tx_;
  };
  for (auto down :
       {can_gateway::PortHealth::BUS_OFF, can_gateway::PortHealth::NOT_RUNNING, can_gateway::PortHealth::TX_OFF})
    for (bool overflow : {false, true}) {
      transport_now = 0;
      can_gateway::GatewayPort port;
      Protocol tp(&port, 0x700, 0x708, false);
      Consumer consumer;
      tp.set_consumer(&consumer);
      unsigned errors = 0;
      tp.add_on_error_callback([&](IsoTpError e) {
        CHECK_EQ(e, IsoTpError::PORT_DOWN);
        CHECK(!tp.is_busy());
        ++errors;
      });
      tp.setup();
      const uint8_t data[62]{};
      CHECK(tp.send(data, sizeof(data)));
      tp.call_loop();
      if (overflow) {
        receive(tp, {0x32, 0, 0});
      } else {
        receive(tp, {0x30, 0, 0});
        IsoTpConfig cfg;
        Frame frame{};
        for (unsigned i = 0; i < 8; ++i) {
          CHECK_EQ(tp.tx_.poll(cfg, 0, 0, &frame), TxAction::TX_ACTION_SEND_FRAME);
          CHECK(port.inject(0x700, false, false, frame.data, frame.dlc));
          tp.tx_.confirm_sent(cfg, 0, 0);
        }
      }
      const auto frames = port.sent.size();
      CHECK_EQ(frames, overflow ? 1u : 9u);
      CHECK(tp.is_busy());
      if (down == can_gateway::PortHealth::TX_OFF)
        port.tx_enabled = false;
      else
        port.health_value = down;
      for (unsigned i = 0; i < 5; ++i) {
        tp.call_loop();
        CHECK(!tp.is_busy());
        CHECK_EQ(consumer.sent, 0u);
        CHECK_EQ(consumer.errors, 1u);
        CHECK_EQ(consumer.error, IsoTpError::PORT_DOWN);
        CHECK_EQ(errors, 1u);
        CHECK_EQ(tp.transfers_failed(), 1u);
        CHECK_EQ(tp.messages_sent(), 0u);
        CHECK_EQ(port.sent.size(), frames);
      }
      port.health_value = can_gateway::PortHealth::UP;
      port.tx_enabled = true;
      // A fresh request is accepted before the recovery pass, with no replay of the parked outcome.
      clear_logs();
      CHECK(tp.send(data, 2));
      CHECK_EQ(logs('W', "already in flight"), 0u);
      tp.call_loop();
      CHECK_EQ(consumer.sent, 1u);
      CHECK_EQ(tp.messages_sent(), 1u);
      CHECK_EQ(consumer.errors, 1u);
      CHECK_EQ(errors, 1u);
      CHECK_EQ(tp.transfers_failed(), 1u);
      CHECK_EQ(port.sent.size(), frames + 1);
      const uint8_t sf[]{2, 0, 0};
      if (port.sent.size() > frames)
        CHECK_BYTES(port.sent[frames].data, sf, sizeof(sf));
      tp.call_loop();
      CHECK_EQ(consumer.sent, 1u);
      CHECK_EQ(consumer.errors, 1u);
      CHECK_EQ(errors, 1u);
      CHECK_EQ(port.sent.size(), frames + 1);
    }
}

TEST(isotp_spec_stale_pending_recovery_callback_offers_new_frame) {
  // D13: a callback can begin after the loop-start snapshot, for both SF and FF.
  for (size_t size : {2u, 8u})
    for (bool stale : {false, true}) {
      transport_now = 0;
      transport_snapshot = true;
      const auto pass = [](IsoTpProtocol &tp) {
        transport_loop_start = transport_now;
        tp.call_loop();
      };
      can_gateway::GatewayPort port;
      IsoTpProtocol tp(&port, 0x700, 0x708, false);
      Consumer consumer;
      tp.set_consumer(&consumer);
      tp.setup();
      const uint8_t data[]{0x3E, 0, 1, 2, 3, 4, 5, 6};
      std::vector<IsoTpError> errors;
      bool retry = true;
      bool tick = false;
      tp.add_on_error_callback([&](IsoTpError e) {
        errors.push_back(e);
        if (!retry)
          return;
        if (tick)
          ++transport_now;
        const bool accepted = tp.send(data, size);
        CHECK_EQ(accepted, port.health_value == can_gateway::PortHealth::UP);
      });
      if (stale) {
        CHECK(tp.send(data, size));
        port.accept = false;
        pass(tp);
        CHECK_EQ(port.offered.size(), 1u);
      }
      port.health_value = can_gateway::PortHealth::BUS_OFF;
      transport_now = 10;
      pass(tp);
      if (!stale)
        CHECK(!tp.send(data, size));
      CHECK_EQ(errors.size(), stale ? 1u : 0u);
      if (stale)
        CHECK_EQ(errors[0], IsoTpError::PORT_DOWN);
      port.accept = true;
      port.health_value = can_gateway::PortHealth::UP;
      tick = true;
      transport_now = 20;
      pass(tp);
      CHECK_EQ(port.offered.size(), stale ? 2u : 1u);
      CHECK_EQ(port.sent.size(), 1u);
      CHECK_EQ(consumer.sent, size == 2 ? 1u : 0u);
      CHECK_EQ(errors.size(), stale ? 2u : 1u);
      for (auto error : errors)
        CHECK_EQ(error, IsoTpError::PORT_DOWN);
      CHECK_EQ(consumer.errors, stale ? 2u : 1u);
      CHECK_EQ(consumer.error, IsoTpError::PORT_DOWN);
      CHECK_EQ(tp.transfers_failed(), stale ? 1u : 0u);
      CHECK_EQ(tp.sends_refused(), 1u);
      if (!port.sent.empty()) {
        if (size == 2) {
          const uint8_t sf[]{2, 0x3E, 0};
          CHECK_BYTES(port.sent[0].data, sf, sizeof(sf));
        } else {
          const uint8_t ff[]{0x10, 8, 0x3E, 0, 1, 2, 3, 4};
          CHECK_BYTES(port.sent[0].data, ff, sizeof(ff));
          receive(tp, {0x30, 0, 0});
          pass(tp);
          CHECK_EQ(port.sent.size(), 2u);
          CHECK_EQ(consumer.sent, 1u);
        }
      }
      retry = false;
      transport_snapshot = false;
    }
}

TEST(isotp_spec_inflight_port_down_logs_one_warn_and_debug_failure) {
  transport_now = 0;
  can_gateway::GatewayPort port;
  IsoTpProtocol tp(&port, 0x700, 0x708, false);
  tp.set_log_name("synthetic_transport");
  Consumer consumer;
  tp.set_consumer(&consumer);
  tp.setup();
  const uint8_t data[9]{};
  CHECK(tp.send(data, sizeof(data)));
  tp.call_loop();
  CHECK_EQ(port.sent.size(), 1u);
  clear_logs();
  port.health_value = can_gateway::PortHealth::BUS_OFF;
  tp.call_loop();
  CHECK_EQ(consumer.errors, 1u);
  CHECK_EQ(consumer.error, IsoTpError::PORT_DOWN);
  CHECK_EQ(std::count(transport_log_levels.begin(), transport_log_levels.end(), 'W'), 1);
  CHECK_EQ(logs('W', "synthetic_transport: CAN port bus-off"), 1u);
  CHECK_EQ(logs('D', "synthetic_transport: transfer failed: CAN port down"), 1u);
  tp.call_loop();
  CHECK_EQ(std::count(transport_log_levels.begin(), transport_log_levels.end(), 'W'), 1);
  CHECK_EQ(logs('D', "synthetic_transport: transfer failed: CAN port down"), 1u);
}

TEST(isotp_repeated_wait_then_silence_releases_sender_across_wrap) {
  transport_now = UINT32_MAX - 25;
  can_gateway::GatewayPort port;
  IsoTpProtocol tp(&port, 0x700, 0x708, false);
  Consumer consumer;
  tp.set_consumer(&consumer);
  tp.set_n_bs_timeout(20);
  tp.set_max_wait_frames(5);
  tp.setup();
  uint8_t data[8]{};
  CHECK(tp.send(data, 8));
  tp.call_loop();
  for (unsigned i = 0; i < 5; ++i) {
    transport_now += 19;
    receive(tp, {0x31, 0, 0});
    tp.call_loop();
    CHECK(tp.is_busy());
    CHECK_EQ(consumer.errors, 0u);
  }
  transport_now += 19;
  tp.call_loop();
  CHECK(tp.is_busy());
  ++transport_now;
  tp.call_loop();
  receive(tp, {0x30, 0, 0});
  tp.call_loop();
  CHECK_EQ(consumer.errors, 1u);
  CHECK_EQ(consumer.error, IsoTpError::TIMEOUT_FC);
  CHECK_EQ(port.sent.size(), 1u);
  CHECK(!tp.is_busy());
  CHECK(tp.send(data, 1));
  tp.call_loop();
  CHECK_EQ(consumer.sent, 1u);
  CHECK_EQ(port.sent.size(), 2u);
}

TEST(isotp_spec_default_wait_budget_resets_on_cts_and_new_transfer) {
  transport_now = 0;
  clear_logs();
  can_gateway::GatewayPort port;
  IsoTpProtocol tp(&port, 0x700, 0x708, false);
  Consumer consumer;
  tp.set_consumer(&consumer);
  tp.setup();
  uint8_t data[20]{};
  const auto accept_three_waits = [&]() {
    for (int i = 0; i < 3; ++i) {
      transport_now += 900;
      receive(tp, {0x31, 0, 0});
      tp.call_loop();
      CHECK_EQ(consumer.errors, 0u);
    }
  };
  CHECK(tp.send(data, sizeof(data)));
  tp.call_loop();
  accept_three_waits();
  receive(tp, {0x30, 1, 0});
  tp.call_loop();
  CHECK_EQ(port.sent.size(), 2u);
  accept_three_waits();
  receive(tp, {0x31, 0, 0});
  receive(tp, {0x30, 0, 0});
  CHECK_EQ(consumer.errors, 0u);
  tp.call_loop();
  CHECK_EQ(consumer.errors, 1u);
  CHECK_EQ(consumer.error, IsoTpError::TIMEOUT_FC);
  CHECK_EQ(tp.transfers_failed(), 1u);
  CHECK_EQ(port.sent.size(), 2u);
  CHECK_EQ(logs('W', "WAIT limit (3) exceeded"), 1u);
  CHECK_EQ(logs('W', "flow control timeout (N_Bs)"), 0u);
  CHECK(tp.send(data, sizeof(data)));
  tp.call_loop();
  receive(tp, {0x31, 0, 0});
  transport_now += 1000;
  tp.call_loop();
  CHECK_EQ(consumer.errors, 2u);
  CHECK_EQ(logs('W', "WAIT limit (3) exceeded"), 1u);
  CHECK_EQ(logs('W', "flow control timeout (N_Bs)"), 1u);
}

TEST(isotp_spec_listen_only_refuses_send_without_frame_offer) {
  transport_now = 0;
  clear_logs();
  can_gateway::GatewayPort port;
  port.listen_only = true;
  IsoTpProtocol tp(&port, 0x700, 0x708, false);
  Consumer consumer;
  tp.set_consumer(&consumer);
  unsigned errors = 0;
  tp.add_on_error_callback([&](IsoTpError error) {
    CHECK_EQ(error, IsoTpError::PORT_DOWN);
    ++errors;
  });
  tp.setup();
  CHECK_EQ(tp.port_health(), can_gateway::PortHealth::UP);
  CHECK(!tp.can_transmit());
  const uint8_t data[]{42};
  CHECK(!tp.send(data, sizeof(data)));
  CHECK(!tp.is_busy());
  CHECK_EQ(consumer.errors, 0u);
  tp.call_loop();
  CHECK_EQ(consumer.errors, 1u);
  CHECK_EQ(consumer.error, IsoTpError::PORT_DOWN);
  CHECK_EQ(errors, 1u);
  CHECK_EQ(port.inject_calls, 0u);
  CHECK_EQ(tp.transfers_failed(), 0u);
  CHECK_EQ(tp.sends_refused(), 1u);
  tp.call_loop();
  CHECK_EQ(errors, 1u);
  CHECK(!tp.send(data, sizeof(data)));
  tp.call_loop();
  CHECK_EQ(errors, 2u);
  CHECK_EQ(tp.sends_refused(), 2u);
  CHECK_EQ(logs('W', "send refused: CAN port listen-only"), 1u);
  CHECK_EQ(logs('D', "send refused: CAN port listen-only"), 1u);
  CHECK_EQ(port.inject_calls, 0u);
}

TEST(isotp_spec_wait_limit_accepts_zero_and_does_not_wrap_at_255) {
  for (uint8_t limit : {0, 255}) {
    transport_now = 0;
    can_gateway::GatewayPort port;
    IsoTpProtocol tp(&port, 0x700, 0x708, false);
    Consumer consumer;
    tp.set_consumer(&consumer);
    tp.set_max_wait_frames(limit);
    tp.setup();
    uint8_t data[8]{};
    CHECK(tp.send(data, sizeof(data)));
    tp.call_loop();
    for (unsigned i = 0; i < limit; ++i) {
      receive(tp, {0x31, 0, 0});
      tp.call_loop();
      CHECK_EQ(consumer.errors, 0u);
    }
    receive(tp, {0x31, 0, 0});
    tp.call_loop();
    CHECK_EQ(consumer.errors, 1u);
    CHECK_EQ(consumer.error, IsoTpError::TIMEOUT_FC);
    CHECK_EQ(tp.transfers_failed(), 1u);
    CHECK_EQ(tp.sends_refused(), 0u);
    CHECK_EQ(port.sent.size(), 1u);
  }
}

// -- an idle transport's loop is disabled; every source of work re-enables it -----------------
namespace {
struct EdgeCounter : can_gateway::PortHealthListener {
  unsigned edges{0};
  void on_port_health_edge() override { ++edges; }
};
struct Idle {
  can_gateway::GatewayPort port;
  IsoTpProtocol tp{&port, 0x700, 0x708, false};
  Consumer consumer;
  unsigned messages{0};
  std::vector<IsoTpError> errors;
  Idle() {
    transport_now = 0;
    transport_now_us = 0;
    tp.set_consumer(&consumer);
    tp.add_on_message_callback([this](MessageView) { ++messages; });
    tp.add_on_error_callback([this](IsoTpError error) { errors.push_back(error); });
    tp.setup();
    tp.call_loop();
    clear_logs();
  }
  void pass(uint32_t at) {
    transport_now = at;
    tp.call_loop();
  }
};
}  // namespace

TEST(isotp_idle_loop_is_disabled_and_ignored_frames_do_not_wake) {
  Idle r;
  CHECK(!r.tp.loop_enabled);
  receive(r.tp, {0x30, 0, 0});  // unsolicited flow control
  receive(r.tp, {0x21, 1});     // consecutive frame without a first frame
  receive(r.tp, {0x01, 1}, true);
  CHECK(!r.tp.loop_enabled);
}

TEST(isotp_idle_send_wakes_and_n_bs_still_expires_at_its_time) {
  Idle r;
  const uint8_t payload[20]{};
  transport_now = 5000;
  CHECK(r.tp.send(payload, sizeof(payload)));
  CHECK(r.tp.loop_enabled);
  r.pass(5000);
  CHECK_EQ(r.port.sent.size(), 1u);
  for (uint32_t at = 5001; at < 6000; at++)
    r.pass(at);
  CHECK(r.errors.empty());
  CHECK(r.tp.loop_enabled);
  r.pass(6000);
  CHECK_EQ(r.errors.size(), 1u);
  CHECK(!r.errors.empty() && r.errors[0] == IsoTpError::TIMEOUT_FC);
  CHECK(!r.tp.loop_enabled);
}

TEST(isotp_idle_single_frame_send_completes_and_sleeps) {
  Idle r;
  const uint8_t payload[3]{1, 2, 3};
  CHECK(r.tp.send(payload, sizeof(payload)));
  r.pass(1);
  CHECK_EQ(r.consumer.sent, 1u);
  CHECK(!r.tp.loop_enabled);
}

TEST(isotp_idle_reception_wakes_and_n_cr_still_expires_at_its_time) {
  Idle r;
  transport_now = 7000;
  receive(r.tp, {0x10, 20, 1, 2, 3, 4, 5, 6});
  CHECK(r.tp.loop_enabled);
  for (uint32_t at = 7000; at < 8000; at++)
    r.pass(at);
  CHECK(r.errors.empty());
  r.pass(8000);
  CHECK(!r.errors.empty() && r.errors[0] == IsoTpError::TIMEOUT_CF);
  CHECK(!r.tp.loop_enabled);
}

TEST(isotp_idle_parked_message_wakes_is_delivered_and_sleeps) {
  Idle r;
  receive(r.tp, {0x02, 1, 2});
  CHECK(r.tp.loop_enabled);
  CHECK_EQ(r.messages, 0u);
  r.pass(1);
  CHECK_EQ(r.messages, 1u);
  CHECK(!r.tp.loop_enabled);
}

TEST(isotp_idle_parked_error_wakes_is_delivered_and_sleeps) {
  Idle r;
  receive(r.tp, {0x1F, 0xFF, 1, 2, 3, 4, 5, 6});  // larger than the buffer: overflow FC and error
  CHECK(r.tp.loop_enabled);
  CHECK(r.errors.empty());
  r.pass(1);
  CHECK_EQ(r.errors.size(), 1u);
  CHECK(!r.tp.loop_enabled);
}

TEST(isotp_idle_refused_flow_control_keeps_loop_until_sent) {
  Idle r;
  r.port.accept = false;
  receive(r.tp, {0x1F, 0xFF, 1, 2, 3, 4, 5, 6});  // only the refused overflow FC and the error remain
  r.pass(1);
  CHECK(r.tp.loop_enabled);
  r.port.accept = true;
  r.pass(2);
  CHECK_EQ(r.port.sent.size(), 1u);
  CHECK(!r.tp.loop_enabled);
}

TEST(isotp_idle_send_from_message_callback_keeps_loop_running) {
  Idle r;
  const uint8_t reply[20]{};
  r.tp.add_on_message_callback([&](MessageView) { CHECK(r.tp.send(reply, sizeof(reply))); });
  receive(r.tp, {0x02, 1, 2});
  r.pass(1);
  CHECK(r.tp.is_busy());
  CHECK(r.tp.loop_enabled);
  r.pass(2);
  CHECK_EQ(r.port.sent.size(), 1u);
}

TEST(isotp_idle_refused_send_wakes_and_reports_port_down) {
  Idle r;
  r.port.listen_only = true;
  const uint8_t payload[1]{};
  CHECK(!r.tp.send(payload, 1));
  CHECK(r.tp.loop_enabled);
  r.pass(1);
  CHECK_EQ(r.errors.size(), 1u);
  CHECK(!r.tp.loop_enabled);
  CHECK(r.port.offered.empty());
}

TEST(isotp_idle_port_edges_wake_log_once_forward_and_sleep) {
  Idle r;
  EdgeCounter above;
  r.tp.set_port_edge_listener(&above);
  r.port.health_value = can_gateway::PortHealth::BUS_OFF;
  r.pass(1);
  r.pass(2);
  CHECK_EQ(logs('W', "CAN port bus-off"), 1u);
  CHECK_EQ(above.edges, 1u);
  CHECK(!r.tp.loop_enabled);
  r.port.health_value = can_gateway::PortHealth::UP;
  r.pass(3);
  CHECK_EQ(logs('I', "CAN port recovered"), 1u);
  CHECK_EQ(above.edges, 2u);
  CHECK(!r.tp.loop_enabled);
  CHECK(r.errors.empty());
}

TEST(isotp_idle_stays_awake_on_an_edge_the_gateway_has_not_reported) {
  Idle r;
  const uint8_t payload[20]{};
  CHECK(r.tp.send(payload, sizeof(payload)));
  r.pass(1);
  r.port.tx_enabled = false;
  r.tp.loop();  // sampled between two gateway passes: the switch is any-task
  CHECK(r.tp.loop_enabled);
  r.port.tx_enabled = true;  // back on before the gateway ever saw it off
  r.pass(2);
  CHECK_EQ(logs('I', "CAN port recovered"), 1u);
  CHECK(!r.tp.loop_enabled);
}

// The port harness on the TWAI-FD HAL, plus the bring-up with an RXD that is not idle (#329).
#define CAN_GATEWAY_TWAI_FD
#include "test_glue_gateway_port.cpp"

namespace gateway_port_test {
static bool dominant(int64_t) { return false; }
static bool idle(int64_t) { return true; }

/// Two ports, routes both ways, fresh controllers.
struct Pair {
  GatewayPort a, b;
  GatewayRoute ab, ba;
  CanGateway gateway;
  binary_sensor::BinarySensor sensor;
  Pair() {
    fail_step = 0;
    fake_us = 0;
    now_ms = 2000;
    nodes_created = 0;
    disabled = submissions = recovery_calls = 0;
    error_text.clear();
    info_text.clear();
    warning_text.clear();
    fake_twai[0] = FakeTwaiFd{};
    fake_twai[1] = FakeTwaiFd{};
    b.index_ = 1;
    b.bus_off_sensor_ = &sensor;
    ab.from_ = ba.to_ = &a;
    ab.to_ = ba.from_ = &b;
    gateway.ports_ = {&a, &b};
    gateway.routes_ = {&ab, &ba};
  }
  void loop(uint32_t advance) {
    now_ms += advance;
    gateway.retry_waiting_ports_(now_ms);
    a.loop_(now_ms);
    b.loop_(now_ms);
  }
};

TEST(gateway_v2_stuck_rxd_at_boot_waits_and_leaves_the_other_port_running) {
  Pair p;
  CHECK(!p.b.waiting_for_bus());
  fake_twai[1].recessive = dominant;
  p.gateway.setup();
  CHECK(!fake_twai[1].hung);
  CHECK(!p.gateway.failed);
  CHECK(p.gateway.error != nullptr);
  CHECK_EQ(error_text.size(), 1u);
  CHECK(!error_text.empty() && error_text.front().find("Port 1: not started") != std::string::npos);
  CHECK_EQ(p.a.health(), PortHealth::UP);
  CHECK_EQ(p.b.health(), PortHealth::NOT_RUNNING);
  CHECK(!p.a.waiting_for_bus());
  CHECK(p.b.waiting_for_bus());
  CHECK(!fake_twai[1].ena);  // off: no ACK, no frames collected
  CHECK(fake_us < 2000);     // 480 bits at 500 kbit/s = 960 us
  // Neither direction forwards while one end waits.
  CHECK(p.a.route_out_ == nullptr);
  CHECK(p.b.route_out_ == nullptr);
  CHECK(p.a.inject(0x100, false, false, nullptr, 0));
  CHECK(!p.b.inject(0x100, false, false, nullptr, 0));
  CHECK_EQ(submissions, 1u);
  CHECK_EQ(p.b.outstanding_.size(), 0u);
  CHECK(p.sensor.samples.empty());

  // Bounded and cheap: one attempt per second, and nothing in between.
  const unsigned before = fake_twai[1].enables;
  const int64_t spent = fake_us;
  for (int i = 0; i < 1000; ++i)
    p.loop(10);
  CHECK_EQ(fake_twai[1].enables - before, 10u);
  CHECK(fake_us - spent < 10 * 1000);
  CHECK(!fake_twai[1].ena);
  CHECK_EQ(error_text.size(), 1u);
  CHECK_EQ(recovery_calls, 0u);
}

TEST(gateway_v2_released_rxd_starts_the_port_from_the_loop) {
  Pair p;
  p.sensor.on_publish = [&] { CHECK(!p.b.waiting_for_bus()); };
  fake_twai[1].recessive = dominant;
  p.gateway.setup();
  CHECK(!p.b.inject(0x100, false, false, nullptr, 0));
  p.loop(1000);
  CHECK_EQ(p.b.health(), PortHealth::NOT_RUNNING);
  fake_twai[1].recessive = idle;
  p.loop(999);
  CHECK_EQ(p.b.health(), PortHealth::NOT_RUNNING);
  p.loop(1);
  CHECK_EQ(p.b.health(), PortHealth::UP);
  CHECK(!p.b.waiting_for_bus());
  CHECK(!fake_twai[1].hung);
  CHECK(p.gateway.error == nullptr);
  CHECK(p.a.route_out_ == &p.ab);
  CHECK(p.b.route_out_ == &p.ba);
  CHECK(p.sensor.samples == std::vector<bool>{false});
  CHECK_EQ(submissions, 0u);  // the refused frame does not go out late
  CHECK(p.b.inject(0x101, false, false, nullptr, 0));
  CHECK_EQ(submissions, 1u);
  const unsigned enables = fake_twai[1].enables;
  p.loop(5000);
  CHECK_EQ(fake_twai[1].enables, enables);
}

TEST(gateway_v2_all_ports_stuck_then_released_one_by_one) {
  Pair p;
  fake_twai[0].recessive = fake_twai[1].recessive = dominant;
  p.gateway.setup();
  CHECK(!p.gateway.failed);
  CHECK(p.gateway.error != nullptr);
  CHECK_EQ(error_text.size(), 2u);
  CHECK_EQ(p.a.health(), PortHealth::NOT_RUNNING);
  CHECK_EQ(p.b.health(), PortHealth::NOT_RUNNING);
  fake_twai[1].recessive = idle;
  p.loop(1000);
  CHECK_EQ(p.a.health(), PortHealth::NOT_RUNNING);
  CHECK_EQ(p.b.health(), PortHealth::UP);
  CHECK(p.b.route_out_ == nullptr);
  CHECK(p.gateway.error != nullptr);
  fake_twai[0].recessive = idle;
  p.loop(1000);
  CHECK_EQ(p.a.health(), PortHealth::UP);
  CHECK(p.a.route_out_ == &p.ab);
  CHECK(p.b.route_out_ == &p.ba);
  CHECK(p.gateway.error == nullptr);
}

// A bus with back-to-back frames is never idle for longer than ACK delimiter, EOF and
// intermission: exactly 11 bits. Every start phase must join at setup, at every bit rate.
TEST(gateway_v2_saturated_healthy_bus_is_never_taken_for_stuck) {
  constexpr int64_t frame = 160;
  int64_t worst_bits = 0;
  for (uint32_t bit_rate : {10000u, 125000u, 500000u}) {
    for (int64_t phase = 0; phase < frame; ++phase) {
      Pair p;
      const int64_t us_per_bit = 1000000 / bit_rate;
      p.a.bit_rate_ = p.b.bit_rate_ = bit_rate;
      fake_twai[0].us_per_bit = fake_twai[1].us_per_bit = us_per_bit;
      fake_twai[1].recessive = [phase](int64_t bit) {
        const int64_t at = (bit + phase) % frame;
        return at >= frame - 11 || at % 6 == 5;  // five dominant bits, then a stuff bit
      };
      const int64_t start = fake_us;
      p.gateway.setup();
      CHECK_EQ(p.b.health(), PortHealth::UP);
      CHECK(!fake_twai[1].hung);
      CHECK(error_text.empty());
      worst_bits = std::max(worst_bits, (fake_us - start) / us_per_bit);
    }
  }
  CHECK(worst_bits < GatewayPort::JOIN_LIMIT_BITS / 2);
}

// RXD that turns dominant at any moment of the bring-up, also between the join and the driver call.
TEST(gateway_v2_rxd_fault_during_the_enable_cannot_block) {
  for (int64_t good_bits = 0; good_bits < 40; ++good_bits) {
    Pair p;
    fake_twai[1].recessive = [good_bits](int64_t bit) { return bit < good_bits; };
    p.gateway.setup();
    CHECK(!fake_twai[1].hung);
    CHECK_EQ(p.b.health() == PortHealth::UP, fake_twai[1].ena);
  }
}

TEST(gateway_v2_later_port_failure_leaves_a_waiting_port_untouched) {
  Pair p;
  fake_twai[0].recessive = dominant;
  fail_step = 3;
  enable_calls = 0;
  fail_enable_at = 1;
  p.gateway.setup();
  fail_step = 0;
  CHECK(p.gateway.failed);
  CHECK_EQ(disabled, 0u);  // the waiting node was never enabled
  CHECK(!p.a.waiting_for_bus());
  CHECK(!p.b.waiting_for_bus());
  CHECK(!fake_twai[0].ena);
  CHECK_EQ(p.a.health(), PortHealth::NOT_RUNNING);
}

// The join has switched the controller on by then: a port that is not running must not acknowledge.
TEST(gateway_v2_enable_failure_switches_the_controller_off_and_is_retried) {
  Pair p;
  fake_twai[1].recessive = dominant;
  p.gateway.setup();
  fake_twai[1].recessive = idle;
  fail_step = 3;
  enable_calls = 0;
  fail_enable_at = 1;
  p.loop(1000);
  fail_step = 0;
  CHECK(p.b.waiting_for_bus());
  CHECK(!fake_twai[1].ena);
  CHECK_EQ(p.b.health(), PortHealth::NOT_RUNNING);
  CHECK(p.a.route_out_ == nullptr);
  CHECK(p.gateway.error != nullptr);
  p.loop(1000);
  CHECK_EQ(p.b.health(), PortHealth::UP);
  CHECK(p.gateway.error == nullptr);

  Pair q;
  fail_step = 3;
  enable_calls = 0;
  fail_enable_at = 2;
  q.gateway.setup();
  fail_step = 0;
  CHECK(q.gateway.failed);
  CHECK(!fake_twai[1].ena);
}

// A flag left over from before says nothing about the bus now.
TEST(gateway_v2_join_ignores_a_stale_idle_flag) {
  Pair p;
  fake_twai[1].recessive = dominant;
  fake_twai[1].fcsi = true;
  p.gateway.setup();
  CHECK_EQ(p.b.health(), PortHealth::NOT_RUNNING);
  CHECK(!fake_twai[1].hung);
}
}  // namespace gateway_port_test

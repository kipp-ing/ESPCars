#include "harness.h"
#include "uds_blob_builder.h"
#include "../../components/uds/uds.cpp"

using namespace esphome;
using namespace esphome::uds;

namespace {
std::vector<uint8_t> hub_blob(uint16_t flags = GROUP_FLAG_SAFE_READ, size_t request_size = 3) {
  udstest::BlobBuilder b;
  b.add_ecu({"MINI", 0x7E7, 0x7EF, 0, 8, 0, 150, 2000, 0, 2});
  std::vector<uint8_t> req(request_size, 0);
  req[0] = 0x22;
  b.add_group({"mini", req, flags, 0, 1, 0x0101, 4});
  b.add_field({"value", "", 24, 8, 0, 0, 0, 1, 0, 0});
  b.add_group({"other", {0x22, 0x01, 0x02}, GROUP_FLAG_SAFE_READ, 1, 0, 0x0102, 3});
  return b.build();
}

class Hub : public UdsHub {
 public:
  using UdsHub::UdsHub;
  using UdsHub::report_group_error_;
  using UdsHub::send_group_;
  const PollEntry &poll_entry() const { return this->sched_.entry(0); }
  unsigned queued() const { return this->ondemand_count_ + (this->raw_pending_len_ ? 1 : 0); }
};

struct Rig {
  std::vector<uint8_t> blob;
  isotp::IsoTpProtocol tp;
  Hub hub{&tp};
  sensor::Sensor sensor;
  std::vector<UdsError> errors;

  Rig(uint16_t flags = GROUP_FLAG_SAFE_READ, size_t request_size = 3) : blob(hub_blob(flags, request_size)) {
    uds_test_now = 0;
    uds_test_logs.clear();
    uds_test_log_levels.clear();
    hub.set_catalog_embedded(blob.data(), blob.size());
    hub.reserve_bindings(1);
    hub.reserve_poll_slots(1);
    hub.add_sensor_binding("mini", "value", 0, 1000, &sensor);
    hub.add_on_error_callback([this](UdsError e) { errors.push_back(e); });
  }
  void tick(uint32_t now) {
    uds_test_now = now;
    hub.loop();
  }
};
}  // namespace

TEST(uds_hub_unsafe_poll_refused_even_with_active_services) {
  Rig r(0);  // a newer flashed catalog removed SAFE_READ
  r.hub.set_allow_active_services(true);
  r.hub.setup();
  r.tick(1000);
  r.tick(2000);
  CHECK_EQ(r.tp.attempts, 0u);
  CHECK_EQ(r.hub.groups_suspended(), 1u);
  CHECK_EQ(r.errors.size(), 1u);
  CHECK(std::string(r.errors[0].what).find("not SAFE_READ") != std::string::npos);
  CHECK(r.hub.warning);
  CHECK(!uds_test_logs.empty());
  CHECK(uds_test_logs.back().find("no transmission") != std::string::npos);
  CHECK(std::isnan(r.sensor.state));
  // Exercise the choke point directly as well as the scheduler.
  r.hub.send_group_(0);
  CHECK_EQ(r.tp.attempts, 0u);
}

TEST(uds_hub_unresolved_ecu_refuses_every_action) {
  Rig r;
  r.hub.set_ecu_name("missing");
  r.hub.set_allow_active_services(true);
  r.hub.setup();
  CHECK(!r.hub.request_read("mini"));
  CHECK(!r.hub.request_execute("mini"));
  const uint8_t raw[] = {0x22, 0x01, 0x01};
  CHECK(!r.hub.send_raw(raw, sizeof(raw)));
  r.tick(1000);
  CHECK_EQ(r.tp.attempts, 0u);
  CHECK_EQ(r.errors.size(), 3u);
  CHECK(r.hub.is_failed());
  CHECK(std::isnan(r.sensor.state));
  r.hub.send_group_(0);
  CHECK_EQ(r.tp.attempts, 0u);
}

TEST(uds_hub_error_reason_survives_delayed_automation) {
  Rig r;
  r.hub.setup();
  const char *first = "response timeout";
  r.hub.report_group_error_(0, first, 0);
  r.hub.report_group_error_(1, "negative response", 0x31);
  CHECK_EQ(r.errors.size(), 2u);
  // DelayAction copies the event by value. The original reason must survive later errors.
  CHECK(r.errors[0].what == first);
  CHECK(std::string(r.errors[0].what) == "response timeout");
  CHECK(std::string(r.errors[1].what) == "negative response");
  CHECK_EQ(r.errors[1].nrc, 0x31);
}

TEST(uds_hub_oversized_raw_fails_once_and_polling_progresses) {
  Rig r;
  r.tp.capacity = 8;
  r.hub.set_allow_active_services(true);
  r.hub.setup();
  const uint8_t raw[32] = {0x31};
  r.hub.send_raw(raw, sizeof(raw));
  r.tick(1000);
  r.tick(1001);
  CHECK_EQ(r.errors.size(), 1u);
  CHECK_EQ(r.tp.sent.size(), 1u);
  CHECK_EQ(r.tp.attempts, 1u);
}

TEST(uds_hub_oversized_group_is_suspended_once) {
  Rig r(GROUP_FLAG_SAFE_READ, 9);
  r.tp.capacity = 8;
  r.hub.setup();
  r.tick(1000);
  r.tick(2000);
  CHECK_EQ(r.tp.attempts, 0u);
  CHECK_EQ(r.hub.groups_suspended(), 1u);
  CHECK_EQ(r.errors.size(), 1u);
  CHECK(r.hub.request_read("other"));
  r.tick(2001);
  CHECK_EQ(r.tp.sent.size(), 1u);
}

TEST(uds_hub_oversized_ondemand_does_not_starve_next_group) {
  Rig r(GROUP_FLAG_SAFE_READ, 9);
  r.tp.capacity = 8;
  r.hub.setup();
  CHECK(r.hub.request_read("mini"));
  CHECK(r.hub.request_read("other"));
  r.tick(1);
  r.tick(2);
  CHECK_EQ(r.errors.size(), 1u);
  CHECK_EQ(r.tp.sent.size(), 1u);
  CHECK_EQ(r.tp.attempts, 1u);
}

TEST(uds_hub_busy_transport_retries_safe_poll_without_error) {
  Rig r;
  r.hub.setup();
  r.tp.busy = true;
  r.tick(1000);
  CHECK(r.tp.sent.empty());
  CHECK(r.errors.empty());
  r.tp.busy = false;
  r.tick(1001);
  CHECK_EQ(r.tp.sent.size(), 1u);
  CHECK_EQ(r.hub.requests_sent(), 1u);
  CHECK_EQ(r.hub.groups_suspended(), 0u);
}

TEST(uds_hub_explicit_execute_preserves_active_permission) {
  Rig r(0);
  r.hub.set_allow_active_services(true);
  r.hub.setup();
  CHECK(!r.hub.request_read("mini"));
  CHECK(r.hub.request_execute("mini"));
  r.tick(1);
  CHECK_EQ(r.tp.sent.size(), 1u);
  CHECK(r.errors.empty());
}

TEST(uds_hub_busy_raw_retries_and_sends_at_capacity) {
  Rig r;
  r.tp.capacity = 8;
  r.hub.set_allow_active_services(true);
  r.hub.setup();
  const uint8_t raw[8] = {0x31, 1, 2, 3, 4, 5, 6, 7};
  CHECK(r.hub.send_raw(raw, sizeof(raw)));
  r.tp.busy = true;
  r.tick(1);
  CHECK(r.tp.sent.empty());
  r.tp.busy = false;
  r.tick(2);
  CHECK_EQ(r.tp.sent.size(), 1u);
  CHECK(r.tp.sent[0] == std::vector<uint8_t>(raw, raw + sizeof(raw)));
  CHECK(r.errors.empty());
}

TEST(uds_hub_queued_raw_capacity_rechecked_at_send) {
  Rig r;
  r.hub.set_allow_active_services(true);
  r.hub.setup();
  const uint8_t raw[9] = {0x31};
  CHECK(r.hub.send_raw(raw, sizeof(raw)));
  r.tp.capacity = 8;
  r.tick(1);
  r.tick(1000);
  CHECK_EQ(r.errors.size(), 1u);
  CHECK_EQ(r.tp.sent.size(), 1u);
  CHECK_EQ(r.tp.attempts, 1u);
}

TEST(uds_hub_failed_setup_publishes_all_bindings_before_mark_failed) {
  const auto blob = hub_blob();
  isotp::IsoTpProtocol tp;
  Hub hub(&tp);
  sensor::Sensor sensors[UDS_PUBLISH_PER_LOOP + 1];
  hub.set_catalog_embedded(blob.data(), blob.size());
  hub.set_ecu_name("missing");
  hub.reserve_bindings(UDS_PUBLISH_PER_LOOP + 1);
  for (auto &s : sensors) {
    s.state = 42;
    hub.add_sensor_binding("mini", "value", 0, 1000, &s);
  }
  hub.setup();
  CHECK(hub.is_failed());
  CHECK(!hub.catalog_ready());
  for (const auto &s : sensors)
    CHECK(std::isnan(s.state));
}

TEST(uds_hub_p2_waits_for_transmission_for_poll_ondemand_and_raw) {
  for (unsigned kind : {0u, 1u, 2u}) {
    Rig r;
    r.hub.set_allow_active_services(true);
    r.hub.setup();
    if (kind == 1)
      CHECK(r.hub.request_read("mini"));
    if (kind == 2) {
      const uint8_t raw[16] = {0x22, 0, 0};
      CHECK(r.hub.send_raw(raw, sizeof(raw)));
    }
    r.tick(0);  // Accepted by ISO-TP, but not yet fully transmitted.
    r.tp.busy = true;
    r.tick(500);
    CHECK_EQ(r.hub.timeouts(), 0u);
    CHECK(r.errors.empty());
    CHECK_EQ(r.hub.requests_sent(), 1u);
    uds_test_now = 500;
    r.tp.complete_send();
    r.tick(649);
    CHECK_EQ(r.hub.timeouts(), 0u);
    r.tick(650);
    CHECK_EQ(r.hub.timeouts(), 1u);
    CHECK_EQ(r.errors.size(), 1u);
    // No on-demand/raw retransmission; only the ordinary poller may take over.
    CHECK_EQ(r.hub.requests_sent(), kind == 0 ? 1u : 2u);
    if (kind == 0) {
      r.tick(2649);
      CHECK_EQ(r.hub.requests_sent(), 1u);
      r.tick(2650);  // Existing 2x interval backoff, from the actual timeout.
      CHECK_EQ(r.hub.requests_sent(), 2u);
      r.tp.complete_send();
      r.tick(2800);
      CHECK_EQ(r.hub.timeouts(), 2u);
      r.tick(6799);
      CHECK_EQ(r.hub.requests_sent(), 2u);
      r.tick(6800);  // Existing 4x interval backoff, no additional retry.
      CHECK_EQ(r.hub.requests_sent(), 3u);
    }
  }
}

TEST(uds_hub_communication_failure_sets_warning) {
  for (unsigned kind : {0u, 1u, 2u, 3u}) {
    Rig r;
    r.hub.setup();
    r.tick(0);
    r.tp.complete_send();
    if (kind == 0) {
      r.tick(150);
    } else if (kind == 1) {
      r.hub.on_error(isotp::IsoTpError::TIMEOUT);
    } else {
      const uint8_t negative[] = {0x7F, 0x22, static_cast<uint8_t>(kind == 2 ? 0x21 : 0x31)};
      r.hub.on_message({negative, sizeof(negative)});
    }
    CHECK(r.hub.warning);
    CHECK_EQ(r.hub.warning_sets, 1u);
    r.tick(200);  // An idle loop must not report the same failure again.
    CHECK_EQ(r.errors.size(), 1u);
    const size_t logs = uds_test_logs.size();
    r.tick(201);
    CHECK_EQ(uds_test_logs.size(), logs);
    CHECK(r.hub.request_read("mini"));
    r.tick(202);
    r.tp.complete_send();
    const uint8_t foreign[] = {0x62, 0xFF, 0xFF, 42};
    r.hub.on_message({foreign, sizeof(foreign)});
    CHECK(r.hub.warning);
    const uint8_t pending[] = {0x7F, 0x22, 0x78};
    r.hub.on_message({pending, sizeof(pending)});
    CHECK(r.hub.warning);
    const uint8_t success[] = {0x62, 0, 0, 42};
    r.hub.on_message({success, sizeof(success)});
    CHECK(!r.hub.warning);
    CHECK_EQ(r.hub.warning_clears, 1u);
  }
}

TEST(uds_hub_duplicate_group_names_resolve_within_selected_ecu) {
  std::FILE *file = std::fopen("../uds/fixtures/mini-multi.dcat", "rb");
  CHECK(file != nullptr);
  if (file == nullptr)
    return;
  std::vector<uint8_t> blob;
  int byte;
  while ((byte = std::fgetc(file)) != EOF)
    blob.push_back(byte);
  std::fclose(file);
  for (const char *ecu : {"MINI", "MINI_SECOND"}) {
    isotp::IsoTpProtocol tp;
    Hub hub(&tp);
    sensor::Sensor sensor;
    hub.set_catalog_embedded(blob.data(), blob.size());
    hub.set_ecu_name(ecu);
    hub.reserve_bindings(1);
    hub.reserve_poll_slots(1);
    hub.add_sensor_binding("DT_Mini_Voltage", "DT_Mini_Voltage_Maximum_Cell", 0, 1000, &sensor);
    uds_test_now = 0;
    hub.setup();
    hub.loop();
    CHECK_EQ(tp.sent.size(), 1u);
    if (!tp.sent.empty())
      CHECK_EQ(tp.sent[0][1], std::strcmp(ecu, "MINI") == 0 ? 1 : 9);
    // Both canonical and original-service aliases must remain ECU-scoped.
    CHECK(hub.request_read("DT_Mini_Voltage_Maximum_Cell"));
    if (std::strcmp(ecu, "MINI_SECOND") == 0)
      CHECK(!hub.request_read("DT_Mini_Temperature"));
  }
}

TEST(uds_hub_pending_before_sent_hook_keeps_extended_deadline) {
  Rig r;
  r.hub.setup();
  r.tick(0);
  const uint8_t pending[] = {0x7F, 0x22, 0x78};
  r.hub.on_message({pending, sizeof(pending)});
  r.tp.complete_send();  // A late COMPLETE observation must not overwrite P2*.
  r.tick(1999);
  CHECK_EQ(r.hub.timeouts(), 0u);
  r.tick(2000);
  CHECK_EQ(r.hub.timeouts(), 1u);
}

TEST(uds_hub_transport_failure_while_sending_does_not_wait_for_p2) {
  Rig r;
  r.hub.setup();
  r.tick(0);
  uds_test_now = 500;
  r.hub.on_error(isotp::IsoTpError::TIMEOUT);
  CHECK(r.hub.warning);
  CHECK_EQ(r.errors.size(), 1u);
  CHECK_EQ(r.hub.timeouts(), 0u);
  r.tick(2499);
  CHECK_EQ(r.hub.requests_sent(), 1u);
  r.tick(2500);
  CHECK_EQ(r.hub.requests_sent(), 2u);
}

TEST(uds_hub_p2_start_and_receive_extension_survive_clock_wrap) {
  Rig r;
  r.hub.setup();
  r.tick(0);
  uds_test_now = UINT32_MAX - 100;
  r.tp.complete_send();
  r.tick(48);
  CHECK_EQ(r.hub.timeouts(), 0u);
  r.tp.rx_busy = true;
  r.tick(49);  // Response started: ISO-TP N_Cr now bounds reassembly.
  r.tick(500);
  CHECK_EQ(r.hub.timeouts(), 0u);
  r.tp.rx_busy = false;
  r.tick(649);
  CHECK_EQ(r.hub.timeouts(), 0u);
  r.tick(650);
  CHECK_EQ(r.hub.timeouts(), 1u);
}

namespace {
using can_gateway::PortHealth;
size_t uds_health_logs(const char *text) {
  return std::count_if(uds_test_logs.begin(), uds_test_logs.end(), [text](const std::string &line) {
    CHECK(line.find("degraded") == std::string::npos);
    return line.find(text) != std::string::npos;
  });
}
// Per-refusal DEBUG lines name the cause too, so the once-per-transition assertion counts WARN.
size_t uds_level_logs(char level, const char *text) {
  size_t n = 0;
  for (size_t i = 0; i < uds_test_logs.size() && i < uds_test_log_levels.size(); i++) {
    if (uds_test_log_levels[i] == level && uds_test_logs[i].find(text) != std::string::npos)
      n++;
  }
  return n;
}
}  // namespace
TEST(uds_hub_port_down_suppresses_polls_and_resumes) {
  Rig r;
  r.hub.setup();
  r.tp.health = PortHealth::NOT_RUNNING;
  for (int i = 0; i < 20; i++)
    r.tick(1000 + i);
  CHECK_EQ(r.tp.attempts, 0u);
  CHECK(r.hub.warning);
  r.tp.health = PortHealth::UP;
  r.tick(1020);
  CHECK_EQ(r.tp.attempts, 1u);
}
TEST(uds_hub_port_down_refuses_actions_and_drops_queue_no_replay) {
  Rig r;
  r.hub.set_allow_active_services(true);
  r.hub.setup();
  r.hub.set_enabled(false);
  const uint8_t raw[]{0x22, 1, 1};
  CHECK(r.hub.request_read("mini"));
  CHECK(r.hub.request_execute("other"));
  CHECK(r.hub.send_raw(raw, 3));
  r.tp.health = PortHealth::BUS_OFF;
  r.tick(1);
  CHECK_EQ(r.errors.size(), 3u);
  CHECK_EQ(r.hub.queued(), 0u);
  CHECK(!r.hub.request_read("mini"));
  CHECK(!r.hub.request_execute("other"));
  CHECK(!r.hub.send_raw(raw, 3));
  CHECK_EQ(r.errors.size(), 3u);
  r.tick(2);
  CHECK_EQ(r.errors.size(), 6u);
  for (size_t i = 3; i < r.errors.size(); i++)
    CHECK_EQ(std::string(r.errors[i].what), std::string("CAN port down; request refused, no transmission"));
  for (int i = 0; i < 20; i++)
    r.tick(2 + i);
  r.tp.health = PortHealth::UP;
  r.tick(25);
  CHECK(r.tp.sent.empty());
  CHECK_EQ(r.hub.queued(), 0u);
}
TEST(uds_hub_port_down_in_flight_reports_once_without_backoff) {
  for (bool transport_first : {false, true}) {
    for (unsigned kind : {0u, 1u, 2u}) {
      Rig r;
      r.hub.set_allow_active_services(true);
      r.hub.setup();
      if (kind == 1)
        CHECK(r.hub.request_read("mini"));
      const uint8_t raw[]{0x22, 1, 1};
      if (kind == 2)
        CHECK(r.hub.send_raw(raw, 3));
      r.tick(0);
      r.tp.complete_send();
      const auto before = r.hub.poll_entry();
      const uint8_t pending[]{0x7F, 0x22, 0x78};
      r.hub.on_message({pending, 3});
      r.tp.health = PortHealth::BUS_OFF;
      if (transport_first)
        r.hub.on_error(isotp::IsoTpError::PORT_DOWN);
      r.tick(1);
      if (!transport_first)
        r.hub.on_error(isotp::IsoTpError::PORT_DOWN);
      CHECK_EQ(r.errors.size(), 1u);
      if (!r.errors.empty())
        CHECK_EQ(std::string(r.errors[0].what), std::string("CAN port down"));
      CHECK_EQ(r.hub.timeouts(), 0u);
      CHECK_EQ(r.hub.poll_entry().consecutive_failures, before.consecutive_failures);
      CHECK_EQ(r.hub.poll_entry().next_due_ms, before.next_due_ms);
      for (int i = 0; i < 20; i++)
        r.tick(100 + i);
      CHECK_EQ(r.errors.size(), 1u);
      CHECK_EQ(r.tp.sent.size(), 1u);
      r.tp.health = PortHealth::UP;
      r.tick(200);
      CHECK_EQ(r.tp.sent.size(), 2u);  // Ordinary scheduler, no outage backoff.
    }
  }
}
TEST(uds_hub_port_down_publishes_polled_unavailable_once) {
  Rig r;
  r.hub.setup();
  r.sensor.state = 42;
  const auto count = r.sensor.publishes;
  r.tp.health = PortHealth::BUS_OFF;
  for (int i = 0; i < 20; i++)
    r.tick(i);
  CHECK(std::isnan(r.sensor.state));
  CHECK_EQ(r.sensor.publishes, count + 1);
  // An on-demand-only group retains its last reading.
  auto blob = hub_blob();
  isotp::IsoTpProtocol tp;
  Hub hub(&tp);
  sensor::Sensor value;
  hub.set_catalog_embedded(blob.data(), blob.size());
  hub.reserve_bindings(1);
  hub.reserve_poll_slots(0);
  hub.add_sensor_binding("mini", "value", 0, 0, &value);
  hub.setup();
  value.state = 37;
  const auto publishes = value.publishes;
  tp.health = PortHealth::BUS_OFF;
  hub.loop();
  CHECK_EQ(value.state, 37);
  CHECK_EQ(value.publishes, publishes);
}
TEST(uds_hub_cause_once_per_transition) {
  Rig r;
  r.hub.setup();
  r.hub.set_allow_active_services(true);
  uds_test_logs.clear();
  uds_test_log_levels.clear();
  const uint8_t raw[]{0x22, 1, 1};
  for (int cycle = 0; cycle < 2; cycle++) {
    r.tp.health = PortHealth::BUS_OFF;
    for (int i = 0; i < 20; i++) {
      r.tick(i);
      CHECK(!r.hub.request_read("mini"));
      CHECK(!r.hub.request_execute("mini"));
      CHECK(!r.hub.send_raw(raw, 3));
    }
    CHECK_EQ(uds_level_logs('W', "bus-off"), cycle + 1u);
    CHECK_EQ(std::count(uds_test_log_levels.begin(), uds_test_log_levels.end(), 'W'), cycle + 1u);
    r.hub.set_enabled(false);
    r.tp.health = PortHealth::UP;
    r.tick(20);
    r.tick(21);
    CHECK_EQ(uds_health_logs("recovered"), cycle + 1u);
  }
  CHECK_EQ(r.errors.size(), 120u);
}
TEST(uds_hub_healthy_no_health_lines) {
  Rig r;
  r.hub.setup();
  uds_test_logs.clear();
  for (int i = 0; i < 20; i++) {
    r.tick(i * 1000);
    r.tp.complete_send();
    const uint8_t success[]{0x62, 0, 0, 42};
    r.hub.on_message({success, 4});
  }
  CHECK_EQ(r.tp.sent.size(), 20u);
  CHECK_EQ(uds_health_logs("CAN port"), 0u);
  CHECK_EQ(uds_health_logs("recovered"), 0u);
}

TEST(uds_hub_port_down_retains_ondemand_binding_in_polled_group) {
  auto blob = hub_blob();
  isotp::IsoTpProtocol tp;
  Hub hub(&tp);
  sensor::Sensor polled, ondemand;
  hub.set_catalog_embedded(blob.data(), blob.size());
  hub.reserve_bindings(2);
  hub.reserve_poll_slots(1);
  hub.add_sensor_binding("mini", "value", 0, 1000, &polled);
  hub.add_sensor_binding("mini", "value", 0, UDS_INTERVAL_NEVER, &ondemand);
  hub.setup();
  polled.state = 42;
  ondemand.state = 37;
  tp.health = PortHealth::BUS_OFF;
  hub.loop();
  CHECK(std::isnan(polled.state));
  CHECK_EQ(ondemand.state, 37);
}

TEST(uds_hub_port_down_clears_queue_before_in_flight_callback) {
  Rig r;
  r.hub.set_allow_active_services(true);
  r.hub.setup();
  r.tick(0);  // A poll owns the in-flight slot.
  CHECK(r.hub.request_read("mini"));
  const uint8_t raw[]{0x22, 1, 1};
  CHECK(r.hub.send_raw(raw, sizeof(raw)));
  CHECK_EQ(r.hub.queued(), 2u);
  unsigned errors = 0;
  r.hub.add_on_error_callback([&](UdsError e) {
    CHECK_EQ(std::string(e.what), std::string("CAN port down"));
    CHECK_EQ(r.hub.queued(), 0u);
    errors++;
  });
  r.tp.health = PortHealth::BUS_OFF;
  r.tick(1);
  CHECK_EQ(errors, 3u);
  r.tick(2);
  CHECK_EQ(errors, 3u);
}

TEST(uds_hub_port_down_reentrant_refusal_is_deferred_and_recovers) {
  for (unsigned kind : {0u, 1u, 2u, 3u}) {  // read, execute, raw, in-flight abort
    Rig r;
    r.hub.set_allow_active_services(true);
    r.hub.setup();
    const uint8_t raw[]{0x22, 1, 1};
    const auto send = [&]() {
      if (kind == 1)
        return r.hub.request_execute("mini");
      if (kind == 2)
        return r.hub.send_raw(raw, sizeof(raw));
      return r.hub.request_read("mini");
    };
    if (kind == 3)
      r.tick(0);
    unsigned errors = 0, depth = 0, max_depth = 0;
    r.hub.add_on_error_callback([&](UdsError e) {
      CHECK(std::string(e.what).find("CAN port down") == 0);
      ++errors;
      max_depth = std::max(max_depth, ++depth);
      if (depth < 4)
        CHECK_EQ(send(), r.tp.health == PortHealth::UP);
      --depth;
    });
    r.tp.health = PortHealth::BUS_OFF;
    if (kind != 3) {
      CHECK(!send());
      CHECK_EQ(errors, 0u);
    }
    const unsigned attempts = r.tp.attempts;
    for (unsigned i = 1; i <= 20; ++i) {
      r.tick(i);
      CHECK_EQ(errors, i);
      CHECK_EQ(max_depth, 1u);
      CHECK_EQ(r.tp.attempts, attempts);
      CHECK_EQ(r.hub.queued(), 0u);
    }
    r.tp.health = PortHealth::UP;
    r.tick(21);
    CHECK_EQ(errors, 21u);
    CHECK_EQ(max_depth, 1u);
    CHECK_EQ(r.tp.attempts, attempts + 1);
    r.tick(22);
    CHECK_EQ(r.tp.attempts, attempts + 1);
  }
}

TEST(uds_hub_switch_off_pauses_and_drops_queue_no_replay) {
  Rig r;
  r.hub.set_allow_active_services(true);
  r.hub.setup();
  r.hub.set_enabled(false);
  const uint8_t raw[]{0x22, 1, 1};
  CHECK(r.hub.request_read("mini"));
  CHECK(r.hub.request_execute("other"));
  CHECK(r.hub.send_raw(raw, 3));
  r.tp.tx_enabled = false;
  r.tick(1);
  CHECK_EQ(r.errors.size(), 3u);
  CHECK_EQ(r.hub.queued(), 0u);
  CHECK(!r.hub.request_read("mini"));
  CHECK(!r.hub.request_execute("other"));
  CHECK(!r.hub.send_raw(raw, 3));
  CHECK_EQ(r.errors.size(), 3u);
  r.tick(2);
  CHECK_EQ(r.errors.size(), 6u);
  for (size_t i = 3; i < r.errors.size(); i++)
    CHECK_EQ(std::string(r.errors[i].what), std::string("CAN port down; request refused, no transmission"));
  for (int i = 0; i < 20; i++)
    r.tick(2 + i);
  r.tp.tx_enabled = true;
  r.tick(25);
  CHECK(r.tp.sent.empty());
  CHECK_EQ(r.hub.queued(), 0u);
}
TEST(uds_hub_switch_off_cause_once_per_transition) {
  Rig r;
  r.hub.setup();
  r.hub.set_allow_active_services(true);
  uds_test_logs.clear();
  uds_test_log_levels.clear();
  const uint8_t raw[]{0x22, 1, 1};
  for (int cycle = 0; cycle < 2; cycle++) {
    r.tp.tx_enabled = false;
    for (int i = 0; i < 20; i++) {
      r.tick(i);
      CHECK(!r.hub.request_read("mini"));
      CHECK(!r.hub.request_execute("mini"));
      CHECK(!r.hub.send_raw(raw, 3));
    }
    CHECK_EQ(uds_level_logs('W', "transmit switched off"), cycle + 1u);
    // Three refused actions per tick: each DEBUG line names the switch, the payload stays stable.
    CHECK_EQ(uds_level_logs('D', "CAN port transmit switched off; request refused"), 60u * (cycle + 1u));
    CHECK_EQ(std::count(uds_test_log_levels.begin(), uds_test_log_levels.end(), 'W'), cycle + 1u);
    r.hub.set_enabled(false);
    r.tp.tx_enabled = true;
    r.tick(20);
    r.tick(21);
    CHECK_EQ(uds_health_logs("recovered"), cycle + 1u);
  }
  CHECK_EQ(r.errors.size(), 120u);
}
TEST(uds_hub_switch_off_in_flight_abort_names_cause) {
  Rig r;
  r.hub.setup();
  r.tick(0);  // a polled request goes in flight
  uds_test_logs.clear();
  uds_test_log_levels.clear();
  r.tp.tx_enabled = false;
  r.tick(1);
  CHECK_EQ(uds_level_logs('D', "CAN port transmit switched off; in-flight request aborted"), 1u);
  CHECK_EQ(uds_level_logs('D', "CAN port down; in-flight request aborted"), 0u);
}
TEST(uds_hub_switch_off_suppresses_polls_and_resumes) {
  Rig r;
  r.hub.setup();
  r.tp.tx_enabled = false;
  for (int i = 0; i < 20; i++)
    r.tick(1000 + i);
  CHECK_EQ(r.tp.attempts, 0u);
  CHECK(r.hub.warning);
  r.tp.tx_enabled = true;
  r.tick(1020);
  CHECK_EQ(r.tp.attempts, 1u);
}

TEST(uds_hub_switch_off_reentrant_refusal_is_deferred_and_recovers) {
  for (unsigned kind : {0u, 1u, 2u, 3u}) {  // read, execute, raw, in-flight abort
    Rig r;
    r.hub.set_allow_active_services(true);
    r.hub.setup();
    const uint8_t raw[]{0x22, 1, 1};
    const auto send = [&]() {
      if (kind == 1)
        return r.hub.request_execute("mini");
      if (kind == 2)
        return r.hub.send_raw(raw, sizeof(raw));
      return r.hub.request_read("mini");
    };
    if (kind == 3)
      r.tick(0);
    unsigned errors = 0, depth = 0, max_depth = 0;
    r.hub.add_on_error_callback([&](UdsError e) {
      CHECK(std::string(e.what).find("CAN port down") == 0);
      ++errors;
      max_depth = std::max(max_depth, ++depth);
      if (depth < 4)
        CHECK_EQ(send(), r.tp.port_health() == PortHealth::UP);
      --depth;
    });
    r.tp.tx_enabled = false;
    if (kind != 3) {
      CHECK(!send());
      CHECK_EQ(errors, 0u);
    }
    const unsigned attempts = r.tp.attempts;
    for (unsigned i = 1; i <= 20; ++i) {
      r.tick(i);
      CHECK_EQ(errors, i);
      CHECK_EQ(max_depth, 1u);
      CHECK_EQ(r.tp.attempts, attempts);
      CHECK_EQ(r.hub.queued(), 0u);
    }
    r.tp.tx_enabled = true;
    r.tick(21);
    CHECK_EQ(errors, 21u);
    CHECK_EQ(max_depth, 1u);
    CHECK_EQ(r.tp.attempts, attempts + 1);
    r.tick(22);
    CHECK_EQ(r.tp.attempts, attempts + 1);
  }
}

TEST(uds_hub_switch_off_single_frame_with_nothing_in_flight_is_ignored) {
  // isotp keeps delivering Single Frames while transmit is switched off; uds must not act on them.
  Rig r;
  r.hub.setup();
  r.tick(0);
  CHECK_EQ(r.tp.sent.size(), 1u);
  r.tp.complete_send();
  r.tp.tx_enabled = false;
  r.tick(1);  // Switch-off edge aborts the in-flight poll.
  CHECK_EQ(r.errors.size(), 1u);
  const unsigned publishes = r.sensor.publishes;
  const uint32_t foreign = r.hub.foreign_responses();
  const uint8_t late[]{0x62, 0, 0, 42};
  r.hub.on_message({late, 4});
  CHECK_EQ(r.hub.foreign_responses(), foreign + 1);
  for (int i = 0; i < 5; i++)
    r.tick(2 + i);
  CHECK_EQ(r.sensor.publishes, publishes);
  CHECK_EQ(r.errors.size(), 1u);
  CHECK_EQ(r.tp.sent.size(), 1u);
}

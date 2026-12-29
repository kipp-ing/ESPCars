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

// One error with exactly this reason; never reads errors[0] when the count is wrong.
void check_error(const std::vector<UdsError> &errors, const char *reason, uint8_t nrc = 0) {
  CHECK_EQ(errors.size(), 1u);
  if (errors.size() == 1) {
    CHECK_EQ(std::string(errors[0].what), std::string(reason));
    CHECK_EQ(errors[0].nrc, nrc);
  }
}

class Hub : public UdsHub {
 public:
  using UdsHub::UdsHub;
  using UdsHub::report_group_error_;
  using UdsHub::send_group_;
  using UdsHub::update_wake_timer_;
  const PollEntry &poll_entry() const { return this->sched_.entry(0); }
  TransportTimer *wake_timer() const { return this->wake_timer_.get(); }
  bool in_flight() const { return this->in_flight_ != InFlight::IN_FLIGHT_NONE; }
  unsigned poll_count() const { return this->sched_.size(); }
  const PollEntry &entry(unsigned i) const { return this->sched_.entry(i); }
  unsigned queued() const { return this->ondemand_count_ + (this->raw_pending_len_ ? 1 : 0); }
  // One main-loop pass. A due one-shot fires first, as the ESP Timer task would have: without it a
  // disabled hub never runs again.
  void pass() {
    TransportTimer *timer = this->wake_timer();
    if (timer != nullptr && timer->active && uds_test_now * uint64_t{1000} >= timer->due_us)
      timer->expire();
    this->call_loop();
  }
  void use_bindings(uint16_t count) { this->set_binding_storage(bindings, count); }
  void use_polls(uint8_t count) { this->set_poll_storage(polls, count); }
  void use_text_slots(uint16_t count) { this->set_text_storage(text, count); }

 private:
  UdsBinding bindings[24]{};
  PollEntry polls[9]{};
  char text[4 * UDS_TEXT_SLOT_CAP]{};
};

struct Rig {
  std::vector<uint8_t> blob;
  isotp::IsoTpProtocol tp;
  Hub hub{&tp};
  sensor::Sensor sensor;
  std::vector<UdsError> errors;

  Rig(uint16_t flags = GROUP_FLAG_SAFE_READ, size_t request_size = 3, uint32_t interval = 1000)
      : blob(hub_blob(flags, request_size)) {
    uds_test_now = 0;
    transport_timer_now_us = [] { return uds_test_now * uint64_t{1000}; };
    uds_test_logs.clear();
    uds_test_log_levels.clear();
    hub.set_catalog_embedded(blob.data(), blob.size());
    hub.use_bindings(1);
    hub.use_polls(1);
    hub.add_sensor_binding("mini", "value", 0, interval, &sensor);
    hub.add_on_error_callback([this](UdsError e) { errors.push_back(e); });
  }
  void tick(uint32_t now) {
    uds_test_now = now;
    hub.pass();
  }
};

const std::vector<uint8_t> POLL_REQUEST{0x22, 0, 0};  // the polled group "mini"

// After a failed on-demand or raw request, the next request on the wire is the scheduled poll,
// and however long the hub then runs, the failed request's bytes never go out a second time.
void check_no_resend(Rig &r, const std::vector<uint8_t> &failed) {
  CHECK(!r.tp.sent.empty() && r.tp.sent.back() == POLL_REQUEST);
  r.tp.complete_send();
  const uint8_t answer[] = {0x62, 0, 0, 42};
  r.hub.on_message({answer, sizeof(answer)});
  for (uint32_t t = uds_test_now + 1, end = uds_test_now + 5000; t < end; t += 50) {
    r.tick(t);
    r.tp.complete_send();
    r.hub.on_message({answer, sizeof(answer)});
  }
  CHECK_EQ(std::count(r.tp.sent.begin(), r.tp.sent.end(), failed), 1);
  CHECK_EQ(r.hub.queued(), 0u);
}
}  // namespace

TEST(uds_hub_latency_pairs_concurrent_hubs_and_only_samples_publishable_responses) {
  Rig first, second;
  first.hub.setup();
  second.hub.set_allow_active_services(true);
  second.hub.setup();
  auto &rtt_starts = loop_metrics::starts[RTT_LATENCY_ENDPOINT];
  auto &rtt_ends = loop_metrics::ends[RTT_LATENCY_ENDPOINT];
  auto &pub_starts = loop_metrics::starts[FOLLOWUP_LATENCY_ENDPOINT];
  auto &pub_ends = loop_metrics::ends[FOLLOWUP_LATENCY_ENDPOINT];
  rtt_starts.clear();
  rtt_ends.clear();
  pub_starts.clear();
  pub_ends.clear();

  first.tick(0);
  second.tick(0);
  CHECK_EQ(rtt_starts.size(), 2u);
  if (rtt_starts.size() == 2) {
    // The profiler's 16-slot table selects slots using the low four bits.
    CHECK((rtt_starts[0] & 15u) != (rtt_starts[1] & 15u));
  }
  first.tp.complete_send();
  second.tp.complete_send();
  const uint8_t answer[] = {0x62, 0, 0, 42};
  first.hub.on_message({answer, sizeof(answer)});
  second.hub.on_message({answer, sizeof(answer)});
  CHECK(rtt_starts == rtt_ends);
  CHECK(rtt_starts == pub_starts);
  first.tick(1);
  second.tick(1);
  CHECK(pub_starts == pub_ends);

  CHECK(second.hub.send_raw(POLL_REQUEST.data(), POLL_REQUEST.size()));
  second.tick(2);
  second.tp.complete_send();
  second.hub.on_message({answer, sizeof(answer)});
  CHECK(second.hub.request_read("other"));  // No bindings.
  second.tick(3);
  second.tp.complete_send();
  const uint8_t unbound_answer[] = {0x62, 1, 2};
  second.hub.on_message({unbound_answer, sizeof(unbound_answer)});
  CHECK_EQ(second.hub.responses_accepted(), 3u);
  CHECK_EQ(rtt_starts.size(), 4u);
  CHECK(rtt_starts == rtt_ends);
  CHECK_EQ(pub_starts.size(), 2u);
}

TEST(uds_hub_unsafe_poll_refused_even_with_active_services) {
  Rig r(0);  // a newer flashed catalog removed SAFE_READ
  r.hub.set_allow_active_services(true);
  r.hub.setup();
  r.tick(1000);
  r.tick(2000);
  CHECK_EQ(r.tp.attempts, 0u);
  CHECK_EQ(r.hub.groups_suspended(), 1u);
  check_error(r.errors, "group is not SAFE_READ; request refused, no transmission");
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
  for (const auto &e : r.errors) {
    CHECK_EQ(std::string(e.what), std::string("catalog or ECU unavailable; request refused, no transmission"));
    CHECK_EQ(e.nrc, 0);
  }
  CHECK(!r.hub.is_failed());
  CHECK(r.hub.error);
  CHECK(std::isnan(r.sensor.state));
  r.hub.send_group_(0);
  CHECK_EQ(r.tp.attempts, 0u);
}

TEST(uds_hub_catalog_refusal_deferred) {
  // Neither catalog nor raw capacity refusals invoke automations in the action.
  Rig r;
  r.hub.set_ecu_name("missing");
  r.hub.set_allow_active_services(true);
  r.hub.setup();
  CHECK(!r.hub.request_read("mini"));
  CHECK(r.errors.empty());
  CHECK(!r.hub.request_execute("mini"));
  CHECK(r.errors.empty());
  const uint8_t raw[] = {0x22, 0x01, 0x01};
  CHECK(!r.hub.send_raw(raw, sizeof(raw)));
  CHECK(r.errors.empty());
  r.tick(1);
  CHECK_EQ(r.errors.size(), 3u);

  Rig big;
  big.tp.capacity = 8;
  big.hub.set_allow_active_services(true);
  big.hub.setup();
  const uint8_t oversized[9] = {0x31};
  CHECK(!big.hub.send_raw(oversized, sizeof(oversized)));
  CHECK(big.errors.empty());
  big.tick(0);
  CHECK_EQ(big.errors.size(), 1u);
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
  check_error(r.errors, "raw request exceeds isotp max_message_size; request refused, no transmission");
  CHECK_EQ(r.tp.sent.size(), 1u);
  CHECK(r.tp.sent[0] == POLL_REQUEST);  // the one transmission is the poll; the raw never went out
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
  check_error(r.errors, "request exceeds isotp max_message_size; request refused, no transmission");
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
  check_error(r.errors, "request exceeds isotp max_message_size; request refused, no transmission");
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
  check_error(r.errors, "request exceeds isotp max_message_size; request refused, no transmission");
  CHECK_EQ(r.tp.sent.size(), 1u);
  CHECK_EQ(r.tp.attempts, 1u);
}

TEST(uds_hub_failed_setup_publishes_all_bindings_and_keeps_loop) {
  const auto blob = hub_blob();
  isotp::IsoTpProtocol tp;
  Hub hub(&tp);
  sensor::Sensor sensors[UDS_PUBLISH_PER_LOOP + 1];
  hub.set_catalog_embedded(blob.data(), blob.size());
  hub.set_ecu_name("missing");
  hub.use_bindings(UDS_PUBLISH_PER_LOOP + 1);
  for (auto &s : sensors) {
    s.state = 42;
    hub.add_sensor_binding("mini", "value", 0, 1000, &s);
  }
  hub.setup();
  CHECK(!hub.is_failed());
  CHECK(hub.error);
  CHECK(!hub.catalog_ready());
  for (const auto &s : sensors)
    CHECK(std::isnan(s.state));
}

TEST(uds_hub_p2_waits_for_transmission_for_poll_ondemand_and_raw) {
  for (unsigned kind : {0u, 1u, 2u}) {
    Rig r;
    r.hub.set_allow_active_services(true);
    r.hub.setup();
    // The on-demand read names a group other than the polled one, so a re-sent copy is
    // distinguishable from the poll that may follow it.
    if (kind == 1)
      CHECK(r.hub.request_read("other"));
    if (kind == 2) {
      const uint8_t raw[16] = {0x22, 0, 0};
      CHECK(r.hub.send_raw(raw, sizeof(raw)));
    }
    r.tick(0);  // Accepted by ISO-TP, but not yet fully transmitted.
    CHECK_EQ(r.tp.sent.size(), 1u);
    const std::vector<uint8_t> first = r.tp.sent.empty() ? std::vector<uint8_t>{} : r.tp.sent[0];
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
    if (kind != 0)
      check_no_resend(r, first);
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

TEST(uds_hub_failed_ondemand_and_raw_are_not_resent) {
  // UDS-TX-8 after a transport error (fail_in_flight_) rather than a P2 expiry.
  for (unsigned kind : {1u, 2u}) {
    Rig r;
    r.hub.set_allow_active_services(true);
    r.hub.setup();
    if (kind == 1) {
      CHECK(r.hub.request_read("other"));
    } else {
      const uint8_t raw[16] = {0x22, 0, 0};
      CHECK(r.hub.send_raw(raw, sizeof(raw)));
    }
    r.tick(0);
    CHECK_EQ(r.tp.sent.size(), 1u);
    const std::vector<uint8_t> first = r.tp.sent.empty() ? std::vector<uint8_t>{} : r.tp.sent[0];
    uds_test_now = 100;
    r.hub.on_error(isotp::IsoTpError::TIMEOUT_FC);  // a send-side error while our request is sent
    r.tp.complete_send();                           // frees the stub's TX; the hub ignores on_sent
    check_error(r.errors, "transport error");
    CHECK_EQ(r.hub.timeouts(), 0u);
    r.tick(100);
    CHECK_EQ(r.hub.requests_sent(), 2u);
    check_no_resend(r, first);
  }
}

TEST(uds_hub_communication_failure_sets_warning) {
  for (unsigned kind : {0u, 1u, 2u, 3u}) {
    Rig r;
    r.hub.setup();
    r.tick(0);
    if (kind == 1)
      r.hub.on_error(isotp::IsoTpError::TIMEOUT_FC);  // send-side, before on_sent: ours
    r.tp.complete_send();
    if (kind == 0) {
      r.tick(150);
    } else if (kind != 1) {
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
    hub.use_bindings(1);
    hub.use_polls(1);
    hub.add_sensor_binding("DT_Mini_Voltage", "DT_Mini_Voltage_Maximum_Cell", 0, 1000, &sensor);
    uds_test_now = 0;
    hub.setup();
    hub.call_loop();
    CHECK_EQ(tp.sent.size(), 1u);
    if (!tp.sent.empty())
      CHECK_EQ(tp.sent[0][1], std::strcmp(ecu, "MINI") == 0 ? 1 : 9);
    // Both canonical and original-service aliases must remain ECU-scoped.
    CHECK(hub.request_read("DT_Mini_Voltage_Maximum_Cell"));
    if (std::strcmp(ecu, "MINI_SECOND") == 0)
      CHECK(!hub.request_read("DT_Mini_Temperature"));
  }
}

TEST(uds_hub_rejects_replies_until_first_frame_accepted) {
  for (unsigned kind : {0u, 1u, 2u}) {
    Rig r;
    r.hub.set_allow_active_services(true);
    unsigned raw_responses = 0;
    r.hub.add_on_raw_response_callback([&](isotp::MessageView) { ++raw_responses; });
    r.hub.setup();
    const uint8_t answer[]{0x62, 0, 0, 42};
    const uint8_t pending[]{0x7F, 0x22, 0x78};

    r.tick(0);
    r.tp.complete_send();
    r.hub.on_message({answer, sizeof(answer)});
    r.tick(1);
    if (kind == 1)
      CHECK(r.hub.request_read("mini"));
    if (kind == 2)
      CHECK(r.hub.send_raw(POLL_REQUEST.data(), POLL_REQUEST.size()));

    r.tp.accept_first_frame = false;
    r.tick(1000);
    CHECK(r.hub.in_flight());
    r.hub.on_message({pending, sizeof(pending)});
    r.hub.on_message({answer, sizeof(answer)});
    CHECK_EQ(r.hub.foreign_responses(), 2u);
    CHECK_EQ(r.hub.negative_responses(), 0u);
    CHECK_EQ(r.hub.responses_accepted(), 1u);
    CHECK_EQ(raw_responses, 0u);
    CHECK(r.hub.in_flight());

    r.tp.first_frame_accepted = true;
    r.hub.on_message({answer, sizeof(answer)});  // Before on_sent().
    CHECK_EQ(r.hub.responses_accepted(), 2u);
    CHECK_EQ(raw_responses, kind == 2 ? 1u : 0u);
    CHECK(!r.hub.in_flight());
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

TEST(uds_hub_foreign_answer_does_not_extend_deadline) {
  // UDS-RX-3: a RESP_VERDICT_NOT_OURS answer leaves P2 running from on_sent, for the scheduler's deadline
  // (poll) and the hub's own one (on-demand, raw) alike.
  for (unsigned kind : {0u, 1u, 2u}) {
    Rig r;
    r.hub.set_allow_active_services(true);
    r.hub.setup();
    if (kind == 1)
      CHECK(r.hub.request_read("other"));
    if (kind == 2)
      CHECK(r.hub.send_raw(POLL_REQUEST.data(), POLL_REQUEST.size()));
    r.tick(0);
    r.tp.complete_send();  // P2 runs from 0
    uds_test_now = 100;
    const uint8_t foreign[] = {0x62, 0xFF, 0xFF, 42};
    r.hub.on_message({foreign, sizeof(foreign)});
    CHECK_EQ(r.hub.foreign_responses(), 1u);
    r.tick(149);
    CHECK_EQ(r.hub.timeouts(), 0u);
    r.tick(150);
    CHECK_EQ(r.hub.timeouts(), 1u);
  }
}

TEST(uds_hub_foreign_reassembly_preserves_p2_star) {
  // UDS-RX-5: a foreign transfer must not shorten P2* for poll, on-demand or raw.
  for (unsigned kind : {0u, 1u, 2u}) {
    Rig r;
    r.hub.set_allow_active_services(true);
    r.hub.setup();
    if (kind == 1)
      CHECK(r.hub.request_read("other"));
    if (kind == 2)
      CHECK(r.hub.send_raw(POLL_REQUEST.data(), POLL_REQUEST.size()));
    r.tick(0);
    r.tp.complete_send();  // P2 runs from 0
    uds_test_now = 100;
    const uint8_t pending[] = {0x7F, 0x22, 0x78};
    r.hub.on_message({pending, sizeof(pending)});
    r.tp.rx_busy = true;
    r.tick(200);
    uds_test_now = 210;
    r.tp.rx_busy = false;
    const uint8_t foreign[] = {0x62, 0xFF, 0xFF, 42};
    r.hub.on_message({foreign, sizeof(foreign)});
    CHECK_EQ(r.hub.foreign_responses(), 1u);
    r.tick(350);
    CHECK_EQ(r.hub.timeouts(), 0u);
    r.tick(2099);
    CHECK_EQ(r.hub.timeouts(), 0u);
    r.tick(2100);
    CHECK_EQ(r.hub.timeouts(), 1u);
  }
}

TEST(uds_hub_ondemand_pending_extends_to_p2_star) {
  // UDS-RX-5 for the hub's own deadline: a 0x78 to an on-demand or raw request re-arms P2*.
  for (unsigned kind : {1u, 2u}) {
    Rig r;
    r.hub.set_allow_active_services(true);
    r.hub.setup();
    if (kind == 1)
      CHECK(r.hub.request_read("other"));
    else
      CHECK(r.hub.send_raw(POLL_REQUEST.data(), POLL_REQUEST.size()));
    r.tick(0);
    r.tp.complete_send();
    uds_test_now = 100;
    const uint8_t pending[] = {0x7F, 0x22, 0x78};
    r.hub.on_message({pending, sizeof(pending)});
    r.tick(2099);
    CHECK_EQ(r.hub.timeouts(), 0u);
    r.tick(2100);
    CHECK_EQ(r.hub.timeouts(), 1u);
    check_error(r.errors, "response timeout (on demand)");
  }
}

TEST(uds_hub_busy_ondemand_retries_byte_identical) {
  // UDS-TX-7 for a queued uds.read: BUSY keeps it at the head of the queue, unjudged.
  Rig r;
  r.hub.setup();
  CHECK(r.hub.request_read("other"));
  r.tp.busy = true;
  r.tick(1);
  CHECK(r.tp.sent.empty());
  CHECK_EQ(r.tp.attempts, 1u);
  CHECK_EQ(r.hub.queued(), 1u);
  CHECK_EQ(r.hub.requests_sent(), 0u);
  CHECK(r.errors.empty());
  r.tp.busy = false;
  r.tick(2);
  CHECK_EQ(r.tp.sent.size(), 1u);
  CHECK(!r.tp.sent.empty() && r.tp.sent[0] == std::vector<uint8_t>({0x22, 0x01, 0x02}));
  CHECK_EQ(r.hub.requests_sent(), 1u);
  CHECK_EQ(r.hub.queued(), 0u);
  CHECK(r.errors.empty());
  CHECK(!r.hub.warning);
}

TEST(uds_hub_warning_set_by_send_refusals_not_by_action_refusals) {
  // UDS-HLT-6: a raw request over isotp's capacity sets the warning at the action; the other
  // action-time refusals leave it clear (some raise a deferred on_error, counted after a tick).
  {
    Rig r;
    r.tp.capacity = 8;
    r.hub.set_allow_active_services(true);
    r.hub.setup();
    const uint8_t oversized[9] = {0x31};
    CHECK(!r.hub.send_raw(oversized, sizeof(oversized)));
    CHECK(r.hub.warning);
  }
  {
    Rig r(0);  // "mini" is not SAFE_READ
    r.hub.setup();
    CHECK(!r.hub.request_read("mini"));
    CHECK(!r.hub.request_read("unknown"));
    CHECK(!r.hub.request_execute("other"));  // allow_active_services: false
    const uint8_t raw[] = {0x22, 0, 0};
    CHECK(!r.hub.send_raw(raw, sizeof(raw)));
    for (unsigned i = 0; i < UDS_ONDEMAND_QUEUE; i++)
      CHECK(r.hub.request_read("other"));
    CHECK(!r.hub.request_read("other"));  // queue full
    CHECK(!r.hub.warning);
    CHECK(r.errors.empty());
    r.hub.call_loop();
    CHECK_EQ(r.errors.size(), 2u);  // unknown group, queue full; the SAFE_READ and flag refusals stay WARN-only
  }
  {
    Rig r;
    r.hub.set_allow_active_services(true);
    r.hub.setup();
    CHECK(!r.hub.request_execute("unknown"));  // allow_active_services: true, group not in the catalog
    const uint8_t raw[] = {0x22, 0, 0};
    CHECK(!r.hub.send_raw(raw, 0));
    CHECK(!r.hub.send_raw(raw, UDS_MAX_REQUEST + 1));
    CHECK(r.hub.send_raw(raw, sizeof(raw)));
    CHECK(!r.hub.send_raw(raw, sizeof(raw)));  // raw slot busy
    CHECK(!r.hub.warning);
    CHECK(r.errors.empty());
    r.hub.call_loop();
    CHECK(!r.hub.warning);
    CHECK_EQ(r.errors.size(), 4u);  // unknown group, size 0, size 33, slot busy
  }
}

TEST(uds_hub_transport_failure_while_sending_does_not_wait_for_p2) {
  Rig r;
  r.hub.setup();
  r.tick(0);
  uds_test_now = 500;
  r.hub.on_error(isotp::IsoTpError::TIMEOUT_FC);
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
TEST(uds_hub_wake_timer_idle_due_and_unchanged_target) {
  Rig r(GROUP_FLAG_SAFE_READ, 3, 10);
  r.hub.setup();
  auto *timer = r.hub.wake_timer();
  CHECK(timer != nullptr);
  if (timer == nullptr)
    return;

  r.tick(0);
  r.tp.complete_send();
  const uint8_t answer[] = {0x62, 0, 0, 42};
  r.hub.on_message({answer, sizeof(answer)});
  r.tick(1);
  CHECK(timer->active);
  CHECK_EQ(timer->delay_us, 9000u);
  r.tick(2);
  CHECK_EQ(timer->start_once_calls, 1u);
  const auto wakes = transport_loop_wakes;
  timer->expire();
  CHECK_EQ(transport_loop_wakes, wakes + 1);
  CHECK_EQ(r.tp.sent.size(), 1u);
  r.tick(10);
  CHECK_EQ(r.tp.sent.size(), 2u);
}

TEST(uds_hub_wake_timer_p2_and_p2_star) {
  for (bool polled : {true, false}) {
    Rig r;
    r.hub.setup();
    auto *timer = r.hub.wake_timer();
    CHECK(timer != nullptr);
    if (timer == nullptr)
      return;
    if (!polled)
      CHECK(r.hub.request_read("mini"));
    r.tick(1);
    CHECK(!timer->active);  // ISO-TP still owns the request's transmit wait.
    r.tp.complete_send();
    r.tick(2);
    CHECK(timer->active);
    CHECK_EQ(timer->delay_us, 149000u);
    r.tick(3);
    CHECK_EQ(timer->start_once_calls, 1u);
    const uint8_t pending[] = {0x7f, 0x22, 0x78};
    const auto wakes = transport_loop_wakes;
    r.hub.on_message({pending, sizeof(pending)});
    CHECK_EQ(transport_loop_wakes, wakes + 1);
    r.tick(4);
    CHECK(timer->active);
    CHECK_EQ(timer->delay_us, 1999000u);
    CHECK_EQ(timer->start_once_calls, 2u);
    r.tick(151);
    CHECK_EQ(r.hub.timeouts(), 0u);
    timer->expire();
    r.tick(2003);
    CHECK_EQ(r.hub.timeouts(), 1u);
  }
}

TEST(uds_hub_inline_reply_after_loop_wakes_next_pass) {
  Rig r(GROUP_FLAG_SAFE_READ, 3, 1);
  r.hub.setup();
  r.tick(0);
  const auto before_sent = transport_loop_wakes;
  r.tp.complete_send();
  CHECK_EQ(transport_loop_wakes, before_sent + 1);
  CHECK(!r.hub.wake_timer()->active);

  // The hub runs before the gateway drain in this pass and arms P2.
  r.tick(1);
  CHECK(r.hub.wake_timer()->active);
  const auto before_reply = transport_loop_wakes;
  const uint8_t answer[] = {0x62, 0, 0, 42};
  r.tp.consumer->on_message({answer, sizeof(answer)});
  CHECK_EQ(transport_loop_wakes, before_reply + 1);
  CHECK_EQ(r.hub.responses_accepted(), 1u);
  CHECK_EQ(r.tp.sent.size(), 1u);
  r.tick(2);
  CHECK_EQ(transport_loop_wakes, before_reply + 1);
  CHECK_EQ(r.tp.sent.size(), 2u);
}

TEST(uds_hub_callback_errors_wake_once_when_enabled) {
  for (bool enabled : {false, true}) {
    for (bool negative : {false, true}) {
      Rig r;
      r.hub.setup();
      r.tick(0);
      r.hub.set_enabled(enabled);
      const auto wakes = transport_loop_wakes;
      if (negative) {
        const uint8_t denied[] = {0x7f, 0x22, 0x31};
        r.tp.consumer->on_message({denied, sizeof(denied)});
      } else {
        r.tp.consumer->on_error(isotp::IsoTpError::TIMEOUT_FC);
      }
      CHECK_EQ(r.errors.size(), 1u);
      CHECK_EQ(transport_loop_wakes, wakes + (enabled ? 1u : 0u));
    }
  }
}

TEST(uds_hub_disabled_sent_and_accepted_reply_do_not_wake) {
  Rig r;
  r.hub.setup();
  r.tick(0);
  r.hub.set_enabled(false);
  const auto wakes = transport_loop_wakes;
  r.tp.complete_send();
  const uint8_t answer[] = {0x62, 0, 0, 42};
  r.tp.consumer->on_message({answer, sizeof(answer)});
  r.tick(1);
  CHECK_EQ(r.hub.responses_accepted(), 1u);
  CHECK_EQ(transport_loop_wakes, wakes);
}

TEST(uds_hub_port_abort_wakes_only_from_callback_when_enabled) {
  for (bool enabled : {false, true}) {
    for (bool from_callback : {false, true}) {
      Rig r;
      r.hub.setup();
      r.tick(0);
      r.tp.complete_send();
      r.tick(1);
      r.hub.set_enabled(enabled);
      const auto wakes = transport_loop_wakes;
      r.tp.health = PortHealth::BUS_OFF;
      if (from_callback)
        r.tp.consumer->on_error(isotp::IsoTpError::PORT_DOWN);
      r.tick(2);
      r.tp.consumer->on_error(isotp::IsoTpError::PORT_DOWN);
      check_error(r.errors, "CAN port down");
      CHECK_EQ(transport_loop_wakes, wakes + (enabled && from_callback ? 1u : 0u));
    }
  }
}

TEST(uds_hub_wake_timer_due_now_wakes_without_arming) {
  Rig r;
  r.hub.setup();
  const auto wakes = transport_loop_wakes;
  const auto arms = transport_timer_arm_attempts;
  r.hub.update_wake_timer_(false);
  CHECK_EQ(transport_loop_wakes, wakes + 1);
  CHECK_EQ(transport_timer_arm_attempts, arms);
}

TEST(uds_hub_busy_due_poll_does_not_wake_each_pass) {
  Rig r;
  r.hub.setup();
  r.tp.busy = true;
  const auto wakes = transport_loop_wakes;
  const auto arms = transport_timer_arm_attempts;
  r.tick(0);
  r.tick(1);
  CHECK_EQ(r.tp.attempts, 2u);
  CHECK_EQ(transport_loop_wakes, wakes);
  CHECK_EQ(transport_timer_arm_attempts, arms);
  r.tp.busy = false;
  r.tick(2);
  CHECK_EQ(r.tp.sent.size(), 1u);
}

TEST(uds_hub_wake_timer_listen_only_polled_hub_arms_none) {
  Rig r;
  r.tp.listen_only = true;
  r.hub.setup();
  const auto wakes = transport_loop_wakes;
  const auto arms = transport_timer_arm_attempts;
  for (uint32_t t = 0; t <= 5000; t += 500)
    r.tick(t);
  CHECK_EQ(r.tp.attempts, 0u);
  CHECK_EQ(transport_loop_wakes, wakes);
  CHECK_EQ(transport_timer_arm_attempts, arms);
  CHECK(!r.hub.loop_enabled);
}

TEST(uds_hub_wake_timer_stops_on_port_down_and_disable) {
  for (bool disable : {false, true}) {
    Rig r;
    r.hub.setup();
    auto *timer = r.hub.wake_timer();
    CHECK(timer != nullptr);
    if (timer == nullptr)
      return;
    r.tick(0);
    r.tp.complete_send();
    r.tick(1);
    CHECK(timer->active);
    if (disable) {
      r.hub.set_enabled(false);
      CHECK(!timer->active);
    } else {
      r.tp.health = PortHealth::BUS_OFF;
    }
    r.tick(2);
    CHECK(!timer->active);
    CHECK_EQ(timer->start_once_calls, 1u);
    if (disable) {
      r.tick(150);
      CHECK_EQ(r.hub.timeouts(), 1u);
    }
  }
}

TEST(uds_hub_wake_timer_failure_falls_back_to_polling) {
  for (bool create_failure : {false, true}) {
    Rig r(GROUP_FLAG_SAFE_READ, 3, 1);
    reject_create = create_failure;
    r.hub.setup();
    reject_create = false;
    auto *timer = r.hub.wake_timer();
    CHECK_EQ(timer == nullptr, create_failure);
    if (timer != nullptr)
      timer->reject_start = true;
    const auto wakes = transport_loop_wakes;
    const auto arms = transport_timer_arm_attempts;
    r.tick(0);
    r.tp.complete_send();
    r.tick(0);
    const uint8_t answer[] = {0x62, 0, 0, 42};
    r.hub.on_message({answer, sizeof(answer)});
    r.tick(16);
    r.tp.complete_send();
    r.tick(17);
    CHECK_EQ(r.tp.sent.size(), 2u);
    CHECK_EQ(uds_level_logs('W', "using normal loop polling"), 1u);
    CHECK_EQ(transport_loop_wakes, wakes + 3);  // Two sends completed and one response accepted.
    CHECK_EQ(transport_timer_arm_attempts, arms + (create_failure ? 0u : 1u));
  }
}

TEST(uds_hub_wake_timer_requires_resolved_poll_table) {
  Rig never(GROUP_FLAG_SAFE_READ, 3, UDS_INTERVAL_NEVER);
  never.hub.setup();
  CHECK(never.hub.wake_timer() == nullptr);

  Rig bad_catalog;
  bad_catalog.blob[0] ^= 0xff;
  bad_catalog.hub.setup();
  bad_catalog.tick(1);
  CHECK(bad_catalog.hub.wake_timer() == nullptr);
}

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
  // Only the scheduled poll leaves; nothing dropped while down is replayed.
  CHECK_EQ(r.tp.sent.size(), 1u);
  CHECK(!r.tp.sent.empty() && r.tp.sent[0] == POLL_REQUEST);
  r.tp.complete_send();
  const uint8_t answer[] = {0x62, 0, 0, 42};
  r.hub.on_message({answer, sizeof(answer)});
  r.tick(26);
  r.tick(500);
  CHECK_EQ(r.tp.sent.size(), 1u);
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
  hub.use_bindings(1);
  hub.use_polls(0);
  hub.add_sensor_binding("mini", "value", 0, 0, &value);
  hub.setup();
  value.state = 37;
  const auto publishes = value.publishes;
  tp.health = PortHealth::BUS_OFF;
  hub.call_loop();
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
  hub.use_bindings(2);
  hub.use_polls(1);
  hub.add_sensor_binding("mini", "value", 0, 1000, &polled);
  hub.add_sensor_binding("mini", "value", 0, UDS_INTERVAL_NEVER, &ondemand);
  hub.setup();
  polled.state = 42;
  ondemand.state = 37;
  tp.health = PortHealth::BUS_OFF;
  hub.call_loop();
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
  // Only the scheduled poll leaves; nothing dropped while down is replayed.
  CHECK_EQ(r.tp.sent.size(), 1u);
  CHECK(!r.tp.sent.empty() && r.tp.sent[0] == POLL_REQUEST);
  r.tp.complete_send();
  const uint8_t answer[] = {0x62, 0, 0, 42};
  r.hub.on_message({answer, sizeof(answer)});
  r.tick(26);
  r.tick(500);
  CHECK_EQ(r.tp.sent.size(), 1u);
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
TEST(uds_hub_listen_only_read_refuses_once_without_retry) {
  Rig r(GROUP_FLAG_SAFE_READ, 3, UDS_INTERVAL_NEVER);
  r.tp.listen_only = true;
  r.hub.setup();
  r.tick(0);
  CHECK(r.errors.empty());
  CHECK(!r.hub.request_read("mini"));
  CHECK(r.errors.empty());
  for (uint32_t t = 0; t <= 5000; t += 50) {
    r.tick(t);
    CHECK(!r.hub.warning);
    CHECK_EQ(r.hub.queued(), 0u);
    CHECK_EQ(r.tp.attempts, 0u);
    CHECK_EQ(r.tp.sends_refused(), 0u);
  }
  CHECK_EQ(r.hub.warning_sets, 0u);
  CHECK_EQ(uds_level_logs('W', "CAN port"), 0u);
  check_error(r.errors, "CAN port listen-only; request refused, no transmission");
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

// Acceptance cases of docs/uds-spec.md: the checked-in fictional mini catalog, the production hub, and the
// existing ESPHome/isotp boundary. No locally copied scheduler, decoder or knob defaults.
namespace {
constexpr const char *VOLTAGE = "DT_Mini_Voltage";
constexpr const char *MAXIMUM = "DT_Mini_Voltage_Maximum_Cell";
constexpr const char *MINIMUM = "DT_Mini_Voltage_Minimum_Cell";
constexpr const char *GUARDED = "DT_Mini_Guarded_Block";
constexpr const char *ROUTINE = "RT_Mini_Routine_Start";
const std::vector<uint8_t> VOLTAGE_RESPONSE{0x62, 1, 1, 0x03, 0xE8, 0x07, 0xD0};

std::vector<uint8_t> mini_blob(const char *name = "../uds/fixtures/mini.dcat") {
  std::FILE *f = std::fopen(name, "rb");
  CHECK(f != nullptr);
  std::vector<uint8_t> bytes;
  if (f == nullptr)
    return bytes;
  int byte;
  while ((byte = std::fgetc(f)) != EOF)
    bytes.push_back(byte);
  std::fclose(f);
  return bytes;
}

struct MiniRig {
  std::vector<uint8_t> blob{mini_blob()};
  isotp::IsoTpProtocol tp;
  Hub hub{&tp};
  sensor::Sensor value;
  std::vector<UdsError> errors;
  explicit MiniRig(uint32_t interval = 0) {
    uds_test_now = 0;
    transport_timer_now_us = [] { return uds_test_now * uint64_t{1000}; };
    uds_test_logs.clear();
    uds_test_log_levels.clear();
    hub.set_log_name("mini_hub");
    hub.set_catalog_embedded(blob.data(), blob.size());
    hub.use_bindings(24);
    hub.use_text_slots(4);
    hub.use_polls(9);
    hub.add_sensor_binding(VOLTAGE, MAXIMUM, 0, interval, &value);
    hub.add_on_error_callback([this](UdsError e) { errors.push_back(e); });
  }
  void tick(uint32_t now) {
    uds_test_now = now;
    hub.pass();
  }
  void answer(const std::vector<uint8_t> &bytes = VOLTAGE_RESPONSE) {
    hub.on_message({bytes.data(), static_cast<uint16_t>(bytes.size())});
  }
  void read() {
    CHECK(hub.request_read(VOLTAGE));
    hub.call_loop();
    tp.complete_send();
  }
};

// Snapshot every public counter, so "only" checks cannot overlook a sibling counter.
std::vector<uint32_t> counters(const UdsHub &h) {
  return {h.requests_sent(),     h.responses_accepted(), h.timeouts(),          h.negative_responses(),
          h.decode_unmatched(),  h.groups_suspended(),   h.foreign_responses(), h.short_responses(),
          h.partial_responses(), h.fields_uncovered(),   h.last_nrc()};
}
}  // namespace

TEST(uds_hub_active_default_refuses_execute_and_raw) {
  MiniRig r;
  r.hub.setup();
  CHECK(!r.hub.request_execute(ROUTINE));
  const uint8_t raw[] = {0x31, 1, 3, 0};
  CHECK(!r.hub.send_raw(raw, sizeof(raw)));
  r.tick(0);
  r.tick(10000);
  CHECK_EQ(r.tp.attempts, 0u);
  CHECK_EQ(r.hub.queued(), 0u);
  CHECK(r.errors.empty());
  CHECK_EQ(uds_level_logs('W', "this hub sets allow_active_services: false"), 2u);
}

TEST(uds_hub_active_refused_again_at_send) {
  // The send-side gate on its own: both actions were queued while allowed, then the flag dropped.
  MiniRig r;
  r.hub.set_allow_active_services(true);
  r.hub.setup();
  CHECK(r.hub.request_execute(ROUTINE));
  const uint8_t raw[] = {0x31, 1, 3, 0};
  CHECK(r.hub.send_raw(raw, sizeof(raw)));
  r.hub.set_allow_active_services(false);
  r.tick(0);
  r.tick(1);
  r.tick(10000);
  CHECK_EQ(r.tp.attempts, 0u);
  CHECK_EQ(r.hub.queued(), 0u);
  CHECK_EQ(r.errors.size(), 2u);
  for (const auto &e : r.errors) {
    CHECK_EQ(std::string(e.what), std::string("active services disabled; request refused, no transmission"));
    CHECK_EQ(e.nrc, 0);
  }
  CHECK(r.hub.warning);
}

TEST(uds_hub_group_outside_selected_ecu_refused) {
  MiniRig r;
  r.blob = mini_blob("../uds/fixtures/mini-multi.dcat");
  r.hub.set_catalog_embedded(r.blob.data(), r.blob.size());
  r.hub.set_ecu_name("MINI_SECOND");
  r.hub.setup();
  r.hub.send_group_(0);  // Valid catalog group, but belongs to MINI rather than MINI_SECOND.
  CHECK_EQ(r.tp.attempts, 0u);
  check_error(r.errors, "group outside resolved ECU; request refused, no transmission");
  r.errors.clear();
  r.hub.send_group_(0xFFFF);
  CHECK_EQ(r.tp.attempts, 0u);
  check_error(r.errors, "group index outside catalog; request refused, no transmission");
}

TEST(uds_hub_queue_limits_and_priority) {
  MiniRig r(1000);
  r.hub.set_allow_active_services(true);
  r.hub.setup();
  for (unsigned i = 0; i < 4; i++)
    CHECK(r.hub.request_read(VOLTAGE));
  CHECK(!r.hub.request_read(VOLTAGE));
  const uint8_t raw[] = {0x22, 0xF1, 0x90};
  CHECK(r.hub.send_raw(raw, sizeof(raw)));
  const uint8_t rejected[] = {0x31, 1, 3, 0};
  CHECK(!r.hub.send_raw(rejected, sizeof(rejected)));
  CHECK_EQ(r.hub.queued(), 5u);
  CHECK(r.errors.empty());
  r.tick(0);
  CHECK(r.tp.sent[0] == std::vector<uint8_t>(raw, raw + sizeof(raw)));
  r.answer({0x62, 0xF1, 0x90, 'M', 'I', 'N', 'I'});
  for (unsigned i = 1; i <= 4; i++) {
    r.tick(i);
    CHECK_EQ(r.tp.sent.size(), i + 1u);
    CHECK_EQ(r.hub.queued(), 5u - i);
    CHECK(r.tp.sent.back() == std::vector<uint8_t>({0x22, 1, 1}));
    r.answer();
  }
  // At t=1 the due poll takes its turn. The four FIFO entries follow.
  CHECK_EQ(r.hub.queued(), 1u);
  r.tick(5);
  CHECK_EQ(r.tp.sent.size(), 6u);
  CHECK_EQ(r.hub.queued(), 0u);
  r.answer();
  r.tick(6);
  CHECK_EQ(r.tp.sent.size(), 6u);
  for (const auto &bytes : r.tp.sent) {
    CHECK(bytes != std::vector<uint8_t>({0x22, 3, 0x18}));
    CHECK(bytes != std::vector<uint8_t>(rejected, rejected + sizeof(rejected)));
  }
  CHECK_EQ(r.errors.size(), 2u);
  CHECK_EQ(uds_level_logs('W', "queue full"), 1u);
  CHECK_EQ(uds_level_logs('W', "already queued"), 1u);
}

TEST(uds_hub_disabled_drops_and_refuses_actions) {
  MiniRig r(1000);
  r.hub.set_allow_active_services(true);
  r.hub.setup();
  CHECK(r.hub.request_execute(ROUTINE));
  CHECK(r.hub.request_read(VOLTAGE));
  const uint8_t raw[] = {0x22, 0xF1, 0x90};
  CHECK(r.hub.send_raw(raw, sizeof(raw)));
  CHECK_EQ(r.hub.queued(), 3u);
  r.hub.set_enabled(false);
  CHECK_EQ(r.hub.queued(), 0u);
  // The drop raises no on_error; one WARN carries the count.
  CHECK_EQ(uds_level_logs('W', "3 queued action(s) dropped"), 1u);
  CHECK(!r.hub.request_execute(ROUTINE));
  CHECK(!r.hub.request_read(VOLTAGE));
  CHECK(!r.hub.send_raw(raw, sizeof(raw)));
  CHECK_EQ(uds_level_logs('W', "hub disabled; request refused"), 3u);
  r.hub.set_enabled(false);  // Repeated disable keeps the queue empty and logs no second drop.
  CHECK_EQ(uds_level_logs('W', "queued action(s) dropped"), 1u);
  for (uint32_t t = 0; t <= 10000; t += 100)
    r.tick(t);
  CHECK_EQ(r.tp.attempts, 0u);
  CHECK_EQ(r.hub.queued(), 0u);
  r.hub.set_enabled(true);
  r.tick(10001);
  CHECK_EQ(r.tp.sent.size(), 1u);
  CHECK(!r.tp.sent.empty() && r.tp.sent[0] == std::vector<uint8_t>({0x22, 1, 1}));
  r.answer();
  r.tick(10002);
  CHECK_EQ(r.tp.sent.size(), 1u);  // No replay of the dropped read, execute or raw.
  CHECK(r.errors.empty());
}

TEST(uds_hub_superseded_reassembly_keeps_request_pending) {
  MiniRig r(1000);
  r.hub.setup();
  r.tick(0);
  r.tp.complete_send();
  r.hub.on_error(isotp::IsoTpError::RX_SUPERSEDED);
  r.answer();
  r.tick(1);
  CHECK_EQ(r.hub.responses_accepted(), 1u);
  CHECK_EQ(r.value.state, 2.5f);
  CHECK(r.errors.empty());
}

TEST(uds_hub_disable_does_not_cancel_in_flight) {
  MiniRig r(1000);
  r.hub.setup();
  r.tick(0);
  r.tp.complete_send();
  r.hub.set_enabled(false);
  r.answer();
  r.tick(1);
  CHECK_EQ(r.hub.responses_accepted(), 1u);
  CHECK_EQ(r.value.state, 2.5f);
  r.tick(10000);
  CHECK_EQ(r.tp.attempts, 1u);
  CHECK(r.errors.empty());
}

TEST(uds_hub_guarded_execute_refused_without_session) {
  MiniRig r;
  Catalog cat;
  CHECK(cat.open(r.blob.data(), r.blob.size()));
  uint32_t gi = 0;
  CHECK(cat.find(GUARDED, NameKind::NAME_KIND_GROUP, &gi));
  GroupView group;
  CHECK(cat.group(gi, &group));
  CHECK((group.flags & GROUP_FLAG_NEEDS_SESSION) != 0);
  CHECK((group.flags & GROUP_FLAG_NEEDS_SECURITY) != 0);
  r.hub.set_allow_active_services(true);
  r.hub.setup();
  CHECK(!r.hub.request_execute(GUARDED));
  CHECK_EQ(r.hub.queued(), 0u);
  CHECK(r.errors.empty());
  r.tick(0);
  check_error(r.errors, "group requires session or security access; request refused, no transmission");
  r.tick(10000);
  CHECK_EQ(r.tp.attempts, 0u);
  CHECK(r.hub.warning);
}

TEST(uds_hub_session_and_security_flags_each_refuse_read_execute_and_poll) {
  for (uint16_t flag : {GROUP_FLAG_NEEDS_SESSION, GROUP_FLAG_NEEDS_SECURITY}) {
    Rig r(GROUP_FLAG_SAFE_READ | flag);
    r.hub.set_allow_active_services(true);
    r.hub.setup();
    CHECK(!r.hub.request_read("mini"));
    CHECK(!r.hub.request_execute("mini"));
    CHECK_EQ(r.hub.queued(), 0u);
    r.tick(0);
    r.tick(10000);
    r.tick(10001);
    CHECK_EQ(r.tp.attempts, 0u);
    CHECK_EQ(r.hub.groups_suspended(), 1u);
    CHECK_EQ(r.errors.size(), 3u);
    for (const auto &e : r.errors)
      CHECK_EQ(std::string(e.what), "group requires session or security access; request refused, no transmission");
  }
}

TEST(uds_hub_forged_safe_read_catalog_is_refused) {
  for (uint8_t sid : {0x2E, 0x31}) {
    MiniRig r(1000);
    // Hand-edit the fictional mini blob with a valid CRC, matching SID/request and a forged bit.
    const uint32_t off = load_u32(r.blob.data() + 0x1C);
    const uint32_t req = load_u32(r.blob.data() + off + 4);
    r.blob[off + 9] = sid;
    r.blob[req] = sid;
    udstest::fix_crc(r.blob);
    Catalog crafted;
    CHECK(crafted.open(r.blob.data(), r.blob.size()));
    r.hub.set_allow_active_services(true);
    r.hub.setup();
    CHECK(!r.hub.catalog_ready());
    CHECK(!r.hub.request_read(VOLTAGE));
    r.tick(0);
    r.tick(10000);
    CHECK_EQ(r.tp.attempts, 0u);
    CHECK_EQ(uds_level_logs('W', "DT_Mini_Voltage"), 1u);
    CHECK_EQ(uds_level_logs('W', "SAFE_READ"), 1u);
  }
}

TEST(uds_hub_idle_and_unrelated_frames_only_count_their_event) {
  MiniRig r;
  r.hub.setup();
  auto expected = counters(r.hub);
  r.answer();
  expected[6]++;
  CHECK(counters(r.hub) == expected);
  CHECK_EQ(r.value.publishes, 0u);
  CHECK(!r.hub.warning);
  r.read();
  r.hub.status_set_warning();
  expected = counters(r.hub);
  r.answer({0x62, 0xFF, 0xFF, 1});
  expected[6]++;
  CHECK(counters(r.hub) == expected);
  r.answer({0x62, 1});
  expected[7]++;
  CHECK(counters(r.hub) == expected);
  CHECK(r.hub.warning);
  r.tick(149);
  CHECK(r.errors.empty());
  r.answer();
  expected[1]++;
  CHECK(counters(r.hub) == expected);
  CHECK(!r.hub.warning);
  r.tick(150);
  CHECK_EQ(r.hub.timeouts(), 0u);
  CHECK_EQ(r.value.state, 2.5f);
}

TEST(uds_hub_pending_sixth_answer_fails) {
  MiniRig r(1000);
  r.hub.setup();
  r.tick(0);
  r.tp.complete_send();
  for (unsigned i = 1; i <= 5; i++) {
    r.answer({0x7F, 0x22, 0x78});
    CHECK(r.errors.empty());
    CHECK_EQ(r.hub.negative_responses(), i);
    CHECK_EQ(r.hub.last_nrc(), 0x78);
    CHECK_EQ(r.tp.attempts, 1u);
  }
  r.answer({0x7F, 0x22, 0x78});
  check_error(r.errors, "too many 'response pending' answers", 0x78);
  CHECK_EQ(r.hub.negative_responses(), 6u);
  CHECK_EQ(r.hub.timeouts(), 0u);
  CHECK(r.hub.warning);
}

TEST(uds_hub_denied_suspends_only_polled_group) {
  // Unguarded groups still treat denied NRCs as permanent; guarded groups must never send.
  for (uint8_t nrc : {0x31, 0x33, 0x35}) {
    for (bool polled : {false, true}) {
      MiniRig r(polled ? 1000 : 0);
      r.hub.set_allow_active_services(true);
      r.hub.setup();
      CHECK(!r.hub.request_execute(GUARDED));
      r.tick(0);
      check_error(r.errors, "group requires session or security access; request refused, no transmission");
      r.errors.clear();
      if (!polled)
        CHECK(r.hub.request_read(VOLTAGE));
      r.tick(0);
      r.value.state = 42;
      r.answer({0x7F, 0x22, nrc});
      check_error(r.errors, "group unsupported", nrc);
      CHECK(r.hub.warning);
      CHECK_EQ(r.hub.groups_suspended(), polled ? 1u : 0u);
      r.tick(1);
      CHECK(std::isnan(r.value.state));
      for (uint32_t t : {1000, 100000, 1000000})
        r.tick(t);
      CHECK_EQ(r.tp.attempts, 1u);
      if (!polled) {
        CHECK(r.hub.request_read(VOLTAGE));
        r.tick(1000001);
        CHECK_EQ(r.tp.attempts, 2u);
      }
    }
  }
}

TEST(uds_hub_busy_nrc_is_failure_as_is) {
  // S4 D2 (#192): kept and documented; the `_as_is` name predates that decision
  for (uint8_t nrc : {0x21, 0x22, 0x10}) {
    MiniRig r(1000);
    r.hub.set_max_consecutive_failures(2);
    r.hub.setup();
    r.tick(0);
    r.answer({0x7F, 0x22, nrc});
    check_error(r.errors, "negative response", nrc);
    CHECK_EQ(r.hub.poll_entry().consecutive_failures, 1u);
    CHECK_EQ(r.hub.poll_entry().next_due_ms, 2000u);
    r.tick(1999);
    CHECK_EQ(r.tp.attempts, 1u);
    r.tick(2000);
    CHECK_EQ(r.tp.attempts, 2u);
    r.answer({0x7F, 0x22, nrc});
    r.tick(2001);
    CHECK_EQ(r.hub.poll_entry().consecutive_failures, 2u);
    CHECK(std::isnan(r.value.state));
    CHECK_EQ(r.value.publishes, 1u);
    CHECK_EQ(r.hub.negative_responses(), 2u);
    CHECK_EQ(r.hub.last_nrc(), nrc);
  }
}

TEST(uds_hub_raw_success_does_not_decode_bindings) {
  MiniRig r;
  r.hub.set_allow_active_services(true);
  r.hub.setup();
  r.read();
  r.answer();
  r.tick(0);
  CHECK_EQ(r.value.state, 2.5f);
  const auto publishes = r.value.publishes;
  const uint8_t raw[] = {0x22, 1, 1};
  CHECK(r.hub.send_raw(raw, sizeof(raw)));
  r.tick(1);
  auto expected = counters(r.hub);
  r.answer({0x62, 1, 1, 0xFF, 0xFF, 0xFF, 0xFF});
  expected[1]++;
  CHECK(counters(r.hub) == expected);
  r.tick(2);
  CHECK_EQ(r.value.publishes, publishes);
  CHECK_EQ(r.value.state, 2.5f);
}

TEST(uds_hub_transport_errors_idle_and_direct_port_down) {
  MiniRig r(1000);
  r.hub.setup();
  const auto before = counters(r.hub);
  r.hub.on_error(isotp::IsoTpError::TIMEOUT_FC);
  r.hub.on_error(isotp::IsoTpError::PORT_DOWN);
  CHECK(counters(r.hub) == before);
  CHECK(r.errors.empty());
  CHECK(!r.hub.warning);
  r.tick(0);
  const auto entry = r.hub.poll_entry();
  r.hub.on_error(isotp::IsoTpError::PORT_DOWN);
  check_error(r.errors, "CAN port down");
  CHECK_EQ(r.hub.poll_entry().consecutive_failures, entry.consecutive_failures);
  CHECK_EQ(r.hub.poll_entry().next_due_ms, entry.next_due_ms);
  CHECK_EQ(r.hub.timeouts(), 0u);
  r.hub.on_error(isotp::IsoTpError::PORT_DOWN);
  CHECK_EQ(r.errors.size(), 1u);
}

TEST(uds_hub_partial_counts_once_until_covered_again) {
  MiniRig r;
  sensor::Sensor tail;
  r.hub.add_sensor_binding(VOLTAGE, MINIMUM, 0, 0, &tail);
  r.hub.setup();
  for (unsigned i = 0; i < 2; i++) {
    r.read();
    const auto wakes = transport_loop_wakes;
    r.answer({0x62, 1, 1, 0x03, 0xE8});
    CHECK_EQ(transport_loop_wakes, wakes + 1);
    r.tick(i);
    CHECK_EQ(r.hub.partial_responses(), i + 1u);
    CHECK_EQ(r.hub.responses_accepted(), i + 1u);
    CHECK_EQ(r.hub.fields_uncovered(), 1u);
    CHECK_EQ(r.hub.decode_unmatched(), 0u);
    CHECK_EQ(tail.publishes, 1u);
    CHECK(std::isnan(tail.state));
    CHECK_EQ(r.value.state, 2.5f);
    CHECK_EQ(uds_level_logs('W', "past the end"), 1u);
  }
  r.read();
  r.answer();
  r.tick(2);
  CHECK_EQ(tail.state, 3.5f);
  CHECK_EQ(tail.publishes, 2u);
  r.hub.dump_config();
  CHECK_EQ(uds_level_logs('C', "Partial responses: 2 (0 binding(s)"), 1u);
  r.read();
  r.answer({0x62, 1, 1});
  r.tick(3);
  r.hub.dump_config();
  CHECK_EQ(uds_level_logs('C', "Partial responses: 3 (2 binding(s)"), 1u);
  CHECK_EQ(r.hub.fields_uncovered(), 3u);             // New episode for tail, first episode for maximum.
  CHECK_EQ(uds_level_logs('W', "past the end"), 2u);  // Once per name per run.
}

TEST(uds_hub_text_ascii_hex_and_unmatched) {
  MiniRig r;
  text_sensor::TextSensor ascii, hex, state;
  r.hub.add_text_binding("DT_Mini_VIN", "PRES_Mini_VIN_4Byte", 0, 0, &ascii);
  r.hub.add_text_binding("DT_Mini_Serial", "PRES_Mini_Hex_2Byte", 0, 0, &hex);
  r.hub.add_text_binding("DT_Mini_Contactor_State", "PRES_Mini_State", 0, 0, &state);
  r.hub.setup();
  CHECK(r.hub.request_read("DT_Mini_VIN"));
  r.tick(0);
  r.answer({0x62, 0xF1, 0x90, 'M', 'I', 'N', 'I'});
  r.tick(1);
  CHECK_EQ(ascii.state, std::string("MINI"));
  CHECK(r.hub.request_read("DT_Mini_Serial"));
  r.tick(2);
  r.answer({0x62, 0xF1, 0x8C, 0xAB, 0x0C});
  r.tick(3);
  CHECK_EQ(hex.state, std::string("AB0C"));
  CHECK(r.hub.request_read("DT_Mini_Contactor_State"));
  r.tick(4);
  r.answer({0x62, 0xD0, 0, 1});  // No enum row for 1.
  r.tick(5);
  CHECK_EQ(state.state, std::string(""));
  CHECK_EQ(r.hub.decode_unmatched(), 1u);
  CHECK(r.hub.request_read("DT_Mini_Contactor_State"));
  r.tick(6);
  r.answer({0x62, 0xD0, 0, 0xFF});  // INVALID row with text "SNA".
  r.tick(7);
  CHECK_EQ(state.state, std::string("SNA"));
  // What this INVALID-row text does to decode_unmatched (nothing) is pinned by
  // uds_hub_invalid_row_text_not_unmatched_as_is; here the counter is checked relative to it.
  const uint32_t unmatched = r.hub.decode_unmatched();
  CHECK(r.hub.request_read("DT_Mini_Contactor_State"));
  r.tick(8);
  r.answer({0x62, 0xD0, 0, 2});  // TEXT row: not unmatched.
  r.tick(9);
  CHECK_EQ(state.state, std::string("closed"));
  CHECK_EQ(r.hub.decode_unmatched(), unmatched);
  r.read();
  r.answer({0x62, 1, 1, 0xFF, 0xFF, 0, 0});
  r.tick(10);
  CHECK(std::isnan(r.value.state));
  CHECK_EQ(r.hub.decode_unmatched(), unmatched + 1);
  CHECK(r.errors.empty());
}

TEST(uds_hub_invalid_row_text_not_unmatched_as_is) {
  // S4 D13 (#192): kept and documented; the `_as_is` name predates that decision
  // UDS-RX-15: an INVALID scale row with text publishes the text and does not count
  // decode_unmatched, as the comment in decode_text_ says.
  MiniRig r;
  text_sensor::TextSensor state;
  r.hub.add_text_binding("DT_Mini_Contactor_State", "PRES_Mini_State", 0, 0, &state);
  r.hub.setup();
  CHECK(r.hub.request_read("DT_Mini_Contactor_State"));
  r.tick(0);
  r.answer({0x62, 0xD0, 0, 0xFF});  // INVALID row with text "SNA".
  r.tick(1);
  CHECK_EQ(state.state, std::string("SNA"));
  CHECK_EQ(r.hub.responses_accepted(), 1u);
  CHECK_EQ(r.hub.decode_unmatched(), 0u);
}

TEST(uds_hub_publish_budget_and_value_event) {
  MiniRig r;
  sensor::Sensor values[19];
  for (auto &s : values)
    r.hub.add_sensor_binding(VOLTAGE, MAXIMUM, 0, 0, &s);
  unsigned callbacks = 0;
  r.hub.add_on_value_callback([&](UdsValue v) {
    callbacks++;
    CHECK_EQ(std::string(v.field), std::string(MAXIMUM));
    CHECK_EQ(std::string(v.unit), std::string("V"));
    CHECK_EQ(std::string(v.text), std::string(""));
    CHECK_EQ(v.value, 2.5f);
    CHECK(v.valid);
  });
  r.hub.setup();
  r.read();
  r.answer();
  CHECK_EQ(callbacks, 0u);
  CHECK_EQ(r.value.publishes, 0u);
  for (const auto &s : values)
    CHECK_EQ(s.publishes, 0u);
  for (unsigned want : {8u, 16u, 20u}) {
    const auto wakes = transport_loop_wakes;
    r.hub.call_loop();
    CHECK_EQ(transport_loop_wakes, wakes + (want < 20u ? 1u : 0u));
    CHECK_EQ(callbacks, want);
    unsigned publishes = r.value.publishes;
    for (const auto &s : values)
      publishes += s.publishes;
    CHECK_EQ(publishes, want);
  }
  r.hub.call_loop();
  CHECK_EQ(callbacks, 20u);
  for (const auto &s : values)
    CHECK_EQ(s.publishes, 1u);
}

TEST(uds_hub_poll_table_deduplicates_minimum_and_skips_never) {
  MiniRig r(20000);
  sensor::Sensor faster, never, missing;
  r.hub.add_sensor_binding(VOLTAGE, MINIMUM, 0, 10000, &faster);
  r.hub.add_sensor_binding(VOLTAGE, MAXIMUM, 0, 0, &never);
  r.hub.add_sensor_binding(GUARDED, "PRES_Mini_Voltage_2Byte", 0, 0, &never);
  r.hub.add_sensor_binding(GUARDED, "vanished", 0, 1, &missing);
  r.hub.setup();
  CHECK_EQ(r.hub.poll_count(), 1u);
  CHECK_EQ(r.hub.entry(0).interval_ms, 10000u);
  r.tick(0);
  CHECK_EQ(r.tp.attempts, 1u);
  r.answer();
  r.tick(9999);
  CHECK_EQ(r.tp.attempts, 1u);
  r.tick(10000);
  CHECK_EQ(r.tp.attempts, 2u);
}

TEST(uds_hub_ondemand_recovery_rearms_polled_unavailability) {
  Rig r;
  r.hub.setup();
  auto timeout = [&] {
    const uint32_t due = r.hub.poll_entry().next_due_ms;
    r.tick(due);
    r.tp.complete_send();
    r.tick(due + 150);
    r.tick(due + 151);
  };
  r.sensor.state = 7;
  timeout();
  timeout();
  CHECK_EQ(r.sensor.state, 7);
  timeout();
  CHECK(std::isnan(r.sensor.state));

  const auto before = r.hub.poll_entry();
  CHECK(r.hub.request_read("mini"));
  r.tick(uds_test_now + 100);
  r.tp.complete_send();
  const uint8_t answer[] = {0x62, 0, 0, 42};
  r.hub.on_message({answer, sizeof(answer)});
  r.tick(uds_test_now + 1);
  CHECK_EQ(r.sensor.state, 42);
  CHECK_EQ(r.hub.poll_entry().next_due_ms, before.next_due_ms);
  CHECK_EQ(r.hub.poll_entry().backoff_ms, before.backoff_ms);
  timeout();
  timeout();
  CHECK_EQ(r.sensor.state, 42);
  timeout();
  CHECK(std::isnan(r.sensor.state));
}

TEST(uds_hub_large_interval_retries_at_sixty_seconds_as_is) {
  // S4 D5 (#192): kept and documented; the `_as_is` name predates that decision
  for (uint32_t interval : {30001u, 90000u}) {
    MiniRig r(interval);
    r.hub.setup();
    r.tick(0);
    r.tp.complete_send();
    r.tick(150);
    check_error(r.errors, "response timeout");
    CHECK_EQ(r.hub.poll_entry().next_due_ms, 60150u);
    r.tick(60149);
    CHECK_EQ(r.tp.attempts, 1u);
    r.tick(60150);
    CHECK_EQ(r.tp.attempts, 2u);
  }
}

TEST(uds_hub_corrupt_catalog_inert_and_dump_reason) {
  MiniRig r(1000);
  r.blob[0] ^= 1;
  r.value.state = 42;
  r.hub.setup();
  CHECK(!r.hub.is_failed());
  CHECK(r.hub.error);
  CHECK(!r.hub.catalog_ready());
  CHECK(std::isnan(r.value.state));
  CHECK_EQ(r.value.publishes, 1u);
  CHECK_EQ(uds_level_logs('E', "not a valid .dcat blob"), 1u);
  CHECK(!r.hub.request_read(VOLTAGE));
  CHECK(r.errors.empty());
  r.tick(10000);
  check_error(r.errors, "catalog or ECU unavailable; request refused, no transmission");
  CHECK_EQ(r.tp.attempts, 0u);
  uds_test_logs.clear();
  uds_test_log_levels.clear();
  r.hub.dump_config();
  CHECK_EQ(uds_test_logs.front(), std::string("UDS client 'mini_hub':"));
  CHECK_EQ(uds_level_logs('E', "Catalog UNAVAILABLE: not a valid .dcat blob"), 1u);
  CHECK_EQ(uds_level_logs('E', "This hub sends nothing"), 1u);
}

TEST(uds_hub_crc_mismatch_uses_catalog_and_missing_name_is_nan) {
  MiniRig r(1000);
  sensor::Sensor vanished, beyond;
  vanished.state = 42;
  beyond.state = 42;
  r.hub.add_sensor_binding(VOLTAGE, "vanished", 0, 1000, &vanished);
  r.hub.add_sensor_binding(VOLTAGE, MAXIMUM, 1, 1000, &beyond);
  r.hub.set_expected_crc(load_u32(r.blob.data() + 0x10) ^ 1);
  r.hub.setup();
  CHECK(r.hub.catalog_ready());
  CHECK(!r.hub.is_failed());
  CHECK_EQ(uds_level_logs('W', "differs from"), 1u);
  CHECK_EQ(uds_level_logs('W', "unresolved: field 'vanished'"), 1u);
  CHECK_EQ(uds_level_logs('W', "array element outside catalog repeat count"), 1u);
  r.tick(0);
  CHECK_EQ(r.tp.attempts, 1u);
  CHECK(std::isnan(vanished.state));
  CHECK_EQ(vanished.publishes, 1u);
  CHECK(std::isnan(beyond.state));
  CHECK_EQ(beyond.publishes, 1u);
  r.answer();
  r.tick(1);
  CHECK_EQ(r.value.state, 2.5f);
  CHECK_EQ(vanished.publishes, 1u);
  CHECK_EQ(beyond.publishes, 1u);
  r.hub.dump_config();
  CHECK_EQ(uds_level_logs('W', "DIFFERS from the config-time"), 1u);
}

TEST(uds_hub_logs_name_each_hub_and_dump_found_state) {
  MiniRig a(1000), b(2000);
  a.hub.set_log_name("mini_a");
  b.hub.set_log_name("mini_b");
  a.hub.setup();
  b.hub.setup();
  CHECK_EQ(uds_level_logs('I', "mini_a: catalog ok:"), 1u);
  CHECK_EQ(uds_level_logs('I', "mini_b: catalog ok:"), 1u);
  for (const auto &line : uds_test_logs)
    CHECK(line.find("mini_a:") == 0 || line.find("mini_b:") == 0);
  uds_test_logs.clear();
  uds_test_log_levels.clear();
  a.hub.dump_config();
  CHECK_EQ(uds_test_logs.front(), std::string("UDS client 'mini_a':"));
  const std::string size = std::to_string(a.blob.size()) + " bytes";
  CHECK_EQ(uds_health_logs(("Catalog: embedded, " + size).c_str()), 1u);
  CHECK_EQ(uds_health_logs(("Catalog size: " + size + ", format version 1").c_str()), 1u);
  for (const char *part :
       {"no config-time value to compare", "ECU: 'MINI', request 0x7E7, response 0x7EF",
        "Timing: P2 150 ms, P2* 2000 ms", "Polled groups: 1", "every 1000 ms", "Active services: refused"})
    CHECK_EQ(uds_health_logs(part), 1u);
}

TEST(uds_diagnostics_publish_only_changed_counters) {
  UdsDiagnostics diagnostics;
  MiniRig r;
  r.hub.setup();
  diagnostics.set_parent(&r.hub);
  sensor::Sensor sensors[9];
  diagnostics.set_requests_sent_sensor(&sensors[0]);
  diagnostics.set_responses_accepted_sensor(&sensors[1]);
  diagnostics.set_timeouts_sensor(&sensors[2]);
  diagnostics.set_negative_responses_sensor(&sensors[3]);
  diagnostics.set_decode_unmatched_sensor(&sensors[4]);
  diagnostics.set_groups_suspended_sensor(&sensors[5]);
  diagnostics.set_partial_responses_sensor(&sensors[6]);
  diagnostics.set_fields_uncovered_sensor(&sensors[7]);
  diagnostics.set_last_nrc_sensor(&sensors[8]);
  diagnostics.update();
  diagnostics.update();
  for (const auto &s : sensors) {
    CHECK_EQ(s.publishes, 1u);
    CHECK_EQ(s.state, 0);
  }
  r.read();
  r.answer({0x7F, 0x22, 0x21});
  diagnostics.update();
  diagnostics.update();
  for (unsigned i = 0; i < 9; i++) {
    const bool changed = i == 0 || i == 3 || i == 8;
    CHECK_EQ(sensors[i].publishes, changed ? 2u : 1u);
    CHECK_EQ(sensors[i].state, i == 8 ? 0x21 : (changed ? 1 : 0));
  }
}

TEST(uds_hub_each_receive_counter_changes_only_on_its_event) {
  for (unsigned event = 0; event < 7; event++) {
    MiniRig r;
    r.hub.setup();
    r.read();
    auto expected = counters(r.hub);
    switch (event) {
      case 0:
        r.answer({0x62, 9, 9});
        expected[6]++;
        break;
      case 1:
        r.answer({0x62});
        expected[7]++;
        break;
      case 2:
        r.answer({0x7F, 0x22, 0x78});
        expected[3]++;
        expected[10] = 0x78;
        break;
      case 3:
        r.answer();
        expected[1]++;
        break;
      case 4:
        r.answer({0x62, 1, 1, 0, 1});  // Partial, but the only configured field is covered.
        expected[1]++;
        expected[8]++;
        break;
      case 5:
        r.answer({0x62, 1, 1});
        expected[1]++;
        expected[8]++;
        expected[9]++;
        break;
      case 6:
        r.answer({0x62, 1, 1, 0xFF, 0xFF, 0, 0});
        expected[1]++;
        expected[4]++;
        break;
    }
    CHECK(counters(r.hub) == expected);
    CHECK_EQ(r.value.publishes, 0u);
    CHECK(r.errors.empty());
  }
}

TEST(uds_hub_invalid_group_request_is_refused_before_transport) {
  for (unsigned fault = 0; fault < 4; fault++) {
    MiniRig r;
    const uint32_t groups = load_u32(r.blob.data() + 0x1C);
    switch (fault) {
      case 0:
        r.blob[groups + 8] = 0;
        break;
      case 1:
        r.blob[groups + 8] = 33;
        break;
      case 2:
        udstest::store_u32(r.blob, groups + 4, 0xFFFF0000u);
        break;
      case 3:
        r.blob[groups + 9] = 0x2E;
        break;
    }
    udstest::fix_crc(r.blob);
    r.hub.setup();
    r.hub.send_group_(0);
    CHECK_EQ(r.tp.attempts, 0u);
    check_error(r.errors, "request cannot be assembled; request refused, no transmission");
  }
}

TEST(uds_hub_not_running_health_names_cause_once) {
  MiniRig r(1000);
  r.hub.setup();
  uint32_t now = 0;
  for (unsigned cycle = 1; cycle <= 2; cycle++) {
    const unsigned before = r.tp.attempts;
    r.tp.health = PortHealth::NOT_RUNNING;
    for (unsigned i = 0; i < 20; i++)
      r.tick(now += 100);
    CHECK_EQ(r.tp.attempts, before);
    CHECK_EQ(uds_level_logs('W', "CAN port not running"), cycle);
    r.tp.health = PortHealth::UP;
    r.tick(now += 100);
    CHECK_EQ(uds_level_logs('I', "CAN port recovered"), cycle);
    CHECK_EQ(r.tp.attempts, before + 1);  // the overdue poll leaves on the first healthy pass
  }
}

TEST(uds_hub_not_ready_reentrant_error_stays_bounded) {
  for (bool missing_blob : {false, true}) {
    for (unsigned kind : {0u, 1u, 2u}) {
      Rig r;
      if (missing_blob)
        r.hub.set_catalog_embedded(nullptr, 0);
      else
        r.hub.set_ecu_name("missing");
      r.hub.set_allow_active_services(true);
      r.hub.setup();
      const uint8_t raw[] = {0x22, 0, 0};
      const auto send = [&]() {
        if (kind == 1)
          return r.hub.request_execute("mini");
        if (kind == 2)
          return r.hub.send_raw(raw, sizeof(raw));
        return r.hub.request_read("mini");
      };
      unsigned errors = 0, depth = 0, max_depth = 0;
      r.hub.add_on_error_callback([&](UdsError e) {
        CHECK_EQ(std::string(e.what), "catalog or ECU unavailable; request refused, no transmission");
        ++errors;
        max_depth = std::max(max_depth, ++depth);
        if (depth < 4)
          CHECK(!send());
        --depth;
      });
      CHECK(!send());
      CHECK_EQ(errors, 0u);
      for (unsigned i = 1; i <= 20; ++i) {
        // Match ESPHome's failed-component dispatch rule, not unconditional calls to loop().
        if (!r.hub.is_failed())
          r.tick(i);
        CHECK_EQ(errors, i);
        CHECK_EQ(max_depth, 1u);
        CHECK_EQ(r.tp.attempts, 0u);
      }
    }
  }
}

TEST(uds_hub_disable_in_send_error_drops_queue_before_callback_returns) {
  Rig r(GROUP_FLAG_SAFE_READ, 9);
  r.tp.capacity = 8;
  r.hub.setup();
  CHECK(r.hub.request_read("mini"));
  CHECK(r.hub.request_read("other"));
  r.hub.add_on_error_callback([&](UdsError) { r.hub.set_enabled(false); });
  r.tick(0);
  CHECK_EQ(r.hub.queued(), 0u);
  r.hub.set_enabled(true);
  r.tick(1);
  r.tick(2);
  CHECK_EQ(r.tp.attempts, 0u);
}

TEST(uds_raw_pending_then_denied_releases_poll) {
  Rig r;
  r.hub.set_allow_active_services(true);
  r.hub.setup();
  CHECK(r.hub.send_raw(POLL_REQUEST.data(), POLL_REQUEST.size()));
  r.tick(0);
  r.tp.complete_send();
  const uint8_t pending[]{0x7F, 0x22, 0x78};
  r.hub.on_message({pending, 3});
  r.tick(151);
  CHECK(r.errors.empty());
  CHECK_EQ(r.tp.sent.size(), 1u);
  const uint8_t denied[]{0x7F, 0x22, 0x33};
  r.hub.on_message({denied, 3});
  check_error(r.errors, "raw request: negative response", 0x33);
  CHECK_EQ(uds_level_logs('W', "raw request answered NRC 0x33"), 1u);
  CHECK(r.hub.warning);
  CHECK_EQ(r.hub.negative_responses(), 2u);
  CHECK_EQ(r.hub.groups_suspended(), 0u);
  r.tick(152);
  CHECK_EQ(r.tp.sent.size(), 2u);
  CHECK_EQ(r.hub.timeouts(), 0u);
}

TEST(uds_ondemand_reassembly_slides_timeout_once) {
  Rig r;
  r.hub.setup();
  CHECK(r.hub.request_read("other"));
  r.tick(0);
  r.tp.complete_send();
  r.tp.rx_busy = true;
  r.tick(150);
  r.tick(450);
  r.tp.rx_busy = false;
  r.tick(599);
  CHECK(r.errors.empty());
  CHECK_EQ(r.tp.sent.size(), 1u);
  r.tick(600);
  r.tick(601);
  check_error(r.errors, "response timeout (on demand)");
  CHECK_EQ(r.hub.timeouts(), 1u);
  CHECK_EQ(r.tp.sent.size(), 2u);
  CHECK(r.tp.sent.back() == POLL_REQUEST);
}

TEST(uds_partition_and_ambiguous_ecu_stay_inert) {
  for (bool partition : {false, true}) {
    Rig r;
    if (partition) {
      r.hub.set_catalog_embedded(nullptr, 0);
      r.hub.set_catalog_partition("mini");
    } else {
      udstest::BlobBuilder b;
      for (const char *name : {"MINI", "SECOND"})
        b.add_ecu({name, 0x701, 0x702, 0, 8, 0, 150, 2000, 0, 0});
      r.blob = b.build();
      r.hub.set_catalog_embedded(r.blob.data(), r.blob.size());
    }
    r.hub.setup();
    CHECK_EQ(uds_level_logs('E', partition ? "partition needs" : "several ECUs"), 1u);
    CHECK_EQ(r.sensor.publishes, 1u);
    CHECK(std::isnan(r.sensor.state));
    CHECK(!r.hub.request_read("mini"));
    r.tick(1000);
    CHECK_EQ(r.tp.attempts, 0u);
    check_error(r.errors, "catalog or ECU unavailable; request refused, no transmission");
  }
}

TEST(uds_binding_and_poll_capacity_refusals) {
  auto blob = hub_blob();
  isotp::IsoTpProtocol tp;
  Hub hub(&tp);
  sensor::Sensor missing, valid, excess;
  text_sensor::TextSensor text;
  uds_test_logs.clear();
  uds_test_log_levels.clear();
  hub.set_catalog_embedded(blob.data(), blob.size());
  hub.use_bindings(2);
  hub.use_text_slots(0);
  hub.use_polls(0);
  hub.add_text_binding("mini", "value", 0, 1000, &text);
  hub.add_sensor_binding("absent", "value", 0, 1000, &missing);
  hub.add_sensor_binding("mini", "value", 0, 1000, &valid);
  hub.add_sensor_binding("absent", "other", 0, 1000, &excess);
  hub.setup();
  hub.call_loop();
  CHECK_EQ(uds_level_logs('W', "unresolved:"), 1u);
  CHECK_EQ(uds_level_logs('W', "poll table full"), 1u);
  CHECK_EQ(missing.publishes, 1u);
  CHECK(std::isnan(missing.state));
  CHECK_EQ(excess.publishes, 0u);
  CHECK_EQ(hub.poll_count(), 0u);
  CHECK_EQ(tp.attempts, 0u);
}

TEST(uds_out_of_range_field_cannot_schedule_poll) {
  Rig r;
  udstest::BlobBuilder b;
  b.add_ecu({"MINI", 0x701, 0x702, 0, 8, 0, 150, 2000, 0, 1});
  b.add_group({"mini", POLL_REQUEST, GROUP_FLAG_SAFE_READ, 0xFFFF, 1, 0, 4});
  r.blob = b.build();
  r.hub.set_catalog_embedded(r.blob.data(), r.blob.size());
  r.hub.setup();
  r.tick(1000);
  CHECK_EQ(uds_level_logs('W', "unresolved:"), 1u);
  CHECK_EQ(r.sensor.publishes, 1u);
  CHECK(std::isnan(r.sensor.state));
  CHECK_EQ(r.hub.poll_count(), 0u);
  CHECK_EQ(r.tp.attempts, 0u);
}

TEST(uds_no_bindings_raw_pending_then_success) {
  auto blob = hub_blob();
  isotp::IsoTpProtocol tp;
  Hub hub(&tp);
  uds_test_now = 0;
  hub.set_catalog_embedded(blob.data(), blob.size());
  hub.set_allow_active_services(true);
  hub.setup();
  CHECK(hub.send_raw(POLL_REQUEST.data(), POLL_REQUEST.size()));
  hub.call_loop();
  tp.complete_send();
  const uint8_t pending[]{0x7F, 0x22, 0x78};
  hub.on_message({pending, 3});
  uds_test_now = 1999;
  hub.call_loop();
  const uint8_t answer[]{0x62, 0, 0, 42};
  hub.on_message({answer, 4});
  uds_test_now = 2000;
  hub.call_loop();
  CHECK_EQ(hub.responses_accepted(), 1u);
  CHECK_EQ(hub.timeouts(), 0u);
  CHECK_EQ(tp.sent.size(), 1u);
  CHECK(hub.send_raw(POLL_REQUEST.data(), POLL_REQUEST.size()));
}

TEST(uds_hub_rx_errors_do_not_fail_the_request_in_flight) {
  // #265 item 6: isotp has one rx_id, so an RX error may end another tester's reassembly. It must not
  // fail our request, before or after our request was sent; our real answer is still accepted.
  for (bool sent : {false, true}) {
    MiniRig r(1000);
    r.hub.setup();
    r.tick(0);
    if (sent)
      r.tp.complete_send();
    for (auto error :
         {isotp::IsoTpError::TIMEOUT_CF, isotp::IsoTpError::WRONG_SEQUENCE, isotp::IsoTpError::OVERFLOW_LOCAL})
      r.hub.on_error(error);
    CHECK(r.errors.empty());
    CHECK(!r.hub.warning);
    if (!sent)
      r.tp.complete_send();
    r.answer();
    CHECK_EQ(r.hub.responses_accepted(), 1u);
    CHECK_EQ(r.hub.foreign_responses(), 0u);
  }
}

TEST(uds_hub_timeout_after_rx_error_names_the_error_once) {
  // An RX error does not fail the request (item 6), but an ECU whose answer always breaks must not
  // look silent: the timeout that follows names it. The latch is per request.
  Rig r;
  r.hub.setup();
  r.tick(0);
  r.tp.complete_send();
  r.hub.on_error(isotp::IsoTpError::WRONG_SEQUENCE);
  CHECK(r.errors.empty());
  r.tick(150);
  check_error(r.errors, "response timeout after transport error (wrong sequence)");
  CHECK_EQ(r.hub.timeouts(), 1u);
  r.errors.clear();
  CHECK(r.hub.request_read("other"));
  r.tick(151);
  r.tp.complete_send();
  r.tick(301);
  check_error(r.errors, "response timeout (on demand)");  // the next request starts clean
}

TEST(uds_hub_send_side_error_after_on_sent_is_not_ours) {
  // #265 item 6: once our request is sent, a send-side error belongs to another sender on the same
  // isotp (an isotp.send); our request waits for its answer.
  MiniRig r(1000);
  r.hub.setup();
  r.tick(0);
  r.tp.complete_send();
  r.hub.on_error(isotp::IsoTpError::TIMEOUT_FC);
  CHECK(r.errors.empty());
  r.answer();
  CHECK_EQ(r.hub.responses_accepted(), 1u);
}

TEST(uds_hub_dropped_responses_are_surfaced_in_diagnostics) {
  // #265 item 3: a foreign and a runt answer were counted but reachable only through getters, so the
  // request's later timeout read as a silent ECU. Both now reach dump_config and optional sensors.
  UdsDiagnostics diagnostics;
  MiniRig r(1000);
  r.hub.setup();
  diagnostics.set_parent(&r.hub);
  sensor::Sensor foreign;
  sensor::Sensor runt;
  diagnostics.set_foreign_responses_sensor(&foreign);
  diagnostics.set_short_responses_sensor(&runt);
  r.hub.dump_config();
  CHECK_EQ(uds_level_logs('C', "Dropped responses"), 0u);  // quiet while nothing was dropped
  r.read();
  r.answer({0x62, 0xff, 0xff, 1});
  r.answer({0x62, 1});
  CHECK_EQ(r.hub.foreign_responses(), 1u);
  CHECK_EQ(r.hub.short_responses(), 1u);
  r.hub.dump_config();
  CHECK_EQ(uds_level_logs('C', "foreign=1, short=1"), 1u);
  diagnostics.update();
  CHECK_EQ(foreign.state, 1);
  CHECK_EQ(runt.state, 1);
}

TEST(uds_hub_action_refusals_raise_deferred_on_error) {
  // #265 item 2: an unknown group and an oversized raw request logged a WARN only, so an automation
  // waiting on on_value/on_error waited forever. Each now raises one on_error on the next pass.
  Rig r;
  r.hub.set_allow_active_services(true);
  r.hub.setup();
  CHECK(!r.hub.request_read("missing"));
  CHECK(!r.hub.request_execute("missing"));
  uint8_t bytes[UDS_MAX_REQUEST + 1]{};
  CHECK(!r.hub.send_raw(bytes, sizeof(bytes)));
  CHECK(r.errors.empty());  // deferred: never from inside the action
  r.tick(0);
  CHECK_EQ(r.errors.size(), 3u);
  for (const auto &e : r.errors)
    CHECK(std::string(e.what).find("no transmission") != std::string::npos);
  r.tick(1);
  CHECK_EQ(r.errors.size(), 3u);  // reported once
}

TEST(uds_hub_oversize_raw_retry_is_deferred_to_each_pass) {
  Rig r(GROUP_FLAG_SAFE_READ, 3, UDS_INTERVAL_NEVER);
  r.tp.capacity = 8;
  r.hub.set_allow_active_services(true);
  r.hub.setup();
  const uint8_t bytes[9] = {0x31};
  unsigned depth = 0;
  unsigned calls = 0;
  r.hub.add_on_error_callback([&](UdsError e) {
    ++calls;
    CHECK_EQ(++depth, 1u);
    CHECK_EQ(std::string(e.what), "raw request exceeds isotp max_message_size; request refused, no transmission");
    if (depth == 1)
      CHECK(!r.hub.send_raw(bytes, sizeof(bytes)));
    --depth;
  });
  CHECK(!r.hub.send_raw(bytes, sizeof(bytes)));
  CHECK_EQ(calls, 0u);
  CHECK(r.hub.warning);
  r.tick(1);
  CHECK_EQ(calls, 1u);
  r.tick(2);
  CHECK_EQ(calls, 2u);
  CHECK_EQ(r.tp.attempts, 0u);
}

TEST(uds_hub_raw_debug_sequence_and_permanent_nrc) {
  Rig r(GROUP_FLAG_SAFE_READ, 3, UDS_INTERVAL_NEVER);
  r.hub.set_allow_active_services(true);
  r.hub.setup();
  const uint8_t request[] = {0x22, 1, 2};
  CHECK(r.hub.send_raw(request, sizeof(request)));
  CHECK_EQ(uds_level_logs('D', "raw request #1 queued: 22:01:02"), 1u);
  r.tick(10);
  CHECK_EQ(uds_level_logs('D', "raw request #1 sent: 22:01:02"), 1u);
  // Queue a second raw request before the first answers. A reply still names the first sequence.
  CHECK(r.hub.send_raw(request, sizeof(request)));
  r.tp.complete_send();
  const uint8_t reply[] = {0x62, 1, 2};
  r.hub.on_message({reply, sizeof(reply)});
  CHECK_EQ(uds_level_logs('D', "raw response accepted for request #1"), 1u);
  unsigned sequence = 2;
  for (uint8_t nrc : {0x31, 0x33, 0x35}) {
    r.tick(20 + sequence);
    r.tp.complete_send();
    const uint8_t negative[] = {0x7F, 0x22, nrc};
    r.hub.on_message({negative, sizeof(negative)});
    check_error(r.errors, "raw request: negative response", nrc);
    r.errors.clear();
    if (nrc != 0x35)
      CHECK(r.hub.send_raw(request, sizeof(request)));
    sequence++;
  }
  CHECK_EQ(uds_level_logs('D', "raw request #2 sent: 22:01:02"), 1u);
  CHECK_EQ(uds_level_logs('W', "raw request answered NRC"), 3u);
  CHECK_EQ(r.hub.groups_suspended(), 0u);
}

TEST(uds_raw_action_fixed_and_legacy_payloads) {
  Rig r(GROUP_FLAG_SAFE_READ, 3, UDS_INTERVAL_NEVER);
  r.hub.set_allow_active_services(true);
  r.hub.setup();
  UdsRawAction<> action;
  action.set_parent(&r.hub);
  action.set_data_static({0x22, 1, 2});
  action.play();
  r.tick(0);
  CHECK_EQ(r.tp.sent.size(), 1u);
  CHECK(r.tp.sent[0] == std::vector<uint8_t>({0x22, 1, 2}));
  r.tp.complete_send();
  const uint8_t reply[] = {0x62, 1, 2};
  r.hub.on_message({reply, sizeof(reply)});
  action.set_data_template([]() -> UdsRawPayload { return {0x22, 1, 3}; });
  action.play();
  r.tick(1);
  CHECK_EQ(r.tp.sent.size(), 2u);
  CHECK(r.tp.sent[1] == std::vector<uint8_t>({0x22, 1, 3}));
  r.tp.complete_send();
  const uint8_t second_reply[] = {0x62, 1, 3};
  r.hub.on_message({second_reply, sizeof(second_reply)});
  action.set_data_template([]() -> UdsRawPayload { return std::vector<uint8_t>(33, 0x22); });
  action.play();
  CHECK(r.errors.empty());
  r.tick(2);
  CHECK_EQ(r.tp.sent.size(), 2u);
  check_error(r.errors, "raw request outside 1..32 bytes; request refused, no transmission");
}

TEST(uds_hub_group_ranges_isolate_interleaved_bindings) {
  MiniRig r;
  text_sensor::TextSensor serial;
  serial.state = "untouched";
  sensor::Sensor voltage;
  r.hub.add_text_binding("DT_Mini_Serial", "PRES_Mini_Hex_2Byte", 0, 0, &serial);
  r.hub.add_sensor_binding(VOLTAGE, MAXIMUM, 0, 0, &voltage);
  r.hub.setup();
  CHECK_EQ(uds_level_logs('W', "unresolved:"), 0u);
  r.read();
  r.answer();
  r.hub.call_loop();
  CHECK_EQ(r.value.state, 2.5f);
  CHECK_EQ(voltage.state, 2.5f);
  CHECK_EQ(serial.state, "untouched");
  r.read();
  r.answer({0x7F, 0x22, 0x31});
  r.hub.call_loop();
  CHECK(std::isnan(r.value.state));
  CHECK(std::isnan(voltage.state));
  CHECK_EQ(serial.state, "untouched");
}

TEST(uds_hub_changed_catalog_refuses_field_kind_and_text_overflow) {
  udstest::BlobBuilder builder;
  builder.add_ecu({"MINI", 0x7E7, 0x7EF, 0, 8, 0, 150, 2000, 0, 1});
  builder.add_group({"mini", {0x22, 1, 1}, GROUP_FLAG_SAFE_READ, 0, 5, 0x0101, 34});
  builder.add_field({"number", "", 24, 8, 0, 0, 0, 1, 0, 0});
  builder.add_field({"ascii", "", 24, 8, FIELD_FLAG_ASCII, 0, 0, 1, 0, 0});
  builder.add_field({"hex", "", 24, 8, FIELD_FLAG_HEXDUMP, 0, 0, 1, 0, 0});
  builder.add_field({"enum", "", 24, 8, FIELD_FLAG_ENUM, 0, 1, 1, 0, 0});
  builder.add_field({"long_enum", "", 24, 8, FIELD_FLAG_ENUM, 1, 1, 1, 0, 0});
  builder.add_scale({0, 0, 0, 0, "off", SCALE_FLAG_TEXT});
  const std::string too_wide(UDS_TEXT_SLOT_CAP, 'x');
  builder.add_scale({0, 0, 0, 0, too_wide.c_str(), SCALE_FLAG_TEXT});
  auto blob = builder.build();
  isotp::IsoTpProtocol tp;
  Hub hub(&tp);
  sensor::Sensor ascii, hex, numeric_enum;
  text_sensor::TextSensor number, wide;
  number.state = wide.state = "old";
  uds_test_logs.clear();
  uds_test_log_levels.clear();
  hub.set_catalog_embedded(blob.data(), blob.size());
  hub.use_bindings(5);
  hub.use_text_slots(2);
  hub.use_polls(1);
  hub.add_sensor_binding("mini", "ascii", 0, 1000, &ascii);
  hub.add_sensor_binding("mini", "hex", 0, 1000, &hex);
  hub.add_sensor_binding("mini", "enum", 0, 1000, &numeric_enum);
  hub.add_text_binding("mini", "number", 0, 1000, &number);
  hub.add_text_binding("mini", "long_enum", 0, 1000, &wide);
  hub.setup();
  hub.call_loop();
  hub.call_loop();
  CHECK_EQ(uds_level_logs('W', "unresolved:"), 5u);
  CHECK_EQ(uds_level_logs('W', "catalog field kind does not match"), 4u);
  CHECK_EQ(uds_level_logs('W', "catalog text exceeds the text slot"), 1u);
  for (const auto *sensor : {&ascii, &hex, &numeric_enum}) {
    CHECK_EQ(sensor->publishes, 1u);
    CHECK(std::isnan(sensor->state));
  }
  CHECK(number.state.empty());
  CHECK(wide.state.empty());
  CHECK_EQ(hub.poll_count(), 0u);
  CHECK_EQ(tp.attempts, 0u);
}

// -- an idle hub's loop is disabled; every source of work re-enables it ------------------------
namespace {
const uint8_t MINI_ANSWER[] = {0x62, 0, 0, 42};
// Set up, poll once, answer it, publish: the hub is then waiting for its next due time.
void settle(Rig &r) {
  r.hub.setup();
  r.tick(0);
  r.tp.complete_send();
  r.tp.consumer->on_message({MINI_ANSWER, sizeof(MINI_ANSWER)});
  r.tick(1);
}
}  // namespace

TEST(uds_hub_idle_between_polls_is_disabled_and_the_timer_wakes_it) {
  Rig r;
  settle(r);
  CHECK(!r.hub.loop_enabled);
  CHECK_EQ(r.sensor.publishes, 1u);
  auto *timer = r.hub.wake_timer();
  CHECK(timer->active);
  uds_test_now = 1000;
  timer->expire();
  r.hub.call_loop();
  CHECK_EQ(r.tp.sent.size(), 2u);
  CHECK(r.hub.loop_enabled);  // in flight
}

TEST(uds_hub_idle_timer_that_beats_millis_keeps_polling_until_due) {
  Rig r;
  settle(r);
  uds_test_now = 999;
  r.hub.wake_timer()->expire();
  r.hub.call_loop();
  CHECK_EQ(r.tp.sent.size(), 1u);
  CHECK(r.hub.loop_enabled);
  r.tick(1000);
  CHECK_EQ(r.tp.sent.size(), 2u);
}

TEST(uds_hub_idle_in_flight_keeps_loop_and_times_out_on_time) {
  Rig r;
  r.hub.setup();
  r.tick(0);
  r.tp.complete_send();
  for (uint32_t at = 1; at < 150; at++)
    r.tick(at);
  CHECK(r.hub.loop_enabled);
  CHECK_EQ(r.hub.timeouts(), 0u);
  r.tick(150);
  CHECK_EQ(r.hub.timeouts(), 1u);
  r.tick(151);
  CHECK(!r.hub.loop_enabled);
}

TEST(uds_hub_idle_disable_sleeps_and_enable_resumes) {
  Rig r;
  settle(r);
  r.hub.set_enabled(false);
  r.tick(2);
  CHECK(!r.hub.loop_enabled);
  CHECK(!r.hub.wake_timer()->active);
  uds_test_now = 5000;
  r.hub.set_enabled(true);
  CHECK(r.hub.loop_enabled);
  r.hub.call_loop();
  CHECK_EQ(r.tp.sent.size(), 2u);
}

TEST(uds_hub_idle_request_wakes_and_is_sent) {
  Rig r;
  settle(r);
  CHECK(r.hub.request_read("mini"));
  CHECK(r.hub.loop_enabled);
  r.tick(2);
  CHECK_EQ(r.tp.sent.size(), 2u);
}

TEST(uds_hub_idle_action_refusal_wakes_reports_and_sleeps) {
  Rig r;
  settle(r);
  CHECK(!r.hub.request_read("absent"));
  CHECK(r.hub.loop_enabled);
  r.tick(2);
  CHECK_EQ(r.errors.size(), 1u);
  CHECK(!r.hub.loop_enabled);
}

TEST(uds_hub_idle_port_edges_wake_report_and_sleep) {
  Rig r;
  settle(r);
  r.tp.health = PortHealth::BUS_OFF;
  r.tick(2);
  CHECK(r.hub.warning);
  CHECK(std::isnan(r.sensor.state));
  r.tick(3);
  CHECK(!r.hub.loop_enabled);
  CHECK(!r.hub.request_read("mini"));
  CHECK(r.hub.loop_enabled);
  r.tick(4);
  check_error(r.errors, "CAN port down; request refused, no transmission");
  CHECK(!r.hub.loop_enabled);
  uds_test_now = 2000;
  r.tp.health = PortHealth::UP;
  r.hub.call_loop();
  CHECK_EQ(r.tp.sent.size(), 2u);
}

TEST(uds_hub_idle_without_a_catalog_sleeps_and_still_reports) {
  Rig r;
  r.blob[0] ^= 0xff;
  r.hub.setup();
  r.tick(1);
  CHECK(!r.hub.loop_enabled);
  CHECK(!r.hub.request_read("mini"));
  r.tick(2);
  CHECK_EQ(r.errors.size(), 1u);
  CHECK(!r.hub.loop_enabled);
}

TEST(uds_hub_idle_without_a_timer_keeps_polling) {
  Rig r;
  reject_create = true;
  settle(r);
  reject_create = false;
  CHECK(r.hub.loop_enabled);
  r.tick(1000);
  CHECK_EQ(r.tp.sent.size(), 2u);
}

TEST(uds_hub_idle_tx_blip_between_gateway_passes_keeps_polling) {
  Rig r;
  bool blip = true;
  r.hub.add_on_value_callback([&](UdsValue) {
    if (blip)
      r.tp.tx_enabled = false;
    blip = false;
  });
  settle(r);  // publishes; the callback switches TX off
  CHECK(!blip);
  r.tp.tx_enabled = true;  // back on before the gateway's next pass
  uint32_t last_poll = 0;
  for (uint32_t t = 2; t <= 10000; t++) {
    const size_t sent = r.tp.sent.size();
    r.tick(t);
    if (r.tp.sent.size() == sent)
      continue;
    CHECK(t - last_poll <= 2000);  // one missed interval at most
    last_poll = t;
    r.tp.complete_send();
    r.tp.consumer->on_message({MINI_ANSWER, sizeof(MINI_ANSWER)});
  }
  CHECK(10000 - last_poll <= 1000);
}

TEST(uds_hub_idle_raw_met_by_a_busy_transport_is_retried_until_sent) {
  auto blob = hub_blob();
  isotp::IsoTpProtocol tp;
  Hub hub(&tp);  // no polls: nothing but the queued raw keeps or wakes the loop
  uds_test_now = 0;
  hub.set_catalog_embedded(blob.data(), blob.size());
  hub.set_allow_active_services(true);
  hub.setup();
  hub.call_loop();
  CHECK(!hub.loop_enabled);
  tp.busy = true;
  CHECK(hub.send_raw(POLL_REQUEST.data(), POLL_REQUEST.size()));
  hub.call_loop();
  hub.call_loop();
  tp.busy = false;
  hub.call_loop();
  CHECK_EQ(tp.sent.size(), 1u);
}

TEST(uds_hub_idle_stays_awake_on_an_edge_the_gateway_has_not_reported) {
  Rig r;
  // The dropped request's on_error switches TX back on: down as sampled by this pass, up again when it ends.
  r.hub.add_on_error_callback([&r](UdsError) { r.tp.tx_enabled = true; });
  settle(r);
  CHECK(r.hub.request_read("mini"));
  r.tp.tx_enabled = false;
  r.hub.loop();  // sampled between two gateway passes: the switch is any-task
  CHECK(r.tp.tx_enabled);
  CHECK(r.hub.loop_enabled);
  r.tick(3);
  CHECK_EQ(uds_level_logs('I', "CAN port recovered"), 1u);
  CHECK(!r.hub.loop_enabled);
}

TEST(uds_hub_wake_timer_arm_failure_while_idle_keeps_polling) {
  Rig r;
  r.hub.setup();
  r.tick(0);
  r.tp.complete_send();
  r.tick(0);
  r.tp.consumer->on_message({MINI_ANSWER, sizeof(MINI_ANSWER)});
  r.hub.wake_timer()->reject_start = true;  // the next arm is for the poll due at 1000, nothing in flight
  r.tick(1);
  CHECK_EQ(uds_level_logs('W', "using normal loop polling"), 1u);
  CHECK(r.hub.loop_enabled);
  r.tick(1000);
  CHECK_EQ(r.tp.sent.size(), 2u);
}

TEST(uds_hub_idle_session_refusal_wakes_reports_and_sleeps) {
  Rig r(GROUP_FLAG_SAFE_READ | GROUP_FLAG_NEEDS_SESSION);
  r.hub.setup();
  r.tick(0);  // the poll is refused and its group suspended
  r.tick(1);
  r.tick(2);
  CHECK(!r.hub.loop_enabled);
  const size_t errors = r.errors.size();
  CHECK(!r.hub.request_read("mini"));
  CHECK(r.hub.loop_enabled);
  r.tick(3);
  CHECK_EQ(r.errors.size(), errors + 1);
  CHECK(!r.hub.loop_enabled);
}

TEST(uds_hub_polling_pause_disarms_idle_timer_and_resumes_without_catchup) {
  Rig r;
  settle(r);
  uds_test_now = 250;
  r.hub.set_polling(false);
  CHECK(!r.hub.wake_timer()->active);
  const unsigned wakes = transport_loop_wakes;
  r.tick(250);
  CHECK(!r.hub.loop_enabled);
  constexpr uint32_t RESUME = 0x90000000u;
  r.tick(RESUME);
  CHECK_EQ(r.tp.attempts, 1u);
  CHECK_EQ(transport_loop_wakes, wakes);
  r.hub.set_polling(true);
  r.tick(RESUME);
  CHECK(!r.hub.loop_enabled);
  CHECK(r.hub.wake_timer()->active);
  CHECK_EQ(r.hub.poll_entry().next_due_ms, RESUME + 750);
  r.tick(RESUME + 749);
  CHECK_EQ(r.tp.attempts, 1u);
  r.tick(RESUME + 750);
  CHECK_EQ(r.tp.attempts, 2u);
  r.tp.complete_send();
  r.hub.on_message({MINI_ANSWER, sizeof(MINI_ANSWER)});
  r.tick(RESUME + 751);
  CHECK_EQ(r.tp.attempts, 2u);
  CHECK_EQ(r.hub.poll_entry().consecutive_failures, 0);
  CHECK(r.errors.empty());
}

TEST(uds_hub_polling_pause_keeps_in_flight_response_and_deadline) {
  Rig r;
  r.hub.setup();
  r.tick(0);
  r.tp.complete_send();
  r.tick(24);
  const unsigned arms = r.hub.wake_timer()->start_once_calls;
  uds_test_now = 25;
  r.hub.set_polling(false);
  CHECK(r.hub.wake_timer()->active);
  r.tick(25);
  CHECK_EQ(r.hub.wake_timer()->start_once_calls, arms);
  CHECK(r.hub.wake_timer()->active);
  CHECK_EQ(r.hub.wake_timer()->due_us, 150000u);
  r.tick(100);
  r.hub.on_message({MINI_ANSWER, sizeof(MINI_ANSWER)});
  r.tick(101);
  CHECK_EQ(r.sensor.state, 42);
  CHECK(!r.hub.loop_enabled);
  CHECK(!r.hub.wake_timer()->active);

  r.tick(2000);
  r.hub.set_polling(true);
  r.tick(2974);
  CHECK_EQ(r.tp.attempts, 1u);
  r.tick(2975);
  CHECK_EQ(r.tp.attempts, 2u);
  r.tp.complete_send();
  r.hub.set_polling(false);
  r.tick(3124);
  CHECK(r.errors.empty());
  r.tick(3125);
  check_error(r.errors, "response timeout");
  CHECK_EQ(r.hub.poll_entry().consecutive_failures, 1);
  r.tick(5000);
  r.hub.set_polling(true);
  r.tick(6999);
  CHECK_EQ(r.tp.attempts, 2u);
  r.tick(7000);
  CHECK_EQ(r.tp.attempts, 3u);
}

TEST(uds_hub_polling_pause_preserves_actions_and_master_switch) {
  MiniRig r(1000);
  r.hub.set_allow_active_services(true);
  r.hub.setup();
  CHECK(r.hub.request_read(VOLTAGE));
  CHECK(r.hub.request_execute(ROUTINE));
  const uint8_t raw[]{0x22, 0x00, 0x01};
  CHECK(r.hub.send_raw(raw, sizeof(raw)));
  r.hub.set_polling(false);
  r.tick(0);
  CHECK(r.tp.sent.back() == std::vector<uint8_t>(raw, raw + sizeof(raw)));
  r.answer({0x62, 0x00, 0x01});
  r.tick(1);
  CHECK_EQ(r.hub.queued(), 1u);
  r.answer();
  r.tick(2);
  CHECK_EQ(r.hub.queued(), 0u);
  CHECK_EQ(r.tp.sent.back()[0], 0x31);
  r.answer({0x71});
  r.tick(3);
  CHECK_EQ(r.tp.attempts, 3u);
  CHECK(!r.hub.loop_enabled);
  CHECK(r.errors.empty());

  r.hub.set_polling(true);
  CHECK(r.hub.request_read("DT_Mini_Temperature"));
  r.tick(4);
  CHECK_EQ(r.tp.attempts, 4u);
  CHECK_EQ(r.tp.sent.back()[2], 0x02);  // Actions sent during the pause earned no poll turn.
  r.answer({0x62, 1, 2});

  r.hub.set_polling(false);  // Clear the turn earned by the last action.
  r.hub.set_enabled(false);
  r.hub.set_polling(true);
  CHECK(!r.hub.request_read(VOLTAGE));
  CHECK(!r.hub.request_execute(ROUTINE));
  CHECK(!r.hub.send_raw(raw, sizeof(raw)));
  r.tick(5);
  CHECK_EQ(r.tp.attempts, 4u);
  r.hub.set_polling(false);
  r.hub.set_enabled(true);
  r.tick(6);
  CHECK_EQ(r.tp.attempts, 4u);
  CHECK(!r.hub.loop_enabled);
  r.hub.set_polling(true);
  r.tick(7);
  CHECK_EQ(r.tp.attempts, 5u);
  CHECK_EQ(r.tp.sent.back()[2], 0x01);
}

TEST(uds_hub_due_polls_and_continuous_on_demand_take_turns) {
  MiniRig r(2);
  sensor::Sensor temperature;
  r.hub.add_sensor_binding("DT_Mini_Temperature", "DT_Mini_Temperature_Maximum", 0, 2, &temperature);
  r.hub.setup();
  CHECK_EQ(r.hub.poll_count(), 2u);
  CHECK(r.hub.request_read("DT_Mini_VIN"));
  unsigned reads = 0, voltage_polls = 0, temperature_polls = 0;
  bool just_polled = false;
  for (uint32_t t = 0; t < 24; t++) {
    r.tick(t);
    CHECK_EQ(r.tp.sent.size(), t + 1u);
    if (r.tp.sent.size() != t + 1u)
      return;
    const auto &request = r.tp.sent.back();
    if (r.hub.queued() == 0) {
      CHECK_EQ(request[1], 0xF1);
      ++reads;
      just_polled = false;
      CHECK(r.hub.request_read("DT_Mini_VIN"));
    } else {
      CHECK(!just_polled);
      CHECK_EQ(request[1], 0x01);
      if (request[2] == 1)
        ++voltage_polls;
      else if (request[2] == 2)
        ++temperature_polls;
      just_polled = true;
    }
    r.answer({0x62, request[1], request[2], 0, 0, 0, 0, 0, 0});
  }
  CHECK_EQ(reads, 12u);
  CHECK_EQ(voltage_polls, 6u);
  CHECK_EQ(temperature_polls, 6u);
  CHECK(r.errors.empty());
}

TEST(uds_hub_busy_poll_keeps_its_turn_over_a_later_read) {
  Rig r;
  r.hub.setup();
  r.tp.busy = true;
  r.tick(0);
  CHECK_EQ(r.tp.attempts, 1u);
  CHECK(r.tp.sent.empty());
  CHECK(r.hub.request_read("other"));
  r.tp.busy = false;
  r.tick(1);
  CHECK_EQ(r.tp.sent.size(), 1u);
  CHECK(!r.tp.sent.empty() && r.tp.sent.back() == POLL_REQUEST);
  CHECK_EQ(r.hub.queued(), 1u);
}

TEST(uds_hub_fairness_retries_busy_poll_and_operator_turns) {
  Rig r;
  r.hub.set_allow_active_services(true);
  r.hub.setup();
  const uint8_t raw[]{0x22, 1, 1};
  CHECK(r.hub.send_raw(raw, sizeof(raw)));
  CHECK(r.hub.request_read("other"));
  r.tick(0);
  CHECK_EQ(r.tp.sent.size(), 1u);
  const uint8_t raw_answer[]{0x62, 1, 1};
  r.hub.on_message({raw_answer, sizeof(raw_answer)});
  r.tp.busy = true;
  r.tick(1);
  CHECK_EQ(r.hub.queued(), 1u);
  CHECK_EQ(r.tp.sent.size(), 1u);
  CHECK_EQ(r.hub.poll_entry().consecutive_failures, 0);
  r.tp.busy = false;
  r.tick(2);
  CHECK(r.tp.sent.back() == POLL_REQUEST);
  CHECK_EQ(r.hub.queued(), 1u);
  r.hub.on_message({MINI_ANSWER, sizeof(MINI_ANSWER)});
  r.tp.busy = true;
  r.tick(1000);
  CHECK_EQ(r.tp.sent.size(), 2u);
  CHECK_EQ(r.hub.queued(), 1u);
  r.tp.busy = false;
  r.tick(1001);
  CHECK(r.tp.sent.back() == std::vector<uint8_t>({0x22, 1, 2}));
  CHECK_EQ(r.hub.queued(), 0u);
  CHECK(r.errors.empty());
}

TEST(uds_hub_raw_overtakes_a_read_that_got_busy) {
  Rig r;
  r.hub.set_allow_active_services(true);
  r.hub.setup();
  CHECK(r.hub.request_read("other"));
  r.tp.busy = true;
  r.tick(0);
  CHECK_EQ(r.tp.attempts, 1u);
  CHECK_EQ(r.hub.queued(), 1u);

  const uint8_t raw[]{0x22, 1, 1};
  CHECK(r.hub.send_raw(raw, sizeof(raw)));
  r.tp.busy = false;
  r.tick(1);
  CHECK(r.tp.sent == std::vector<std::vector<uint8_t>>({{0x22, 1, 1}}));
  CHECK_EQ(r.hub.queued(), 1u);
}

TEST(uds_hub_busy_action_keeps_turn_when_poll_becomes_due) {
  Rig r;
  settle(r);
  const uint8_t other_answer[]{0x62, 1, 2};
  CHECK(r.hub.request_read("other"));
  r.tick(2);
  r.hub.on_message({other_answer, sizeof(other_answer)});

  CHECK(r.hub.request_read("other"));
  r.tp.busy = true;
  r.tick(999);
  CHECK_EQ(r.tp.sent.size(), 2u);
  CHECK_EQ(r.hub.queued(), 1u);
  r.tp.busy = false;
  r.tick(1000);
  CHECK_EQ(r.tp.sent.size(), 3u);
  CHECK(r.tp.sent.back() == std::vector<uint8_t>({0x22, 1, 2}));
  CHECK_EQ(r.hub.queued(), 0u);
  r.hub.on_message({other_answer, sizeof(other_answer)});

  CHECK(r.hub.request_read("other"));
  r.tick(1001);
  CHECK_EQ(r.tp.sent.size(), 4u);
  CHECK(r.tp.sent.back() == POLL_REQUEST);
  CHECK_EQ(r.hub.queued(), 1u);
  CHECK(r.errors.empty());
}

TEST(uds_hub_raw_response_positive_delivers_full_view_after_slot_release) {
  Rig r;
  r.hub.set_allow_active_services(true);
  const uint8_t raw[]{0x22, 1, 1};
  std::vector<uint8_t> response(r.tp.capacity);
  for (size_t i = 0; i < response.size(); i++)
    response[i] = static_cast<uint8_t>(i);
  response[0] = 0x62;
  response[2] = 1;
  unsigned callbacks = 0;
  r.hub.add_on_raw_response_callback([&](isotp::MessageView x) {
    ++callbacks;
    CHECK(!r.hub.in_flight());
    r.hub.set_enabled(false);
    r.hub.set_polling(false);
    r.hub.set_enabled(true);
    CHECK(r.hub.send_raw(raw, sizeof(raw)));
    r.hub.on_message({MINI_ANSWER, sizeof(MINI_ANSWER)});
    CHECK(std::vector<uint8_t>(x.data, x.data + x.size) == response);
  });
  r.hub.setup();
  CHECK(r.hub.send_raw(raw, sizeof(raw)));
  r.tick(0);
  r.hub.on_message({response.data(), static_cast<uint16_t>(response.size())});
  CHECK_EQ(callbacks, 1u);
  CHECK_EQ(r.hub.foreign_responses(), 1u);
  CHECK_EQ(r.hub.queued(), 1u);
  r.tick(1);
  CHECK_EQ(r.tp.sent.size(), 2u);
  CHECK(r.tp.sent.back() == std::vector<uint8_t>(raw, raw + sizeof(raw)));
}

TEST(uds_hub_raw_response_only_fires_for_matching_final_raw_answers) {
  Rig r;
  r.hub.set_allow_active_services(true);
  std::vector<std::vector<uint8_t>> received;
  r.hub.add_on_raw_response_callback([&](isotp::MessageView x) {
    CHECK(!r.hub.in_flight());
    received.emplace_back(x.data, x.data + x.size);
  });
  settle(r);  // A positive poll response is excluded.
  CHECK(r.hub.request_read("mini"));
  r.tick(1);
  const uint8_t negative[]{0x7F, 0x22, 0x21};
  r.hub.on_message({negative, sizeof(negative)});
  CHECK(received.empty());
  r.errors.clear();
  r.hub.set_polling(false);
  const uint8_t pending[]{0x7F, 0x22, 0x78};
  const uint8_t denied[]{0x7F, 0x22, 0x33};
  const uint8_t foreign[]{0x7F, 0x31, 0x33};
  for (const auto *final : {negative, denied}) {
    CHECK(r.hub.send_raw(POLL_REQUEST.data(), POLL_REQUEST.size()));
    r.tick(2);
    const size_t before = received.size();
    r.hub.on_message({foreign, sizeof(foreign)});
    r.hub.on_message({pending, sizeof(pending)});
    CHECK_EQ(received.size(), before);
    r.hub.on_message({final, sizeof(negative)});
    r.hub.on_message({final, sizeof(negative)});
    CHECK_EQ(received.size(), before + 1);
    if (received.size() == before + 1)
      CHECK(received.back() == std::vector<uint8_t>(final, final + sizeof(negative)));
    check_error(r.errors, final == negative ? "negative response" : "raw request: negative response", final[2]);
    r.errors.clear();
  }
  CHECK(r.hub.send_raw(POLL_REQUEST.data(), POLL_REQUEST.size()));
  r.tick(3);
  for (unsigned i = 0; i <= UDS_MAX_PENDING; i++)
    r.hub.on_message({pending, sizeof(pending)});
  check_error(r.errors, "too many 'response pending' answers", 0x78);
  r.errors.clear();

  CHECK(r.hub.send_raw(POLL_REQUEST.data(), POLL_REQUEST.size()));
  r.tick(4);
  r.tp.complete_send();
  r.tick(154);
  check_error(r.errors, "response timeout (on demand)");
  r.errors.clear();
  CHECK(r.hub.send_raw(POLL_REQUEST.data(), POLL_REQUEST.size()));
  r.tick(155);
  r.tp.tx_enabled = false;
  r.tick(156);
  check_error(r.errors, "CAN port down");
  CHECK_EQ(received.size(), 2u);
}

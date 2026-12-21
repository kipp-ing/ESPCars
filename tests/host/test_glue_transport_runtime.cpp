#include "harness.h"

#define USE_CCP_WRITE
#include "transport_runtime.h"

using namespace esphome;

namespace {
void reply(ccp::CcpHub &hub, const can_gateway::GatewayPort &port, uint8_t code = 0) {
  // A GET_DAQ_SIZE reply carries one ODT and first PID 0 in bytes 3-4, which the DAQ samples use.
  const uint8_t pid = port.sent.back().data[0] == ccp::GET_DAQ_SIZE ? 0 : 2;
  const uint8_t data[]{0xFF, code, port.sent.back().data[1], 1, pid, 3, 4, 5};
  hub.on_frame({0x701, data, 8, false, false});
}

ccp::DaqReadRequest daq_request() {
  ccp::DaqReadRequest req;
  req.fields.push_back({1, 0, 0x10203060});
  req.require_anchor = false;
  req.samples = 1;
  return req;
}

void collect(ccp::CcpHub &hub, can_gateway::GatewayPort &port, std::function<void(const ccp::DaqReadResult &)> done,
             bool refuse_stop = false) {
  hub.register_receive_id(0x702);  // Generated main registers IDs before gateway setup.
  CHECK(hub.daq_read(daq_request(), std::move(done)));
  // GET_DAQ_SIZE, SET_DAQ_PTR, WRITE_DAQ, SET_S_STATUS, START_STOP.
  for (unsigned i = 0; i < 5; i++)
    reply(hub, port);
  port.accept = !refuse_stop;
  const uint8_t sample[]{0, 42};
  hub.on_frame({0x702, sample, 2, false, false});
}
}  // namespace

TEST(ccp_runtime_pre_setup_registration_receives_response_and_daq_once) {
  can_gateway::GatewayPort port;
  ccp::CcpHub hub(&port);
  // Generated main can register action and response IDs in either order.
  hub.register_receive_id(0x701);
  hub.set_response_id(0x703);
  hub.register_receive_id(0x703);
  hub.register_receive_id(0x701);
  port.freeze();
  hub.setup();
  CHECK_EQ(port.subscribers.size(), 2u);
  CHECK(hub.connect());
  const uint8_t crm[]{0xFF, 0, port.sent.back().data[1], 0, 0, 0, 0, 0};
  port.receive({0x703, crm, 8, false, false});
  CHECK(hub.is_connected());
  unsigned samples = 0;
  hub.add_on_daq_callback([&](uint8_t, std::vector<uint8_t>) { samples++; });
  const uint8_t sample[]{0, 42};
  port.receive({0x701, sample, 2, false, false});
  CHECK_EQ(samples, 1u);
}

TEST(ccp_runtime_read_initial_refusal_releases_state) {
  can_gateway::GatewayPort port;
  ccp::CcpHub hub(&port);
  hub.set_enabled(false);
  unsigned errors = 0;
  hub.add_on_error_callback([&](uint8_t, uint8_t) { errors++; });
  CHECK(!hub.read_memory(0, 0x1000, 1, {}));
  CHECK_EQ(errors, 1u);
  hub.set_enabled(true);
  CHECK(hub.read_memory(0, 0x1000, 1, {}));
}

TEST(ccp_runtime_read_continuation_refusal_completes_once_and_reenters) {
  for (unsigned fail_at : {0u, 1u}) {
    can_gateway::GatewayPort port;
    ccp::CcpHub hub(&port);
    unsigned errors = 0;
    hub.add_on_error_callback([&](uint8_t, uint8_t) {
      errors++;
      port.accept = true;
      CHECK(hub.read_memory(0, 0x2000, 1, {}));
    });
    CHECK(hub.read_memory(0, 0x1000, 6, {}));
    if (fail_at == 1)
      reply(hub, port);  // First UPLOAD accepted; reject the second.
    port.accept = false;
    reply(hub, port);
    CHECK_EQ(errors, 1u);
    CHECK_EQ(port.sent.back().data[0], ccp::SET_MTA);
    hub.call_loop();
    CHECK_EQ(errors, 1u);
  }
}

TEST(ccp_runtime_write_refusal_completes_once_and_recovers) {
  for (unsigned fail_at : {0u, 1u, 2u}) {
    can_gateway::GatewayPort port;
    ccp::CcpHub hub(&port);
    hub.set_allow_write(true);
    unsigned calls = 0;
    const auto done = [&](bool ok) {
      CHECK(!ok);
      calls++;
      port.accept = true;
      CHECK(hub.write_memory(0, 0x2000, {9}, {}));
    };
    if (fail_at == 0)
      port.accept = false;
    CHECK_EQ(hub.write_memory(0, 0x1000, {1, 2, 3, 4, 5, 6, 7}, done), fail_at != 0);
    if (fail_at != 0) {
      if (fail_at == 2)
        reply(hub, port);
      port.accept = false;
      reply(hub, port);
    }
    CHECK_EQ(calls, 1u);
    if (!port.sent.empty())
      CHECK_EQ(port.sent.back().data[0], ccp::SET_MTA);
  }
}

TEST(ccp_runtime_teardown_negative_reply_reports_failure) {
  for (unsigned fail_at : {0u, 1u}) {
    can_gateway::GatewayPort port;
    ccp::CcpHub hub(&port);
    hub.set_allow_write(true);
    unsigned calls = 0;
    collect(hub, port, [&](const ccp::DaqReadResult &result) {
      calls++;
      CHECK(!result.ok);
      CHECK(result.failed_step != nullptr);
    });
    reply(hub, port, fail_at == 0 ? 1 : 0);
    reply(hub, port, fail_at == 1 ? 1 : 0);
    CHECK_EQ(calls, 1u);
  }
}

// #181 review B1: a refused status step is deferred, not failed; the acknowledged resend leaves the read ok.
TEST(ccp_runtime_teardown_refusal_defers_without_failure) {
  can_gateway::GatewayPort port;
  ccp::CcpHub hub(&port);
  hub.set_allow_write(true);
  unsigned calls = 0;
  collect(hub, port, [&](const ccp::DaqReadResult &result) {
    calls++;
    CHECK(result.ok);
    CHECK(result.failed_step == nullptr);
  });
  port.accept = false;  // Stop reply arrives; SET_S_STATUS submission fails.
  reply(hub, port);
  CHECK_EQ(calls, 0u);
  port.accept = true;
  hub.call_loop();
  CHECK_EQ(port.sent.back().data[0], ccp::SET_S_STATUS);
  reply(hub, port);
  CHECK_EQ(calls, 1u);
}

TEST(ccp_runtime_teardown_stop_refusal_and_timeouts_report_failure) {
  for (unsigned fail_at : {0u, 1u, 2u}) {
    transport_now = 0;
    can_gateway::GatewayPort port;
    ccp::CcpHub hub(&port);
    hub.set_allow_write(true);
    unsigned calls = 0;
    collect(
        hub, port,
        [&](const ccp::DaqReadResult &result) {
          calls++;
          // A refused stop that is resent and acknowledged is no failure (#181 review B1).
          CHECK_EQ(result.ok, fail_at == 0);
          CHECK_EQ(result.failed_step == nullptr, fail_at == 0);
        },
        fail_at == 0);
    if (fail_at == 0) {
      CHECK_EQ(calls, 0u);
      port.accept = true;
      hub.call_loop();
      CHECK_EQ(port.sent.back().data[0], ccp::START_STOP_ALL);
      reply(hub, port);
      reply(hub, port);
    } else {
      if (fail_at == 2)
        reply(hub, port);  // Stop succeeds; status times out.
      transport_now = 101;
      hub.call_loop();
      if (fail_at == 1)
        reply(hub, port);  // Stop times out; status succeeds.
    }
    CHECK_EQ(calls, 1u);
    CHECK_EQ(hub.warning, fail_at != 0);
    hub.call_loop();
    CHECK_EQ(calls, 1u);
  }
  transport_now = 0;
}

TEST(ccp_runtime_daq_routes_response_and_sample_ids_separately) {
  can_gateway::GatewayPort port;
  ccp::CcpHub hub(&port);
  hub.set_allow_write(true);
  hub.register_receive_id(0x702);
  hub.register_receive_id(0x703);
  unsigned calls = 0;
  CHECK(hub.daq_read(daq_request(), [&](const ccp::DaqReadResult &result) {
    calls++;
    CHECK(result.ok);
    CHECK_EQ(result.frames_seen, 1u);
    CHECK_EQ(result.values[0][0], 42u);
  }));
  const uint8_t impostor[]{0xFF, 0, port.sent.back().data[1], 1, 2, 3, 4, 5};
  hub.on_frame({0x702, impostor, 8, false, false});
  CHECK_EQ(port.sent.size(), 1u);  // A CRM on the DAQ ID cannot advance configuration.
  for (unsigned i = 0; i < 5; i++)
    reply(hub, port);
  const size_t configured = port.sent.size();
  const uint8_t sample[]{0, 42};
  for (uint32_t id : {0x701u, 0x703u, 0x704u})
    hub.on_frame({id, sample, 2, false, false});
  CHECK_EQ(port.sent.size(), configured);
  hub.on_frame({0x702, sample, 2, false, false});
  reply(hub, port);
  reply(hub, port);
  CHECK_EQ(calls, 1u);
}

TEST(ccp_runtime_undeclared_daq_id_refuses_before_tx_and_write_gate_stays_closed) {
  can_gateway::GatewayPort port;
  ccp::CcpHub hub(&port);
  hub.set_allow_write(true);
  CHECK(!hub.daq_read(daq_request(), {}));
  CHECK(port.sent.empty());
  hub.register_receive_id(0x702);
  hub.set_allow_write(false);
  CHECK(!hub.daq_read(daq_request(), {}));
  CHECK(!hub.select_cal_page());
  CHECK(!hub.set_s_status(0x44));
  const uint8_t raw_status[]{ccp::SET_S_STATUS, 0, 0x44};
  CHECK(!hub.raw(raw_status, sizeof(raw_status)));
  const uint8_t raw_page[]{ccp::SELECT_CAL_PAGE};
  CHECK(!hub.raw(raw_page, sizeof(raw_page)));
  CHECK(port.sent.empty());
}

TEST(isotp_runtime_extended_rejects_other_address_sf_ff_cf_fc) {
  using namespace isotp;
  can_gateway::GatewayPort port;
  IsoTpProtocol protocol(&port, 0x700, 0x708, false);
  protocol.set_address_extension(0x13);
  protocol.set_receive_address(0xF1);
  unsigned messages = 0;
  protocol.add_on_message_callback([&](MessageView) { messages++; });
  protocol.setup();
  const uint8_t wrong_sf[]{0x14, 1, 42};
  const uint8_t wrong_ff[]{0x14, 0x10, 8, 1, 2, 3, 4, 5};
  protocol.on_frame({0x708, wrong_sf, 3, false, false});
  protocol.on_frame({0x708, wrong_ff, 8, false, false});
  CHECK_EQ(messages, 0u);
  CHECK(port.sent.empty());
  CHECK(!protocol.receiving());

  const uint8_t ff[]{0xF1, 0x10, 8, 1, 2, 3, 4, 5};
  const uint8_t wrong_cf[]{0x14, 0x21, 6, 7, 8};
  const uint8_t cf[]{0xF1, 0x21, 6, 7, 8};
  protocol.on_frame({0x708, ff, 8, false, false});
  CHECK_EQ(port.sent.back().data[0], 0x13);  // Outgoing FC still targets the peer.
  protocol.on_frame({0x708, wrong_cf, 5, false, false});
  CHECK(protocol.receiving());
  CHECK_EQ(messages, 0u);
  protocol.on_frame({0x708, cf, 5, false, false});
  CHECK_EQ(messages, 0u);
  protocol.call_loop();
  CHECK_EQ(messages, 1u);

  const uint8_t request[8]{};
  CHECK(protocol.send(request, 8));
  protocol.call_loop();  // Sends FF, awaits FC.
  const size_t sent = port.sent.size();
  const uint8_t wrong_fc[]{0x14, 0x30, 8, 0};
  protocol.on_frame({0x708, wrong_fc, 4, false, false});
  protocol.call_loop();
  CHECK_EQ(port.sent.size(), sent);
  const uint8_t fc[]{0xF1, 0x30, 8, 0};
  protocol.on_frame({0x708, fc, 4, false, false});
  protocol.call_loop();
  CHECK_EQ(port.sent.size(), sent + 1);
  const uint8_t sf[]{0xF1, 1, 42};
  protocol.on_frame({0x708, sf, 3, false, false});
  CHECK_EQ(messages, 1u);
  protocol.call_loop();
  CHECK_EQ(messages, 2u);
  protocol.on_frame({0x708, sf, 0, false, false});
  protocol.on_frame({0x708, sf, 1, false, false});
  CHECK_EQ(messages, 2u);
}

TEST(isotp_runtime_foreign_cf_does_not_extend_receive_timeout) {
  using namespace isotp;
  transport_now = 0;
  can_gateway::GatewayPort port;
  IsoTpProtocol protocol(&port, 0x700, 0x708, false);
  protocol.set_address_extension(0x13);
  protocol.set_receive_address(0xF1);
  protocol.setup();
  const uint8_t ff[]{0xF1, 0x10, 8, 1, 2, 3, 4, 5};
  protocol.on_frame({0x708, ff, 8, false, false});
  transport_now = 999;
  const uint8_t foreign_cf[]{0x14, 0x21, 6, 7};
  protocol.on_frame({0x708, foreign_cf, 4, false, false});
  transport_now = 1000;
  protocol.call_loop();
  CHECK(!protocol.receiving());
  CHECK_EQ(protocol.transfers_failed(), 1u);
  CHECK_EQ(port.sent.size(), 1u);
  transport_now = 0;
}

TEST(isotp_runtime_overflow_notifies_even_when_fc_is_refused) {
  using namespace isotp;
  can_gateway::GatewayPort port;
  port.accept = false;
  IsoTpProtocol protocol(&port, 0x700, 0x708, false);
  protocol.set_max_message_size(8);
  protocol.setup();
  unsigned errors = 0;
  protocol.add_on_error_callback([&](IsoTpError error) {
    CHECK_EQ(error, IsoTpError::OVERFLOW_LOCAL);
    errors++;
  });
  const uint8_t ff[]{0x10, 9, 1, 2, 3, 4, 5, 6};
  protocol.on_frame({0x708, ff, 8, false, false});
  CHECK_EQ(errors, 0u);
  CHECK_EQ(protocol.transfers_failed(), 1u);
  CHECK(port.sent.empty());
  port.accept = true;
  protocol.call_loop();
  CHECK_EQ(errors, 1u);
  CHECK_EQ(port.sent.size(), 1u);
  CHECK_EQ(port.sent.back().data[0], 0x32);
}

TEST(isotp_runtime_overflow_notifies_consumer_callback_counter_once) {
  using namespace isotp;
  struct Consumer : IsoTpConsumer {
    unsigned errors{0};
    void on_message(const MessageView &) override {}
    void on_error(IsoTpError error) override {
      CHECK_EQ(error, IsoTpError::OVERFLOW_LOCAL);
      this->errors++;
    }
  } consumer;
  can_gateway::GatewayPort port;
  IsoTpProtocol protocol(&port, 0x700, 0x708, false);
  protocol.set_max_message_size(8);
  protocol.set_consumer(&consumer);
  protocol.setup();
  unsigned errors = 0;
  protocol.add_on_error_callback([&](IsoTpError error) {
    CHECK_EQ(error, IsoTpError::OVERFLOW_LOCAL);
    errors++;
  });
  const uint8_t ff[]{0x10, 9, 1, 2, 3, 4, 5, 6};
  protocol.on_frame({0x708, ff, 8, false, false});
  CHECK_EQ(errors, 0u);
  CHECK_EQ(consumer.errors, 1u);
  CHECK_EQ(protocol.transfers_failed(), 1u);
  CHECK_EQ(port.sent.size(), 1u);
  CHECK_EQ(port.sent.back().data[0], 0x32);
  protocol.call_loop();
  CHECK_EQ(errors, 1u);
  // A subsequent valid transfer must not inherit OVERFLOW_LOCAL.
  const uint8_t valid_ff[]{0x10, 8, 1, 2, 3, 4, 5, 6};
  const uint8_t cf[]{0x21, 7, 8};
  protocol.on_frame({0x708, valid_ff, 8, false, false});
  protocol.on_frame({0x708, cf, 3, false, false});
  CHECK_EQ(protocol.messages_received(), 1u);
  CHECK_EQ(errors, 1u);
  CHECK_EQ(consumer.errors, 1u);
  CHECK_EQ(protocol.transfers_failed(), 1u);
}

TEST(ccp_b2_connect_busy_preserves_first_callback) {
  for (bool success : {false, true}) {
    can_gateway::GatewayPort port;
    ccp::CcpHub hub(&port);
    unsigned first = 0, second = 0;
    CHECK(hub.connect_and([&](bool ok) {
      CHECK_EQ(ok, success);
      first++;
    }));
    CHECK(!hub.connect_and([&](bool) { second++; }));
    CHECK_EQ(port.sent.size(), 1u);
    reply(hub, port, success ? 0 : 1);
    CHECK_EQ(first, 1u);
    CHECK_EQ(second, 0u);
  }
}

TEST(ccp_b2_connect_refusal_recovers_and_callback_can_reenter) {
  can_gateway::GatewayPort port;
  ccp::CcpHub hub(&port);
  unsigned refused = 0, completed = 0;
  port.accept = false;
  CHECK(!hub.connect_and([&](bool) { refused++; }));
  port.accept = true;
  CHECK(hub.connect_and([&](bool ok) {
    CHECK(ok);
    completed++;
    CHECK(hub.get_ccp_version());
  }));
  reply(hub, port);
  CHECK_EQ(completed, 1u);
  CHECK_EQ(refused, 0u);
  CHECK_EQ(port.sent.back().data[0], ccp::GET_CCP_VERSION);
}

TEST(ccp_b2_payload_actions_reject_before_narrowing) {
  for (bool templated : {false, true}) {
    for (size_t size : {0u, 6u, 9u, 257u}) {
      can_gateway::GatewayPort port;
      ccp::CcpHub hub(&port);
      hub.set_allow_write(true);
      ccp::CcpDownloadAction<> download;
      download.set_parent(&hub);
      const std::vector<uint8_t> data(size, ccp::DNLOAD);
      if (templated)
        download.set_data_template([data]() { return data; });
      else
        download.set_data_static(data);
      download.play();
      CHECK(port.sent.empty());
    }
    for (size_t size : {0u, 9u, 257u}) {
      can_gateway::GatewayPort port;
      ccp::CcpHub hub(&port);
      hub.set_allow_write(true);
      ccp::CcpRawAction<> raw;
      raw.set_parent(&hub);
      const std::vector<uint8_t> data(size, ccp::CONNECT);
      if (templated)
        raw.set_data_template([data]() { return data; });
      else
        raw.set_data_static(data);
      raw.play();
      CHECK(port.sent.empty());
    }
  }
}

TEST(isotp_b2_payload_action_rejects_before_narrowing) {
  for (bool templated : {false, true}) {
    for (size_t size : {0u, 9u, 4096u, 65537u}) {
      can_gateway::GatewayPort port;
      isotp::IsoTpProtocol protocol(&port, 0x700, 0x708, false);
      protocol.set_max_message_size(8);
      protocol.setup();
      isotp::SendAction<> action;
      action.set_parent(&protocol);
      const std::vector<uint8_t> data(size, 42);
      if (templated)
        action.set_data_template([data]() { return data; });
      else
        action.set_data_static(data);
      action.play();
      protocol.call_loop();
      CHECK(port.sent.empty());
      CHECK(!protocol.is_busy());
    }
  }
}

TEST(isotp_b2_pending_fc_dropped_on_transfer_end) {
  for (unsigned end : {0u, 1u, 2u, 3u, 4u}) {
    transport_now = 0;
    can_gateway::GatewayPort port;
    isotp::IsoTpProtocol protocol(&port, 0x700, 0x708, false);
    protocol.setup();
    port.accept = false;
    const uint8_t ff[]{0x10, 8, 1, 2, 3, 4, 5, 6};
    protocol.on_frame({0x708, ff, 8, false, false});
    CHECK(port.sent.empty());
    if (end == 0) {
      transport_now = 1000;  // Retry must not precede timeout detection.
    } else if (end == 1) {
      const uint8_t cf[]{0x21, 7, 8};
      protocol.on_frame({0x708, cf, 3, false, false});
    } else if (end == 2) {
      const uint8_t sf[]{1, 42};
      protocol.on_frame({0x708, sf, 2, false, false});
    } else if (end == 3) {
      const uint8_t bad_sn[]{0x22, 7, 8};
      protocol.on_frame({0x708, bad_sn, 3, false, false});
    } else {
      port.accept = true;  // Replacement FF's successful FC supersedes refused FC.
      protocol.on_frame({0x708, ff, 8, false, false});
      CHECK_EQ(port.sent.size(), 1u);
    }
    port.accept = true;
    const size_t sent = port.sent.size();
    protocol.call_loop();
    CHECK_EQ(port.sent.size(), sent);
  }
  transport_now = 0;
}

TEST(isotp_b2_refused_overflow_fc_retry_expires) {
  transport_now = 0;
  transport_logs.clear();
  transport_log_levels.clear();
  can_gateway::GatewayPort port;
  isotp::IsoTpProtocol protocol(&port, 0x700, 0x708, false);
  protocol.set_max_message_size(8);
  protocol.setup();
  port.accept = false;
  const uint8_t ff[]{0x10, 9, 1, 2, 3, 4, 5, 6};
  protocol.on_frame({0x708, ff, 8, false, false});
  transport_now = 1000;
  port.accept = true;
  protocol.call_loop();
  CHECK(port.sent.empty());
  CHECK_EQ(protocol.transfers_failed(), 1u);
  CHECK_EQ(std::count_if(
               transport_logs.begin(), transport_logs.end(),
               [](const std::string &line) { return line.find("dropping expired flow control") != std::string::npos; }),
           1);
  protocol.call_loop();
  CHECK_EQ(protocol.transfers_failed(), 1u);
  transport_now = 0;
}

TEST(isotp_b2_empty_cf_cannot_extend_n_cr) {
  for (bool extended : {false, true}) {
    transport_now = 0;
    can_gateway::GatewayPort port;
    isotp::IsoTpProtocol protocol(&port, 0x700, 0x708, false);
    if (extended) {
      protocol.set_address_extension(0x13);
      protocol.set_receive_address(0xF1);
    }
    protocol.setup();
    const uint8_t ff[]{0x10, 8, 1, 2, 3, 4, 5, 6};
    const uint8_t ext_ff[]{0xF1, 0x10, 8, 1, 2, 3, 4, 5};
    protocol.on_frame({0x708, extended ? ext_ff : ff, 8, false, false});
    for (unsigned sn = 1; sn <= 9; sn++) {
      transport_now = sn * 100;
      const uint8_t cf[]{static_cast<uint8_t>(0x20 | sn)};
      const uint8_t ext_cf[]{0xF1, cf[0]};
      protocol.on_frame({0x708, extended ? ext_cf : cf, static_cast<uint8_t>(extended ? 2 : 1), false, false});
      CHECK(protocol.receiving());
    }
    CHECK_EQ(protocol.frames_ignored(), 9u);
    CHECK_EQ(port.sent.size(), 1u);  // Empty frames must not exhaust a granted block.
    transport_now = 1000;
    protocol.call_loop();
    CHECK(!protocol.receiving());
    CHECK_EQ(protocol.transfers_failed(), 1u);
  }
  transport_now = 0;
}

TEST(isotp_b2_empty_cf_does_not_consume_sequence) {
  transport_now = 0;
  can_gateway::GatewayPort port;
  isotp::IsoTpProtocol protocol(&port, 0x700, 0x708, false);
  protocol.setup();
  const uint8_t ff[]{0x10, 8, 1, 2, 3, 4, 5, 6};
  const uint8_t empty[]{0x21};
  const uint8_t valid[]{0x21, 7, 8};
  protocol.on_frame({0x708, ff, 8, false, false});
  protocol.on_frame({0x708, empty, 1, false, false});
  protocol.on_frame({0x708, valid, 3, false, false});
  CHECK_EQ(protocol.messages_received(), 1u);
  CHECK_EQ(protocol.transfers_failed(), 0u);
}

TEST(ccp_b2_negative_response_warns_without_callback_and_recovers) {
  can_gateway::GatewayPort port;
  ccp::CcpHub hub(&port);
  CHECK(hub.get_ccp_version());
  transport_logs.clear();
  reply(hub, port, 0x32);
  CHECK(hub.warning);
  CHECK(std::any_of(transport_logs.begin(), transport_logs.end(), [](const std::string &line) {
    return line.find("0x1B") != std::string::npos && line.find("0x32") != std::string::npos;
  }));
  CHECK(hub.get_ccp_version());
  reply(hub, port);
  CHECK(!hub.warning);
}

TEST(ccp_b2_collect_timeout_rejected_before_tx) {
  for (uint32_t timeout : {0u, 0x80000000u, 0xFFFFFFFFu}) {
    can_gateway::GatewayPort port;
    ccp::CcpHub hub(&port);
    hub.set_allow_write(true);
    hub.register_receive_id(0x702);
    auto req = daq_request();
    req.collect_timeout = timeout;
    CHECK(!hub.daq_read(req, {}));
    CHECK(port.sent.empty());
  }
}

TEST(ccp_b2_collect_timeout_maximum_across_clock_wrap) {
  transport_now = 0xFFFFFFF0;
  can_gateway::GatewayPort port;
  ccp::CcpHub hub(&port);
  hub.set_allow_write(true);
  hub.register_receive_id(0x702);
  auto req = daq_request();
  req.collect_timeout = 0x7FFFFFFF;
  CHECK(hub.daq_read(req, {}));
  for (unsigned i = 0; i < 5; i++)
    reply(hub, port);
  const size_t sent = port.sent.size();
  hub.call_loop();
  CHECK_EQ(port.sent.size(), sent);
  transport_now += 0x7FFFFFFE;
  hub.call_loop();
  CHECK_EQ(port.sent.size(), sent);
  transport_now++;
  hub.call_loop();
  CHECK_EQ(port.sent.size(), sent + 1);  // Bounded cleanup starts exactly at expiry.
  transport_now = 0;
}

TEST(ccp_b2_payload_boundaries_preserve_write_gate_and_wire_bytes) {
  for (bool templated : {false, true}) {
    for (size_t size : {1u, 5u}) {
      can_gateway::GatewayPort port;
      ccp::CcpHub hub(&port);
      ccp::CcpDownloadAction<> action;
      action.set_parent(&hub);
      const std::vector<uint8_t> data(size, 42);
      if (templated)
        action.set_data_template([data]() { return data; });
      else
        action.set_data_static(data);
      action.play();
      CHECK(port.sent.empty());
      hub.set_allow_write(true);
      action.play();
      CHECK_EQ(port.sent.size(), 1u);
      CHECK_EQ(port.sent.back().data[0], ccp::DNLOAD);
      CHECK_EQ(port.sent.back().data[2], size);
      CHECK_BYTES(port.sent.back().data + 3, data.data(), size);
    }
    for (size_t size : {1u, 8u}) {
      can_gateway::GatewayPort port;
      ccp::CcpHub hub(&port);
      ccp::CcpRawAction<> action;
      action.set_parent(&hub);
      std::vector<uint8_t> data(size, 0);
      data[0] = ccp::GET_CCP_VERSION;
      if (templated)
        action.set_data_template([data]() { return data; });
      else
        action.set_data_static(data);
      action.play();
      CHECK_EQ(port.sent.size(), 1u);
      CHECK_BYTES(port.sent.back().data, data.data(), size);
    }
  }
}

TEST(isotp_b2_payload_capacity_accepted_and_oversize_preserves_inflight) {
  for (bool templated : {false, true}) {
    can_gateway::GatewayPort port;
    isotp::IsoTpProtocol protocol(&port, 0x700, 0x708, false);
    protocol.set_max_message_size(8);
    protocol.setup();
    isotp::SendAction<> action;
    action.set_parent(&protocol);
    const std::vector<uint8_t> data(8, 42);
    if (templated)
      action.set_data_template([data]() { return data; });
    else
      action.set_data_static(data);
    action.play();
    CHECK(protocol.is_busy());
    const std::vector<uint8_t> oversize(65537, 99);
    CHECK(!protocol.send(oversize.data(), oversize.size()));
    protocol.call_loop();
    CHECK_EQ(port.sent.size(), 1u);
    CHECK_EQ(port.sent.back().data[0], 0x10);
    CHECK_EQ(port.sent.back().data[1], 8);
    CHECK_BYTES(port.sent.back().data + 2, data.data(), 6);
  }
}

TEST(isotp_b2_pending_fc_live_retry_and_clock_wrap) {
  transport_now = 0xFFFFFFF0;
  can_gateway::GatewayPort port;
  isotp::IsoTpProtocol protocol(&port, 0x700, 0x708, false);
  protocol.setup();
  port.accept = false;
  const uint8_t ff[]{0x10, 8, 1, 2, 3, 4, 5, 6};
  protocol.on_frame({0x708, ff, 8, false, false});
  transport_now += 999;
  port.accept = true;
  protocol.call_loop();
  CHECK_EQ(port.sent.size(), 1u);
  CHECK_EQ(port.sent.back().data[0], 0x30);
  protocol.call_loop();
  CHECK_EQ(port.sent.size(), 1u);
  transport_now++;
  protocol.call_loop();
  CHECK(!protocol.receiving());
  CHECK_EQ(protocol.transfers_failed(), 1u);
  transport_now = 0;
}

TEST(ccp_b2_negative_response_callback_observes_warning_once) {
  can_gateway::GatewayPort port;
  ccp::CcpHub hub(&port);
  unsigned errors = 0;
  hub.add_on_error_callback([&](uint8_t command, uint8_t code) {
    CHECK_EQ(command, ccp::GET_CCP_VERSION);
    CHECK_EQ(code, 0x32);
    CHECK(hub.warning);
    errors++;
  });
  CHECK(hub.get_ccp_version());
  reply(hub, port, 0x32);
  CHECK_EQ(errors, 1u);
  CHECK(hub.get_ccp_version());
  const uint8_t foreign[]{0xFF, 0, static_cast<uint8_t>(port.sent.back().data[1] + 1), 0, 0, 0, 0, 0};
  hub.on_frame({0x701, foreign, 8, false, false});
  CHECK(hub.warning);
  reply(hub, port);
  CHECK(!hub.warning);
  CHECK_EQ(errors, 1u);
}

TEST(isotp_b2_timeout_callback_can_replace_transfer_before_next_retry) {
  transport_now = 0;
  can_gateway::GatewayPort port;
  isotp::IsoTpProtocol protocol(&port, 0x700, 0x708, false);
  protocol.setup();
  const uint8_t ff[]{0x10, 8, 1, 2, 3, 4, 5, 6};
  unsigned errors = 0;
  protocol.add_on_error_callback([&](isotp::IsoTpError error) {
    CHECK_EQ(error, isotp::IsoTpError::TIMEOUT_CF);
    errors++;
    transport_now++;  // The callback crosses a millisecond after loop's time snapshot.
    protocol.on_frame({0x708, ff, 8, false, false});
  });
  port.accept = false;
  protocol.on_frame({0x708, ff, 8, false, false});
  transport_now = 1000;
  protocol.call_loop();
  CHECK_EQ(errors, 1u);
  CHECK(protocol.receiving());
  port.accept = true;
  protocol.call_loop();
  CHECK_EQ(port.sent.size(), 1u);
  if (!port.sent.empty())
    CHECK_EQ(port.sent.back().data[0], 0x30);
  transport_now = 0;
}
TEST(isotp_runtime_reports_sent_only_after_final_frame) {
  using namespace isotp;
  struct Consumer : IsoTpConsumer {
    unsigned sent{0};
    void on_message(const MessageView &) override {}
    void on_sent() override { this->sent++; }
  } consumer;
  for (uint16_t size : {3, 24}) {
    transport_now = 0;
    can_gateway::GatewayPort port;
    IsoTpProtocol protocol(&port, 0x700, 0x708, false);
    protocol.set_consumer(&consumer);
    protocol.setup();
    consumer.sent = 0;
    uint8_t request[24]{};
    CHECK(protocol.send(request, size));
    port.accept = false;
    protocol.call_loop();
    transport_now = 500;  // CAN backpressure has already consumed several P2 periods.
    protocol.call_loop();
    CHECK_EQ(consumer.sent, 0u);
    port.accept = true;
    protocol.call_loop();
    if (size > 7) {
      CHECK_EQ(consumer.sent, 0u);
      const uint8_t fc[] = {0x30, 0, 20};
      protocol.on_frame({0x708, fc, 3, false, false});
      protocol.call_loop();
      CHECK_EQ(consumer.sent, 0u);
      transport_now = 520;
      protocol.call_loop();
      CHECK_EQ(consumer.sent, 0u);
      transport_now = 540;
      protocol.call_loop();
    }
    CHECK_EQ(consumer.sent, 1u);
    protocol.call_loop();
    CHECK_EQ(consumer.sent, 1u);
    CHECK_EQ(protocol.messages_sent(), 1u);
  }
  transport_now = 0;
}

namespace {
using can_gateway::PortHealth;
size_t health_logs(const char *text) {
  return std::count_if(transport_logs.begin(), transport_logs.end(), [text](const std::string &line) {
    CHECK(line.find("degraded") == std::string::npos);
    return line.find(text) != std::string::npos;
  });
}
// Lines at one level naming `text`. Per-refusal DEBUG lines name the cause too, so the
// once-per-transition assertion counts only the WARN line.
size_t level_logs(char level, const char *text) {
  CHECK_EQ(transport_logs.size(), transport_log_levels.size());
  size_t n = 0;
  for (size_t i = 0; i < transport_logs.size() && i < transport_log_levels.size(); i++) {
    if (transport_log_levels[i] == level && transport_logs[i].find(text) != std::string::npos)
      n++;
  }
  return n;
}
struct ErrorConsumer : isotp::IsoTpConsumer {
  unsigned errors{0};
  void on_message(const isotp::MessageView &) override {}
  void on_error(isotp::IsoTpError error) override {
    CHECK_EQ(error, isotp::IsoTpError::PORT_DOWN);
    errors++;
  }
};
}  // namespace
TEST(isotp_port_down_aborts_tx_once_and_refuses_send) {
  transport_now = 0;
  can_gateway::GatewayPort port;
  isotp::IsoTpProtocol tp(&port, 0x700, 0x708, false);
  ErrorConsumer consumer;
  tp.set_consumer(&consumer);
  tp.setup();
  unsigned errors = 0;
  tp.add_on_error_callback([&](isotp::IsoTpError e) {
    CHECK_EQ(e, isotp::IsoTpError::PORT_DOWN);
    errors++;
  });
  const uint8_t data[9]{};
  CHECK(tp.send(data, 9));
  tp.call_loop();
  CHECK(tp.is_busy());
  const size_t sent = port.sent.size();
  port.health_value = PortHealth::BUS_OFF;
  CHECK(!tp.send(data, 9));
  CHECK(tp.is_busy());
  for (int i = 0; i < 20; i++) {
    tp.call_loop();
    CHECK(!tp.send(data, 9));
  }
  tp.call_loop();  // Deliver the final refused send.
  CHECK(!tp.is_busy());
  CHECK_EQ(errors, 22u);  // One aborted transfer and 21 refused requests.
  CHECK_EQ(consumer.errors, 22u);
  CHECK_EQ(tp.transfers_failed(), 1u);
  CHECK_EQ(tp.sends_refused(), 21u);
  CHECK_EQ(port.sent.size(), sent);
}
TEST(isotp_port_down_drops_pending_fc_no_replay_after_recovery) {
  transport_now = 0;
  can_gateway::GatewayPort port;
  port.accept = false;
  isotp::IsoTpProtocol tp(&port, 0x700, 0x708, false);
  tp.setup();
  const uint8_t ff[]{0x10, 9, 1, 2, 3, 4, 5, 6};
  tp.on_frame({0x708, ff, 8, false, false});
  port.health_value = PortHealth::BUS_OFF;
  tp.call_loop();
  const unsigned calls = port.inject_calls;
  // Even an incoming FF while down cannot call the gateway's inject choke point.
  tp.on_frame({0x708, ff, 8, false, false});
  tp.call_loop();
  CHECK_EQ(port.inject_calls, calls);
  port.accept = true;
  port.health_value = PortHealth::UP;
  tp.call_loop();
  CHECK(port.sent.empty());
}
TEST(isotp_port_down_aborts_rx_reassembly_with_port_down) {
  can_gateway::GatewayPort port;
  isotp::IsoTpProtocol tp(&port, 0x700, 0x708, false);
  tp.setup();
  unsigned errors = 0;
  tp.add_on_error_callback([&](isotp::IsoTpError e) {
    CHECK_EQ(e, isotp::IsoTpError::PORT_DOWN);
    errors++;
  });
  const uint8_t ff[]{0x10, 9, 1, 2, 3, 4, 5, 6};
  tp.on_frame({0x708, ff, 8, false, false});
  CHECK(tp.receiving());
  port.health_value = PortHealth::NOT_RUNNING;
  tp.call_loop();
  tp.call_loop();
  CHECK(!tp.receiving());
  CHECK_EQ(errors, 1u);
  CHECK_EQ(tp.transfers_failed(), 1u);
}
TEST(isotp_resumes_after_recovery) {
  can_gateway::GatewayPort port;
  isotp::IsoTpProtocol tp(&port, 0x700, 0x708, false);
  tp.setup();
  const uint8_t data[]{42};
  port.health_value = PortHealth::NOT_RUNNING;
  tp.call_loop();
  CHECK(!tp.send(data, 1));
  port.health_value = PortHealth::UP;
  tp.call_loop();
  CHECK(port.sent.empty());
  CHECK(tp.send(data, 1));
  tp.call_loop();
  CHECK_EQ(port.sent.size(), 1u);
  CHECK_EQ(port.sent[0].data[1], 42);
}
TEST(isotp_cause_once_per_transition) {
  transport_logs.clear();
  transport_log_levels.clear();
  can_gateway::GatewayPort port;
  isotp::IsoTpProtocol tp(&port, 0x700, 0x708, false);
  tp.set_log_name("mini_tp");
  tp.setup();
  const uint8_t data[]{42};
  for (int cycle = 0; cycle < 2; cycle++) {
    port.health_value = PortHealth::BUS_OFF;
    for (int i = 0; i < 20; i++) {
      tp.call_loop();
      CHECK(!tp.send(data, 1));
    }
    CHECK_EQ(level_logs('W', "bus-off"), cycle + 1u);
    CHECK_EQ(level_logs('D', "mini_tp: send refused: CAN port bus-off"), 20u * (cycle + 1u));
    CHECK_EQ(std::count(transport_log_levels.begin(), transport_log_levels.end(), 'W'), cycle + 1u);
    port.health_value = PortHealth::UP;
    tp.call_loop();
    tp.call_loop();
    CHECK_EQ(health_logs("recovered"), cycle + 1u);
    CHECK_EQ(std::count(transport_log_levels.begin(), transport_log_levels.end(), 'I'), cycle + 1u);
  }
}
TEST(isotp_healthy_no_health_lines) {
  transport_logs.clear();
  can_gateway::GatewayPort port;
  isotp::IsoTpProtocol tp(&port, 0x700, 0x708, false);
  tp.setup();
  const uint8_t data[]{42};
  for (int i = 0; i < 20; i++) {
    CHECK(tp.send(data, 1));
    tp.call_loop();
  }
  CHECK_EQ(port.sent.size(), 20u);
  CHECK_EQ(health_logs("CAN port"), 0u);
  CHECK_EQ(health_logs("recovered"), 0u);
}
class CcpHealthHub : public ccp::CcpHub {
 public:
  using CcpHub::CcpHub;
  uint8_t counter() const { return this->ctr_; }
};
TEST(ccp_port_down_refuses_before_counter_and_reports_fc) {
  can_gateway::GatewayPort port;
  CcpHealthHub hub(&port);
  unsigned errors = 0;
  hub.add_on_error_callback([&](uint8_t, uint8_t code) {
    CHECK_EQ(code, ccp::CCP_PORT_DOWN);
    errors++;
  });
  port.health_value = PortHealth::BUS_OFF;
  CHECK(!hub.connect());
  CHECK_EQ(errors, 0u);
  hub.call_loop();
  CHECK_EQ(errors, 1u);
  CHECK_EQ(hub.counter(), 0);
  CHECK_EQ(port.inject_calls, 0u);
  CHECK(!hub.read_memory(0, 0x1000, 1, {}));
  CHECK_EQ(errors, 1u);
  hub.call_loop();
  CHECK_EQ(errors, 2u);
  CHECK_EQ(hub.counter(), 0);
}
TEST(ccp_port_down_fails_in_flight_once) {
  can_gateway::GatewayPort port;
  ccp::CcpHub hub(&port);
  unsigned errors = 0;
  hub.add_on_error_callback([&](uint8_t, uint8_t code) {
    CHECK_EQ(code, ccp::CCP_PORT_DOWN);
    errors++;
  });
  CHECK(hub.connect());
  port.health_value = PortHealth::NOT_RUNNING;
  for (int i = 0; i < 20; i++)
    hub.call_loop();
  CHECK_EQ(errors, 1u);
  CHECK(hub.warning);
  CHECK_EQ(port.sent.size(), 1u);
}
TEST(ccp_port_down_aborts_daq_collect_teardown_after_recovery) {
  can_gateway::GatewayPort port;
  ccp::CcpHub hub(&port);
  hub.set_allow_write(true);
  hub.register_receive_id(0x702);
  unsigned done = 0, errors = 0;
  hub.add_on_error_callback([&](uint8_t, uint8_t) { ++errors; });
  CHECK(hub.daq_read(daq_request(), [&](const ccp::DaqReadResult &r) {
    done++;
    CHECK(!r.ok);
    CHECK(r.failed_step != nullptr);
    if (r.failed_step)
      CHECK_EQ(std::string(r.failed_step), std::string("port_down"));
  }));
  for (int i = 0; i < 5; i++)
    reply(hub, port);
  const size_t sent = port.sent.size();
  port.health_value = PortHealth::BUS_OFF;
  for (int i = 0; i < 20; i++)
    hub.call_loop();
  CHECK_EQ(done, 0u);
  CHECK_EQ(errors, 0u);
  CHECK_EQ(port.sent.size(), sent);
  CHECK(hub.warning);
  port.health_value = PortHealth::UP;
  hub.call_loop();
  hub.call_loop();
  CHECK_EQ(port.sent.size(), sent + 1);
  CHECK_EQ(port.sent.back().data[0], ccp::START_STOP_ALL);
  reply(hub, port);
  CHECK_EQ(port.sent.back().data[0], ccp::SET_S_STATUS);
  reply(hub, port);
  CHECK_EQ(done, 1u);
  hub.call_loop();
  CHECK_EQ(port.sent.size(), sent + 2);
  CHECK_EQ(errors, 0u);
}
TEST(ccp_port_down_daq_step_in_flight_reports_only_that_step) {
  // Interrupt each setup step; teardown refusals must neither notify nor fill the queue.
  for (unsigned step = 0; step < 5; ++step) {
    can_gateway::GatewayPort port;
    ccp::CcpHub hub(&port);
    hub.set_allow_write(true);
    hub.register_receive_id(0x702);
    unsigned errors = 0, done = 0;
    CHECK(hub.daq_read(daq_request(), [&](const ccp::DaqReadResult &r) {
      CHECK(!r.ok);
      ++done;
    }));
    for (unsigned i = 0; i < step; ++i)
      reply(hub, port);
    const uint8_t command = port.sent.back().data[0];
    const unsigned calls = port.inject_calls;
    hub.add_on_error_callback([&](uint8_t failed_command, uint8_t code) {
      CHECK_EQ(failed_command, command);
      CHECK_EQ(code, ccp::CCP_PORT_DOWN);
      ++errors;
    });
    port.health_value = PortHealth::BUS_OFF;
    for (unsigned i = 0; i < 20; ++i)
      hub.call_loop();
    CHECK_EQ(errors, 1u);
    CHECK_EQ(done, 0u);
    CHECK_EQ(port.inject_calls, calls);
    port.health_value = PortHealth::UP;
    hub.call_loop();
    CHECK_EQ(errors, 1u);
    CHECK_EQ(port.inject_calls, calls + 1);
    reply(hub, port);
    reply(hub, port);
    CHECK_EQ(done, 1u);
  }
}
TEST(ccp_port_down_refused_followups_are_silent) {
  for (unsigned kind : {0u, 1u, 2u}) {  // Memory read, memory write, DAQ read.
    can_gateway::GatewayPort port;
    ccp::CcpHub hub(&port);
    hub.set_allow_write(true);
    hub.register_receive_id(0x702);
    unsigned errors = 0, done = 0;
    hub.add_on_error_callback([&](uint8_t, uint8_t) { ++errors; });
    hub.add_on_response_callback([&](uint8_t cmd, uint8_t, std::vector<uint8_t>) {
      if (cmd == ccp::SET_MTA || cmd == ccp::GET_DAQ_SIZE)
        port.health_value = PortHealth::BUS_OFF;  // After completion, before the next submission.
    });
    if (kind == 0) {
      CHECK(hub.read_memory(0, 0x1000, 1, [&](bool ok, std::vector<uint8_t> data) {
        CHECK(!ok);
        CHECK(data.empty());
        ++done;
      }));
    } else if (kind == 1) {
      CHECK(hub.write_memory(0, 0x1000, {1}, [&](bool ok) {
        CHECK(!ok);
        ++done;
      }));
    } else {
      CHECK(hub.daq_read(daq_request(), [&](const ccp::DaqReadResult &r) {
        CHECK(!r.ok);
        ++done;
      }));
    }
    reply(hub, port);
    for (unsigned i = 0; i < 20; ++i)
      hub.call_loop();
    CHECK_EQ(done, kind == 2 ? 0u : 1u);
    CHECK_EQ(errors, 0u);
    CHECK_EQ(port.inject_calls, 1u);
    port.health_value = PortHealth::UP;
    hub.call_loop();
    CHECK_EQ(errors, 0u);
    CHECK_EQ(port.inject_calls, kind == 2 ? 2u : 1u);
    if (kind == 2) {
      reply(hub, port);
      reply(hub, port);
      CHECK_EQ(done, 1u);
      CHECK_EQ(errors, 0u);
    }
  }
}
TEST(ccp_resumes_after_recovery) {
  can_gateway::GatewayPort port;
  ccp::CcpHub hub(&port);
  port.health_value = PortHealth::BUS_OFF;
  hub.call_loop();
  CHECK(!hub.connect());
  port.health_value = PortHealth::UP;
  hub.call_loop();
  CHECK(port.sent.empty());
  CHECK(hub.connect());
  CHECK_EQ(port.sent.size(), 1u);
  CHECK_EQ(port.sent[0].data[1], 0);
}
TEST(ccp_cause_once_per_transition) {
  transport_logs.clear();
  transport_log_levels.clear();
  can_gateway::GatewayPort port;
  ccp::CcpHub hub(&port);
  for (int cycle = 0; cycle < 2; cycle++) {
    CHECK(hub.connect());  // The down edge must also finish an in-flight CRO.
    port.health_value = PortHealth::BUS_OFF;
    for (int i = 0; i < 20; i++) {
      hub.call_loop();
      CHECK(!hub.connect());
    }
    CHECK_EQ(level_logs('W', "bus-off"), cycle + 1u);
    CHECK_EQ(std::count(transport_log_levels.begin(), transport_log_levels.end(), 'W'), cycle + 1u);
    port.health_value = PortHealth::UP;
    hub.call_loop();
    hub.call_loop();
    CHECK_EQ(health_logs("recovered"), cycle + 1u);
    CHECK_EQ(std::count(transport_log_levels.begin(), transport_log_levels.end(), 'I'), cycle + 1u);
  }
}
TEST(ccp_healthy_no_health_lines) {
  transport_logs.clear();
  can_gateway::GatewayPort port;
  ccp::CcpHub hub(&port);
  for (int i = 0; i < 20; i++) {
    CHECK(hub.connect());
    reply(hub, port);
    hub.call_loop();
  }
  CHECK_EQ(port.sent.size(), 20u);
  CHECK_EQ(health_logs("CAN port"), 0u);
  CHECK_EQ(health_logs("recovered"), 0u);
}

TEST(ccp_port_down_refusal_code_survives_completion_callback) {
  can_gateway::GatewayPort port;
  ccp::CcpHub hub(&port);
  port.health_value = can_gateway::PortHealth::BUS_OFF;
  unsigned errors = 0;
  hub.add_on_error_callback([&](uint8_t, uint8_t code) {
    CHECK_EQ(code, ccp::CCP_PORT_DOWN);
    errors++;
  });
  hub.set_allow_write(true);
  CHECK(!hub.write_memory(0, 0x1000, {1}, [&](bool ok) {
    CHECK(!ok);
    port.health_value = can_gateway::PortHealth::UP;
  }));
  CHECK_EQ(errors, 0u);
  hub.call_loop();
  CHECK_EQ(errors, 1u);
}

TEST(ccp_sequence_refusal_code_survives_health_flip_after_send_check) {
  for (bool initially_up : {false, true}) {
    can_gateway::GatewayPort port;
    ccp::CcpHub hub(&port);
    port.health_value = initially_up ? PortHealth::UP : PortHealth::BUS_OFF;
    port.accept = false;
    port.after_operational_check = [&]() { port.health_value = initially_up ? PortHealth::BUS_OFF : PortHealth::UP; };
    unsigned errors = 0;
    hub.add_on_error_callback([&](uint8_t command, uint8_t code) {
      CHECK_EQ(command, ccp::SET_MTA);
      CHECK_EQ(code, initially_up ? ccp::CCP_SEND_REFUSED : ccp::CCP_PORT_DOWN);
      ++errors;
    });
    CHECK(!hub.read_memory(0, 0x1000, 1, {}));
    CHECK_EQ(errors, initially_up ? 1u : 0u);
    hub.call_loop();
    hub.call_loop();
    CHECK_EQ(errors, 1u);
    CHECK_EQ(port.inject_calls, initially_up ? 1u : 0u);
  }
}

TEST(isotp_port_down_refused_send_reports_once_per_request) {
  can_gateway::GatewayPort port;
  isotp::IsoTpProtocol tp(&port, 0x700, 0x708, false);
  ErrorConsumer consumer;
  tp.set_consumer(&consumer);
  tp.setup();
  unsigned errors = 0;
  tp.add_on_error_callback([&](isotp::IsoTpError e) {
    CHECK_EQ(e, isotp::IsoTpError::PORT_DOWN);
    errors++;
  });
  const uint8_t data[]{1};
  port.health_value = PortHealth::NOT_RUNNING;
  for (unsigned i = 1; i <= 5; i++) {
    CHECK(!tp.send(data, sizeof(data)));
    CHECK_EQ(errors, i - 1);
    CHECK_EQ(consumer.errors, i - 1);
    CHECK_EQ(tp.transfers_failed(), 0u);
    CHECK_EQ(tp.sends_refused(), i);
    CHECK(!tp.is_busy());
    tp.call_loop();
    CHECK_EQ(errors, i);
  }
  CHECK_EQ(port.inject_calls, 0u);
  port.health_value = PortHealth::UP;
  tp.call_loop();
  CHECK(port.sent.empty());
}
class IsoTpInjectProbe : public isotp::IsoTpProtocol {
 public:
  using IsoTpProtocol::IsoTpProtocol;
  using IsoTpProtocol::inject_frame_;
};
TEST(isotp_inject_frame_refuses_down_port) {
  can_gateway::GatewayPort port;
  IsoTpInjectProbe tp(&port, 0x700, 0x708, false);
  isotp::Frame fc{};
  fc.data[0] = 0x30;
  fc.dlc = 3;
  for (auto health : {PortHealth::BUS_OFF, PortHealth::NOT_RUNNING}) {
    port.health_value = health;
    CHECK(!tp.inject_frame_(fc));
    CHECK_EQ(port.inject_calls, 0u);
    CHECK(port.sent.empty());
  }
  // Transmit switched off with a healthy controller: the same gate holds.
  port.health_value = PortHealth::UP;
  port.tx_enabled = false;
  CHECK(!tp.inject_frame_(fc));
  CHECK_EQ(port.inject_calls, 0u);
  port.tx_enabled = true;
  CHECK(tp.inject_frame_(fc));
  CHECK_EQ(port.inject_calls, 1u);
}
TEST(ccp_port_down_direct_refusals_report_once_per_request) {
  can_gateway::GatewayPort port;
  CcpHealthHub hub(&port);
  unsigned errors = 0;
  hub.add_on_error_callback([&](uint8_t command, uint8_t code) {
    CHECK_EQ(command, ccp::CONNECT);
    CHECK_EQ(code, ccp::CCP_PORT_DOWN);
    errors++;
  });
  port.health_value = PortHealth::NOT_RUNNING;
  for (unsigned i = 1; i <= 5; i++) {
    CHECK(!hub.connect());
    CHECK_EQ(errors, i - 1);
    hub.call_loop();
    CHECK_EQ(errors, i);
  }
  CHECK_EQ(hub.counter(), 0);
  CHECK_EQ(port.inject_calls, 0u);
}

TEST(isotp_port_down_reentrant_refusal_is_deferred_and_recovers) {
  for (bool abort_in_flight : {false, true}) {
    can_gateway::GatewayPort port;
    isotp::IsoTpProtocol tp(&port, 0x700, 0x708, false);
    tp.setup();
    const uint8_t data[]{42};
    if (abort_in_flight)
      CHECK(tp.send(data, sizeof(data)));
    unsigned errors = 0, depth = 0, max_depth = 0;
    tp.add_on_error_callback([&](isotp::IsoTpError e) {
      CHECK_EQ(e, isotp::IsoTpError::PORT_DOWN);
      ++errors;
      max_depth = std::max(max_depth, ++depth);
      // Stop a broken synchronous implementation without overflowing the test runner's stack.
      if (depth < 4)
        CHECK_EQ(tp.send(data, sizeof(data)), port.operational());
      --depth;
    });
    port.health_value = PortHealth::BUS_OFF;
    if (!abort_in_flight) {
      CHECK(!tp.send(data, sizeof(data)));
      CHECK_EQ(errors, 0u);
    }
    for (unsigned i = 1; i <= 20; ++i) {
      tp.call_loop();
      CHECK_EQ(errors, i);
      CHECK_EQ(max_depth, 1u);
      CHECK_EQ(port.inject_calls, 0u);
    }
    CHECK_EQ(tp.transfers_failed(), abort_in_flight ? 1u : 0u);
    CHECK_EQ(tp.sends_refused(), abort_in_flight ? 20u : 21u);
    port.health_value = PortHealth::UP;
    tp.call_loop();  // The pending error's automation issues a new request after UP.
    CHECK_EQ(errors, 21u);
    CHECK_EQ(max_depth, 1u);
    CHECK_EQ(port.sent.size(), 1u);
    if (!port.sent.empty())
      CHECK_EQ(port.sent[0].data[1], 42);
    tp.call_loop();
    CHECK_EQ(port.sent.size(), 1u);
  }
}

TEST(ccp_port_down_reentrant_refusal_is_deferred_and_recovers) {
  for (unsigned kind : {0u, 1u, 2u}) {  // Direct command, sequence, and in-flight failure.
    can_gateway::GatewayPort port;
    CcpHealthHub hub(&port);
    const auto send = [&]() { return kind == 1 ? hub.read_memory(0, 0x1000, 1, {}) : hub.connect(); };
    if (kind == 2)
      CHECK(send());
    unsigned errors = 0, depth = 0, max_depth = 0;
    hub.add_on_error_callback([&](uint8_t command, uint8_t code) {
      CHECK_EQ(command, kind == 1 ? ccp::SET_MTA : ccp::CONNECT);
      CHECK_EQ(code, ccp::CCP_PORT_DOWN);
      ++errors;
      max_depth = std::max(max_depth, ++depth);
      if (depth < 4)
        CHECK_EQ(send(), port.operational());
      --depth;
    });
    port.health_value = PortHealth::BUS_OFF;
    if (kind != 2) {
      CHECK(!send());
      CHECK_EQ(errors, 0u);
    }
    const unsigned calls = port.inject_calls;
    for (unsigned i = 1; i <= 20; ++i) {
      hub.call_loop();
      CHECK_EQ(errors, i);
      CHECK_EQ(max_depth, 1u);
      CHECK_EQ(port.inject_calls, calls);
    }
    port.health_value = PortHealth::UP;
    hub.call_loop();
    CHECK_EQ(errors, 21u);
    CHECK_EQ(max_depth, 1u);
    CHECK_EQ(port.inject_calls, calls + 1);
    hub.call_loop();
    CHECK_EQ(port.inject_calls, calls + 1);
  }
}

TEST(ccp_port_down_refusal_queue_is_bounded_and_preserves_commands) {
  transport_logs.clear();
  transport_log_levels.clear();
  can_gateway::GatewayPort port;
  ccp::CcpHub hub(&port);
  std::vector<uint8_t> errors;
  hub.add_on_error_callback([&](uint8_t command, uint8_t code) {
    CHECK_EQ(code, ccp::CCP_PORT_DOWN);
    errors.push_back(command);
    CHECK(!hub.connect());  // Refill the queue while the saved batch is being delivered.
  });
  port.health_value = PortHealth::NOT_RUNNING;
  for (unsigned i = 0; i < 5; ++i) {
    CHECK(!hub.connect());
    CHECK(!hub.disconnect());
  }
  CHECK(errors.empty());
  hub.call_loop();
  CHECK_EQ(errors.size(), 8u);
  for (unsigned i = 0; i < errors.size(); ++i)
    CHECK_EQ(errors[i], i % 2 ? ccp::DISCONNECT : ccp::CONNECT);
  CHECK_EQ(health_logs("dropped 2 port-down refusal notifications"), 1u);
  for (size_t i = 0; i < transport_logs.size(); ++i) {
    if (transport_logs[i].find("dropped 2") != std::string::npos)
      CHECK_EQ(transport_log_levels[i], 'D');
  }
  hub.call_loop();
  CHECK_EQ(errors.size(), 16u);
  CHECK_EQ(health_logs("dropped 2 port-down refusal notifications"), 1u);
  CHECK_EQ(port.inject_calls, 0u);
}

TEST(ccp_port_down_daq_read_reports_one_deferred_error) {
  can_gateway::GatewayPort port;
  ccp::CcpHub hub(&port);
  hub.set_allow_write(true);
  hub.register_receive_id(0x702);
  unsigned errors = 0, done = 0;
  hub.add_on_error_callback([&](uint8_t command, uint8_t code) {
    CHECK_EQ(command, ccp::GET_DAQ_SIZE);
    CHECK_EQ(code, ccp::CCP_PORT_DOWN);
    ++errors;
  });
  hub.add_on_daq_read_callback([&](bool, uint16_t, uint16_t, std::vector<std::vector<uint8_t>>) { ++done; });
  port.health_value = PortHealth::BUS_OFF;
  CHECK(!hub.daq_read(daq_request(), [&](const ccp::DaqReadResult &) { ++done; }));
  CHECK_EQ(errors, 0u);
  hub.call_loop();
  CHECK_EQ(errors, 1u);
  hub.call_loop();
  CHECK_EQ(errors, 1u);
  CHECK_EQ(done, 0u);
  CHECK_EQ(port.inject_calls, 0u);
  port.health_value = PortHealth::UP;
  hub.call_loop();
  CHECK(port.sent.empty());
  CHECK(hub.daq_read(daq_request(), {}));
  CHECK_EQ(port.sent.size(), 1u);
}

TEST(isotp_switch_off_aborts_and_refuses_no_replay) {
  transport_now = 0;
  can_gateway::GatewayPort port;
  isotp::IsoTpProtocol tp(&port, 0x700, 0x708, false);
  ErrorConsumer consumer;
  tp.set_consumer(&consumer);
  tp.setup();
  unsigned errors = 0;
  tp.add_on_error_callback([&](isotp::IsoTpError e) {
    CHECK_EQ(e, isotp::IsoTpError::PORT_DOWN);
    errors++;
  });
  const uint8_t data[9]{};
  CHECK(tp.send(data, 9));
  tp.call_loop();
  CHECK(tp.is_busy());
  const size_t sent = port.sent.size();
  port.tx_enabled = false;
  CHECK(!tp.send(data, 9));
  CHECK(tp.is_busy());
  for (int i = 0; i < 20; i++) {
    tp.call_loop();
    CHECK(!tp.send(data, 9));
  }
  tp.call_loop();  // Deliver the final refused send.
  CHECK(!tp.is_busy());
  CHECK_EQ(errors, 22u);  // One aborted transfer and 21 refused requests.
  CHECK_EQ(consumer.errors, 22u);
  CHECK_EQ(tp.transfers_failed(), 1u);
  CHECK_EQ(tp.sends_refused(), 21u);
  CHECK_EQ(port.sent.size(), sent);
  port.tx_enabled = true;
  tp.call_loop();
  CHECK_EQ(port.sent.size(), sent);
}

TEST(isotp_ff_while_switch_off_no_fc_after_on) {
  transport_now = 0;
  can_gateway::GatewayPort port;
  port.accept = false;
  isotp::IsoTpProtocol tp(&port, 0x700, 0x708, false);
  tp.setup();
  const uint8_t ff[]{0x10, 9, 1, 2, 3, 4, 5, 6};
  tp.on_frame({0x708, ff, 8, false, false});
  port.tx_enabled = false;
  tp.call_loop();
  const unsigned calls = port.inject_calls;
  // Even an incoming FF while down cannot call the gateway's inject choke point.
  tp.on_frame({0x708, ff, 8, false, false});
  tp.call_loop();
  CHECK_EQ(port.inject_calls, calls);
  port.accept = true;
  port.tx_enabled = true;
  tp.call_loop();
  CHECK(port.sent.empty());
}
TEST(isotp_switch_off_aborts_rx) {
  can_gateway::GatewayPort port;
  isotp::IsoTpProtocol tp(&port, 0x700, 0x708, false);
  tp.setup();
  unsigned errors = 0;
  tp.add_on_error_callback([&](isotp::IsoTpError e) {
    CHECK_EQ(e, isotp::IsoTpError::PORT_DOWN);
    errors++;
  });
  const uint8_t ff[]{0x10, 9, 1, 2, 3, 4, 5, 6};
  tp.on_frame({0x708, ff, 8, false, false});
  CHECK(tp.receiving());
  port.tx_enabled = false;
  tp.call_loop();
  tp.call_loop();
  CHECK(!tp.receiving());
  CHECK_EQ(errors, 1u);
  CHECK_EQ(tp.transfers_failed(), 1u);
}
TEST(isotp_switch_off_cause_once_per_transition) {
  transport_logs.clear();
  transport_log_levels.clear();
  can_gateway::GatewayPort port;
  isotp::IsoTpProtocol tp(&port, 0x700, 0x708, false);
  tp.set_log_name("mini_tp");
  tp.setup();
  const uint8_t data[]{42};
  for (int cycle = 0; cycle < 2; cycle++) {
    port.tx_enabled = false;
    for (int i = 0; i < 20; i++) {
      tp.call_loop();
      CHECK(!tp.send(data, 1));
    }
    CHECK_EQ(level_logs('W', "transmit switched off"), cycle + 1u);
    CHECK_EQ(level_logs('D', "send refused: CAN port transmit switched off"), 20u * (cycle + 1u));
    CHECK_EQ(std::count(transport_log_levels.begin(), transport_log_levels.end(), 'W'), cycle + 1u);
    port.tx_enabled = true;
    tp.call_loop();
    tp.call_loop();
    CHECK_EQ(health_logs("recovered"), cycle + 1u);
    CHECK_EQ(std::count(transport_log_levels.begin(), transport_log_levels.end(), 'I'), cycle + 1u);
  }
}
TEST(ccp_switch_off_refuses_before_counter) {
  can_gateway::GatewayPort port;
  CcpHealthHub hub(&port);
  unsigned errors = 0;
  hub.add_on_error_callback([&](uint8_t, uint8_t code) {
    CHECK_EQ(code, ccp::CCP_PORT_DOWN);
    errors++;
  });
  port.tx_enabled = false;
  CHECK(!hub.connect());
  CHECK_EQ(errors, 0u);
  hub.call_loop();
  CHECK_EQ(errors, 1u);
  CHECK_EQ(hub.counter(), 0);
  CHECK_EQ(port.inject_calls, 0u);
  CHECK(!hub.read_memory(0, 0x1000, 1, {}));
  CHECK_EQ(errors, 1u);
  hub.call_loop();
  CHECK_EQ(errors, 2u);
  CHECK_EQ(hub.counter(), 0);
}
TEST(ccp_switch_off_refuses_and_fails_in_flight_no_replay) {
  can_gateway::GatewayPort port;
  ccp::CcpHub hub(&port);
  unsigned errors = 0;
  hub.add_on_error_callback([&](uint8_t, uint8_t code) {
    CHECK_EQ(code, ccp::CCP_PORT_DOWN);
    errors++;
  });
  CHECK(hub.connect());
  port.tx_enabled = false;
  for (int i = 0; i < 20; i++)
    hub.call_loop();
  CHECK_EQ(errors, 1u);
  CHECK(hub.warning);
  CHECK_EQ(port.sent.size(), 1u);
  CHECK(!hub.connect());
  CHECK_EQ(errors, 1u);
  hub.call_loop();
  CHECK_EQ(errors, 2u);
  port.tx_enabled = true;
  hub.call_loop();
  CHECK_EQ(port.sent.size(), 1u);
}

TEST(ccp_switch_off_daq_teardown_after_on) {
  can_gateway::GatewayPort port;
  ccp::CcpHub hub(&port);
  hub.set_allow_write(true);
  hub.register_receive_id(0x702);
  unsigned done = 0, errors = 0;
  hub.add_on_error_callback([&](uint8_t, uint8_t) { ++errors; });
  CHECK(hub.daq_read(daq_request(), [&](const ccp::DaqReadResult &r) {
    done++;
    CHECK(!r.ok);
    CHECK(r.failed_step != nullptr);
    if (r.failed_step)
      CHECK_EQ(std::string(r.failed_step), std::string("port_down"));
  }));
  for (int i = 0; i < 5; i++)
    reply(hub, port);
  const size_t sent = port.sent.size();
  port.tx_enabled = false;
  for (int i = 0; i < 20; i++)
    hub.call_loop();
  CHECK_EQ(done, 0u);
  CHECK_EQ(errors, 0u);
  CHECK_EQ(port.sent.size(), sent);
  CHECK(hub.warning);
  port.tx_enabled = true;
  hub.call_loop();
  hub.call_loop();
  CHECK_EQ(port.sent.size(), sent + 1);
  CHECK_EQ(port.sent.back().data[0], ccp::START_STOP_ALL);
  reply(hub, port);
  CHECK_EQ(port.sent.back().data[0], ccp::SET_S_STATUS);
  reply(hub, port);
  CHECK_EQ(done, 1u);
  hub.call_loop();
  CHECK_EQ(port.sent.size(), sent + 2);
  CHECK_EQ(errors, 0u);
}
TEST(ccp_switch_off_cause_once_per_transition) {
  transport_logs.clear();
  transport_log_levels.clear();
  can_gateway::GatewayPort port;
  ccp::CcpHub hub(&port);
  for (int cycle = 0; cycle < 2; cycle++) {
    CHECK(hub.connect());  // The down edge must also finish an in-flight CRO.
    port.tx_enabled = false;
    for (int i = 0; i < 20; i++) {
      hub.call_loop();
      CHECK(!hub.connect());
    }
    CHECK_EQ(level_logs('W', "transmit switched off"), cycle + 1u);
    CHECK_EQ(level_logs('D', "refused: CAN port transmit switched off"), 20u * (cycle + 1u));
    CHECK_EQ(std::count(transport_log_levels.begin(), transport_log_levels.end(), 'W'), cycle + 1u);
    port.tx_enabled = true;
    hub.call_loop();
    hub.call_loop();
    CHECK_EQ(health_logs("recovered"), cycle + 1u);
    CHECK_EQ(std::count(transport_log_levels.begin(), transport_log_levels.end(), 'I'), cycle + 1u);
  }
}

TEST(isotp_switch_off_reentrant_refusal_is_deferred_and_recovers) {
  for (bool abort_in_flight : {false, true}) {
    can_gateway::GatewayPort port;
    isotp::IsoTpProtocol tp(&port, 0x700, 0x708, false);
    tp.setup();
    const uint8_t data[]{42};
    if (abort_in_flight)
      CHECK(tp.send(data, sizeof(data)));
    unsigned errors = 0, depth = 0, max_depth = 0;
    tp.add_on_error_callback([&](isotp::IsoTpError e) {
      CHECK_EQ(e, isotp::IsoTpError::PORT_DOWN);
      ++errors;
      max_depth = std::max(max_depth, ++depth);
      // Stop a broken synchronous implementation without overflowing the test runner's stack.
      if (depth < 4)
        CHECK_EQ(tp.send(data, sizeof(data)), port.tx_ready());
      --depth;
    });
    port.tx_enabled = false;
    if (!abort_in_flight) {
      CHECK(!tp.send(data, sizeof(data)));
      CHECK_EQ(errors, 0u);
    }
    for (unsigned i = 1; i <= 20; ++i) {
      tp.call_loop();
      CHECK_EQ(errors, i);
      CHECK_EQ(max_depth, 1u);
      CHECK_EQ(port.inject_calls, 0u);
    }
    port.tx_enabled = true;
    tp.call_loop();  // The pending error's automation issues a new request after UP.
    CHECK_EQ(errors, 21u);
    CHECK_EQ(max_depth, 1u);
    CHECK_EQ(port.sent.size(), 1u);
    if (!port.sent.empty())
      CHECK_EQ(port.sent[0].data[1], 42);
    tp.call_loop();
    CHECK_EQ(port.sent.size(), 1u);
  }
}

TEST(ccp_switch_off_reentrant_refusal_is_deferred_and_recovers) {
  for (unsigned kind : {0u, 1u, 2u}) {  // Direct command, sequence, and in-flight failure.
    can_gateway::GatewayPort port;
    CcpHealthHub hub(&port);
    const auto send = [&]() { return kind == 1 ? hub.read_memory(0, 0x1000, 1, {}) : hub.connect(); };
    if (kind == 2)
      CHECK(send());
    unsigned errors = 0, depth = 0, max_depth = 0;
    hub.add_on_error_callback([&](uint8_t command, uint8_t code) {
      CHECK_EQ(command, kind == 1 ? ccp::SET_MTA : ccp::CONNECT);
      CHECK_EQ(code, ccp::CCP_PORT_DOWN);
      ++errors;
      max_depth = std::max(max_depth, ++depth);
      if (depth < 4)
        CHECK_EQ(send(), port.tx_ready());
      --depth;
    });
    port.tx_enabled = false;
    if (kind != 2) {
      CHECK(!send());
      CHECK_EQ(errors, 0u);
    }
    const unsigned calls = port.inject_calls;
    for (unsigned i = 1; i <= 20; ++i) {
      hub.call_loop();
      CHECK_EQ(errors, i);
      CHECK_EQ(max_depth, 1u);
      CHECK_EQ(port.inject_calls, calls);
    }
    port.tx_enabled = true;
    hub.call_loop();
    CHECK_EQ(errors, 21u);
    CHECK_EQ(max_depth, 1u);
    CHECK_EQ(port.inject_calls, calls + 1);
    hub.call_loop();
    CHECK_EQ(port.inject_calls, calls + 1);
  }
}

namespace {
struct MessageConsumer : isotp::IsoTpConsumer {
  std::vector<std::vector<uint8_t>> messages;
  unsigned errors{0};
  void on_message(const isotp::MessageView &msg) override { messages.emplace_back(msg.data, msg.data + msg.size); }
  void on_error(isotp::IsoTpError) override { errors++; }
};
}  // namespace

TEST(isotp_switch_off_delivers_single_frames) {
  transport_now = 0;
  can_gateway::GatewayPort port;
  isotp::IsoTpProtocol tp(&port, 0x700, 0x708, false);
  MessageConsumer consumer;
  tp.set_consumer(&consumer);
  unsigned callbacks = 0;
  tp.add_on_message_callback([&](isotp::MessageView) { callbacks++; });
  tp.setup();
  port.tx_enabled = false;
  tp.call_loop();  // Switch-off edge.
  const uint8_t sf[]{0x03, 0x62, 0x01, 0x02};
  tp.on_frame({0x708, sf, 4, false, false});
  CHECK_EQ(consumer.messages.size(), 1u);
  if (!consumer.messages.empty())
    CHECK(consumer.messages[0] == std::vector<uint8_t>({0x62, 0x01, 0x02}));
  CHECK_EQ(callbacks, 0u);
  tp.call_loop();
  CHECK_EQ(callbacks, 1u);
  CHECK_EQ(tp.messages_received(), 1u);
  // First and Consecutive Frames stay dropped: no flow control now, none after switch-on.
  const uint8_t ff[]{0x10, 9, 1, 2, 3, 4, 5, 6};
  const uint8_t cf[]{0x21, 7, 8, 9};
  tp.on_frame({0x708, ff, 8, false, false});
  CHECK(!tp.receiving());
  tp.on_frame({0x708, cf, 4, false, false});
  tp.call_loop();
  CHECK_EQ(consumer.messages.size(), 1u);
  CHECK_EQ(port.inject_calls, 0u);
  port.tx_enabled = true;
  tp.call_loop();
  tp.call_loop();
  CHECK_EQ(port.inject_calls, 0u);
  CHECK(port.sent.empty());
  CHECK_EQ(consumer.errors, 0u);
  // Bus-off and not-running keep A4's behaviour: nothing is delivered, switch or not.
  for (auto health : {PortHealth::BUS_OFF, PortHealth::NOT_RUNNING}) {
    for (bool enabled : {false, true}) {
      port.health_value = health;
      port.tx_enabled = enabled;
      tp.on_frame({0x708, sf, 4, false, false});
    }
  }
  CHECK_EQ(consumer.messages.size(), 1u);
  CHECK_EQ(port.inject_calls, 0u);
}

TEST(isotp_listen_only_port_unaffected_by_switch_as_is) {
  // D6, kept and documented (#184): a behavior change must invert this assertion, do not delete
  transport_now = 0;
  transport_logs.clear();
  transport_log_levels.clear();
  can_gateway::GatewayPort port;
  port.listen_only = true;
  port.tx_enabled = false;
  isotp::IsoTpProtocol tp(&port, 0x700, 0x708, false);
  MessageConsumer consumer;
  tp.set_consumer(&consumer);
  tp.setup();
  for (int i = 0; i < 3; i++)
    tp.call_loop();
  CHECK_EQ(level_logs('W', "transmit switched off"), 0u);  // No switch edge on a listen-only port.
  const uint8_t sf[]{0x02, 0x50, 0x03};
  tp.on_frame({0x708, sf, 3, false, false});
  // Multi-frame: the listen-only port refuses our flow control, another tester's FC drives the peer.
  const uint8_t ff[]{0x10, 9, 1, 2, 3, 4, 5, 6};
  const uint8_t cf[]{0x21, 7, 8, 9};
  tp.on_frame({0x708, ff, 8, false, false});
  CHECK(tp.receiving());
  CHECK_EQ(port.inject_calls, 1u);
  tp.call_loop();
  CHECK_EQ(port.inject_calls, 2u);
  tp.on_frame({0x708, cf, 4, false, false});
  CHECK_EQ(consumer.messages.size(), 2u);
  if (consumer.messages.size() == 2) {
    CHECK(consumer.messages[0] == std::vector<uint8_t>({0x50, 0x03}));
    CHECK(consumer.messages[1] == std::vector<uint8_t>({1, 2, 3, 4, 5, 6, 7, 8, 9}));
  }
  CHECK_EQ(consumer.errors, 0u);
  tp.call_loop();
  CHECK(port.sent.empty());  // inject refuses a listen-only port (CANNOT_TRANSMIT).
}

TEST(isotp_inject_frame_gate_catches_switch_off_mid_loop) {
  // An on_error automation may switch transmit off after loop() read the port as UP; the
  // inject_frame_ gate is then the one that holds back the queued frame.
  transport_now = 0;
  can_gateway::GatewayPort port;
  isotp::IsoTpProtocol tp(&port, 0x700, 0x708, false);
  tp.setup();
  const uint8_t data[]{42};
  port.tx_enabled = false;
  tp.call_loop();
  CHECK(!tp.send(data, 1));  // Its refusal is delivered from the next loop pass.
  port.tx_enabled = true;
  CHECK(tp.send(data, 1));
  unsigned errors = 0;
  tp.add_on_error_callback([&](isotp::IsoTpError) {
    errors++;
    port.tx_enabled = false;
  });
  tp.call_loop();
  CHECK_EQ(errors, 1u);
  CHECK_EQ(port.inject_calls, 0u);
  CHECK(port.sent.empty());
}

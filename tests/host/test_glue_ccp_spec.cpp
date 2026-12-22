// S3: acceptance tests use the extracted production hub, actions and gateway drain.
#include "harness.h"
#define USE_CCP_WRITE
#include "transport_runtime.h"

#include <cstdlib>
#include <new>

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

namespace esphome::can_gateway {
#include "transport_observe_drain.inc"
}
using namespace esphome;

namespace {
struct ProbeHub : ccp::CcpHub {
  using CcpHub::CcpHub;
  size_t read_capacity() const { return this->read_data_.capacity(); }
  uint8_t counter() const { return this->ctr_; }
  bool in_flight() const { return this->in_flight_; }
  const auto &values() const { return this->daq_read_result_.values; }
  bool collecting() const { return this->daq_collecting_; }
};
struct Fixture {
  can_gateway::GatewayPort port;
  ProbeHub hub{&port};
  Fixture() {
    transport_now = 0;
    transport_logs.clear();
    transport_log_levels.clear();
    hub.set_allow_write(true);
    hub.register_receive_id(0x701);
    hub.register_receive_id(0x702);
    hub.register_receive_id(0x703);
  }
  // Default payload; a GET_DAQ_SIZE reply carries one ODT and first PID 0, which sample() uses.
  void crm(uint8_t rc = 0) {
    const bool daq_size = !port.sent.empty() && port.sent.back().data[0] == ccp::GET_DAQ_SIZE;
    crm(rc, daq_size ? std::vector<uint8_t>{1, 0, 0, 0, 0} : std::vector<uint8_t>{1, 2, 3, 4, 5});
  }
  void crm(uint8_t rc, std::vector<uint8_t> payload) {
    CHECK(!port.sent.empty());
    if (port.sent.empty())
      return;
    std::vector<uint8_t> data{0xFF, rc, port.sent.back().data[1]};
    data.insert(data.end(), payload.begin(), payload.end());
    hub.on_frame({0x701, data.data(), static_cast<uint8_t>(data.size()), false, false});
  }
  void sample(std::vector<uint8_t> data, uint32_t id = 0x702) {
    hub.on_frame({id, data.data(), static_cast<uint8_t>(data.size()), false, false});
  }
  ccp::DaqReadRequest request() const {
    ccp::DaqReadRequest req;
    req.fields = {{1, 2, 0x10203040}};
    req.require_anchor = false;
    req.samples = 1;
    req.collect_timeout = 20;
    return req;
  }
  void setup_daq(const ccp::DaqReadRequest &req, std::function<void(const ccp::DaqReadResult &)> cb) {
    CHECK(hub.daq_read(req, std::move(cb)));
    const unsigned steps = 4 + req.fields.size() + (req.require_anchor ? 1 : 0);
    for (unsigned i = 0; i < steps; i++)
      crm();
    CHECK(hub.collecting());
  }
  void teardown() {
    CHECK_EQ(port.sent.back().data[0], ccp::START_STOP_ALL);
    CHECK_EQ(port.sent.back().data[2], 0);
    crm();
    CHECK_EQ(port.sent.back().data[0], ccp::SET_S_STATUS);
    CHECK_EQ(port.sent.back().data[2], 0);
    crm();
  }
};
void reason(const char *text, char level = 'W') {
  CHECK_EQ(transport_logs.size(), transport_log_levels.size());
  unsigned found = 0;
  for (size_t i = 0; i < transport_logs.size(); ++i)
    if (transport_log_levels[i] == level && transport_logs[i].find(text) != std::string::npos)
      ++found;
  CHECK_EQ(found, 1u);
}
unsigned logged(const char *text) {
  unsigned found = 0;
  for (const auto &line : transport_logs)
    if (line.find(text) != std::string::npos)
      ++found;
  return found;
}
void failed_step(const ccp::DaqReadResult &r, const char *expected) {
  CHECK(!r.ok);
  CHECK(r.failed_step != nullptr);
  if (r.failed_step)
    CHECK_EQ(std::string(r.failed_step), std::string(expected));
}
}  // namespace

TEST(gateway_transport_rearm_only_for_backlog) {
  can_gateway::GatewayPort port;
  const auto wakes = transport_loop_wakes;
  port.observe_ring_ = nullptr;
  port.drain_observations_();
  CHECK_EQ(transport_loop_wakes, wakes);
  port.observe_ring_ = &port.observation_ring;
  port.max_frames_per_loop_ = 1;
  std::vector<uint32_t> ids;
  port.subscribers_.push_back({0, false, true,
                               [](void *ctx, const can_gateway::FrameView &view) {
                                 static_cast<std::vector<uint32_t> *>(ctx)->push_back(view.can_id);
                               },
                               &ids});
  for (uint32_t id : {1, 2}) {
    can_gateway::FrameRecord record{};
    record.can_id = id;
    CHECK(port.observation_ring.push(record));
  }
  port.drain_observations_();
  CHECK(ids == std::vector<uint32_t>{1});
  CHECK_EQ(transport_loop_wakes, wakes + 1);
  CHECK_EQ(port.observe_wake_pending_.load(), 1);
  port.drain_observations_();
  CHECK(ids == (std::vector<uint32_t>{1, 2}));
  CHECK_EQ(transport_loop_wakes, wakes + 1);
  CHECK_EQ(port.observe_wake_pending_.load(), 0);
}

// Mutation: make setup/loop submit CONNECT without a request.
TEST(ccp_s3_idle_setup_and_recovery_send_nothing) {
  Fixture f;
  f.hub.set_daq_anchor(0, 0x1000, {0xAA});
  unsigned callbacks = 0;
  f.hub.add_on_response_callback([&](uint8_t, uint8_t, std::vector<uint8_t>) { ++callbacks; });
  f.hub.setup();
  for (auto health : {can_gateway::PortHealth::UP, can_gateway::PortHealth::BUS_OFF, can_gateway::PortHealth::UP}) {
    f.port.health_value = health;
    for (unsigned i = 0; i < 100; ++i) {
      transport_now++;
      f.hub.call_loop();
    }
  }
  CHECK_EQ(f.port.inject_calls, 0u);
  CHECK(f.port.sent.empty());
  CHECK_EQ(callbacks, 0u);
  CHECK_EQ(f.hub.counter(), 0);
}

// Mutation: move counter consumption past inject, or check write permission before enabled.
TEST(ccp_s3_gate_order_and_inject_refusal_counter) {
  Fixture f;
  f.hub.set_allow_write(false);
  f.hub.set_enabled(false);
  const uint8_t write[]{ccp::SET_S_STATUS};
  CHECK(!f.hub.raw(write, sizeof(write)));
  reason("component disabled");
  CHECK_EQ(transport_logs.size(), 1u);
  CHECK_EQ(f.hub.counter(), 0);
  CHECK_EQ(f.port.inject_calls, 0u);
  f.hub.set_enabled(true);
  CHECK(!f.hub.raw(write, sizeof(write)));
  reason("allow_write is false");
  CHECK_EQ(f.hub.counter(), 0);
  CHECK_EQ(f.port.inject_calls, 0u);
  f.port.accept = false;
  CHECK(!f.hub.connect());
  reason("CAN port cannot transmit");
  CHECK_EQ(f.hub.counter(), 1);
  CHECK_EQ(f.port.inject_calls, 1u);
  CHECK(!f.hub.in_flight());
  f.port.accept = true;
  CHECK(f.hub.connect());
  CHECK_EQ(f.port.sent.back().data[1], 1);
  CHECK(!f.hub.connect());
  reason("still in flight");
  CHECK_EQ(f.hub.counter(), 2);
  CHECK_EQ(f.port.inject_calls, 2u);
}

// Mutation: drop any of the fourteen opcodes from is_write_command, or bypass allow_write_.
TEST(ccp_s3_all_write_opcodes_refused_before_inject) {
  for (uint8_t opcode : {0x03, 0x23, 0x16, 0x19, 0x10, 0x18, 0x22, 0x11, 0x0C, 0x21, 0x20, 0x13, 0x12, 0x05}) {
    Fixture f;
    f.hub.set_allow_write(false);
    CHECK(ccp::is_write_command(opcode));
    CHECK(!f.hub.raw(&opcode, 1));
    reason("allow_write is false");
    CHECK_EQ(f.port.inject_calls, 0u);
    CHECK_EQ(f.hub.counter(), 0);
  }
}

// D1 (fixed in #181): service/security/test commands require write permission; DAQ control stays ungated.
TEST(ccp_s3_service_codes_need_allow_write) {
  for (uint8_t opcode : {0x21, 0x20, 0x13, 0x12, 0x05, 0x06, 0x08, 0x14}) {
    Fixture f;
    f.hub.set_allow_write(false);
    const bool gated = opcode != 0x06 && opcode != 0x08 && opcode != 0x14;
    CHECK_EQ(ccp::is_write_command(opcode), gated);
    ccp::CcpRawAction<> action;
    action.set_parent(&f.hub);
    action.set_data_static({opcode});
    action.play();
    CHECK_EQ(f.port.sent.size(), gated ? 0u : 1u);
    CHECK_EQ(f.hub.counter(), gated ? 0 : 1);
    if (gated) {
      reason("allow_write is false");
      f.hub.set_allow_write(true);
      action.play();
      CHECK_EQ(f.port.sent.size(), 1u);
    }
  }
}

// Mutation: pass extended/RTR=true, omit zero-padding/counter replacement, or stop wrapping.
TEST(ccp_s3_raw_wire_envelope_and_counter_wrap) {
  Fixture f;
  for (unsigned i = 0; i < 258; ++i) {
    ccp::CcpRawAction<> action;
    action.set_parent(&f.hub);
    action.set_data_static({0x1B, 0xEE, 0xA5});
    action.play();
    CHECK_EQ(f.port.sent.size(), i + 1u);
    const auto &frame = f.port.sent.back();
    CHECK_EQ(frame.id, 0x700u);
    CHECK_EQ(frame.dlc, 8);
    CHECK(!frame.extended);
    CHECK(!frame.rtr);
    const uint8_t expected[]{0x1B, static_cast<uint8_t>(i), 0xA5, 0, 0, 0, 0, 0};
    CHECK_BYTES(frame.data, expected, 8);
    f.crm();
  }
  CHECK_EQ(f.hub.counter(), 2);
}

// Mutation: change >= timeout to >, suppress warning/error, or resend timed-out CRO.
TEST(ccp_s3_plain_timeout_warns_once_without_retry) {
  Fixture f;
  unsigned errors = 0;
  f.hub.add_on_error_callback([&](uint8_t cmd, uint8_t rc) {
    CHECK_EQ(cmd, 0x1B);
    CHECK_EQ(rc, 0xFE);
    CHECK(f.hub.warning);
    ++errors;
  });
  CHECK(f.hub.get_ccp_version());
  transport_now = 99;
  f.hub.call_loop();
  CHECK_EQ(errors, 0u);
  transport_now = 100;
  f.hub.call_loop();
  CHECK_EQ(errors, 1u);
  for (unsigned i = 0; i < 100; ++i) {
    transport_now += 100;
    f.hub.call_loop();
  }
  CHECK_EQ(errors, 1u);
  CHECK_EQ(f.port.sent.size(), 1u);
  CHECK_EQ(f.port.inject_calls, 1u);
  CHECK(!f.hub.in_flight());
}

// Mutation: accept size 0/6, zero read length, or an empty write payload.
TEST(ccp_s3_invalid_runtime_arguments_send_nothing) {
  Fixture f;
  unsigned callbacks = 0;
  for (uint8_t size : {0, 6}) {
    CHECK(!f.hub.upload(size));
    CHECK(!f.hub.short_up(size, 0, 0x1000));
  }
  CHECK(!f.hub.read_memory(0, 0x1000, 0, [&](bool ok, std::vector<uint8_t> data) {
    CHECK(!ok);
    CHECK(data.empty());
    ++callbacks;
  }));
  CHECK(!f.hub.write_memory(0, 0x1000, {}, [&](bool) { ++callbacks; }));
  const uint8_t data[7]{1, 2, 3, 4, 5, 6, 7};
  CHECK(!f.hub.unlock(data, 7));
  CHECK(!f.hub.diag_service(data, 7));
  CHECK(!f.hub.action_service(data, 7));
  CHECK_EQ(f.port.inject_calls, 0u);
  CHECK_EQ(callbacks, 1u);
}

// D8 (fixed in #182): each early argument refusal logs its reason and sets the warning, fires
// no on_error, and narrows a size or length only after the range check (261 is not UPLOAD 5, and
// a 262-byte service payload is not a 6-byte one).
// Mutation: drop a refusal's log or status_set_warning, or narrow size/length before the check
// (a uint8_t service length or a uint8_t action size).
TEST(ccp_s3_argument_refusals_warn_with_reason) {
  const uint8_t data[7]{1, 2, 3, 4, 5, 6, 7};
  const std::vector<uint8_t> big(262, 0x11);  // A lambda's vec.size(): 262 & 0xFF == 6.
  const std::vector<std::pair<const char *, std::function<bool(ccp::CcpHub &)>>> cases{
      {"upload refused: size 0 outside 1-5", [](ccp::CcpHub &h) { return h.upload(0); }},
      {"upload refused: size 6 outside 1-5", [](ccp::CcpHub &h) { return h.upload(6); }},
      {"upload refused: size 261 outside 1-5", [](ccp::CcpHub &h) { return h.upload(261); }},
      {"short_up refused: size 261 outside 1-5", [](ccp::CcpHub &h) { return h.short_up(261, 0, 0x1000); }},
      {"short_up refused: size 0 outside 1-5", [](ccp::CcpHub &h) { return h.short_up(0, 0, 0x1000); }},
      {"read_memory refused: length 0 outside 1-65535", [](ccp::CcpHub &h) { return h.read_memory(0, 0, 0, {}); }},
      {"read_memory refused: length 65537 outside 1-65535",
       [](ccp::CcpHub &h) { return h.read_memory(0, 0, 65537, {}); }},
      {"write_memory refused: data is empty", [](ccp::CcpHub &h) { return h.write_memory(0, 0, {}); }},
      {"unlock refused: key length 7 outside 0-6", [&](ccp::CcpHub &h) { return h.unlock(data, 7); }},
      {"diag_service refused: data length 7 outside 0-6", [&](ccp::CcpHub &h) { return h.diag_service(data, 7); }},
      {"action_service refused: data length 7 outside 0-6", [&](ccp::CcpHub &h) { return h.action_service(data, 7); }},
      {"unlock refused: key length 262 outside 0-6", [&](ccp::CcpHub &h) { return h.unlock(big.data(), big.size()); }},
      {"diag_service refused: data length 262 outside 0-6",
       [&](ccp::CcpHub &h) { return h.diag_service(big.data(), big.size()); }},
      {"action_service refused: data length 262 outside 0-6",
       [&](ccp::CcpHub &h) { return h.action_service(big.data(), big.size()); }},
      {"dnload6 refused: no data", [](ccp::CcpHub &h) { return h.dnload6(nullptr); }},
      {"program6 refused: no data", [](ccp::CcpHub &h) { return h.program6(nullptr); }},
      {"upload refused: size 261 outside 1-5",
       [](ccp::CcpHub &h) {
         ccp::CcpUploadAction<> action;  // A templated size keeps 261 up to the check.
         action.set_parent(&h);
         action.set_size(261);
         action.play();
         return false;
       }},
      {"short_up refused: size 261 outside 1-5",
       [](ccp::CcpHub &h) {
         ccp::CcpShortUploadAction<> action;
         action.set_parent(&h);
         action.set_size(261);
         action.set_ext(0);
         action.set_address(0x1000);
         action.play();
         return false;
       }},
      {"read_memory refused: length 65537 outside 1-65535",
       [](ccp::CcpHub &h) {
         ccp::CcpReadMemoryAction<> action;
         action.set_parent(&h);
         action.set_length(65537);
         action.play();
         return false;
       }},
  };
  for (const auto &[text, refuse] : cases) {
    Fixture f;
    unsigned errors = 0;
    f.hub.add_on_error_callback([&](uint8_t, uint8_t) { ++errors; });
    CHECK_MSG(!refuse(f.hub), text);
    CHECK_EQ_MSG(f.port.inject_calls, 0u, text);
    CHECK_EQ_MSG(f.hub.counter(), 0, text);
    CHECK_MSG(f.hub.warning, text);
    CHECK_EQ_MSG(transport_logs.size(), 1u, text);
    reason(text);
    f.hub.call_loop();
    CHECK_EQ_MSG(errors, 0u, text);
    // The warning stays until the next positive CRM, as for every other ccp warning.
    CHECK(f.hub.get_ccp_version());
    CHECK(f.hub.warning);
    f.crm();
    CHECK(!f.hub.warning);
  }
}

// Mutation: use chunks of 4/6, alter SET_MTA, or drop/duplicate the success callback.
TEST(ccp_s3_read_twelve_bytes_wire_and_callback) {
  Fixture f;
  unsigned calls = 0;
  CHECK(f.hub.read_memory(2, 0x10203040, 12, [&](bool ok, std::vector<uint8_t> data) {
    CHECK(ok);
    ++calls;
    CHECK(data == std::vector<uint8_t>({1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12}));
  }));
  const uint8_t mta[]{0x02, 0, 0, 2, 0x40, 0x30, 0x20, 0x10};
  CHECK_BYTES(f.port.sent.back().data, mta, 8);
  f.crm();
  for (unsigned chunk = 0; chunk < 3; ++chunk) {
    CHECK_EQ(f.port.sent.size(), chunk + 2u);
    CHECK_EQ(f.port.sent.back().data[0], 0x04);
    CHECK_EQ(f.port.sent.back().data[2], chunk == 2 ? 2 : 5);
    CHECK_EQ(calls, 0u);
    if (chunk == 0)
      f.crm(0, {1, 2, 3, 4, 5});
    else if (chunk == 1)
      f.crm(0, {6, 7, 8, 9, 10});
    else
      f.crm(0, {11, 12});
  }
  f.crm();  // Duplicate CRM cannot deliver again.
  CHECK_EQ(calls, 1u);
  CHECK_EQ(f.port.sent.size(), 4u);
}

// Mutation: continue after negative/short CRM, or retain read_remaining_ on failure.
TEST(ccp_s3_read_negative_and_short_crm_release_request) {
  for (unsigned fail_at = 0; fail_at < 4; ++fail_at) {
    Fixture f;
    unsigned calls = 0, errors = 0;
    f.hub.add_on_error_callback([&](uint8_t cmd, uint8_t rc) {
      CHECK_EQ(cmd, fail_at == 0 ? 0x02 : 0x04);
      CHECK_EQ(rc, 0x32);
      ++errors;
    });
    CHECK(f.hub.read_memory(0, 0x1000, 12, [&](bool ok, std::vector<uint8_t> data) {
      CHECK(!ok);
      CHECK(data.empty());
      CHECK_EQ(f.hub.read_capacity(), 0u);
      ++calls;
    }));
    for (unsigned i = 0; i < fail_at; ++i)
      f.crm();
    const size_t sent = f.port.sent.size();
    f.crm(0x32);
    f.hub.call_loop();
    CHECK_EQ(f.port.sent.size(), sent);
    CHECK_EQ(calls, 1u);
    CHECK_EQ(errors, 1u);
    CHECK(f.hub.read_memory(0, 0x2000, 1, {}));
  }
  Fixture f;
  unsigned calls = 0;
  unsigned errors = 0;
  f.hub.add_on_error_callback([&](uint8_t cmd, uint8_t rc) {
    CHECK_EQ(cmd, ccp::UPLOAD);
    CHECK_EQ(rc, ccp::CCP_SHORT_UPLOAD);
    CHECK(f.hub.warning);
    ++errors;
  });
  CHECK(f.hub.read_memory(0, 0x1000, 5, [&](bool ok, std::vector<uint8_t> data) {
    CHECK(!ok);
    CHECK(data.empty());
    CHECK_EQ(f.hub.read_capacity(), 0u);
    ++calls;
  }));
  f.crm();
  f.crm(0, {1, 2, 3, 4});
  CHECK_EQ(errors, 1u);
  CHECK(f.hub.warning);
  reason("Short UPLOAD");
  CHECK_EQ(f.port.sent.size(), 2u);
  CHECK_EQ(calls, 1u);
  CHECK(f.hub.read_memory(0, 0x2000, 1, {}));
}

// Mutation: use DNLOAD instead of DNLOAD_6, wrong remainder, or call cb before last CRM.
TEST(ccp_s3_write_seven_bytes_wire_and_callback) {
  Fixture f;
  unsigned calls = 0;
  f.hub.set_allow_write(false);
  const auto done = [&](bool ok) {
    CHECK(ok);
    ++calls;
  };
  CHECK(!f.hub.write_memory(2, 0x10203040, {1, 2, 3, 4, 5, 6, 7}, done));
  CHECK_EQ(calls, 0u);
  CHECK(f.port.sent.empty());
  f.hub.set_allow_write(true);
  CHECK(f.hub.write_memory(2, 0x10203040, {1, 2, 3, 4, 5, 6, 7}, done));
  const uint8_t mta[]{0x02, 0, 0, 2, 0x40, 0x30, 0x20, 0x10};
  CHECK_BYTES(f.port.sent.back().data, mta, 8);
  f.crm();
  const uint8_t six[]{0x23, 1, 1, 2, 3, 4, 5, 6};
  CHECK_BYTES(f.port.sent.back().data, six, 8);
  CHECK_EQ(calls, 0u);
  f.crm();
  const uint8_t one[]{0x03, 2, 1, 7, 0, 0, 0, 0};
  CHECK_BYTES(f.port.sent.back().data, one, 8);
  CHECK_EQ(calls, 0u);
  f.crm();
  f.crm();
  CHECK_EQ(calls, 1u);
  CHECK_EQ(f.port.sent.size(), 3u);
}

// Mutation: skip any DAQ precondition; paired write/busy precedence is tested below.
TEST(ccp_s3_daq_refusal_reasons_and_warning) {
  const char *reasons[]{"no fields configured", "field size must", "no daq_anchor",     "allow_write is false",
                        "already in flight",    "layout uses 8",   "was not registered"};
  for (unsigned kind = 0; kind < 7; ++kind) {
    Fixture f;
    auto req = f.request();
    if (kind == 0)
      req.fields.clear();
    if (kind == 1)
      req.fields[0].size = 0;
    if (kind == 2)
      req.require_anchor = true;
    if (kind == 3)
      f.hub.set_allow_write(false);
    if (kind == 4)
      CHECK(f.hub.connect());
    if (kind == 5)
      req.fields = {{4, 0, 0x1000}, {4, 0, 0x2000}};
    if (kind == 6)
      req.dto_id = 0x704;
    const auto sent = f.port.sent.size();
    const auto injects = f.port.inject_calls;
    unsigned done = 0;
    CHECK(!f.hub.daq_read(req, [&](const ccp::DaqReadResult &) { ++done; }));
    CHECK_EQ(f.port.sent.size(), sent);
    CHECK_EQ(f.port.inject_calls, injects);
    CHECK_EQ(done, 0u);
    reason(reasons[kind]);
    if (kind == 6)
      CHECK(f.hub.warning);
  }
  Fixture f;
  f.setup_daq(f.request(), {});
  CHECK(!f.hub.daq_read(f.request(), {}));
  CHECK_EQ(f.port.sent.size(), 5u);
  reason("already in flight");
}

// Mutation: move the undeclared DTO check before the collect_timeout check.
TEST(ccp_s3_daq_collect_timeout_precedes_undeclared_id_warning) {
  for (uint32_t timeout : {0u, 0x80000000u}) {
    Fixture f;
    auto req = f.request();
    req.collect_timeout = timeout;
    req.dto_id = 0x704;
    unsigned done = 0;
    CHECK(!f.hub.warning);
    CHECK(!f.hub.daq_read(req, [&](const ccp::DaqReadResult &) { ++done; }));
    reason("collect_timeout");
    CHECK_EQ(transport_logs.size(), 1u);
    CHECK(f.hub.warning);
    CHECK_EQ(f.port.inject_calls, 0u);
    CHECK(f.port.sent.empty());
    CHECK_EQ(f.hub.counter(), 0);
    CHECK_EQ(done, 0u);
  }
}

// Mutation: move fields.empty() before the undeclared DTO check.
TEST(ccp_s3_daq_undeclared_id_precedes_no_fields_warning) {
  Fixture f;
  auto req = f.request();
  req.dto_id = 0x704;
  req.fields.clear();
  unsigned done = 0;
  CHECK(!f.hub.warning);
  CHECK(!f.hub.daq_read(req, [&](const ccp::DaqReadResult &) { ++done; }));
  reason("was not registered");
  CHECK_EQ(transport_logs.size(), 1u);
  CHECK(f.hub.warning);
  CHECK_EQ(f.port.inject_calls, 0u);
  CHECK(f.port.sent.empty());
  CHECK_EQ(f.hub.counter(), 0);
  CHECK_EQ(done, 0u);
}

// Mutation for each pair: move the second check before the first in daq_read.
TEST(ccp_s3_daq_remaining_refusal_order_pairs) {
  enum Check { TIMEOUT, UNDECLARED_ID, NO_FIELDS, ZERO_SIZE, ANCHOR, WRITE, BUSY, LAYOUT, CHECK_COUNT };
  const char *reasons[]{"collect_timeout", "was not registered",   "no fields configured", "field size must",
                        "no daq_anchor",   "allow_write is false", "already in flight",    "layout uses"};
  for (unsigned first = 0; first < CHECK_COUNT; ++first) {
    for (unsigned second = first + 1; second < CHECK_COUNT; ++second) {
      // These pairs cannot fail together: no fields means neither a zero-size field nor an
      // overfull layout (a configured anchor is at most 7 bytes).
      if (first == NO_FIELDS && (second == ZERO_SIZE || second == LAYOUT))
        continue;
      // Dedicated tests above pin the first two pairs; write-before-busy is below.
      if ((first == TIMEOUT && second == UNDECLARED_ID) || (first == UNDECLARED_ID && second == NO_FIELDS) ||
          (first == WRITE && second == BUSY))
        continue;
      Fixture f;
      auto req = f.request();
      for (unsigned check : {first, second}) {
        switch (check) {
          case TIMEOUT:
            req.collect_timeout = 0;
            break;
          case UNDECLARED_ID:
            req.dto_id = 0x704;
            break;
          case NO_FIELDS:
            req.fields.clear();
            break;
          case ZERO_SIZE:
            req.fields[0].size = 0;
            break;
          case ANCHOR:
            req.require_anchor = true;
            break;
          case WRITE:
            f.hub.set_allow_write(false);
            break;
          case BUSY:
            CHECK(f.hub.connect());
            break;
          case LAYOUT:
            req.fields.push_back({4, 0, 0x2000});
            req.fields.push_back({4, 0, 0x3000});
            break;
        }
      }
      const auto sent = f.port.sent.size();
      const auto injects = f.port.inject_calls;
      const auto counter = f.hub.counter();
      unsigned done = 0;
      CHECK(!f.hub.warning);
      CHECK(!f.hub.daq_read(req, [&](const ccp::DaqReadResult &) { ++done; }));
      reason(reasons[first]);
      CHECK_EQ(transport_logs.size(), 1u);
      CHECK(f.hub.warning);  // D8: every daq_read refusal sets it.
      CHECK_EQ(f.port.sent.size(), sent);
      CHECK_EQ(f.port.inject_calls, injects);
      CHECK_EQ(f.hub.counter(), counter);
      CHECK_EQ(done, 0u);
    }
  }
}

// Mutation: change any setup opcode/parameter, omit anchor-first, or advance before CRM.
TEST(ccp_s3_daq_setup_wire_parameters) {
  for (bool anchor : {false, true}) {
    Fixture f;
    f.hub.set_daq_anchor(3, 0x11223344, {0xAA, 0xBB});
    auto req = f.request();
    req.list = 2;
    req.event = 3;
    req.prescaler = 0x1234;
    req.require_anchor = anchor;
    CHECK(f.hub.daq_read(req, {}));
    std::vector<std::vector<uint8_t>> expected{{0x14, 0, 2, 0, 2, 7, 0, 0}, {0x15, 1, 2, 0, 0, 0, 0, 0}};
    if (anchor)
      expected.push_back({0x16, 2, 2, 3, 0x44, 0x33, 0x22, 0x11});
    expected.push_back({0x16, 0, 1, 2, 0x40, 0x30, 0x20, 0x10});
    expected.push_back({0x0C, 0, 0x82, 0, 0, 0, 0, 0});
    expected.push_back({0x06, 0, 1, 2, 0, 3, 0x34, 0x12});
    for (size_t i = 0; i < expected.size(); ++i) {
      expected[i][1] = static_cast<uint8_t>(i);
      CHECK_EQ(f.port.sent.size(), i + 1);
      CHECK_BYTES(f.port.sent.back().data, expected[i].data(), 8);
      CHECK(!f.hub.collecting());
      f.crm();
    }
    CHECK(f.hub.collecting());
  }
}

// Mutation: keep configuring after negative/timeout/refused setup, or replace first failed_step in teardown.
TEST(ccp_s3_daq_setup_failures_keep_first_step) {
  const char *names[]{"GET_DAQ_SIZE", "SET_DAQ_PTR", "WRITE_DAQ", "SET_S_STATUS", "START_STOP"};
  for (unsigned mode = 0; mode < 3; ++mode) {
    for (unsigned step = mode == 2 ? 1 : 0; step < 5; ++step) {
      Fixture f;
      unsigned calls = 0;
      CHECK(f.hub.daq_read(f.request(), [&](const ccp::DaqReadResult &r) {
        failed_step(r, names[step]);
        // Mode 2's teardown is only deferred, then acknowledged: its positive CRMs clear the warning
        // (CCP-STAT-3, #181 review B1). The negative teardown replies of modes 0 and 1 keep it set.
        CHECK_EQ(f.hub.warning, mode != 2);
        ++calls;
      }));
      for (unsigned i = 0; i < step - (mode == 2 ? 1 : 0); ++i)
        f.crm();
      if (mode == 0)
        f.crm(0x32);
      if (mode == 1) {
        transport_now = 100;
        f.hub.call_loop();
      }
      if (mode == 2) {
        f.hub.set_enabled(false);
        f.crm();
      }
      if (mode != 2) {
        CHECK_EQ(f.port.sent.size(), step + 2u);
        CHECK_EQ(f.port.sent.back().data[0], 0x08);
        f.crm(0x33);  // Both teardown steps fail, but the setup name must survive.
        CHECK_EQ(f.port.sent.back().data[0], 0x0C);
        f.crm(0x33);
      }
      if (mode == 2) {
        CHECK_EQ(calls, 0u);
        f.hub.set_enabled(true);
        f.hub.call_loop();
        f.teardown();
      }
      CHECK_EQ(calls, 1u);
      CHECK(!f.hub.collecting());
    }
  }
}

// D2 (fixed in #181): retry only refused submissions, never negative or timed-out replies. A refused
// step that is resent and acknowledged is no failure; a transmitted step that fails is recorded.
TEST(ccp_s3_teardown_failure_matrix_resends_refused_only) {
  for (unsigned mode = 0; mode < 3; ++mode) {
    for (unsigned step = 0; step < 2; ++step) {
      Fixture f;
      unsigned done = 0;
      f.setup_daq(f.request(), [&](const ccp::DaqReadResult &r) {
        if (mode == 0) {
          CHECK(r.ok);
          CHECK(r.failed_step == nullptr);
          CHECK(!f.hub.warning);
        } else {
          failed_step(r, step == 0 ? "teardown START_STOP_ALL" : "teardown SET_S_STATUS");
          CHECK(f.hub.warning);
        }
        ++done;
      });
      if (mode == 0 && step == 0)
        f.port.accept = false;
      f.sample({0, 42});
      if (step == 1) {
        if (mode == 0)
          f.port.accept = false;
        f.crm();
      }
      if (mode == 0) {
        CHECK_EQ(done, 0u);
        const auto sent = f.port.sent.size();
        f.port.accept = true;
        f.hub.call_loop();
        CHECK_EQ(f.port.sent.size(), sent + 1);
        CHECK_EQ(f.port.sent.back().data[0], step == 0 ? ccp::START_STOP_ALL : ccp::SET_S_STATUS);
        f.crm();
      } else if (mode == 1) {
        f.crm(0x32);
      } else {
        transport_now += 100;
        f.hub.call_loop();
      }
      if (step == 0)
        f.crm(mode == 0 ? 0 : 0x33);  // First failure survives a later negative status reply.
      CHECK_EQ(done, 1u);
      CHECK_EQ(logged("deferred"), mode == 0 ? 1u : 0u);
      CHECK_EQ(logged("cleanup failed"), mode == 0 ? 0u : (step == 0 ? 2u : 1u));
      const auto injects = f.port.inject_calls;
      CHECK_EQ(injects, mode == 0 ? 8u : 7u);
      for (unsigned i = 0; i < 20; ++i) {
        transport_now += 100;
        f.hub.call_loop();
      }
      CHECK_EQ(f.port.inject_calls, injects);
      CHECK_EQ(done, 1u);
    }
  }
}

// D6 (fixed in #182): a port-down edge or any response timeout, CONNECT included, ends the
// assumed session, so connect_and sends CONNECT again instead of reporting true unsent.
// Mutation: drop either `connected_ = false` in loop(), or keep the shortcut after it.
TEST(ccp_s3_connected_cleared_by_port_down_and_timeouts) {
  Fixture f;
  unsigned ok = 0, failed = 0;
  const auto connect_and = [&]() { return f.hub.connect_and([&](bool result) { ++(result ? ok : failed); }); };
  CHECK(f.hub.connect());
  f.crm();
  CHECK(f.hub.is_connected());
  CHECK(connect_and());  // Still connected: reported true, nothing sent.
  CHECK_EQ(ok, 1u);
  CHECK_EQ(f.port.sent.size(), 1u);
  f.port.health_value = can_gateway::PortHealth::BUS_OFF;
  f.hub.call_loop();
  CHECK(!f.hub.is_connected());
  CHECK(!connect_and());  // Refused while down; nothing sent, no callback.
  CHECK_EQ(ok + failed, 1u);
  CHECK_EQ(f.port.sent.size(), 1u);
  f.port.health_value = can_gateway::PortHealth::UP;
  f.hub.call_loop();
  CHECK(connect_and());
  CHECK_EQ(f.port.sent.size(), 2u);
  CHECK_EQ(f.port.sent.back().data[0], ccp::CONNECT);
  CHECK_EQ(ok, 1u);
  f.crm();
  CHECK_EQ(ok, 2u);
  CHECK(f.hub.is_connected());
  // Any command timeout clears it.
  CHECK(f.hub.get_ccp_version());
  transport_now += 100;
  f.hub.call_loop();
  CHECK(!f.hub.is_connected());
  // A CONNECT timeout clears it although the hub was connected when CONNECT left.
  CHECK(f.hub.connect());
  f.crm();
  CHECK(f.hub.is_connected());
  CHECK(f.hub.connect());
  transport_now += 100;
  f.hub.call_loop();
  CHECK(!f.hub.is_connected());
  CHECK(connect_and());
  CHECK_EQ(f.port.sent.size(), 6u);
  transport_now += 100;
  f.hub.call_loop();
  CHECK_EQ(failed, 1u);
  CHECK(!f.hub.is_connected());
  // DISCONNECT: a negative reply keeps the session, a positive one ends it.
  CHECK(f.hub.connect());
  f.crm();
  CHECK(f.hub.disconnect());
  f.crm(0x32);
  CHECK(f.hub.is_connected());
  CHECK(f.hub.disconnect());
  f.crm();
  CHECK(!f.hub.is_connected());
}

// Mutation: gate START_STOP_ALL as a write, or invert start_ in CcpDaqAction::play().
TEST(ccp_s3_daq_start_stop_actions_without_write_permission) {
  Fixture f;
  f.hub.set_allow_write(false);
  ccp::CcpDaqAction<> action;
  action.set_parent(&f.hub);
  for (bool start : {true, false}) {
    action.set_start(start);
    action.play();
    CHECK_EQ(f.port.sent.size(), start ? 1u : 2u);
    CHECK_EQ(f.port.sent.back().data[0], 0x08);
    CHECK_EQ(f.port.sent.back().data[2], start ? 1 : 0);
    f.crm();
  }
}

// D2 (fixed in #181): disabling preserves collection and defers cleanup until enabled; the deferral
// alone is no failure (#181 review B1).
TEST(ccp_s3_disable_during_daq_defers_teardown) {
  Fixture f;
  unsigned done = 0;
  CHECK(f.hub.daq_read(f.request(), [&](const ccp::DaqReadResult &r) {
    CHECK(r.ok);
    CHECK(r.failed_step == nullptr);
    CHECK_EQ(r.frames_seen, 1);
    ++done;
  }));
  for (unsigned i = 0; i < 4; ++i)
    f.crm();
  CHECK_EQ(f.port.sent.back().data[0], 0x06);
  ccp::CcpSetEnabledAction<> action;
  action.set_parent(&f.hub);
  action.set_enabled(false);
  action.play();
  CHECK(f.hub.in_flight());
  f.crm();  // The already submitted START_STOP finishes; collection still starts.
  CHECK(f.hub.collecting());
  CHECK_EQ(done, 0u);
  f.sample({0, 42});
  CHECK_EQ(done, 0u);
  CHECK_EQ(f.port.inject_calls, 5u);
  reason("teardown START_STOP_ALL deferred: component disabled");
  CHECK_EQ(logged("cleanup failed"), 0u);
  action.set_enabled(true);
  action.play();
  f.hub.call_loop();
  CHECK_EQ(f.port.inject_calls, 6u);
  f.teardown();
  CHECK_EQ(done, 1u);
  CHECK(f.hub.connect());
}

// Mutation: omit extended/RTR/ID guards or accept foreign/no-flight CRM.
TEST(ccp_s3_receive_filters_preserve_inflight_and_triggers) {
  Fixture f;
  unsigned responses = 0, errors = 0, daq = 0;
  f.hub.add_on_response_callback([&](uint8_t cmd, uint8_t rc, std::vector<uint8_t> data) {
    CHECK_EQ(cmd, 0x1B);
    CHECK_EQ(rc, 0);
    CHECK(data == std::vector<uint8_t>({42}));
    ++responses;
  });
  f.hub.add_on_error_callback([&](uint8_t, uint8_t) { ++errors; });
  f.hub.add_on_daq_callback([&](uint8_t, std::vector<uint8_t>) { ++daq; });
  CHECK(f.hub.get_ccp_version());
  const uint8_t crm[]{0xFF, 0, 0, 42};
  const uint8_t sample[]{0, 42};
  for (unsigned kind = 0; kind < 3; ++kind) {
    for (const uint8_t *data : {crm, sample})
      f.hub.on_frame(
          {kind == 2 ? 0x704u : 0x701u, data, static_cast<uint8_t>(data == crm ? 4 : 2), kind == 0, kind == 1});
    CHECK(f.hub.in_flight());
    CHECK(!f.hub.is_connected());
    CHECK_EQ(responses + errors + daq, 0u);
  }
  const uint8_t foreign[]{0xFF, 0, 1, 42};
  f.hub.on_frame({0x701, foreign, 4, false, false});
  f.hub.on_frame({0x702, crm, 4, false, false});
  CHECK(f.hub.in_flight());
  CHECK_EQ(responses + errors + daq, 0u);
  f.crm(0, {42});
  CHECK(!f.hub.in_flight());
  CHECK_EQ(responses, 1u);
  f.crm(0, {42});
  CHECK_EQ(responses, 1u);
  CHECK_EQ(f.port.sent.size(), 1u);
}

// D5 (fixed in #217): Event Messages reach on_error on every subscribed ID and leave CRO ownership intact.
TEST(ccp_s3_event_message_on_all_subscribed_ids_fires_on_error) {
  Fixture f;
  unsigned daq = 0, errors = 0;
  f.hub.add_on_daq_callback([&](uint8_t pid, std::vector<uint8_t>) {
    CHECK_EQ(pid, 0xFD);
    ++daq;
  });
  f.hub.add_on_error_callback([&](uint8_t cmd, uint8_t rc) {
    CHECK_EQ(cmd, 0xFE);
    CHECK_EQ(rc, 9);
    CHECK(f.hub.warning);
    ++errors;
  });
  CHECK(f.hub.connect());
  for (uint32_t id : {0x701u, 0x702u, 0x703u}) {
    f.sample({0xFE, 9, 8}, id);
    f.sample({0xFE}, id);  // Missing error code: invalid, no callback.
    f.sample({0xFD, 9, 8}, id);
  }
  CHECK_EQ(daq, 3u);
  CHECK_EQ(errors, 3u);
  CHECK(f.hub.in_flight());
  CHECK_EQ(f.port.sent.size(), 1u);
  f.crm();
  CHECK(f.hub.is_connected());
}

// #217: a GET_DAQ_SIZE first PID of FE (Event Message) or FF (CRM) is not a DAQ PID; the read fails at that
// step, sends no DAQ configuration and only tears down.
// Mutation: accept a first PID above 0xFD and continue with SET_DAQ_PTR.
TEST(ccp_daq_read_refuses_non_daq_first_pid) {
  for (uint8_t pid : {0xFE, 0xFF}) {
    Fixture f;
    unsigned done = 0;
    CHECK(f.hub.daq_read(f.request(), [&](const ccp::DaqReadResult &r) {
      failed_step(r, "GET_DAQ_SIZE");
      ++done;
    }));
    f.crm(0, {1, pid});
    CHECK(f.hub.warning);
    reason("is not a DAQ PID");
    CHECK(!f.hub.collecting());
    f.teardown();
    CHECK_EQ(done, 1u);
    CHECK_EQ(f.port.sent.size(), 3u);
  }
}

// Mutation: accept wrong-ID samples, ignore anchors/DLC, or keep first instead of last valid values.
TEST(ccp_s3_anchor_collection_counts_and_last_valid_sample) {
  Fixture f;
  f.hub.set_daq_anchor(0, 0x1000, {0xAA});
  auto req = f.request();
  req.require_anchor = true;
  req.samples = 4;
  unsigned done = 0;
  f.setup_daq(req, [&](const ccp::DaqReadResult &r) {
    CHECK(r.ok);
    CHECK(r.failed_step == nullptr);
    CHECK_EQ(r.frames_seen, 4);
    CHECK_EQ(r.anchor_ok, 3);
    CHECK(r.values == std::vector<std::vector<uint8_t>>({{43}}));
    ++done;
  });
  f.sample({0, 0xAA, 99}, 0x703);
  CHECK(f.hub.collecting());
  f.sample({0, 0xBB, 99});  // Counts, but anchor invalid.
  f.sample({0, 0xAA, 42});
  f.sample({0, 0xAA, 43});
  f.sample({0, 0xAA});  // Anchor matches, but field does not fit: retain 43.
  CHECK_EQ(done, 0u);
  f.teardown();
  CHECK_EQ(done, 1u);
}

// Mutation: replace collect_timeout/anchor/sample failure names or treat missing values as valid.
TEST(ccp_s3_daq_collection_failure_reasons) {
  for (unsigned kind = 0; kind < 3; ++kind) {
    Fixture f;
    f.hub.set_daq_anchor(0, 0x1000, {0xAA});
    auto req = f.request();
    req.require_anchor = kind == 1;
    unsigned done = 0;
    f.setup_daq(req, [&](const ccp::DaqReadResult &r) {
      failed_step(r, kind == 0 ? "collect_timeout" : kind == 1 ? "anchor" : "sample");
      ++done;
    });
    if (kind == 0) {
      transport_now = 20;
      f.hub.call_loop();
    }
    if (kind == 1)
      f.sample({0, 0xBB, 42});
    if (kind == 2)
      f.sample({0});
    f.teardown();
    CHECK_EQ(done, 1u);
  }
}

// D4 (fixed in #182): samples count on the first PID from the GET_DAQ_SIZE reply, not on PID 0.
// Mutation: filter samples on PID 0 again, or ignore the reply's first PID byte.
TEST(ccp_s3_nonzero_first_pid_counts_samples) {
  Fixture f;
  auto req = f.request();
  req.samples = 2;
  unsigned done = 0;
  CHECK(f.hub.daq_read(req, [&](const ccp::DaqReadResult &r) {
    CHECK(r.ok);
    CHECK(r.failed_step == nullptr);
    CHECK_EQ(r.frames_seen, 2);
    CHECK(r.values == std::vector<std::vector<uint8_t>>{{43}});
    ++done;
  }));
  f.crm(0, {1, 0x30});  // GET_DAQ_SIZE: one ODT; first PID is 0x30.
  for (unsigned i = 0; i < 4; ++i)
    f.crm();
  CHECK(f.hub.collecting());
  f.sample({0x00, 41});  // PID 0 is not this list's PID.
  f.sample({0x30, 42});
  CHECK(f.hub.collecting());
  CHECK_EQ(f.port.sent.size(), 5u);
  f.sample({0x30, 43});
  f.teardown();
  CHECK_EQ(done, 1u);
}

// D4: a positive GET_DAQ_SIZE reply without the first-PID byte fails that step instead of guessing.
// Mutation: default the first PID to 0 when the reply is short.
TEST(ccp_s3_short_daq_size_reply_fails_step) {
  Fixture f;
  unsigned done = 0;
  CHECK(f.hub.daq_read(f.request(), [&](const ccp::DaqReadResult &r) {
    failed_step(r, "GET_DAQ_SIZE");
    ++done;
  }));
  f.crm(0, {1});
  CHECK(f.hub.warning);
  reason("GET_DAQ_SIZE reply carries no first PID");
  f.teardown();
  CHECK_EQ(done, 1u);
  CHECK_EQ(f.port.sent.size(), 3u);
}

// Mutation: treat listen-only plus switch-off as port down, or skip inject refusal logging.
TEST(ccp_s3_listen_only_switch_off_reaches_inject) {
  Fixture f;
  f.port.listen_only = true;
  f.port.tx_enabled = false;
  CHECK(!f.hub.connect());
  CHECK_EQ(f.port.inject_calls, 1u);
  CHECK(f.port.sent.empty());
  CHECK_EQ(f.hub.counter(), 1);
  CHECK(!f.hub.in_flight());
  reason("CAN port cannot transmit");
}

// D3 (fixed in #181 by refusing reentrant memory sequences): this trigger order stays as specified.
// Mutation: move connected callback before response or the internal completion before triggers.
TEST(ccp_s3_connect_callback_order) {
  Fixture f;
  std::vector<unsigned> order;
  f.hub.add_on_response_callback([&](uint8_t, uint8_t, std::vector<uint8_t>) {
    CHECK(!f.hub.in_flight());
    CHECK(!f.hub.is_connected());
    order.push_back(1);
  });
  f.hub.add_on_connected_callback([&]() {
    CHECK(f.hub.is_connected());
    order.push_back(2);
  });
  CHECK(f.hub.connect_and([&](bool ok) {
    CHECK(ok);
    order.push_back(3);
  }));
  f.crm();
  CHECK(order == std::vector<unsigned>({1, 2, 3}));
}

// Mutation: defer gateway dispatch or CCP callbacks until after drain returns.
TEST(ccp_s3_response_automation_executes_in_production_observe_drain) {
  Fixture f;
  bool draining = false;
  unsigned calls = 0;
  f.port.subscribers_.push_back(
      {0x701, false, false,
       [](void *ctx, const can_gateway::FrameView &view) { static_cast<ccp::CcpHub *>(ctx)->on_frame(view); }, &f.hub});
  f.hub.add_on_response_callback([&](uint8_t cmd, uint8_t, std::vector<uint8_t>) {
    CHECK(draining);
    CHECK_EQ(cmd, 0x1B);
    ++calls;
    CHECK(f.hub.exchange_id());  // The action transmits before the drain returns.
  });
  CHECK(f.hub.get_ccp_version());
  can_gateway::FrameRecord record{};
  record.can_id = 0x701;
  record.dlc = 3;
  record.data[0] = 0xFF;
  record.data[2] = 0;
  CHECK(f.port.observe_ring_->push(record));
  CHECK_EQ(calls, 0u);
  draining = true;
  f.port.drain_observations_();
  draining = false;
  CHECK_EQ(calls, 1u);
  CHECK_EQ(f.port.sent.size(), 2u);
  CHECK_EQ(f.port.sent.back().data[0], 0x17);
}

// Mutation: remove synchronous 0xFD error, warning or release-before-callback.
TEST(ccp_s3_sequence_refusal_reports_reason_synchronously) {
  Fixture f;
  bool issuing = false;
  unsigned calls = 0;
  f.hub.add_on_error_callback([&](uint8_t cmd, uint8_t code) {
    CHECK(issuing);
    CHECK_EQ(cmd, 0x02);
    CHECK_EQ(code, 0xFD);
    CHECK(f.hub.warning);
    ++calls;
    f.hub.set_enabled(true);
    CHECK(f.hub.read_memory(0, 0x2000, 1, {}));
  });
  f.hub.set_enabled(false);
  issuing = true;
  CHECK(!f.hub.read_memory(0, 0x1000, 1, {}));
  issuing = false;
  CHECK_EQ(calls, 1u);
  CHECK_EQ(f.port.sent.size(), 1u);
  f.hub.call_loop();
  CHECK_EQ(calls, 1u);
}

// Mutation: swap main/release or change GET_CCP_VERSION defaults in the production declaration.
TEST(ccp_s3_version_wire_layout) {
  Fixture f;
  CHECK(f.hub.get_ccp_version());
  const uint8_t expected[]{0x1B, 0, 2, 1, 0, 0, 0, 0};
  CHECK_BYTES(f.port.sent.back().data, expected, 8);
}

// Mutation: reset counter on health recovery or replay the interrupted/queued CRO.
TEST(ccp_s3_health_recovery_preserves_next_unused_counter) {
  for (bool switch_off : {false, true}) {
    Fixture f;
    unsigned errors = 0;
    f.hub.add_on_error_callback([&](uint8_t cmd, uint8_t rc) {
      CHECK_EQ(cmd, 0x1B);
      CHECK_EQ(rc, 0xFC);
      ++errors;
    });
    CHECK(f.hub.get_ccp_version());
    if (switch_off)
      f.port.tx_enabled = false;
    else
      f.port.health_value = can_gateway::PortHealth::BUS_OFF;
    f.hub.call_loop();
    CHECK(!f.hub.get_ccp_version());
    f.hub.call_loop();
    CHECK_EQ(errors, 2u);
    f.port.tx_enabled = true;
    f.port.health_value = can_gateway::PortHealth::UP;
    for (unsigned i = 0; i < 20; ++i)
      f.hub.call_loop();
    CHECK_EQ(f.port.inject_calls, 1u);
    CHECK(f.hub.get_ccp_version());
    CHECK_EQ(f.port.sent.back().data[1], 1);
  }
}

// D8 (fixed in #182): every daq_read refusal logs its reason and sets the warning; none fires a
// result callback or a synchronous on_error (port down still queues its deferred 0xFC).
// Mutation: drop status_set_warning from any daq_read refusal, or emit an error on one.
TEST(ccp_s3_daq_refusals_warn_without_sequence_errors) {
  const char *reasons[]{"collect_timeout must", "collect_timeout must", "was not registered",
                        "no fields configured", "field size must",      "no daq_anchor",
                        "allow_write is false", "already in flight",    "already in flight",
                        "layout uses 8",        "component disabled",   "CAN port cannot transmit",
                        "CAN port bus-off"};
  for (unsigned kind = 0; kind < 13; ++kind) {
    Fixture f;
    auto req = f.request();
    unsigned errors = 0, done = 0;
    f.hub.add_on_error_callback([&](uint8_t cmd, uint8_t rc) {
      CHECK_EQ(kind, 12u);
      CHECK_EQ(cmd, ccp::GET_DAQ_SIZE);
      CHECK_EQ(rc, 0xFC);
      ++errors;
    });
    if (kind == 0)
      req.collect_timeout = 0;
    if (kind == 1)
      req.collect_timeout = 0x80000000U;
    if (kind == 2)
      req.dto_id = 0x704;
    if (kind == 3)
      req.fields.clear();
    if (kind == 4)
      req.fields[0].size = 0;
    if (kind == 5)
      req.require_anchor = true;
    if (kind == 6)
      f.hub.set_allow_write(false);
    if (kind == 7)
      CHECK(f.hub.connect());
    if (kind == 8)
      f.setup_daq(f.request(), {});
    if (kind == 9)
      req.fields = {{4, 0, 0x1000}, {4, 0, 0x2000}};
    if (kind == 10)
      f.hub.set_enabled(false);
    if (kind == 11)
      f.port.accept = false;
    if (kind == 12)
      f.port.health_value = can_gateway::PortHealth::BUS_OFF;
    const auto sent = f.port.sent.size();
    CHECK(!f.hub.warning);
    CHECK(!f.hub.daq_read(req, [&](const ccp::DaqReadResult &) { ++done; }));
    CHECK_EQ(errors, 0u);
    CHECK_EQ(done, 0u);
    CHECK_EQ(f.port.sent.size(), sent);
    CHECK_EQ_MSG(f.hub.warning, true, reasons[kind]);
    reason(reasons[kind], kind == 12 ? 'D' : 'W');
    // Port-down refusal alone queues an error for loop().
    if (kind == 12) {
      f.hub.call_loop();
      CHECK_EQ(errors, 1u);
      CHECK_EQ(done, 0u);
    }
  }
}

// D8 (fixed in #182): read_memory's busy refusal logs its reason and sets the warning, fires no
// on_error, and the next positive CRM clears the warning.
// Mutation: drop the busy refusal's log or warning, or emit on_error there.
TEST(ccp_s3_busy_read_memory_refusal_warns_with_reason) {
  for (bool between_steps : {false, true}) {
    Fixture f;
    unsigned errors = 0, done = 0, refused = 0, first = 0;
    f.hub.add_on_error_callback([&](uint8_t, uint8_t) { ++errors; });
    const auto refuse = [&]() {
      const auto injects = f.port.inject_calls;
      CHECK(!f.hub.read_memory(0, 0x2000, 1, [&](bool ok, std::vector<uint8_t> data) {
        CHECK(!ok);
        CHECK(data.empty());
        ++done;
      }));
      ++refused;
      CHECK_EQ(errors, 0u);
      CHECK_EQ(done, 1u);
      CHECK(f.hub.warning);
      CHECK_EQ(transport_logs.size(), 1u);
      reason("read_memory refused: a command or memory read is still in progress");
      CHECK_EQ(f.port.inject_calls, injects);
    };
    if (between_steps) {
      f.hub.add_on_response_callback([&](uint8_t cmd, uint8_t, std::vector<uint8_t>) {
        if (cmd == ccp::SET_MTA) {
          CHECK(!f.hub.in_flight());  // The read_remaining_ gate alone refuses this caller.
          refuse();
        }
      });
      CHECK(f.hub.read_memory(0, 0x1000, 1, [&](bool ok, std::vector<uint8_t> data) {
        CHECK(ok);
        CHECK_EQ(data.size(), 1u);
        ++first;
      }));
      f.crm();
      CHECK_EQ(f.port.inject_calls, 2u);  // Only the original read's continuation was sent.
      f.crm();
      CHECK_EQ(first, 1u);
      CHECK_EQ(done, 1u);
    } else {
      CHECK(f.hub.connect());
      refuse();
      CHECK_EQ(f.port.inject_calls, 1u);
      f.crm();
    }
    CHECK(!f.hub.warning);
    CHECK_EQ(refused, 1u);
  }
}

// D8 (fixed in #182): write_memory's empty, busy and write-gate refusals log their reason and set
// the warning; none sends, fires on_error or calls the write callback.
// Mutation: drop a write_memory refusal's log or warning, or call its callback.
TEST(ccp_s3_write_memory_early_refusals_warn_with_reason) {
  const char *reasons[]{"write_memory refused: data is empty", "write_memory refused: a command is still in flight",
                        "allow_write is false"};
  for (unsigned kind = 0; kind < 3; ++kind) {
    Fixture f;
    unsigned errors = 0, done = 0;
    f.hub.add_on_error_callback([&](uint8_t, uint8_t) { ++errors; });
    if (kind == 1)
      CHECK(f.hub.connect());
    if (kind == 2)
      f.hub.set_allow_write(false);
    const std::vector<uint8_t> data = kind == 0 ? std::vector<uint8_t>{} : std::vector<uint8_t>{1};
    CHECK(!f.hub.write_memory(0, 0x1000, data, [&](bool) { ++done; }));
    f.hub.call_loop();
    CHECK_EQ(errors, 0u);
    CHECK_EQ(done, 0u);
    CHECK_EQ_MSG(f.hub.warning, true, reasons[kind]);
    CHECK_EQ(f.port.inject_calls, kind == 1 ? 1u : 0u);
    CHECK_EQ(transport_logs.size(), 1u);
    reason(reasons[kind]);
  }
}

// Mutation: move send_'s busy check before its write gate.
TEST(ccp_s3_send_write_gate_precedes_busy_reason) {
  Fixture f;
  CHECK(f.hub.connect());
  f.hub.set_allow_write(false);
  const uint8_t write[]{ccp::SET_S_STATUS};
  CHECK(!f.hub.raw(write, sizeof(write)));
  reason("allow_write is false");
  CHECK_EQ(transport_logs.size(), 1u);
  CHECK_EQ(f.hub.counter(), 1);
  CHECK_EQ(f.port.inject_calls, 1u);
  CHECK(f.hub.in_flight());
}

// Mutation: move daq_read's busy check before its write gate.
TEST(ccp_s3_daq_write_gate_precedes_busy_reason) {
  for (bool collecting : {false, true}) {
    Fixture f;
    if (collecting)
      f.setup_daq(f.request(), {});
    else
      CHECK(f.hub.connect());
    f.hub.set_allow_write(false);
    const auto injects = f.port.inject_calls;
    CHECK(!f.hub.daq_read(f.request(), {}));
    reason("allow_write is false");
    CHECK_EQ(transport_logs.size(), 1u);
    CHECK(f.hub.warning);
    CHECK_EQ(f.port.inject_calls, injects);
  }
}

// D3 (fixed in #181): reject a read until the first write releases ownership.
TEST(ccp_s3_read_during_write_is_refused) {
  Fixture f;
  unsigned reads = 0, writes = 0, errors = 0;
  f.hub.add_on_response_callback([&](uint8_t, uint8_t, std::vector<uint8_t>) {
    CHECK(!f.hub.read_memory(0, 0x2000, 1, [&](bool ok, std::vector<uint8_t> data) {
      CHECK(!ok);
      CHECK(data.empty());
      ++reads;
    }));
  });
  f.hub.add_on_error_callback([&](uint8_t, uint8_t) { ++errors; });
  CHECK(f.hub.write_memory(0, 0x1000, {1, 2, 3, 4, 5, 6}, [&](bool ok) {
    CHECK(ok);
    ++writes;
  }));
  f.crm();
  CHECK_EQ(f.port.sent.size(), 2u);
  CHECK_EQ(f.port.sent.back().data[0], ccp::DNLOAD_6);
  CHECK_EQ(writes, 0u);
  f.crm();
  CHECK_EQ(reads, 2u);
  CHECK_EQ(writes, 1u);
  CHECK_EQ(errors, 0u);
  CHECK_EQ(f.port.sent.size(), 2u);
}

// D3 (fixed in #181): preserve the first write and refuse the overlapping write.
TEST(ccp_s3_reentrant_write_is_refused_first_callback_kept) {
  Fixture f;
  unsigned first = 0, second = 0, errors = 0;
  f.hub.add_on_response_callback([&](uint8_t, uint8_t, std::vector<uint8_t>) {
    CHECK(!f.hub.write_memory(0, 0x2000, {7}, [&](bool) { ++second; }));
  });
  f.hub.add_on_error_callback([&](uint8_t, uint8_t) { ++errors; });
  CHECK(f.hub.write_memory(0, 0x1000, {1}, [&](bool ok) {
    CHECK(ok);
    ++first;
  }));
  f.crm();
  CHECK_EQ(first + second + errors, 0u);
  CHECK_EQ(f.port.sent.size(), 2u);
  CHECK_EQ(f.port.sent.back().data[0], ccp::DNLOAD);
  CHECK_EQ(f.port.sent.back().data[3], 1);
  f.crm();
  f.hub.call_loop();
  CHECK_EQ(first, 1u);
  CHECK_EQ(second + errors, 0u);
  CHECK_EQ(f.port.sent.size(), 2u);
}

// D2 (fixed in #181): retry the refused stop after the busy slot clears; an acknowledged resend leaves
// the read ok (#181 review B1).
TEST(ccp_s3_busy_collection_teardown_is_resent) {
  Fixture f;
  unsigned done = 0;
  f.setup_daq(f.request(), [&](const ccp::DaqReadResult &r) {
    CHECK(r.ok);
    CHECK(r.failed_step == nullptr);
    ++done;
  });
  CHECK(f.hub.connect());
  f.sample({0, 42});
  CHECK_EQ(done, 0u);
  CHECK_EQ(f.port.sent.size(), 6u);
  for (unsigned i = 0; i < 20; ++i)
    f.hub.call_loop();
  CHECK_EQ(f.port.inject_calls, 6u);
  reason("teardown START_STOP_ALL deferred: command slot busy");
  f.crm();
  f.hub.call_loop();
  CHECK_EQ(f.port.sent.size(), 7u);
  f.teardown();
  CHECK_EQ(done, 1u);
  CHECK_EQ(logged("cleanup failed"), 0u);
  f.hub.call_loop();
  CHECK_EQ(f.port.inject_calls, 8u);
}

// #181 review B1: a deferred step that is resent and then refused by the ECU or left unanswered
// records the failure once, at that reply, and is not resent again.
TEST(ccp_s3_busy_collection_resent_teardown_failure_reports) {
  for (unsigned mode = 0; mode < 2; ++mode) {  // Negative reply, timeout.
    Fixture f;
    unsigned done = 0;
    f.setup_daq(f.request(), [&](const ccp::DaqReadResult &r) {
      failed_step(r, "teardown START_STOP_ALL");
      CHECK(f.hub.warning);
      ++done;
    });
    CHECK(f.hub.connect());
    f.sample({0, 42});
    f.crm();
    CHECK_EQ(logged("cleanup failed"), 0u);
    f.hub.call_loop();
    CHECK_EQ(f.port.sent.back().data[0], ccp::START_STOP_ALL);
    if (mode == 0) {
      f.crm(0x33);
    } else {
      transport_now += 100;
      f.hub.call_loop();
    }
    CHECK_EQ(logged("cleanup failed"), 1u);
    CHECK_EQ(f.port.sent.back().data[0], ccp::SET_S_STATUS);  // Transmitted: not replayed.
    f.crm();
    CHECK_EQ(done, 1u);
    const auto injects = f.port.inject_calls;
    for (unsigned i = 0; i < 20; ++i) {
      transport_now += 100;
      f.hub.call_loop();
    }
    CHECK_EQ(f.port.inject_calls, injects);
    CHECK_EQ(logged("cleanup failed"), 1u);
  }
}

// #181 review B2 (TX safety): a stop finished with 0xFC by a port-down edge may never have left the
// queue; STOP is idempotent, so it is sent again after recovery before SET_S_STATUS. A status step
// finished the same way is recorded and not resent.
TEST(ccp_s3_port_down_during_stop_resends_stop) {
  Fixture f;
  unsigned done = 0;
  f.setup_daq(f.request(), [&](const ccp::DaqReadResult &r) {
    failed_step(r, "teardown SET_S_STATUS");
    ++done;
  });
  f.sample({0, 42});
  CHECK_EQ(f.port.sent.back().data[0], ccp::START_STOP_ALL);
  CHECK(f.hub.in_flight());
  const auto sent = f.port.sent.size();
  f.port.health_value = can_gateway::PortHealth::BUS_OFF;
  for (unsigned i = 0; i < 20; ++i)
    f.hub.call_loop();
  CHECK(!f.hub.in_flight());
  CHECK_EQ(f.port.sent.size(), sent);
  CHECK_EQ(logged("cleanup failed"), 0u);
  f.port.health_value = can_gateway::PortHealth::UP;
  f.hub.call_loop();
  CHECK_EQ(f.port.sent.size(), sent + 1);
  CHECK_EQ(f.port.sent.back().data[0], ccp::START_STOP_ALL);
  CHECK_EQ(f.port.sent.back().data[2], 0);
  f.crm();
  CHECK_EQ(f.port.sent.size(), sent + 2);
  CHECK_EQ(f.port.sent.back().data[0], ccp::SET_S_STATUS);
  f.port.health_value = can_gateway::PortHealth::BUS_OFF;
  f.hub.call_loop();
  CHECK_EQ(done, 1u);
  f.port.health_value = can_gateway::PortHealth::UP;
  for (unsigned i = 0; i < 20; ++i)
    f.hub.call_loop();
  CHECK_EQ(f.port.sent.size(), sent + 2);
  CHECK_EQ(logged("cleanup failed"), 1u);
}

// #181 review B3: allow_write turned off mid-read refuses SET_S_STATUS once; the read completes with
// that failure instead of retrying and warning on every loop pass.
TEST(ccp_s3_allow_write_off_mid_read_fails_status_once) {
  Fixture f;
  unsigned done = 0;
  f.setup_daq(f.request(), [&](const ccp::DaqReadResult &r) {
    failed_step(r, "teardown SET_S_STATUS");
    CHECK(f.hub.warning);
    ++done;
  });
  f.sample({0, 42});
  CHECK_EQ(f.port.sent.back().data[0], ccp::START_STOP_ALL);
  f.hub.set_allow_write(false);
  f.crm();  // The stop is ungated and acknowledged; the status step is a write.
  CHECK_EQ(done, 1u);
  const auto injects = f.port.inject_calls;
  for (unsigned i = 0; i < 20; ++i) {
    transport_now += 100;
    f.hub.call_loop();
  }
  CHECK_EQ(f.port.inject_calls, injects);
  CHECK_EQ(f.port.sent.back().data[0], ccp::START_STOP_ALL);
  reason("allow_write is false");
  reason("cleanup failed at teardown SET_S_STATUS");
  CHECK_EQ(done, 1u);
}

// #228: negative CONNECT must end the assumed session before on_error runs.
TEST(ccp_negative_connect_clears_session) {
  for (uint8_t code : {0x10, 0x32, 0x33}) {
    Fixture f;
    CHECK(f.hub.connect());
    f.crm();
    CHECK(f.hub.is_connected());
    unsigned errors = 0, done = 0;
    f.hub.add_on_error_callback([&](uint8_t cmd, uint8_t rc) {
      CHECK_EQ(cmd, ccp::CONNECT);
      CHECK_EQ(rc, code);
      CHECK(!f.hub.is_connected());
      ++errors;
    });
    CHECK(f.hub.connect());
    f.crm(code);
    CHECK(!f.hub.is_connected());
    CHECK(f.hub.connect_and([&](bool ok) {
      CHECK(ok);
      ++done;
    }));
    CHECK_EQ(f.port.sent.size(), 3u);
    CHECK_EQ(done, 0u);
    f.crm();
    CHECK_EQ(done, 1u);
    CHECK_EQ(errors, 1u);
  }
}

// #227: each templated value is refused at full width, including zero samples.
TEST(ccp_daq_action_rejects_wide_arguments) {
  for (unsigned field = 0; field < 4; ++field) {
    for (uint32_t value : {0u, 256u, 65536u, 0xFFFFFFFFu}) {
      const bool invalid = field == 3 ? value == 0 || value > 65535 : value > (field < 2 ? 255u : 65535u);
      if (!invalid)
        continue;
      Fixture f;
      ccp::CcpDaqReadAction<> action;
      action.set_parent(&f.hub);
      action.set_list(field == 0 ? value : 0);
      action.set_event(field == 1 ? value : 0);
      action.set_prescaler(field == 2 ? value : 10);
      action.set_samples(field == 3 ? value : 1);
      action.set_dto_id(0x702);
      action.set_collect_timeout(20);
      action.set_require_anchor(false);
      action.add_field(1, 0, 0x1000);
      unsigned errors = 0;
      f.hub.add_on_error_callback([&](uint8_t, uint8_t) { ++errors; });
      action.play();
      CHECK_EQ(f.port.inject_calls, 0u);
      CHECK_EQ(f.hub.counter(), 0);
      CHECK(f.hub.warning);
      CHECK_EQ(errors, 0u);
      reason("outside");
    }
  }
  Fixture zero;
  auto req = zero.request();
  req.samples = 0;
  CHECK(!zero.hub.daq_read(req, {}));
  CHECK(zero.hub.warning);
  CHECK_EQ(zero.port.inject_calls, 0u);
  reason("samples 0 outside 1-65535");

  Fixture boundary;
  ccp::CcpDaqReadAction<> action;
  action.set_parent(&boundary.hub);
  action.set_list(255);
  action.set_event(255);
  action.set_prescaler(65535);
  action.set_samples(65535);
  action.set_dto_id(0x702);
  action.set_collect_timeout(20);
  action.set_require_anchor(false);
  action.add_field(1, 0, 0x1000);
  action.play();
  CHECK_EQ(boundary.port.sent.size(), 1u);
  CHECK_EQ(boundary.port.sent.back().data[2], 255);
  for (unsigned i = 0; i < 4; ++i)
    boundary.crm();
  CHECK_EQ(boundary.port.sent.back().data[0], ccp::START_STOP);
  CHECK_EQ(boundary.port.sent.back().data[5], 255);
  CHECK_EQ(boundary.port.sent.back().data[6], 255);
  CHECK_EQ(boundary.port.sent.back().data[7], 255);
}

TEST(ccp_memory_sequences_refuse_overlap_during_read_response) {
  for (bool write : {false, true}) {
    Fixture f;
    unsigned reads = 0, rejected_callbacks = 0;
    f.hub.add_on_response_callback([&](uint8_t, uint8_t, std::vector<uint8_t>) {
      if (write)
        CHECK(!f.hub.write_memory(0, 0x2000, {7}, [&](bool) { ++rejected_callbacks; }));
      else
        CHECK(!f.hub.read_memory(0, 0x2000, 1, [&](bool ok, std::vector<uint8_t> data) {
          CHECK(!ok);
          CHECK(data.empty());
          ++rejected_callbacks;
        }));
    });
    CHECK(f.hub.read_memory(0, 0x1000, 1, [&](bool ok, std::vector<uint8_t> data) {
      CHECK(ok);
      CHECK_EQ(data[0], 42);
      ++reads;
    }));
    f.crm();
    CHECK_EQ(f.port.sent.back().data[0], ccp::UPLOAD);
    CHECK_EQ(f.port.sent.back().data[2], 1);
    f.crm(0, {42});
    CHECK_EQ(reads, 1u);
    CHECK_EQ(rejected_callbacks, write ? 0u : 2u);
    CHECK_EQ(f.port.sent.size(), 2u);
  }
}

TEST(ccp_read_heap_refusal_and_exact_fit) {
  Fixture f;
  unsigned errors = 0, calls = 0;
  f.hub.add_on_error_callback([&](uint8_t cmd, uint8_t code) {
    CHECK_EQ(cmd, ccp::SET_MTA);
    CHECK_EQ(code, ccp::CCP_SEND_REFUSED);
    ++errors;
  });
  transport_largest_block = 4;
  CHECK(!f.hub.read_memory(0, 0, 65535, [&](bool ok, std::vector<uint8_t> data) {
    CHECK(!ok);
    CHECK(data.empty());
    ++calls;
  }));
  CHECK_EQ(calls, 1u);
  CHECK_EQ(errors, 1u);
  CHECK(f.hub.warning);
  CHECK_EQ(f.port.inject_calls, 0u);
  CHECK(f.hub.read_memory(0, 0, 4, {}));
  transport_largest_block = SIZE_MAX;
  f.crm();
  f.crm();
  CHECK(!f.hub.warning);
}

TEST(ccp_daq_reuses_complete_sample_without_listeners) {
  Fixture f;
  auto req = f.request();
  req.fields.push_back({2, 0, 0});
  req.samples = 3;
  f.setup_daq(req, {});
  const auto &values = f.hub.values();
  const auto *fields = values.data();
  f.sample({0, 1, 2, 3});
  const auto *bytes = values[1].data();
  f.sample({0, 4, 5, 6});
  CHECK(fields == values.data());
  CHECK(bytes == values[1].data());
  f.sample({0, 7, 8});
  CHECK(values[0] == std::vector<uint8_t>({4}));
  CHECK(values[1] == std::vector<uint8_t>({5, 6}));
  f.teardown();
}

TEST(ccp_static_actions_and_unobserved_frames_avoid_payload_allocations) {
  Fixture f;
  f.port.sent.reserve(8);
  f.port.offered.reserve(8);
  ccp::CcpRawAction<> raw;
  raw.set_parent(&f.hub);
  raw.set_data_static({0x1B, 42});
  ccp::CcpDownloadAction<> download;
  download.set_parent(&f.hub);
  download.set_data_static({1, 2});
  ccp::CcpWriteMemoryAction<> write;
  write.set_parent(&f.hub);
  write.set_ext(0);
  write.set_address(0);
  write.set_data_static({3, 4});
  const uint8_t response[]{0xff, 0, 0, 1, 2};
  const uint8_t sample[]{0, 1, 2};
  allocation_count = 0;
  count_allocations = true;
  raw.play();
  f.hub.on_frame({0x701, response, sizeof(response), false, false});
  f.hub.on_frame({0x702, sample, sizeof(sample), false, false});
  download.play();
  count_allocations = false;
  CHECK_EQ(allocation_count, 0u);
  CHECK_EQ(f.port.sent.size(), 2u);
  f.crm();
  count_allocations = true;
  write.play();
  count_allocations = false;
  CHECK_EQ(allocation_count, 1u);  // Only the asynchronous write's owned payload.
  f.crm();
  CHECK_EQ(f.port.sent.back().data[3], 3);
  f.crm();
}

TEST(ccp_daq_action_allocates_only_result_storage) {
  Fixture f;
  f.port.sent.reserve(1);
  f.port.offered.reserve(1);
  ccp::CcpDaqReadAction<> action;
  action.set_parent(&f.hub);
  action.set_list(0);
  action.set_event(0);
  action.set_prescaler(1);
  action.set_samples(2);
  action.set_dto_id(0x702);
  action.set_collect_timeout(20);
  action.set_require_anchor(false);
  action.add_field(1, 0, 0);
  allocation_count = 0;
  count_allocations = true;
  action.play();
  count_allocations = false;
  CHECK_EQ(allocation_count, 2u);
  CHECK_EQ(f.port.sent.size(), 1u);
  for (unsigned i = 0; i < 5; ++i)
    f.crm();
  const uint8_t sample[]{0, 42};
  allocation_count = 0;
  count_allocations = true;
  f.hub.on_frame({0x702, sample, sizeof(sample), false, false});
  count_allocations = false;
  CHECK_EQ(allocation_count, 0u);
  CHECK_EQ(f.hub.values()[0][0], 42);
}

TEST(ccp_read_success_callback_starts_next_read) {
  Fixture f;
  unsigned first = 0, second = 0;
  CHECK(f.hub.read_memory(0, 0x1000, 1, [&](bool ok, std::vector<uint8_t> data) {
    CHECK(ok);
    CHECK(data == std::vector<uint8_t>({42}));
    ++first;
    CHECK(f.hub.read_memory(0, 0x2000, 2, [&](bool next_ok, std::vector<uint8_t> next) {
      CHECK(next_ok);
      CHECK(next == std::vector<uint8_t>({43, 44}));
      ++second;
    }));
  }));
  f.crm();
  f.crm(0, {42});
  CHECK_EQ(first, 1u);
  CHECK_EQ(second, 0u);
  CHECK_EQ(f.port.sent.back().data[0], ccp::SET_MTA);
  f.crm();
  f.crm(0, {43, 44});
  CHECK_EQ(first, 1u);
  CHECK_EQ(second, 1u);
  CHECK_EQ(f.port.sent.size(), 4u);
}

TEST(ccp_read_refusal_releases_idle_storage) {
  Fixture f;
  CHECK(f.hub.read_memory(0, 0, 4, {}));
  f.crm();
  f.crm();
  transport_largest_block = 4;
  CHECK(!f.hub.read_memory(0, 0, 5, {}));
  transport_largest_block = SIZE_MAX;
  CHECK_EQ(f.hub.read_capacity(), 0u);
  f.port.accept = false;
  CHECK(!f.hub.read_memory(0, 0, 65535, {}));
  CHECK_EQ(f.hub.read_capacity(), 0u);
}

TEST(ccp_write_failure_stops_chunks_and_releases_sequence) {
  for (unsigned step : {0u, 1u, 2u}) {
    for (bool timeout : {false, true}) {
      Fixture f;
      unsigned calls = 0, errors = 0;
      f.hub.add_on_error_callback([&](uint8_t cmd, uint8_t rc) {
        CHECK_EQ(cmd, step == 0 ? ccp::SET_MTA : (step == 1 ? ccp::DNLOAD_6 : ccp::DNLOAD));
        CHECK_EQ(rc, timeout ? 0xFE : 0x32);
        ++errors;
      });
      CHECK(f.hub.write_memory(0, 0x1000, {1, 2, 3, 4, 5, 6, 7}, [&](bool ok) {
        CHECK(!ok);
        ++calls;
      }));
      for (unsigned i = 0; i < step; ++i)
        f.crm();
      if (timeout)
        transport_now = 100;
      else
        f.crm(0x32);
      f.hub.call_loop();
      f.hub.call_loop();
      CHECK_EQ(calls, 1u);
      CHECK_EQ(errors, 1u);
      CHECK_EQ(f.port.sent.size(), step + 1u);
      CHECK(f.hub.warning);
      CHECK(!f.hub.in_flight());
      CHECK(f.hub.write_memory(0, 0x2000, {9}, [&](bool ok) {
        CHECK(ok);
        ++calls;
      }));
      f.crm();
      f.crm();
      CHECK_EQ(calls, 2u);
      CHECK(!f.hub.warning);
    }
  }
}

TEST(ccp_daq_timeout_broadcast_after_teardown) {
  Fixture f;
  unsigned reports = 0;
  f.hub.add_on_daq_read_callback([&](bool ok, uint16_t anchors, uint16_t frames, const auto &) {
    CHECK(!ok);
    CHECK_EQ(anchors, 0);
    CHECK_EQ(frames, 0);
    ++reports;
  });
  f.setup_daq(f.request(), {});
  transport_now = 20;
  f.hub.call_loop();
  CHECK_EQ(reports, 0u);
  f.teardown();
  f.hub.call_loop();
  CHECK_EQ(reports, 1u);
}

TEST(ccp_typed_commands_cannot_bypass_write_or_busy_gate) {
  Fixture f;
  auto &h = f.hub;
  const uint8_t bytes[]{1, 2, 3, 4, 5, 6};
  h.set_allow_write(false);
  CHECK(!h.get_seed(1));
  CHECK(!h.unlock(bytes, 6));
  CHECK(!h.write_daq(1, 0, 0x1000));
  CHECK(!h.set_s_status(1));
  CHECK(!h.move(1));
  CHECK(!h.test(0));
  CHECK(!h.clear_memory());
  CHECK(!h.program());
  CHECK(!h.program6(bytes));
  CHECK(!h.diag_service(bytes, 6));
  CHECK(!h.action_service(bytes, 6));
  CHECK_EQ(logged("allow_write is false"), 11u);
  CHECK_EQ(f.port.inject_calls, 0u);
  CHECK_EQ(h.counter(), 0);
  CHECK(h.get_s_status());
  CHECK(!h.set_mta(0, 0, 0x1000));
  CHECK(!h.upload(5));
  CHECK(!h.short_up(5, 0, 0x1000));
  CHECK(!h.get_active_cal_page());
  CHECK(!h.get_daq_size(1, 0x702));
  CHECK(!h.set_daq_ptr(1, 0, 0));
  CHECK(!h.start_stop(1, 1, 0, 0, 1));
  CHECK(!h.start_stop_all(1));
  CHECK(!h.build_checksum(1));
  CHECK_EQ(f.port.inject_calls, 1u);
  CHECK_EQ(h.counter(), 1);
  f.crm();
  CHECK(!h.in_flight());
  CHECK(h.build_checksum(1));
  CHECK_EQ(f.port.sent.back().data[0], ccp::BUILD_CHKSUM);
}

TEST(ccp_negative_codes_reach_error_callback_unchanged) {
  Fixture f;
  std::vector<uint8_t> errors;
  f.hub.add_on_error_callback([&](uint8_t cmd, uint8_t rc) {
    CHECK_EQ(cmd, ccp::GET_S_STATUS);
    errors.push_back(rc);
  });
  const std::vector<uint8_t> codes{1, 0x10, 0x11, 0x12, 0x30, 0x31, 0x32, 0x34, 0x35, 0x77};
  for (auto code : codes) {
    CHECK(f.hub.get_s_status());
    f.crm(code);
    CHECK(f.hub.warning);
    CHECK(!f.hub.in_flight());
  }
  CHECK(errors == codes);
  CHECK(f.hub.get_s_status());
  f.crm();
  CHECK(!f.hub.warning);
}

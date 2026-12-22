#include "harness.h"
#define ESP_LOGE(tag, ...) portal_test_log(__VA_ARGS__)
#define ESP_LOGW(tag, ...) portal_test_log(__VA_ARGS__)
#define ESP_LOGD(tag, ...) portal_test_debug_log(__VA_ARGS__)
#define ESP_LOGV(tag, ...) portal_test_ignore(__VA_ARGS__)
#define ESP_LOGCONFIG(tag, ...) portal_test_ignore(__VA_ARGS__)
#include "portal_runtime.h"

#include <condition_variable>
#include <cstdlib>

using namespace esphome;
using namespace esphome::portal;

namespace esphome::portal {
class TestPortal {
 public:
  Portal instance;
  bool read_snapshot(core::Snapshot *out) {
    if (!this->instance.request_snapshot_(out))
      return false;
    this->instance.update_seq_(*out);
    return true;
  }
  void prime_sample() {
    core::Snapshot snapshot{};
    CHECK(this->read_snapshot(&snapshot));
  }
  void clear_auth() { this->instance.auth_enabled_ = false; }
  std::string digest(const char *uri, const char *nc = "00000001") {
    httpd_req_t challenge;
    this->instance.send_unauthorized_(&challenge);
    const auto &header = challenge.headers["WWW-Authenticate"];
    const auto start = header.find("nonce=\"") + 7;
    return "Digest username=\"demo\", realm=\"Login Required\", nonce=\"" + header.substr(start, 32) + "\", uri=\"" +
           uri + "\", qop=auth, nc=" + nc + ", cnonce=\"client\", response=\"00000000000000000000000000000000\"";
  }
  void login(AsyncWebServerRequest &request) { request.authorization = this->digest(request.req.uri); }
  void serve_state_(httpd_req_t *req) { this->instance.serve_state_(req); }
  void serve_frontend_(httpd_req_t *req) { this->instance.serve_frontend_(req); }
  void set_seq(uint32_t seq) { this->instance.seq_ = seq; }
  size_t query_capacity() const { return sizeof(this->instance.query_buf_); }
  bool pending(size_t i = 0) const { return this->instance.pending_actions_[i]; }
  core::ActionSample action_sample(size_t i = 0) const {
    auto sample = this->instance.action_samples_[i];
    sample.result = this->instance.action_result_(i);
    return sample;
  }
};
}  // namespace esphome::portal

namespace {
struct Rig {
  web_server_base::WebServerBase base;
  TestPortal portal;
  std::array<core::NodeDef, PORTAL_MAX_NODES> nodes{};
  std::array<core::ValueDef, PORTAL_MAX_VALUES> values{};
  std::array<core::ActionDef, PORTAL_MAX_ACTIONS> actions{};
  uint16_t node_count{0}, value_count{0}, text_count{0}, action_count{0};

  void add_node(const char *id, const char *kind, const char *label, uint16_t parent, uint32_t budget_ms,
                bool budget_known, const char *absent_why = nullptr, core::NodeAbsentFn absent = nullptr,
                void *ctx = nullptr) {
    auto &node = nodes[node_count++];
    node.id = id;
    node.kind = kind;
    node.label = label;
    node.parent = parent;
    node.value_first = value_count;
    node.action_first = action_count;
    node.budget_ms = budget_ms;
    node.budget_known = budget_known;
    node.absent_why = absent_why;
    node.absent_fn = absent;
    node.absent_ctx = ctx;
    portal.instance.set_nodes(nodes.data(), node_count);
  }
  void add_value(const char *key, const char *label, const char *unit, int8_t decimals, core::ReadingKind kind,
                 void *entity) {
    const uint16_t text_slot = kind == core::ReadingKind::READING_KIND_TEXT ? text_count++ : 0;
    values[value_count] = {key, label, unit, decimals, kind, text_slot, 0};
    portal.instance.set_value_entity(value_count++, entity);
    nodes[node_count - 1].value_count++;
    portal.instance.set_values(values.data(), value_count);
  }
  void add_action(const char *key, const char *label, core::Control control, int8_t decimals, void *entity) {
    actions[action_count] = {key, label, control, decimals};
    portal.instance.set_action_entity(action_count++, entity);
    nodes[node_count - 1].action_count++;
    portal.instance.set_actions(actions.data(), action_count);
  }

  Rig(const char *id = "dev", core::NodeAbsentFn absent = nullptr, void *ctx = nullptr) {
    portal_test_mutex_failure = false;
    portal_test_flash_options = nullptr;
    portal_test_after_sample = nullptr;
    portal_test_before_sample_give = nullptr;
    portal_test_sample_wait_times_out = nullptr;
    portal_test_before_disable = nullptr;
    // The existing protocol cases control action execution explicitly. Model a
    // slipped dispatch after giving the sample, then let the test drive a later pass.
    portal_test_defer_sample_pass_actions = true;
    portal_test_drive_sample = [this] { portal.instance.run_enabled_loop(); };
    portal_test_logs.clear();
    portal_test_debug_logs.clear();
    portal_test_lock_timeouts.clear();
    portal_test_query_copies = 0;
    portal_test_now_ms = 100;
    captive_portal::portal_test_ap.active = false;
    portal.instance.set_base(&base);
    portal.instance.set_auth("demo", "demo-pass");
    add_node("car", "car", "Vehicle", core::NO_PARENT, 0, false);
    add_node(id, "device", "Device", 0, 0, false, absent ? "switched_off" : nullptr, absent, ctx);
  }
  ~Rig() {
    portal_test_drive_sample = nullptr;
    portal_test_after_sample = nullptr;
    portal_test_before_sample_give = nullptr;
    portal_test_sample_wait_times_out = nullptr;
    portal_test_before_disable = nullptr;
  }
};
}  // namespace

#if defined(PORTAL_TEST_NO_AUTH)
// Built without USE_WEBSERVER_AUTH: the production fail-closed fallback is compiled.
TEST(portal_s4_build_without_auth_support_refuses_actions) {
  // #188 D10: inverted as-is pin; missing authentication must fail closed.
  Rig r;
  switch_::Switch sw;
  r.add_action("power", "Power", core::Control::CONTROL_SWITCH, 0, &sw);
  r.portal.instance.setup();
  r.portal.prime_sample();
  AsyncWebServerRequest request;
  request.req.method = HTTP_POST;
  request.req.uri = "/api/v1/actions/dev/power";
  request.authenticated = false;
  std::string body = R"({"value":true})";
  request.form_value = body;
  r.portal.instance.handleBody(&request, reinterpret_cast<uint8_t *>(body.data()), body.size(), 0, body.size());
  r.portal.instance.handleRequest(&request);
  CHECK_EQ(request.req.status, std::string("401 Unauthorized"));
  CHECK_EQ(request.authentication_calls, 0u);
  r.portal.instance.loop();
  CHECK_EQ(sw.on_calls, 0u);
}
#elif !defined(PORTAL_TEST_NO_CAPTIVE)
TEST(portal_b2_absence_snapshot_is_frozen_from_main_loop) {
  struct Source {
    switch_::Switch sw;
    std::thread::id loop_thread;
    unsigned outside_loop{0};
  } source;
  auto predicate = +[](void *ctx) {
    auto &s = *static_cast<Source *>(ctx);
    if (std::this_thread::get_id() != s.loop_thread)
      s.outside_loop++;
    return !s.sw.state;
  };
  Rig r("dev", predicate, &source);
  r.portal.instance.setup();
  portal_test_drive_sample = [&] {
    std::thread loop([&] {
      source.loop_thread = std::this_thread::get_id();
      r.portal.instance.run_enabled_loop();
    });
    loop.join();
  };
  core::Snapshot snap{};
  CHECK(r.portal.read_snapshot(&snap));
  // Change the source on the loop thread after the handoff; HTTP must see the old verdict.
  std::thread change([&] { source.sw.turn_on(); });
  change.join();
  core::State states[8];
  uint32_t ages[8];
  bool known[8];
  core::Resolved resolved{states, ages, known, 8};
  core::resolve(snap, resolved);
  CHECK_EQ(states[1], core::State::STATE_ABSENT);
  CHECK_EQ(source.outside_loop, 0u);
}

TEST(portal_b2_link_count_is_frozen_until_the_next_request) {
  Rig r;
  r.portal.instance.setup();
  portal_test_after_sample = [&] { captive_portal::portal_test_ap.active = true; };
  core::Snapshot snap{};
  CHECK(r.portal.read_snapshot(&snap));
  portal_test_after_sample = nullptr;
  CHECK_EQ(snap.link_count, 0u);
  CHECK_EQ(snap.seq, 1u);
  CHECK(r.portal.read_snapshot(&snap));
  CHECK_EQ(snap.link_count, 1u);
  CHECK_EQ(snap.seq, 2u);
}

TEST(portal_b2_configured_long_paths_with_after_are_served) {
  std::string id(27, 'p');
  id += "." + std::string(40, 'c');
  Rig r(id.c_str());
  r.portal.instance.setup();
  r.portal.prime_sample();
  for (const auto &query : {"path=" + id, "path=" + id + "&after=4294967295", "after=4294967295&path=" + id}) {
    httpd_req_t req;
    req.query = query;
    r.portal.serve_state_(&req);
    CHECK_EQ(req.status, std::string("200 OK"));
    CHECK(req.response.find("\"path\":\"" + id + "\"") != std::string::npos);
  }
}

TEST(portal_b2_dynamic_select_overflow_is_disabled_without_partial_utf8) {
  Rig r;
  std::string oversized(62, 'x');
  oversized += "é";
  select::Select select;
  select.traits.options = {"one", oversized.c_str()};
  select.active = 1;
  r.add_action("mode", "Mode", core::Control::CONTROL_SELECT, 0, &select);
  r.portal.instance.setup();
  r.portal.prime_sample();
  CHECK(!r.portal.action_sample().enabled);
  CHECK(!r.portal.action_sample().has_value);
  CHECK_EQ(r.portal.action_sample().option_count, 0u);
  CHECK(r.portal.instance.warning);
  CHECK(!portal_test_logs.empty());
  if (!portal_test_logs.empty())
    CHECK(portal_test_logs.back().find("disabled: options must fit in 63 bytes") != std::string::npos);
}

TEST(portal_b2_select_exact_byte_capacity_preserved) {
  Rig r;
  std::string option(61, 'x');
  option += "é";
  select::Select select;
  select.traits.options = {option.c_str()};
  r.add_action("mode", "Mode", core::Control::CONTROL_SELECT, 0, &select);
  r.portal.instance.setup();
  r.portal.prime_sample();
  CHECK(r.portal.action_sample().enabled);
  CHECK_EQ(std::string(r.portal.action_sample().text), option);
}

TEST(portal_b2_decoded_form_nul_cannot_alias_select_option) {
  Rig r;
  select::Select select;
  select.traits.options = {"run"};
  r.add_action("mode", "Mode", core::Control::CONTROL_SELECT, 0, &select);
  r.portal.instance.setup();
  r.portal.prime_sample();
  AsyncWebServerRequest request;
  request.req.method = HTTP_POST;
  request.req.uri = "/api/v1/actions/dev/mode";
  request.form = true;
  request.form_value = std::string("run\0suffix", 10);
  r.portal.login(request);
  r.portal.instance.handleRequest(&request);
  CHECK_EQ(request.req.status, std::string("400 Bad Request"));
  CHECK(request.req.response.find("invalid_body") != std::string::npos);
  CHECK(!portal_test_logs.empty());
  if (!portal_test_logs.empty())
    CHECK(portal_test_logs.back().find("no action dispatched") != std::string::npos);
}

TEST(portal_b2_mutex_failure_keeps_reason) {
  Rig r;
  portal_test_mutex_failure = true;
  r.portal.instance.setup();
  CHECK(r.portal.instance.failed);
  CHECK(r.portal.instance.failure_reason != nullptr);
  if (r.portal.instance.failure_reason != nullptr)
    CHECK_EQ(std::string(r.portal.instance.failure_reason), std::string("Mutex allocation failed"));
}

TEST(portal_b2_dynamic_select_state_overflow_is_unavailable) {
  Rig r;
  select::Select select;
  select.traits.options = {"one"};
  r.add_action("mode", "Mode", core::Control::CONTROL_SELECT, 0, &select);
  r.portal.instance.setup();
  r.portal.prime_sample();
  CHECK(r.portal.action_sample().enabled);
  const std::string oversized = std::string(62, 'x') + "é";
  select.traits.options[0] = oversized.c_str();
  r.portal.prime_sample();
  CHECK(!r.portal.action_sample().enabled);
  CHECK(!r.portal.action_sample().has_value);
  CHECK(r.portal.instance.warning);
  CHECK(!portal_test_logs.empty());
  const size_t warnings = portal_test_logs.size();
  r.portal.prime_sample();
  CHECK_EQ(portal_test_logs.size(), warnings);
  select.traits.options[0] = "one";
  r.portal.prime_sample();
  CHECK(r.portal.action_sample().enabled);
  CHECK(!r.portal.instance.warning);
  select.traits.options[0] = oversized.c_str();
  r.portal.prime_sample();
  CHECK_EQ(portal_test_logs.size(), warnings + 1);
}

TEST(portal_b2_form_nul_preserves_busy_result) {
  Rig r;
  select::Select select;
  select.traits.options = {"run"};
  r.add_action("mode", "Mode", core::Control::CONTROL_SELECT, 0, &select);
  r.portal.instance.setup();
  r.portal.prime_sample();
  AsyncWebServerRequest request;
  request.req.method = HTTP_POST;
  request.req.uri = "/api/v1/actions/dev/mode";
  request.form = true;
  request.form_value = "run";
  r.portal.login(request);
  r.portal.instance.handleRequest(&request);
  CHECK_EQ(request.req.status, std::string("202 Accepted"));
  request.form_value = std::string("run\0suffix", 10);
  r.portal.login(request);
  r.portal.instance.handleRequest(&request);
  CHECK_EQ(request.req.status, std::string("409 Conflict"));
  CHECK_EQ(r.portal.action_sample().result.state, core::ActionState::ACTION_STATE_RUNNING);
}

namespace {
AsyncWebServerRequest post(TestPortal &portal, const char *uri, std::string body, bool authenticated = true,
                           const std::string *authorization = nullptr) {
  AsyncWebServerRequest request;
  request.req.method = HTTP_POST;
  request.req.uri = uri;
  request.authenticated = authenticated;
  if (authorization != nullptr)
    request.authorization = *authorization;
  else if (authenticated)
    portal.login(request);
  request.form_value = body;  // contentLength() at the HTTP boundary
  portal.instance.handleBody(&request, reinterpret_cast<uint8_t *>(body.data()), body.size(), 0, body.size());
  portal.instance.handleRequest(&request);
  return request;
}
bool is_stale(const AsyncWebServerRequest &response) {
  const auto it = response.req.headers.find("WWW-Authenticate");
  return it != response.req.headers.end() && it->second.size() > 12 &&
         it->second.compare(it->second.size() - 12, 12, ", stale=TRUE") == 0;
}
bool last_debug_has(const char *text) {
  return !portal_test_debug_logs.empty() && portal_test_debug_logs.back().find(text) != std::string::npos;
}
std::string state(TestPortal &portal) {
  httpd_req_t req;
  portal.serve_state_(&req);
  CHECK_EQ(req.status, std::string("200 OK"));
  return req.response;
}
uint32_t sequence(TestPortal &portal) {
  core::Snapshot snap{};
  CHECK(portal.read_snapshot(&snap));
  return snap.seq;
}
// A real other task owns the mutex, so timed refusal and loop try-locks are exercised.
struct HeldMutex {
  std::mutex gate;
  std::condition_variable cv;
  bool held{false}, release{false};
  std::thread owner;
  HeldMutex()
      : owner([this] {
          std::lock_guard<std::timed_mutex> lock(portal_test_mutex);
          std::unique_lock<std::mutex> signal(gate);
          held = true;
          cv.notify_one();
          cv.wait(signal, [this] { return release; });
        }) {
    std::unique_lock<std::mutex> signal(gate);
    cv.wait(signal, [this] { return held; });
  }
  ~HeldMutex() {
    {
      std::lock_guard<std::mutex> signal(gate);
      release = true;
      cv.notify_one();
    }
    owner.join();
  }
};
void check_result(const core::ActionSample &sample, core::ActionState state, core::ActionCode code) {
  CHECK_EQ(sample.result.state, state);
  CHECK_EQ(sample.result.code, code);
}
// Checked lookup: a missing header fails the case instead of aborting the whole binary.
std::string header(const httpd_req_t &req, const char *name) {
  const auto it = req.headers.find(name);
  CHECK(it != req.headers.end());
  return it == req.headers.end() ? std::string() : it->second;
}
}  // namespace

TEST(portal_query_and_route_failures_recover) {
  Rig r;
  r.portal.instance.setup();
  r.portal.prime_sample();
  TestPortal empty;
  web_server_base::WebServerBase base;
  empty.instance.set_base(&base);
  empty.instance.setup();
  httpd_req_t no_tree;
  empty.serve_state_(&no_tree);
  CHECK_EQ(no_tree.status, std::string("503 Service Unavailable"));
  httpd_req_t unavailable;
  r.portal.serve_frontend_(&unavailable);
  CHECK_EQ(unavailable.status, std::string("500"));
  CHECK_EQ(unavailable.response, std::string("frontend unavailable"));
  AsyncWebServerRequest unknown;
  unknown.req.method = 99;
  CHECK(!r.portal.instance.canHandle(&unknown));
  unknown.req.method = HTTP_GET;
  unknown.req.uri = "/missing";
  CHECK(!r.portal.instance.canHandle(&unknown));
  r.portal.instance.handleRequest(&unknown);
  CHECK_EQ(unknown.req.status, std::string("404 Not Found"));
  for (const auto &query :
       {"path=" + std::string(PORTAL_PATH_MAX, 'x'), std::string("path=dev&after=0000000000000001")}) {
    httpd_req_t req;
    req.query = query;
    CHECK(query.size() < r.portal.query_capacity());
    r.portal.serve_state_(&req);
    CHECK_EQ(req.status, std::string("400 Bad Request"));
    CHECK(req.response.empty());
  }
  httpd_req_t valid;
  valid.query = "path=dev";
  r.portal.serve_state_(&valid);
  CHECK(valid.response.find("\"path\":\"dev\"") != std::string::npos);
}

TEST(portal_aborted_upload_cannot_supply_a_reused_request) {
  std::string body = R"({"value":true})";
  for (size_t length : {size_t{0}, size_t{1}, body.size()}) {
    Rig r;
    switch_::Switch sw;
    r.add_action("power", "Power", core::Control::CONTROL_SWITCH, 0, &sw);
    r.portal.instance.setup();
    r.portal.prime_sample();
    AsyncWebServerRequest req;
    req.req.method = HTTP_POST;
    req.req.uri = "/api/v1/actions/dev/power";
    auto &guard = *r.base.handler;
    auto *data = reinterpret_cast<uint8_t *>(body.data());
    // Seed the buffer, then abort a second upload before its closing brace.
    req.content_length = body.size();
    guard.handleBody(&req, data, body.size(), 0, body.size());
    guard.handleBody(&req, data, body.size() - 1, 0, body.size());

    // The server reuses the address without delivering any new JSON chunks.
    req.content_length = length;
    r.portal.login(req);
    guard.handleRequest(&req);
    CHECK_EQ(req.req.status, std::string("400 Bad Request"));
    CHECK(req.req.response.find("invalid_body") != std::string::npos);
    r.portal.instance.loop();
    CHECK_EQ(sw.on_calls + sw.off_calls, 0u);
  }
}

TEST(portal_origin_and_body_reset) {
  Rig r;
  switch_::Switch sw;
  r.add_action("power", "Power", core::Control::CONTROL_SWITCH, 0, &sw);
  r.portal.instance.setup();
  r.portal.prime_sample();
  AsyncWebServerRequest req;
  req.req.method = HTTP_POST;
  req.req.uri = "/api/v1/actions/dev/power";
  auto &guard = *r.base.handler;
  auto send = [&](std::string body) {
    r.portal.login(req);
    req.content_length = body.size();
    auto *data = reinterpret_cast<uint8_t *>(body.data());
    guard.handleBody(&req, data, 3, 0, body.size());
    guard.handleBody(&req, data + 3, body.size() - 3, 3, body.size());
    guard.handleRequest(&req);
  };
  req.origin_allowed = false;
  send(R"({"value":true})");
  CHECK_EQ(req.req.status, std::string("403"));
  CHECK_EQ(req.authentication_calls, 0u);
  CHECK(!r.portal.pending());
  req.origin_allowed = true;
  req.content_length = 0;
  r.portal.login(req);
  guard.handleRequest(&req);
  CHECK_EQ(req.req.status, std::string("400 Bad Request"));
  CHECK(!r.portal.pending());
  req.req.response.clear();
  send(std::string(core::ACTION_BODY_MAX + 1, ' '));
  CHECK_EQ(req.req.status, std::string("400 Bad Request"));
  CHECK(req.req.response.find("body_too_large") != std::string::npos);
  req.req.response.clear();
  send(R"({"value":tru)");
  CHECK_EQ(req.req.status, std::string("400 Bad Request"));
  CHECK(req.req.response.find("invalid_body") != std::string::npos);
  CHECK(!r.portal.pending());
  r.portal.instance.loop();
  CHECK_EQ(sw.on_calls + sw.off_calls, 0u);
  send(R"({"value":true})");
  CHECK_EQ(req.req.status, std::string("202 Accepted"));
  r.portal.instance.loop();
  CHECK_EQ(sw.on_calls, 1u);
}

TEST(portal_failed_chunk_stops_stream_and_preserves_accepted_action) {
  Rig r;
  number::Number number;
  r.add_action("level", "Level", core::Control::CONTROL_NUMBER, 1, &number);
  r.portal.instance.setup();
  r.portal.prime_sample();
  const auto before = state(r.portal);
  CHECK(!before.empty());
  httpd_req_t broken;
  broken.fail_chunk = 1;
  r.portal.serve_state_(&broken);
  CHECK_EQ(broken.chunk_calls, 1u);
  CHECK(broken.response.empty());
  CHECK_EQ(state(r.portal), before);
  const char *uri = "/api/v1/actions/dev/level";
  auto refused = post(r.portal, uri, R"({"value":11})");
  CHECK_EQ(refused.req.status, std::string("422 Unprocessable Entity"));
  CHECK(refused.req.response.find("out_of_range") != std::string::npos);
  CHECK(!r.portal.pending());
  AsyncWebServerRequest req;
  req.req.method = HTTP_POST;
  req.req.uri = uri;
  req.req.fail_chunk = 1;
  req.form = true;
  req.form_value = "2.5";
  r.portal.login(req);
  r.portal.instance.handleRequest(&req);
  CHECK_EQ(req.req.status, std::string("202 Accepted"));
  CHECK_EQ(req.req.chunk_calls, 1u);
  CHECK(req.req.response.empty());
  CHECK(r.portal.pending());
  r.portal.instance.loop();
  r.portal.instance.loop();
  CHECK_EQ(number.perform_calls, 1u);
  CHECK_EQ(number.requested, 2.5f);
  CHECK(!r.portal.pending());
  CHECK(state(r.portal).find("applied") != std::string::npos);
}

TEST(portal_sample_overflow_and_recovery) {
  Rig r;
  text_sensor::TextSensor text;
  sensor::Sensor reading;
  binary_sensor::BinarySensor flag;
  flag.publish_state(true);
  reading.publish_state(2.5f);
  r.add_value("mode", "Mode", nullptr, 0, core::ReadingKind::READING_KIND_TEXT, &text);
  r.add_value("level", "Level", "V", 1, core::ReadingKind::READING_KIND_NUMBER, &reading);
  r.add_value("flag", "Flag", nullptr, 0, core::ReadingKind::READING_KIND_BOOL, &flag);
  r.add_value("missing", "Missing", nullptr, 0, core::ReadingKind::READING_KIND_NUMBER, nullptr);
  r.portal.instance.setup();
  text.publish_state(std::string(PORTAL_TEXT_MAX, 'x'));
  r.portal.prime_sample();
  core::Snapshot snap{};
  CHECK(r.portal.read_snapshot(&snap));
  CHECK(snap.readings[0].text_overflow);
  CHECK_EQ(snap.readings[1].number, 2.5f);
  CHECK_EQ(snap.readings[2].number, 1.0f);
  CHECK(!snap.readings[3].has_value && !snap.readings[3].age_known);
  CHECK_EQ(snap.readings[0].age_ms, 0u);
  CHECK(state(r.portal).find(std::string(PORTAL_TEXT_MAX - 1, 'x')) == std::string::npos);
  portal_test_now_ms += 25;
  reading.publish_state(2.5f);
  portal_test_now_ms += 5;
  text.publish_state(std::string(PORTAL_TEXT_MAX - 1, 'y'));
  r.portal.prime_sample();
  CHECK(r.portal.read_snapshot(&snap));
  CHECK_EQ(snap.readings[0].age_ms, 0u);
  CHECK_EQ(snap.readings[1].age_ms, 5u);
  CHECK(!snap.readings[0].text_overflow);
  CHECK_EQ(std::string(core::value_at(snap, 0).text), text.state);
  text.publish_state("short");
  CHECK_EQ(std::string(core::value_at(snap, 0).text), std::string(PORTAL_TEXT_MAX - 1, 'y'));
  CHECK(r.portal.read_snapshot(&snap));
  CHECK_EQ(std::string(core::value_at(snap, 0).text), text.state);
}

TEST(portal_text_slots_are_independent_across_mixed_values) {
  Rig r;
  sensor::Sensor reading;
  text_sensor::TextSensor first, second;
  r.add_value("level", "Level", nullptr, 0, core::ReadingKind::READING_KIND_NUMBER, &reading);
  r.add_value("first", "First", nullptr, 0, core::ReadingKind::READING_KIND_TEXT, &first);
  r.add_value("missing", "Missing", nullptr, 0, core::ReadingKind::READING_KIND_NUMBER, nullptr);
  r.add_value("second", "Second", nullptr, 0, core::ReadingKind::READING_KIND_TEXT, &second);
  r.portal.instance.setup();
  first.publish_state("initial");
  second.publish_state("second");
  core::Snapshot snap{};
  CHECK(r.portal.read_snapshot(&snap));
  CHECK_EQ(core::value_at(snap, 1).text, snap.texts);
  CHECK(snap.texts != nullptr && core::value_at(snap, 3).text == snap.texts + PORTAL_TEXT_MAX);

  first.publish_state("a");
  CHECK(r.portal.read_snapshot(&snap));
  const char *first_text = core::value_at(snap, 1).text;
  const char *second_text = core::value_at(snap, 3).text;
  CHECK(first_text != nullptr && std::strcmp(first_text, "a") == 0);
  CHECK(second_text != nullptr && std::strcmp(second_text, "second") == 0);
}

TEST(portal_request_wakes_idle_loop_and_samples_once) {
  unsigned samples = 0;
  auto count_sample = +[](void *ctx) {
    ++*static_cast<unsigned *>(ctx);
    return false;
  };
  Rig r("dev", count_sample, &samples);
  sensor::Sensor reading;
  r.add_value("level", "Level", "V", 1, core::ReadingKind::READING_KIND_NUMBER, &reading);
  r.portal.instance.setup();
  for (unsigned i = 0; i < 10; i++)
    r.portal.instance.run_enabled_loop();
  CHECK_EQ(samples, 0u);
  CHECK(!r.portal.instance.loop_enabled);
  CHECK(portal_test_lock_timeouts.empty());

  portal_test_defer_sample_pass_actions = false;
  std::thread loop;
  portal_test_drive_sample = [&] {
    if (!loop.joinable()) {
      loop = std::thread([&] {
        reading.publish_state(2.5f);
        r.portal.instance.run_enabled_loop();
      });
    }
  };
  core::Snapshot snap{};
  CHECK(r.portal.read_snapshot(&snap));
  CHECK(loop.joinable());
  if (loop.joinable())
    loop.join();
  CHECK_EQ(samples, 1u);
  CHECK_EQ(snap.readings[0].number, 2.5f);
  CHECK_EQ(snap.seq, 1u);
  CHECK(!r.portal.instance.loop_enabled);

  reading.publish_state(3.0f);
  r.portal.instance.run_enabled_loop();
  CHECK_EQ(samples, 1u);
  CHECK_EQ(snap.readings[0].number, 2.5f);
}

namespace {
struct SnapshotPhases {
  std::mutex mutex;
  std::condition_variable changed;
  int phase{0};

  void advance(int next) {
    std::lock_guard<std::mutex> lock(mutex);
    phase = next;
    changed.notify_all();
  }

  void wait(int target) {
    std::unique_lock<std::mutex> lock(mutex);
    if (!changed.wait_for(lock, std::chrono::seconds(1), [&] { return phase >= target; })) {
      std::fprintf(stderr, "Snapshot handoff stalled at phase %d while waiting for %d\n", phase, target);
      std::abort();
    }
  }
};
}  // namespace

TEST(portal_snapshot_timeout_accepts_a_published_generation_before_its_signal) {
  Rig r;
  r.portal.instance.setup();
  SnapshotPhases phases;
  std::thread loop;
  portal_test_before_sample_give = [&] {
    phases.advance(1);
    phases.wait(2);
  };
  portal_test_drive_sample = [&] {
    loop = std::thread([&] { r.portal.instance.run_enabled_loop(); });
    phases.wait(1);
  };

  httpd_req_t get;
  r.portal.serve_state_(&get);
  phases.advance(2);
  loop.join();
  CHECK_EQ(get.status, std::string("200 OK"));
  CHECK(!get.response.empty());
}

TEST(portal_snapshot_handoff_ignores_late_signal_and_preserves_wake_during_disable) {
  struct Source {
    SnapshotPhases phases;
    int base{0};
    int pass{0};
  } source;
  const auto absent = +[](void *ctx) {
    auto &source = *static_cast<Source *>(ctx);
    if (source.pass == 0) {
      // The loop has captured the old generation but has yet to fill it.
      source.phases.advance(source.base + 2);
      source.phases.wait(source.base + 3);
    }
    return false;
  };
  Rig r("dev", absent, &source);
  sensor::Sensor reading;
  r.add_value("level", "Level", "V", 1, core::ReadingKind::READING_KIND_NUMBER, &reading);
  r.portal.instance.setup();
  portal_test_drive_sample = nullptr;
  portal_test_defer_sample_pass_actions = false;
  portal_test_before_disable = [&] {
    if (source.pass == 1) {
      // Inject the wake after Portal chose to disable, before ESPHome marks it disabled.
      source.phases.advance(source.base + 5);
      source.phases.wait(source.base + 6);
    }
  };

  constexpr int iterations = 300;
  std::thread loop([&] {
    for (int i = 0; i < iterations; ++i) {
      source.base = 6 * i;
      for (int pass = 0; pass < 3; ++pass) {
        source.pass = pass;
        if (pass < 2)
          source.phases.wait(source.base + (pass == 0 ? 1 : 4));
        reading.publish_state(static_cast<float>(pass));
        r.portal.instance.run_enabled_loop();
      }
    }
  });
  std::thread request([&] {
    core::Snapshot snap{};
    int base = 0;
    int waits = 0;
    portal_test_sample_wait_times_out = [&] {
      ++waits;
      if (waits == 1) {
        source.phases.advance(base + 1);
        source.phases.wait(base + 2);
        return true;
      }
      // Enter the next wait, re-enter after the old signal, then wake during disable.
      constexpr int WAIT_PHASES[] = {3, 4, 6};
      if (waits <= 4)
        source.phases.advance(base + WAIT_PHASES[waits - 2]);
      return false;
    };
    for (int i = 0; i < iterations; ++i) {
      base = 6 * i;
      waits = 0;
      CHECK(!r.portal.read_snapshot(&snap));
      const bool filled_after_late_signal = r.portal.read_snapshot(&snap);
      CHECK(filled_after_late_signal);
      if (filled_after_late_signal)
        CHECK_EQ(snap.readings[0].number, 1.0f);
      source.phases.wait(base + 5);
      const bool filled_after_disable = r.portal.read_snapshot(&snap);
      CHECK(filled_after_disable);
      if (filled_after_disable)
        CHECK_EQ(snap.readings[0].number, 2.0f);
      CHECK_EQ(waits, 4);
    }
  });
  request.join();
  loop.join();
}

TEST(portal_state_errors_apply_in_order_503_400_404) {
  Rig r;
  r.portal.instance.setup();
  r.portal.prime_sample();
  httpd_req_t both;
  both.query = "path=nope&after=abc";
  r.portal.serve_state_(&both);
  CHECK_EQ(both.status, std::string("400 Bad Request"));

  auto drive = portal_test_drive_sample;
  portal_test_drive_sample = nullptr;
  for (const auto &query : {std::string(r.portal.query_capacity(), 'x'), std::string("after=abc")}) {
    httpd_req_t req;
    req.query = query;
    r.portal.serve_state_(&req);
    CHECK_EQ(req.status, std::string("503 Service Unavailable"));
  }
  portal_test_drive_sample = drive;
}

TEST(portal_request_timeout_rejects_late_generation_and_recovers) {
  Rig r;
  sensor::Sensor reading;
  r.add_value("level", "Level", "V", 1, core::ReadingKind::READING_KIND_NUMBER, &reading);
  r.portal.instance.setup();
  auto drive = portal_test_drive_sample;
  portal_test_drive_sample = nullptr;
  httpd_req_t first;
  r.portal.serve_state_(&first);
  CHECK_EQ(first.status, std::string("503 Service Unavailable"));
  CHECK(first.response.empty());

  reading.publish_state(1.0f);
  r.portal.instance.run_enabled_loop();  // A late sample leaves a semaphore signal for the expired request.
  httpd_req_t second;
  r.portal.serve_state_(&second);
  CHECK_EQ(second.status, std::string("503 Service Unavailable"));
  CHECK(second.response.empty());

  reading.publish_state(2.5f);
  portal_test_drive_sample = drive;
  core::Snapshot snap{};
  CHECK(r.portal.read_snapshot(&snap));
  CHECK_EQ(snap.readings[0].number, 2.5f);
  CHECK_EQ(snap.seq, 1u);
}

TEST(portal_post_samples_current_limits_and_availability) {
  Rig r;
  number::Number number;
  r.add_action("level", "Level", core::Control::CONTROL_NUMBER, 1, &number);
  r.portal.instance.setup();
  r.portal.prime_sample();
  number.traits.max = 2.0f;
  auto response = post(r.portal, "/api/v1/actions/dev/level", R"({"value":2.5})");
  CHECK_EQ(response.req.status, std::string("422 Unprocessable Entity"));
  CHECK(response.req.response.find("\"code\":\"out_of_range\"") != std::string::npos);

  number.state = NAN;
  response = post(r.portal, "/api/v1/actions/dev/level", R"({"value":1.5})");
  CHECK_EQ(response.req.status, std::string("409 Conflict"));
  CHECK(response.req.response.find("\"code\":\"disabled\"") != std::string::npos);
  CHECK(!r.portal.pending());
  CHECK_EQ(number.perform_calls, 0u);
}

TEST(portal_sequence_changes_for_sampled_staleness_but_not_unseen_flips) {
  Rig r;
  sensor::Sensor reading;
  r.add_node("dev.timed", "device", "Timed", 1, 50, true);
  r.add_value("level", "Level", "V", 1, core::ReadingKind::READING_KIND_NUMBER, &reading);
  r.portal.instance.setup();
  reading.publish_state(2.5f);
  CHECK_EQ(sequence(r.portal), 1u);
  reading.publish_state(3.0f);
  r.portal.instance.run_enabled_loop();
  reading.publish_state(2.5f);
  portal_test_now_ms += 25;
  httpd_req_t unchanged;
  unchanged.query = "after=1";
  r.portal.serve_state_(&unchanged);
  CHECK_EQ(unchanged.status, std::string("204 No Content"));

  portal_test_now_ms += 26;
  CHECK_EQ(sequence(r.portal), 2u);
  CHECK(state(r.portal).find("\"state\":\"stale\"") != std::string::npos);
  CHECK_EQ(sequence(r.portal), 2u);
}

TEST(portal_sample_precedes_pending_action_in_the_same_pass) {
  Rig r;
  switch_::Switch sw;
  r.add_action("power", "Power", core::Control::CONTROL_SWITCH, 0, &sw);
  r.portal.instance.setup();
  portal_test_defer_sample_pass_actions = false;
  const auto queued = post(r.portal, "/api/v1/actions/dev/power", R"({"value":true})");
  CHECK_EQ(queued.req.status, std::string("202 Accepted"));
  CHECK_EQ(
      queued.req.response,
      std::string(
          R"({"seq":2,"node":"dev","key":"power","result":{"state":"running","why":{"code":"queued","detail":null,"since_ms":null,"evidence":{}},"age_ms":0,"value":true}})"));
  CHECK_EQ(sw.on_calls, 0u);

  httpd_req_t get;
  r.portal.serve_state_(&get);
  CHECK(get.response.find("\"state\":\"running\"") != std::string::npos);
  CHECK(get.response.find("\"seq\":2") != std::string::npos);
  CHECK_EQ(sw.on_calls, 1u);
  CHECK(!r.portal.instance.loop_enabled);
  CHECK_EQ(sequence(r.portal), 3u);
  CHECK(state(r.portal).find("\"state\":\"accepted\"") != std::string::npos);

  CHECK_EQ(post(r.portal, "/api/v1/actions/dev/power", R"({"value":false})").req.status, std::string("202 Accepted"));
  const auto busy = post(r.portal, "/api/v1/actions/dev/power", R"({"value":true})");
  CHECK_EQ(busy.req.status, std::string("409 Conflict"));
  CHECK_EQ(busy.req.response, std::string(R"({"error":"busy"})"));
  CHECK_EQ(sw.off_calls, 1u);
  CHECK_EQ(sw.on_calls, 1u);
  CHECK_EQ(sequence(r.portal), 5u);
  CHECK(!r.portal.instance.loop_enabled);
}

TEST(portal_refused_select_text_survives_compact_action_storage) {
  Rig r;
  select::Select select;
  select.traits.options = {"one", "two"};
  r.add_action("mode", "Mode", core::Control::CONTROL_SELECT, 0, &select);
  r.portal.instance.setup();
  CHECK_EQ(post(r.portal, "/api/v1/actions/dev/mode", R"({"value":"other"})").req.status,
           std::string("422 Unprocessable Entity"));
  CHECK(state(r.portal).find("\"value\":\"other\"") != std::string::npos);
  CHECK_EQ(post(r.portal, "/api/v1/actions/dev/mode", R"({"value":"two"})").req.status, std::string("202 Accepted"));
  r.portal.instance.run_enabled_loop();  // Action-only work leaves the previously published sample frozen.
  CHECK_EQ(select.requested, std::string("two"));
  CHECK(state(r.portal).find("\"value\":\"two\"") != std::string::npos);
}

TEST(portal_select_uses_flash_options_and_retains_runtime_options_after_replacement) {
  Rig r;
  select::Select static_options;
  select::Select runtime_options;
  static_options.traits.options = {"one", "two"};
  runtime_options.traits.options = {"old", "other"};
  portal_test_flash_options = static_options.traits.options.data();
  r.add_action("static", "Static", core::Control::CONTROL_SELECT, 0, &static_options);
  r.add_action("runtime", "Runtime", core::Control::CONTROL_SELECT, 0, &runtime_options);
  r.portal.instance.setup();
  CHECK_EQ(r.portal.action_sample(0).options, static_options.traits.options.data());
  CHECK(r.portal.action_sample(1).options != runtime_options.traits.options.data());

  // ESPHome's runtime set_options() may release the old pointer table.
  runtime_options.traits.options = std::vector<const char *>{"new"};
  const auto json = state(r.portal);
  CHECK(json.find(R"("value":"new","options":["old","other"])") != std::string::npos);
  CHECK_EQ(post(r.portal, "/api/v1/actions/dev/runtime", R"({"value":"other"})").req.status,
           std::string("202 Accepted"));
  r.portal.instance.loop();
  CHECK_EQ(runtime_options.requested, std::string("other"));
}

TEST(portal_s4_declared_controls_dispatch_once_on_loop) {
  Rig r;
  switch_::Switch sw;
  button::Button button;
  select::Select select;
  number::Number number;
  select.traits.options = {"one", "two"};
  r.add_action("power", "Power", core::Control::CONTROL_SWITCH, 0, &sw);
  r.add_action("push", "Push", core::Control::CONTROL_BUTTON, 0, &button);
  r.add_action("mode", "Mode", core::Control::CONTROL_SELECT, 0, &select);
  r.add_action("voltage", "Voltage", core::Control::CONTROL_NUMBER, 2, &number);
  r.portal.instance.setup();
  CHECK(r.base.handler != nullptr);
  r.portal.prime_sample();
  const auto loop_thread = std::this_thread::get_id();
  unsigned probes = 0;
  const auto outside_mutex = [&] {
    CHECK_EQ(std::this_thread::get_id(), loop_thread);
    // Probe from another thread: try_lock on a mutex the caller may own is undefined.
    bool unlocked = false;
    std::thread probe([&] {
      unlocked = portal_test_mutex.try_lock();
      if (unlocked)
        portal_test_mutex.unlock();
    });
    probe.join();
    CHECK(unlocked);  // Entity methods must run outside the portal mutex.
    probes++;
  };
  sw.on_call = outside_mutex;
  button.on_call = outside_mutex;
  select.on_call = outside_mutex;
  number.on_call = outside_mutex;
  auto request = [&](const char *uri, const char *body) {
    std::thread http([&] {
      auto response = post(r.portal, uri, body);
      CHECK_EQ(response.req.status, std::string("202 Accepted"));
    });
    http.join();
  };
  request("/api/v1/actions/dev/power", R"({"value":true})");
  CHECK(!sw.state);
  CHECK_EQ(sw.on_calls + sw.off_calls, 0u);
  check_result(r.portal.action_sample(), core::ActionState::ACTION_STATE_RUNNING, core::ActionCode::ACTION_CODE_QUEUED);
  r.portal.instance.loop();
  CHECK(sw.state);
  CHECK_EQ(sw.on_calls, 1u);
  CHECK_EQ(sw.off_calls, 0u);
  CHECK_EQ(button.presses + select.make_calls + number.make_calls, 0u);
  check_result(r.portal.action_sample(), core::ActionState::ACTION_STATE_ACCEPTED,
               core::ActionCode::ACTION_CODE_APPLIED);
  CHECK(r.portal.action_sample().result.value.boolean);
  request("/api/v1/actions/dev/power", R"({"value":false})");
  CHECK(sw.state);
  r.portal.instance.loop();
  CHECK(!sw.state);
  CHECK_EQ(sw.on_calls, 1u);
  CHECK_EQ(sw.off_calls, 1u);
  CHECK(!r.portal.action_sample().result.value.boolean);
  request("/api/v1/actions/dev/push", "{}");
  CHECK_EQ(button.presses, 0u);
  r.portal.instance.loop();
  CHECK_EQ(button.presses, 1u);
  request("/api/v1/actions/dev/mode", R"({"value":"two"})");
  CHECK_EQ(select.make_calls, 0u);
  r.portal.instance.loop();
  CHECK_EQ(select.make_calls, 1u);
  CHECK_EQ(select.set_calls, 1u);
  CHECK_EQ(select.perform_calls, 1u);
  CHECK_EQ(select.requested, std::string("two"));
  CHECK_EQ(std::string(r.portal.action_sample(2).result.value.text), std::string("two"));
  request("/api/v1/actions/dev/voltage", R"({"value":2.5})");
  CHECK_EQ(number.make_calls, 0u);
  r.portal.instance.loop();
  CHECK_EQ(number.make_calls, 1u);
  CHECK_EQ(number.set_calls, 1u);
  CHECK_EQ(number.perform_calls, 1u);
  CHECK_EQ(number.requested, 2.5f);
  CHECK_EQ(r.portal.action_sample(3).result.value.number, 2.5f);
  for (size_t i = 0; i < 4; i++) {
    check_result(r.portal.action_sample(i), core::ActionState::ACTION_STATE_ACCEPTED,
                 core::ActionCode::ACTION_CODE_APPLIED);
    CHECK(!r.portal.pending(i));
  }
  CHECK_EQ(probes, 5u);  // switch on, switch off, button, select, number
  r.portal.instance.loop();
  CHECK_EQ(sw.on_calls + sw.off_calls, 2u);
  CHECK_EQ(button.presses, 1u);
  CHECK_EQ(select.perform_calls, 1u);
  CHECK_EQ(number.perform_calls, 1u);
}

TEST(portal_s4_busy_preserves_first_command_and_calls_once) {
  Rig r;
  switch_::Switch sw;
  r.add_action("power", "Power", core::Control::CONTROL_SWITCH, 0, &sw);
  r.portal.instance.setup();
  r.portal.prime_sample();
  CHECK_EQ(post(r.portal, "/api/v1/actions/dev/power", R"({"value":true})").req.status, std::string("202 Accepted"));
  const auto before = state(r.portal);
  const auto busy = post(r.portal, "/api/v1/actions/dev/power", R"({"value":false})");
  CHECK_EQ(busy.req.status, std::string("409 Conflict"));
  CHECK_EQ(busy.req.response, std::string(R"({"error":"busy"})"));
  CHECK_EQ(state(r.portal), before);
  CHECK_EQ(sw.on_calls + sw.off_calls, 0u);
  r.portal.instance.loop();
  r.portal.instance.loop();
  CHECK_EQ(sw.on_calls, 1u);
  CHECK_EQ(sw.off_calls, 0u);
  check_result(r.portal.action_sample(), core::ActionState::ACTION_STATE_ACCEPTED,
               core::ActionCode::ACTION_CODE_APPLIED);
}

TEST(portal_s4_contended_loop_defers_pending_command_as_is) {
  // Former D9, kept and documented in docs/portal-spec.md §6.2 Execution (#189); do not delete
  Rig r;
  switch_::Switch sw;
  r.add_action("power", "Power", core::Control::CONTROL_SWITCH, 0, &sw);
  r.portal.instance.setup();
  r.portal.prime_sample();
  CHECK_EQ(post(r.portal, "/api/v1/actions/dev/power", R"({"value":true})").req.status, std::string("202 Accepted"));
  const auto before = state(r.portal);
  {
    HeldMutex lock;
    r.portal.instance.loop();
    CHECK_EQ(sw.on_calls, 0u);
    CHECK(r.portal.pending());
    check_result(r.portal.action_sample(), core::ActionState::ACTION_STATE_RUNNING,
                 core::ActionCode::ACTION_CODE_QUEUED);
  }
  CHECK_EQ(state(r.portal), before);
  r.portal.instance.loop();
  CHECK_EQ(sw.on_calls, 1u);
  check_result(r.portal.action_sample(), core::ActionState::ACTION_STATE_ACCEPTED,
               core::ActionCode::ACTION_CODE_APPLIED);
}

TEST(portal_s4_action_route_requires_digest) {
  Rig r;
  switch_::Switch sw;
  r.portal.instance.set_auth("demo", "demo-pass");
  r.add_action("power", "Power", core::Control::CONTROL_SWITCH, 0, &sw);
  r.portal.instance.setup();
  r.portal.prime_sample();
  const auto before = state(r.portal);
  std::string previous;
  for (int attempt = 0; attempt < 2; attempt++) {
    const auto response = post(r.portal, "/api/v1/actions/dev/power", R"({"value":true})", false);
    CHECK_EQ(response.req.status, std::string("401 Unauthorized"));
    CHECK(response.req.response.empty());
    CHECK_EQ(response.authentication_calls, 0u);
    const auto challenge = header(response.req, "WWW-Authenticate");
    const std::string prefix = R"(Digest realm="Login Required", qop="auth", nonce=")";
    CHECK_EQ(challenge.substr(0, prefix.size()), prefix);
    CHECK_EQ(challenge.size(), prefix.size() + 32 + 11 + 32 + 1);
    CHECK_EQ(challenge.substr(prefix.size() + 32, 11), std::string(R"(", opaque=")"));
    CHECK_EQ(challenge.back(), '"');
    CHECK(challenge != previous);  // a fresh challenge per refusal
    previous = challenge;
    CHECK_EQ(state(r.portal), before);
    CHECK(!r.portal.pending());
    r.portal.instance.loop();
    CHECK_EQ(sw.on_calls, 0u);
  }
  const auto allowed = post(r.portal, "/api/v1/actions/dev/power", R"({"value":true})");
  CHECK_EQ(allowed.req.status, std::string("202 Accepted"));
  CHECK_EQ(allowed.authentication_calls, 1u);
  CHECK_EQ(allowed.username, std::string("demo"));
  CHECK_EQ(allowed.password, std::string("demo-pass"));
  r.portal.instance.loop();
  CHECK_EQ(sw.on_calls, 1u);
  // GET remains open even when the authentication boundary would refuse it.
  AsyncWebServerRequest get;
  get.authenticated = false;
  r.portal.instance.handleRequest(&get);
  CHECK_EQ(get.req.status, std::string("200 OK"));
  CHECK_EQ(get.authentication_calls, 0u);
}

TEST(portal_s4_auth_precedes_unknown_route_as_is) {
  // Former D7, kept and documented in docs/portal-spec.md §6.2 order (#189); do not delete
  Rig r;
  switch_::Switch sw;
  r.portal.instance.set_auth("demo", "demo-pass");
  r.add_action("power", "Power", core::Control::CONTROL_SWITCH, 0, &sw);
  r.portal.instance.setup();
  r.portal.prime_sample();
  const auto before = state(r.portal);
  for (const auto *uri : {"/api/v1/actions/nope/power", "/api/v1/actions/dev/nope"}) {
    const auto response = post(r.portal, uri, R"({"value":true})", false);
    CHECK_EQ(response.req.status, std::string("401 Unauthorized"));  // not 404
    CHECK(response.req.response.empty());
    CHECK_EQ(response.authentication_calls, 0u);
    CHECK_EQ(state(r.portal), before);
  }
}

TEST(portal_s4_digest_replay_is_refused) {
  // #187 D14: inverted as-is pin, including a changed body and a different action route.
  Rig r;
  switch_::Switch sw;
  button::Button button;
  r.add_action("power", "Power", core::Control::CONTROL_SWITCH, 0, &sw);
  r.add_action("push", "Push", core::Control::CONTROL_BUTTON, 0, &button);
  r.portal.instance.setup();
  r.portal.prime_sample();
  const auto captured = r.portal.digest("/api/v1/actions/dev/power");
  CHECK_EQ(post(r.portal, "/api/v1/actions/dev/power", R"({"value":true})", true, &captured).req.status,
           std::string("202 Accepted"));
  r.portal.instance.loop();
  const auto before = state(r.portal);
  for (const char *uri : {"/api/v1/actions/dev/power", "/api/v1/actions/dev/push"}) {
    const auto response = post(r.portal, uri, R"({"value":false})", true, &captured);
    CHECK_EQ(response.req.status, std::string("401 Unauthorized"));
    // Same route: the reused count is refused, the hash is checked only to mark the challenge stale.
    // Other route: the echoed uri no longer matches, so ESPHome's hash check is never reached.
    const bool same_route = std::strcmp(uri, "/api/v1/actions/dev/power") == 0;
    CHECK_EQ(response.authentication_calls, same_route ? 1u : 0u);
    CHECK_EQ(is_stale(response), same_route);
    CHECK_EQ(state(r.portal), before);
    CHECK(!r.portal.pending());
    r.portal.instance.loop();
  }
  CHECK_EQ(sw.on_calls, 1u);
  CHECK_EQ(sw.off_calls, 0u);
  CHECK_EQ(button.presses, 0u);
}

TEST(portal_digest_mismatched_uri_is_refused_before_authentication) {
  Rig r;
  button::Button button;
  r.add_action("push", "Push", core::Control::CONTROL_BUTTON, 0, &button);
  r.portal.instance.setup();
  r.portal.prime_sample();
  const auto before = state(r.portal);
  const auto captured = r.portal.digest("/api/v1/actions/dev/other");
  const auto response = post(r.portal, "/api/v1/actions/dev/push", "{}", true, &captured);
  CHECK_EQ(response.req.status, std::string("401 Unauthorized"));
  CHECK_EQ(response.authentication_calls, 0u);
  CHECK_EQ(state(r.portal), before);
  r.portal.instance.loop();
  CHECK_EQ(button.presses, 0u);
}

TEST(portal_digest_nonce_count_must_increase_and_failed_auth_does_not_consume_it) {
  Rig r;
  button::Button button;
  r.add_action("push", "Push", core::Control::CONTROL_BUTTON, 0, &button);
  r.portal.instance.setup();
  r.portal.prime_sample();
  auto captured = r.portal.digest("/api/v1/actions/dev/push");
  CHECK_EQ(post(r.portal, "/api/v1/actions/dev/push", "{}", false, &captured).req.status,
           std::string("401 Unauthorized"));
  CHECK_EQ(post(r.portal, "/api/v1/actions/dev/push", "{}", true, &captured).req.status, std::string("202 Accepted"));
  r.portal.instance.loop();
  CHECK_EQ(post(r.portal, "/api/v1/actions/dev/push", "{}", true, &captured).req.status,
           std::string("401 Unauthorized"));
  captured.replace(captured.find("nc=00000001"), 11, "nc=00000002");
  CHECK_EQ(post(r.portal, "/api/v1/actions/dev/push", "{}", true, &captured).req.status, std::string("202 Accepted"));
  r.portal.instance.loop();
  CHECK_EQ(button.presses, 2u);
}

TEST(portal_digest_unknown_expired_and_evicted_nonces_are_refused) {
  for (int scenario = 0; scenario < 4; scenario++) {
    Rig r;
    button::Button button;
    r.add_action("push", "Push", core::Control::CONTROL_BUTTON, 0, &button);
    r.portal.instance.setup();
    r.portal.prime_sample();
    auto captured = r.portal.digest("/api/v1/actions/dev/push");
    if (scenario == 0)
      captured.replace(captured.find("nonce=\"") + 7, 32, 32, 'f');
    else if (scenario == 1)
      portal_test_now_ms += 300000;
    else if (scenario == 2)
      for (int i = 0; i < 8; i++)
        r.portal.digest("/api/v1/actions/dev/push");
    else
      portal_test_now_ms += uint64_t{1} << 32;  // an old nonce must not revive at millis() rollover
    const auto before = state(r.portal);
    CHECK_EQ(post(r.portal, "/api/v1/actions/dev/push", "{}", true, &captured).req.status,
             std::string("401 Unauthorized"));
    CHECK_EQ(state(r.portal), before);
    r.portal.instance.loop();
    CHECK_EQ(button.presses, 0u);
  }
}

TEST(portal_digest_malformed_or_ambiguous_replay_fields_are_refused) {
  Rig rig;
  button::Button push;
  rig.add_action("push", "Push", core::Control::CONTROL_BUTTON, 0, &push);
  rig.portal.instance.setup();
  const char *uri = "/api/v1/actions/dev/push";
  const std::string wrong_scheme = "Basic demo";
  CHECK_EQ(post(rig.portal, uri, "{}", true, &wrong_scheme).req.status, std::string("401 Unauthorized"));
  auto hex = rig.portal.digest(uri, "000000aB");
  CHECK_EQ(post(rig.portal, uri, "{}", true, &hex).req.status, std::string("202 Accepted"));
  rig.portal.instance.loop();
  hex.replace(hex.find("000000aB"), 8, "000000Ab");
  CHECK_EQ(post(rig.portal, uri, "{}", true, &hex).req.status, std::string("401 Unauthorized"));
  rig.portal.instance.loop();
  CHECK_EQ(push.presses, 1u);
  for (const char *suffix : {", nc=00000002", ", nonce=\"other\"", ", uri=\"/other\"", ", qop=auth", ", bad ",
                             ", x=\"open", ", x=a\\b", " ,", ", qop=other"}) {
    Rig r;
    button::Button button;
    r.add_action("push", "Push", core::Control::CONTROL_BUTTON, 0, &button);
    r.portal.instance.setup();
    auto captured = r.portal.digest("/api/v1/actions/dev/push") + suffix;
    CHECK_EQ(post(r.portal, "/api/v1/actions/dev/push", "{}", true, &captured).req.status,
             std::string("401 Unauthorized"));
  }
  for (const char *nc : {"00000000", "1", "0000000g", "100000000"}) {
    Rig r;
    button::Button button;
    r.add_action("push", "Push", core::Control::CONTROL_BUTTON, 0, &button);
    r.portal.instance.setup();
    const auto captured = r.portal.digest("/api/v1/actions/dev/push", nc);
    CHECK_EQ(post(r.portal, "/api/v1/actions/dev/push", "{}", true, &captured).req.status,
             std::string("401 Unauthorized"));
  }
}

// #187 review B1: RFC 7616 §3.3. A refused nonce with a valid digest gets stale=TRUE, so the
// browser retries with the fresh nonce instead of dropping the user's cached credentials.
TEST(portal_digest_refused_nonce_with_valid_credentials_is_marked_stale) {
  for (int scenario = 0; scenario < 3; scenario++) {
    for (const bool valid : {true, false}) {
      Rig r;
      button::Button button;
      r.add_action("push", "Push", core::Control::CONTROL_BUTTON, 0, &button);
      r.portal.instance.setup();
      r.portal.prime_sample();
      auto captured = r.portal.digest("/api/v1/actions/dev/push");
      const char *reason = "nonce unknown, expired or evicted";
      if (scenario == 0) {
        portal_test_now_ms += 300000;  // expired
      } else if (scenario == 1) {
        captured.replace(captured.find("nonce=\"") + 7, 32, 32, 'f');  // unknown, e.g. after reboot
      } else {
        CHECK_EQ(post(r.portal, "/api/v1/actions/dev/push", "{}", true, &captured).req.status,
                 std::string("202 Accepted"));
        r.portal.instance.loop();
        reason = "nonce count not increasing";
      }
      const auto response = post(r.portal, "/api/v1/actions/dev/push", "{}", valid, &captured);
      CHECK_EQ(response.req.status, std::string("401 Unauthorized"));
      CHECK_EQ(response.authentication_calls, 1u);
      CHECK_EQ(is_stale(response), valid);
      CHECK(last_debug_has(reason));
      r.portal.instance.loop();
      CHECK_EQ(button.presses, scenario == 2 ? 1u : 0u);
      // The stale challenge is an ordinary fresh challenge: answering it is accepted.
      const auto fresh = header(response.req, "WWW-Authenticate");
      const auto retry = "Digest username=\"demo\", realm=\"Login Required\", nonce=\"" +
                         fresh.substr(fresh.find("nonce=\"") + 7, 32) +
                         "\", uri=\"/api/v1/actions/dev/push\", qop=auth, nc=00000001, cnonce=\"c\", "
                         "response=\"00000000000000000000000000000000\"";
      CHECK_EQ(post(r.portal, "/api/v1/actions/dev/push", "{}", true, &retry).req.status, std::string("202 Accepted"));
    }
  }
}

TEST(portal_action_rejects_oversized_headers) {
  Rig r;
  select::Select select;
  select.traits.options = {"run"};
  r.add_action("mode", "Mode", core::Control::CONTROL_SELECT, 0, &select);
  r.portal.instance.setup();
  r.portal.prime_sample();
  const char *uri = "/api/v1/actions/dev/mode";
  const std::string oversized(4096, 'x');
  const auto response = post(r.portal, uri, "{}", true, &oversized);
  CHECK_EQ(response.req.status, std::string("401 Unauthorized"));
  CHECK_EQ(response.authentication_calls, 0u);
  CHECK(last_debug_has("Authorization header too large or unreadable"));

  AsyncWebServerRequest request;
  request.req.method = HTTP_POST;
  request.req.uri = uri;
  request.form = true;
  request.form_value = "run";
  request.content_type = "application/x-www-form-urlencoded; charset=" + oversized;
  r.portal.login(request);
  r.portal.instance.handleRequest(&request);
  CHECK_EQ(request.req.status, std::string("400 Bad Request"));
  CHECK(!r.portal.pending());
}

// #187 review B2: each refusal of a request carrying Authorization names its reason at DEBUG;
// malformed and uri-mismatched headers never reach the hash check and are never stale.
TEST(portal_digest_refusals_log_their_reason) {
  Rig r;
  button::Button button;
  r.add_action("push", "Push", core::Control::CONTROL_BUTTON, 0, &button);
  r.portal.instance.setup();
  r.portal.prime_sample();
  const auto bare = post(r.portal, "/api/v1/actions/dev/push", "{}", false);
  CHECK_EQ(bare.req.status, std::string("401 Unauthorized"));
  CHECK(portal_test_debug_logs.empty());  // the header-less first handshake leg stays silent
  const std::string malformed = "Digest nonce=\"x\"";
  auto response = post(r.portal, "/api/v1/actions/dev/push", "{}", true, &malformed);
  CHECK_EQ(response.authentication_calls, 0u);
  CHECK(!is_stale(response));
  CHECK(last_debug_has("not a well-formed Digest"));
  const auto other = r.portal.digest("/api/v1/actions/dev/other");
  response = post(r.portal, "/api/v1/actions/dev/push", "{}", true, &other);
  CHECK_EQ(response.authentication_calls, 0u);
  CHECK(!is_stale(response));
  CHECK(last_debug_has("uri differs from the request target"));
  const auto wrong = r.portal.digest("/api/v1/actions/dev/push");
  response = post(r.portal, "/api/v1/actions/dev/push", "{}", false, &wrong);
  CHECK_EQ(response.authentication_calls, 1u);
  CHECK(!is_stale(response));
  CHECK(last_debug_has("credentials do not match"));
  CHECK_EQ(portal_test_debug_logs.size(), 3u);  // one line per refusal
  r.portal.instance.loop();
  CHECK_EQ(button.presses, 0u);
}

// #187 review B1: unauthenticated challenges rotate among unused slots; a nonce that already
// granted an action survives them and is evicted only once all eight slots are in use.
TEST(portal_digest_new_challenges_prefer_expired_and_unused_slots) {
  Rig r;
  button::Button button;
  r.add_action("push", "Push", core::Control::CONTROL_BUTTON, 0, &button);
  r.portal.instance.setup();
  r.portal.prime_sample();
  auto in_use = r.portal.digest("/api/v1/actions/dev/push");
  CHECK_EQ(post(r.portal, "/api/v1/actions/dev/push", "{}", true, &in_use).req.status, std::string("202 Accepted"));
  r.portal.instance.loop();
  for (int i = 0; i < 40; i++)
    CHECK_EQ(post(r.portal, "/api/v1/actions/dev/push", "{}", false).req.status, std::string("401 Unauthorized"));
  in_use.replace(in_use.find("nc=00000001"), 11, "nc=00000002");
  CHECK_EQ(post(r.portal, "/api/v1/actions/dev/push", "{}", true, &in_use).req.status, std::string("202 Accepted"));
  r.portal.instance.loop();

  // An expired slot is taken before the oldest live unused one.
  {
    Rig e;
    e.add_action("push", "Push", core::Control::CONTROL_BUTTON, 0, &button);
    e.portal.instance.setup();
    e.portal.prime_sample();
    e.portal.digest("/api/v1/actions/dev/push");  // A, will expire
    portal_test_now_ms += 200000;
    const auto oldest_live = e.portal.digest("/api/v1/actions/dev/push");  // B, oldest live unused
    for (int i = 0; i < 6; i++)
      e.portal.digest("/api/v1/actions/dev/push");
    portal_test_now_ms += 100000;                 // A expired, B..H live
    e.portal.digest("/api/v1/actions/dev/push");  // replaces A
    CHECK_EQ(post(e.portal, "/api/v1/actions/dev/push", "{}", true, &oldest_live).req.status,
             std::string("202 Accepted"));
    e.portal.instance.loop();
  }

  // All eight in use: the oldest in use is the one replaced, still bounded.
  {
    Rig f;
    f.add_action("push", "Push", core::Control::CONTROL_BUTTON, 0, &button);
    f.portal.instance.setup();
    f.portal.prime_sample();
    std::vector<std::string> sessions;
    for (int i = 0; i < 8; i++) {
      sessions.push_back(f.portal.digest("/api/v1/actions/dev/push"));
      CHECK_EQ(post(f.portal, "/api/v1/actions/dev/push", "{}", true, &sessions.back()).req.status,
               std::string("202 Accepted"));
      f.portal.instance.loop();
    }
    f.portal.digest("/api/v1/actions/dev/push");
    for (size_t i = 0; i < sessions.size(); i++) {
      sessions[i].replace(sessions[i].find("nc=00000001"), 11, "nc=00000002");
      CHECK_EQ(post(f.portal, "/api/v1/actions/dev/push", "{}", true, &sessions[i]).req.status,
               std::string(i == 0 ? "401 Unauthorized" : "202 Accepted"));
      f.portal.instance.loop();
    }
  }
  CHECK_EQ(button.presses, 2u + 1u + 8u + 7u);
}

// #187 review B4: the echoed uri binds the query string too, byte for byte, as httpd's req->uri.
TEST(portal_digest_uri_binds_the_query_string) {
  Rig r;
  button::Button button;
  r.add_action("push", "Push", core::Control::CONTROL_BUTTON, 0, &button);
  r.portal.instance.setup();
  r.portal.prime_sample();
  const auto path_only = r.portal.digest("/api/v1/actions/dev/push");
  auto response = post(r.portal, "/api/v1/actions/dev/push?x=1", "{}", true, &path_only);
  CHECK_EQ(response.req.status, std::string("401 Unauthorized"));
  CHECK_EQ(response.authentication_calls, 0u);
  r.portal.instance.loop();
  CHECK_EQ(button.presses, 0u);
  const auto with_query = r.portal.digest("/api/v1/actions/dev/push?x=1");
  CHECK_EQ(post(r.portal, "/api/v1/actions/dev/push?x=1", "{}", true, &with_query).req.status,
           std::string("202 Accepted"));
  r.portal.instance.loop();
  CHECK_EQ(button.presses, 1u);
  // A quoted qop="auth" carries the same bytes to upstream's digest_param() and is accepted.
  auto quoted = r.portal.digest("/api/v1/actions/dev/push");
  quoted.replace(quoted.find("qop=auth"), 8, "qop=\"auth\"");
  CHECK_EQ(post(r.portal, "/api/v1/actions/dev/push", "{}", true, &quoted).req.status, std::string("202 Accepted"));
  r.portal.instance.loop();
  CHECK_EQ(button.presses, 2u);
}

TEST(portal_s4_button_refuses_nonempty_objects_and_forms) {
  // #188 D13: inverted as-is pin; an off value or an unrelated key must never press.
  Rig r;
  button::Button button;
  r.add_action("push", "Push", core::Control::CONTROL_BUTTON, 0, &button);
  r.portal.instance.setup();
  r.portal.prime_sample();
  for (const char *body : {R"({"value":false})", R"({"x":1})", R"({"value":null})", R"({"x":{}})"}) {
    const auto response = post(r.portal, "/api/v1/actions/dev/push", body);
    CHECK_EQ(response.req.status, std::string("400 Bad Request"));
    r.portal.instance.loop();
    CHECK_EQ(button.presses, 0u);
    check_result(r.portal.action_sample(), core::ActionState::ACTION_STATE_REFUSED,
                 core::ActionCode::ACTION_CODE_INVALID_BODY);
  }
  for (const char *body : {"value=off", "x=1"}) {
    AsyncWebServerRequest form;
    form.req.method = HTTP_POST;
    form.req.uri = "/api/v1/actions/dev/push";
    form.form = true;
    form.form_has_value = body[0] == 'v';
    form.form_value = form.form_has_value ? "off" : "";
    form.content_length = std::strlen(body);
    r.portal.login(form);
    r.portal.instance.handleRequest(&form);
    CHECK_EQ(form.req.status, std::string("400 Bad Request"));
    CHECK(form.req.response.find("invalid_body") != std::string::npos);
    r.portal.instance.loop();
    CHECK_EQ(button.presses, 0u);
  }
  // The documented button bodies still queue exactly one press each.
  for (const char *body : {"", "{}", "  { } \n"}) {
    CHECK_EQ(post(r.portal, "/api/v1/actions/dev/push", body).req.status, std::string("202 Accepted"));
    r.portal.instance.loop();
  }
  CHECK_EQ(button.presses, 3u);
}

TEST(portal_s4_disable_while_pending_overwrites_running_as_is) {
  // Former D9, kept and documented in docs/portal-spec.md §6.2 Execution (#189); do not delete
  Rig r;
  number::Number number;
  r.add_action("voltage", "Voltage", core::Control::CONTROL_NUMBER, 2, &number);
  r.portal.instance.setup();
  r.portal.prime_sample();
  CHECK_EQ(post(r.portal, "/api/v1/actions/dev/voltage", R"({"value":2.5})").req.status, std::string("202 Accepted"));
  // The next sample sees the state loss while the command is still queued.
  number.state = NAN;
  r.portal.prime_sample();
  const auto refused = post(r.portal, "/api/v1/actions/dev/voltage", R"({"value":3})");
  CHECK_EQ(refused.req.status, std::string("409 Conflict"));
  check_result(r.portal.action_sample(), core::ActionState::ACTION_STATE_REFUSED,
               core::ActionCode::ACTION_CODE_DISABLED);
  CHECK(r.portal.pending());  // the queued call survives the recorded refusal
  r.portal.instance.loop();
  CHECK_EQ(number.perform_calls, 1u);
  CHECK_EQ(number.requested, 2.5f);
  check_result(r.portal.action_sample(), core::ActionState::ACTION_STATE_ACCEPTED,
               core::ActionCode::ACTION_CODE_APPLIED);
}

TEST(portal_s4_actions_without_auth_are_refused) {
  // #188 D10: inverted as-is pin; missing authentication must fail closed.
  Rig r;
  r.portal.clear_auth();
  switch_::Switch sw;
  r.add_action("power", "Power", core::Control::CONTROL_SWITCH, 0, &sw);
  r.portal.instance.setup();
  r.portal.prime_sample();
  const auto response = post(r.portal, "/api/v1/actions/dev/power", R"({"value":true})", false);
  CHECK_EQ(response.req.status, std::string("401 Unauthorized"));
  CHECK_EQ(response.authentication_calls, 0u);
  r.portal.instance.loop();
  CHECK_EQ(sw.on_calls, 0u);
}

TEST(portal_s4_unknown_actions_leave_tree_and_sequence_unchanged) {
  Rig r;
  switch_::Switch sw;
  r.portal.instance.set_auth("demo", "demo-pass");
  r.add_action("power", "Power", core::Control::CONTROL_SWITCH, 0, &sw);
  r.portal.instance.setup();
  r.portal.prime_sample();
  const auto before = state(r.portal);
  for (const auto *uri : {"/api/v1/actions/nope/power", "/api/v1/actions/dev/nope"}) {
    const auto response = post(r.portal, uri, R"({"value":true})");
    CHECK_EQ(response.req.status, std::string("404 Not Found"));
    CHECK(response.req.response.empty());
    CHECK_EQ(state(r.portal), before);
    CHECK(!r.portal.pending());
    r.portal.instance.loop();
    CHECK_EQ(sw.on_calls, 0u);
  }
}

TEST(portal_s4_mutex_timeout_records_nothing) {
  Rig r;
  switch_::Switch sw;
  r.add_action("power", "Power", core::Control::CONTROL_SWITCH, 0, &sw);
  r.portal.instance.setup();
  r.portal.prime_sample();
  const auto before = state(r.portal);
  std::unique_ptr<HeldMutex> post_lock;
  portal_test_after_sample = [&] { post_lock = std::make_unique<HeldMutex>(); };
  const auto response = post(r.portal, "/api/v1/actions/dev/power", R"({"value":true})");
  CHECK_EQ(response.req.status, std::string("503 Service Unavailable"));
  CHECK(response.req.response.empty());
  CHECK_EQ(portal_test_lock_timeouts.back(), 200u);
  CHECK(!r.portal.pending());
  portal_test_after_sample = nullptr;
  httpd_req_t get;
  r.portal.serve_state_(&get);
  CHECK_EQ(get.status, std::string("503 Service Unavailable"));
  CHECK(get.response.empty());
  post_lock.reset();
  CHECK_EQ(state(r.portal), before);
  r.portal.instance.loop();
  CHECK_EQ(sw.on_calls, 0u);
}

TEST(portal_s4_post_response_matches_next_snapshot) {
  Rig r;
  switch_::Switch sw;
  r.add_action("power", "Power", core::Control::CONTROL_SWITCH, 0, &sw);
  r.portal.instance.setup();
  r.portal.prime_sample();
  const auto initial = sequence(r.portal);
  for (const bool valid : {false, true}) {
    portal_test_now_ms = 1000;
    const auto response = post(r.portal, "/api/v1/actions/dev/power", valid ? R"({"value":true})" : R"({"value":3})");
    portal_test_now_ms = 1250;  // the snapshot ages the stored result; the POST response does not
    CHECK_EQ(response.req.status, std::string(valid ? "202 Accepted" : "400 Bad Request"));
    CHECK_EQ(response.req.type, std::string("application/json"));
    CHECK_EQ(header(response.req, "Cache-Control"), std::string("no-store"));
    const auto seq = sequence(r.portal);
    CHECK_EQ(seq, initial + (valid ? 2 : 1));
    const std::string head =
        valid
            ? R"({"state":"running","why":{"code":"queued","detail":null,"since_ms":null,"evidence":{}},"age_ms":)"
            : R"({"state":"refused","why":{"code":"wrong_type","detail":null,"since_ms":null,"evidence":{}},"age_ms":)";
    const std::string tail = valid ? R"(,"value":true})" : R"(,"value":3})";
    CHECK_EQ(response.req.response,
             "{\"seq\":" + std::to_string(seq) + R"(,"node":"dev","key":"power","result":)" + head + "0" + tail + "}");
    CHECK(state(r.portal).find(head + "250" + tail) != std::string::npos);
  }
  r.portal.instance.loop();
  check_result(r.portal.action_sample(), core::ActionState::ACTION_STATE_ACCEPTED,
               core::ActionCode::ACTION_CODE_APPLIED);
  CHECK(r.portal.action_sample().result.value.boolean);
}

TEST(portal_s4_entity_ignored_call_still_reports_applied_as_is) {
  // Former D8, kept and documented in docs/portal-spec.md §5.5 (#189); do not delete
  Rig r;
  number::Number number;  // Boundary deliberately records calls without publishing a state.
  r.add_action("voltage", "Voltage", core::Control::CONTROL_NUMBER, 2, &number);
  r.portal.instance.setup();
  r.portal.prime_sample();
  CHECK_EQ(post(r.portal, "/api/v1/actions/dev/voltage", R"({"value":2.5})").req.status, std::string("202 Accepted"));
  r.portal.instance.loop();
  CHECK_EQ(number.perform_calls, 1u);
  CHECK_EQ(number.state, 1.0f);
  check_result(r.portal.action_sample(), core::ActionState::ACTION_STATE_ACCEPTED,
               core::ActionCode::ACTION_CODE_APPLIED);
  CHECK_EQ(r.portal.action_sample().result.value.number, 2.5f);
}

TEST(portal_s4_frontend_headers_and_bytes) {
  Rig r;
  const uint8_t asset[] = {0x1f, 0x8b, 0, 0xff};
  r.portal.instance.set_web_asset(asset, sizeof(asset));
  r.portal.instance.setup();
  AsyncWebServerRequest request;
  request.req.uri = "/";
  r.portal.instance.handleRequest(&request);
  CHECK_EQ(request.req.status, std::string("200 OK"));
  CHECK_EQ(request.req.response, std::string(reinterpret_cast<const char *>(asset), sizeof(asset)));
  CHECK_EQ(request.req.type, std::string("text/html; charset=utf-8"));
  CHECK_EQ(header(request.req, "Content-Encoding"), std::string("gzip"));
  CHECK_EQ(header(request.req, "Cache-Control"), std::string("no-store"));
  CHECK_EQ(header(request.req, "X-Content-Type-Options"), std::string("nosniff"));
  CHECK_EQ(
      header(request.req, "Content-Security-Policy"),
      std::string("default-src 'self'; style-src 'unsafe-inline'; script-src 'unsafe-inline'; connect-src 'self'"));
}

TEST(portal_s4_state_query_errors_and_path_precedence) {
  Rig r;
  r.portal.instance.setup();
  r.portal.prime_sample();
  for (const auto &query :
       {std::string("x=1"), std::string("after=abc"), std::string("after=-1"), std::string("after=4294967296")}) {
    httpd_req_t req;
    req.query = query;
    r.portal.serve_state_(&req);
    CHECK_EQ(req.status, std::string("400 Bad Request"));
    CHECK(req.response.empty());
  }
  // A valid query padded to the capacity is refused by the capacity check itself, before any copy;
  // one byte shorter it fits and is served.
  const std::string valid = "after=0&";
  for (const size_t length : {r.portal.query_capacity(), r.portal.query_capacity() - 1}) {
    const bool fits = length < r.portal.query_capacity();
    httpd_req_t req;
    req.query = valid + std::string(length - valid.size(), 'x');
    portal_test_query_copies = 0;
    r.portal.serve_state_(&req);
    CHECK_EQ(req.status, std::string(fits ? "200 OK" : "400 Bad Request"));
    CHECK_EQ(portal_test_query_copies, fits ? 1u : 0u);
  }
  httpd_req_t broken;
  broken.query = "after=0";
  broken.query_extractable = false;
  r.portal.serve_state_(&broken);
  CHECK_EQ(broken.status, std::string("400 Bad Request"));
  CHECK(broken.response.empty());
  for (const bool unknown : {false, true}) {
    httpd_req_t req;
    req.query = (unknown ? "path=nope&after=" : "after=") + std::to_string(sequence(r.portal));
    r.portal.serve_state_(&req);
    CHECK_EQ(req.status, std::string(unknown ? "404 Not Found" : "204 No Content"));
    CHECK(req.response.empty());
  }
}

TEST(portal_s4_sequence_wraps_to_one) {
  Rig r;
  switch_::Switch sw;
  r.add_action("power", "Power", core::Control::CONTROL_SWITCH, 0, &sw);
  r.portal.instance.setup();
  r.portal.prime_sample();
  CHECK_EQ(sequence(r.portal), 1u);
  r.portal.set_seq(UINT32_MAX);
  sw.state = true;
  r.portal.instance.loop();
  CHECK_EQ(sequence(r.portal), 1u);
  r.portal.instance.loop();
  CHECK_EQ(sequence(r.portal), 1u);
}

TEST(portal_s4_ap_redirect_response) {
  Rig r;
  r.portal.instance.setup();
  captive_portal::portal_test_ap.active = true;
  for (const auto *uri : {"/generate_204", "/hotspot-detect.html", "/connecttest.txt", "/fictional"}) {
    AsyncWebServerRequest request;
    request.req.uri = uri;
    CHECK(r.portal.instance.canHandle(&request));
    r.portal.instance.handleRequest(&request);
    CHECK_EQ(request.req.status, std::string("302 Found"));
    CHECK_EQ(header(request.req, "Location"), std::string("http://192.0.2.1/"));
    CHECK_EQ(header(request.req, "Cache-Control"), std::string("no-store"));
    CHECK(request.req.response.empty());
  }
  for (const auto *uri : {"/wifi", "/config.json", "/wifisave"}) {
    AsyncWebServerRequest request;
    request.req.uri = uri;
    CHECK(!r.portal.instance.canHandle(&request));
  }
}

TEST(portal_s4_number_nan_is_disabled_with_reason) {
  Rig r;
  number::Number number;
  number.state = NAN;
  r.add_action("voltage", "Voltage", core::Control::CONTROL_NUMBER, 2, &number);
  r.portal.instance.setup();
  r.portal.prime_sample();
  CHECK(!r.portal.action_sample().enabled);
  CHECK(state(r.portal).find("entity_unavailable") != std::string::npos);
  const auto response = post(r.portal, "/api/v1/actions/dev/voltage", R"({"value":2.5})");
  CHECK_EQ(response.req.status, std::string("409 Conflict"));
  CHECK(response.req.response.find("\"code\":\"disabled\"") != std::string::npos);
  r.portal.instance.loop();
  CHECK_EQ(number.perform_calls, 0u);
}
#else
TEST(portal_s4_without_captive_portal_never_redirects_or_links) {
  Rig r;
  r.portal.instance.setup();
  captive_portal::portal_test_ap.active = true;  // Configured source must not matter without USE_CAPTIVE_PORTAL.
  r.portal.instance.loop();
  AsyncWebServerRequest request;
  request.req.uri = "/generate_204";
  CHECK(!r.portal.instance.canHandle(&request));
  core::Snapshot snap{};
  CHECK(r.portal.read_snapshot(&snap));
  CHECK_EQ(snap.link_count, 0u);
  httpd_req_t get;
  r.portal.serve_state_(&get);
  CHECK(get.response.find("\"links\":[]") != std::string::npos);
}
#endif

TEST(portal_unpublished_values_gain_age_on_publish) {
  Rig r;
  sensor::Sensor reading;
  text_sensor::TextSensor text;
  binary_sensor::BinarySensor flag;
  unsigned reading_calls = 0, text_calls = 0, flag_calls = 0;
  reading.add_on_state_callback([&](float) { ++reading_calls; });
  text.add_on_state_callback([&](const std::string &) { ++text_calls; });
  flag.add_on_state_callback([&](bool) { ++flag_calls; });
  r.add_value("level", "Level", "V", 1, core::ReadingKind::READING_KIND_NUMBER, &reading);
  r.add_value("mode", "Mode", nullptr, 0, core::ReadingKind::READING_KIND_TEXT, &text);
  r.add_value("flag", "Flag", nullptr, 0, core::ReadingKind::READING_KIND_BOOL, &flag);
  r.portal.instance.setup();

  core::Snapshot snap{};
  CHECK(r.portal.read_snapshot(&snap));
  CHECK_EQ(snap.value_count, 3u);
  for (size_t i = 0; i < snap.value_count; i++) {
    CHECK(!snap.readings[i].has_value);
    CHECK(!snap.readings[i].age_known);
    CHECK_EQ(snap.readings[i].age_ms, 0u);
  }

  portal_test_now_ms = 110;
  reading.publish_state(2.5f);
  portal_test_now_ms = 120;
  text.publish_state("ready");
  portal_test_now_ms = 130;
  flag.publish_state(false);
  portal_test_now_ms = 140;
  CHECK(r.portal.read_snapshot(&snap));
  for (size_t i = 0; i < snap.value_count; i++) {
    CHECK(snap.readings[i].has_value);
    CHECK(snap.readings[i].age_known);
  }
  CHECK_EQ(snap.readings[0].age_ms, 30u);
  CHECK_EQ(snap.readings[1].age_ms, 20u);
  CHECK_EQ(snap.readings[2].age_ms, 10u);
  CHECK_EQ(snap.readings[0].number, 2.5f);
  CHECK(core::value_at(snap, 1).text != nullptr && std::strcmp(core::value_at(snap, 1).text, "ready") == 0);
  CHECK_EQ(snap.readings[2].number, 0.0f);
  CHECK_EQ(reading_calls, 1u);
  CHECK_EQ(text_calls, 1u);
  CHECK_EQ(flag_calls, 0u);  // ESPHome suppresses the first-state callback
}

TEST(portal_binary_sensor_age_counts_from_first_publish_and_republish) {
  Rig r;
  binary_sensor::BinarySensor flag;
  r.add_value("flag", "Flag", nullptr, 0, core::ReadingKind::READING_KIND_BOOL, &flag);
  r.portal.instance.setup();

  core::Snapshot snap{};
  portal_test_now_ms = 110;
  flag.publish_state(true);
  portal_test_now_ms = 140;
  CHECK(r.portal.read_snapshot(&snap));
  CHECK_EQ(snap.readings[0].age_ms, 30u);
  flag.publish_state(true);  // unchanged: not a new publication
  CHECK(r.portal.read_snapshot(&snap));
  CHECK_EQ(snap.readings[0].age_ms, 30u);

  // Invalidated and republished between two requests: the old stamp must not survive.
  portal_test_now_ms = 150;
  flag.invalidate_state();
  portal_test_now_ms = 160;
  flag.publish_state(true);
  portal_test_now_ms = 200;
  CHECK(r.portal.read_snapshot(&snap));
  CHECK_EQ(snap.readings[0].age_ms, 40u);

  flag.invalidate_state();
  CHECK(r.portal.read_snapshot(&snap));
  CHECK(!snap.readings[0].has_value);
  CHECK(!snap.readings[0].age_known);
}

TEST(portal_value_published_before_setup_can_be_stale_on_first_get) {
  Rig r;
  sensor::Sensor reading;
  r.nodes[1].budget_known = true;
  r.nodes[1].budget_ms = 500;
  r.add_value("level", "Level", "V", 1, core::ReadingKind::READING_KIND_NUMBER, &reading);
  reading.publish_state(2.5f);
  r.portal.instance.setup();

  portal_test_now_ms += 600;
  httpd_req_t get;
  r.portal.serve_state_(&get);
  CHECK_EQ(get.status, std::string("200 OK"));
  CHECK(get.response.find("\"state\":\"stale\"") != std::string::npos);
  CHECK(get.response.find("\"age_ms\":600") != std::string::npos);
}

TEST(portal_unpublished_sample_resets_age_baseline) {
  Rig r;
  sensor::Sensor reading;
  reading.publish_state(2.5f);
  r.add_value("level", "Level", "V", 1, core::ReadingKind::READING_KIND_NUMBER, &reading);
  r.portal.instance.setup();

  core::Snapshot snap{};
  portal_test_now_ms = 110;
  CHECK(r.portal.read_snapshot(&snap));
  CHECK(snap.readings[0].age_known);
  CHECK_EQ(snap.readings[0].age_ms, 10u);
  portal_test_now_ms = 120;
  CHECK(r.portal.read_snapshot(&snap));
  CHECK_EQ(snap.readings[0].age_ms, 20u);

  reading.set_has_state(false);
  portal_test_now_ms = 130;
  CHECK(r.portal.read_snapshot(&snap));
  CHECK(!snap.readings[0].has_value);
  CHECK(!snap.readings[0].age_known);
  CHECK_EQ(snap.readings[0].age_ms, 0u);

  // Restore without a callback so sampling must establish a new baseline itself.
  reading.set_has_state(true);
  portal_test_now_ms = 150;
  CHECK(r.portal.read_snapshot(&snap));
  CHECK(snap.readings[0].has_value);
  CHECK(snap.readings[0].age_known);
  CHECK_EQ(snap.readings[0].age_ms, 0u);
}

TEST(portal_publish_after_loop_start_is_not_stale) {
  // #265 item 7: an action can make a bound sensor publish after this loop pass started. Stamping
  // with millis() but sampling against the loop start time wrapped age_ms to ~4.29e9 (STALE).
  Rig r;
  sensor::Sensor reading;
  r.add_value("level", "Level", "V", 1, core::ReadingKind::READING_KIND_NUMBER, &reading);
  r.portal.instance.setup();
  App.loop_delay = 2;
  reading.publish_state(1);
  r.portal.prime_sample();
  core::Snapshot snap{};
  CHECK(r.portal.read_snapshot(&snap));
  App.loop_delay = 0;
  CHECK(snap.readings[0].age_known);
  CHECK_EQ(snap.readings[0].age_ms, 0u);
}

TEST(portal_empty_text_is_not_available) {
  // #265 item 4: a text_sensor has no NaN; uds publishes "" for an unavailable field. An empty text
  // is no reading, like a non-finite number, never an OK blank.
  core::ValueDef def{};
  def.kind = core::ReadingKind::READING_KIND_TEXT;
  const core::ValueReading reading{0, 0, true, true, false};
  core::ValueView v{def, reading, ""};
  const auto verdict = core::detail::classify_value(v, 1000, true);
  CHECK(verdict.state == core::State::STATE_ABSENT);
  CHECK(verdict.classification == core::Classification::CLASSIFICATION_SNA);
  v.text = "x";
  CHECK(core::detail::classify_value(v, 1000, true).state == core::State::STATE_OK);
}

#include "harness.h"
#define ESP_LOGE(tag, ...) portal_test_log(__VA_ARGS__)
#define ESP_LOGW(tag, ...) portal_test_log(__VA_ARGS__)
#define ESP_LOGD(tag, ...) portal_test_ignore(__VA_ARGS__)
#define ESP_LOGCONFIG(tag, ...) portal_test_ignore(__VA_ARGS__)
#include "portal_runtime.h"

#include <condition_variable>

using namespace esphome;
using namespace esphome::portal;

namespace {
class TestPortal : public Portal {
 public:
  using Portal::copy_snapshot_;
  using Portal::sample_;
  using Portal::serve_state_;
  using Portal::serve_frontend_;
  void set_seq(uint32_t seq) { this->seq_ = seq; }
  bool pending(size_t i = 0) const { return this->action_rt_[i].pending; }
  const core::ActionSample &action_sample(size_t i = 0) const { return this->action_samples_[i]; }
  const core::ActionDef &action_def() const { return this->action_defs_[0]; }
};
struct Rig {
  web_server_base::WebServerBase base;
  TestPortal portal;
  Rig(const char *id = "dev", core::NodeAbsentFn absent = nullptr, void *ctx = nullptr) {
    portal_test_mutex_failure = false;
    portal_test_after_unlock = nullptr;
    portal_test_http_thread = {};
    portal_test_logs.clear();
    portal_test_lock_timeouts.clear();
    captive_portal::portal_test_ap.active = false;
    portal.set_base(&base);
    portal.add_node("car", "car", "Vehicle", core::NO_PARENT, 0, false, nullptr, nullptr, nullptr, nullptr, nullptr,
                    nullptr, nullptr);
    portal.add_node(id, "device", "Device", 0, 0, false, absent ? "switched_off" : nullptr, nullptr, nullptr, nullptr,
                    nullptr, nullptr, nullptr, absent, ctx);
  }
};
}  // namespace

#ifndef PORTAL_TEST_NO_CAPTIVE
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
  r.portal.setup();
  std::thread loop([&] {
    source.loop_thread = std::this_thread::get_id();
    r.portal.sample_();
  });
  loop.join();
  core::Snapshot snap{};
  CHECK(r.portal.copy_snapshot_(&snap));
  // Change the source on the loop thread after copy-out; HTTP must see the old verdict.
  std::thread change([&] { source.sw.turn_on(); });
  change.join();
  core::State states[8];
  uint32_t ages[8];
  bool known[8];
  core::Resolved resolved{states, ages, known, 8};
  core::resolve(snap, resolved);
  CHECK_EQ(states[1], core::State::ABSENT);
  CHECK_EQ(source.outside_loop, 0u);
}

TEST(portal_b2_link_count_copied_before_mutex_release) {
  Rig r;
  r.portal.setup();
  r.portal.sample_();
  std::mutex gate;
  std::condition_variable cv;
  bool released = false, done = false;
  std::thread loop([&] {
    std::unique_lock<std::mutex> lock(gate);
    cv.wait(lock, [&] { return released; });
    captive_portal::portal_test_ap.active = true;
    r.portal.sample_();
    done = true;
    cv.notify_one();
  });
  portal_test_http_thread = std::this_thread::get_id();
  portal_test_after_unlock = [&] {
    std::unique_lock<std::mutex> lock(gate);
    released = true;
    cv.notify_one();
    cv.wait(lock, [&] { return done; });
  };
  core::Snapshot snap{};
  CHECK(r.portal.copy_snapshot_(&snap));
  portal_test_after_unlock = nullptr;
  loop.join();
  CHECK_EQ(snap.link_count, 0u);
  CHECK_EQ(snap.seq, 1u);
  CHECK(r.portal.copy_snapshot_(&snap));
  CHECK_EQ(snap.link_count, 1u);
  CHECK_EQ(snap.seq, 2u);
}

TEST(portal_b2_configured_long_paths_with_after_are_served) {
  std::string id(27, 'p');
  id += "." + std::string(40, 'c');
  Rig r(id.c_str());
  r.portal.setup();
  r.portal.sample_();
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
  r.portal.add_action_select("mode", "Mode", &select);
  r.portal.setup();
  r.portal.sample_();
  CHECK(!r.portal.action_sample().enabled);
  CHECK(!r.portal.action_sample().has_value);
  CHECK_EQ(r.portal.action_def().option_count, 0u);
  CHECK(r.portal.warning);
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
  r.portal.add_action_select("mode", "Mode", &select);
  r.portal.setup();
  r.portal.sample_();
  CHECK(r.portal.action_sample().enabled);
  CHECK_EQ(std::string(r.portal.action_sample().text), option);
}

TEST(portal_b2_decoded_form_nul_cannot_alias_select_option) {
  Rig r;
  select::Select select;
  select.traits.options = {"run"};
  r.portal.add_action_select("mode", "Mode", &select);
  r.portal.setup();
  r.portal.sample_();
  AsyncWebServerRequest request;
  request.req.method = HTTP_POST;
  request.req.uri = "/api/v1/actions/dev/mode";
  request.form = true;
  request.form_value = std::string("run\0suffix", 10);
  r.portal.handleRequest(&request);
  CHECK_EQ(request.req.status, std::string("400 Bad Request"));
  CHECK(request.req.response.find("invalid_body") != std::string::npos);
  CHECK(!portal_test_logs.empty());
  if (!portal_test_logs.empty())
    CHECK(portal_test_logs.back().find("no action dispatched") != std::string::npos);
}

TEST(portal_b2_mutex_failure_keeps_reason) {
  Rig r;
  portal_test_mutex_failure = true;
  r.portal.setup();
  CHECK(r.portal.failed);
  CHECK(r.portal.failure_reason != nullptr);
  if (r.portal.failure_reason != nullptr)
    CHECK_EQ(std::string(r.portal.failure_reason), std::string("Mutex allocation failed"));
}

TEST(portal_b2_dynamic_select_state_overflow_is_unavailable) {
  Rig r;
  select::Select select;
  select.traits.options = {"one"};
  r.portal.add_action_select("mode", "Mode", &select);
  r.portal.setup();
  r.portal.sample_();
  CHECK(r.portal.action_sample().enabled);
  const std::string oversized = std::string(62, 'x') + "é";
  select.traits.options[0] = oversized.c_str();
  r.portal.sample_();
  CHECK(!r.portal.action_sample().enabled);
  CHECK(!r.portal.action_sample().has_value);
  CHECK(r.portal.warning);
  CHECK(!portal_test_logs.empty());
}

TEST(portal_b2_form_nul_preserves_busy_result) {
  Rig r;
  select::Select select;
  select.traits.options = {"run"};
  r.portal.add_action_select("mode", "Mode", &select);
  r.portal.setup();
  r.portal.sample_();
  AsyncWebServerRequest request;
  request.req.method = HTTP_POST;
  request.req.uri = "/api/v1/actions/dev/mode";
  request.form = true;
  request.form_value = "run";
  r.portal.handleRequest(&request);
  CHECK_EQ(request.req.status, std::string("202 Accepted"));
  request.form_value = std::string("run\0suffix", 10);
  r.portal.handleRequest(&request);
  CHECK_EQ(request.req.status, std::string("409 Conflict"));
  CHECK_EQ(r.portal.action_sample().result.state, core::ActionState::RUNNING);
}

namespace {
AsyncWebServerRequest post(TestPortal &portal, const char *uri, std::string body, bool authenticated = true) {
  AsyncWebServerRequest request;
  request.req.method = HTTP_POST;
  request.req.uri = uri;
  request.authenticated = authenticated;
  request.form_value = body;  // contentLength() at the HTTP boundary
  portal.handleBody(&request, reinterpret_cast<uint8_t *>(body.data()), body.size(), 0, body.size());
  portal.handleRequest(&request);
  return request;
}
std::string state(TestPortal &portal) {
  httpd_req_t req;
  portal.serve_state_(&req);
  CHECK_EQ(req.status, std::string("200 OK"));
  return req.response;
}
uint32_t sequence(TestPortal &portal) {
  core::Snapshot snap{};
  CHECK(portal.copy_snapshot_(&snap));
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
}  // namespace

TEST(portal_s4_declared_controls_dispatch_once_on_loop) {
  Rig r;
  switch_::Switch sw;
  button::Button button;
  select::Select select;
  number::Number number;
  select.traits.options = {"one", "two"};
  r.portal.add_action_switch("power", "Power", &sw);
  r.portal.add_action_button("push", "Push", &button);
  r.portal.add_action_select("mode", "Mode", &select);
  r.portal.add_action_number("voltage", "Voltage", 2, &number);
  r.portal.setup();
  CHECK(r.base.handler != nullptr);
  r.portal.sample_();
  const auto loop_thread = std::this_thread::get_id();
  sw.on_call = [&] {
    CHECK_EQ(std::this_thread::get_id(), loop_thread);
    const bool unlocked = portal_test_mutex.try_lock();
    CHECK(unlocked);  // Entity methods must run outside the portal mutex.
    if (unlocked)
      portal_test_mutex.unlock();
  };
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
  check_result(r.portal.action_sample(), core::ActionState::RUNNING, core::ActionCode::QUEUED);
  r.portal.loop();
  CHECK(sw.state);
  CHECK_EQ(sw.on_calls, 1u);
  CHECK_EQ(sw.off_calls, 0u);
  CHECK_EQ(button.presses + select.make_calls + number.make_calls, 0u);
  check_result(r.portal.action_sample(), core::ActionState::ACCEPTED, core::ActionCode::APPLIED);
  CHECK(r.portal.action_sample().result.value.boolean);
  request("/api/v1/actions/dev/power", R"({"value":false})");
  CHECK(sw.state);
  r.portal.loop();
  CHECK(!sw.state);
  CHECK_EQ(sw.on_calls, 1u);
  CHECK_EQ(sw.off_calls, 1u);
  CHECK(!r.portal.action_sample().result.value.boolean);
  request("/api/v1/actions/dev/push", "{}");
  CHECK_EQ(button.presses, 0u);
  r.portal.loop();
  CHECK_EQ(button.presses, 1u);
  request("/api/v1/actions/dev/mode", R"({"value":"two"})");
  CHECK_EQ(select.make_calls, 0u);
  r.portal.loop();
  CHECK_EQ(select.make_calls, 1u);
  CHECK_EQ(select.set_calls, 1u);
  CHECK_EQ(select.perform_calls, 1u);
  CHECK_EQ(select.requested, std::string("two"));
  CHECK_EQ(std::string(r.portal.action_sample(2).result.value.text), std::string("two"));
  request("/api/v1/actions/dev/voltage", R"({"value":2.5})");
  CHECK_EQ(number.make_calls, 0u);
  r.portal.loop();
  CHECK_EQ(number.make_calls, 1u);
  CHECK_EQ(number.set_calls, 1u);
  CHECK_EQ(number.perform_calls, 1u);
  CHECK_EQ(number.requested, 2.5f);
  CHECK_EQ(r.portal.action_sample(3).result.value.number, 2.5f);
  for (size_t i = 0; i < 4; i++) {
    check_result(r.portal.action_sample(i), core::ActionState::ACCEPTED, core::ActionCode::APPLIED);
    CHECK(!r.portal.pending(i));
  }
  r.portal.loop();
  CHECK_EQ(sw.on_calls + sw.off_calls, 2u);
  CHECK_EQ(button.presses, 1u);
  CHECK_EQ(select.perform_calls, 1u);
  CHECK_EQ(number.perform_calls, 1u);
}

TEST(portal_s4_busy_preserves_first_command_and_calls_once) {
  Rig r;
  switch_::Switch sw;
  r.portal.add_action_switch("power", "Power", &sw);
  r.portal.setup();
  r.portal.sample_();
  CHECK_EQ(post(r.portal, "/api/v1/actions/dev/power", R"({"value":true})").req.status, std::string("202 Accepted"));
  const auto before = state(r.portal);
  const auto busy = post(r.portal, "/api/v1/actions/dev/power", R"({"value":false})");
  CHECK_EQ(busy.req.status, std::string("409 Conflict"));
  CHECK_EQ(busy.req.response, std::string(R"({"error":"busy"})"));
  CHECK_EQ(state(r.portal), before);
  CHECK_EQ(sw.on_calls + sw.off_calls, 0u);
  r.portal.loop();
  r.portal.loop();
  CHECK_EQ(sw.on_calls, 1u);
  CHECK_EQ(sw.off_calls, 0u);
  check_result(r.portal.action_sample(), core::ActionState::ACCEPTED, core::ActionCode::APPLIED);
}

TEST(portal_s4_contended_loop_defers_pending_command_as_is) {
  // D9: as-is; a fix must invert this assertion, do not delete
  Rig r;
  switch_::Switch sw;
  r.portal.add_action_switch("power", "Power", &sw);
  r.portal.setup();
  r.portal.sample_();
  CHECK_EQ(post(r.portal, "/api/v1/actions/dev/power", R"({"value":true})").req.status, std::string("202 Accepted"));
  const auto before = state(r.portal);
  {
    HeldMutex lock;
    r.portal.loop();
    CHECK_EQ(sw.on_calls, 0u);
    CHECK(r.portal.pending());
    check_result(r.portal.action_sample(), core::ActionState::RUNNING, core::ActionCode::QUEUED);
  }
  CHECK_EQ(state(r.portal), before);
  r.portal.loop();
  CHECK_EQ(sw.on_calls, 1u);
  check_result(r.portal.action_sample(), core::ActionState::ACCEPTED, core::ActionCode::APPLIED);
}

TEST(portal_s4_auth_precedes_unknown_route_as_is) {
  // D7: as-is; a fix must invert this assertion, do not delete
  Rig r;
  switch_::Switch sw;
  r.portal.set_auth("demo", "demo-pass");
  r.portal.add_action_switch("power", "Power", &sw);
  r.portal.setup();
  r.portal.sample_();
  const auto before = state(r.portal);
  std::string previous;
  for (const auto *uri : {"/api/v1/actions/dev/power", "/api/v1/actions/nope/power", "/api/v1/actions/dev/nope"}) {
    const auto response = post(r.portal, uri, R"({"value":true})", false);
    CHECK_EQ(response.req.status, std::string("401 Unauthorized"));
    CHECK(response.req.response.empty());
    CHECK_EQ(response.authentication_calls, 1u);
    CHECK_EQ(response.username, std::string("demo"));
    CHECK_EQ(response.password, std::string("demo-pass"));
    const auto challenge = response.req.headers.at("WWW-Authenticate");
    const std::string prefix = R"(Digest realm="Login Required", qop="auth", nonce=")";
    CHECK_EQ(challenge.substr(0, prefix.size()), prefix);
    CHECK_EQ(challenge.size(), prefix.size() + 32 + 11 + 32 + 1);
    CHECK_EQ(challenge.substr(prefix.size() + 32, 11), std::string(R"(", opaque=")"));
    CHECK_EQ(challenge.back(), '"');
    CHECK(challenge != previous);
    previous = challenge;
    CHECK_EQ(state(r.portal), before);
    CHECK(!r.portal.pending());
    r.portal.loop();
    CHECK_EQ(sw.on_calls, 0u);
  }
  const auto allowed = post(r.portal, "/api/v1/actions/dev/power", R"({"value":true})");
  CHECK_EQ(allowed.req.status, std::string("202 Accepted"));
  r.portal.loop();
  CHECK_EQ(sw.on_calls, 1u);
  // GET remains open even when the authentication boundary would refuse it.
  AsyncWebServerRequest get;
  get.authenticated = false;
  r.portal.handleRequest(&get);
  CHECK_EQ(get.req.status, std::string("200 OK"));
  CHECK_EQ(get.authentication_calls, 0u);
}

TEST(portal_s4_actions_without_auth_are_reachable_as_is) {
  // D10: as-is; a fix must invert this assertion, do not delete
  Rig r;
  switch_::Switch sw;
  r.portal.add_action_switch("power", "Power", &sw);
  r.portal.setup();
  r.portal.sample_();
  const auto response = post(r.portal, "/api/v1/actions/dev/power", R"({"value":true})", false);
  CHECK_EQ(response.req.status, std::string("202 Accepted"));
  CHECK_EQ(response.authentication_calls, 0u);
  r.portal.loop();
  CHECK_EQ(sw.on_calls, 1u);
}

TEST(portal_s4_unknown_actions_leave_tree_and_sequence_unchanged) {
  Rig r;
  switch_::Switch sw;
  r.portal.set_auth("demo", "demo-pass");
  r.portal.add_action_switch("power", "Power", &sw);
  r.portal.setup();
  r.portal.sample_();
  const auto before = state(r.portal);
  for (const auto *uri : {"/api/v1/actions/nope/power", "/api/v1/actions/dev/nope"}) {
    const auto response = post(r.portal, uri, R"({"value":true})");
    CHECK_EQ(response.req.status, std::string("404 Not Found"));
    CHECK(response.req.response.empty());
    CHECK_EQ(state(r.portal), before);
    CHECK(!r.portal.pending());
    r.portal.loop();
    CHECK_EQ(sw.on_calls, 0u);
  }
}

TEST(portal_s4_mutex_timeout_records_nothing) {
  Rig r;
  switch_::Switch sw;
  r.portal.add_action_switch("power", "Power", &sw);
  r.portal.setup();
  r.portal.sample_();
  const auto before = state(r.portal);
  {
    HeldMutex lock;
    portal_test_lock_timeouts.clear();
    const auto response = post(r.portal, "/api/v1/actions/dev/power", R"({"value":true})");
    CHECK_EQ(response.req.status, std::string("503 Service Unavailable"));
    CHECK(response.req.response.empty());
    CHECK_EQ(portal_test_lock_timeouts.back(), 200u);
    CHECK(!r.portal.pending());
    httpd_req_t get;
    r.portal.serve_state_(&get);
    CHECK_EQ(get.status, std::string("503 Service Unavailable"));
    CHECK(get.response.empty());
    CHECK_EQ(portal_test_lock_timeouts.back(), 100u);
  }
  CHECK_EQ(state(r.portal), before);
  r.portal.loop();
  CHECK_EQ(sw.on_calls, 0u);
}

TEST(portal_s4_post_response_matches_next_snapshot) {
  Rig r;
  switch_::Switch sw;
  r.portal.add_action_switch("power", "Power", &sw);
  r.portal.setup();
  r.portal.sample_();
  const auto initial = sequence(r.portal);
  for (const bool valid : {false, true}) {
    const auto response = post(r.portal, "/api/v1/actions/dev/power", valid ? R"({"value":true})" : R"({"value":3})");
    CHECK_EQ(response.req.status, std::string(valid ? "202 Accepted" : "400 Bad Request"));
    CHECK_EQ(response.req.type, std::string("application/json"));
    CHECK_EQ(response.req.headers.at("Cache-Control"), std::string("no-store"));
    const auto seq = sequence(r.portal);
    CHECK_EQ(seq, initial + (valid ? 2 : 1));
    const auto result =
        valid
            ? R"({"state":"running","why":{"code":"queued","detail":null,"since_ms":null,"evidence":{}},"age_ms":0,"value":true})"
            : R"({"state":"refused","why":{"code":"wrong_type","detail":null,"since_ms":null,"evidence":{}},"age_ms":0,"value":3})";
    CHECK_EQ(response.req.response,
             "{\"seq\":" + std::to_string(seq) + R"(,"node":"dev","key":"power","result":)" + result + "}");
    CHECK(state(r.portal).find(result) != std::string::npos);
  }
  r.portal.loop();
  check_result(r.portal.action_sample(), core::ActionState::ACCEPTED, core::ActionCode::APPLIED);
  CHECK(r.portal.action_sample().result.value.boolean);
}

TEST(portal_s4_entity_ignored_call_still_reports_applied_as_is) {
  // D8: as-is; a fix must invert this assertion, do not delete
  Rig r;
  number::Number number;  // Boundary deliberately records calls without publishing a state.
  r.portal.add_action_number("voltage", "Voltage", 2, &number);
  r.portal.setup();
  r.portal.sample_();
  CHECK_EQ(post(r.portal, "/api/v1/actions/dev/voltage", R"({"value":2.5})").req.status, std::string("202 Accepted"));
  r.portal.loop();
  CHECK_EQ(number.perform_calls, 1u);
  CHECK_EQ(number.state, 1.0f);
  check_result(r.portal.action_sample(), core::ActionState::ACCEPTED, core::ActionCode::APPLIED);
  CHECK_EQ(r.portal.action_sample().result.value.number, 2.5f);
}

TEST(portal_s4_frontend_headers_and_bytes) {
  Rig r;
  const uint8_t asset[] = {0x1f, 0x8b, 0, 0xff};
  r.portal.set_web_asset(asset, sizeof(asset));
  r.portal.setup();
  AsyncWebServerRequest request;
  request.req.uri = "/";
  r.portal.handleRequest(&request);
  CHECK_EQ(request.req.status, std::string("200 OK"));
  CHECK_EQ(request.req.response, std::string(reinterpret_cast<const char *>(asset), sizeof(asset)));
  CHECK_EQ(request.req.type, std::string("text/html; charset=utf-8"));
  CHECK_EQ(request.req.headers.at("Content-Encoding"), std::string("gzip"));
  CHECK_EQ(request.req.headers.at("Cache-Control"), std::string("no-store"));
  CHECK_EQ(request.req.headers.at("X-Content-Type-Options"), std::string("nosniff"));
  CHECK_EQ(
      request.req.headers.at("Content-Security-Policy"),
      std::string("default-src 'self'; style-src 'unsafe-inline'; script-src 'unsafe-inline'; connect-src 'self'"));
}

TEST(portal_s4_state_query_errors_and_path_precedence) {
  Rig r;
  r.portal.setup();
  r.portal.sample_();
  for (const auto &query : {std::string("x=1"), std::string("after=abc"), std::string("after=-1"),
                            std::string("after=4294967296"), std::string(256, 'x')}) {
    httpd_req_t req;
    req.query = query;
    r.portal.serve_state_(&req);
    CHECK_EQ(req.status, std::string("400 Bad Request"));
    CHECK(req.response.empty());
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
  r.portal.add_action_switch("power", "Power", &sw);
  r.portal.setup();
  r.portal.sample_();
  CHECK_EQ(sequence(r.portal), 1u);
  r.portal.set_seq(UINT32_MAX);
  sw.state = true;
  r.portal.loop();
  CHECK_EQ(sequence(r.portal), 1u);
  r.portal.loop();
  CHECK_EQ(sequence(r.portal), 1u);
}

TEST(portal_s4_ap_redirect_response) {
  Rig r;
  r.portal.setup();
  captive_portal::portal_test_ap.active = true;
  for (const auto *uri : {"/generate_204", "/hotspot-detect.html", "/connecttest.txt", "/fictional"}) {
    AsyncWebServerRequest request;
    request.req.uri = uri;
    CHECK(r.portal.canHandle(&request));
    r.portal.handleRequest(&request);
    CHECK_EQ(request.req.status, std::string("302 Found"));
    CHECK_EQ(request.req.headers.at("Location"), std::string("http://192.0.2.1/"));
    CHECK_EQ(request.req.headers.at("Cache-Control"), std::string("no-store"));
    CHECK(request.req.response.empty());
  }
  for (const auto *uri : {"/wifi", "/config.json", "/wifisave"}) {
    AsyncWebServerRequest request;
    request.req.uri = uri;
    CHECK(!r.portal.canHandle(&request));
  }
}

TEST(portal_s4_number_nan_is_disabled_with_reason) {
  Rig r;
  number::Number number;
  number.state = NAN;
  r.portal.add_action_number("voltage", "Voltage", 2, &number);
  r.portal.setup();
  r.portal.sample_();
  CHECK(!r.portal.action_sample().enabled);
  CHECK(state(r.portal).find("entity_unavailable") != std::string::npos);
  const auto response = post(r.portal, "/api/v1/actions/dev/voltage", R"({"value":2.5})");
  CHECK_EQ(response.req.status, std::string("409 Conflict"));
  CHECK(response.req.response.find("\"code\":\"disabled\"") != std::string::npos);
  r.portal.loop();
  CHECK_EQ(number.perform_calls, 0u);
}
#else
TEST(portal_s4_without_captive_portal_never_redirects_or_links) {
  Rig r;
  r.portal.setup();
  captive_portal::portal_test_ap.active = true;  // Configured source must not matter without USE_CAPTIVE_PORTAL.
  r.portal.loop();
  AsyncWebServerRequest request;
  request.req.uri = "/generate_204";
  CHECK(!r.portal.canHandle(&request));
  core::Snapshot snap{};
  CHECK(r.portal.copy_snapshot_(&snap));
  CHECK_EQ(snap.link_count, 0u);
  httpd_req_t get;
  r.portal.serve_state_(&get);
  CHECK(get.response.find("\"links\":[]") != std::string::npos);
}
#endif

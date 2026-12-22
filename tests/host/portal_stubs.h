#pragma once
// Hardware boundaries only; generate_portal_runtime.py compiles the complete production binding.
#include <algorithm>
#include <array>
#include <atomic>
#include <bitset>
#include <cmath>
#include <chrono>
#include <condition_variable>
#include <map>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

#define USE_SWITCH
#define USE_SELECT
#define USE_BUTTON
#define USE_NUMBER
#ifndef PORTAL_TEST_NO_AUTH
#define USE_WEBSERVER_AUTH
#endif
#ifndef PORTAL_TEST_NO_CAPTIVE
#define USE_CAPTIVE_PORTAL
#endif
#define PORTAL_MAX_NODES 8
#define PORTAL_MAX_VALUES 8
#ifndef PORTAL_TEXT_VALUES
#define PORTAL_TEXT_VALUES 2
#endif
#define PORTAL_MAX_ACTIONS 4
#define PORTAL_TEXT_MAX 48
#define PORTAL_PATH_MAX 96

inline std::vector<std::string> portal_test_logs;
inline bool portal_test_mutex_failure = false;
inline std::timed_mutex portal_test_mutex;
inline std::vector<unsigned> portal_test_lock_timeouts;
inline std::mutex portal_test_timeout_log_mutex;
inline std::timed_mutex portal_test_binary_handle;
inline std::mutex portal_test_binary_mutex;
inline std::condition_variable portal_test_binary_cv;
inline bool portal_test_binary_available = false;
inline std::function<void()> portal_test_drive_sample;
inline std::function<void()> portal_test_after_sample;
inline std::function<void()> portal_test_before_sample_give;
inline std::function<bool()> portal_test_sample_wait_times_out;
inline std::function<void()> portal_test_before_disable;
inline bool portal_test_defer_sample_pass_actions = false;
inline thread_local bool portal_test_defer_zero_wait = false;
inline unsigned portal_test_query_copies = 0;
inline uint64_t portal_test_now_ms = 100;
inline void portal_test_log(const char *fmt, ...) {
  char buf[256];
  va_list args;
  va_start(args, fmt);
  std::vsnprintf(buf, sizeof(buf), fmt, args);
  va_end(args);
  portal_test_logs.emplace_back(buf);
}
inline std::vector<std::string> portal_test_debug_logs;  // ESP_LOGD, kept apart from W/E
inline void portal_test_debug_log(const char *fmt, ...) {
  char buf[256];
  va_list args;
  va_start(args, fmt);
  std::vsnprintf(buf, sizeof(buf), fmt, args);
  va_end(args);
  portal_test_debug_logs.emplace_back(buf);
}
#define ESPHOME_LOG_TAG(name, value) static constexpr const char *name = value
template<typename... Args> inline void portal_test_ignore(const Args &...) {}
#define LOG_STR(x) x
#define LOG_STR_LITERAL(x) x

using SemaphoreHandle_t = std::timed_mutex *;
using TickType_t = unsigned;
inline constexpr int pdTRUE = 1;
inline constexpr unsigned portMAX_DELAY = ~0u;
inline unsigned pdMS_TO_TICKS(unsigned x) { return x; }
inline TickType_t xTaskGetTickCount() {
  return static_cast<TickType_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
          .count());
}
inline SemaphoreHandle_t xSemaphoreCreateMutex() { return portal_test_mutex_failure ? nullptr : &portal_test_mutex; }
inline SemaphoreHandle_t xSemaphoreCreateBinary() {
  std::lock_guard<std::mutex> lock(portal_test_binary_mutex);
  portal_test_binary_available = false;
  return &portal_test_binary_handle;
}
inline int xSemaphoreTake(SemaphoreHandle_t mutex, unsigned timeout) {
  {
    std::lock_guard<std::mutex> lock(portal_test_timeout_log_mutex);
    portal_test_lock_timeouts.push_back(timeout);
  }
  if (mutex == &portal_test_binary_handle) {
    if (portal_test_drive_sample)
      portal_test_drive_sample();
    std::unique_lock<std::mutex> lock(portal_test_binary_mutex);
    if (portal_test_sample_wait_times_out && portal_test_sample_wait_times_out())
      return 0;
    if (!portal_test_binary_cv.wait_for(lock, std::chrono::milliseconds(timeout),
                                        [] { return portal_test_binary_available; }))
      return 0;
    portal_test_binary_available = false;
    return pdTRUE;
  }
  if (timeout == portMAX_DELAY) {
    mutex->lock();
    return pdTRUE;
  }
  if (timeout == 0 && portal_test_defer_zero_wait)
    return 0;
  // steady_clock waits use pthread_mutex_clocklock, which GCC 13's libtsan does not intercept (false "unlock of an
  // unlocked mutex").
  return mutex->try_lock_until(std::chrono::system_clock::now() + std::chrono::milliseconds(timeout)) ? pdTRUE : 0;
}
inline void xSemaphoreGive(SemaphoreHandle_t mutex) {
  if (mutex != &portal_test_binary_handle) {
    mutex->unlock();
    return;
  }
  if (portal_test_before_sample_give)
    portal_test_before_sample_give();
  {
    std::lock_guard<std::mutex> lock(portal_test_binary_mutex);
    portal_test_binary_available = true;
  }
  portal_test_binary_cv.notify_one();
  if (portal_test_defer_sample_pass_actions)
    portal_test_defer_zero_wait = true;
  if (portal_test_after_sample)
    portal_test_after_sample();
}
inline const void *portal_test_flash_options = nullptr;
inline bool esp_ptr_in_drom(const void *ptr) { return ptr != nullptr && ptr == portal_test_flash_options; }
inline bool esp_ptr_external_ram(const void *) { return false; }
inline unsigned uxTaskGetStackHighWaterMark(void *) { return 4096; }
using esp_err_t = int;
inline constexpr int ESP_OK = 0, ESP_ERR_NOT_FOUND = 1;
// esp_http_server.h: ESP_ERR_HTTPD_BASE (0xb000) + 4.
inline constexpr int ESP_ERR_HTTPD_RESULT_TRUNC = 0xb000 + 4;
inline constexpr int HTTP_GET = 0, HTTP_POST = 1, HTTPD_500_INTERNAL_SERVER_ERROR = 500;
inline constexpr int HTTPD_RESP_USE_STRLEN = -1;
struct httpd_req_t {
  int method{HTTP_GET};
  const char *uri{"/api/v1/state"};
  std::string query, status{"200 OK"}, response, type;
  std::map<std::string, std::string> headers;
  unsigned chunk_calls{0}, fail_chunk{0};
  bool query_extractable{true};
};
inline size_t httpd_req_get_url_query_len(httpd_req_t *r) { return r->query.size(); }
inline int httpd_req_get_url_query_str(httpd_req_t *r, char *out, size_t cap) {
  portal_test_query_copies++;
  // As ESP-IDF v5.5 (httpd_parse.c): a query that does not fit with its NUL returns
  // ESP_ERR_HTTPD_RESULT_TRUNC and copies nothing.
  if (!r->query_extractable || r->query.size() >= cap)
    return ESP_ERR_HTTPD_RESULT_TRUNC;
  std::memcpy(out, r->query.c_str(), r->query.size() + 1);
  return ESP_OK;
}
inline int httpd_query_key_value(const char *query, const char *key, char *out, size_t cap) {
  const std::string q(query), prefix = std::string(key) + "=";
  size_t start = 0;
  while (start < q.size()) {
    size_t end = q.find('&', start);
    if (end == std::string::npos)
      end = q.size();
    if (q.compare(start, prefix.size(), prefix) == 0) {
      auto val = q.substr(start + prefix.size(), end - start - prefix.size());
      if (val.size() >= cap)
        return ESP_ERR_HTTPD_RESULT_TRUNC;  // as ESP-IDF v5.5: nothing copied
      std::memcpy(out, val.c_str(), val.size() + 1);
      return ESP_OK;
    }
    start = end + 1;
  }
  return ESP_ERR_NOT_FOUND;
}
inline int httpd_resp_set_status(httpd_req_t *r, const char *status) {
  r->status = status;
  return ESP_OK;
}
inline int httpd_resp_set_type(httpd_req_t *r, const char *type) {
  r->type = type;
  return ESP_OK;
}
inline int httpd_resp_set_hdr(httpd_req_t *r, const char *key, const char *value) {
  r->headers[key] = value;
  return ESP_OK;
}
inline int httpd_resp_send(httpd_req_t *r, const char *data, int size) {
  if (data != nullptr)
    r->response.append(data, size == HTTPD_RESP_USE_STRLEN ? std::strlen(data) : size);
  return ESP_OK;
}
inline int httpd_resp_send_chunk(httpd_req_t *r, const char *data, size_t size) {
  if (++r->chunk_calls == r->fail_chunk)
    return -1;
  if (data != nullptr)
    r->response.append(data, size);
  return ESP_OK;
}
inline int httpd_resp_send_err(httpd_req_t *r, int status, const char *message) {
  r->status = std::to_string(status);
  r->response = message;
  return ESP_OK;
}
inline bool random_bytes(uint8_t *data, size_t size) {
  static unsigned char next = 0;
  std::memset(data, ++next, size);
  return true;
}
template<size_t N> void format_hex_to(char (&out)[N], const uint8_t *bytes, size_t size) {
  for (size_t i = 0; i < size && 2 * i + 2 < N; i++)
    std::snprintf(out + 2 * i, 3, "%02x", static_cast<unsigned>(bytes[i]));
}
struct AsyncWebServerRequest {
  httpd_req_t req;
  std::string form_value, authorization;
  bool origin_allowed{true};
  bool form{false}, form_has_value{true}, authenticated{true};
  size_t content_length{SIZE_MAX};
  unsigned authentication_calls{0};
  std::string username, password;
  operator httpd_req_t *() { return &req; }
  void send(int status) { req.status = std::to_string(status); }
  bool authenticate(const char *user, const char *pass) {
    authentication_calls++;
    username = user;
    password = pass;
    return authenticated;
  }
  std::string content_type{"application/x-www-form-urlencoded"};
  template<size_t N> size_t get_header_to(const char *name, char (&out)[N]) const {
    const std::string *value = nullptr;
    if (std::strcmp(name, "Content-Type") == 0 && form)
      value = &content_type;
    if (std::strcmp(name, "Authorization") == 0)
      value = &authorization;
    if (value == nullptr || value->empty())
      return 0;
    if (value->size() >= N)
      return SIZE_MAX;
    std::memcpy(out, value->c_str(), value->size() + 1);
    return value->size();
  }
  bool hasArg(const char *) { return form && form_has_value; }
  std::string arg(const char *) { return form_value; }
  size_t contentLength() { return content_length == SIZE_MAX ? form_value.size() : content_length; }
};
struct AsyncWebHandler {
  virtual ~AsyncWebHandler() = default;
  virtual bool canHandle(AsyncWebServerRequest *) const { return true; }
  virtual void handleRequest(AsyncWebServerRequest *) {}
  virtual void handleBody(AsyncWebServerRequest *, uint8_t *, size_t, size_t, size_t) {}
};
namespace esphome {
inline uint32_t millis() { return static_cast<uint32_t>(portal_test_now_ms); }
inline uint64_t millis_64() { return portal_test_now_ms; }
template<typename T> using RAMUniquePtr = std::unique_ptr<T>;
template<typename T> struct RAMAllocator {
  enum Flags { ALLOC_INTERNAL };
  explicit RAMAllocator(Flags) {}
  RAMUniquePtr<T[]> make_unique_array_for_overwrite(size_t count) { return std::make_unique<T[]>(count); }
};
namespace setup_priority {
inline constexpr float WIFI = 250;
}
struct Component {
  virtual ~Component() = default;
  virtual void setup() {}
  virtual void loop() {}
  virtual void dump_config() {}
  virtual float get_setup_priority() const { return 0; }
  void mark_failed(const char *reason = nullptr) {
    failed = true;
    failure_reason = reason;
  }
  void status_set_warning() { warning = true; }
  void status_clear_warning() { warning = false; }
  void disable_loop() {
    if (portal_test_before_disable)
      portal_test_before_disable();
    // ESPHome's active-to-disabled transition leaves pending_enable_loop_ set.
    loop_enabled = false;
  }
  void enable_loop_soon_any_context() { pending_enable.store(true, std::memory_order_release); }
  void run_enabled_loop() {
    if (!loop_enabled && pending_enable.exchange(false, std::memory_order_acquire))
      loop_enabled = true;
    if (loop_enabled)
      loop();
    portal_test_defer_zero_wait = false;
  }
  bool loop_enabled{true};
  std::atomic<bool> pending_enable{false};
  bool failed{false}, warning{false};
  const char *failure_reason{nullptr};
};
inline struct Application {
  // The loop pass started `loop_delay` ms before now: a test can make a publish land after it.
  uint32_t get_loop_component_start_time() const { return millis() - loop_delay; }
  uint32_t loop_delay{0};
} App;
template<typename State, typename CallbackArg = State> class PortalTestEntity {
 public:
  State state{};
  bool has_state() const { return this->has_state_; }
  void set_has_state(bool has_state) { this->has_state_ = has_state; }
  template<typename F> void add_on_state_callback(F callback) { this->callbacks_.emplace_back(callback); }
  void publish_state(CallbackArg value) {
    this->state = value;
    this->set_has_state(true);
    for (const auto &callback : this->callbacks_)
      callback(this->state);
  }

 private:
  bool has_state_{false};
  std::vector<std::function<void(CallbackArg)>> callbacks_;
};

namespace sensor {
struct Sensor : PortalTestEntity<float> {};
}  // namespace sensor
namespace text_sensor {
struct TextSensor : PortalTestEntity<std::string, const std::string &> {};
}  // namespace text_sensor
namespace binary_sensor {
// Like ESPHome's StatefulEntityBase<bool>: unchanged states are dropped, the full callback sees every
// change including invalidation, the plain one skips the first state unless trigger_on_initial_state.
struct BinarySensor {
  bool state{false};
  bool has_state() const { return this->has_state_; }
  void set_has_state(bool has_state) { this->has_state_ = has_state; }
  void set_trigger_on_initial_state(bool trigger) { this->trigger_on_initial_state_ = trigger; }
  template<typename F> void add_on_state_callback(F callback) { this->state_callbacks_.emplace_back(callback); }
  template<typename F> void add_full_state_callback(F callback) {
    static_assert(sizeof(F) <= sizeof(void *) && std::is_trivially_copyable_v<F>, "ESPHome would heap-allocate");
    this->full_callbacks_.emplace_back(callback);
  }
  void publish_state(bool value) { this->set_new_state_(value); }
  void invalidate_state() { this->set_new_state_(std::nullopt); }

 private:
  void set_new_state_(std::optional<bool> value) {
    const std::optional<bool> previous = this->has_state_ ? std::optional<bool>(this->state) : std::nullopt;
    if (value == previous)
      return;
    this->has_state_ = value.has_value();
    if (value.has_value())
      this->state = *value;
    for (const auto &callback : this->full_callbacks_)
      callback(previous, value);
    if (value.has_value() && (previous.has_value() || this->trigger_on_initial_state_)) {
      for (const auto &callback : this->state_callbacks_)
        callback(this->state);
    }
  }
  bool has_state_{false};
  bool trigger_on_initial_state_{false};  // the codegen default
  std::vector<std::function<void(bool)>> state_callbacks_;
  std::vector<std::function<void(std::optional<bool>, std::optional<bool>)>> full_callbacks_;
};
}  // namespace binary_sensor
namespace switch_ {
struct Switch {
  bool state{false};
  unsigned on_calls{0}, off_calls{0};
  std::function<void()> on_call;
  void turn_on() {
    on_calls++;
    state = true;
    if (on_call)
      on_call();
  }
  void turn_off() {
    off_calls++;
    state = false;
    if (on_call)
      on_call();
  }
};
}  // namespace switch_
namespace select {
struct Select {
  struct Traits {
    std::vector<const char *> options;
    const auto &get_options() const { return options; }
  } traits;
  std::optional<size_t> active_index() const { return active; }
  const char *option_at(size_t i) const { return i < traits.options.size() ? traits.options[i] : nullptr; }
  unsigned make_calls{0}, set_calls{0}, perform_calls{0};
  std::string requested;
  Select &make_call() {
    make_calls++;
    return *this;
  }
  Select &set_option(const char *text) {
    set_calls++;
    requested = text;
    return *this;
  }
  std::function<void()> on_call;
  void perform() {
    perform_calls++;
    if (on_call)
      on_call();
  }
  std::optional<size_t> active{0};
};
}  // namespace select
namespace button {
struct Button {
  unsigned presses{0};
  std::function<void()> on_call;
  void press() {
    presses++;
    if (on_call)
      on_call();
  }
};
}  // namespace button
namespace number {
struct Number {
  struct Traits {
    float get_min_value() const { return 0; }
    float max{10};
    float get_max_value() const { return max; }
    float get_step() const { return 0.5f; }
  } traits;
  float state{1}, requested{0};
  unsigned make_calls{0}, set_calls{0}, perform_calls{0};
  std::string unit{"V"};
  struct UnitRef {
    const char *text;
    bool empty() const { return text[0] == 0; }
    const char *c_str() const { return text; }
  };
  UnitRef get_unit_of_measurement_ref() const { return {unit.c_str()}; }
  Number &make_call() {
    make_calls++;
    return *this;
  }
  Number &set_value(float value) {
    set_calls++;
    requested = value;
    return *this;
  }
  std::function<void()> on_call;
  void perform() {
    perform_calls++;
    if (on_call)
      on_call();
  }
};
}  // namespace number
namespace captive_portal {
inline struct CaptivePortal {
  bool active{false};
  bool is_active() const { return active; }
} portal_test_ap;
inline auto *global_captive_portal = &portal_test_ap;
}  // namespace captive_portal
namespace network {
inline constexpr size_t IP_ADDRESS_BUFFER_SIZE = 48;
}
namespace wifi {
inline struct Wifi {
  struct IP {
    void str_to(char *s) { std::strcpy(s, "192.0.2.1"); }
  };
  IP wifi_soft_ap_ip() { return {}; }
} portal_test_wifi;
inline auto *global_wifi_component = &portal_test_wifi;
}  // namespace wifi
namespace web_server_base {
namespace internal {
struct GuardMiddlewareHandler : AsyncWebHandler {
  explicit GuardMiddlewareHandler(AsyncWebHandler *next) : next_(next) {}
  bool check_origin_(AsyncWebServerRequest *request) { return request->origin_allowed; }
  AsyncWebHandler *next_;
};
}  // namespace internal
struct WebServerBase {
  void init() {}
  void add_handler_without_auth(AsyncWebHandler *h) { handler.reset(h); }
  unsigned get_port() const { return 80; }
  std::unique_ptr<AsyncWebHandler> handler;
};
}  // namespace web_server_base
}  // namespace esphome

#pragma once

#include "esphome/components/binary_sensor/binary_sensor.h"
#include "esphome/components/sensor/sensor.h"
#include "esphome/components/text_sensor/text_sensor.h"
#include "esphome/components/web_server_base/web_server_base.h"
#ifdef USE_CAPTIVE_PORTAL
#include "esphome/components/captive_portal/captive_portal.h"
#include "esphome/components/wifi/wifi_component.h"
#endif
#include "esphome/core/component.h"
#include "esphome/core/defines.h"

#ifdef USE_SWITCH
#include "esphome/components/switch/switch.h"
#endif
#ifdef USE_BUTTON
#include "esphome/components/button/button.h"
#endif
#ifdef USE_SELECT
#include "esphome/components/select/select.h"
#include "esphome/core/helpers.h"
#endif
#ifdef USE_NUMBER
#include "esphome/components/number/number.h"
#endif

#include <array>
#include <atomic>
#include <bitset>
#include <cstddef>
#include <cstdint>

#include <esp_http_server.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

// Quoted, no path: ESPHome copies external component files flat into one build directory.
#include "portal_core.h"

namespace esphome::portal {

/// ESPHome binding for the freestanding core (portal_core.h): an AsyncWebHandler on the shared
/// web_server_base (docs/portal-spec.md section 8). The httpd task validates and enqueues action
/// requests; every entity call happens in loop() (spec section 6.2).
class Portal final : public Component, public AsyncWebHandler {
 public:
  void set_base(web_server_base::WebServerBase *base) { this->base_ = base; }
  void set_web_asset(const uint8_t *data, size_t size) {
    this->web_asset_ = data;
    this->web_asset_size_ = size;
  }
  void set_build(const char *build) { this->build_ = build; }
  void set_board(const char *board) { this->board_ = board; }
  void set_node_id(const char *node_id) { this->node_id_ = node_id; }
  void set_mac(const char *mac) { this->mac_ = mac; }
  /// Optional; guards the POST actions only (viewing is always open).
  void set_auth(const char *username, const char *password) {
    this->auth_username_ = username;
    this->auth_password_ = password;
    this->auth_enabled_ = true;
  }
  void set_owns(const char *const *owns, size_t count) {
    this->owns_ = owns;
    this->owns_count_ = count;
  }
  void set_components(const char *const *components, size_t count) {
    this->components_ = components;
    this->components_count_ = count;
  }
  /// §4.3: the value limits, constant data codegen emits into flash.
  void set_limits(const core::ValueLimit *limits, size_t count) {
    this->limits_ = limits;
    this->limit_count_ = count;
  }

  // Codegen supplies immutable tables and binds entity pointers before setup().
  void set_nodes(const core::NodeDef *nodes, size_t count) {
    this->nodes_ = nodes;
    this->node_count_ = count;
  }
  void set_values(const core::ValueDef *defs, size_t count) {
    this->value_defs_ = defs;
    this->value_count_ = count;
  }
  void set_value_entity(size_t index, void *entity) { this->value_entities_[index] = entity; }
  void set_actions(const core::ActionDef *defs, size_t count) {
    this->action_defs_ = defs;
    this->action_count_ = count;
  }
  void set_action_entity(size_t index, void *entity) { this->action_entities_[index] = entity; }

  void setup() override;
  void loop() override;
  void dump_config() override;
  float get_setup_priority() const override { return setup_priority::WIFI - 1.0f; }

  // AsyncWebHandler
  bool canHandle(AsyncWebServerRequest *request) const override;
  void handleRequest(AsyncWebServerRequest *request) override;
  void handleBody(AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total) override;

 protected:
  friend class TestPortal;  // Host glue tests inspect the production instance.

  // age_ms is the time since the entity last PUBLISHED, not since its bits last changed: stamped
  // from add_on_state_callback, which Sensor / TextSensor fire on every publish_state(). A
  // BinarySensor drops an unchanged state and is bound through add_full_state_callback, so for a
  // boolean it is time since the last change (the config layer forbids a budget on such nodes).
  struct ValueRuntime {
    uint32_t last_publish_ms{0};
    bool ever_published{false};
  };

  union ActionCommand {
    float number{0};
    uint16_t option;
    bool boolean;
  };
  union ActionResultValue {
    float number{0};
    uint16_t option;
    bool boolean;
    char text[core::ACTION_TEXT_MAX];  // refused requests may echo text outside the option table
  };
  struct ActionRuntime {
    ActionCommand pending_value;
    ActionResultValue result_value;
    core::ActionState state{core::ActionState::ACTION_STATE_NONE};
    core::ActionCode code{core::ActionCode::ACTION_CODE_NONE};
    core::ValueKind kind{core::ValueKind::VALUE_KIND_NONE};
    bool option_encoded{false};
    uint32_t result_ms{0};
  };

  bool sample_();
  void sample_action_(size_t index, core::ActionSample *out);
  void run_actions_(const std::bitset<PORTAL_MAX_ACTIONS> &pending);
  void perform_action_(size_t index, ActionCommand value);
  ActionCommand action_command_(size_t index, const core::ActionValue &value) const;
  void store_action_result_(size_t index, const core::ActionOutcome &outcome, ActionCommand command, uint32_t now);
  core::ActionResult action_result_(size_t index) const;
  void update_seq_(core::Snapshot &snapshot);
  bool request_snapshot_(core::Snapshot *out);
  static bool flush_chunk(void *ctx, const char *data, size_t size);

  bool authorized_(AsyncWebServerRequest *request);
  void send_unauthorized_(httpd_req_t *req, bool stale = false);
  void serve_state_(httpd_req_t *req);
  void serve_frontend_(httpd_req_t *req);
  void serve_action_(AsyncWebServerRequest *request, const core::RouteMatch &route);
  void send_status_(httpd_req_t *req, const char *status);
  void log_stack_(const char *what);
  bool ap_active_() const;
  void serve_redirect_(httpd_req_t *req);

  web_server_base::WebServerBase *base_{nullptr};
  const uint8_t *web_asset_{nullptr};
  size_t web_asset_size_{0};
  const char *build_{nullptr};
  const char *board_{nullptr};
  const char *node_id_{nullptr};
  const char *mac_{nullptr};
  const char *const *owns_{nullptr};
  size_t owns_count_{0};
  const char *const *components_{nullptr};
  size_t components_count_{0};
  const core::ValueLimit *limits_{nullptr};
  size_t limit_count_{0};
  bool auth_enabled_{false};
  const char *auth_username_{nullptr};
  const char *auth_password_{nullptr};
#ifdef USE_WEBSERVER_AUTH
  struct DigestNonce {
    char value[33]{};
    uint64_t issued_ms{0};
    uint32_t serial{0};  // issue order; millis can tie, this cannot
    uint32_t nc{0};      // 0 = issued but never used for a granted action
  };
  // Owned solely by the serialized httpd request task, never by loop(). Five-minute lifetime.
  // A new challenge takes an empty or expired slot first, then the oldest never-used one, and
  // evicts a nonce in active use only when all eight are in use (see nonce_slot_for_challenge_).
  static constexpr uint32_t NONCE_LIFETIME_MS = 300000;
  std::array<DigestNonce, 8> nonces_{};
  uint32_t nonce_serial_{0};
  DigestNonce *find_live_nonce_(const char *value, uint64_t now);
  DigestNonce &nonce_slot_for_challenge_(uint64_t now);
#endif

  const core::NodeDef *nodes_{nullptr};
  size_t node_count_{0};
  const core::ValueDef *value_defs_{nullptr};
  size_t value_count_{0};
  const core::ActionDef *action_defs_{nullptr};
  size_t action_count_{0};

  void *value_entities_[PORTAL_MAX_VALUES]{};
  void *action_entities_[PORTAL_MAX_ACTIONS]{};
#ifdef USE_SELECT
  // Only runtime-owned trait tables need a copy to preserve the setup-time list.
  RAMUniquePtr<const char *[]> select_options_[PORTAL_MAX_ACTIONS]{};
  std::bitset<PORTAL_MAX_ACTIONS> invalid_select_options_;
  std::bitset<PORTAL_MAX_ACTIONS> oversized_select_states_;
#endif
  ActionRuntime action_rt_[PORTAL_MAX_ACTIONS]{};

  // The main loop writes these only for a new generation. The serialized httpd task
  // reads them after publication and stops using them before it requests another generation.
  bool absent_samples_[PORTAL_MAX_NODES]{};
  core::ValueReading readings_[PORTAL_MAX_VALUES]{};
#if PORTAL_TEXT_VALUES > 0
  char sample_text_[PORTAL_TEXT_VALUES * PORTAL_TEXT_MAX]{};
#endif
  ValueRuntime value_runtime_[PORTAL_MAX_VALUES]{};  // entity callbacks and main loop
  core::ActionSample action_samples_[PORTAL_MAX_ACTIONS]{};
  std::bitset<PORTAL_MAX_ACTIONS> sampled_pending_;

  // mutex_ protects live action results and pending slots. The atomic summary allows
  // a pass with no commands to skip locking altogether.
  std::bitset<PORTAL_MAX_ACTIONS> pending_actions_;
  std::atomic<bool> actions_pending_{false};
  std::atomic<uint32_t> requested_gen_{0};
  std::atomic<uint32_t> filled_gen_{0};
  SemaphoreHandle_t sample_ready_{nullptr};

  core::State resolved_states_[PORTAL_MAX_NODES]{};
  uint32_t resolved_ages_[PORTAL_MAX_NODES]{};
  bool resolved_age_known_[PORTAL_MAX_NODES]{};
  core::SeriesElement series_scratch_[core::SERIES_MAX_ELEMENTS]{};  // keeps it off the httpd stack

  core::LinkDef links_[1]{{"wifi_setup", "WiFi setup", "/wifi"}};
  size_t link_count_{0};  // 1 while the access point is active

  uint32_t seq_{1};
  uint32_t last_fingerprint_{0};
  bool have_fingerprint_{false};

  SemaphoreHandle_t mutex_{nullptr};
  char chunk_buf_[core::CHUNK_BYTES]{};  // httpd task only
  char path_buf_[PORTAL_PATH_MAX]{};
  // Longest configured path plus both parameter names, separator, uint32 after, and NUL.
  char query_buf_[PORTAL_PATH_MAX + sizeof("path=&after=4294967295") - 1]{};
  // POST body of the request being handled (httpd task only; one request at a time).
  char body_buf_[core::ACTION_BODY_MAX]{};
  size_t body_total_{0};
  size_t body_stored_{0};
  const AsyncWebServerRequest *body_req_{nullptr};  // request that streamed body_buf_
};

}  // namespace esphome::portal

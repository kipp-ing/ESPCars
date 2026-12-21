#include "portal.h"

#include "esphome/components/network/ip_address.h"
#include "esphome/core/application.h"
#include "esphome/core/hal.h"
#include "esphome/core/helpers.h"
#include "esphome/core/log.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#ifdef USE_SELECT
#include <esp_memory_utils.h>
#endif
#include <freertos/task.h>

namespace esphome::portal {

ESPHOME_LOG_TAG(TAG, "portal");

// Keep GETs public and use portal credentials only for POSTs. The normal base wrapper
// also checks shared credentials, so reuse just its origin policy (including its allowlist).
class PortalOriginGuard final : public web_server_base::internal::GuardMiddlewareHandler {
 public:
  using GuardMiddlewareHandler::GuardMiddlewareHandler;

  void handleRequest(AsyncWebServerRequest *request) override {
    if (!this->check_origin_(request)) {
      ESP_LOGW(TAG, "Rejected request: origin not allowed; no action dispatched");
      request->send(403);
      return;
    }
    this->next_->handleRequest(request);
  }

  void handleBody(AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total) override {
    // Body callbacks run before handleRequest(); do not let rejected requests change buffers.
    if (this->check_origin_(request))
      this->next_->handleBody(request, data, len, index, total);
  }
};

// ---- lifecycle -------------------------------------------------------------------------------

void Portal::setup() {
  this->mutex_ = xSemaphoreCreateMutex();
  if (this->mutex_ == nullptr) {
    this->mark_failed(LOG_STR("Mutex allocation failed"));
    return;
  }
  this->sample_ready_ = xSemaphoreCreateBinary();
  if (this->sample_ready_ == nullptr) {
    this->mark_failed(LOG_STR("Sample semaphore allocation failed"));
    return;
  }
  this->disable_loop();
  const uint32_t setup_ms = millis();
  for (size_t i = 0; i < this->value_count_; i++) {
    auto *entity = this->value_entities_[i];
    if (entity == nullptr)
      continue;
    const auto on_publish = [rt = &this->value_runtime_[i]](const auto &) {
      rt->last_publish_ms = millis();
      rt->ever_published = true;
    };
    const auto bind = [this, i, setup_ms, &on_publish](auto *source) {
      if (source->has_state())
        this->value_runtime_[i] = {setup_ms, true};
      source->add_on_state_callback(on_publish);
    };
    switch (this->value_defs_[i].kind) {
      case core::ReadingKind::READING_KIND_BOOL: {
        // ESPHome skips the plain state callback for a binary sensor's first state (also after an
        // invalidation); the full one sees every change.
        auto *source = static_cast<binary_sensor::BinarySensor *>(entity);
        if (source->has_state())
          this->value_runtime_[i] = {setup_ms, true};
        source->add_full_state_callback([rt = &this->value_runtime_[i]](const auto &, const auto &current) {
          rt->last_publish_ms = millis();
          rt->ever_published = current.has_value();
        });
        break;
      }
      case core::ReadingKind::READING_KIND_TEXT:
        bind(static_cast<text_sensor::TextSensor *>(entity));
        break;
      case core::ReadingKind::READING_KIND_NUMBER:
        bind(static_cast<sensor::Sensor *>(entity));
        break;
    }
  }
#ifdef USE_SELECT
  for (size_t i = 0; i < this->action_count_; i++) {
    if (this->action_defs_[i].control != core::Control::CONTROL_SELECT || this->action_entities_[i] == nullptr)
      continue;
    const auto &options = static_cast<select::Select *>(this->action_entities_[i])->traits.get_options();
    bool valid = true;
    for (const char *option : options) {
      if (option == nullptr || std::strlen(option) >= core::ACTION_TEXT_MAX) {
        valid = false;
        break;
      }
    }
    if (!valid) {
      this->invalid_select_options_.set(i);
      ESP_LOGW(TAG, "Select action %s disabled: options must fit in 63 bytes", this->action_defs_[i].key);
      this->status_set_warning();
      continue;
    }
    auto &sample = this->action_samples_[i];
    sample.option_count = static_cast<uint16_t>(options.size());
    if (options.empty() || (esp_ptr_in_drom(options.data()) && !esp_ptr_external_ram(options.data()))) {
      sample.options = options.data();
    } else {
      // set_options() may free a runtime-owned pointer table. Freeze its entries at setup.
      auto &saved = this->select_options_[i];
      RAMAllocator<const char *> allocator{RAMAllocator<const char *>::ALLOC_INTERNAL};
      saved = allocator.make_unique_array_for_overwrite(options.size());
      if (!saved) {
        this->mark_failed(LOG_STR("Select options allocation failed"));
        return;
      }
      std::copy_n(options.data(), options.size(), saved.get());
      sample.options = saved.get();
    }
  }
#endif
  this->base_->init();
  this->base_->add_handler_without_auth(new PortalOriginGuard(this));
}

void Portal::dump_config() {
  ESP_LOGCONFIG(TAG, "Portal:");
  ESP_LOGCONFIG(TAG, "  Port: %u", static_cast<unsigned>(this->base_->get_port()));
  ESP_LOGCONFIG(TAG, "  Nodes: %u", static_cast<unsigned>(this->node_count_));
  ESP_LOGCONFIG(TAG, "  Values: %u", static_cast<unsigned>(this->value_count_));
  ESP_LOGCONFIG(TAG, "  Actions: %u", static_cast<unsigned>(this->action_count_));
  ESP_LOGCONFIG(TAG, "  Web asset: %u bytes", static_cast<unsigned>(this->web_asset_size_));
  ESP_LOGCONFIG(TAG, "  Auth: %s",
                this->auth_enabled_ ? LOG_STR_LITERAL("Digest (POST actions only)") : LOG_STR_LITERAL("None"));
}

void Portal::loop() {
  const uint32_t requested = this->requested_gen_.load(std::memory_order_acquire);
  if (requested != this->filled_gen_.load(std::memory_order_relaxed)) {
    if (!this->sample_())
      return;
    this->filled_gen_.store(requested, std::memory_order_release);
    xSemaphoreGive(this->sample_ready_);
    if (this->sampled_pending_.any())
      this->run_actions_(this->sampled_pending_);
  } else if (this->actions_pending_.load(std::memory_order_acquire)) {
    if (xSemaphoreTake(this->mutex_, 0) != pdTRUE)
      return;
    const auto pending = this->pending_actions_;
    xSemaphoreGive(this->mutex_);
    this->run_actions_(pending);
  }

  if (!this->actions_pending_.load(std::memory_order_acquire) &&
      this->requested_gen_.load(std::memory_order_acquire) == this->filled_gen_.load(std::memory_order_relaxed))
    this->disable_loop();
}

// ---- sampling (main loop) --------------------------------------------------------------------

void Portal::sample_action_(size_t index, core::ActionSample *out) {
  [[maybe_unused]] void *entity = this->action_entities_[index];
  out->enabled = true;
  out->has_value = false;
  out->has_min = out->has_max = out->has_step = false;
  out->unit = nullptr;
  switch (this->action_defs_[index].control) {
    case core::Control::CONTROL_SWITCH:
#ifdef USE_SWITCH
      if (entity != nullptr) {
        out->has_value = true;
        out->boolean = static_cast<switch_::Switch *>(entity)->state;
      }
#endif
      break;
    case core::Control::CONTROL_BUTTON:
      break;
    case core::Control::CONTROL_SELECT: {
#ifdef USE_SELECT
      bool oversized = false;
      if (entity != nullptr && !this->invalid_select_options_[index]) {
        auto *select = static_cast<select::Select *>(entity);
        auto active = select->active_index();
        if (active.has_value()) {
          const char *option = select->option_at(*active);
          const size_t option_len = option != nullptr ? std::strlen(option) : 0;
          if (option != nullptr && option_len < core::ACTION_TEXT_MAX) {
            std::memcpy(out->text, option, option_len + 1);
            out->has_value = true;
          } else {
            oversized = option != nullptr;
          }
        }
      }
      if (oversized && !this->oversized_select_states_[index]) {
        ESP_LOGW(TAG, "Select action %s disabled: state exceeds 63 bytes", this->action_defs_[index].key);
      }
      this->oversized_select_states_.set(index, oversized);
#endif
      out->enabled = out->has_value;
      break;
    }
    case core::Control::CONTROL_NUMBER:
#ifdef USE_NUMBER
      if (entity != nullptr) {
        const auto *number = static_cast<number::Number *>(entity);
        const auto &traits = number->traits;
        out->has_value = !std::isnan(number->state);
        out->number = number->state;
        out->has_min = !std::isnan(traits.get_min_value());
        out->min = traits.get_min_value();
        out->has_max = !std::isnan(traits.get_max_value());
        out->max = traits.get_max_value();
        out->has_step = !std::isnan(traits.get_step());
        out->step = traits.get_step();
        const auto unit = number->get_unit_of_measurement_ref();
        out->unit = unit.empty() ? nullptr : unit.c_str();
      }
#endif
      out->enabled = out->has_value;
      break;
  }
}

bool Portal::sample_() {
  if (xSemaphoreTake(this->mutex_, 0) != pdTRUE)
    return false;
  this->sampled_pending_ = this->pending_actions_;
  for (size_t i = 0; i < this->action_count_; i++) {
    auto &result = this->action_samples_[i].result;
    result = this->action_result_(i);
    result.age_ms = this->action_rt_[i].result_ms;  // converted to age on httpd
  }
  xSemaphoreGive(this->mutex_);

  // Entity callbacks stamp with millis(), including publishes after the loop start time.
  const uint32_t now = millis();
  for (size_t i = 0; i < this->node_count_; i++)
    this->absent_samples_[i] = core::node_is_absent(this->nodes_[i]);
  for (size_t i = 0; i < this->value_count_; i++) {
    const auto &def = this->value_defs_[i];
    auto &reading = this->readings_[i];
    void *entity = this->value_entities_[i];
    reading.number = 0.0f;
    reading.text_overflow = false;

    bool published = false;
    switch (def.kind) {
      case core::ReadingKind::READING_KIND_BOOL: {
        const auto *source = static_cast<binary_sensor::BinarySensor *>(entity);
        if (source != nullptr && source->has_state()) {
          published = true;
          reading.number = source->state ? 1.0f : 0.0f;
        }
        break;
      }
      case core::ReadingKind::READING_KIND_TEXT: {
#if PORTAL_TEXT_VALUES > 0
        const auto *source = static_cast<text_sensor::TextSensor *>(entity);
        if (source != nullptr && source->has_state()) {
          published = true;
          const auto &state = source->state;
          const size_t max_len = PORTAL_TEXT_MAX - 1;
          const size_t length = state.size();
          reading.text_overflow = length > max_len;
          const size_t copied = reading.text_overflow ? max_len : length;
          auto *text = this->sample_text_ + size_t{def.text_slot} * PORTAL_TEXT_MAX;
          std::memcpy(text, state.data(), copied);
          text[copied] = '\0';
        }
#endif
        break;
      }
      case core::ReadingKind::READING_KIND_NUMBER: {
        const auto *source = static_cast<sensor::Sensor *>(entity);
        if (source != nullptr && source->has_state()) {
          published = true;
          reading.number = source->state;
        }
        break;
      }
    }
    reading.has_value = published;
    reading.age_known = published;

    // The ever_published self-heal covers a value already published before this component's
    // setup() ran (so its callback never fired into us): "first time we notice it" counts as
    // "just published" rather than an inflated age counted from boot.
    auto &rt = this->value_runtime_[i];
    if (published) {
      if (!rt.ever_published) {
        rt.ever_published = true;
        rt.last_publish_ms = now;
      }
      reading.age_ms = now - rt.last_publish_ms;
    } else {
      rt.ever_published = false;
      reading.age_ms = 0;
    }
  }
#ifdef USE_SELECT
  const bool had_oversized_state = this->oversized_select_states_.any();
#endif
  for (size_t i = 0; i < this->action_count_; i++)
    this->sample_action_(i, &this->action_samples_[i]);
#ifdef USE_SELECT
  const bool has_oversized_state = this->oversized_select_states_.any();
  if (has_oversized_state && !had_oversized_state)
    this->status_set_warning();
  if (!has_oversized_state && had_oversized_state && this->invalid_select_options_.none())
    this->status_clear_warning();
#endif
  this->link_count_ = this->ap_active_() ? 1 : 0;
  return true;
}

void Portal::update_seq_(core::Snapshot &snapshot) {
  const uint32_t fp = core::fingerprint(snapshot);
  if (this->have_fingerprint_ && fp != this->last_fingerprint_) {
    this->seq_++;
    if (this->seq_ == 0)
      this->seq_ = 1;
  }
  this->last_fingerprint_ = fp;
  this->have_fingerprint_ = true;
  snapshot.seq = this->seq_;
}

// ---- actions (main loop: the only place an entity is touched) --------------------------------

Portal::ActionCommand Portal::action_command_(size_t index, const core::ActionValue &value) const {
  ActionCommand command;
  switch (value.kind) {
    case core::ValueKind::VALUE_KIND_BOOL:
      command.boolean = value.boolean;
      break;
    case core::ValueKind::VALUE_KIND_NUMBER:
      command.number = value.number;
      break;
    case core::ValueKind::VALUE_KIND_TEXT: {
      const auto &sample = this->action_samples_[index];
      uint16_t option = 0;
      while (option < sample.option_count && std::strcmp(sample.options[option], value.text) != 0)
        ++option;
      command.option = option;
      break;
    }
    case core::ValueKind::VALUE_KIND_NONE:
      break;
  }
  return command;
}

void Portal::store_action_result_(size_t index, const core::ActionOutcome &outcome, ActionCommand command,
                                  uint32_t now) {
  auto &rt = this->action_rt_[index];
  const bool accepted = outcome.verdict == core::Verdict::VERDICT_ACCEPT;
  rt.state = accepted ? core::ActionState::ACTION_STATE_RUNNING : core::ActionState::ACTION_STATE_REFUSED;
  rt.code = outcome.code;
  rt.kind = outcome.value.kind;
  rt.option_encoded = accepted && rt.kind == core::ValueKind::VALUE_KIND_TEXT;
  rt.result_ms = now;
  switch (rt.kind) {
    case core::ValueKind::VALUE_KIND_BOOL:
      rt.result_value.boolean = command.boolean;
      break;
    case core::ValueKind::VALUE_KIND_NUMBER:
      rt.result_value.number = command.number;
      break;
    case core::ValueKind::VALUE_KIND_TEXT:
      if (rt.option_encoded) {
        rt.result_value.option = command.option;
      } else {
        rt.result_value.text[0] = '\0';  // activate the union member before copying
        std::memcpy(rt.result_value.text, outcome.value.text, sizeof(rt.result_value.text));
      }
      break;
    case core::ValueKind::VALUE_KIND_NONE:
      break;
  }
}

core::ActionResult Portal::action_result_(size_t index) const {
  const auto &rt = this->action_rt_[index];
  core::ActionResult result;
  result.state = rt.state;
  result.code = rt.code;
  result.value.kind = rt.kind;
  switch (rt.kind) {
    case core::ValueKind::VALUE_KIND_BOOL:
      result.value.boolean = rt.result_value.boolean;
      break;
    case core::ValueKind::VALUE_KIND_NUMBER:
      result.value.number = rt.result_value.number;
      break;
    case core::ValueKind::VALUE_KIND_TEXT:
      if (rt.option_encoded) {
        const auto *option = this->action_samples_[index].options[rt.result_value.option];
        std::memcpy(result.value.text, option, std::strlen(option) + 1);
      } else {
        std::memcpy(result.value.text, rt.result_value.text, sizeof(result.value.text));
      }
      break;
    case core::ValueKind::VALUE_KIND_NONE:
      break;
  }
  return result;
}

void Portal::run_actions_(const std::bitset<PORTAL_MAX_ACTIONS> &pending) {
  for (size_t i = 0; i < this->action_count_; i++) {
    if (!pending[i])
      continue;
    if (xSemaphoreTake(this->mutex_, 0) != pdTRUE)
      return;
    const ActionCommand value = this->action_rt_[i].pending_value;
    xSemaphoreGive(this->mutex_);

    this->perform_action_(i, value);

    // The entity call above must never repeat, so completion cannot be skipped.
    xSemaphoreTake(this->mutex_, portMAX_DELAY);
    auto &rt = this->action_rt_[i];
    rt.state = core::ActionState::ACTION_STATE_ACCEPTED;
    rt.code = core::ActionCode::ACTION_CODE_APPLIED;
    rt.result_ms = millis();
    this->pending_actions_.reset(i);
    this->actions_pending_.store(this->pending_actions_.any(), std::memory_order_release);
    xSemaphoreGive(this->mutex_);
  }
}

void Portal::perform_action_(size_t index, ActionCommand value) {
  [[maybe_unused]] void *entity = this->action_entities_[index];
  ESP_LOGD(TAG, "Action %s performed", this->action_defs_[index].key);
  switch (this->action_defs_[index].control) {
    case core::Control::CONTROL_SWITCH:
#ifdef USE_SWITCH
      if (entity != nullptr) {
        if (value.boolean) {
          static_cast<switch_::Switch *>(entity)->turn_on();
        } else {
          static_cast<switch_::Switch *>(entity)->turn_off();
        }
      }
#endif
      break;
    case core::Control::CONTROL_BUTTON:
#ifdef USE_BUTTON
      if (entity != nullptr)
        static_cast<button::Button *>(entity)->press();
#endif
      break;
    case core::Control::CONTROL_SELECT:
#ifdef USE_SELECT
      if (entity != nullptr) {
        static_cast<select::Select *>(entity)
            ->make_call()
            .set_option(this->action_samples_[index].options[value.option])
            .perform();
      }
#endif
      break;
    case core::Control::CONTROL_NUMBER:
#ifdef USE_NUMBER
      if (entity != nullptr)
        static_cast<number::Number *>(entity)->make_call().set_value(value.number).perform();
#endif
      break;
  }
}

// ---- request handoff  ------------------------------------------------------------------------

bool Portal::flush_chunk(void *ctx, const char *data, size_t size) {
  return httpd_resp_send_chunk(static_cast<httpd_req_t *>(ctx), data, size) == ESP_OK;
}

bool Portal::request_snapshot_(core::Snapshot *out) {
  if (this->sample_ready_ == nullptr || this->node_count_ == 0)
    return false;

  // A timed-out fill can signal during a later request. Only the matching generation
  // grants access to the snapshot, and stale signals do not extend the wait.
  const uint32_t requested = this->requested_gen_.load(std::memory_order_relaxed) + 1;
  const TickType_t timeout = pdMS_TO_TICKS(100);
  const TickType_t start = xTaskGetTickCount();
  this->requested_gen_.store(requested, std::memory_order_release);
  this->enable_loop_soon_any_context();
  while (this->filled_gen_.load(std::memory_order_acquire) != requested) {
    const TickType_t elapsed = xTaskGetTickCount() - start;
    if (elapsed >= timeout || xSemaphoreTake(this->sample_ready_, timeout - elapsed) != pdTRUE) {
      // The loop can publish the generation before it signals the semaphore.
      if (this->filled_gen_.load(std::memory_order_acquire) != requested)
        return false;
      break;
    }
  }

  const uint32_t now = millis();
  for (size_t i = 0; i < this->action_count_; i++)
    this->action_samples_[i].result.age_ms = now - this->action_samples_[i].result.age_ms;

  out->uptime_ms = now;
  out->identity.board = this->board_;
  out->identity.node_id = this->node_id_;
  out->identity.mac = this->mac_;
  out->identity.build = this->build_;
  out->identity.owns = this->owns_;
  out->identity.owns_count = this->owns_count_;
  out->identity.components = this->components_;
  out->identity.components_count = this->components_count_;
  out->nodes = this->nodes_;
  out->absent_samples = this->absent_samples_;
  out->node_count = this->node_count_;
  out->defs = this->value_defs_;
  out->readings = this->readings_;
#if PORTAL_TEXT_VALUES > 0
  out->texts = this->sample_text_;
#else
  out->texts = nullptr;
#endif
  out->text_stride = PORTAL_TEXT_MAX;
  out->value_count = this->value_count_;
  out->actions = this->action_defs_;
  out->action_samples = this->action_samples_;
  out->action_count = this->action_count_;
  out->links = this->links_;
  out->link_count = this->link_count_;
  out->limits = this->limits_;
  out->limit_count = this->limit_count_;
  return true;
}

// ---- HTTP (httpd task) -----------------------------------------------------------------------

bool Portal::canHandle(AsyncWebServerRequest *request) const {
  httpd_req_t *req = *request;
  if (req->method != HTTP_GET && req->method != HTTP_POST)
    return false;
  return core::match_route(req->method == HTTP_POST, req->uri, this->action_count_ != 0, this->ap_active_()).route !=
         core::Route::ROUTE_NONE;
}

bool Portal::ap_active_() const {
#ifdef USE_CAPTIVE_PORTAL
  return captive_portal::global_captive_portal != nullptr && captive_portal::global_captive_portal->is_active();
#else
  return false;
#endif
}

void Portal::serve_redirect_(httpd_req_t *req) {
#ifdef USE_CAPTIVE_PORTAL
  char ip[network::IP_ADDRESS_BUFFER_SIZE];
  char location[64];
  wifi::global_wifi_component->wifi_soft_ap_ip().str_to(ip);
  snprintf(location, sizeof(location), "http://%s/", ip);
  httpd_resp_set_status(req, "302 Found");
  httpd_resp_set_hdr(req, "Location", location);  // must outlive the send below
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  httpd_resp_send(req, nullptr, 0);
#else
  this->send_status_(req, "404 Not Found");
#endif
}

void Portal::handleBody(AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total) {
  // The server can reuse a request address after an abort. Always restart at index zero.
  if (index == 0 || this->body_req_ != request) {
    this->body_stored_ = 0;
    this->body_req_ = request;
  }
  this->body_total_ = total;
  for (size_t i = 0; i < len && this->body_stored_ < sizeof(this->body_buf_); i++)
    this->body_buf_[this->body_stored_++] = static_cast<char>(data[i]);
}

void Portal::handleRequest(AsyncWebServerRequest *request) {
  httpd_req_t *req = *request;
  const core::RouteMatch route =
      core::match_route(req->method == HTTP_POST, req->uri, this->action_count_ != 0, this->ap_active_());
  switch (route.route) {
    case core::Route::ROUTE_PAGE:
      this->serve_frontend_(req);
      break;
    case core::Route::ROUTE_STATE:
      this->serve_state_(req);
      break;
    case core::Route::ROUTE_ACTION:
      this->serve_action_(request, route);
      break;
    case core::Route::ROUTE_REDIRECT:
      this->serve_redirect_(req);
      break;
    case core::Route::ROUTE_NONE:
      this->send_status_(req, "404 Not Found");
      break;
  }
  this->body_total_ = 0;
  this->body_stored_ = 0;
  this->body_req_ = nullptr;
}

void Portal::send_status_(httpd_req_t *req, const char *status) {
  httpd_resp_set_status(req, status);
  httpd_resp_send(req, nullptr, 0);
}

void Portal::log_stack_([[maybe_unused]] const char *what) {
  ESP_LOGV(TAG, "HTTPD stack high-water mark after %s: %u bytes free", what,
           static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));
}

#ifdef USE_WEBSERVER_AUTH
namespace {
struct DigestFields {
  const char *nonce{nullptr};
  size_t nonce_len{0};
  uint32_t nc{0};
};

enum class DigestParse : uint8_t { DIGEST_PARSE_OK, DIGEST_PARSE_MALFORMED, DIGEST_PARSE_URI_MISMATCH };

// Parse the whole list, rejecting duplicate security fields and ambiguous syntax. The accepted
// values have exactly the same bytes as web_server_idf's digest_param() (no unescaping or trimming).
// Views refer to the caller's Authorization header; nothing is allocated here.
DigestParse parse_digest_fields(const char *header, size_t len, const char *uri, DigestFields *out) {
  if (len < 7 || std::memcmp(header, "Digest ", 7) != 0)
    return DigestParse::DIGEST_PARSE_MALFORMED;
  bool uri_mismatch = false;
  size_t pos = 7;
  unsigned seen = 0;
  while (pos < len) {
    while (pos < len && header[pos] == ' ')
      pos++;
    const size_t key_start = pos;
    while (pos < len && header[pos] != '=' && header[pos] != ',' && header[pos] != ' ')
      pos++;
    const size_t key_len = pos - key_start;
    while (pos < len && header[pos] == ' ')
      pos++;
    if (key_len == 0 || pos == len || header[pos] != '=')
      return DigestParse::DIGEST_PARSE_MALFORMED;
    pos++;
    const bool quoted = pos < len && header[pos] == '"';
    if (quoted)
      pos++;
    const size_t value_start = pos;
    while (pos < len && header[pos] != (quoted ? '"' : ',')) {
      // Escaped quotes are not understood by the upstream parser. Refuse rather than disagree.
      if (header[pos] == '\\' || static_cast<unsigned char>(header[pos]) < 0x20)
        return DigestParse::DIGEST_PARSE_MALFORMED;
      pos++;
    }
    const size_t value_len = pos - value_start;
    if (quoted) {
      if (pos == len || header[pos] != '"')
        return DigestParse::DIGEST_PARSE_MALFORMED;
      pos++;
    }
    const char *key = header + key_start;
    const char *value = header + value_start;
    unsigned field = 0;
    if (key_len == 5 && std::memcmp(key, "nonce", 5) == 0) {
      field = 1;
      out->nonce = value;
      out->nonce_len = value_len;
    } else if (key_len == 3 && std::memcmp(key, "uri", 3) == 0) {
      field = 2;
      // Byte-exact, query string included: the echoed uri is what the hash covers.
      uri_mismatch = value_len != std::strlen(uri) || std::memcmp(value, uri, value_len) != 0;
    } else if (key_len == 2 && std::memcmp(key, "nc", 2) == 0) {
      field = 4;
      if (value_len != 8)
        return DigestParse::DIGEST_PARSE_MALFORMED;
      for (size_t i = 0; i < value_len; i++) {
        const char ch = value[i];
        uint32_t digit;
        if (ch >= '0' && ch <= '9') {
          digit = ch - '0';
        } else if (ch >= 'a' && ch <= 'f') {
          digit = ch - 'a' + 10;
        } else if (ch >= 'A' && ch <= 'F') {
          digit = ch - 'A' + 10;
        } else {
          return DigestParse::DIGEST_PARSE_MALFORMED;
        }
        out->nc = (out->nc << 4) | digit;
      }
      if (out->nc == 0)
        return DigestParse::DIGEST_PARSE_MALFORMED;
    } else if (key_len == 3 && std::memcmp(key, "qop", 3) == 0) {
      field = 8;
      if (value_len != 4 || std::memcmp(value, "auth", 4) != 0)
        return DigestParse::DIGEST_PARSE_MALFORMED;
    }
    if ((seen & field) != 0)
      return DigestParse::DIGEST_PARSE_MALFORMED;
    seen |= field;
    while (pos < len && header[pos] == ' ')
      pos++;
    if (pos < len) {
      if (header[pos] != ',' || pos + 1 == len)  // a trailing comma is malformed too
        return DigestParse::DIGEST_PARSE_MALFORMED;
      pos++;
    }
  }
  if (seen != 15 || out->nonce_len != 32)
    return DigestParse::DIGEST_PARSE_MALFORMED;
  return uri_mismatch ? DigestParse::DIGEST_PARSE_URI_MISMATCH : DigestParse::DIGEST_PARSE_OK;
}
}  // namespace
#endif

/// Every action fails closed without configured/compiled authentication. GETs never call here.
/// Check portal-issued nonce, path and count before asking ESPHome to verify the credential hash.
/// Each refusal of a request that carried an Authorization header logs its reason once at DEBUG;
/// the header-less first leg of every Digest handshake stays silent.
bool Portal::authorized_(AsyncWebServerRequest *request) {
#ifdef USE_WEBSERVER_AUTH
  if (this->auth_enabled_) {
    httpd_req_t *req = *request;
    // The serialized httpd task has no active response writer during header parsing.
    const size_t len = request->get_header_to("Authorization", this->chunk_buf_);
    bool stale = false;
    if (len == SIZE_MAX) {
      ESP_LOGD(TAG, "Action refused: Authorization header too large or unreadable");
    } else if (len != 0) {
      DigestFields fields;
      const DigestParse parsed = parse_digest_fields(this->chunk_buf_, len, req->uri, &fields);
      if (parsed == DigestParse::DIGEST_PARSE_MALFORMED) {
        ESP_LOGD(TAG, "Action refused: Authorization is not a well-formed Digest qop=auth response");
      } else if (parsed == DigestParse::DIGEST_PARSE_URI_MISMATCH) {
        ESP_LOGD(TAG, "Action refused: Digest uri differs from the request target (path-rewriting proxy?)");
      } else {
        DigestNonce *nonce = this->find_live_nonce_(fields.nonce, millis_64());
        if (nonce == nullptr || fields.nc <= nonce->nc) {
          // RFC 7616 §3.3: stale=TRUE only for a valid digest on a refused nonce, so the browser
          // retries with the fresh nonce instead of discarding the user's credentials.
          stale = request->authenticate(this->auth_username_, this->auth_password_);
          ESP_LOGD(TAG, "Action refused: %s%s",
                   nonce == nullptr ? LOG_STR_LITERAL("nonce unknown, expired or evicted")
                                    : LOG_STR_LITERAL("nonce count not increasing"),
                   stale ? LOG_STR_LITERAL("; challenge marked stale") : LOG_STR_LITERAL(""));
        } else if (request->authenticate(this->auth_username_, this->auth_password_)) {
          nonce->nc = fields.nc;  // failed credentials must not consume a counter
          return true;
        } else {
          ESP_LOGD(TAG, "Action refused: Digest credentials do not match");
        }
      }
    }
    this->send_unauthorized_(req, stale);
    return false;
  }
#endif
  this->send_status_(*request, "401 Unauthorized");
  return false;
}

#ifdef USE_WEBSERVER_AUTH
Portal::DigestNonce *Portal::find_live_nonce_(const char *value, uint64_t now) {
  for (auto &nonce : this->nonces_) {
    if (nonce.value[0] != '\0' && now - nonce.issued_ms < NONCE_LIFETIME_MS && std::memcmp(nonce.value, value, 32) == 0)
      return &nonce;
  }
  return nullptr;
}

/// Empty or expired first, then the oldest never-used challenge, then the oldest nonce in use.
/// So unauthenticated requests rotate among unused challenges and cannot evict a live session
/// until every slot holds a nonce that has already granted an action.
Portal::DigestNonce &Portal::nonce_slot_for_challenge_(uint64_t now) {
  DigestNonce *unused = nullptr;
  DigestNonce *used = &this->nonces_[0];
  for (auto &slot : this->nonces_) {
    if (slot.value[0] == '\0' || now - slot.issued_ms >= NONCE_LIFETIME_MS)
      return slot;
    DigestNonce *&oldest = slot.nc == 0 ? unused : used;
    // Age by issue serial, wrap-safe: millis can repeat within one burst of challenges.
    if (oldest == nullptr || this->nonce_serial_ - slot.serial > this->nonce_serial_ - oldest->serial)
      oldest = &slot;
  }
  // Every slot is occupied. Prefer an unused challenge to an active nonce.
  return unused != nullptr ? *unused : *used;
}
#endif

void Portal::send_unauthorized_(httpd_req_t *req, bool stale) {
  // Match web_server_idf's challenge, but remember the nonce and send an empty body.
  static constexpr char STALE[] = ", stale=TRUE";
  static constexpr char FORMAT[] = R"(Digest realm="Login Required", qop="auth", nonce="%s", opaque="%s"%s)";
  uint8_t bytes[16];
  char nonce[33];
  char opaque[33];
  char header[160];
  // Format minus its three %s, plus both hex strings and the stale marker.
  static_assert(sizeof(FORMAT) - 6 + sizeof(nonce) - 1 + sizeof(opaque) - 1 + sizeof(STALE) - 1 <= sizeof(header));

  if (!random_bytes(bytes, sizeof(bytes))) {
    this->send_status_(req, "503 Service Unavailable");
    return;
  }
  format_hex_to(nonce, bytes, sizeof(bytes));
  if (!random_bytes(bytes, sizeof(bytes))) {
    this->send_status_(req, "503 Service Unavailable");
    return;
  }
  format_hex_to(opaque, bytes, sizeof(bytes));
#ifdef USE_WEBSERVER_AUTH
  const uint64_t now = millis_64();
  auto &slot = this->nonce_slot_for_challenge_(now);
  std::memcpy(slot.value, nonce, sizeof(nonce));
  slot.issued_ms = now;
  slot.serial = ++this->nonce_serial_;
  slot.nc = 0;
#endif
  snprintf(header, sizeof(header), FORMAT, nonce, opaque, stale ? STALE : "");
  httpd_resp_set_status(req, "401 Unauthorized");
  httpd_resp_set_hdr(req, "Connection", "keep-alive");
  httpd_resp_set_hdr(req, "WWW-Authenticate", header);  // header must outlive the send below
  httpd_resp_send(req, nullptr, 0);
}

void Portal::serve_state_(httpd_req_t *req) {
  core::Snapshot snapshot{};
  if (!this->request_snapshot_(&snapshot)) {
    this->send_status_(req, "503 Service Unavailable");
    return;
  }

  this->update_seq_(snapshot);
  const size_t query_length = httpd_req_get_url_query_len(req);
  if (query_length >= sizeof(this->query_buf_)) {
    this->send_status_(req, "400 Bad Request");
    return;
  }

  this->path_buf_[0] = '\0';
  bool has_path_param = false;
  char after_buf[16]{};
  bool has_after_param = false;
  uint32_t after_value = 0;

  if (query_length != 0) {
    if (httpd_req_get_url_query_str(req, this->query_buf_, sizeof(this->query_buf_)) != ESP_OK) {
      this->send_status_(req, "400 Bad Request");
      return;
    }
    const esp_err_t path_status =
        httpd_query_key_value(this->query_buf_, "path", this->path_buf_, sizeof(this->path_buf_));
    if (path_status != ESP_OK && path_status != ESP_ERR_NOT_FOUND) {
      this->send_status_(req, "400 Bad Request");
      return;
    }
    has_path_param = path_status == ESP_OK;

    const esp_err_t after_status = httpd_query_key_value(this->query_buf_, "after", after_buf, sizeof(after_buf));
    if (after_status != ESP_OK && after_status != ESP_ERR_NOT_FOUND) {
      this->send_status_(req, "400 Bad Request");
      return;
    }
    has_after_param = after_status == ESP_OK;

    if ((!has_path_param && !has_after_param) || (has_after_param && !core::parse_after(after_buf, &after_value))) {
      this->send_status_(req, "400 Bad Request");
      return;
    }
  }

  // path present and unknown -> 404 BEFORE the after check: a 204 for a path this device does
  // not have would be a lie, and the page's poll falls back to the full tree on 404.
  const char *path = has_path_param ? this->path_buf_ : nullptr;
  if (path != nullptr && !core::has_node(snapshot, path)) {
    this->send_status_(req, "404 Not Found");
    return;
  }
  if (has_after_param && after_value == snapshot.seq) {
    this->send_status_(req, "204 No Content");
    return;
  }

  core::Resolved resolved{this->resolved_states_, this->resolved_ages_, this->resolved_age_known_, this->node_count_,
                          this->series_scratch_};
  core::resolve(snapshot, resolved);

  core::ChunkWriter writer;
  writer.init(this->chunk_buf_, sizeof(this->chunk_buf_), &Portal::flush_chunk, req);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  if (!core::write_envelope(writer, snapshot, resolved, path) || !writer.finish())
    return;
  httpd_resp_send_chunk(req, nullptr, 0);
  this->log_stack_("state");
}

void Portal::serve_frontend_(httpd_req_t *req) {
  if (this->web_asset_ == nullptr || this->web_asset_size_ == 0) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "frontend unavailable");
    return;
  }
  httpd_resp_set_type(req, "text/html; charset=utf-8");
  httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  httpd_resp_set_hdr(req, "X-Content-Type-Options", "nosniff");
  httpd_resp_set_hdr(req, "Content-Security-Policy",
                     "default-src 'self'; style-src 'unsafe-inline'; script-src 'unsafe-inline'; "
                     "connect-src 'self'");
  httpd_resp_send(req, reinterpret_cast<const char *>(this->web_asset_), this->web_asset_size_);
}

void Portal::serve_action_(AsyncWebServerRequest *request, const core::RouteMatch &route) {
  httpd_req_t *req = *request;
  if (!this->authorized_(request))
    return;

  // Resolve node id + key to an action index.
  size_t found = this->action_count_;
  const core::NodeDef *found_node = nullptr;
  for (size_t n = 0; n < this->node_count_ && found == this->action_count_; n++) {
    const core::NodeDef &node = this->nodes_[n];
    if (node.action_count == 0 || std::strlen(node.id) != route.node_len ||
        std::strncmp(node.id, route.node, route.node_len) != 0)
      continue;
    for (uint16_t k = 0; k < node.action_count; k++) {
      const core::ActionDef &def = this->action_defs_[node.action_first + k];
      if (std::strlen(def.key) == route.key_len && std::strncmp(def.key, route.key, route.key_len) == 0) {
        found = node.action_first + k;
        found_node = &node;
        break;
      }
    }
  }
  if (found_node == nullptr) {
    this->send_status_(req, "404 Not Found");
    return;
  }

  const core::ActionDef &def = this->action_defs_[found];
  // Digest views have expired, so the same httpd scratch buffer is free again.
  const size_t type_len = request->get_header_to("Content-Type", this->chunk_buf_);
  if (type_len == SIZE_MAX) {
    this->send_status_(req, "400 Bad Request");
    return;
  }
  const bool is_form = type_len != 0 && std::strstr(this->chunk_buf_, "application/x-www-form-urlencoded") != nullptr;
  // web_server_idf consumes form bodies before dispatch. Only raw bodies reach handleBody().
  std::string form_text;
  bool form_has_value = false;
  if (is_form) {
    form_has_value = request->hasArg("value");
    if (form_has_value)
      form_text = request->arg("value");
  }

  core::Snapshot snapshot{};
  if (!this->request_snapshot_(&snapshot)) {
    this->send_status_(req, "503 Service Unavailable");
    return;
  }
  auto &sample = this->action_samples_[found];
  const bool busy = this->sampled_pending_[found];
  const size_t length = request->contentLength();
  // An aborted upload can leave a valid JSON prefix and an old tail at the same address.
  const bool complete = this->body_req_ == request && this->body_total_ == length && this->body_stored_ == length;
  core::ActionOutcome outcome =
      is_form
          ? core::evaluate_action_text(def, sample, busy, form_has_value, form_text.c_str(), length, form_text.size())
          : core::evaluate_action_json(def, sample, busy, complete ? this->body_buf_ : nullptr, length);

  const bool accepted = outcome.verdict == core::Verdict::VERDICT_ACCEPT;
  ActionCommand command;
  if (accepted || outcome.value.kind != core::ValueKind::VALUE_KIND_TEXT)
    command = this->action_command_(found, outcome.value);

  // The evaluator reads only frozen data. Keep the existing lock-timeout precedence.
  if (xSemaphoreTake(this->mutex_, pdMS_TO_TICKS(200)) != pdTRUE) {
    this->send_status_(req, "503 Service Unavailable");
    return;
  }
  if (outcome.verdict == core::Verdict::VERDICT_BUSY) {
    xSemaphoreGive(this->mutex_);
    this->update_seq_(snapshot);
    httpd_resp_set_status(req, "409 Conflict");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, R"({"error":"busy"})", HTTPD_RESP_USE_STRLEN);
    return;
  }

  const uint32_t now = millis();
  // A refusal evaluated against a pending slot can race its completion. Keep the
  // later completion in live state while returning the verdict for this snapshot.
  if (!busy || this->pending_actions_[found])
    this->store_action_result_(found, outcome, command, now);
  if (accepted) {
    this->action_rt_[found].pending_value = command;
    this->pending_actions_.set(found);
    this->actions_pending_.store(true, std::memory_order_release);
  }
  xSemaphoreGive(this->mutex_);
  if (accepted)
    this->enable_loop_soon_any_context();

  if (outcome.verdict == core::Verdict::VERDICT_REFUSE && outcome.code == core::ActionCode::ACTION_CODE_INVALID_BODY) {
    ESP_LOGW(TAG, "Action %s refused: invalid body; no action dispatched", def.key);
  }

  // A first recorded POST advances the initial no-result sequence even before a GET.
  if (!this->have_fingerprint_)
    this->seq_++;
  const core::ActionResult result{
      accepted ? core::ActionState::ACTION_STATE_RUNNING : core::ActionState::ACTION_STATE_REFUSED, outcome.code, 0,
      outcome.value};
  sample.result = result;
  this->update_seq_(snapshot);
  const uint32_t seq = snapshot.seq;

  const char *status = "400 Bad Request";
  switch (outcome.http) {
    case 202:
      status = "202 Accepted";
      break;
    case 409:
      status = "409 Conflict";
      break;
    case 422:
      status = "422 Unprocessable Entity";
      break;
    default:
      break;
  }
  httpd_resp_set_status(req, status);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  core::ChunkWriter writer;
  writer.init(this->chunk_buf_, sizeof(this->chunk_buf_), &Portal::flush_chunk, req);
  if (!core::detail::write_action_response(writer, seq, found_node->id, def.key, result, def.decimals) ||
      !writer.finish())
    return;
  httpd_resp_send_chunk(req, nullptr, 0);
  this->log_stack_("action");
}

}  // namespace esphome::portal

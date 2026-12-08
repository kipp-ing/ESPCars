#include "linbus.h"
#include "esphome/core/log.h"
#include "esphome/core/gpio.h"
#include "esphome/core/application.h"

#include <cinttypes>

namespace esphome::linbus {

ESPHOME_LOG_TAG(TAG, "linbus");

// Helper to get pin number from GPIOPin
static int get_pin_no(GPIOPin *pin) {
  if (pin == nullptr || !pin->is_internal())
    return -1;
  return ((InternalGPIOPin *) pin)->get_pin();
}

void LinBusComponent::setup() {
  ESP_LOGCONFIG(TAG, "Setting up LIN Bus...");

  // Keep the transceiver disabled while GPIO setup and UART ownership can fail. Write the disabled level
  // before setup() turns the pad into an output, so an inverted CS never drives its enabled level, not even
  // for the microseconds before the first write. ESP-IDF's gpio_config() leaves the output register alone,
  // so the pre-setup write is what the pad drives once it becomes an output; write again after setup() for
  // pins that ignore writes until then. Mirrors ESPHome's GPIOSwitch::setup(), including the held-pad skip.
  if (this->cs_pin_ != nullptr) {
    if (!this->cs_pin_->is_held())
      this->cs_pin_->digital_write(false);
    this->cs_pin_->setup();
    this->cs_pin_->digital_write(false);
  }

  // Configure pins
  if (this->tx_pin_ != nullptr) {
    this->tx_pin_->setup();
  }
  if (this->rx_pin_ != nullptr) {
    this->rx_pin_->setup();
  }

  // Create LINCommunication instance
  int tx_pin = get_pin_no(this->tx_pin_);
  int rx_pin = get_pin_no(this->rx_pin_);

  this->lin_comm_ = new LINCommunication(this->uart_port_, tx_pin, rx_pin);

  // Initialize LIN communication
  esp_err_t err = this->lin_comm_->init(this->mode_, this->baud_rate_, false);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Failed to initialize LIN communication: %d", err);
    delete this->lin_comm_;
    this->lin_comm_ = nullptr;
    this->mark_failed(LOG_STR("LIN communication initialization failed"));
    return;
  }

  // Apply schedule configuration
  for (const auto &item : this->pending_schedule_) {
    this->lin_comm_->commander_add_id_schedule(item.id, item.interval_ms);
  }
  this->pending_schedule_.clear();

  // Apply response configuration
  for (const auto &resp : this->pending_responses_) {
    this->lin_comm_->set_response_data(resp.id, const_cast<uint8_t *>(resp.data.data()), resp.data.size(),
                                       resp.enhanced);
    if (resp.id <= 0x3F)
      this->configured_response_ids_ |= uint64_t{1} << resp.id;
    // Keep the initial checksum preference (including self-test fallback
    // accounting) as before. Only the length is derived from mutable payloads.
    this->lin_comm_->configure_rx_hint(resp.id, 0, resp.enhanced ? 1 : 0);
  }
  this->pending_responses_.clear();

  // Apply explicit per-received-ID hints (rx_ids, on_frame/schedule length + checksum).
  for (const auto &hint : this->pending_rx_hints_) {
    this->lin_comm_->configure_rx_hint(hint.id, hint.length, hint.checksum_mode);
  }
  this->pending_rx_hints_.clear();

  // Enable the built-in loopback self-test if configured (commander + transceiver + pull-up).
  if (this->self_test_) {
    this->lin_comm_->enable_self_test(true);
  }

  // The UART owns TX now. Enable the transceiver before the worker starts, so its first header never goes
  // into a disabled transceiver; if the worker cannot start, disable it again.
  if (this->cs_pin_ != nullptr)
    this->cs_pin_->digital_write(true);
  if (this->lin_comm_->start() != ESP_OK) {
    if (this->cs_pin_ != nullptr)
      this->cs_pin_->digital_write(false);
    delete this->lin_comm_;
    this->lin_comm_ = nullptr;
    this->mark_failed(LOG_STR("LIN UART task creation failed"));
    return;
  }
  ESP_LOGCONFIG(TAG, "LIN Bus setup complete");
}

void LinBusComponent::loop() {
  if (this->lin_comm_ == nullptr)
    return;

  // Process loop-context housekeeping (self-test evaluation and statistics).
  this->lin_comm_->lin_process();
  if (this->lin_comm_->self_test_incomplete())
    this->status_set_warning(LOG_STR("LIN self-test incomplete; test traffic refused"));

  const auto send_failures = this->lin_comm_->get_statistics().commander_send_failures_total;
  if (send_failures != this->last_warned_send_failures_) {
    this->last_warned_send_failures_ = send_failures;
    ESP_LOGW(TAG, "LIN UART transmission failed");
    this->status_set_warning(LOG_STR("LIN UART transmission failed"));
  }

  // Fire on_error once per fault class whose total changed since the last pass, not once per fault (loop runs
  // ~16 ms, so a deliberately induced error lights up within a frame or two). Skipped without on_error.
  if (!this->error_triggers_.empty()) {
    const LinStatistics &est = this->lin_comm_->get_statistics();
    const struct {
      uint32_t cur;
      uint32_t *last;
      const char *kind;
    } checks[] = {
        {est.checksum_errors_total, &this->last_checksum_errors_, "checksum"},
        {est.frame_errors_total, &this->last_frame_errors_, "framing"},
        {est.pid_errors_total, &this->last_pid_errors_, "pid"},
        {est.collisions_total, &this->last_collisions_, "collision"},
        {est.commander_send_failures_total, &this->last_send_failures_, "send"},
        {est.no_responses_total, &this->last_no_responses_, "no_response"},
    };
    for (const auto &c : checks) {
      if (c.cur != *c.last) {
        *c.last = c.cur;
        for (auto *trigger : this->error_triggers_)
          trigger->fire(c.kind);
      }
    }
  }

  // Update sensors and log statistics every 10 seconds
  uint32_t now = App.get_loop_component_start_time();
  if (now - this->last_stats_log_ > 10000) {
    this->last_stats_log_ = now;
    const LinStatistics &stats = this->lin_comm_->get_statistics();

    // Publish sensor values. The counter sensors are STATE_CLASS_TOTAL_INCREASING, so they
    // must be fed the monotonic lifetime totals, not the per-window counters that reset
    // every 10 s (which would look like meter resets to Home Assistant).
    if (this->commander_requests_sensor_)
      this->commander_requests_sensor_->publish_state(stats.commander_requests_total);
    if (this->id_requests_answered_sensor_)
      this->id_requests_answered_sensor_->publish_state(stats.id_requests_answered_total);
    if (this->data_bytes_received_sensor_)
      this->data_bytes_received_sensor_->publish_state(stats.data_bytes_received_total);
    if (this->frames_received_sensor_)
      this->frames_received_sensor_->publish_state(stats.frames_received_total);
    if (this->uart_breaks_sensor_)
      this->uart_breaks_sensor_->publish_state(stats.uart_breaks_total);
    if (this->checksum_errors_sensor_)
      this->checksum_errors_sensor_->publish_state(stats.checksum_errors_total);
    if (this->checksum_fallback_sensor_)
      this->checksum_fallback_sensor_->publish_state(stats.checksum_fallback_total);
    if (this->pid_errors_sensor_)
      this->pid_errors_sensor_->publish_state(stats.pid_errors_total);
    if (this->framing_errors_sensor_)
      this->framing_errors_sensor_->publish_state(stats.frame_errors_total);
    if (this->collisions_sensor_)
      this->collisions_sensor_->publish_state(stats.collisions_total);
    if (this->no_responses_sensor_)
      this->no_responses_sensor_->publish_state(stats.no_responses_total);
    if (this->frames_coalesced_sensor_)
      this->frames_coalesced_sensor_->publish_state(stats.frames_coalesced_total);
    if (this->send_failures_sensor_)
      this->send_failures_sensor_->publish_state(stats.commander_send_failures_total);
    if (this->bus_load_sensor_)
      this->bus_load_sensor_->publish_state(stats.estimated_bus_load_percent);
    if (this->error_rate_sensor_)
      this->error_rate_sensor_->publish_state(stats.error_rate_percent);
    if (this->self_test_pass_sensor_)
      this->self_test_pass_sensor_->publish_state(this->lin_comm_->self_test_passed());

    // "Window" values are counts since the last rollover (esp_timer clock, in lin_process()), not a full 10 s:
    // this log runs on the loop clock and drifts. Bus Load/Error Rate: last completed window; Unique IDs lifetime.
    ESP_LOGI(TAG, "=== LIN Bus Statistics (10s window | lifetime) ===");
    ESP_LOGI(TAG, "Commander Requests: %" PRIu32 " | %" PRIu32, stats.commander_requests_sent,
             stats.commander_requests_total);
    ESP_LOGI(TAG, "ID Answers: %" PRIu32 " | %" PRIu32, stats.id_requests_answered, stats.id_requests_answered_total);
    ESP_LOGI(TAG, "Data Bytes RX: %" PRIu32 " | %" PRIu32, stats.data_bytes_received, stats.data_bytes_received_total);
    ESP_LOGI(TAG, "Frames RX: %" PRIu32 " | %" PRIu32, stats.frames_received, stats.frames_received_total);
    ESP_LOGI(TAG, "Bus Bytes (window): %" PRIu32, stats.total_bus_bytes);
    ESP_LOGI(TAG, "Unique IDs Seen (lifetime): %" PRIu32, stats.unique_ids_seen);
    ESP_LOGI(TAG, "Checksum Errors: %" PRIu32 " | %" PRIu32, stats.checksum_errors, stats.checksum_errors_total);
    ESP_LOGI(TAG, "Send Failures: %" PRIu32 " | %" PRIu32, stats.commander_send_failures,
             stats.commander_send_failures_total);
    // Commander only: with this line every request is accounted for —
    // requests = frames + checksum errors + no responses (+ framing/PID damage).
    ESP_LOGI(TAG, "No Responses: %" PRIu32 " | %" PRIu32, stats.no_responses, stats.no_responses_total);
    ESP_LOGI(TAG, "Framing Errors: %" PRIu32 " | %" PRIu32, stats.frame_errors, stats.frame_errors_total);
    ESP_LOGI(TAG, "PID Errors: %" PRIu32 " | %" PRIu32, stats.pid_errors, stats.pid_errors_total);
    ESP_LOGI(TAG, "Collisions: %" PRIu32 " | %" PRIu32, stats.collisions, stats.collisions_total);
    ESP_LOGI(TAG, "Bus Load: %.1f%%", stats.estimated_bus_load_percent);
    ESP_LOGI(TAG, "Error Rate: %.2f%%", stats.error_rate_percent);
  }

  // Check for new frames and trigger automations
  uint64_t dispatched_ids = 0;
  for (auto *trigger : this->frame_triggers_) {
    uint8_t lin_id = trigger->get_lin_id();
    const uint64_t mask = uint64_t{1} << lin_id;
    if ((dispatched_ids & mask) != 0)
      continue;
    dispatched_ids |= mask;
    LinDiscoveredId frame_data;

    // Get current frame data for this LIN ID
    if (this->lin_comm_->get_response_4id(lin_id, &frame_data)) {
      // Check if this is a new frame (update_count increased)
      auto it = this->last_update_counts_.find(lin_id);
      uint32_t last_count = (it != this->last_update_counts_.end()) ? it->second : 0;

      // Fire on any change, not just an increase: after LRU eviction + rediscovery the
      // discovered-table update_count restarts at 1, which is < a stale high-water mark and
      // would otherwise silence the trigger forever.
      if (frame_data.update_count != last_count) {
        // Frames that arrived between loop iterations were coalesced into this one update —
        // count them so the loss is visible, not silent (H3/N6). Only when the count advanced
        // monotonically (skip the H2 eviction/rediscovery restart, where it drops).
        if (frame_data.update_count > last_count && (frame_data.update_count - last_count) > 1) {
          this->lin_comm_->note_frames_coalesced(frame_data.update_count - last_count - 1);
        }

        // New frame received! Fire the trigger
        std::vector<uint8_t> data_vec(frame_data.data, frame_data.data + frame_data.data_length);
        for (auto *matching : this->frame_triggers_) {
          if (matching->get_lin_id() == lin_id)
            matching->trigger_frame(data_vec, frame_data.data_length);
        }

        // Update last seen count
        this->last_update_counts_[lin_id] = frame_data.update_count;

        ESP_LOGD(TAG, "Fired trigger for LIN ID 0x%02X (count: %" PRIu32 " -> %" PRIu32 ")", lin_id, last_count,
                 frame_data.update_count);
      }
    }
  }
}

void LinBusComponent::dump_config() {
  ESP_LOGCONFIG(TAG, "LIN Bus:");
  ESP_LOGCONFIG(TAG, "  UART Port: %d", this->uart_port_);
  ESP_LOGCONFIG(TAG, "  Baud Rate: %" PRIu32, this->baud_rate_);
  LOG_PIN("  TX Pin: ", this->tx_pin_);
  LOG_PIN("  RX Pin: ", this->rx_pin_);
  LOG_PIN("  CS Pin: ", this->cs_pin_);
  const char *mode_str = this->mode_ == LIN_MODE_COMMANDER   ? "Commander"
                         : this->mode_ == LIN_MODE_RESPONDER ? "Responder"
                                                             : "Listener";
  ESP_LOGCONFIG(TAG, "  Mode: %s", mode_str);
  ESP_LOGCONFIG(TAG, "  Self-Test: %s", this->self_test_ ? LOG_STR_LITERAL("enabled") : LOG_STR_LITERAL("disabled"));
}

void LinBusComponent::add_schedule_item(uint8_t id, uint32_t interval_ms) {
  // Store for later application in setup()
  this->pending_schedule_.push_back({id, interval_ms});
}

void LinBusComponent::add_response(uint8_t id, const std::vector<uint8_t> &data, bool enhanced) {
  // Store for later application in setup()
  this->pending_responses_.push_back({id, data, enhanced});
}

void LinBusComponent::add_rx_hint(uint8_t id, uint8_t length, int8_t checksum_mode) {
  // Store for later application in setup() (the protocol handler exists only after init()).
  this->pending_rx_hints_.push_back({id, length, checksum_mode});
}

void LinBusComponent::run_self_test(bool enable) {
  if (this->lin_comm_ == nullptr) {
    ESP_LOGW(TAG, "Cannot run self-test: LIN communication not initialized");
    return;
  }
  ESP_LOGI(TAG, "%s LIN self-test", enable ? LOG_STR_LITERAL("Starting") : LOG_STR_LITERAL("Stopping"));
  this->lin_comm_->enable_self_test(enable);
  this->status_clear_warning();
}

void LinBusComponent::update_response(uint8_t lin_id, const std::vector<uint8_t> &data) {
  if (this->lin_comm_ == nullptr) {
    ESP_LOGW(TAG, "Cannot update response: LIN communication not initialized");
    return;
  }

  if (lin_id > 0x3F || (this->configured_response_ids_ & (uint64_t{1} << lin_id)) == 0) {
    ESP_LOGE(TAG, "Cannot update response for ID 0x%02X: not configured under responses", lin_id);
    this->status_set_warning(LOG_STR("LIN response update refused"));
    return;
  }

  if (data.size() > 8) {
    ESP_LOGW(TAG, "Cannot update response for ID 0x%02X: data too long (%zu bytes, max 8)", lin_id, data.size());
    this->status_set_warning(LOG_STR("LIN response update refused"));
    return;
  }

  // Update the response data
  bool success =
      this->lin_comm_->set_response_data(lin_id, const_cast<uint8_t *>(data.data()), data.size(), true, true);

  if (success) {
    ESP_LOGD(TAG, "Updated response for LIN ID 0x%02X with %zu bytes", lin_id, data.size());
  } else {
    ESP_LOGW(TAG, "Failed to update response for LIN ID 0x%02X", lin_id);
    this->status_set_warning(LOG_STR("LIN response update refused"));
  }
}

// Statistics getters
uint32_t LinBusComponent::get_commander_requests_sent() const {
  if (this->lin_comm_ == nullptr)
    return 0;
  return this->lin_comm_->get_statistics().commander_requests_sent;
}

uint32_t LinBusComponent::get_id_requests_answered() const {
  if (this->lin_comm_ == nullptr)
    return 0;
  return this->lin_comm_->get_statistics().id_requests_answered;
}

uint32_t LinBusComponent::get_data_bytes_received() const {
  if (this->lin_comm_ == nullptr)
    return 0;
  return this->lin_comm_->get_statistics().data_bytes_received;
}

uint32_t LinBusComponent::get_checksum_errors() const {
  if (this->lin_comm_ == nullptr)
    return 0;
  return this->lin_comm_->get_statistics().checksum_errors;
}

uint32_t LinBusComponent::get_commander_send_failures() const {
  if (this->lin_comm_ == nullptr)
    return 0;
  return this->lin_comm_->get_statistics().commander_send_failures;
}

float LinBusComponent::get_bus_load_percent() const {
  if (this->lin_comm_ == nullptr)
    return 0.0f;
  return this->lin_comm_->get_statistics().estimated_bus_load_percent;
}

float LinBusComponent::get_error_rate_percent() const {
  if (this->lin_comm_ == nullptr)
    return 0.0f;
  return this->lin_comm_->get_statistics().error_rate_percent;
}

}  // namespace esphome::linbus

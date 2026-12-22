#include "linbus.h"

#if defined(ESPT_LATENCY) || defined(ESPT_MEMORY_GAUGE)
#include "esphome/components/loop_metrics/loop_metrics.h"
#endif

#include "esphome/core/log.h"
#include "esphome/core/gpio.h"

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
#ifdef ESPT_MEMORY_GAUGE
  loop_metrics::memory_mark("lin_setup_begin");
#endif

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

  const auto fail_setup = [this](auto reason) {
    delete this->lin_comm_;
    this->lin_comm_ = nullptr;
    this->mark_failed(reason);
  };
  using TableResult = LINCommunication::TableResult;

  // Initialize LIN communication
  esp_err_t err = this->lin_comm_->init(this->mode_, this->baud_rate_, false);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Failed to initialize LIN communication: %d", err);
    fail_setup(LOG_STR("LIN communication initialization failed"));
    return;
  }

#ifdef ESPT_MEMORY_GAUGE
  loop_metrics::memory_mark("lin_uart_ready");
#endif
  // Apply schedule configuration
  for (const auto &item : this->pending_schedule_) {
    const auto result = this->lin_comm_->commander_add_id_schedule(item.id, item.interval_ms);
    if (result != TableResult::OK) {
      fail_setup(result == TableResult::LOCK_BUSY ? LOG_STR("LIN schedule lock busy") : LOG_STR("LIN schedule full"));
      return;
    }
  }
  std::vector<ScheduleItem>{}.swap(this->pending_schedule_);

  // Apply response configuration
  for (const auto &resp : this->pending_responses_) {
    const auto result = this->lin_comm_->set_response_data(resp.id, resp.data.data(), resp.data.size(), resp.enhanced);
    if (result != TableResult::OK) {
      fail_setup(result == TableResult::LOCK_BUSY ? LOG_STR("LIN response lock busy")
                                                  : LOG_STR("LIN response configuration refused"));
      return;
    }
    if (resp.id <= 0x3F)
      this->configured_response_ids_ |= uint64_t{1} << resp.id;
    if (resp.id <= 0x3F && !resp.enhanced)
      this->classic_response_ids_ |= uint64_t{1} << resp.id;
    // Keep the initial checksum preference (including self-test fallback
    // accounting) as before. Only the length is derived from mutable payloads.
    if (!this->lin_comm_->configure_rx_hint(resp.id, 0, resp.enhanced ? 1 : 0)) {
      fail_setup(LOG_STR("LIN response checksum hint refused"));
      return;
    }
  }
  std::vector<ResponseItem>{}.swap(this->pending_responses_);

  // Apply explicit per-received-ID hints (rx_ids, on_frame/schedule length + checksum).
  for (const auto &hint : this->pending_rx_hints_) {
    if (!this->lin_comm_->configure_rx_hint(hint.id, hint.length, hint.checksum_mode)) {
      fail_setup(LOG_STR("LIN RX hint refused"));
      return;
    }
  }
  std::vector<RxHintItem>{}.swap(this->pending_rx_hints_);

  // Enable the built-in loopback self-test if configured (commander + transceiver + pull-up).
  if (this->self_test_) {
    this->lin_comm_->enable_self_test(true);
  }

#ifdef ESPT_MEMORY_GAUGE
  loop_metrics::memory_mark("lin_tables_ready");
#endif
  uint64_t observed_ids = 0;
  for (const auto *trigger : this->frame_triggers_) {
    if (trigger->get_lin_id() <= 0x3F)
      observed_ids |= uint64_t{1} << trigger->get_lin_id();
  }
  this->lin_comm_->set_observed_ids(observed_ids);

  // The UART owns TX now. Enable the transceiver before the worker starts, so its first header never goes
  // into a disabled transceiver; if the worker cannot start, disable it again.
  if (this->cs_pin_ != nullptr)
    this->cs_pin_->digital_write(true);
  if (this->lin_comm_->start() != ESP_OK) {
    if (this->cs_pin_ != nullptr)
      this->cs_pin_->digital_write(false);
    fail_setup(LOG_STR("LIN UART task creation failed"));
    return;
  }
#ifdef ESPT_MEMORY_GAUGE
  loop_metrics::memory_mark("lin_worker_started");
#endif
  this->schedule_statistics_();
}

void LinBusComponent::schedule_statistics_() {
  constexpr uint32_t publish_interval = 10000;
  const uint32_t log_interval = this->stats_log_interval_ms_;
  const uint32_t started = millis();
  // ESPHome's first interval callback can run before a full period has elapsed.
  this->set_interval(publish_interval, [this, started, first = true]() mutable {
    if (first) {
      first = false;
      if (millis() - started < publish_interval)
        return;
    }
    LinStatistics stats{};
    if (!this->lin_comm_->update_statistics(&stats))
      return;
    this->publish_statistics_(stats);
    if (this->stats_log_interval_ms_ == publish_interval)
      this->log_statistics_(stats);
  });
  if (log_interval != 0 && log_interval != publish_interval) {
    this->set_interval(log_interval, [this, started, log_interval, first = true]() mutable {
      if (first) {
        first = false;
        if (millis() - started < log_interval)
          return;
      }
      LinStatistics stats{};
      if (this->lin_comm_->update_statistics(&stats))
        this->log_statistics_(stats);
    });
  }
}

void LinBusComponent::publish_statistics_(const LinStatistics &stats) {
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
}

void LinBusComponent::log_statistics_(const LinStatistics &stats) {
  // Window counters, load and error rate describe the last completed window. Unique IDs are a lifetime count.
  ESP_LOGI(TAG,
           "LIN stats (window|lifetime): req %" PRIu32 "|%" PRIu32 " ans %" PRIu32 "|%" PRIu32 " rx_bytes %" PRIu32
           "|%" PRIu32 " frames %" PRIu32 "|%" PRIu32 " bus_bytes %" PRIu32 " ids %" PRIu32 " csum %" PRIu32 "|%" PRIu32
           " send_fail %" PRIu32 "|%" PRIu32 " no_resp %" PRIu32 "|%" PRIu32 " framing %" PRIu32 "|%" PRIu32
           " pid %" PRIu32 "|%" PRIu32 " coll %" PRIu32 "|%" PRIu32 " load %.1f%% err %.2f%% lock_timeouts %" PRIu32
           "|%" PRIu32 " rx_overflow %" PRIu32 "|%" PRIu32 " truncated_slots %" PRIu32 "|%" PRIu32,
           stats.commander_requests_sent, stats.commander_requests_total, stats.id_requests_answered,
           stats.id_requests_answered_total, stats.data_bytes_received, stats.data_bytes_received_total,
           stats.frames_received, stats.frames_received_total, stats.total_bus_bytes, stats.unique_ids_seen,
           stats.checksum_errors, stats.checksum_errors_total, stats.commander_send_failures,
           stats.commander_send_failures_total, stats.no_responses, stats.no_responses_total, stats.frame_errors,
           stats.frame_errors_total, stats.pid_errors, stats.pid_errors_total, stats.collisions, stats.collisions_total,
           stats.estimated_bus_load_percent, stats.error_rate_percent, stats.lock_timeouts, stats.lock_timeouts_total,
           stats.rx_overflow, stats.rx_overflow_total, stats.truncated_slots, stats.truncated_slots_total);
}

void LinBusComponent::loop() {
  if (this->lin_comm_ == nullptr)
    return;

  // Process loop-context housekeeping (self-test evaluation and statistics).
  LinStatistics stats{};
  const bool have_stats = this->lin_comm_->lin_process(&stats);
  if (have_stats)
    this->dispatch_events_(stats);

  if (this->lin_comm_->self_test_incomplete()) {
    this->status_set_warning(LOG_STR("LIN self-test incomplete"));
  } else if (this->lin_comm_->self_test_stop_pending()) {
    this->status_set_warning(LOG_STR("LIN self-test stop pending"));
  } else if (this->response_update_refused_) {
    this->status_set_warning(LOG_STR("LIN response update refused"));
  } else if (stats.commander_send_failures != 0) {
    this->status_set_warning(LOG_STR("LIN UART transmission failed"));
  } else if (stats.lock_timeouts != 0 || !have_stats || this->lin_comm_->has_pending_lock_timeouts()) {
    this->status_set_warning(LOG_STR("LIN table lock timeouts"));
  } else {
    this->status_clear_warning();
  }
}

void LinBusComponent::dispatch_events_(const LinStatistics &stats) {
  const auto send_failures = stats.commander_send_failures_total;
  if (send_failures != this->last_warned_send_failures_) {
    this->last_warned_send_failures_ = send_failures;
    ESP_LOGW(TAG, "LIN UART transmission failed");
  }

  // Fire on_error once per fault class whose total changed since the last pass, not once per fault (loop runs
  // ~16 ms, so a deliberately induced error lights up within a frame or two). Skipped without on_error.
  if (!this->error_triggers_.empty()) {
    const struct {
      uint32_t cur;
      uint32_t *last;
      const char *kind;
    } checks[] = {
        {stats.checksum_errors_total, &this->last_checksum_errors_, "checksum"},
        {stats.frame_errors_total, &this->last_frame_errors_, "framing"},
        {stats.pid_errors_total, &this->last_pid_errors_, "pid"},
        {stats.collisions_total, &this->last_collisions_, "collision"},
        {stats.commander_send_failures_total, &this->last_send_failures_, "send"},
        {stats.no_responses_total, &this->last_no_responses_, "no_response"},
    };
    for (const auto &c : checks) {
      if (c.cur != *c.last) {
        *c.last = c.cur;
        for (auto *trigger : this->error_triggers_)
          trigger->fire(c.kind);
      }
    }
  }

  if (!this->lin_comm_->take_observe_pending())
    return;

  uint64_t dispatched_ids = 0;
  for (auto *trigger : this->frame_triggers_) {
    uint8_t lin_id = trigger->get_lin_id();
    if (lin_id > 0x3F)
      continue;
    const uint64_t mask = uint64_t{1} << lin_id;
    if ((dispatched_ids & mask) != 0)
      continue;
    dispatched_ids |= mask;
    LinDiscoveredId frame_data;

    // Get current frame data for this LIN ID
    const auto result = this->lin_comm_->get_response_4id(lin_id, &frame_data);
    if (result == LINCommunication::FrameLookup::LOCK_BUSY)
      return;  // The pending observation was rearmed for the next pass.
    if (result == LINCommunication::FrameLookup::FOUND) {
      const uint32_t last_count = trigger->last_update_count_;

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
#ifdef ESPT_LATENCY
        loop_metrics::latency_end(OBSERVE_LATENCY_ENDPOINT, frame_latency_key(lin_id, frame_data.update_count));
#endif
        for (auto *matching : this->frame_triggers_) {
          if (matching->get_lin_id() == lin_id) {
            matching->trigger_frame(data_vec, frame_data.data_length);
            matching->last_update_count_ = frame_data.update_count;
          }
        }

        ESP_LOGV(TAG, "Fired trigger for LIN ID 0x%02X (count: %" PRIu32 " -> %" PRIu32 ")", lin_id, last_count,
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
  this->lin_comm_->enable_self_test(enable);
}

void LinBusComponent::update_response(uint8_t lin_id, const std::vector<uint8_t> &data) {
  if (this->lin_comm_ == nullptr) {
    ESP_LOGW(TAG, "Cannot update response: LIN communication not initialized");
    return;
  }

  if (lin_id > 0x3F || (this->configured_response_ids_ & (uint64_t{1} << lin_id)) == 0) {
    ESP_LOGE(TAG, "Cannot update response for ID 0x%02X: not configured under responses", lin_id);
    this->response_update_refused_ = true;
    return;
  }

  if (data.size() > 8) {
    ESP_LOGW(TAG, "Cannot update response for ID 0x%02X: data too long (%zu bytes, max 8)", lin_id, data.size());
    this->response_update_refused_ = true;
    return;
  }

  using TableResult = LINCommunication::TableResult;
  // The declared checksum, not the table's: a cleared entry has none.
  const bool enhanced = (this->classic_response_ids_ & (uint64_t{1} << lin_id)) == 0;
  const auto result = this->lin_comm_->set_response_data(lin_id, data.data(), data.size(), enhanced);
  this->response_update_refused_ = result != TableResult::OK;
  if (result == TableResult::OK) {
    ESP_LOGD(TAG, "Updated response for LIN ID 0x%02X with %zu bytes", lin_id, data.size());
  } else if (result == TableResult::LOCK_BUSY) {
    ESP_LOGW(TAG, "Failed to update response for LIN ID 0x%02X: lock busy", lin_id);
  } else if (result == TableResult::FULL) {
    ESP_LOGW(TAG, "Failed to update response for LIN ID 0x%02X: response table full", lin_id);
  }
  // set_response_data logs a length conflict after releasing the mutex.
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

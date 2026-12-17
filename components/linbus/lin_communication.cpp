#include "lin_communication.h"
#include "espcars_task_priorities.h"
#include "esphome/core/log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include <cstring>
#include <cstdio>

// Project Headers
#include "lin_serial.h"
#include "lin_protocol_handler.h"

#include <cinttypes>

namespace esphome::linbus {

ESPHOME_LOG_TAG(TAG, "LIN_COMM");

// Keep timing-path diagnostics at VERBOSE so DEBUG adds no logging work.

LINCommunication::LINCommunication(uart_port_t uart_num, int tx_pin, int rx_pin)
    : uart_num_(uart_num), tx_pin_(tx_pin), rx_pin_(rx_pin), mode_(LIN_MODE_LISTENER), baud_rate_(0) {
  // Initialize LinSerial (can be nullptr until init)
  this->lin_serial_ = nullptr;

  // Initialize arrays to zero
  memset(this->schedule_, 0, sizeof(this->schedule_));
  memset(this->responses_, 0, sizeof(this->responses_));
  memset(this->discovered_ids_, 0, sizeof(this->discovered_ids_));
  this->data_mutex_ = xSemaphoreCreateMutex();
}

LINCommunication::~LINCommunication() {
  // Stop the UART event task BEFORE deleting the objects it dereferences, to avoid a
  // use-after-free on the serial/handler pointers.
  if (this->uart_event_task_handle_ != nullptr) {
    vTaskDelete(this->uart_event_task_handle_);
    this->uart_event_task_handle_ = nullptr;
  }
  delete this->lin_protocol_handler_;
  this->lin_protocol_handler_ = nullptr;
  delete this->lin_serial_;
  this->lin_serial_ = nullptr;
  if (this->data_mutex_ != nullptr) {
    vSemaphoreDelete(this->data_mutex_);
    this->data_mutex_ = nullptr;
  }
}

esp_err_t LINCommunication::init(LinMode mode, int baud_rate, bool start_task) {
  if (this->data_mutex_ == nullptr) {
    ESP_LOGE(TAG, "Cannot initialize LIN: mutex allocation failed");
    return ESP_ERR_NO_MEM;
  }
  if (this->is_initialized_) {
    ESP_LOGV(TAG, "LINCommunication is already initialized. Skipping reinitialization.");
    return ESP_ERR_INVALID_STATE;
  }

  if (baud_rate <= 0) {
    ESP_LOGE(TAG, "Invalid baud rate %d", baud_rate);
    return ESP_ERR_INVALID_ARG;
  }

  this->mode_ = mode;
  this->baud_rate_ = baud_rate;

  // Compute the inter-byte timeout BEFORE the event task can run, so the task never
  // latches a 0 -> forced-1-tick queue timeout that chops frames.
  // Approx 3 byte times (10 bits/byte). 3 * 10 * 1e6 / baud
  this->inter_byte_timeout_us_ = (uint32_t) ((3ULL * 10ULL * 1000000ULL) / (uint32_t) this->baud_rate_);

  // Initialize LinSerial. A driver-install failure returns an error to mark_failed()
  // instead of aborting into a bootloop.
  this->lin_serial_ = new LinSerial(this->uart_num_, this->tx_pin_, this->rx_pin_, this->baud_rate_);
  esp_err_t serr = this->lin_serial_->init();
  if (serr != ESP_OK) {
    ESP_LOGE(TAG, "LinSerial init failed: %s", esp_err_to_name(serr));
    delete this->lin_serial_;
    this->lin_serial_ = nullptr;
    return serr;
  }

  // Now create LinProtocolHandler with valid pointers
  this->lin_protocol_handler_ =
      new LinProtocolHandler(this->lin_serial_, this->baud_rate_, this->schedule_, this->discovered_ids_,
                             this->responses_, this->mode_, this->data_mutex_);

  this->is_initialized_ = true;
  return start_task ? this->start() : ESP_OK;
}

esp_err_t LINCommunication::start() {
  if (!this->is_initialized_ || this->task_started_)
    return ESP_ERR_INVALID_STATE;

  // LIN at <=20 kbit/s needs low latency, not maximum priority. Running above esp_timer /
  // Wi-Fi / BT (configMAX_PRIORITIES - 1) can starve the system. Use a high-but-bounded
  // priority instead.
  UBaseType_t task_prio = (configMAX_PRIORITIES > LIN_UART_EVT_PRIORITY + 1) ? LIN_UART_EVT_PRIORITY
                                                                             : (UBaseType_t) (configMAX_PRIORITIES - 2);
  BaseType_t ok = xTaskCreatePinnedToCore(uart_event_task_trampoline, "lin_uart_evt", 4096, this, task_prio,
                                          &this->uart_event_task_handle_, tskNO_AFFINITY);
  if (ok != pdPASS) {
    ESP_LOGE(TAG, "Failed to create UART event task");
    delete this->lin_protocol_handler_;
    this->lin_protocol_handler_ = nullptr;
    delete this->lin_serial_;
    this->lin_serial_ = nullptr;
    vSemaphoreDelete(this->data_mutex_);
    this->data_mutex_ = nullptr;
    this->is_initialized_ = false;
    return ESP_FAIL;
  }
  this->task_started_ = true;

  ESP_LOGV(TAG, "LINCommunication initialized in mode %d at %d baud", this->mode_, this->baud_rate_);

  return ESP_OK;
}

void LINCommunication::uart_event_task_trampoline(void *arg) {
  auto *self = reinterpret_cast<LINCommunication *>(arg);
  if (!self || !self->lin_serial_ || !self->lin_protocol_handler_) {
    vTaskDelete(nullptr);
    return;
  }
  QueueHandle_t q = self->lin_serial_->get_event_queue();
  uart_event_t evt;
  uint8_t buf[32];

  // Convert desired microsecond inter-byte timeout to FreeRTOS ticks. An N-tick
  // xQueueReceive guarantees only N-1 *full* tick periods (it can expire at the very next
  // tick interrupt), so floor at 2 ticks.
  TickType_t wait_ticks = pdMS_TO_TICKS((self->inter_byte_timeout_us_ + 999) / 1000);  // round up to ms
  if (wait_ticks < 2)
    wait_ticks = 2;

  // Feed every byte already sitting in the RX ring buffer through the decoder. The UART
  // driver posts BREAK / error events when the condition is detected on the WIRE, while the
  // bytes that precede it may still sit unread in the ring (evt.size batching, boot
  // backlog). Resyncing the decoder on such an event before draining those bytes latches a
  // permanent skew between the event stream and the byte stream (HW-6b).
  // Draining first keeps the decoder aligned; the in-band 0x00
  // break byte then does the actual framing (A2).
  auto drain_rx = [self, &buf]() {
    for (;;) {
      int r = uart_read_bytes(self->uart_num_, buf, sizeof(buf), 0);
      if (r <= 0)
        break;
      for (int i = 0; i < r; ++i)
        self->lin_protocol_handler_->receive_decode(buf[i], 0);
    }
  };

  // Start from a clean slate: bytes that arrived between driver install and this task
  // starting are a mid-stream fragment at best — discard them so the first event the task
  // acts on refers to data it has actually seen (same HW-6b boot-alignment guard).
  uart_flush_input(self->uart_num_);
  xQueueReset(q);

  for (;;) {
    const bool frame_pending = self->lin_protocol_handler_->frame_pending();
    const TickType_t wait = self->lin_protocol_handler_->event_wait_ticks(wait_ticks);
    const TickType_t wait_start = frame_pending ? xTaskGetTickCount() : 0;
    TickType_t remaining_wait = wait;
    bool received;
    for (;;) {
      received = xQueueReceive(q, &evt, remaining_wait) == pdTRUE;
      if (!received || evt.type != UART_EVENT_MAX || !frame_pending)
        break;
      // A schedule marker is not bus activity. Preserve the active frame's original gap timer.
      const TickType_t elapsed = xTaskGetTickCount() - wait_start;
      remaining_wait = elapsed < wait ? wait - elapsed : 0;
    }
    if (received) {
      switch (evt.type) {
        case UART_DATA: {
          size_t remaining = evt.size;
          while (remaining > 0) {
            size_t to_read = remaining > sizeof(buf) ? sizeof(buf) : remaining;
            int r = uart_read_bytes(self->uart_num_, buf, to_read, 0);
            if (r <= 0)
              break;
            remaining -= (size_t) r;
            for (int i = 0; i < r; ++i) {
              self->lin_protocol_handler_->receive_decode(buf[i], 0);
            }
          }
          break;
        }
        case UART_BREAK:
          // Resync on a hardware BREAK — but only after draining the bytes that preceded it
          // (HW-6b): the event refers to the wire NOW, the decoder to the ring buffer THEN.
          drain_rx();
          self->lin_protocol_handler_->on_uart_break();
          break;
        case UART_FRAME_ERR:
        case UART_PARITY_ERR:
          // Corrupt byte on the wire: drop the in-flight frame and count it, rather than
          // parsing garbage into header states (ghost-header risk).
          // Drain first for the same stream-alignment reason as UART_BREAK (HW-6b).
          drain_rx();
          self->lin_protocol_handler_->on_frame_error();
          break;
        case UART_FIFO_OVF:
        case UART_BUFFER_FULL:
          uart_flush_input(self->uart_num_);
          self->lin_protocol_handler_->on_frame_error();
          break;
        case UART_EVENT_MAX:
          // Schedule mutation: recalculate the wait without granting an extra TX opportunity.
          continue;
        default:
          break;
      }
    } else {
      // Service the active response deadline, inter-byte gap and echo recovery.
      self->lin_protocol_handler_->on_inter_byte_timeout();
    }

    // One commander attempt per UART event or timeout. All TX remains on this task.
    if (self->mode_ == LIN_MODE_COMMANDER) {
      self->lin_protocol_handler_->commander_send();
    }
  }
}

void LINCommunication::set_observed_ids(uint64_t ids) { this->lin_protocol_handler_->set_observed_ids(ids); }

bool LINCommunication::take_observe_pending() { return this->lin_protocol_handler_->take_observe_pending(); }

bool LINCommunication::lin_process() { return this->lin_process(nullptr); }

bool LINCommunication::lin_process(LinStatistics *snapshot) {
  if (this->lin_protocol_handler_ == nullptr)
    return false;

  // Note: the commander schedule is NOT ticked here. Header cadence runs in the UART event
  // task (A5 off-loop tick, see uart_event_task_trampoline), so a blocked main loop never
  // stalls the bus. This call only carries the loop-context housekeeping below.

  // Built-in self test progression. The self-test's scheduled IDs transmit under the
  // off-loop engine automatically (self_test_init_if_needed_() adds them via the mutex-protected
  // schedule API); this tick is observation/evaluation only, so a loop stall can delay the
  // verdict but never the exercised traffic.
  if (this->self_test_enabled_) {
    this->self_test_tick_();
  }

  this->update_statistics(snapshot);
  return true;
}

// A task notification cannot interrupt xQueueReceive. Post a marker on the queue
// being waited on; if it is full, queued UART work already guarantees a wake.
void LINCommunication::wake_schedule_() {
  if (this->uart_event_task_handle_ != nullptr && this->mode_ == LIN_MODE_COMMANDER) {
    uart_event_t event{};
    event.type = UART_EVENT_MAX;
    xQueueSend(this->lin_serial_->get_event_queue(), &event, 0);
  }
}

// commander scheduler functions

bool LINCommunication::commander_add_id_schedule(uint8_t id, uint32_t interval_ms) {
  if (this->data_mutex_ == nullptr || xSemaphoreTake(this->data_mutex_, portMAX_DELAY) != pdTRUE)
    return false;
  // Update existing
  for (auto &schedule : this->schedule_) {
    if (schedule.update_interval == 0)
      continue;  // skip free
    if (schedule.id == id) {
      schedule.update_interval = interval_ms;
      schedule.last_send_time_ms = 0;
      schedule.sent_once = false;
      ESP_LOGV(TAG, "Updated schedule ID 0x%02X interval %" PRIu32 " ms", id, interval_ms);
      if (this->data_mutex_ != nullptr)
        xSemaphoreGive(this->data_mutex_);
      this->wake_schedule_();
      return true;
    }
  }
  // Find free slot
  for (auto &schedule : this->schedule_) {
    if (schedule.update_interval == 0) {
      schedule.id = id;
      schedule.update_interval = interval_ms;
      schedule.last_send_time_ms = 0;
      schedule.sent_once = false;
      ESP_LOGV(TAG, "Added schedule ID 0x%02X interval %" PRIu32 " ms", id, interval_ms);
      if (this->data_mutex_ != nullptr)
        xSemaphoreGive(this->data_mutex_);
      this->wake_schedule_();
      return true;
    }
  }
  ESP_LOGV(TAG, "Schedule full, cannot add ID 0x%02X", id);
  if (this->data_mutex_ != nullptr)
    xSemaphoreGive(this->data_mutex_);
  return false;
}

bool LINCommunication::commander_remove_id_schedule(uint8_t id) {
  if (this->data_mutex_ == nullptr || xSemaphoreTake(this->data_mutex_, portMAX_DELAY) != pdTRUE)
    return false;
  for (auto &schedule : this->schedule_) {
    if (schedule.update_interval == 0)
      continue;
    if (schedule.id == id) {
      schedule.update_interval = 0;  // mark free
      schedule.last_send_time_ms = 0;
      schedule.sent_once = false;
      ESP_LOGV(TAG, "Removed schedule ID 0x%02X", id);
      if (this->data_mutex_ != nullptr)
        xSemaphoreGive(this->data_mutex_);
      return true;
    }
  }
  ESP_LOGV(TAG, "ID 0x%02X not found in schedule", id);
  if (this->data_mutex_ != nullptr)
    xSemaphoreGive(this->data_mutex_);
  return false;
}

// response handling functions
bool LINCommunication::set_response_data(uint8_t id, uint8_t *data, uint8_t data_length, bool enhanced,
                                         bool preserve_existing_checksum) {
  if (id > 0x3F)
    return false;
  if (data_length > LIN_MAX_DATA_SIZE)
    data_length = LIN_MAX_DATA_SIZE;
  if (this->data_mutex_ == nullptr || xSemaphoreTake(this->data_mutex_, portMAX_DELAY) != pdTRUE)
    return false;

  // Explicit LDF/config lengths stay authoritative. A refusal leaves the old
  // publication intact; clearing an entry is always allowed.
  if (data_length != 0 && this->lin_protocol_handler_->rx_length_conflicts(id, data_length)) {
    ESP_LOGW(TAG, "Response length for ID 0x%02X conflicts with explicit RX length", id);
    xSemaphoreGive(this->data_mutex_);
    return false;
  }

  // If caller wants to clear: data_length == 0
  if (data_length == 0) {
    for (auto &response : this->responses_) {
      if (response.data_length == 0)
        continue;
      if (response.id == id) {
        this->lin_protocol_handler_->set_response_length(id, 0);
        response.data_length = 0;  // mark free
        // (optional) zero buffer
        memset(response.response_data, 0, sizeof(response.response_data));
        response.enhanced_checksum = true;
        if (this->data_mutex_ != nullptr)
          xSemaphoreGive(this->data_mutex_);
        return true;
      }
    }
    if (this->data_mutex_ != nullptr)
      xSemaphoreGive(this->data_mutex_);
    return true;  // nothing to clear
  }

  // Update existing
  for (auto &response : this->responses_) {
    if (response.data_length == 0)
      continue;
    if (response.id == id) {
      bool checksum_enhanced = preserve_existing_checksum ? response.enhanced_checksum : enhanced;
      memcpy(response.response_data, data, data_length);
      uint8_t cs = this->lin_protocol_handler_->calculate_checksum(id, data, data_length, checksum_enhanced);
      response.response_data[data_length] = cs;
      response.enhanced_checksum = checksum_enhanced;
      response.data_length = data_length + 1;
      this->lin_protocol_handler_->set_response_length(id, data_length);
      if (this->data_mutex_ != nullptr)
        xSemaphoreGive(this->data_mutex_);
      return true;
    }
  }
  // Find free (data_length == 0)
  for (auto &response : this->responses_) {
    if (response.data_length != 0)
      continue;
    response.id = id;  // keep ID
    memcpy(response.response_data, data, data_length);
    uint8_t cs = this->lin_protocol_handler_->calculate_checksum(id, data, data_length, enhanced);
    response.response_data[data_length] = cs;
    response.enhanced_checksum = enhanced;
    response.data_length = data_length + 1;
    this->lin_protocol_handler_->set_response_length(id, data_length);
    response.last_response_time = 0;
    if (this->data_mutex_ != nullptr)
      xSemaphoreGive(this->data_mutex_);
    return true;
  }
  if (this->data_mutex_ != nullptr)
    xSemaphoreGive(this->data_mutex_);
  return false;  // no free slot
}

void LINCommunication::configure_rx_hint(uint8_t id, uint8_t length, int8_t checksum_mode) {
  if (this->task_started_) {
    ESP_LOGW(TAG, "RX hints must be configured before starting the UART task");
    return;
  }
  if (this->lin_protocol_handler_ == nullptr)
    return;
  if (length > 0)
    this->lin_protocol_handler_->set_rx_expected_length(id, length);
  if (checksum_mode >= 0)
    this->lin_protocol_handler_->set_rx_checksum_mode(id, checksum_mode != 0);
}

void LINCommunication::note_frames_coalesced(uint32_t n) {
  if (this->lin_protocol_handler_ != nullptr)
    this->lin_protocol_handler_->note_coalesced(n);
}

bool LINCommunication::get_response_4id(uint8_t id, LinDiscoveredId *lindata) {
  if (!lindata) {
    return false;
  }
  if (this->data_mutex_ == nullptr || xSemaphoreTake(this->data_mutex_, portMAX_DELAY) != pdTRUE)
    return false;

  // Search for the ID in discovered_ids_ array
  for (const auto &discovered_id : this->discovered_ids_) {
    if (discovered_id.data_length > 0 && discovered_id.id == id) {
      // Found the ID, copy data
      *lindata = discovered_id;
      if (this->data_mutex_ != nullptr)
        xSemaphoreGive(this->data_mutex_);
      return true;
    }
  }

  if (this->data_mutex_ != nullptr)
    xSemaphoreGive(this->data_mutex_);
  return false;
}

void LINCommunication::dump_received_pids_to_log() const {
  if (this->data_mutex_ == nullptr || xSemaphoreTake(this->data_mutex_, portMAX_DELAY) != pdTRUE)
    return;
  ESP_LOGV(TAG, "| %-5s | %-4s | %-3s | %-7s | %-8s | %-24s |", "Idx", "ID", "Len", "Count", "Last(ms)", "Data(hex)");
  ESP_LOGV(TAG, "|-------|------|-----|---------|----------|--------------------------|");
  for (const auto &discovered_id : this->discovered_ids_) {
    if (discovered_id.data_length == 0)
      continue;  // skip free slot (ID may be 0 validly)

    char data_str[3 * LIN_MAX_DATA_SIZE + 1] = {0};
    char *p = data_str;
    for (uint8_t j = 0; j < discovered_id.data_length; ++j) {
      snprintf(p, sizeof(data_str) - (p - data_str), "%02X ", discovered_id.data[j]);
      p += 3;
    }

    ESP_LOGV(TAG, "| %-5zu | 0x%02X | %-3u | %-7" PRIu32 " | %-8" PRId64 " | %-24s |",
             static_cast<size_t>(&discovered_id - this->discovered_ids_), discovered_id.id, discovered_id.data_length,
             discovered_id.update_count, (esp_timer_get_time() - discovered_id.last_update_time) / 1000, data_str);
  }
  if (this->data_mutex_ != nullptr)
    xSemaphoreGive(this->data_mutex_);
}

// TEST stuff

bool LINCommunication::self_test_restore_() {
  if (!this->self_test_initialized_)
    return true;
  if (this->data_mutex_ == nullptr || xSemaphoreTake(this->data_mutex_, portMAX_DELAY) != pdTRUE) {
    ESP_LOGE(TAG, "Self-test restoration could not acquire the TX table mutex");
    return false;
  }
  // Both commander_send() and on_id() hold this mutex through the physical send.
  // After restoration returns no test-only header or response can start sending.
  memcpy(this->schedule_, this->self_test_schedule_backup_, sizeof(this->schedule_));
  memcpy(this->responses_, this->self_test_responses_backup_, sizeof(this->responses_));
  for (uint8_t id = 0; id < 64; ++id) {
    this->lin_protocol_handler_->set_response_length(id, this->self_test_response_lengths_backup_[id]);
    this->lin_protocol_handler_->set_self_test_length(id, 0);
  }
  this->self_test_initialized_ = false;
  this->self_test_enabled_ = false;
  this->self_test_count_ = 0;
  xSemaphoreGive(this->data_mutex_);
  this->wake_schedule_();
  return true;
}

void LINCommunication::enable_self_test(bool enable) {
  if (!enable) {
    if (!this->self_test_restore_())
      return;
    this->self_test_enabled_ = false;
    this->self_test_passed_ = false;
    this->self_test_incomplete_ = false;
    ESP_LOGW(TAG, "LIN self-test stopped; pre-test TX tables restored");
  } else if (!this->self_test_enabled_) {
    this->self_test_passed_ = false;
    this->self_test_incomplete_ = false;
    this->self_test_enabled_ = true;
  }
}

void LINCommunication::self_test_tick_() {
  if (this->mode_ != LIN_MODE_COMMANDER)
    return;
  if (!this->lin_protocol_handler_)
    return;
  if (!this->self_test_initialized_) {
    this->self_test_init_if_needed_();
    return;
  }
  if (this->data_mutex_ == nullptr || xSemaphoreTake(this->data_mutex_, portMAX_DELAY) != pdTRUE)
    return;
  for (size_t i = 0; i < this->self_test_count_; ++i) {
    auto &st = this->self_test_stats_[i];
    for (const auto &discovered_id : this->discovered_ids_) {
      if (discovered_id.data_length == 0)
        continue;
      if (discovered_id.id == st.id) {
        const int64_t t = discovered_id.last_update_time;
        // Compare with the last recorded timestamp so repeated loop passes do not
        // recount a frame or distort its min/max interval.
        if (t != 0 && t != st.last_update_time_us) {
          if (st.first_update_time_us == 0)
            st.first_update_time_us = t;
          if (st.last_update_time_us != 0) {
            const int64_t interval = t - st.last_update_time_us;
            if (st.min_interval_us == 0 || interval < st.min_interval_us)
              st.min_interval_us = interval;
            if (interval > st.max_interval_us)
              st.max_interval_us = interval;
            const int64_t expected_us = (int64_t) st.scheduled_interval_ms * 1000;
            if (interval > (expected_us + expected_us / 2)) {
              st.missed_windows++;
            }
          }
          st.last_update_time_us = t;
          st.seen_updates++;
        }
        break;
      }
    }
  }
  if (this->data_mutex_ != nullptr)
    xSemaphoreGive(this->data_mutex_);
  this->self_test_evaluate_();
}

void LINCommunication::self_test_init_if_needed_() {
  struct CaseDef {
    uint32_t interval_ms;
    uint8_t id;
    uint8_t payload_len;
  };
  static const CaseDef CASES[] = {{120, 0x00, 3}, {150, 0x01, 2}, {180, 0x15, 4}, {200, 0x1F, 8}, {220, 0x3B, 3},
                                  {250, 0x3C, 2}, {280, 0x3D, 2}, {300, 0x3E, 6}, {330, 0x3F, 1}};
  const size_t case_count = sizeof(CASES) / sizeof(CASES[0]);
  static_assert(case_count <= SELF_TEST_MAX_IDS);
  if (this->data_mutex_ == nullptr || xSemaphoreTake(this->data_mutex_, portMAX_DELAY) != pdTRUE) {
    this->self_test_enabled_ = false;
    this->self_test_incomplete_ = true;
    ESP_LOGW(TAG, "LIN self-test INCOMPLETE: no TX table lock; test traffic refused");
    return;
  }
  memcpy(this->self_test_schedule_backup_, this->schedule_, sizeof(this->schedule_));
  memcpy(this->self_test_responses_backup_, this->responses_, sizeof(this->responses_));

  // Temporary test lengths and action edits must not survive the run.
  for (uint8_t id = 0; id < 64; ++id)
    this->self_test_response_lengths_backup_[id] = this->lin_protocol_handler_->get_response_length(id);

  // Install the whole run under the same lock used by every header/response send.
  // On capacity failure roll back BEFORE unlocking, so no partial run reaches the wire.
  for (size_t i = 0; i < case_count; ++i) {
    const auto &c = CASES[i];
    LinScheduleItem *schedule = nullptr;
    for (auto &item : this->schedule_) {
      if (item.update_interval != 0 && item.id == c.id) {
        schedule = &item;
        break;
      }
      if (item.update_interval == 0 && schedule == nullptr)
        schedule = &item;
    }
    LinRespondData *response = nullptr;
    for (auto &item : this->responses_) {
      if (item.data_length != 0 && item.id == c.id) {
        response = &item;
        break;
      }
      if (item.data_length == 0 && response == nullptr)
        response = &item;
    }
    if (schedule == nullptr || response == nullptr) {
      memcpy(this->schedule_, this->self_test_schedule_backup_, sizeof(this->schedule_));
      memcpy(this->responses_, this->self_test_responses_backup_, sizeof(this->responses_));
      this->self_test_enabled_ = false;
      this->self_test_incomplete_ = true;
      xSemaphoreGive(this->data_mutex_);
      ESP_LOGW(TAG, "LIN self-test INCOMPLETE: tables full at ID 0x%02X; test traffic refused", c.id);
      return;
    }
    schedule->id = c.id;
    schedule->update_interval = c.interval_ms;
    schedule->last_send_time_ms = 0;
    schedule->sent_once = false;
    for (uint8_t k = 0; k < c.payload_len; ++k)
      response->response_data[k] = (uint8_t) (0xA0 + c.id + k);
    response->response_data[c.payload_len] =
        this->lin_protocol_handler_->calculate_checksum(c.id, response->response_data, c.payload_len);
    response->id = c.id;
    response->data_length = c.payload_len + 1;
    response->enhanced_checksum = true;
    response->last_response_time = 0;
    this->self_test_stats_[i] = {.id = c.id,
                                 .scheduled_interval_ms = c.interval_ms,
                                 .seen_updates = 0,
                                 .last_update_time_us = 0,
                                 .first_update_time_us = 0,
                                 .missed_windows = 0,
                                 .min_interval_us = 0,
                                 .max_interval_us = 0};
  }
  // Publish framing only after all cases fit, so capacity failure leaves lengths intact.
  for (const auto &c : CASES) {
    this->lin_protocol_handler_->set_response_length(c.id, c.payload_len);
    this->lin_protocol_handler_->set_self_test_length(c.id, c.payload_len);
  }
  this->self_test_count_ = case_count;
  this->self_test_start_time_us_ = esp_timer_get_time();
  this->self_test_last_eval_us_ = 0;
  this->self_test_initialized_ = true;
  xSemaphoreGive(this->data_mutex_);
  this->wake_schedule_();
  ESP_LOGV(TAG, "LIN self-test initialized with %zu IDs", case_count);
}

void LINCommunication::self_test_evaluate_() {
  int64_t elapsed_us = esp_timer_get_time() - this->self_test_start_time_us_;
  if (elapsed_us - this->self_test_last_eval_us_ < 2'000'000)
    return;
  this->self_test_last_eval_us_ = elapsed_us;

  ESP_LOGV(TAG, "---- LIN Self-Test Status (%.2fs) ----", elapsed_us / 1e6f);
  // Installation is atomic: a nonzero count covers every case, including ID 0x00.
  bool all_have_updates = this->self_test_count_ > 0;
  for (size_t i = 0; i < this->self_test_count_; ++i) {
    const auto &st = this->self_test_stats_[i];
    bool pass = st.seen_updates >= 2;
    all_have_updates &= pass;
    ESP_LOGV(TAG, "ID 0x%02X upd=%" PRIu32 " miss=%" PRIu32 " min=%.1fms max=%.1fms exp=%.1fms %s", st.id,
             st.seen_updates, st.missed_windows, st.min_interval_us / 1000.0, st.max_interval_us / 1000.0,
             ((int64_t) st.scheduled_interval_ms * 1000) / 1000.0,
             pass ? LOG_STR_LITERAL("OK") : LOG_STR_LITERAL("WAIT"));
  }
  if (all_have_updates && elapsed_us > 5'000'000) {
    // PASS is a latch, not teardown: the bench observes synthetic traffic until
    // the caller explicitly stops the test with enable_self_test(false).
    this->self_test_passed_ = true;
    ESP_LOGV(TAG, "LIN self-test: BASIC PASS (all IDs active).");
  }
}

// Statistics methods (low overhead wrappers)
const LinStatistics &LINCommunication::get_statistics() const {
  if (this->lin_protocol_handler_) {
    return this->lin_protocol_handler_->get_statistics();
  }
  // Return empty statistics if not initialized
  static LinStatistics empty_stats = {};
  return empty_stats;
}

void LINCommunication::log_statistics() const {
  if (this->lin_protocol_handler_) {
    this->lin_protocol_handler_->log_statistics();
  }
}

void LINCommunication::reset_statistics() {
  if (this->lin_protocol_handler_) {
    this->lin_protocol_handler_->reset_statistics();
  }
}

void LINCommunication::update_statistics() { this->update_statistics(nullptr); }

void LINCommunication::update_statistics(LinStatistics *snapshot) {
  if (this->lin_protocol_handler_) {
    this->lin_protocol_handler_->update_statistics(snapshot);
  }
}

}  // namespace esphome::linbus

#include "lin_protocol_handler.h"
// Third-Party Library Headers
#include "lin_serial.h"        // Explicit include for LinSerial
#include "lin_common.h"        // Explicit include for shared constants
#include "esphome/core/log.h"  // Explicit include for ESP_LOG* macros
#include "esp_timer.h"         // Explicit include for esp_timer_get_time()
#include <cstring>             // For memset

#ifdef ESPT_LATENCY
#include "esphome/components/loop_metrics/loop_metrics.h"
#endif

#include "driver/uart.h"
#include "esphome/core/wake.h"

#include <algorithm>
#include <cinttypes>

namespace esphome::linbus {

ESPHOME_LOG_TAG(TAG, "LinProt");

#ifdef ESPT_LATENCY
namespace {
// The UART event task is the only writer. Mirror on_data's first-free,
// existing-ID and eviction cases to predict the count before publication.
uint32_t next_update_count(const LinDiscoveredId *entries, uint8_t id) {
  for (size_t i = 0; i < LIN_MAX_DISCOVERED_PIDS && entries[i].data_length > 0; ++i) {
    if (entries[i].id == id)
      return entries[i].update_count + 1;
  }
  return 1;
}
}  // namespace
#endif

// Keep timing-path diagnostics at VERBOSE so DEBUG adds no logging work.

LinProtocolHandler::LinProtocolHandler(LinSerial *serial, int baud_rate, LinScheduleItem *schedule,
                                       LinDiscoveredId *discovered_ids, LinRespondData *responses, LinMode mode,
                                       SemaphoreHandle_t data_mutex)
    : serial_(serial),
      baud_rate_(baud_rate),
      mode_(mode),
      data_mutex_(data_mutex),
      state_(READ_STATE_BREAK),
      schedule_(schedule),
      responses_(responses),
      discovered_ids_(discovered_ids) {
  this->byte_time_us_ = 1000000 / this->baud_rate_ * 10;  // 10 bits per byte at 19200 baud ≈ 520us

  // Per-ID RX hints: no length known and no checksum mode declared until config sets them.
  memset(this->rx_expected_len_, 0, sizeof(this->rx_expected_len_));
  memset(this->rx_checksum_mode_, -1, sizeof(this->rx_checksum_mode_));  // 0xFF bytes -> int8_t -1

  // Initialize statistics
  this->reset_statistics_();
}

LinProtocolHandler::~LinProtocolHandler() { ; }

bool LinProtocolHandler::lock_data_(TickType_t timeout) const {
  return this->data_mutex_ != nullptr && xSemaphoreTake(this->data_mutex_, timeout) == pdTRUE;
}

void LinProtocolHandler::unlock_data_() const {
  if (this->data_mutex_ != nullptr) {
    xSemaphoreGive(this->data_mutex_);
  }
}

void LinProtocolHandler::on_id(uint8_t id, int64_t event_time_us, bool bytes_follow) {
  this->response_send_failed_ = false;
  if (!this->serial_ || this->mode_ == LIN_MODE_LISTENER) {
    this->current_frame_bytes_ = this->expected_frame_bytes_(id);
    return;
  }
  if (!this->lock_data_(1)) {
    if (id <= 0x3F && this->get_response_length(id) != 0)
      this->pending_response_lock_skips_.fetch_add(1, std::memory_order_relaxed);
    this->current_frame_bytes_ = -1;  // The slot's mutable length was unavailable.
    return;
  }
  // Snapshot framing and send under the same table lock: a concurrent action
  // must not pair an old length with a newly sized response.
  this->current_frame_bytes_ = this->expected_frame_bytes_(id);
  for (size_t i = 0; i < LIN_MAX_RESPONSES; ++i) {
    if (this->responses_[i].id == id && this->responses_[i].data_length) {
      // Maximum response duration is 1.4 times the nominal wire time. Keep
      // enough of it to transmit the entire payload and checksum after the wait.
      const auto slack_us = (4'000'000U * this->responses_[i].data_length) / this->baud_rate_;
      size_t buffered = 0;
      if (bytes_follow || uart_get_buffered_data_len(this->serial_->get_port(), &buffered) != ESP_OK || buffered != 0 ||
          esp_timer_get_time() - event_time_us > slack_us) {
        this->pending_response_lock_skips_.fetch_add(1, std::memory_order_relaxed);
        this->unlock_data_();
        return;
      }
      if (this->self_test_stop_pending()) {
        this->unlock_data_();
        return;
      }
      if (!this->serial_->write_bytes(this->responses_[i].response_data, this->responses_[i].data_length)) {
        this->response_send_failed_ = true;
        this->statistics_.commander_send_failures++;
        this->statistics_.commander_send_failures_total++;
        this->unlock_data_();
        return;
      }

      // Update statistics - ID request answered
      this->statistics_.id_requests_answered++;
      this->statistics_.id_requests_answered_total++;

      // Copy the just-written bytes before releasing the table mutex: an action
      // may replace the response afterwards. The echo FIFO remains worker-owned;
      // collision deltas are retained independently of table-lock contention.
      uint8_t echo_len = this->responses_[i].data_length;
      uint8_t echo_bytes[LIN_MAX_DATA_SIZE + 1];
      memcpy(echo_bytes, this->responses_[i].response_data, echo_len);
      this->unlock_data_();

      this->echo_begin_tx_();
      for (uint8_t k = 0; k < echo_len; ++k)
        this->echo_push_(echo_bytes[k]);
      return;
    }
  }
  this->unlock_data_();
}

void LinProtocolHandler::on_data(uint8_t pid, const uint8_t *data, size_t len) {
  // Per-frame hot path (event task): no logging here (N7); counters carry the observability.
  if (len == 0 || len > 16)
    return;

  if (!this->lock_data_(std::max<TickType_t>(1, pdMS_TO_TICKS(5)))) {
    this->pending_rx_lock_drops_.fetch_add(1, std::memory_order_relaxed);
    return;
  }

  // Update statistics - data received
  this->statistics_.data_bytes_received += len;
  this->statistics_.data_bytes_received_total += len;
  this->statistics_.total_bus_bytes += len;

  // Track unique IDs
  uint8_t id = pid & 0x3F;
  if (!(this->unique_id_tracker_[id / 8] & (1 << (id % 8)))) {
    this->unique_id_tracker_[id / 8] |= (1 << (id % 8));
    this->statistics_.unique_ids_seen++;
  }

  // Preferred checksum mode: the checksum type is a *static per-ID property* (defined in the
  // LDF), not a function of who transmits it. Prefer an explicitly declared RX mode (rx_ids /
  // on_frame checksum, spec C2/B6); otherwise infer it from the response this node publishes
  // for the ID; otherwise default enhanced. If the preferred mode fails we retry the other
  // mode instead of dropping the frame, so a listener/sniffer still receives classic (LIN 1.x)
  // traffic it never transmits — counted as checksum_fallback.
  bool enhanced_checksum = true;
  int8_t declared_mode = this->rx_checksum_mode_[id & 0x3F];
  if (declared_mode >= 0) {
    enhanced_checksum = (declared_mode != 0);
  } else {
    for (size_t i = 0; i < LIN_MAX_RESPONSES; ++i) {
      if (this->responses_[i].id == id && this->responses_[i].data_length) {
        enhanced_checksum = this->responses_[i].enhanced_checksum;
        break;
      }
    }
  }

  uint8_t expected_checksum = this->calculate_checksum(pid, data, len - 1, enhanced_checksum);
  if (data[len - 1] != expected_checksum) {
    uint8_t alt_checksum = this->calculate_checksum(pid, data, len - 1, !enhanced_checksum);
    if (data[len - 1] == alt_checksum) {
      // Accept, but record that we needed the other checksum mode.
      this->statistics_.checksum_fallback++;
      this->statistics_.checksum_fallback_total++;
    } else {
      this->statistics_.checksum_errors++;
      this->statistics_.checksum_errors_total++;
      this->unlock_data_();
      return;
    }
  }

  // Frame accepted (checksum valid under the preferred or fallback mode).
  this->statistics_.frames_received++;
  this->statistics_.frames_received_total++;

#ifdef ESPT_LATENCY
  const uint32_t key = frame_latency_key(id, next_update_count(this->discovered_ids_, id));
  loop_metrics::latency_end(RESPONSE_LATENCY_ENDPOINT, key);
  loop_metrics::latency_start(OBSERVE_LATENCY_ENDPOINT, key);
#endif

  // Prefer the existing entry or first free slot, otherwise overwrite the oldest.
  size_t slot = 0;
  int64_t oldest_time = INT64_MAX;
  for (size_t i = 0; i < LIN_MAX_DISCOVERED_PIDS; ++i) {
    const auto &entry = this->discovered_ids_[i];
    if (entry.data_length == 0 || entry.id == id) {
      slot = i;
      break;
    }
    if (entry.last_update_time < oldest_time) {
      oldest_time = entry.last_update_time;
      slot = i;
    }
  }

  auto &entry = this->discovered_ids_[slot];
  const size_t copy_len = std::min(len - 1, size_t{LIN_MAX_DATA_SIZE});
  entry.update_count = entry.data_length != 0 && entry.id == id ? entry.update_count + 1 : 1;
  entry.id = id;
  memcpy(entry.data, data, copy_len);
  entry.data_length = copy_len;
  entry.last_update_time = esp_timer_get_time();
  this->unlock_data_();

  // Publish pending after unlocking. An atomic exchange keeps this edge indivisible from the loop clear.
  if ((this->observed_ids_ & (uint64_t{1} << id)) != 0 &&
      this->observe_pending_.exchange(1, std::memory_order_release) == 0) {
    wake_loop_threadsafe();
  }
}

TickType_t LinProtocolHandler::event_wait_ticks(TickType_t inter_byte_ticks) const {
  // A successful local header queues echo immediately; its decoded PID opens DATA.
  if (this->frame_pending())
    return inter_byte_ticks;
  if (this->mode_ != LIN_MODE_COMMANDER || this->self_test_stop_pending())
    return portMAX_DELAY;
  if (this->schedule_lock_skipped_ || !this->lock_data_(0))
    return 1;

  uint32_t wait_ms = 1000;
  const auto now_ms = static_cast<uint32_t>(esp_timer_get_time() / 1000);
  for (size_t i = 0; i < LIN_MAX_ID_RQ_COUNT; ++i) {
    const auto &slot = this->schedule_[i];
    if (slot.update_interval == 0)
      continue;
    const uint32_t elapsed_ms = now_ms - slot.last_send_time_ms;
    if (!slot.sent_once || elapsed_ms >= slot.update_interval) {
      wait_ms = 0;
      break;
    }
    wait_ms = std::min(wait_ms, slot.update_interval - elapsed_ms);
  }
  this->unlock_data_();
  return std::max<TickType_t>(1, pdMS_TO_TICKS(wait_ms));
}

// Header and response TX run on the same UART event task. A contended table
// mutex leaves every slot due and makes the next idle wait one tick.
uint8_t LinProtocolHandler::commander_send() {
  this->schedule_lock_skipped_ = false;
  if (this->mode_ != LIN_MODE_COMMANDER || this->frame_pending() || this->self_test_stop_pending())
    return 0;
  if (!this->lock_data_(0)) {
    this->schedule_lock_skipped_ = true;
    return 0;
  }
  // Unsigned millis with wrap-safe subtraction: no int32 overflow at ~24.8 days.
  uint32_t current_time_ms = (uint32_t) (esp_timer_get_time() / 1000);
  for (size_t k = 0; k < LIN_MAX_ID_RQ_COUNT; k++) {
    // Rotating scan start: resume after the last-sent slot so an always-due short interval
    // in a low slot cannot starve later slots.
    size_t i = (this->schedule_scan_next_ + k) % LIN_MAX_ID_RQ_COUNT;
    if (this->schedule_[i].update_interval == 0)
      continue;  // free slot sentinel

    uint32_t elapsed_ms = current_time_ms - this->schedule_[i].last_send_time_ms;
    if (!this->schedule_[i].sent_once || elapsed_ms >= this->schedule_[i].update_interval) {
      if (!this->is_bus_idle(3) || this->self_test_stop_pending()) {
        this->unlock_data_();
        return 0;
      }

      uint8_t id = this->schedule_[i].id;
      bool sent = false;
      if (this->serial_) {
        sent = this->serial_->send_break();
        if (sent) {
          uint8_t sync = 0x55;
          sent = this->serial_->write_bytes(&sync, 1);
        }
        if (sent) {
          // Only after a written sync: a PID without it would put a malformed header on the wire.
          uint8_t pid = this->calculate_pid_(id);
          sent = this->serial_->write_bytes(&pid, 1);
        }
      }
      if (sent) {
        // Update statistics - commander request sent
        this->statistics_.commander_requests_sent++;
        this->statistics_.commander_requests_total++;
      } else {
        // Update statistics - real commander send failure (TX error/timeout)
        this->statistics_.commander_send_failures++;
        this->statistics_.commander_send_failures_total++;
      }
      auto &slot = this->schedule_[i];
      // Preserve phase only while the attempt is less than half an interval late.
      // Reanchor later attempts so the next deadline leaves room for another frame.
      if (!slot.sent_once || elapsed_ms - slot.update_interval >= slot.update_interval / 2) {
        slot.last_send_time_ms = current_time_ms;
      } else {
        slot.last_send_time_ms += slot.update_interval;
      }
      slot.sent_once = true;
      this->schedule_scan_next_ = (i + 1) % LIN_MAX_ID_RQ_COUNT;
      this->unlock_data_();
      // Register the header's echo expectation (A6) — outside the lock, see on_id(). Only on a
      // successful send: a failed TX is already counted as send_failure, and whatever fragment
      // reached the wire passes as foreign traffic rather than faking a collision.
      if (sent) {
        this->echo_begin_tx_();
        this->echo_push_(ECHO_BREAK);
        this->echo_push_(0x55);
        this->echo_push_(this->calculate_pid_(id));
      }
      return sent ? id : 0;
    }
  }
  this->unlock_data_();
  return 0;
}

// Accept PID (with parity) or raw ID. Always mask to 6-bit ID
// and only include PID in checksum for enhanced frames (non-diagnostic).
uint8_t LinProtocolHandler::calculate_checksum(uint8_t pid_or_id, const uint8_t *data, size_t len, bool enhanced) {
  uint8_t id = pid_or_id & 0x3F;  // 6-bit ID
  uint16_t sum = 0;

  // Enhanced checksum (LIN 2.x): include protected identifier (with parity)
  // Classic checksum: data bytes only.
  // Diagnostic frames (0x3C, 0x3D) ALWAYS use classic checksum.
  if (enhanced && id != 0x3C && id != 0x3D) {
    // Use canonical PID value (rebuild from ID) to avoid parity inconsistencies
    uint8_t pid = this->calculate_pid_(id);
    sum += pid;
  }

  for (size_t i = 0; i < len; ++i) {
    sum += data[i];
  }

  // Fold carries
  while (sum > 0xFF) {
    sum = (sum & 0xFF) + (sum >> 8);
  }
  return (uint8_t) (~sum);
}

void inline LinProtocolHandler::reset_decode_state_() { this->state_ = READ_STATE_BREAK; }

void LinProtocolHandler::set_rx_expected_length(uint8_t id, uint8_t len) {
  if ((id & 0x3F) != id)
    return;
  if (len > LIN_MAX_DATA_SIZE)
    len = LIN_MAX_DATA_SIZE;
  this->rx_expected_len_[id] = len;
}

void LinProtocolHandler::set_rx_checksum_mode(uint8_t id, bool enhanced) {
  if ((id & 0x3F) != id)
    return;
  this->rx_checksum_mode_[id] = enhanced ? 1 : 0;
}

int LinProtocolHandler::expected_frame_bytes_(uint8_t id) const {
  uint8_t len = this->self_test_lengths_[id & 0x3F];
  if (len == 0)
    len = this->rx_expected_len_[id & 0x3F];
  if (len == 0)
    len = this->get_response_length(id & 0x3F);
  if (len == 0)
    return -1;                       // unknown -> caller uses the inter-byte-timeout fallback
  return static_cast<int>(len) + 1;  // payload + checksum byte
}

void LinProtocolHandler::note_coalesced(uint32_t n) {
  if (n == 0)
    return;
  this->pending_coalesced_.fetch_add(n, std::memory_order_relaxed);
}

// --- TX-readback collision detection (A6/N5/B9) — see the header for the context/locking
// contract. The FIFO is only ever touched from the UART event task. ---

void LinProtocolHandler::echo_count_collision_() { this->pending_collisions_.fetch_add(1, std::memory_order_relaxed); }

void LinProtocolHandler::note_empty_slot_() {
  if (this->mode_ != LIN_MODE_COMMANDER) {
    this->pending_truncated_slots_.fetch_add(1, std::memory_order_relaxed);
  } else if (!this->response_send_failed_) {
    this->pending_no_responses_.fetch_add(1, std::memory_order_relaxed);
  }
}

void LinProtocolHandler::echo_begin_tx_() {
  // Leftover expectations at the start of a new TX mean the previous echo never fully
  // returned although the write succeeded — count ONE collision and start clean (N6: one
  // cause, one counter; the inter-byte timeout usually catches this first).
  if (this->echo_count_ > 0) {
    this->echo_count_collision_();
    this->echo_clear_();
  }
}

void LinProtocolHandler::echo_push_(uint16_t v) {
  if (this->echo_count_ >= ECHO_FIFO_SIZE) {
    // Cannot happen (header 3 + max response 9 ≤ 16) — defensive guard, never wedge (N3).
    this->echo_count_collision_();
    this->echo_clear_();
  }
  this->echo_fifo_[(this->echo_head_ + this->echo_count_) % ECHO_FIFO_SIZE] = v;
  this->echo_count_++;
}

void LinProtocolHandler::echo_compare_(uint8_t readbyte) {
  uint16_t front = this->echo_front_();
  if (front == ECHO_BREAK) {
    // Our own break echoes as a bare 0x00 data byte on this silicon (HW-0b). Anything else
    // while we drove the bus dominant means another node overdrove us.
    this->echo_pop_();
    if (readbyte != 0x00)
      this->echo_count_collision_();
    return;
  }
  if (front == 0x55 && readbyte == 0x00) {
    // A UART_BREAK event may already have consumed the break marker (HW-0c) while the
    // break's 0x00 data byte still trails in. Tolerate without popping — mirrors the
    // decoder's stray-0x00-in-SYNC tolerance (B3).
    return;
  }
  this->echo_pop_();
  if (readbyte != (uint8_t) front)
    this->echo_count_collision_();
}

void LinProtocolHandler::finalize_slot_() {
  if (this->current_data_count_ >= 2) {
    this->on_data(this->current_pid_with_parity_, this->current_data_, this->current_data_count_);
  } else {
    this->note_empty_slot_();
  }
  this->reset_decode_state_();
}

void LinProtocolHandler::on_inter_byte_timeout() {
  // Close unanswered slots after the first gap so the next header can resync.
  // Check a started, known-length response's budget only after queue silence:
  // task read times can lag wire arrivals when response bytes are already buffered.
  if (this->state_ == READ_STATE_DATA && (this->current_frame_bytes_ < 0 || this->current_data_count_ == 0 ||
                                          esp_timer_get_time() >= this->response_deadline_us_)) {
    this->finalize_slot_();
  }
  // A6 desync recovery: expectations still queued after an idle gap mean our echo never
  // arrived (bus held dominant / overdriven end-to-end) -> one collision, start clean.
  if (this->echo_count_ > 0) {
    this->echo_count_collision_();
    this->echo_clear_();
  }
}

void LinProtocolHandler::on_uart_break() {
  // A6: a genuine external-style break can surface as the UART_BREAK event instead of a
  // 0x00 data byte (HW-0c) — if we are expecting our own break's echo, this event is it.
  if (this->echo_count_ > 0 && this->echo_front_() == ECHO_BREAK)
    this->echo_pop_();
  // A hardware BREAK deterministically ends the previous frame slot and starts a new
  // header. Finalize any complete pending frame, then wait for the sync byte. This is the
  // authoritative resync and removes the "ghost header" collision risk.
  if (this->state_ == READ_STATE_DATA)
    this->finalize_slot_();
  this->current_data_count_ = 0;
  this->state_ = READ_STATE_SYNC;  // expect 0x55 next; a stray 0x00 break byte is tolerated in SYNC
  this->last_bus_activity_us_ = esp_timer_get_time();
  // Count that the driver actually delivered a UART_BREAK event. On the C6 self-loopback this
  // stays 0 (the break arrives as a 0x00 data byte, HW-0b); a climbing count on a two-node bus
  // answers HW-0c — a genuine external break does raise the event. Retain the
  // delta even if the control loop currently owns the table mutex.
  this->pending_uart_breaks_.fetch_add(1, std::memory_order_relaxed);
}

void LinProtocolHandler::on_frame_error() {
  this->pending_frame_errors_.fetch_add(1, std::memory_order_relaxed);
  this->recover_frame_error_();
}

void LinProtocolHandler::recover_frame_error_() {
  // A6: corrupted wire state — drop any echo expectations silently; frame_errors (below)
  // already counts this fault, and double-counting it as a collision would blur the N6
  // taxonomy.
  this->echo_clear_();
  // Event-order robustness (N3/B3): a UART_FRAME_ERR can *trail* the very break that
  // on_uart_break() just resynced on (a real 13-bit break violates framing). If we are already
  // waiting for the sync byte, keep waiting — do not bounce back to BREAK and swallow the
  // following 0x55. In any other state, drop the in-flight frame and resync from scratch;
  // a corrupt byte must never be finalized into a frame.
  if (this->state_ != READ_STATE_SYNC) {
    this->reset_decode_state_();  // -> BREAK; partial data is discarded on the next break byte
  }
}

void LinProtocolHandler::on_rx_overflow() {
  this->pending_rx_overflow_.fetch_add(1, std::memory_order_relaxed);
  this->recover_frame_error_();
}

LinReadState LinProtocolHandler::receive_decode(uint8_t readbyte, uint8_t command, int64_t event_time_us,
                                                bool bytes_follow) {
  // Called from the UART event task with each received byte (command = 0). Not an ISR, but
  // still the per-byte hot path: no logging or heap allocation. Only the PID
  // and finalized-data handlers may wait briefly for the table mutex.

  if (command == 0) {
    this->last_bus_activity_us_ = esp_timer_get_time();
    // TX readback (A6/N5): if we are expecting our own echo, compare-and-consume first. The
    // byte then ALWAYS continues through the state machine below — a mismatch counts a
    // collision but never corrupts decode state (B9). Empty FIFO (foreign traffic, the
    // steady listener/responder-idle path) costs one comparison.
    if (this->echo_count_ > 0)
      this->echo_compare_(readbyte);
  }

  switch (this->state_) {
    case READ_STATE_DATA: {
      if (command != 0)
        break;
      if (this->current_data_count_ >= LIN_MAX_DATA_SIZE + 1) {
        // The extra byte can be the next header's in-band break.
        this->finalize_slot_();
      } else {
        this->current_data_[this->current_data_count_++] = readbyte;
        // A known-length response closes here on its checksum. Only the
        // timeout path checks the PID-relative budget.
        const int expect = this->current_frame_bytes_;
        if (expect > 0 && static_cast<int>(this->current_data_count_) >= expect)
          this->finalize_slot_();
        break;
      }
    }
      [[fallthrough]];
    case READ_STATE_BREAK:
      this->current_data_count_ = 0;  // init for later data receive
      if (readbyte == 0x00) {         // LIN_BREAK
        this->state_ = READ_STATE_SYNC;
      }
      break;
    case READ_STATE_SYNC:
      if (readbyte == 0x55) {  // LIN_SYNC
        this->state_ = READ_STATE_SID;
      } else if (readbyte == 0x00) {
        // Stray break byte before sync (e.g. after on_uart_break() resync): keep waiting for 0x55.
      } else {
        this->state_ = READ_STATE_BREAK;
      }
      break;
    case READ_STATE_SID: {
      // Accept any PID (0..63 with parity)
      uint8_t pid = readbyte;
      uint8_t id = pid & 0x3F;
      if (this->calculate_pid_(id) == pid) {
        this->current_pid_with_parity_ = pid;
        this->current_id_ = id;

#ifdef ESPT_LATENCY
        const uint32_t key = frame_latency_key(id, next_update_count(this->discovered_ids_, id));
        loop_metrics::latency_start(RESPONSE_LATENCY_ENDPOINT, key);
#endif

        // Immediately transmit response (first data byte timing critical)
        this->on_id(id, event_time_us, bytes_follow);
        if (this->current_frame_bytes_ > 0) {
          // LIN 2.2A response maximum: 1.4 × 10 bits per response byte, including checksum.
          const auto baud = static_cast<uint32_t>(this->baud_rate_);
          const uint32_t budget_numerator = 14'000'000U * static_cast<uint32_t>(this->current_frame_bytes_);
          const uint32_t budget_us = (budget_numerator + baud - 1) / baud;
          this->response_deadline_us_ = this->last_bus_activity_us_ + budget_us;
        }

        // Enter data phase to capture response (including our own echo HW loops back)
        this->current_data_count_ = 0;
        this->state_ = READ_STATE_DATA;
      } else {
        // Parity error -> reset
        this->pending_pid_errors_.fetch_add(1, std::memory_order_relaxed);
        this->state_ = READ_STATE_BREAK;
      }
      // Account after response TX to keep diagnostics off its latency path.
      // Local echoes and foreign headers use this same observation point.
      this->pending_header_bytes_.fetch_add(3, std::memory_order_relaxed);
      break;
    }

    default:
      this->reset_decode_state_();
      break;
  }
  return this->state_;
}

// Helper: check bus idle (driver-only)
bool LinProtocolHandler::is_bus_idle(uint32_t required_idle_bits) {
  if (required_idle_bits == 0)
    required_idle_bits = 3;
  int64_t now = esp_timer_get_time();
  int64_t bit_time_us = (this->baud_rate_ > 0) ? (1000000LL / this->baud_rate_) : 52;
  int64_t needed_us = (int64_t) required_idle_bits * bit_time_us;

  if (this->state_ == READ_STATE_DATA)
    return false;
  if ((now - this->last_bus_activity_us_) < needed_us)
    return false;

  if (this->serial_ == nullptr)
    return false;
  if (uart_wait_tx_done(this->serial_->get_port(), 0) != ESP_OK)
    return false;

  return true;
}

// PID parity helpers
uint8_t LinProtocolHandler::calculate_pid_(uint8_t id) {
  uint8_t p0 = ((id >> 0) ^ (id >> 1) ^ (id >> 2) ^ (id >> 4)) & 0x01;
  uint8_t p1 = ~((id >> 1) ^ (id >> 3) ^ (id >> 4) ^ (id >> 5)) & 0x01;
  uint8_t pid = id | (p0 << 6) | (p1 << 7);
  return pid;
}

uint8_t LinProtocolHandler::get_id_from_pid_(uint8_t pid) {
  uint8_t id = pid & 0x3F;
  if (this->calculate_pid_(id) == pid) {
    return id;
  } else {
    return 0x3F;  // Invalid PID
  }
}

// Statistics implementation
void LinProtocolHandler::merge_pending_statistics_() const {
  const auto rx_drops = this->pending_rx_lock_drops_.exchange(0, std::memory_order_relaxed);
  const auto lock_timeouts = rx_drops + this->pending_response_lock_skips_.exchange(0, std::memory_order_relaxed) +
                             this->pending_lock_timeouts_.exchange(0, std::memory_order_relaxed);
  this->statistics_.lock_timeouts += lock_timeouts;
  this->statistics_.lock_timeouts_total += lock_timeouts;
  this->statistics_.rx_lock_drops += rx_drops;
  const auto collisions = this->pending_collisions_.exchange(0, std::memory_order_relaxed);
  const auto no_responses = this->pending_no_responses_.exchange(0, std::memory_order_relaxed);
  const auto pid = this->pending_pid_errors_.exchange(0, std::memory_order_relaxed);
  const auto framing = this->pending_frame_errors_.exchange(0, std::memory_order_relaxed);
  const auto rx_overflow = this->pending_rx_overflow_.exchange(0, std::memory_order_relaxed);
  const auto truncated_slots = this->pending_truncated_slots_.exchange(0, std::memory_order_relaxed);
  const auto breaks = this->pending_uart_breaks_.exchange(0, std::memory_order_relaxed);
  const auto coalesced = this->pending_coalesced_.exchange(0, std::memory_order_relaxed);
  this->statistics_.frames_coalesced += coalesced;
  this->statistics_.frames_coalesced_total += coalesced;
  this->statistics_.collisions += collisions;
  this->statistics_.collisions_total += collisions;
  this->statistics_.no_responses += no_responses;
  this->statistics_.no_responses_total += no_responses;
  this->statistics_.pid_errors += pid;
  this->statistics_.pid_errors_total += pid;
  this->statistics_.frame_errors += framing + rx_overflow;
  this->statistics_.frame_errors_total += framing + rx_overflow;
  this->statistics_.rx_overflow += rx_overflow;
  this->statistics_.rx_overflow_total += rx_overflow;
  this->statistics_.truncated_slots += truncated_slots;
  this->statistics_.truncated_slots_total += truncated_slots;
  this->statistics_.uart_breaks += breaks;
  this->statistics_.uart_breaks_total += breaks;
  this->statistics_.total_bus_bytes += this->pending_header_bytes_.exchange(0, std::memory_order_relaxed);
}

void LinProtocolHandler::reset_statistics_() {
  if (!this->lock_data_(portMAX_DELAY))
    return;
  this->merge_pending_statistics_();
  memset(&this->statistics_, 0, sizeof(this->statistics_));
  memset(&this->statistics_snapshot_, 0, sizeof(this->statistics_snapshot_));
  memset(this->unique_id_tracker_, 0, sizeof(this->unique_id_tracker_));
  this->statistics_.stats_start_time = esp_timer_get_time();
  this->unlock_data_();
}

void LinProtocolHandler::update_statistics() { this->update_statistics(nullptr); }

bool LinProtocolHandler::update_statistics(LinStatistics *snapshot) {
  if (!this->lock_data_(LIN_LOOP_LOCK_TICKS)) {
    this->note_lock_timeout();
    return false;
  }
  this->merge_pending_statistics_();
  int64_t now = esp_timer_get_time();
  int64_t window_duration_us = now - this->statistics_.stats_start_time;

  // Update every 10 seconds (10,000,000 microseconds)
  if (window_duration_us >= 10000000) {
    // Calculate rates (per second)
    double window_duration_s = window_duration_us / 1000000.0;

    this->statistics_.commander_reqs_per_sec = this->statistics_.commander_requests_sent / window_duration_s;
    this->statistics_.id_answers_per_sec = this->statistics_.id_requests_answered / window_duration_s;
    this->statistics_.data_bytes_per_sec = this->statistics_.data_bytes_received / window_duration_s;

    // Calculate bus load percentage
    // Assuming 8N1 format: 1 start + 8 data + 1 stop = 10 bits per byte
    int64_t theoretical_max_bits = (int64_t) this->baud_rate_ * window_duration_s;
    int64_t actual_bits = this->statistics_.total_bus_bytes * 10;
    this->statistics_.estimated_bus_load_percent =
        (theoretical_max_bits > 0) ? (double) actual_bits / theoretical_max_bits * 100.0 : 0.0;

    // Calculate error rates
    // Fault-event fraction: accepted frames versus transport faults observed
    // in this window (a commander's unanswered header included). Works for passive listeners as well as publishing
    // nodes and includes RX frames dropped due to lock contention. Fallback and coalescing
    // do not contribute. Multiple fault events may refer to one damaged transaction.
    int64_t total_errors = static_cast<int64_t>(this->statistics_.commander_send_failures) +
                           this->statistics_.pid_errors + this->statistics_.checksum_errors +
                           this->statistics_.frame_errors + this->statistics_.collisions +
                           this->statistics_.no_responses + this->statistics_.rx_lock_drops;
    int64_t total_transactions = this->statistics_.frames_received + total_errors;
    this->statistics_.error_rate_percent =
        (total_transactions > 0) ? (double) total_errors / total_transactions * 100.0 : 0.0;

    // Reset for next window (windowed counters only; lifetime *_total fields never reset)
    this->statistics_.stats_start_time = now;
    this->statistics_.commander_requests_sent = 0;
    this->statistics_.id_requests_answered = 0;
    this->statistics_.data_bytes_received = 0;
    this->statistics_.frames_received = 0;
    this->statistics_.commander_send_failures = 0;
    this->statistics_.pid_errors = 0;
    this->statistics_.checksum_errors = 0;
    this->statistics_.checksum_fallback = 0;
    this->statistics_.lock_timeouts = 0;
    this->statistics_.rx_overflow = 0;
    this->statistics_.truncated_slots = 0;
    this->statistics_.rx_lock_drops = 0;
    this->statistics_.frame_errors = 0;
    this->statistics_.collisions = 0;
    this->statistics_.no_responses = 0;
    this->statistics_.frames_coalesced = 0;
    this->statistics_.uart_breaks = 0;
    this->statistics_.total_bus_bytes = 0;
  }
  if (snapshot != nullptr)
    *snapshot = this->statistics_;
  this->unlock_data_();
  return true;
}

const LinStatistics &LinProtocolHandler::get_statistics() const {
  if (this->lock_data_(LIN_LOOP_LOCK_TICKS)) {
    this->merge_pending_statistics_();
    this->statistics_snapshot_ = this->statistics_;
    this->unlock_data_();
  } else {
    this->note_lock_timeout();
  }
  return this->statistics_snapshot_;
}

void LinProtocolHandler::log_statistics() const {
  const LinStatistics &stats = this->get_statistics();
  ESP_LOGV(TAG, "LIN Statistics (10s window):");
  ESP_LOGV(TAG, "  Commander requests: %.1f/s", stats.commander_reqs_per_sec);
  ESP_LOGV(TAG, "  ID responses: %.1f/s", stats.id_answers_per_sec);
  ESP_LOGV(TAG, "  Data bytes: %.1f/s", stats.data_bytes_per_sec);
  ESP_LOGV(TAG, "  Unique IDs seen: %" PRIu32, stats.unique_ids_seen);
  ESP_LOGV(TAG, "  Bus load: %.1f%%", stats.estimated_bus_load_percent);
  ESP_LOGV(TAG, "  Error rate: %.1f%%", stats.error_rate_percent);
  ESP_LOGV(TAG, "  Stats window: %" PRId64 " ms", (esp_timer_get_time() - stats.stats_start_time) / 1000);
}

}  // namespace esphome::linbus

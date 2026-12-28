#pragma once

#include <cstdint>
#include <cstddef>
#include <atomic>
#include "esp_timer.h"  // ensure own direct dependency
#include "lin_common.h"

#include "driver/uart.h"
#include "esp_intr_alloc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

namespace esphome::linbus {

// Forward Declarations (to avoid circular dependencies)
class LinSerial;

// Constants for LIN protocol
static constexpr uint8_t LIN_BREAK = 0x00;
static constexpr uint8_t LIN_SYNC = 0x55;

// LIN frame structure
struct LinFrame {
  uint8_t id;                       // ID
  uint8_t data_length;              // Length of data bytes
  uint8_t data[LIN_MAX_DATA_SIZE];  // Data bytes
  uint8_t checksum;                 // Checksum byte
};

// Structure to track discovered PIDs
struct LinDiscoveredId {
  uint8_t id;                       // ID
  uint8_t data_length;              // Length of data observed
  uint8_t data[LIN_MAX_DATA_SIZE];  // Data bytes
  int64_t last_update_time;         // Last time this PID was seen (microseconds)
  uint32_t update_count;            // How many times this PID was observed
};

struct LinScheduleItem {
  uint32_t update_interval;    // Send interval (ms); 0 marks a free slot
  uint32_t last_send_time_ms;  // esp_timer_get_time() / 1000 at last send (unsigned; wrap-safe subtraction)
  uint8_t id;                  // ID
  bool sent_once;              // false until first send (replaces the ambiguous 0 sentinel)
};

struct LinRespondData {
  uint8_t id;
  uint8_t data_length;                           // Payload plus checksum; 0 marks a free slot
  uint8_t response_data[LIN_MAX_DATA_SIZE + 1];  // last byte = checksum
  bool enhanced_checksum;
  uint32_t last_response_time;
};
// A free response slot has data_length == 0; its ID may be any valid value, including 0.

// Allow a full 25 ms even when the tick period rounds the conversion down.
inline constexpr TickType_t LIN_LOOP_LOCK_TICKS = pdMS_TO_TICKS(25) + 2;

// Statistics use non-overlapping windows of at least 10 s. Fields ending in _total are lifetime counts.
struct LinStatisticsWindow {
  // Windowed counters (reset every 10 s; feed the per-second rate fields below)
  uint32_t commander_requests_sent;
  uint32_t id_requests_answered;
  uint32_t data_bytes_received;
  uint32_t frames_received;  // accepted (checksum-valid) frames this window (N6)

  // Windowed error counters — one per distinct fault class (N6 root-cause taxonomy)
  uint32_t commander_send_failures;
  uint32_t pid_errors;
  uint32_t checksum_errors;
  uint32_t checksum_fallback;  // frame accepted with the *other* checksum mode
  uint32_t lock_timeouts;
  uint32_t rx_overflow;       // Subset of frame_errors: UART FIFO or ring overflow events.
  uint32_t truncated_slots;   // Listener/responder slots finalized with 0-1 response bytes.
  uint32_t rx_lock_drops;     // Subset of lock_timeouts included in the error rate.
  uint32_t frame_errors;      // UART framing/parity/OVF resyncs (spec "framing_errors")
  uint32_t collisions;        // TX readback mismatch — competing publisher on a shared ID (N5)
  uint32_t no_responses;      // commander header whose slot closed with nothing decodable (0-1 bytes)
  uint32_t frames_coalesced;  // on_frame drops when frames arrive faster than the loop drains (H3)
  uint32_t uart_breaks;       // UART_BREAK events actually delivered by the driver (HW-0b/HW-0c)

  // Bus activity
  uint32_t total_bus_bytes;
  int64_t window_duration_us;

  // Per-second rates (calculated values)
  float commander_reqs_per_sec;
  float id_answers_per_sec;
  float data_bytes_per_sec;
  float estimated_bus_load_percent;
  float error_rate_percent;
};

struct LinStatistics : LinStatisticsWindow {
  uint32_t unique_ids_seen;  // Lifetime distinct IDs.

  // Lifetime totals (never reset -> safe for STATE_CLASS_TOTAL_INCREASING sensors)
  uint32_t commander_requests_total;
  uint32_t id_requests_answered_total;
  uint32_t data_bytes_received_total;
  uint32_t frames_received_total;
  uint32_t checksum_errors_total;
  uint32_t commander_send_failures_total;
  uint32_t pid_errors_total;
  uint32_t lock_timeouts_total;
  uint32_t rx_overflow_total;
  uint32_t truncated_slots_total;
  uint32_t frame_errors_total;
  uint32_t collisions_total;
  uint32_t no_responses_total;
  uint32_t checksum_fallback_total;
  uint32_t frames_coalesced_total;
  uint32_t uart_breaks_total;
};

enum LinDecodeState {
  LIN_DECODE_AWAIT_BREAK,
  LIN_DECODE_AWAIT_SYNC,
  LIN_DECODE_AWAIT_PID,
  LIN_DECODE_RESPONSE,
};

// Handler for PID requests and responses
class LinProtocolHandler {
 public:
  // Pass schedule pointer to constructor
  LinProtocolHandler(LinSerial *serial, int baud_rate, LinScheduleItem *schedule, LinDiscoveredId *discovered_ids,
                     LinRespondData *responses, LinMode mode, SemaphoreHandle_t data_mutex);
  virtual ~LinProtocolHandler();

  // Called when a PID is received, to check for registered responses
  void on_id(uint8_t id, int64_t event_time_us = esp_timer_get_time(), bool bytes_follow = false);

  // Setup only, before the UART task starts.
  void set_observed_ids(uint64_t ids) { this->observed_ids_ = ids; }
  void retry_observation() { this->observe_pending_.store(1, std::memory_order_release); }
  void note_lock_timeout() const { this->pending_lock_timeouts_.fetch_add(1, std::memory_order_relaxed); }
  bool has_pending_lock_timeouts() const {
    return this->pending_lock_timeouts_.load(std::memory_order_relaxed) != 0 ||
           this->pending_response_lock_skips_.load(std::memory_order_relaxed) != 0 ||
           this->pending_rx_lock_drops_.load(std::memory_order_relaxed) != 0;
  }
  void set_self_test_stop_pending(bool pending) {
    this->self_test_stop_pending_.store(pending, std::memory_order_release);
  }
  bool self_test_stop_pending() const { return this->self_test_stop_pending_.load(std::memory_order_acquire); }
  // Clear before scanning so a concurrent publication can request another pass.
  bool take_observe_pending() { return this->observe_pending_.exchange(0, std::memory_order_acquire) != 0; }

  // Called when a data frame is received
  void on_data(uint8_t pid, const uint8_t *data, size_t len);

  // Send the next due scheduled header (break + sync + PID). Called from the UART event
  // task on UART events and timeouts, so the cadence is main-loop-independent.
  // At most one header per call; returns the ID sent, or 0 if none was due, the bus was busy or TX failed.
  // A sent ID 0 is indistinguishable from that 0; the only caller ignores the value (the failure is counted).
  uint8_t commander_send();
  bool frame_pending() const { return this->state_ == LIN_DECODE_RESPONSE || this->echo_count_ > 0; }
  TickType_t event_wait_ticks(TickType_t inter_byte_ticks) const;

  // Statistics methods
  void update_statistics();
  bool update_statistics(LinStatistics *snapshot);
  const LinStatistics &get_statistics() const;
  void log_statistics() const;

  // UART event task entry for each byte (command = 0). Bounded table waits occur at PID and frame completion.
  LinDecodeState receive_decode(uint8_t readbyte, uint8_t command, int64_t event_time_us = esp_timer_get_time(),
                                bool bytes_follow = false);

  uint8_t calculate_checksum(uint8_t id, const uint8_t *data, size_t len, bool enhanced = true);

  // Per-received-ID static hints from config (set once at setup, before the event task runs).
  // A LIN frame's length and checksum type are static per ID (the LDF), so these let a
  // listener/sniffer frame and checksum IDs it never transmits. See LIN-RX-3
  // (length-aware finalize) and LIN-RX-5 (RX checksum control).
  void set_rx_expected_length(uint8_t id, uint8_t len);  // len 0..8; 0 = unknown (timeout fallback)
  void set_rx_checksum_mode(uint8_t id, bool enhanced);  // declare classic/enhanced for this ID

  // Called under the TX table mutex. Derived lengths may change with actions;
  // the event task snapshots one at the header, never in the middle of a frame.
  bool rx_length_conflicts(uint8_t id, uint8_t length) const {
    return this->rx_expected_len_[id] != 0 && this->rx_expected_len_[id] != length;
  }
  void set_response_length(uint8_t id, uint8_t length) {
    this->response_lengths_[id].store(length, std::memory_order_relaxed);
  }
  uint8_t get_response_length(uint8_t id) const { return this->response_lengths_[id].load(std::memory_order_relaxed); }
  // Commander only, under the TX table mutex; 0 restores the configured framing hints.
  void set_self_test_length(uint8_t id, uint8_t length) { this->self_test_lengths_[id] = length; }

  void on_inter_byte_timeout();

  // Count frames dropped by main-loop-rate coalescing on the on_frame trigger (H3/N6). Called
  // from the control loop; folds into the frames_coalesced windowed + lifetime counters.
  void note_coalesced(uint32_t n);

  // UART-event hooks (called from the UART event task)
  void on_uart_break();   // hardware BREAK: finalize any pending frame, resync to the sync byte
  void on_frame_error();  // UART framing/parity error: reset the decoder and count it
  void on_rx_overflow();  // UART FIFO/ring overflow: classify it and apply frame-error recovery

 private:
  LinSerial *serial_;
  int baud_rate_;
  LinMode mode_;
  SemaphoreHandle_t data_mutex_;

  int64_t byte_time_us_;
  void reset_decode_state_();

  LinDecodeState state_;
  uint8_t current_id_;
  uint8_t current_pid_with_parity_;
  uint8_t current_data_[LIN_MAX_DATA_SIZE + 2];
  uint8_t current_data_count_;
  int current_frame_bytes_ = -1;
  int64_t response_deadline_us_ = 0;
  void finalize_slot_();
  void recover_frame_error_();

  // Explicit hints are immutable after task start. Only response-derived lengths
  // change at runtime, published atomically and latched once per header.
  std::atomic<uint8_t> response_lengths_[64]{};
  // Self-test overrides explicit hints without mutating them. Only commander reads/writes
  // nonzero overrides, always under the TX table mutex (on_id, install and restore).
  uint8_t self_test_lengths_[64]{};
  uint8_t rx_expected_len_[64] = {0};  // 0 = unknown; else payload length -> finalize at len+1
  int8_t rx_checksum_mode_[64];        // -1 unknown, 0 classic, 1 enhanced (init in ctor)
  // Expected total response-phase byte count (payload + checksum) for an ID, or -1 if unknown.
  int expected_frame_bytes_(uint8_t id) const;

  // Pointer to schedule array and count (owned by LINCommunication)
  LinScheduleItem *schedule_;

  // Resume after the last attempted slot so an always-due slot cannot starve the others.
  // Touched only under lock_data_().
  size_t schedule_scan_next_ = 0;
  bool schedule_lock_skipped_ = false;  // event task only

  // --- TX-readback collision detection (A6/N5/B9) ---
  // Every byte this node drives onto the one-wire bus echoes back into its own decoder. The
  // expected-echo FIFO holds what we just transmitted (ECHO_BREAK marks the break, whose echo
  // presentation varies — HW-0b vs HW-0c); receive_decode() compares each incoming byte against
  // the front and counts a mismatch as a collision: a competing publisher overdrove us.
  // Single-context by design: since the A5 event-task fold, ALL TX (commander_send headers, on_id
  // responses) and ALL consumption (receive_decode / on_uart_break / on_inter_byte_timeout /
  // on_frame_error) run in the UART event task, so the FIFO itself needs no locking.
  // Fault deltas are atomic and merged by statistics readers under the table mutex. Static storage, no
  // heap on the hot path (N7); sized for a header (3) + a max response (9) with slack.
  static constexpr size_t ECHO_FIFO_SIZE = 16;
  static constexpr uint16_t ECHO_BREAK = 0x100;  // out-of-band break marker (> any data byte)
  uint16_t echo_fifo_[ECHO_FIFO_SIZE] = {};
  uint8_t echo_head_ = 0;
  uint8_t echo_count_ = 0;

  void echo_count_collision_();  // retained atomic delta; merged by statistics readers

  // A header slot closed with fewer than two bytes (nothing a checksum can judge). Only the commander counts it,
  // assuming it sent the header so a response was owed; it counts every such slot it sees, so a second commander's
  // unanswered headers count too. Listener and responder cannot tell a silent responder from a legitimately
  // unanswered sporadic frame. A response this node failed to write counts as a send failure only (N6).
  void note_empty_slot_();
  bool response_send_failed_ = false;  // event task only; set by on_id(), cleared per header
  void echo_clear_() {
    this->echo_head_ = 0;
    this->echo_count_ = 0;
  }
  void echo_begin_tx_();  // stale leftovers (previous echo never returned) -> one collision + clear
  void echo_push_(uint16_t v);
  uint16_t echo_front_() const { return this->echo_fifo_[this->echo_head_]; }
  void echo_pop_() {
    this->echo_head_ = (uint8_t) ((this->echo_head_ + 1) % ECHO_FIFO_SIZE);
    this->echo_count_--;
  }
  void echo_compare_(uint8_t readbyte);  // consume/compare the front against an incoming byte

  LinRespondData *responses_;

  LinDiscoveredId *discovered_ids_;
  uint64_t observed_ids_{0};  // Immutable once the UART task starts.
  std::atomic<uint32_t> observe_pending_{0};

  std::atomic<bool> self_test_stop_pending_{false};  // Set by the loop, checked at TX admission.

  // Statistics tracking
  // Faults detected without the table mutex accumulate here until a statistics
  // reader can merge them under that mutex. Recording these deltas never waits.
  mutable std::atomic<uint32_t> pending_collisions_{0};
  mutable std::atomic<uint32_t> pending_no_responses_{0};
  mutable std::atomic<uint32_t> pending_pid_errors_{0};
  mutable std::atomic<uint32_t> pending_lock_timeouts_{0};
  mutable std::atomic<uint32_t> pending_response_lock_skips_{0};
  mutable std::atomic<uint32_t> pending_rx_lock_drops_{0};
  mutable std::atomic<uint32_t> pending_frame_errors_{0};
  mutable std::atomic<uint32_t> pending_rx_overflow_{0};
  mutable std::atomic<uint32_t> pending_truncated_slots_{0};
  mutable std::atomic<uint32_t> pending_uart_breaks_{0};
  mutable std::atomic<uint32_t> pending_coalesced_{0};
  mutable std::atomic<uint32_t> pending_header_bytes_{0};
  void merge_pending_statistics_() const;                         // caller holds data_mutex_
  void copy_statistics_snapshot_(LinStatistics &snapshot) const;  // caller holds data_mutex_
  mutable LinStatistics statistics_{};
  LinStatisticsWindow completed_window_{};
  int64_t stats_start_time_ = 0;
  mutable LinStatistics statistics_snapshot_{};
  uint8_t unique_id_tracker_[8];  // Bitmap of IDs seen since reset_statistics_() (lifetime, not per window)

  void reset_statistics_();  // Construction only.
  bool lock_data_(TickType_t timeout) const;
  void unlock_data_() const;

  // Utility functions
  uint8_t calculate_pid_(uint8_t id);

  uint8_t get_id_from_pid_(uint8_t pid);

  int64_t last_bus_activity_us_ = 0;  // timestamp of last seen bus byte
 public:
  bool is_bus_idle(uint32_t required_idle_bits = 3);
};

}  // namespace esphome::linbus

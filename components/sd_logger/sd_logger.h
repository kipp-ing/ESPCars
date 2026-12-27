#pragma once

#include "esphome/core/component.h"
#include "esphome/core/automation.h"
#include "esphome/core/defines.h"
#include "esphome/core/hal.h"
#include "esphome/core/log.h"
#include "esphome/core/helpers.h"
#include "esphome/core/optional.h"

#ifdef USE_BINARY_SENSOR
#include "esphome/components/binary_sensor/binary_sensor.h"
#endif
#ifdef USE_SENSOR
#include "esphome/components/sensor/sensor.h"
#endif
#ifdef USE_SWITCH
#include "esphome/components/switch/switch.h"
#endif
#ifdef USE_TEXT_SENSOR
#include "esphome/components/text_sensor/text_sensor.h"
#endif

#include "card_reset.h"
#include "clock_basis.h"
#include "collection_policy.h"
#include "collection_server.h"
#include "file_ident.h"
#include "log_format.h"
#include "log_record.h"
#include "recovery_policy.h"
#include "sd_diagnostics.h"
#include "sd_confine_policy.h"
#include "torn_seal.h"
#include "utc_anchor.h"

#ifdef USE_SD_LOGGER_CAN_TAP
#include "esphome/components/can_gateway/can_gateway.h"
#include "tap_translate.h"
#endif

#include <atomic>
#include <new>
#include <cstddef>
#include <functional>
#include <string>
#include <vector>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_timer.h"
#include "esp_err.h"

// `spi_device_handle_t`, for the raw-SPI helpers the reset and readiness paths share.
#include "driver/spi_master.h"

extern "C" {
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "sdmmc_cmd.h"
}

namespace esphome::sd_logger {

#ifdef USE_SWITCH
class DebugWriterFreezeSwitch;
#endif

// LogRecord and the REC_FLAG_* bits live in log_record.h, the tap translation in
// tap_translate.h and the whole of format v1 in log_format.h — all three
// ESPHome- and IDF-free so the host harness can run them. That is where the flag
// encodings collide and where a mis-formatted field yields a perfectly
// well-formed, quietly wrong file; the bench cannot reach either.

// One captured ESPHome log line (source S4, spec D9). Variable-length text
// cannot share the fixed 20-byte LogRecord ring, so it gets its own ring of
// fixed slots. 192 B is the slot; `buf` holds the tag bytes followed by the
// message bytes, both already stripped of ANSI and of the rendered log prefix
// (log_format.h: copy_log_payload).
static constexpr size_t SD_LOGGER_TEXT_SLOT = 192;
static constexpr size_t SD_LOGGER_TEXT_BUF = SD_LOGGER_TEXT_SLOT - 8;

struct TextRecord {
  uint32_t t_us;
  uint8_t level;
  uint8_t tag_len;
  uint8_t len;
  uint8_t truncated;  // the message did not fit the slot; the line gets the '~' mark
  char buf[SD_LOGGER_TEXT_BUF];
};

#ifdef USE_SD_LOGGER_CAN_TAP
#ifndef USE_CAN_GATEWAY_LOG_TAP
#error \
    "sd_logger's can_ports: needs a can_gateway port with 'log_tap: true' — without it the port never allocates a tap ring"
#endif
#endif

/// RAII around the chunk index's mutex (docs/sdlog-collection-design.md §8a).
///
/// `CollectionPolicy` has no concurrency story and deliberately keeps none: it is IDF-free and
/// ESPHome-free so the whole chunk lifecycle runs in the host harness, where every interesting case
/// costs a microsecond instead of hours of a filling card. `find()`, `at()`, `count()` and
/// `is_servable()` are plain unlocked reads of `chunks_[]`, and `discard()` **memmoves the array**
/// to close a hole — so a handler iterating `at()` while the writer discards can be handed a torn
/// entry: a name from one chunk with the length of another. That is why the lock lives here, in the
/// class that already owns the FreeRTOS objects, and not one directory over in a header that has to
/// compile on a laptop.
///
/// A blocking mutex and explicitly **not** a `portMUX` spinlock: the critical sections are linear
/// scans, V26 puts the default index at 256 entries and lets a config ask for 2048, and holding
/// interrupts off across a 2048-entry scan is incompatible with the TWAI ISR discipline
/// `can_gateway` enforces two components over. Blocking is affordable because neither the httpd task
/// nor the writer task is the record producer — producers hand off to the ring and never come here.
///
/// `mux` is null in a build with no collection server, where the writer is again the only thing that
/// touches the index and §8's one-mutator rule holds on its own; the guard is then a null check.
/// **Never hold this across a socket write or card I/O** — every caller in sd_logger.cpp takes it
/// for a scan and gives it back before it touches the world.
///
/// **`xSemaphoreCreateMutex()` is not recursive, and this guard, unless `bounded`, waits without limit.** A
/// scope that takes it twice does not assert: the task blocks on itself forever, and on the writer
/// task that is the end of logging for the run. One stall count and one WARN after 1 s say so. No scope in this
/// component encloses a second take today, but the trap is one edit wide and the edit looks harmless —
/// `enter_failed_()` takes this lock (it clears the index) and is reachable from deep inside the write path
/// (`ensure_room_()` -> `flush_block_()` -> a failing `write()`), so widening any existing lock scope to enclose a
/// write call is enough to deadlock the writer. If a nested take ever becomes genuinely necessary, split the inner call
/// into an unlocked `_locked()` helper rather than reaching for `xSemaphoreCreateRecursiveMutex()`: the recursive
/// variant would make the "never hold this across card I/O" rule above unenforceable by inspection, which is the only
/// way it is enforced at all. One WARN per stall episode; defined in sd_logger.cpp because headers do not log.
void report_index_lock_stall();

class IndexLock final {
 public:
  IndexLock(SemaphoreHandle_t mux, std::atomic<uint32_t> &stalls, bool bounded = false) : mux_(mux) {
    if (mux == nullptr) {
      this->acquired_ = true;
      return;
    }
    bool reported = false;
    do {
      if (xSemaphoreTake(mux, pdMS_TO_TICKS(1000)) == pdTRUE) {
        this->acquired_ = true;
        return;
      }
      if (!reported) {
        stalls.fetch_add(1, std::memory_order_relaxed);
        report_index_lock_stall();
        reported = true;
      }
    } while (!bounded);
  }
  ~IndexLock() {
    if (this->acquired_ && this->mux_ != nullptr)
      xSemaphoreGive(this->mux_);
  }
  explicit operator bool() const { return this->acquired_; }
  IndexLock(const IndexLock &) = delete;
  IndexLock &operator=(const IndexLock &) = delete;

 private:
  SemaphoreHandle_t mux_;
  bool acquired_{false};
};

class SdLogger final : public Component {
 public:
  static constexpr size_t BLOCK_BATCH_SIZE = 8 * SD_LOG_SECTOR;
  // A line crossing the batch boundary is formatted in place, with its suffix carried forward.
  static constexpr size_t BLOCK_BUF_SIZE = BLOCK_BATCH_SIZE + SD_LOG_MAX_LINE;
  static constexpr float SETUP_PRIORITY = setup_priority::DATA;

  // ESPHome lifecycle
  void setup() override;
  void loop() override;
  void dump_config() override;
  // A clean shutdown is the third way a file ends, next to rotation and the VCC
  // emergency. All three write `#close`, because a file *without* one is the
  // power-cut signature (spec F1d) and that only means anything if every
  // orderly exit path does write it.
  void on_shutdown() override;
  bool teardown() override;
  // Config setters (from Python codegen)
  void set_spi_pins(int8_t clk, int8_t mosi, int8_t miso, int8_t cs) {
    this->clk_pin_ = clk;
    this->mosi_pin_ = mosi;
    this->miso_pin_ = miso;
    this->cs_pin_ = cs;
  }
  void set_clock_hz(uint32_t hz) { this->clock_hz_ = hz; }
  void set_mount_point(const std::string &mp) { this->mount_point_ = mp; }
  void set_buffer_depth(uint32_t depth) { this->buffer_depth_ = depth; }
  void set_sync_interval(uint32_t ms) { this->sync_interval_ms_ = ms; }
  void set_max_file_size(uint32_t bytes) {
    this->max_file_size_ = bytes;
    this->apply_rotation_bounds_();
  }
  // The second rotation bound, whichever fires first (docs/sdlog-collection-design.md §4). Size
  // alone leaves the newest records trapped in the OPEN file for as long as the bus is quiet, and
  // an OPEN file is never servable. 0 is unbounded and is the default: `max_file_seconds:` has no
  // schema default on purpose, so an already released config keeps rotating on size alone.
  void set_max_file_seconds(uint32_t seconds) {
    this->max_file_seconds_ = seconds;
    this->apply_rotation_bounds_();
  }
  void set_format_if_mount_failed(bool v) { this->format_if_mount_failed_ = v; }
#ifdef USE_SWITCH
  /// Debug-only: request that the writer seal its current chunk and park before
  /// issuing another card command. The switch publishes the writer's acknowledged
  /// state from loop(), not this request.
  void set_debug_writer_freeze_requested(bool requested);
  bool is_debug_writer_frozen() const { return this->debug_writer_frozen_.load(std::memory_order_acquire); }
  void set_debug_writer_freeze_switch(DebugWriterFreezeSwitch *sw) { this->debug_writer_freeze_switch_ = sw; }
#endif
  // Chunk collection (design §7). Phase A wires the *policy* — the chunk index, retention and the
  // `#gap` marker; `serve` and `port` belong to the esp_http_server that hands sealed chunks to a
  // puller, which is Phase B. They are recorded rather than dropped so `dump_config` reports what
  // the config asked for instead of a firmware that quietly pretends the keys were never written.
  //
  // `enabled` is the **card** half and `serve` the **network** half, and they are two keys because
  // they fail separately. A device whose card is bounded but whose chunks are fetched by pulling the
  // card out wants the first without the second — and so does the bench: WiFi brings tasks above the
  // LIN task's priority and its effect on bus timing is unmeasured (design §9.1), so a rotation and
  // `#gap` soak that had to associate would be measuring two unknowns at once. V22 and V25 therefore
  // ask for `wifi:` and guard the port exactly when `serve` is true.
  void set_collection(bool enabled, bool serve, uint16_t port, uint8_t retention_percent) {
    this->collection_serve_ = serve;
    this->collection_port_ = port;
    if (enabled) {
      this->collection_.configure(retention_percent);
    } else {
      this->collection_.disable();
    }
  }
  void set_card_power_pin(int8_t pin) { this->card_power_pin_ = pin; }
  void set_stats_log_interval(uint32_t ms) { this->stats_log_interval_ms_ = ms; }
  void set_vcc_monitor(int8_t adc_gpio, float threshold_v, float divider, uint32_t full_scale_mv) {
    this->vcc_adc_gpio_ = adc_gpio;
    this->vcc_threshold_v_ = threshold_v;
    this->vcc_divider_ = divider;
    this->vcc_full_scale_mv_ = full_scale_mv;
  }
  // Card recovery (spec §7 Layer C). `power_cycle` needs card_power_pin, which V19 enforces.
  void set_recovery(bool enabled, uint32_t initial_delay_ms, uint32_t max_delay_ms, uint32_t max_attempts,
                    bool power_cycle) {
    if (enabled) {
      this->recovery_.configure(initial_delay_ms, max_delay_ms, max_attempts);
    } else {
      this->recovery_.disable();
    }
    this->recovery_power_cycle_ = power_cycle;
  }
  // The in-band reset (card_reset.h), which is what recovers a card left inside an aborted
  // multi-block write — the state a reset mid-write leaves and the one no power switch on this
  // board can clear, because there is no switch on the card's supply.
  void set_recovery_reset(bool enabled, uint32_t busy_timeout_ms, uint32_t max_busy_timeout_ms) {
    this->recovery_.configure_reset(enabled, busy_timeout_ms, max_busy_timeout_ms);
  }
  void set_origin(const std::string &origin) { this->origin_ = origin; }
  // Explicit destructive action. It rejects every confirmation except ERASE
  // before it touches the card and is never called from setup/recovery.
  void confine_format(const std::string &confirmation);
  void set_ring_storage(LogRecord *ring) { this->ring_ = ring; }
  void set_block_storage(char *block) { this->block_storage_ = block; }
  void set_text_storage(TextRecord *ring) { this->text_ring_ = ring; }

  // Called by a time component's on-time-sync callback. It only publishes the
  // correspondence here; the writer task owns block_ and emits the #utc line on
  // its next notified pass, so this callback never races the card write path.
  void set_utc_anchor(uint64_t utc_us, uint64_t boot_us_at_sync);
  // What a `time_id:` clock's on_time_sync calls: samples gettimeofday() (µs, C7) next to
  // esp_timer and hands the pair to set_utc_anchor().
  void on_time_sync();
  // Lifetime count of syncs that landed before the card floor (clock spec C8).
  uint32_t get_clock_back() const { return this->clock_back_.load(std::memory_order_relaxed); }

  // Producer entry point. Non-blocking and safe to call from any task context
  // (guarded by a short critical section); returns false and counts a drop when
  // the ring is full — it never blocks the producer (spec D4).
  // Task context only: the record ring may be in PSRAM.
  bool push_record(const LogRecord &rec);

  // Convenience for the action / future native taps.
  void log_frame(uint8_t source, uint32_t id, uint8_t flags, const uint8_t *data, uint8_t len);

  // Declare a source so the writer can resolve its tag to a type letter and a
  // label, and re-emit it as a `#src` line into every file (spec §6 F1d). Called
  // from codegen before setup(). An undeclared tag still logs — as `U,<decimal>`
  // — so a lambda pushing a tag of its own keeps working.
  void add_source(uint8_t tag, char kind, const char *label);

  // Enable the ESPHome log capture (source S4). `level` is the numeric
  // ESPHOME_LOG_LEVEL_* ceiling; `depth` is the text ring depth in slots.
  void set_esphome_logs(uint8_t level, uint16_t depth) {
    this->log_level_ = level;
    this->text_depth_ = depth;
  }

#ifdef USE_SD_LOGGER_CAN_TAP
  // Register a can_gateway port whose tap ring the writer task drains (S2).
  // Called from codegen before setup(). `source` is the tag written into every
  // record from this port, so both segments stay distinguishable in one file,
  // and `label` is how that tag reads in the file and in its `#src` line.
  void add_can_tap(can_gateway::GatewayPort *port, uint8_t source, const char *label);
  // Frames the gateway's RX ISR had to drop because this logger fell behind and
  // a tap ring filled up, either on its own or behind a full record ring. Reported apart from dropped_records_ on
  // purpose: the two counters name different bottlenecks (ISR->ring vs producer->ring), and telling them apart is the
  // whole diagnostic value when a run falls behind.
  uint32_t get_tap_dropped_records() const;
  uint32_t get_tap_high_water() const;
#endif

  // Trigger a best-effort close from outside the VCC monitor (e.g. a button).
  // Idempotent. `reason` is what lands in the file's `#close` line, and the
  // only reason a reader can tell an orderly end from a power cut.
  void request_emergency_close(const char *reason = "emergency") {
    this->close_reason_.store(reason, std::memory_order_relaxed);
    this->dying_.store(true, std::memory_order_release);
    this->notify_writer_();
  }

  // Getters (stats / template sensors)
  bool is_mounted() const { return this->mounted_; }
  bool identification_degraded() const { return this->degraded_identification_; }
  bool capacity_degraded() const { return this->capacity_state_ != CapacityState::CAPACITY_STATE_HEALTHY; }
  bool is_degraded() const { return this->identification_degraded() || this->capacity_degraded(); }
  const char *capacity_status() const;
  /// Frame records formatted into the writer block. Includes the ones later lost with a failed block
  /// (write_lost), so the records whose complete lines reached write() are records - write_lost.
  uint32_t get_records_written() const { return this->records_written_; }
  uint32_t get_dropped_records() const { return this->dropped_records_; }
  uint32_t get_bytes_written() const { return this->bytes_written_; }
  uint32_t get_text_dropped_records() const { return this->text_dropped_; }
  // Records *and captured log lines* lost because there was no writable file at all — a card that
  // never mounted, one that failed mid-run, or the window while recovery is retrying. Its own
  // counter because it names a different fault from every other drop: no ring was full and no
  // producer was too fast, there was simply nowhere to put the thing. Tap records wait in their tap
  // rings meanwhile; an overflow there is `tap_dropped` (SDL-W-9). One counter for both units
  // on purpose — the question it answers is "how much did the outage cost", not "of what".
  uint32_t get_card_dropped_records() const { return this->card_dropped_; }
  /// Frame records formatted into the writer block but discarded when the file failed before their
  /// complete lines reached write(). Kept separate from card_dropped_: these had entered logging.
  uint32_t get_write_lost_records() const { return this->write_lost_.load(std::memory_order_relaxed); }
  /// The text twin of write_lost: captured log lines formatted into the block and lost with it.
  uint32_t get_write_lost_text_records() const { return this->write_lost_text_.load(std::memory_order_relaxed); }
  /// VCC monitor ADC reads that returned no sample (lifetime). A failed read never counts as low.
  uint32_t get_vcc_read_failures() const { return this->vcc_read_failures_.load(std::memory_order_relaxed); }
  /// Confirmed chunks whose `.LOG` -> `.UPL` rename failed on the card for a reason other than ENOENT.
  uint32_t get_confirm_rename_failed() const { return this->confirm_rename_failed_.load(std::memory_order_relaxed); }
  /// Minimum free bytes ever seen on the writer task stack; 0 until first sampled.
  uint32_t get_writer_stack_free() const { return this->writer_stack_min_free_.load(std::memory_order_relaxed); }
  /// Tap entries intentionally left behind at emergency close; one counter per port is retained
  /// internally so their `#drop` markers remain attributable, this is the status total.
  uint32_t get_tap_shutdown_lost_records() const;
  uint32_t get_tap_accepted_records() const;
  uint32_t get_tap_drained_records() const;
  uint32_t get_tap_record_ring_accepted_records() const;
  uint32_t get_recovery_attempts() const { return this->recovery_attempts_pub_.load(std::memory_order_relaxed); }
  const char *get_recovery_state() const;
  struct LastWriteFailure {
    int32_t result{0};
    int32_t err_no{0};
    uint32_t offset{0};
    uint32_t derived_offset{0};
    int32_t lseek_errno{0};
    uint32_t committed_end{0};
    uint32_t len{0};
    uint32_t elapsed_us{0};
    uint32_t spi_begin{0};
    uint32_t spi_end{0};
    SdSpiTraceSummary spi{};
    uint32_t card_sectors{0};
    uint32_t volume_first_lba{0};
    uint32_t volume_sectors{0};
    uint32_t heap_default_free{0};
    uint32_t heap_default_largest{0};
    uint32_t heap_dma_free{0};
    uint32_t heap_dma_largest{0};
    WriteFailureAction action{WriteFailureAction::WRITE_FAILURE_ACTION_RETRY_RECOVERY};
  };
  struct WriteFailureSnapshot {
    uint32_t count{0};
    LastWriteFailure facts{};
  };
  WriteFailureSnapshot get_write_failure_snapshot() const {
    portENTER_CRITICAL(&this->status_mux_);
    const auto snapshot = this->write_failure_pub_;
    portEXIT_CRITICAL(&this->status_mux_);
    return snapshot;
  }
  uint32_t get_write_failures() const { return this->get_write_failure_snapshot().count; }
  const char *get_last_write_action() const {
    const auto snapshot = this->get_write_failure_snapshot();
    return snapshot.count == 0 ? "none" : write_failure_action_str(snapshot.facts.action);
  }
  int32_t get_last_write_errno() const { return this->get_write_failure_snapshot().facts.err_no; }
  int32_t get_last_write_result() const { return this->get_write_failure_snapshot().facts.result; }
  uint32_t get_last_write_offset() const { return this->get_write_failure_snapshot().facts.offset; }
  uint32_t get_last_write_derived_offset() const { return this->get_write_failure_snapshot().facts.derived_offset; }
  int32_t get_last_write_lseek_errno() const { return this->get_write_failure_snapshot().facts.lseek_errno; }
  uint32_t get_last_write_committed_end() const { return this->get_write_failure_snapshot().facts.committed_end; }
  uint32_t get_last_write_len() const { return this->get_write_failure_snapshot().facts.len; }
  uint32_t get_last_write_elapsed_us() const { return this->get_write_failure_snapshot().facts.elapsed_us; }
  uint32_t get_last_write_spi_begin() const { return this->get_write_failure_snapshot().facts.spi_begin; }
  uint32_t get_last_write_spi_end() const { return this->get_write_failure_snapshot().facts.spi_end; }
  uint32_t get_last_write_spi_commands() const { return this->get_write_failure_snapshot().facts.spi.commands; }
  uint32_t get_last_write_spi_available() const { return this->get_write_failure_snapshot().facts.spi.available; }
  uint32_t get_last_write_spi_missing() const { return this->get_write_failure_snapshot().facts.spi.missing; }
  int32_t get_last_write_spi_worst_err() const { return this->get_write_failure_snapshot().facts.spi.worst_err; }
  uint32_t get_last_write_card_sectors() const { return this->get_write_failure_snapshot().facts.card_sectors; }
  uint32_t get_last_write_volume_first_lba() const { return this->get_write_failure_snapshot().facts.volume_first_lba; }
  uint32_t get_last_write_volume_sectors() const { return this->get_write_failure_snapshot().facts.volume_sectors; }
  uint32_t get_last_write_heap_default_free() const {
    return this->get_write_failure_snapshot().facts.heap_default_free;
  }
  uint32_t get_last_write_heap_default_largest() const {
    return this->get_write_failure_snapshot().facts.heap_default_largest;
  }
  uint32_t get_last_write_heap_dma_free() const { return this->get_write_failure_snapshot().facts.heap_dma_free; }
  uint32_t get_last_write_heap_dma_largest() const { return this->get_write_failure_snapshot().facts.heap_dma_largest; }
  // Retention's lifetime losses (design §7): chunks that were never collected and are now gone, and
  // what they held. Mirrored out of CollectionPolicy by the writer task rather than read from it,
  // because the index belongs to that task (§8) and these are read from the main loop.
  //
  // They exist because `#gap` states *deltas* only, unlike `#drop`, whose lifetime `total` column
  // lets a reader recover the truth from the next marker even if one line never reached the card.
  // Without a lifetime total surfaced anywhere, the discards would be visible only in the `#gap`
  // lines themselves — one console line, one card, one chance. In KiB rather than bytes so the
  // counter is a plain 32-bit load on this chip: 4 TiB of range against the ~12 GB/day design §7
  // budgets, and no 64-bit atomic on a 32-bit core to read it.
  uint32_t get_discarded_chunks() const { return this->discarded_chunks_.load(std::memory_order_relaxed); }
  uint32_t get_discarded_kib() const { return this->discarded_kib_.load(std::memory_order_relaxed); }
  // Chunks that exist on the card but are not in the index, because it was full when they appeared.
  // Not a data loss on its own — the files are there and the writer keeps writing — but every one of
  // them is a file retention can never reclaim and `/sdlog/index` will never list, so a card with a
  // non-zero count here fills up and stays full. It is a *lifetime* count of refusals, not the
  // current shortfall: a remount rescans and the same file can be refused again. The fix is
  // `collection: max_chunks:`, and the number this reports is what it has to clear.
  uint32_t get_index_refused() const { return this->index_refused_.load(std::memory_order_relaxed); }
  // F2c: torn files the boot read could not seal (spec R3) — a read, truncate, write or fsync that
  // failed, a tail with no line boundary, or a card mounted read-only. Each stays without `#close`,
  // so the collector keeps refusing it; this is where that becomes visible on the device. Lifetime.
  uint32_t get_torn_unsealed() const { return this->torn_unsealed_.load(std::memory_order_relaxed); }

  // The logger callback (S4). Public because it is reached through a plain
  // function pointer from the logger's callback table, not through a member.
  void on_log_message(uint8_t level, const char *tag, const char *message, size_t message_len);

  // --- the collection server's whole view of this component (design §5/§8a). Phase B. ---
  //
  // Every one of these runs on the httpd task and takes `index_mux_` for the length of one index
  // operation. They exist rather than a `friend` declaration because the locking discipline is the
  // interesting part: it is auditable exactly as long as every `this->collection_.` in the codebase
  // sits inside an `IndexLock` scope, and handing a second task a raw reference to the policy is how
  // that stops being true.
  const std::string &mount_point() const { return this->mount_point_; }

  /// Maximum record occupancy since boot, sampled under the record-ring lock on each push.
  uint32_t get_ring_high_water() const { return this->ring_high_water_.load(std::memory_order_relaxed); }

  // Ring occupancy, for §6's backpressure: above ~50 % a transfer in flight sleeps before its next
  // card read, because a collection run must never be able to turn into `dropped_records`.
  //
  // Independent relaxed loads are sufficient for backpressure, which tolerates a producer pass
  // of skew. Atomics make this approximate read defined without taking the producers' lock on
  // the socket-facing task. Never use this number for an exact queue snapshot.
  uint8_t ring_fill_percent() const {
    if (this->buffer_depth_ == 0)
      return 0;
    const uint32_t head = this->head_.load(std::memory_order_relaxed);
    const uint32_t tail = this->tail_.load(std::memory_order_relaxed);
    const uint32_t used = (head - tail) & this->ring_mask_;
    return static_cast<uint8_t>((used * 100u) / this->buffer_depth_);
  }

  bool get_card_full_hold() const { return this->card_full_hold_.load(std::memory_order_acquire); }

#ifdef USE_SD_LOGGER_COLLECTION_SERVER
  /// What `POST /sdlog/done/<name>` resolved to. Deliberately not an HTTP status: the mapping to
  /// 200/404/409/503 belongs next to the wire contract in collection_server.cpp, and the decision
  /// belongs next to the index.
  enum class ConfirmResult : uint8_t {
    CONFIRM_RESULT_CONFIRMED,    ///< the chunk is (or already was) CONFIRMED and the rename is queued or done -> 200
    CONFIRM_RESULT_NOT_TRACKED,  ///< no such seq: retention took it, or the index was full when the file appeared
    CONFIRM_RESULT_IS_OPEN,      ///< the file the writer holds an fd to. Confirming it would make it deletable
    CONFIRM_RESULT_BUSY,         ///< the writer's intent queue is full; retryable
  };

  enum class FsDebugResult : uint8_t {
    FS_DEBUG_RESULT_OK,
    FS_DEBUG_RESULT_NOT_INDEXED,
    FS_DEBUG_RESULT_UNAVAILABLE,
  };

  enum class RawReadResult : uint8_t {
    RAW_READ_RESULT_OK,
    RAW_READ_RESULT_INVALID,
    RAW_READ_RESULT_UNAVAILABLE,
  };

  bool collection_snapshot(CollectionIndexCursor &cursor, CollectionIndexPage &page) const;
  bool collection_status(uint32_t *sealed, uint32_t *confirmed, uint32_t *discarded_chunks, uint64_t *discarded_bytes,
                         bool *has_oldest, uint32_t *oldest) const;
  uint32_t get_card_full_holds() const { return this->card_full_holds_.load(std::memory_order_relaxed); }
  uint32_t get_card_full_hold_ms() const { return this->card_full_hold_ms_.load(std::memory_order_relaxed); }
  uint32_t get_index_lock_stalls() const { return this->index_lock_stalls_.load(std::memory_order_relaxed); }

  /// A successful grant requires collection_end_serve(). A timed-out grant reports busy.
  bool collection_begin_serve(uint32_t seq, uint32_t *bytes_out, ChunkState *state_out, bool *busy = nullptr);
  /// **Exactly once per successful `collection_begin_serve()`.** Two things ride on the pairing:
  /// the serving flag retention checks, and the in-flight count `unmount_card_()` waits on.
  void collection_end_serve(uint32_t seq);
  /// Read-only raw FAT32 inspection for `/sdlog/fsdebug`. The caller provides a bounded JSON
  /// buffer; this never writes, mounts, formats, or repairs the card.
  FsDebugResult collection_fs_debug(const char *name, char *out, size_t out_size);
  /// A raw card-read grant with the same unmount gate as fsdebug, but no chunk reservation. The
  /// matching end call is required after every successful begin, including a socket send failure.
  RawReadResult collection_begin_raw_read(uint32_t lba, uint32_t count, char *error, size_t error_size);
  bool collection_raw_read_sector(uint32_t lba, uint8_t *out, char *error, size_t error_size);
  void collection_end_raw_read();
  bool collection_transfer_cancelled() const { return this->transfers_cancelled_.load(std::memory_order_acquire); }
  /// A page of the raw FAT chain for an indexed chunk. This is read-only and keeps its chunk
  /// reservation while walking, so retention cannot rename or discard the directory entry under it.
  FsDebugResult collection_chain_debug(const char *name, uint32_t from, uint32_t count, char *out, size_t out_size);
  /// The SDSPI command ring is intentionally lock-free: the reader snapshots it while transactions
  /// continue, so its tail may be torn rather than ever delaying the card command path.
  SdSpiTraceRing &collection_sdspi_trace();
  /// The confirm, index-side. Flips SEALED -> CONFIRMED and hands the *rename* to the writer as an
  /// intent, because every filesystem mutation belongs to that task (§8).
  ConfirmResult collection_confirm(uint32_t seq);
  /// Card fill for `GET /sdlog/status`, published by the writer. Above 100 means "not known yet" —
  /// the httpd task must not call `card_fill_percent_()` itself, because that is an SD access and
  /// the first `f_getfree` on a 32 GB card walks the whole FAT.
  uint32_t collection_card_percent() const { return this->card_fill_pub_.load(std::memory_order_relaxed); }
#endif

#ifdef USE_BINARY_SENSOR
  SUB_BINARY_SENSOR(logging)
#endif
#ifdef USE_TEXT_SENSOR
  SUB_TEXT_SENSOR(state)
#endif
#ifdef USE_SENSOR
  SUB_SENSOR(card_fill)
  SUB_SENSOR(lost_records)
  SUB_SENSOR(uncollected_files)
#endif

 protected:
  bool start_writer_();
  static void writer_trampoline(void *arg) { static_cast<SdLogger *>(arg)->writer_loop_(); }
  static void monitor_trampoline(void *arg) { static_cast<SdLogger *>(arg)->monitor_loop_(); }
  void writer_loop_();
  void notify_writer_();
  void finish_writer_();
#ifdef USE_SWITCH
  // Cooperatively park at the end of a writer pass. It seals rather than
  // suspending a task mid-FatFs call, so a frozen card has neither a held
  // filesystem lock nor a partially buffered record.
  void debug_freeze_writer_();
  void publish_debug_writer_frozen_(bool frozen);
#endif
  void monitor_loop_();
  // Attach the eFuse calibration curve to the VCC channel, or say loudly that there is none.
  void init_vcc_calibration_(adc_channel_t channel);
  // Convert one raw ADC count to a rail voltage, through the curve when there is one.
  float vcc_rail_volts_(int raw) const;

  // `allow_format` is false on every recovery attempt, whatever format_if_mount_failed says: a
  // retry ladder that reformats would erase the very logs the card is being recovered for, and it
  // would do it repeatedly. Only the boot mount honours the option (V21 says so out loud).
  bool mount_card_(bool allow_format);
  void unmount_card_();
  // Empties the block buffer and counts the records and log lines in it as lost.
  void discard_block_();
  // Run one card-initialisation attempt, and on the one timeout which can mean a latched ACMD41
  // handshake, require card_probe_ready() evidence before arming the response mask and retrying.
  // `cleanup_failed_attempt` releases anything the attempt owns before the raw-SPI probe borrows
  // the bus; the VFS mount cleans up internally, while confine-format owns an SDSPI device itself.
  esp_err_t init_card_with_latched_idle_recovery_(esp_err_t (*attempt)(void *), void (*cleanup_failed_attempt)(void *),
                                                  void *context);
  bool run_capacity_self_test_(uint64_t *volume_bytes_out);
  bool logging_permitted_() const { return this->capacity_state_ == CapacityState::CAPACITY_STATE_HEALTHY; }
  // Talk the card out of an aborted transaction before the next mount, over a raw SPI device on the
  // same four pins at 400 kHz. Runs only between an unmount and a mount, when nothing else owns the
  // bus. Returns what the card said; the mount is attempted regardless, because the reset's own
  // reading of "mute" is a diagnosis and not a verdict.
  CardResetResult run_card_reset_(uint32_t busy_timeout_ms);
  // Ask the card to prove it works when identification has timed out: OCR bit 31 plus a real block
  // read. True only on evidence, and only then may the caller mask the latched idle bit.
  bool run_card_probe_ready_(CardReadyResult *out);
  // Raw 400 kHz SPI on the logger's own pins with CS as a plain GPIO, shared by both of the above.
  bool open_raw_spi_(spi_device_handle_t *dev, bool *owns_bus);
  void close_raw_spi_(spi_device_handle_t dev, bool owns_bus);
  bool open_next_file_(bool at_mount = false);
  void rotate_file_();
  void open_rotated_file_();
  // Both rotation bounds, tested against the writer pass's single clock read. Rotation is decided
  // in collection_policy.h so the host suite can reach it; this is the part that has to know what
  // time it is and what the file already holds.
  void maybe_rotate_(uint64_t now64);
  // The one place `max_file_size` and `max_file_seconds` reach the policy, called from both setters
  // so the pair cannot end up half-applied whichever order codegen emits them in.
  void apply_rotation_bounds_() { this->collection_.configure_rotation(this->max_file_size_, this->max_file_seconds_); }
  // Card fill in percent, straight off the mounted FAT volume. False when the volume cannot answer.
  bool card_fill_percent_(uint8_t *fill_out) const;
  // The same, and publishes the result (or "unknown") for the status route and the sensor. Card
  // access: only the writer task, or setup() before it exists.
  bool read_card_fill_(uint8_t *fill_out);
#ifdef USE_SD_LOGGER_UNCOLLECTED
  // Number of SEALED chunks in the index, published for the sensor. Same callers.
  void publish_uncollected_();
#endif
#ifdef USE_SD_LOGGER_ENTITIES
  // Main loop only, from atomics: no card access and no index lock.
  void publish_state_entities_();
  void publish_number_entities_();
#endif
#ifdef USE_SD_LOGGER_COLLECTION
  // Retention (design §7): above the fill threshold, ask the policy for a victim and unlink it.
  // Setup before the writer starts, then writer task only. The main loop may not race recovery
  // with an unlink.
  void retention_pass_();
  bool discard_retention_victim_(uint8_t fill, const uint32_t *keep = nullptr);
  bool reclaim_index_pressure_slot_(uint16_t &attempts, bool under_capacity, const uint32_t *keep = nullptr);
  bool discard_reserved_chunk_(uint32_t seq, uint64_t bytes, ChunkState state, const char *reason, uint8_t fill_percent,
                               bool have_fill);
#endif
#ifdef USE_SD_LOGGER_COLLECTION_SERVER
  // Execute the confirms the httpd task posted: `.LOG` -> `.UPL`, on the writer task, for the same
  // reason retention's unlink is here. Drained next to `retention_pass_()` and only while a file is
  // open — a rename against an unmounted card would "succeed" as ENOENT and silently spend the
  // intent, leaving a `.LOG` file the rebuilt index calls SEALED and the collector fetches again.
  void drain_confirms_();
#endif
  bool scan_next_seq_();  // Commits seq_ only after a complete walk. Unmounts on failure.
  void finish_mount_();
  void retention_at_mount_();
  void prune_surplus_at_mount_();
  void restart_after_format_(bool success, uint64_t total);
  const char *card_failure_{nullptr};
  void emergency_close_();
  // Push without counting a refusal, for a producer that still holds the record when the ring is
  // full. push_record() is the counting form.
  bool try_push_record_(const LogRecord &rec);
  bool pop_record_(LogRecord &out);
  bool pop_text_(TextRecord &out);

  // --- the failure/recovery path (spec §7 Layer C). Writer task, plus setup(). ---
  // The single transition into "no writable file": closes the fd, stops producers, and arms the
  // retry ladder. Everything that can discover a dead card routes through here, so `mounted_` and
  // `fd_` can never disagree about whether the logger is running.
  void enter_failed_(const char *why,
                     WriteFailureAction action = WriteFailureAction::WRITE_FAILURE_ACTION_RETRY_RECOVERY);
  void capture_write_failure_(int32_t result, int err_no, uint32_t len, uint32_t offset, uint32_t derived_offset,
                              int lseek_errno, uint32_t committed_end, int64_t elapsed_us, uint32_t spi_begin,
                              uint32_t spi_end);
  // One remount attempt after reader release: unmount, optionally power-cycle, mount, open a file.
  bool try_recover_();
  // Samples uxTaskGetStackHighWaterMark() for the writer task and keeps the running minimum. Called
  // from writer_loop_() only — after try_recover_() returns and on the retention cadence, never
  // every pass (see sd_logger.cpp for why).
  void sample_writer_stack_();
  // Is there a file to write into right now? The writer's drain loops all gate on this, because a
  // write that fails mid-pass must not have the rest of the pass silently discarded into it.
  bool file_ok_() const { return this->fd_ >= 0; }

  // --- the write path (spec §5 D6, §6). Writer task only. ---
  // Records are formatted directly into block_ at the write cursor; block_ hands
  // whole sectors to write(). Nothing here uses stdio: a FILE* and setvbuf buy
  // nothing once the writer owns its own buffer, and they cost a lock per line.
  void write_record_(const LogRecord &rec, uint64_t now64);
  void write_text_(const TextRecord &rec, uint64_t now64);
  // Reserve room for one line, flushing whole sectors first if the buffer is
  // running low. Returns false when the file is not writable.
  bool ensure_room_(size_t need);
  void commit_line_(size_t len);
  // Push whole sectors to the card. `all` also writes the sub-sector remainder,
  // which is only ever correct as the last write of a file.
  bool flush_block_(bool all);
  bool writable_pass_() const { return this->file_ok_() && this->held_write_len_ == 0; }
  void finish_card_full_hold_();
  void flush_batch_if_due_();
  int sync_fd_();
  void sync_file_();
  void sync_existing_file_();
  // Header block: #sdlog, #ident, one #src per declared source, #types, #flags, #pad.
  void write_file_header_();
  // `#ident` (spec F1j): node name, MAC, build, ELF digest, config hash, project — once, in setup().
  void capture_ident_();
  // The card half of `#ident`: the CID of the card just mounted, or none.
  void capture_card_ident_();
  void write_utc_marker_();
  // `#clock` (docs/sd_logger-clock-spec.md): the current best clock restated at `now64`.
  void write_clock_line_(uint64_t now64);
  // Once per boot, before the first file opens: read the card's newest tails, decide the boot clock.
  void learn_clock_();
  // The boot read (clock spec C5): the clock floor from the newest tail that has one, and in the
  // same read the F2c seal of every torn `.LOG` among the three newest files.
  bool read_card_tails_(ClockPoint *end, uint32_t *seq_out);
  // F2c for one `.LOG` the boot read classified: seal it if torn, count and say so if that failed.
  void seal_torn_file_(uint32_t seq, const char *path, const TornTailScanner &tail);
  // `#drop` markers, emitted only when a counter actually moves (spec D4/F1d).
  void write_drop_markers_(uint64_t now64, bool closing = false);

  // --- the `#gap` window between "retention deleted it" and "the card says so" (design §7/§7a) ---
  // A window leaves CollectionPolicy once and never goes back, so from `take_pending_discards()`
  // until the line stating it has actually reached the card, the writer is the only thing holding
  // it. These three keep that window alive across every accident in between.
  //
  // Why it cannot simply be formatted and forgotten: `commit_line_()` moves bytes into `block_`,
  // not onto the card, and `enter_failed_()` resets `block_` — so a write error in the same 20 ms
  // pass discards up to 4 KB of committed lines. `#drop` survives that because `format_drop()`
  // carries a lifetime `total` column a reader can recover from; `format_gap()` carries deltas only,
  // and a lost line means the loss is stated nowhere on the card, ever.
  //
  // Fold a window retention just emptied into the one the writer still owes a line for.
  void owe_gap_(const DiscardStats &window);
  // Spend the in-flight window once the bytes behind its line have gone through write().
  void retire_gap_if_durable_();
  // The block buffer is about to lose what is committed in it: any in-flight window goes back to
  // being owed, so it lands in the next file instead of vanishing. Called at **every** `block_`
  // reset — that is the whole invariant, and a new reset that forgets it re-opens this hole.
  void drop_unflushed_gap_();
  // The single close path: `#close,<t_us>,<reason>`, flush, fsync, close. False when the final
  // flush failed, in which case the file is already down and recovery is armed — the caller must
  // not go on to open a successor.
  bool close_file_(const char *reason);

  // Pins / SD config
  int8_t clk_pin_{-1}, mosi_pin_{-1}, miso_pin_{-1}, cs_pin_{-1};
  int8_t card_power_pin_{-1};
  uint32_t clock_hz_{20000000};
  // Snapshot of the last successful mount, read by dump_config on the main loop.
  std::atomic<uint32_t> card_max_freq_khz_{0};
  std::atomic<int> card_real_freq_khz_{0};
  std::string mount_point_{"/sdcard"};
  bool format_if_mount_failed_{false};

  // Ring
  LogRecord *ring_{nullptr};
  uint32_t buffer_depth_{2048};
  uint32_t ring_mask_{0};
  std::atomic<uint32_t> head_{0};  // producer index
  std::atomic<uint32_t> tail_{0};  // consumer index
  portMUX_TYPE ring_mux_ = portMUX_INITIALIZER_UNLOCKED;
  // Consumer inactivity timeout, refreshed by successful pops and observations of an empty FIFO.
  // This is not a per-record residence-time limit; continuously streaming queues never expire.
  static constexpr uint64_t QUEUE_MAX_AGE_US = 600000000ULL;
  uint64_t ring_observed_us_{0};
  std::atomic<uint32_t> ring_high_water_{0};
  uint64_t record_sample_us_{0};

  // Text ring (source S4, spec D9). Its own ring because a log line is
  // variable-length and cannot share the fixed-size record ring; drained by the
  // same writer in the same pass.
  TextRecord *text_ring_{nullptr};
  uint16_t text_depth_{0};  // 0 = capture disabled
  uint16_t text_mask_{0};
  volatile uint16_t text_head_{0};
  volatile uint16_t text_tail_{0};
  portMUX_TYPE text_mux_ = portMUX_INITIALIZER_UNLOCKED;
  uint64_t text_observed_us_{0};
  uint64_t text_sample_us_{0};
  uint8_t log_level_{0};

  // File / write policy
  int fd_{-1};
  BlockBuffer block_;
  UnflushedRecordTracker unflushed_records_;
#if defined(ESPCARS_SD_LATENCY_ACTIVE) && defined(USE_SD_LOGGER_CAN_TAP)
  RecordLatencyTracker record_latency_;
#endif
  PendingDrops pending_drops_;
  char *block_storage_{nullptr};
  int64_t first_full_sector_us_{0};  // writer-only, valid while a whole sector is pending
  std::atomic<uint32_t> seq_{0};
  uint32_t max_file_size_{16u * 1024 * 1024};
  uint32_t max_file_seconds_{0};  // 0 = unbounded, i.e. rotation on size alone
  uint32_t file_bytes_{0};        // bytes appended to the *current* file; drives rotation
  // When the open file was opened, for the time bound. Microseconds off the same monotonic clock
  // every record is stamped from, so the two bounds are read against one timebase.
  uint64_t file_opened_us_{0};
  uint32_t sync_interval_ms_{2000};
  uint32_t last_sync_ms_{0};
  uint32_t last_retention_ms_{0};
  size_t held_write_len_{0};  // Exact unwritten span, including a partial sector at close.
  int64_t card_full_since_us_{0};
  bool close_flush_pending_{false};
  std::atomic<bool> card_full_hold_{false};
  std::atomic<uint32_t> card_full_holds_{0};
  std::atomic<uint32_t> card_full_hold_ms_{0};

  // Tag -> type letter + label, built at codegen and re-emitted as `#src` lines
  // into every file so a card explains itself without the YAML (spec §6 F1d).
  SourceTable sources_;

  // Configured identity, paid once in each header rather than on every record.
  std::string origin_;
  // What `#ident` states (spec F1j). Captured once, so a header costs no lookups. Written by setup()
  // and by mount_card_(), read by write_file_header_() — all on the task that owns the card.
  FileIdent ident_;

  // A sync callback runs outside the writer task. This tiny critical section
  // publishes its two 64-bit values as one pair; record formatting never takes it.
  portMUX_TYPE utc_mux_ = portMUX_INITIALIZER_UNLOCKED;
  UtcAnchor utc_anchor_;
  uint32_t utc_generation_{0};
  uint32_t utc_emitted_generation_{0};
  // Under utc_mux_ as well: the best clock the header states, and the T3/T4 floor kept for C8.
  ClockPoint clock_best_;
  ClockPoint clock_floor_;
  // Main loop only (setup() and the time-sync callback): the system clock as setup() found it, so
  // a callback that finds it unchanged is not taken for a sync (clock spec C12).
  SysClockSample setup_clock_;
  uint32_t clock_unstepped_syncs_{0};
  std::atomic<uint32_t> clock_back_{0};
  // Writer-task only: the restatement cadence (clock spec §4), and whether learn_clock_() has run.
  uint32_t clock_bytes_since_{0};
  uint64_t clock_last_us_{0};
  bool clock_learned_{false};

  // The stamp column's delta chain (spec §6 F1h). Writer-task only, like `block_`, and reset by
  // write_file_header_() so every sealed chunk decodes without the chunks before it.
  DeltaClock stamps_;

  // Writer counters are independently published; producers bump the drop counters.
  std::atomic<uint32_t> records_written_{0};
  std::atomic<uint32_t> bytes_written_{0};
  std::atomic<uint32_t> dropped_records_{0};
  std::atomic<uint32_t> text_dropped_{0};
  std::atomic<uint32_t> card_dropped_{0};
  std::atomic<uint32_t> write_lost_{0};
  std::atomic<uint32_t> write_lost_text_{0};
  // Confirm renames that failed with an error other than ENOENT. Writer task writes, httpd reads.
  std::atomic<uint32_t> confirm_rename_failed_{0};
  // Untracked files left on the card after mount or rotation. Writer/boot increments, loop reads.
  std::atomic<uint32_t> index_refused_{0};
  // F2c R3. Written once per boot read (setup, or the writer task after a first-mount recovery),
  // read from loop() and the httpd task.
  std::atomic<uint32_t> torn_unsealed_{0};
  // Last values written into a `#drop` marker, so a marker costs nothing on a
  // healthy run and appears the moment a counter moves.
  uint32_t marked_dropped_{0};
  uint32_t marked_text_dropped_{0};
  uint32_t marked_card_dropped_{0};
  uint32_t marked_write_lost_{0};
  uint32_t marked_tap_shutdown_lost_{0};
  // Record- and text-ring entries a close discarded still queued (emergency budget spent, or the
  // file gone). Written by the writer task, read by the main loop; surfaced as `#drop,…,ring_shutdown` /
  // `text_shutdown`.
  std::atomic<uint32_t> ring_shutdown_lost_{0};
  std::atomic<uint32_t> text_shutdown_lost_{0};
  uint32_t marked_ring_shutdown_lost_{0};
  uint32_t marked_text_shutdown_lost_{0};

  // VCC monitor / emergency
  int8_t vcc_adc_gpio_{-1};
  float vcc_threshold_v_{0.0f};
  float vcc_divider_{1.0f};
  uint32_t vcc_full_scale_mv_{3100};
  std::atomic<bool> dying_{false};
  // Written before the release-store on dying_, read after the acquire-load, so
  // the writer task always sees the reason that set the flag.
  std::atomic<const char *> close_reason_{"emergency"};
  adc_oneshot_unit_handle_t adc_handle_{nullptr};
  adc_channel_t vcc_adc_channel_{ADC_CHANNEL_0};
  // The eFuse calibration curve. Without it the raw-count estimate below reads ~26 % low on the
  // C6 — measured 8.94 V for a rail an esphome `adc:` on the same pin put at 12.07 V — which
  // trips the emergency close on a perfectly healthy supply and latches logging off for the run.
  // Null means no scheme was available and the linear fallback is in use; the fallback is
  // announced at setup precisely because it is the broken path.
  adc_cali_handle_t adc_cali_{nullptr};

  // Card recovery (spec §7 Layer C)
  RecoveryPolicy recovery_;
  bool recovery_power_cycle_{false};
  bool write_recovery_stopped_{false};
  mutable portMUX_TYPE status_mux_ = portMUX_INITIALIZER_UNLOCKED;
  WriteFailureSnapshot write_failure_pub_{};
  void publish_runtime_status_();
  std::atomic<uint32_t> recovery_attempts_pub_{0};
  std::atomic<uint32_t> recovery_delay_pub_{0};
  std::atomic<uint32_t> recovery_busy_timeout_pub_{0};
  std::atomic<bool> recovery_enabled_pub_{false};
  std::atomic<const char *> recovery_state_pub_{"off"};

  LastWriteFailure last_write_failure_{};

  // Chunk lifecycle, rotation bounds and retention (design §3/§4/§7). The *card* has one mutator,
  // the writer task (§8): the boot scan fills the index, close_file_() seals, retention_pass_()
  // discards, drain_confirms_() renames. The *index* is shared with the collection server's httpd
  // task, which is what §8 alone does not settle and §8a does — every access below goes through
  // `index_mux_`, including the writer's own, and `dump_config`/the stats line still report
  // configured values only because those are written by codegen before any task exists.
  CollectionPolicy collection_;
  // Counts from the scan, consumed by mount retention.
  uint32_t mount_surplus_{0};
  uint32_t mount_newest_surplus_{0};
  uint32_t mount_newest_chunk_{0};
  bool ambiguous_numbering_{false};
  // §8a. Created in setup() only when a server was asked for; null otherwise, and `IndexLock` is
  // then a null check. Guards every `this->collection_.` in this component bar the accessors that
  // only read configuration — `enabled()`, `retention_percent()`, `should_rotate()` — which codegen
  // writes before any task exists and nothing changes afterwards.
  SemaphoreHandle_t index_mux_{nullptr};
  mutable std::atomic<uint32_t> index_lock_stalls_{0};
  // The collection server's port, and whether a server was asked for at all. Kept even in a build
  // without the server so dump_config can say what the config asked for.
  uint16_t collection_port_{0};
  bool collection_serve_{false};
  // Card fill, published by the writer for `GET /sdlog/status` and the sensor. > 100 is "not known
  // yet". Published rather than read on demand because reading it is an SD access, which neither the
  // httpd task nor the main loop may make (§9.4).
  static constexpr uint32_t CARD_FILL_UNKNOWN = 0xFFFFFFFFu;
  std::atomic<uint32_t> card_fill_pub_{CARD_FILL_UNKNOWN};
  static constexpr uint32_t UNCOLLECTED_UNKNOWN = 0xFFFFFFFFu;
  std::atomic<uint32_t> uncollected_pub_{UNCOLLECTED_UNKNOWN};
#ifdef USE_SD_LOGGER_COLLECTION_SERVER
  CollectionServer collection_server_{this};
  // Set by setup(), consumed by the first loop() pass — the server may NOT be started from setup().
  //
  // This component is `setup_priority::DATA` (600) and esphome's wifi component is
  // `setup_priority::WIFI` (250), so **sd_logger::setup() runs first**, and at that moment lwip does
  // not exist yet: no `esp_netif_init()`, no TCPIP core mutex. `httpd_start()` opens its control
  // socket immediately, so the first lwip call locks a null `sys_mutex` and the board dies in
  // FreeRTOS rather than in any code here — `assert failed: xQueueSemaphoreTake queue.c:1709
  // (( pxQueue ))`, on every boot, ~1.3 s in. Measured on Mr. Orange 2026-07-29, the first time
  // Phase B was ever flashed; nothing in the test suite can see it, because
  // tests/components/sd_logger/common.yaml compiles this path and CI never runs it on hardware.
  //
  // The earlier "the socket binds on 0.0.0.0, so it does not need WiFi to be associated yet" is
  // still true and is not what was wrong: *association* is not needed, *initialisation* is, and the
  // two are different events. esphome runs loop() only once every component's setup() has returned,
  // so the first pass is the earliest point at which the stack is guaranteed up — and it is still
  // long before any association, which keeps the original intent intact.
  bool collection_server_pending_{false};
  // Start retry after a failed start (loop() only): 0 = no failure outstanding, else the current
  // backoff, measured from collection_server_failed_ms_.
  uint32_t collection_server_backoff_ms_{0};
  uint32_t collection_server_failed_ms_{0};
  // `confirm <seq, mount_generation>` intents, httpd task -> writer task (§8). Shallow on purpose: the collector is
  // strictly sequential, so more than one confirm can only be in flight if the writer has not run,
  // and a full queue is a 503 the client retries rather than a backlog nobody is draining.
  struct ConfirmIntent {
    uint32_t seq;
    uint32_t mount_generation;
  };
  // Protected by index_mux_; changes before each successful mount opens its serving gate.
  uint32_t mount_generation_{0};
  QueueHandle_t confirm_q_{nullptr};
  // Chunk transfers the httpd task currently holds a read fd for. Not a diagnostic: it is what
  // `unmount_card_()` waits on, because unmounting frees the VFS context those fds live in.
  std::atomic<uint32_t> transfers_in_flight_{0};
  std::atomic<bool> transfers_cancelled_{false};
  // **The serving gate.** "New transfers may be granted", and the reason `unmount_card_()`'s drain
  // is a barrier rather than a hope. Guarded by `index_mux_` and read in the *same* critical section
  // as the `find()`/`mark_serving()` pair in `collection_begin_serve()`, because the whole point is
  // that the two decisions cannot be split: the writer clears this flag before it starts draining,
  // so once the drain observes zero in-flight transfers, no later grant can create one.
  //
  // Without it, waiting for `transfers_in_flight_ == 0` proves only that no transfer was in flight
  // at the instant it was read. `collection_begin_serve()` granted on index state alone, so the
  // httpd task could open a read fd *after* the drain loop exited and `esp_vfs_fat_sdcard_unmount()`
  // would then free the VFS context that owns it — a use-after-free on the next `::read()` and a
  // second one on `~FdGuard`'s `::close()`. A longer timeout cannot fix that; only a closed state
  // can. Also gates `collection_confirm()`, so a confirm cannot be answered 200 into an intent queue
  // whose draining task is on its way out (the emergency path).
  //
  // Closed by `unmount_card_()` before the drain and opened by `finish_mount_()` after the scan,
  // retention and clock learning. It stays closed throughout an emergency close.
  bool serving_open_{false};
#endif

  // The `#gap` window the writer owes a line for, and the one a committed line already states.
  // Both survive `enter_failed_()`, a rotation and a remount, for the same reason
  // `marked_card_dropped_` survives `write_file_header_()`: the accounting outlives the file, and
  // the first marker pass of the next file is where the loss gets stated. `chunks == 0` is "none".
  DiscardStats gap_owed_{};
  DiscardStats gap_inflight_{};
  // File offset just past the committed `#gap` line, i.e. how much of *this* file has to reach the
  // card before `gap_inflight_` is spent. Meaningless without an in-flight window, and cleared with
  // it, because file offsets restart at every open.
  uint32_t gap_line_end_{0};
  // Lifetime discard totals, mirrored off the writer task for the stats line and template sensors.
  std::atomic<uint32_t> discarded_chunks_{0};
  std::atomic<uint32_t> discarded_kib_{0};

  // sdmmc / tasks
  sdmmc_card_t *card_{nullptr};
  void *dma_sector_{nullptr};  // the SD driver's bounce buffer, allocated at the first mount and never freed
  // Mount-failure instrument (contract: sd_diagnostics.h MountFailureFacts). Writer-task/setup
  // only, like the counters above — never read from another task, so no atomics.
  uint32_t mounts_ok_{0};
  uint32_t unmounts_ok_{0};
  int32_t last_unmount_err_{0};
  bool last_unmount_skipped_{false};
  std::atomic<TaskHandle_t> writer_task_{nullptr};
  // Notification and task retirement share this lock: no notifier may retain a deleted handle.
  portMUX_TYPE writer_mux_ = portMUX_INITIALIZER_UNLOCKED;
  // Completion is published after file, card and server cleanup, not inferred from a raw handle.
  std::atomic<bool> writer_stopped_{true};
  bool vcc_monitor_unavailable_{false};
  // Monitor task writes, loop()/httpd read. `failing` is VCC_READ_FAIL_LIMIT consecutive failed
  // reads, cleared by the next good read; the log line is once per boot.
  std::atomic<uint32_t> vcc_read_failures_{0};
  std::atomic<bool> vcc_read_failing_{false};
  bool vcc_read_fail_logged_{false};
  TaskHandle_t monitor_task_{nullptr};
#ifdef USE_SWITCH
  // Both are runtime-only diagnostics. The switch always starts OFF and its
  // state is deliberately not restored across a reboot.
  std::atomic<bool> debug_writer_freeze_requested_{false};
  std::atomic<bool> debug_writer_frozen_{false};
  std::atomic<bool> debug_writer_frozen_pending_{false};
  bool debug_reopen_after_freeze_{false};
  DebugWriterFreezeSwitch *debug_writer_freeze_switch_{nullptr};
#endif
  // When the previous writer pass started (µs since boot); 0 until the first pass. Writer task
  // only. Feeds the pass-gap warning — the direct measurement of the writer outages §4.3 could
  // only infer from tap-ring burst sizes.
  int64_t last_pass_us_{0};
  // Minimum free bytes ever seen on the writer task stack; 0 until first sampled.
  // Written only by the writer task, read by the status server.
  std::atomic<uint32_t> writer_stack_min_free_{0};
  std::atomic<bool> mounted_{false};
  bool spi_bus_ok_{false};
  uint32_t mounted_card_sectors_{0};
  uint32_t mounted_volume_first_lba_{0};
  uint32_t mounted_volume_sectors_{0};
  // True while the current mount only exists because the card's latched "in idle state" bit is
  // being masked. Worth surfacing rather than hiding: the card is working but has not completed a
  // real initialisation since it last had power, so the next power cycle is still owed to it.
  std::atomic<bool> degraded_identification_{false};
  enum class CapacityState : uint8_t {
    CAPACITY_STATE_HEALTHY,
    CAPACITY_STATE_VOLUME_TOO_BIG,
    CAPACITY_STATE_SELF_TEST_FAILED,
  };
  std::atomic<CapacityState> capacity_state_{CapacityState::CAPACITY_STATE_HEALTHY};
  // A single state prevents a new request from observing an old park acknowledgement.
  enum class FormatWriterState : uint8_t {
    FORMAT_WRITER_STATE_IDLE,
    FORMAT_WRITER_STATE_REQUESTED,
    FORMAT_WRITER_STATE_PARKED,
  };
  std::atomic<FormatWriterState> format_writer_state_{FormatWriterState::FORMAT_WRITER_STATE_IDLE};
  std::atomic<bool> confine_format_in_progress_{false};

  // Stats logging
  uint32_t stats_log_interval_ms_{60000};
  void log_stats_();
  StallWarning write_stall_warning_;
  StallWarning pass_gap_warning_;

#ifdef USE_SD_LOGGER_CAN_TAP
  struct CanTap {
    can_gateway::GatewayPort *port{nullptr};
    uint8_t source{0};
    can_gateway::HealthWatch health_watch;  // Main-loop only; the drain task never reads it.
    const char *label{""};
    // Last value written into this tap's `#drop` marker. Per tap, not summed:
    // one segment falling behind is a different diagnosis from both doing so.
    uint32_t marked_dropped{0};
    // Consumer-only progress timestamps for the two unchanged ISR queues.
    uint64_t rx_observed_us{0};
    uint64_t tx_observed_us{0};
    uint32_t marked_shutdown_lost{0};
    // The gateway owns per-ring accepted atomics. These are per-port aggregates maintained by the
    // sole drain task: accepted -> drained -> record-ring accepted localises the first divergence.
    std::atomic<uint32_t> drained{0};
    std::atomic<uint32_t> record_ring_accepted{0};
    std::atomic<uint32_t> shutdown_lost{0};
  };
  CanTap can_taps_[SD_LOGGER_CAN_TAP_MAX]{};
  uint8_t can_tap_count_{0};
  // The tap rings' single consumer (the SPSC contract allows exactly one), and it is NOT the
  // writer: the writer spends up to hundreds of ms inside one card call — sdspi busy-polls a
  // card's internal write stall with the FATFS volume mutex held — and for as long as it does,
  // whoever drains the taps is not running. §4.3 measured 4765 records lost that way in 6
  // stall-shaped bursts. So a dedicated task pops the tap rings into the record ring, which never
  // touches the card and absorbs buffer_depth / total record rate of writer outage — and whose
  // fill is exactly what the collection server's backpressure_() throttles transfers on.
  static void tap_drain_trampoline(void *arg) { static_cast<SdLogger *>(arg)->tap_drain_loop_(); }
  void tap_drain_loop_();
  void report_tap_health_();
  TaskHandle_t tap_drain_task_{nullptr};
#endif
};

#ifdef USE_SD_LOGGER_CAN_TAP
// Checks default priorities only; a YAML setup_priority: override is not checked.
static_assert(SdLogger::SETUP_PRIORITY < can_gateway::CanGateway::SETUP_PRIORITY,
              "tap drain needs the rings can_gateway allocates in its setup()");
#endif

#ifdef USE_SWITCH
/// A diagnostic-only control. Its published state is an acknowledgement from
/// the writer task, not merely the request made by a remote client.
class DebugWriterFreezeSwitch final : public switch_::Switch, public Component, public Parented<SdLogger> {
 public:
  void setup() override {
    // Explicitly ignore every persisted switch value: a reboot must always
    // bring the logger up able to write.
    this->parent_->set_debug_writer_freeze_requested(false);
    this->publish_state(false);
  }

  void publish_frozen(bool frozen) { this->publish_state(frozen); }

 protected:
  void write_state(bool state) override { this->parent_->set_debug_writer_freeze_requested(state); }
};
#endif

// sd_logger.log action (source S1).
template<typename... Ts> class LogAction final : public Action<Ts...> {
 public:
  explicit LogAction(SdLogger *parent) : parent_(parent) {}

  TEMPLATABLE_VALUE(uint32_t, can_id)
  void set_source(uint8_t source) { this->source_ = source; }
  void set_data_static(const std::vector<uint8_t> &data) { this->data_static_ = data; }
  void set_data_template(std::function<std::vector<uint8_t>(Ts...)> func) { this->data_func_ = func; }

  void play(const Ts &...x) override {
    if (this->data_func_.has_value()) {
      this->emit_((*this->data_func_)(x...), x...);
    } else {
      this->emit_(this->data_static_, x...);
    }
  }

 protected:
  void emit_(const std::vector<uint8_t> &data, const Ts &...x) {
    uint8_t flags = 0;
    uint8_t len = data.size() > 8 ? 8 : static_cast<uint8_t>(data.size());
    if (data.size() > 8)
      flags |= REC_FLAG_TRUNCATED;
    this->parent_->log_frame(this->source_, this->can_id_.value(x...), flags, data.data(), len);
  }

  SdLogger *parent_;
  uint8_t source_{0};
  std::vector<uint8_t> data_static_;
  optional<std::function<std::vector<uint8_t>(Ts...)>> data_func_;
};

}  // namespace esphome::sd_logger

// Isolated boundary fakes; the generated includes are production method bodies.
#include "harness.h"
#include "espcars_task_priorities.h"
#include "collection_policy.h"
#include "log_record.h"
#include "log_state.h"
#include "log_format.h"
#include "clock_basis.h"
#include "card_reset.h"
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include "sd_diagnostics.h"
#include "recovery_policy.h"
#include "tap_translate.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <functional>
#include <mutex>
#include <new>
#include <optional>
#include <cstdlib>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
#include <cinttypes>
#include <cerrno>

namespace {
thread_local bool count_allocations = false;
thread_local size_t allocation_count = 0;
}  // namespace
void *operator new(size_t size) {
  if (count_allocations)
    ++allocation_count;
  if (void *ptr = std::malloc(size ? size : 1))
    return ptr;
  throw std::bad_alloc();
}
void *operator new[](size_t size) { return ::operator new(size); }
void operator delete(void *ptr) noexcept { std::free(ptr); }
void operator delete[](void *ptr) noexcept { std::free(ptr); }
// GCC (-fsized-deallocation, the default in C++14 and later) calls the sized
// forms; without them they reach the sanitizer's own delete for memory our
// operator new took from malloc, and ASan aborts with alloc-dealloc-mismatch.
void operator delete(void *ptr, size_t) noexcept { std::free(ptr); }
void operator delete[](void *ptr, size_t) noexcept { std::free(ptr); }

using namespace esphome::sd_logger;
#define USE_SD_LOGGER_COLLECTION
#define USE_SWITCH
#define USE_SD_LOGGER_CAN_TAP
#define USE_SD_LOGGER_COLLECTION_SERVER
#define USE_SD_LOGGER_UNCOLLECTED
#define USE_BINARY_SENSOR
#define USE_SENSOR
#define USE_TEXT_SENSOR
// A compile-time constant in the firmware; the tests need both values.
static bool CARD_FILL_SENSOR = false;  // NOLINT(readability-identifier-naming)
// Counts what goes out to the API, one entry per publish_state().
template<typename T, typename Arg = T> struct FakeEntity {
  std::vector<T> published;
  bool has_state() const { return !published.empty(); }
  T get_raw_state() const { return published.back(); }
  void publish_state(Arg state) { published.push_back(state); }
};
namespace binary_sensor {
using BinarySensor = FakeEntity<bool>;
}
namespace text_sensor {
using TextSensor = FakeEntity<std::string, const char *>;
}
namespace sensor {
struct Sensor : FakeEntity<float> {
  float get_raw_state() const { return published.empty() ? NAN : published.back(); }
};
}  // namespace sensor
static constexpr const char *TAG = "sd_logger";
static std::vector<std::string> logs;
static std::vector<char> log_levels;
template<typename... Ts> static void fake_log(char level, const char *, const char *fmt, const Ts &...args) {
  log_levels.push_back(level);
  if constexpr (sizeof...(args) == 0) {
    logs.emplace_back(fmt);
  } else {
    char line[512];
    std::snprintf(line, sizeof(line), fmt, args...);
    logs.emplace_back(line);
  }
}
#define ESP_LOGW(...) fake_log('W', __VA_ARGS__)
#define ESP_LOGE(...) fake_log('E', __VA_ARGS__)
#define ESP_LOGI(...) fake_log('I', __VA_ARGS__)
#define LOG_STR(s) s
#define portENTER_CRITICAL(m) (m)->lock()
#define portEXIT_CRITICAL(m) (m)->unlock()
#define taskENTER_CRITICAL(m) (m)->lock()
#define taskEXIT_CRITICAL(m) (m)->unlock()
constexpr int ESP_ERR_INVALID_ARG = 0x102;
constexpr int ESP_ERR_TIMEOUT = 0x107;
constexpr int ESP_OK = 0, pdTRUE = 1, pdPASS = 1;
constexpr uint32_t UNMOUNT_DRAIN_MS = 2500;
constexpr size_t FAT_PARTITION_COUNT = 4;
constexpr size_t FAT_PARTITION_TABLE_OFFSET = 446, FAT_PARTITION_ENTRY_BYTES = 16;
using esp_err_t = int;
using spi_host_device_t = int;
constexpr int SDSPI_DEFAULT_HOST = 0, MALLOC_CAP_DEFAULT = 0, MALLOC_CAP_DMA = 1, MALLOC_CAP_INTERNAL = 2,
              MALLOC_CAP_8BIT = 4;
using TaskHandle_t = void *;
struct sdmmc_card_t {
  struct {
    uint32_t sector_size = 512, capacity = 10000;
  } csd;
};
struct RawFat32Geometry {
  uint32_t volume_lba;
  uint16_t bytes_per_sector;
  uint8_t sectors_per_cluster;
  uint16_t reserved_sectors;
  uint8_t fat_count;
  uint32_t fat_sectors, root_cluster, fat_lba, data_lba;
};
#include "sd_logger_text.inc"
struct ConfirmIntent {
  uint32_t seq;
  uint32_t mount_generation;
};
struct Queue {
  std::deque<ConfirmIntent> values;
  bool receive_ok = true;
};
using QueueHandle_t = Queue *;
#include "sd_logger_collection_page.inc"
using SemaphoreHandle_t = std::timed_mutex *;
static std::atomic<unsigned> semaphore_timeouts{0};
static bool force_index_timeout = false;
static int xSemaphoreTake(SemaphoreHandle_t mux, int ticks) {
  CHECK_EQ(ticks, 1000);
  // Cap wall-clock time in the fake while exercising a real contended mutex.
  if (!force_index_timeout && mux->try_lock_for(std::chrono::milliseconds(2)))
    return pdTRUE;
  ++semaphore_timeouts;
  return 0;
}
static void xSemaphoreGive(SemaphoreHandle_t mux) { mux->unlock(); }
using esphome::encode_value_le;
static std::atomic<uint64_t> timer_us{0};
static uint64_t esp_timer_get_time() { return timer_us.load(); }
static uint32_t millis() { return timer_us / 1000; }
static struct {
  uint32_t get_loop_component_start_time() const { return millis(); }
} App;
static bool wdt_watches_task;
static unsigned wdt_feeds;
static int esp_task_wdt_status(TaskHandle_t) { return wdt_watches_task ? ESP_OK : -1; }
static int esp_task_wdt_reset() {
  CHECK(wdt_watches_task);
  ++wdt_feeds;
  return ESP_OK;
}
static int pdMS_TO_TICKS(int ms) { return ms; }
static std::function<void()> delay_hook, wait_hook, trace_hook, notify_hook, create_hook;
static int create_result = 0;
static int created_priority = 0;
static std::atomic<int> notifications{0};
static void xTaskNotifyGive(TaskHandle_t) {
  notifications++;
  if (notify_hook)
    notify_hook();
}
static std::vector<std::string> events;
static std::vector<int> sleeps;
static void vTaskDelay(int ms) {
  sleeps.push_back(ms);
  if (delay_hook)
    delay_hook();
}
static int last_notify_wait_ms = 0;
static void ulTaskNotifyTake(int, int timeout) {
  last_notify_wait_ms = timeout;
  if (wait_hook)
    wait_hook();
}
static int xQueueSend(Queue *q, const ConfirmIntent *v, int) {
  q->values.push_back(*v);
  return pdTRUE;
}
static int xQueuePeek(Queue *q, ConfirmIntent *v, int) {
  if (q->values.empty())
    return 0;
  *v = q->values.front();
  return pdTRUE;
}
static int xQueueReceive(Queue *q, ConfirmIntent *v, int n) {
  if (!q->receive_ok || !xQueuePeek(q, v, n))
    return 0;
  q->values.pop_front();
  return pdTRUE;
}
static int xQueueReset(Queue *q) {
  q->values.clear();
  return pdTRUE;
}
constexpr int tskNO_AFFINITY = 0;
static int xTaskCreatePinnedToCore(void (*)(void *), const char *, uint32_t, void *, int priority, TaskHandle_t *out,
                                   int) {
  created_priority = priority;
  if (create_result == pdPASS)
    *out = reinterpret_cast<void *>(2);
  if (create_hook)
    create_hook();
  return create_result;
}
struct StaticTask_t {};
using StackType_t = uint8_t;
static unsigned writer_creations = 0;
static TaskHandle_t xTaskCreateStatic(void (*)(void *), const char *, uint32_t size, void *, int priority,
                                      StackType_t *stack, StaticTask_t *tcb) {
  CHECK_EQ(size, SD_WRITER_STACK_BYTES);
  CHECK(stack != nullptr);
  CHECK(tcb != nullptr);
  ++writer_creations;
  created_priority = priority;
  if (create_hook)
    create_hook();
  return create_result == pdPASS ? reinterpret_cast<void *>(2) : nullptr;
}
static int closed = 0, unmounted = 0, unmount_result = ESP_OK;
static int failed_lba = -1;
static std::optional<ssize_t> write_result;
static int injected_write_errno = EIO;
static uint32_t spi_commands = 0;
static std::function<void()> close_hook, unmount_hook;
static int fake_close(int) {
  events.push_back("close");
  if (close_hook)
    close_hook();
  closed++;
  return 0;
}
#define close fake_close
static int esp_vfs_fat_sdcard_unmount(const char *, sdmmc_card_t *) {
  events.push_back("unmount");
  if (unmount_hook)
    unmount_hook();
  unmounted++;
  return unmount_result;
}
static void spi_bus_free(int) { events.push_back("bus_free"); }
static void vTaskDelete(void *) {}
constexpr uint32_t TAP_DRAIN_POLL_MS = 5;
static const char *esp_err_to_name(int) { return "fake"; }
static size_t free_heap = 100000;
// RTC RAM is internal but not DMA-capable, and must not count.
static size_t heap_caps_get_free_size(int caps) { return free_heap + ((caps & MALLOC_CAP_DMA) != 0 ? 0 : 16384); }
static size_t heap_caps_get_largest_free_block(int) { return 65536; }
struct {
  SdSpiTraceSummary summarize(uint32_t, uint32_t) {
    if (trace_hook)
      trace_hook();
    SdSpiTraceSummary summary{};
    summary.commands = spi_commands;
    return summary;
  }
  uint32_t write_index() { return 0; }
  void append(const SdSpiTraceEntry &) {}
} g_sdspi_trace;
struct SdSpiState {
  static std::atomic<bool> idle_bit_override;
};
std::atomic<bool> SdSpiState::idle_bit_override{false};
static uint8_t sectors[3][512];
static std::vector<uint32_t> sector_reads;
static int sdmmc_read_sectors(sdmmc_card_t *, void *out, uint32_t lba, int) {
  sector_reads.push_back(lba);
  if (lba >= 3 || static_cast<int>(lba) == failed_lba)
    return -1;
  std::memcpy(out, sectors[lba], 512);
  return ESP_OK;
}
struct FreezeSwitch {
  int calls = 0;
  void publish_frozen(bool) { calls++; }
};
// Observable hardware/VFS boundaries. Decisions remain in the extracted methods.
static int fsync_result = 0, rename_result = 0, rename_error = 0;
static int open_flags = 0, adc_unit_result = 0, adc_channel_result = 0;
static size_t adc_position = 0;
static std::vector<int> adc_samples;
static std::vector<size_t> write_lengths;
// Nonzero: the next write() accepts at most this many bytes (one short write), then the cap clears.
static size_t write_cap = 0;
static std::string written_bytes, rename_from, rename_to;
static std::function<void()> write_hook, sync_hook, gpio_hook, file_ok_hook;
struct FakeCardFile {
  std::string name;
  uint64_t bytes;
  int unlink_error = 0;
  bool present = true;
  bool directory = false;
};
static std::optional<std::vector<FakeCardFile>> card_files;
static size_t open_card_file;
static auto find_card_file(const char *path) {
  const char *name = std::strrchr(path, '/') + 1;
  return std::find_if(card_files->begin(), card_files->end(),
                      [name](const FakeCardFile &file) { return file.present && file.name == name; });
}
static int fake_fsync(int) {
  events.push_back("fsync");
  if (sync_hook)
    sync_hook();
  errno = EIO;
  return fsync_result;
}
static ssize_t fake_write(int, const void *buf, size_t n) {
  events.push_back("write");
  if (write_hook)
    write_hook();
  write_lengths.push_back(n);
  if (write_result) {
    errno = *write_result < 0 ? injected_write_errno : 0;
    return *write_result;
  }
  if (write_cap != 0 && write_cap < n) {
    n = write_cap;
    write_cap = 0;
  }
  written_bytes.append(static_cast<const char *>(buf), n);
  if (card_files)
    (*card_files)[open_card_file].bytes += n;
  return static_cast<ssize_t>(n);
}
static bool seek_error = false;
static off_t fake_lseek(int, off_t, int) {
  const auto bytes = card_files ? (*card_files)[open_card_file].bytes : written_bytes.size();
  return seek_error ? -1 : static_cast<off_t>(bytes);
}
static unsigned open_calls, failed_opens;
static int open_error;
static int fake_open(const char *path, int flags, int) {
  ++open_calls;
  if (failed_opens != 0) {
    --failed_opens;
    errno = open_error;
    return -1;
  }
  open_flags = flags;
  if (card_files) {
    auto file = find_card_file(path);
    if (file != card_files->end() && file->directory) {
      errno = EACCES;
      return -1;
    }
    open_card_file = file - card_files->begin();
    if (file == card_files->end())
      card_files->push_back({std::strrchr(path, '/') + 1, 0});
  }
  return 10;
}
static int fake_rename(const char *from, const char *to) {
  rename_from = from;
  rename_to = to;
  errno = rename_error;
  return rename_result;
}
#define fsync fake_fsync
#define write fake_write
#define lseek fake_lseek
#define open fake_open
#define rename fake_rename
#define LOG_STR_LITERAL(s) s
using gpio_num_t = int;
using adc_channel_t = int;
using adc_unit_t = int;
constexpr int ADC_UNIT_1 = 1, ADC_ATTEN_DB_12 = 12, ADC_BITWIDTH_DEFAULT = 0;
struct adc_oneshot_unit_init_cfg_t {
  int unit_id;
};
struct adc_oneshot_chan_cfg_t {
  int atten, bitwidth;
};
static int adc_oneshot_io_to_channel(int gpio, adc_unit_t *unit, adc_channel_t *channel) {
  *unit = ADC_UNIT_1;
  *channel = gpio - 1;  // C5 ADC1 numbering.
  return gpio >= 1 && gpio <= 6 ? ESP_OK : ESP_ERR_INVALID_ARG;
}
static int adc_oneshot_new_unit(adc_oneshot_unit_init_cfg_t *cfg, void **handle) {
  CHECK_EQ(cfg->unit_id, 1);
  events.push_back("adc_unit");
  if (adc_unit_result == ESP_OK)
    *handle = reinterpret_cast<void *>(1);
  return adc_unit_result;
}
static int adc_oneshot_config_channel(void *, int channel, adc_oneshot_chan_cfg_t *) {
  CHECK_EQ(channel, 0);
  events.push_back("adc_channel");
  return adc_channel_result;
}
// A sample of ADC_READ_FAILS makes that read return an error instead of a value.
static constexpr int ADC_READ_FAILS = -1;
static int adc_oneshot_read(void *, int channel, int *out) {
  CHECK_EQ(channel, 0);
  // An unexpected extra read fails immediately rather than hanging the suite.
  CHECK(adc_position < adc_samples.size());
  if (adc_position >= adc_samples.size())
    throw std::runtime_error("unexpected ADC read");
  const int sample = adc_samples[adc_position++];
  if (sample == ADC_READ_FAILS)
    return -1;
  *out = sample;
  return ESP_OK;
}
static int adc_cali_raw_to_voltage(void *, int raw, int *mv) {
  *mv = raw;
  return ESP_OK;
}
static std::vector<std::pair<int, int>> gpio_levels;
static void gpio_set_level(int pin, int level) {
  if (gpio_hook)
    gpio_hook();
  gpio_levels.emplace_back(pin, level);
  events.push_back(level ? "power_on" : "power_off");
}
static const char *pcTaskGetName(void *) { return "host"; }
constexpr int SD_SPI_OPCODE_APP_OP_COND = 41, SD_SPI_OPCODE_SEND_STATUS = 13;
struct sdmmc_command_t {
  uint32_t opcode = 0, arg = 0, blklen = 0, datalen = 0, flags = 0;
  uint32_t response[4]{};
};
static int transaction_result = 0;
static int sdspi_host_do_transaction(int, sdmmc_command_t *) { return transaction_result; }
struct MountConfig {
  size_t allocation_unit_size = 0;
};
namespace can_gateway = esphome::can_gateway;
struct TapPort {
  can_gateway::PortHealth health_value{can_gateway::PortHealth::UP};
  can_gateway::PortHealth health() const { return health_value; }
  bool tx_enabled{true};
  can_gateway::PortHealth tx_state() const { return can_gateway::tx_state(this->health(), this->tx_enabled); }
  uint8_t index() const { return 1; }
  uint32_t lost = 0;
  uint32_t log_tap_dropped() const { return lost; }
  can_gateway::ObserveRing<8, can_gateway::TapRecord> rx, tx;
  decltype(rx) *log_tap_ring_ = &rx, *log_tap_tx_ring_ = &tx;
  std::atomic<uint16_t> log_tap_high_water_{0};
#include "sd_logger_tap_port.inc"
  bool enabled = true;
  auto *log_tap_ring() { return enabled ? log_tap_ring_ : nullptr; }
  auto *log_tap_tx_ring() { return enabled ? log_tap_tx_ring_ : nullptr; }
};
class SdLogger {
 public:
  SdLogger() { block_.attach(block_storage, sizeof(block_storage)); }
#include "sd_logger_getters.inc"
  void open_log(const char *);
  bool flush_block_(bool);
  void flush_batch_if_due_();
  bool ensure_room_(size_t);
  void commit_line_(size_t);
  int sync_fd_();
  void sync_file_();
  void sync_existing_file_();
  void emergency_close_();
  void monitor_loop_();
  float vcc_rail_volts_(int) const;
  bool try_recover_();
  esp_err_t init_card_with_latched_idle_recovery_(esp_err_t (*)(void *), void (*)(void *), void *);
  bool run_card_probe_ready_(CardReadyResult *) {
    events.push_back("probe");
    return probe_usable;
  }
  bool probe_usable = true;
  void maybe_rotate_(uint64_t);
  void rotate_file_();
  void open_rotated_file_();
  bool writable_pass_() const { return file_ok_() && held_write_len_ == 0; }
  void finish_card_full_hold_();
  void retention_pass_();
  void retention_at_mount_();
  void prune_surplus_at_mount_();
  bool reclaim_index_pressure_slot_(uint16_t &, bool, const uint32_t * = nullptr);
  uint32_t mount_surplus_ = 0;
  uint32_t mount_newest_surplus_ = 0;
  uint32_t mount_newest_chunk_ = 0;
  bool ambiguous_numbering_ = false;
  std::atomic<uint32_t> discarded_chunks_{0}, discarded_kib_{0};
  bool discard_retention_victim_(uint8_t, const uint32_t *keep = nullptr);
  void writer_loop_();
  void write_record_(const LogRecord &, uint64_t);
  void write_text_(const TextRecord &, uint64_t);
  void write_drop_markers_(uint64_t, bool closing = false);
  void owe_gap_(const DiscardStats &);
  void retire_gap_if_durable_();
  bool collection_begin_serve(uint32_t, uint32_t *, ChunkState *, bool * = nullptr);
  void collection_end_serve(uint32_t);
  bool collection_snapshot(CollectionIndexCursor &, CollectionIndexPage &) const;
  bool collection_status(uint32_t *, uint32_t *, uint32_t *, uint64_t *, bool *, uint32_t *) const;
  bool is_mounted() const { return mounted_; }
  void write_clock_line_(uint64_t now) {
    events.push_back("clock");
    clock_bytes_since_ = 0;
    clock_last_us_ = now;
  }
  void write_utc_marker_() {}
  void sample_writer_stack_() {}
  bool mount_card_(bool allow_format) {
    events.push_back(allow_format ? "mount_format" : "mount_no_format");
    // A failed mount leaves no card handle behind, as the production mount does.
    card_ = mount_result ? &card : nullptr;
    return mount_result;
  }
  bool mount_result = true;
  bool scan_next_seq_();  // Commits seq_ only after a complete walk. Unmounts on failure.
  void finish_mount_();
  void restart_after_format_(bool success, uint64_t total);
  const char *card_failure_{nullptr};
  void *dma_sector_{nullptr};
  void format_remount();
  std::atomic<uint32_t> index_refused_{0};
  void learn_clock_() { events.push_back("learn_clock"); }
  bool writable = true, fill_ok = true;
  uint8_t card_fill = 99;
  bool logging_permitted_() const { return writable; }
  const char *capacity_status() const { return "healthy"; }
  CardResetResult run_card_reset_(uint32_t budget) {
    events.push_back("reset");
    reset_budgets.push_back(budget);
    return reset_result;
  }
  std::vector<uint32_t> reset_budgets;
  CardResetResult reset_result{};
  bool card_fill_percent_(uint8_t *fill) {
    events.push_back("fill");
    *fill = card_fill;
    return fill_ok;
  }
  bool read_card_fill_(uint8_t *fill_out);
  void discard_block_();
  void publish_uncollected_();
  void publish_state_entities_();
  void publish_number_entities_();
  binary_sensor::BinarySensor *logging_binary_sensor_{nullptr};
  text_sensor::TextSensor *state_text_sensor_{nullptr};
  sensor::Sensor *card_fill_sensor_{nullptr}, *lost_records_sensor_{nullptr}, *uncollected_files_sensor_{nullptr};
  bool is_failed() const { return failed; }
  uint32_t get_write_lost_records() const { return write_lost_; }
  uint32_t get_write_lost_text_records() const { return write_lost_text_; }
  uint32_t get_tap_shutdown_lost_records() const { return 0; }
  bool capacity_degraded() const { return !writable; }
  const char *get_recovery_state() const { return mounted_ ? "mounted" : recovery_state_pub_.load(); }
  bool discard_reserved_chunk_on_card_(uint32_t, uint64_t, ChunkState, const char *, uint8_t, bool);
  bool discard_reserved_chunk_(uint32_t seq, uint64_t bytes, ChunkState state, const char *reason, uint8_t fill,
                               bool have_fill) {
    if (card_files)
      return this->discard_reserved_chunk_on_card_(seq, bytes, state, reason, fill, have_fill);
    events.push_back("discard");
    if (reclaim_victims) {
      collection_.clear_serving(seq);
      return seq != unlink_failure_seq && collection_.discard(seq);
    }
    return true;
  }
  bool reclaim_victims = false;
  uint32_t unlink_failure_seq = UINT32_MAX;
  void init_vcc_calibration_(int) { events.push_back("calibration"); }
  int8_t vcc_adc_gpio_ = 1, card_power_pin_ = -1;
  adc_channel_t vcc_adc_channel_ = 0;
  void *adc_handle_ = nullptr, *adc_cali_ = nullptr;
  float vcc_threshold_v_ = 10.5f, vcc_divider_ = 4.0f;
  uint32_t vcc_full_scale_mv_ = 3100;
  bool recovery_power_cycle_ = false;
  uint32_t file_bytes_ = 0, clock_bytes_since_ = 0;
  uint64_t file_opened_us_ = 0, clock_last_us_ = 0;
  uint32_t last_retention_ms_ = 0, sync_interval_ms_ = 2000;
  size_t held_write_len_ = 0;
  int64_t card_full_since_us_ = 0;
  bool close_flush_pending_ = false;
  std::atomic<bool> card_full_hold_{false};
  bool get_card_full_hold() const { return this->card_full_hold_.load(std::memory_order_acquire); }
  std::atomic<uint32_t> card_full_holds_{0}, card_full_hold_ms_{0};
  int64_t last_pass_us_ = 0;
  DiscardStats gap_owed_{}, gap_inflight_{};
  uint32_t gap_line_end_ = 0;
  std::atomic<uint32_t> records_written_{0}, bytes_written_{0}, card_fill_pub_{0};
  uint32_t marked_card_dropped_ = 0, marked_write_lost_ = 0, marked_dropped_ = 0;
  DeltaClock stamps_;
  SourceTable sources_;

  void unmount_card_();
  void publish_debug_writer_frozen_(bool);
  void debug_freeze_writer_();
  void notify_writer_();
  void finish_writer_();
  void on_shutdown();
  bool teardown();
  void request_emergency_close(const char *reason = "emergency");
  void drain_confirms_();
  void loop();
  void setup_writer();
  void start_monitor();
  void setup_mount();
  bool format_if_mount_failed_ = false, reached_writer_start_ = false;
  void tap_drain_loop_();
  void report_tap_health_();
  bool collection_raw_read_sector(uint32_t, uint8_t *, char *, size_t);
  bool collection_transfer_cancelled() const { return transfers_cancelled_.load(); }
  struct Tap {
    TapPort *port;
    uint8_t source = 1;
    const char *label = "mini";
    can_gateway::HealthWatch health_watch{};
    uint64_t rx_observed_us = 0, tx_observed_us = 0;
    std::atomic<uint32_t> drained{0}, record_ring_accepted{0}, shutdown_lost{0};
    uint32_t marked_dropped = 0, marked_shutdown_lost = 0;
  };
  TapPort port;
  Tap can_taps_[2]{{&port}};
  uint8_t can_tap_count_ = 1;
  TaskHandle_t tap_drain_task_ = nullptr;
  uint32_t mount_generation_ = 0;
  void header_baselines();
  void publish_runtime_status_();
  bool push_record(const LogRecord &);
  bool try_push_record_(const LogRecord &);
  bool pop_record_(LogRecord &);
  bool pop_text_(TextRecord &);
  void capture_write_failure_(int32_t, int, uint32_t, uint32_t, uint32_t, int, uint32_t, int64_t, uint32_t, uint32_t);
  enum class ConfirmResult {
    CONFIRM_RESULT_BUSY,
    CONFIRM_RESULT_NOT_TRACKED,
    CONFIRM_RESULT_IS_OPEN,
    CONFIRM_RESULT_CONFIRMED
  };
  ConfirmResult collection_confirm(uint32_t);
  bool file_ok_() const {
    if (file_ok_hook)
      file_ok_hook();
    return fd_ >= 0;
  }
  bool close_file_(const char *);
  bool open_next_file_on_card_(bool at_mount);
  void write_file_header_() {}
  bool open_next_file_(bool at_mount = false) {
    events.push_back("open_next");
    reopens++;
    if (card_files)
      return this->open_next_file_on_card_(at_mount);
    // A refused open leaves no fd, as `open()` returning -1 does in production.
    fd_ = open_next_ok ? 10 : -1;
    return open_next_ok;
  }
  bool open_next_ok = true;
  void enter_failed_(const char *, WriteFailureAction = WriteFailureAction::WRITE_FAILURE_ACTION_RETRY_RECOVERY);
  void drop_unflushed_gap_();
  void setup_stats();
  void log_stats_();
  uint32_t get_tap_high_water() const;
  uint32_t get_tap_dropped_records() const;
  void set_interval(uint32_t interval, std::function<void()> callback) {
    scheduled_ms = interval;
    stats_callback = std::move(callback);
  }
  std::function<void()> stats_callback;
  uint32_t stats_log_interval_ms_ = 0, scheduled_ms = 0;
  bool start_writer_();
  static void writer_trampoline(void *) {}
  static void monitor_trampoline(void *) {}
  void mark_failed(const char *) { failed = true; }
  void status_set_warning() { warning = true; }
  void status_clear_warning() { warning = false; }
  void enable_loop_soon_any_context() {}
  std::timed_mutex index_mutex;
  std::mutex ring_mux_, text_mux_, writer_mux_;
  mutable std::mutex status_mux_;
  SemaphoreHandle_t index_mux_ = &index_mutex;
  mutable std::atomic<uint32_t> index_lock_stalls_{0};
  CollectionPolicy collection_;
  Queue queue;
  Queue *confirm_q_ = &queue;
  std::atomic<uint32_t> transfers_in_flight_{0};
  std::atomic<bool> transfers_cancelled_{false};
  bool serving_open_ = true;
  int fd_ = 10;
  sdmmc_card_t card;
  sdmmc_card_t *card_ = &card;
  std::string mount_point_{"sdlog-host-missing"};
  char block_storage[BLOCK_BUF_SIZE]{};
  int64_t first_full_sector_us_ = 0;
  BlockBuffer block_;
  bool last_unmount_skipped_ = false, spi_bus_ok_ = true, degraded_identification_ = false;
  int32_t last_unmount_err_ = 0;
  uint32_t unmounts_ok_ = 0, last_sync_ms_ = 0;
  std::atomic<uint32_t> seq_{0};
  std::atomic<TaskHandle_t> writer_task_{reinterpret_cast<void *>(1)};
  TaskHandle_t monitor_task_ = nullptr;
  std::atomic<bool> dying_{false}, confine_format_in_progress_{false};
  enum class FormatWriterState : uint8_t {
    FORMAT_WRITER_STATE_IDLE,
    FORMAT_WRITER_STATE_REQUESTED,
    FORMAT_WRITER_STATE_PARKED,
  };
  std::atomic<FormatWriterState> format_writer_state_{FormatWriterState::FORMAT_WRITER_STATE_IDLE};
  std::atomic<bool> debug_writer_freeze_requested_{false}, debug_writer_frozen_{false},
      debug_writer_frozen_pending_{false};
  std::atomic<bool> writer_stopped_{false};
  StallWarning write_stall_warning_, pass_gap_warning_;
  bool debug_reopen_after_freeze_ = false;
  FreezeSwitch sw;
  FreezeSwitch *debug_writer_freeze_switch_ = &sw;
  std::atomic<const char *> close_reason_{"emergency"};
  std::atomic<bool> mounted_{true};
  bool failed = false, warning = false;
  int reopens = 0;
  struct {
    void stop() { events.push_back("server_stop"); }
    bool ok = true;
    std::function<void()> on_start;
    bool start(int) {
      events.push_back("server_start");
      if (on_start)
        on_start();
      return ok;
    }
  } collection_server_;
  bool seed_size(const char *path);
  void mount_fill();
  static constexpr uint32_t CARD_FILL_UNKNOWN = 0xFFFFFFFFu;
  static constexpr uint32_t UNCOLLECTED_UNKNOWN = 0xFFFFFFFFu;
  std::atomic<uint32_t> uncollected_pub_{UNCOLLECTED_UNKNOWN};
  uint32_t collection_server_backoff_ms_ = 0, collection_server_failed_ms_ = 0;
  std::atomic<uint32_t> write_lost_text_{0}, vcc_read_failures_{0}, confirm_rename_failed_{0};
  std::atomic<bool> vcc_read_failing_{false};
  bool vcc_read_fail_logged_ = false;
  bool collection_server_pending_ = false;
  uint16_t collection_port_ = 0;
  LogRecord records[4];
  LogRecord *ring_ = records;
  std::atomic<uint32_t> head_{0}, tail_{0}, ring_high_water_{0};
  uint32_t ring_mask_ = 3, buffer_depth_ = 4;
  TextRecord texts[4];
  TextRecord *text_ring_ = texts;
  uint16_t text_head_ = 0, text_tail_ = 0, text_mask_ = 3;
  static constexpr uint64_t QUEUE_MAX_AGE_US = 600000000ULL;
  uint64_t ring_observed_us_ = 0, text_observed_us_ = 0, record_sample_us_ = 0, text_sample_us_ = 0;
  bool is_debug_writer_frozen() const { return debug_writer_frozen_.load(); }
  bool vcc_monitor_unavailable_ = false;
  RecoveryPolicy recovery_;
  bool write_recovery_stopped_ = false;
  std::atomic<uint32_t> recovery_attempts_pub_{0}, recovery_delay_pub_{0}, recovery_busy_timeout_pub_{0};
  std::atomic<bool> recovery_enabled_pub_{false};
  std::atomic<const char *> recovery_state_pub_{"off"};
  UnflushedRecordTracker unflushed_records_;
  PendingDrops pending_drops_;
  std::atomic<uint32_t> write_lost_{0};
  std::atomic<uint32_t> dropped_records_{0}, card_dropped_{0}, text_dropped_{0};
  uint32_t marked_text_dropped_ = 0;
  std::atomic<uint32_t> ring_shutdown_lost_{0}, text_shutdown_lost_{0};
  uint32_t marked_ring_shutdown_lost_ = 0, marked_text_shutdown_lost_ = 0;
  uint32_t mounted_card_sectors_ = 0, mounted_volume_first_lba_ = 0, mounted_volume_sectors_ = 0;
  LastWriteFailure last_write_failure_{};
  WriteFailureSnapshot write_failure_pub_{};
};
struct httpd_req_t {
  std::string status{"200 OK"};
  std::string body;
  bool terminated{false};
  std::function<void()> on_chunk;
};

static constexpr esp_err_t ESP_FAIL = -1;
static constexpr int HTTPD_RESP_USE_STRLEN = -1;
static void httpd_resp_set_status(httpd_req_t *req, const char *status) { req->status = status; }
static void httpd_resp_set_type(httpd_req_t *, const char *) {}
static esp_err_t httpd_resp_send(httpd_req_t *req, const char *body, int length) {
  req->body.assign(body, length == HTTPD_RESP_USE_STRLEN ? std::strlen(body) : length);
  req->terminated = true;
  return ESP_OK;
}
static esp_err_t httpd_resp_send_chunk(httpd_req_t *req, const char *body, size_t length) {
  if (length == 0) {
    req->terminated = true;
  } else {
    req->body.append(body, length);
    if (req->on_chunk)
      req->on_chunk();
  }
  return ESP_OK;
}

class CollectionServer {
 public:
  SdLogger *parent_;
  const char *device_{"host"};
  esp_err_t serve_index_(httpd_req_t *req);
  void backpressure_();
  bool wait_for_heap_();
};
enum class ScanFault { NONE, OPEN, READ, CLOSE };
static ScanFault scan_fault, prune_fault;
static size_t prune_read_limit;
static unsigned directory_walks, closed_walks;
static std::vector<std::string> unlink_names;
static std::function<void(const char *)> unlink_hook;
static std::function<void(bool)> readdir_hook;
static bool scan_extra_chunk;
using BYTE = uint8_t;
using TCHAR = char;
constexpr unsigned FF_VOLUMES = 4;
constexpr BYTE AM_DIR = 0x10;
enum FRESULT { FR_OK, FR_DISK_ERR, FR_INVALID_DRIVE };
struct FF_DIR {
  size_t entries_read;
  bool pruning;
};
struct FILINFO {
  uint32_t fsize;
  BYTE fattrib;
  char fname[13];
};
static BYTE ff_diskio_get_pdrv_card(sdmmc_card_t *) { return 2; }
static FRESULT f_opendir(FF_DIR *dir, const TCHAR *path) {
  CHECK_EQ(std::string(path), std::string("2:/"));
  *dir = {0, ++directory_walks > 1};
  if (scan_fault == ScanFault::OPEN || (dir->pruning && prune_fault == ScanFault::OPEN))
    return FR_DISK_ERR;
  return FR_OK;
}
static FRESULT f_readdir(FF_DIR *dir, FILINFO *info) {
  if (readdir_hook)
    readdir_hook(dir->pruning);
  *info = {};
  if (card_files) {
    if (dir->pruning && prune_fault == ScanFault::READ && dir->entries_read >= prune_read_limit)
      return FR_DISK_ERR;
    while (dir->entries_read < card_files->size()) {
      const auto &file = (*card_files)[dir->entries_read++];
      if (file.present) {
        snprintf(info->fname, sizeof(info->fname), "%s", file.name.c_str());
        info->fsize = static_cast<uint32_t>(file.bytes);
        info->fattrib = file.directory ? AM_DIR : 0;
        return FR_OK;
      }
    }
    return FR_OK;
  }
  if (dir->entries_read++ == 0) {
    *info = {0, 0, "L0000041.LOG"};
    return FR_OK;
  }
  if (scan_extra_chunk && dir->entries_read == 2) {
    *info = {0, 0, "L0000040.LOG"};
    return FR_OK;
  }
  return scan_fault == ScanFault::READ ? FR_DISK_ERR : FR_OK;
}
static FRESULT f_closedir(FF_DIR *dir) {
  ++closed_walks;
  return (scan_fault == ScanFault::CLOSE || (dir->pruning && prune_fault == ScanFault::CLOSE)) ? FR_DISK_ERR : FR_OK;
}
static int fake_unlink(const char *path) {
  CHECK(card_files.has_value());
  unlink_names.emplace_back(std::strrchr(path, '/') + 1);
  events.push_back("unlink");
  if (unlink_hook)
    unlink_hook(path);
  auto file = find_card_file(path);
  if (file == card_files->end()) {
    errno = ENOENT;
    return -1;
  }
  if (file->unlink_error == 0 || file->unlink_error == ENOENT)
    file->present = false;
  errno = file->unlink_error;
  return errno == 0 ? 0 : -1;
}
static int fake_stat(const char *path, struct stat *info) {
  if (card_files) {
    const auto file = find_card_file(path);
    if (file != card_files->end()) {
      *info = {};
      info->st_mode = file->directory ? S_IFDIR : S_IFREG;
      return 0;
    }
  }
  errno = ENOENT;
  return -1;
}
#define stat(...) fake_stat(__VA_ARGS__)
#define unlink fake_unlink
static int esp_vfs_fat_info(const char *, uint64_t *, uint64_t *) { return ESP_OK; }
void report_index_lock_stall() { logs.emplace_back("chunk index lock stalled for at least 1 s"); }
#include "sd_logger_runtime.inc"
#undef stat
#undef unlink
#undef close
#undef fsync
#undef write
#undef lseek
#undef open
#undef rename

static void reset_fakes() {
  free_heap = 100000;
  scan_fault = prune_fault = ScanFault::NONE;
  prune_read_limit = directory_walks = closed_walks = 0;
  open_calls = failed_opens = 0;
  open_error = 0;
  card_files.reset();
  open_card_file = 0;
  unlink_names.clear();
  unlink_hook = {};
  readdir_hook = {};
  wdt_watches_task = false;
  wdt_feeds = 0;
  scan_extra_chunk = false;
  events.clear();
  sleeps.clear();
  write_lengths.clear();
  write_result.reset();
  injected_write_errno = EIO;
  spi_commands = 0;
  failed_lba = -1;
  unmount_result = ESP_OK;
  write_cap = 0;
  written_bytes.clear();
  rename_from.clear();
  rename_to.clear();
  gpio_levels.clear();
  adc_samples.clear();
  adc_position = 0;
  fsync_result = rename_result = rename_error = 0;
  adc_unit_result = adc_channel_result = transaction_result = 0;
  write_hook = sync_hook = close_hook = unmount_hook = gpio_hook = file_ok_hook = {};
  SdSpiState::idle_bit_override = false;
  delay_hook = {};
  wait_hook = {};
  trace_hook = {};
  notify_hook = {};
  create_hook = {};
  create_result = 0;
  writer_creations = 0;
  semaphore_timeouts = 0;
  timer_us = 0;
  closed = unmounted = 0;
  seek_error = false;
  notifications = 0;
  logs.clear();
  sector_reads.clear();
}

TEST(sdc1_reader_outlives_drain_deadline) {
  reset_fakes();
  SdLogger log;
  log.transfers_in_flight_ = 1;
  std::atomic<int> ticks{0};
  std::atomic<bool> released{false};
  std::thread reader([&] {
    while (ticks < 300)
      std::this_thread::yield();
    released = true;
    log.transfers_in_flight_ = 0;
  });
  delay_hook = [&] {
    ticks++;
    std::this_thread::yield();
  };
  log.unmount_card_();
  bool safe = released.load();
  ticks = 300;
  reader.join();
  CHECK(safe);
  CHECK(unmounted == 1);
}
TEST(sdc2_remount_drops_overlapping_confirm) {
  reset_fakes();
  SdLogger log;
  log.queue.values.push_back({7, 0});
  log.unmount_card_();
  CHECK(log.queue.values.empty());
}
TEST(sdc3_teardown_waits_for_close) {
  reset_fakes();
  SdLogger log;
  delay_hook = [] {};
  log.on_shutdown();
  CHECK(notifications > 0);
  CHECK(!log.teardown());
  log.writer_task_ = nullptr;
  log.writer_stopped_ = true;
  CHECK(log.teardown());
}
TEST(sdc4_freeze_callbacks_on_main_loop) {
  reset_fakes();
  SdLogger log;
  std::thread writer([&] { log.publish_debug_writer_frozen_(true); });
  writer.join();
  CHECK(log.sw.calls == 0);
  log.loop();
  CHECK(log.sw.calls == 1);
}
TEST(sdc5_format_exits_frozen_wait_without_reopen) {
  reset_fakes();
  SdLogger log;
  log.debug_writer_freeze_requested_ = true;
  int waits = 0;
  wait_hook = [&] {
    log.format_writer_state_ = SdLogger::FormatWriterState::FORMAT_WRITER_STATE_REQUESTED;
    if (++waits > 1)
      log.dying_ = true;
  };
  log.debug_freeze_writer_();
  CHECK(waits == 1);
  CHECK(log.reopens == 0);
}
TEST(sdc5_emergency_notifies_frozen_writer) {
  reset_fakes();
  SdLogger log;
  log.request_emergency_close();
  CHECK(notifications == 1);
}
static void partition_fixture() {
  std::memset(sectors, 0, sizeof(sectors));
  for (int i = 0; i < 2; i++) {
    sectors[0][446 + i * 16 + 4] = 0x0b;
    sectors[0][446 + i * 16 + 8] = i + 1;
  }
  auto *b = sectors[2];
  b[510] = 0x55;
  b[511] = 0xaa;
  b[12] = 2;
  b[13] = 8;
  b[14] = 32;
  b[16] = 2;
  b[36] = 10;
  b[44] = 2;
  b[32] = 100;
}
TEST(sdc6_partition_probe_preserves_mbr) {
  reset_fakes();
  partition_fixture();
  sdmmc_card_t card;
  uint32_t lba = 0, count = 0;
  CHECK(mounted_volume_bounds(&card, &lba, &count));
  CHECK(lba == 2);
  RawFat32Geometry g{};
  char error[128];
  CHECK(load_raw_fat32_geometry(&card, &g, error, sizeof(error)));
  CHECK(g.volume_lba == 2);
  // Geometry logger must also reach the second partition (the read fake is observed below).
  sector_reads.clear();
  log_fat_geometry(&card);
  CHECK(sector_reads == std::vector<uint32_t>({0, 1, 2}));
}
TEST(sdc7_writer_creation_failure_releases_card) {
  reset_fakes();
  SdLogger log;
  log.setup_writer();
  CHECK(!log.mounted_);
  CHECK(log.fd_ < 0);
  CHECK(log.failed);
  SdLogger restart;
  restart.confine_format_in_progress_ = true;
  restart.writer_task_ = nullptr;
  restart.restart_after_format_(true, 0);
  CHECK(restart.warning);
  CHECK(!restart.confine_format_in_progress_);
  CHECK(!restart.push_record(LogRecord{}));
  CHECK(restart.head_ == 0);
  CHECK(!restart.mounted_);
  CHECK(restart.fd_ < 0);
}
TEST(sdc10_recovery_and_freeze_expire_ambiguous_epoch) {
  reset_fakes();
  SdLogger log;
  LogRecord rec{};
  rec.t_us = 100;
  log.push_record(rec);
  timer_us = (1ULL << 32) + 200;
  LogRecord out{};
  CHECK(!log.pop_record_(out));
  CHECK(log.card_dropped_ == 1);
  log.text_head_ = 1;
  TextRecord text;
  CHECK(!log.pop_text_(text));
  CHECK(log.card_dropped_ == 2);
}
TEST(sdc11_rotation_preserves_text_loss) {
  reset_fakes();
  SdLogger log;
  log.text_dropped_ = 3;
  log.header_baselines();
  CHECK(log.marked_text_dropped_ == 0);
}
TEST(sdc12_monitor_task_creation_failure_visible) {
  reset_fakes();
  SdLogger log;
  log.start_monitor();
  CHECK(log.warning);
  CHECK(log.monitor_task_ == nullptr);
}
TEST(sdc13_failure_count_and_facts_publish_together) {
  reset_fakes();
  SdLogger log;
  bool consistent = false;
  // This executes after fact collection starts, before publication; a real reader thread checks it.
  trace_hook = [&] {
    std::thread http([&] { consistent = log.get_write_failures() == 0; });
    http.join();
  };
  log.capture_write_failure_(-1, EIO, 512, 123, 123, 0, 0, 100, 0, 1);
  CHECK(consistent);
  CHECK(log.get_write_failures() == 1);
  CHECK(log.get_last_write_offset() == 123);
}
TEST(sdc14_card_warning_on_loop_and_recovery) {
  reset_fakes();
  SdLogger log;
  log.enter_failed_("injected");
  log.loop();
  CHECK(log.warning);
  log.mounted_ = true;
  log.loop();
  CHECK(!log.warning);
}

TEST(sdc1_raw_transfer_cancels_before_next_card_read) {
  reset_fakes();
  SdLogger log;
  log.transfers_cancelled_ = true;
  uint8_t out[512];
  char error[128];
  CHECK(!log.collection_raw_read_sector(0, out, error, sizeof(error)));
  CHECK(sector_reads.empty());
}
TEST(sdc2_old_generation_cannot_confirm_replacement_card) {
  reset_fakes();
  SdLogger log;
  log.collection_.add(7, 512, ChunkState::CHUNK_STATE_SEALED);
  log.queue.values.push_back({7, 0});
  log.mount_generation_ = 1;
  log.drain_confirms_();
  CHECK(log.collection_.find(7)->state == ChunkState::CHUNK_STATE_SEALED);
  CHECK(log.queue.values.empty());
}
TEST(sdc10_tap_queues_expire_while_unmounted) {
  reset_fakes();
  SdLogger log;
  log.mounted_ = false;
  can_gateway::TapRecord tap{};
  log.port.rx.push(tap);
  log.port.tx.push(tap);
  timer_us = (1ULL << 32) + 10;
  delay_hook = [&] { log.dying_ = true; };
  std::thread drain([&] { log.tap_drain_loop_(); });
  drain.join();
  CHECK(log.port.rx.empty());
  CHECK(log.port.tx.empty());
  CHECK(log.card_dropped_ == 2);
}
TEST(sdc10_recent_queue_keeps_wrap_epoch) {
  reset_fakes();
  SdLogger log;
  timer_us = (1ULL << 32) - 10;
  LogRecord rec{};
  rec.t_us = static_cast<uint32_t>(timer_us.load());
  CHECK(log.push_record(rec));
  timer_us = (1ULL << 32) + 10;
  LogRecord out{};
  CHECK(log.pop_record_(out));
  CHECK(reconstruct_us(log.record_sample_us_, out.t_us) == (1ULL << 32) - 10);
}
TEST(sdc12_monitor_warning_survives_healthy_card) {
  reset_fakes();
  SdLogger log;
  log.start_monitor();
  log.loop();
  CHECK(log.warning);
}
TEST(sdc13_http_snapshots_remain_coherent_during_writes) {
  reset_fakes();
  SdLogger log;
  std::atomic<bool> done{false}, coherent{true};
  std::thread writer([&] {
    for (uint32_t i = 1; i <= 10000; i++)
      log.capture_write_failure_(-1, EIO, 512, i, i, 0, 0, 1, 0, 0);
    done = true;
  });
  do {
    const auto snapshot = log.get_write_failure_snapshot();
    if (snapshot.count != snapshot.facts.offset)
      coherent = false;
  } while (!done);
  writer.join();
  CHECK(coherent);
  CHECK(log.get_write_failures() == 10000);
}

TEST(sdc3_task_retirement_cannot_overlap_notification) {
  reset_fakes();
  SdLogger log;
  std::mutex mutex;
  std::condition_variable cv;
  bool notifying = false, release = false;
  notify_hook = [&] {
    std::unique_lock<std::mutex> lock(mutex);
    notifying = true;
    cv.notify_all();
    cv.wait(lock, [&] { return release; });
  };
  std::thread requester([&] { log.request_emergency_close(); });
  {
    std::unique_lock<std::mutex> lock(mutex);
    cv.wait(lock, [&] { return notifying; });
  }
  const bool available = log.writer_mux_.try_lock();
  CHECK(!available);
  if (available)
    log.writer_mux_.unlock();
  std::thread retiring([&] { log.finish_writer_(); });
  {
    std::lock_guard<std::mutex> lock(mutex);
    release = true;
  }
  cv.notify_all();
  requester.join();
  retiring.join();
  log.request_emergency_close();
  CHECK(notifications == 1);
  CHECK(log.teardown());
}

TEST(sdc3_completed_task_handle_is_not_republished_at_creation) {
  reset_fakes();
  SdLogger log;
  create_result = pdPASS;
  create_hook = [&] { log.finish_writer_(); };
  log.setup_writer();
  CHECK(log.writer_task_ == nullptr);
  CHECK(log.teardown());
  log.request_emergency_close();
  CHECK(notifications == 0);
}

TEST(sdc13_ring_occupancy_reads_during_production) {
  reset_fakes();
  SdLogger log;
  std::atomic<bool> done{false}, valid{true};
  std::thread producer([&] {
    for (int i = 0; i < 10000; i++)
      log.push_record(LogRecord{});
    done = true;
  });
  LogRecord rec{};
  do {
    if (log.ring_fill_percent() > 100)
      valid = false;
    log.pop_record_(rec);
  } while (!done);
  producer.join();
  CHECK(valid);
}

TEST(sdc10_record_stream_stays_nonempty_without_expiry) {
  reset_fakes();
  SdLogger log;
  CHECK(log.push_record(LogRecord{}));
  CHECK(log.push_record(LogRecord{}));
  for (uint32_t step = 1; step <= 12; step++) {
    timer_us = step * (SdLogger::QUEUE_MAX_AGE_US / 4);
    LogRecord record{};
    CHECK(log.pop_record_(record));
    CHECK(log.head_ != log.tail_);
    record.t_us = static_cast<uint32_t>(timer_us.load());
    CHECK(log.push_record(record));
  }
  CHECK(log.card_dropped_ == 0);
  CHECK(log.dropped_records_ == 0);
  CHECK(logs.empty());
}

TEST(sdc10_text_stream_stays_nonempty_without_expiry) {
  reset_fakes();
  SdLogger log;
  // Controlled text producer: keep two slots queued, so every real pop leaves one pending.
  log.text_head_ = 2;
  for (uint32_t step = 1; step <= 12; step++) {
    timer_us = step * (SdLogger::QUEUE_MAX_AGE_US / 4);
    TextRecord text{};
    CHECK(log.pop_text_(text));
    CHECK(log.text_head_ != log.text_tail_);
    log.texts[log.text_head_].t_us = static_cast<uint32_t>(timer_us.load());
    log.text_head_ = (log.text_head_ + 1) & log.text_mask_;
  }
  CHECK(log.card_dropped_ == 0);
  CHECK(logs.empty());
}

// A full record ring must leave the record in its tap ring: nothing is lost while either ring holds it.
static std::vector<uint32_t> run_tap_drain(SdLogger &log, unsigned passes, std::function<void(unsigned)> between) {
  std::vector<uint32_t> seen;
  unsigned pass = 0;
  delay_hook = [&] {
    between(++pass);
    if (pass == passes)
      log.dying_ = true;
  };
  std::thread drain([&] { log.tap_drain_loop_(); });
  drain.join();
  delay_hook = {};
  return seen;
}

TEST(sdl_tap_full_record_ring_keeps_records_until_the_writer_resumes) {
  reset_fakes();
  SdLogger log;
  LogRecord filler{};
  filler.t_us = 1;
  uint32_t fillers = 0;
  while (((log.head_ + 1) & log.ring_mask_) != log.tail_) {
    CHECK(log.push_record(filler));
    fillers++;
  }
  can_gateway::TapRecord tap{};
  for (uint32_t i = 0; i < 4; i++) {
    tap.t_us = 100 + i;
    CHECK(log.port.rx.push(tap));
    tap.t_us = 200 + i;
    CHECK(log.port.tx.push(tap));
  }
  std::vector<uint32_t> rx, tx;
  run_tap_drain(log, 20, [&](unsigned pass) {
    if (pass <= 5) {
      // Writer stalled: the tap rings fill behind it.
      tap.t_us = 103 + pass;
      if (pass <= 4)
        CHECK(log.port.rx.push(tap));
      CHECK_EQ(log.dropped_records_.load(), 0u);
      CHECK_EQ(log.can_taps_[0].drained.load(), 0u);
      return;
    }
    LogRecord out{};
    while (log.pop_record_(out)) {
      if (out.t_us >= 200)
        tx.push_back(out.t_us);
      else if (out.t_us >= 100)
        rx.push_back(out.t_us);
    }
  });
  CHECK(fillers > 0u);
  CHECK_EQ(rx.size(), 8u);
  CHECK_EQ(tx.size(), 4u);
  for (uint32_t i = 0; i < rx.size(); i++)
    CHECK_EQ(rx[i], 100 + i);
  for (uint32_t i = 0; i < tx.size(); i++)
    CHECK_EQ(tx[i], 200 + i);
  CHECK_EQ(log.dropped_records_.load(), 0u);
  CHECK_EQ(log.card_dropped_.load(), 0u);
  CHECK_EQ(log.can_taps_[0].drained.load(), 12u);
  CHECK_EQ(log.can_taps_[0].record_ring_accepted.load(), 12u);
}

TEST(sdl_tap_both_rings_full_only_the_tap_ring_drops) {
  reset_fakes();
  SdLogger log;
  while (((log.head_ + 1) & log.ring_mask_) != log.tail_)
    CHECK(log.push_record(LogRecord{}));
  can_gateway::TapRecord tap{};
  while (log.port.rx.size() < log.port.rx.capacity())
    CHECK(log.port.rx.push(tap));
  run_tap_drain(log, 5, [&](unsigned) { CHECK(!log.port.rx.push(tap)); });
  CHECK_EQ(log.dropped_records_.load(), 0u);
  CHECK_EQ(log.card_dropped_.load(), 0u);
  CHECK_EQ(log.port.rx.size(), log.port.rx.capacity());
  // Every other producer still counts its own refusal.
  CHECK(!log.push_record(LogRecord{}));
  CHECK_EQ(log.dropped_records_.load(), 1u);
}

TEST(sdl_tap_expiry_clock_refreshes_only_on_progress) {
  reset_fakes();
  SdLogger log;
  while (((log.head_ + 1) & log.ring_mask_) != log.tail_)
    CHECK(log.push_record(LogRecord{}));
  CHECK(log.port.rx.push({}));
  CHECK(log.port.rx.push({}));
  run_tap_drain(log, 6, [&](unsigned) { timer_us += SdLogger::QUEUE_MAX_AGE_US / 4; });
  CHECK(log.port.rx.empty());
  CHECK_EQ(log.card_dropped_.load(), 2u);
  CHECK_EQ(log.dropped_records_.load(), 0u);
}

// SDL-W-9: with no writable file the tap records stay where they are. A full tap ring then refuses the
// ISR's push, which the gateway counts as tap_dropped; card_dropped stays untouched.
TEST(sdl_w9_unmounted_tap_records_stay_queued_and_overflow_at_the_tap_ring) {
  reset_fakes();
  SdLogger log;
  log.mounted_ = false;
  can_gateway::TapRecord tap{};
  while (log.port.rx.size() < log.port.rx.capacity())
    CHECK(log.port.rx.push(tap));
  CHECK(log.port.tx.push(tap));
  run_tap_drain(log, 5, [&](unsigned) { CHECK(!log.port.rx.push(tap)); });
  CHECK_EQ(log.port.rx.size(), log.port.rx.capacity());
  CHECK_EQ(log.port.tx.size(), 1u);
  CHECK_EQ(log.head_.load(), 0u);
  CHECK_EQ(log.card_dropped_.load(), 0u);
  CHECK_EQ(log.can_taps_[0].drained.load(), 0u);
}

// A record ring that frees one slot at a time, and only every `period`th pass: each of the four tap
// queues gets every fourth slot, and each queue still comes out in order.
TEST(sdl_tap_full_record_ring_shares_freed_slots_between_queues) {
  for (unsigned period : {1u, 4u}) {
    reset_fakes();
    SdLogger log;
    TapPort second_port;
    log.can_taps_[1].port = &second_port;
    log.can_tap_count_ = 2;
    while (((log.head_ + 1) & log.ring_mask_) != log.tail_)
      CHECK(log.push_record(LogRecord{}));
    decltype(second_port.rx) *queues[4] = {&log.port.rx, &log.port.tx, &second_port.rx, &second_port.tx};
    can_gateway::TapRecord tap{};
    for (uint32_t q = 0; q < 4; q++) {
      for (uint32_t i = 0; i < 4; i++) {
        tap.t_us = 100 * (q + 1) + i;
        CHECK(queues[q]->push(tap));
      }
    }
    std::vector<uint32_t> seen;
    LogRecord out{};
    run_tap_drain(log, 8 * period + 1, [&](unsigned pass) {
      if (pass % period == 0 && pass <= 8 * period) {
        CHECK(log.pop_record_(out));
        if (out.t_us >= 100)
          seen.push_back(out.t_us);
      }
    });
    for (auto *queue : queues)
      CHECK_EQ(queue->size(), 2u);
    while (log.pop_record_(out)) {
      if (out.t_us >= 100)
        seen.push_back(out.t_us);
    }
    CHECK_EQ(seen.size(), 8u);
    for (uint32_t q = 0; q < 4; q++) {
      uint32_t expected = 100 * (q + 1);
      for (uint32_t t_us : seen) {
        if (t_us / 100 == q + 1)
          CHECK_EQ(t_us, expected++);
      }
    }
  }
}

static void check_continuous_tap_stream(bool tx) {
  reset_fakes();
  SdLogger log;
  auto *ring = tx ? log.port.log_tap_tx_ring() : log.port.log_tap_ring();
  can_gateway::TapRecord tap{};
  while (ring->size() < ring->capacity())
    CHECK(ring->push(tap));
  uint32_t passes = 0;
  delay_hook = [&] {
    // Backpressure leaves a nonempty tap backlog after each drain pass; the writer makes room
    // between passes and the synthetic producer refills it before the next expiry check.
    CHECK(!ring->empty());
    LogRecord record{};
    while (log.pop_record_(record)) {
    }
    tap.t_us = static_cast<uint32_t>(timer_us.load());
    while (ring->size() < ring->capacity())
      CHECK(ring->push(tap));
    timer_us += SdLogger::QUEUE_MAX_AGE_US / 4;
    if (++passes == 12)
      log.dying_ = true;
  };
  std::thread drain([&] { log.tap_drain_loop_(); });
  drain.join();
  CHECK(passes == 12);
  CHECK(log.can_taps_[0].drained > 0);
  CHECK(log.card_dropped_ == 0);
  CHECK(logs.empty());
}

TEST(sdc10_tap_rx_stream_stays_nonempty_without_expiry) { check_continuous_tap_stream(false); }
TEST(sdc10_tap_tx_stream_stays_nonempty_without_expiry) { check_continuous_tap_stream(true); }

namespace sd_glue_test_health {
using can_gateway::PortHealth;
size_t count_logs(const char *text) {
  size_t count = 0;
  for (const auto &line : logs) {
    CHECK(line.find("degraded") == std::string::npos);
    if (line.find(text) != std::string::npos)
      count++;
  }
  return count;
}
TEST(sd_tap_port_down_logged_once_per_transition) {
  logs.clear();
  SdLogger log;
  log.mounted_ = true;
  log.port.health_value = PortHealth::NOT_RUNNING;
  for (int i = 0; i < 20; i++)
    log.loop();
  CHECK_EQ(count_logs("not running (can_gateway port not started)"), 1u);
  CHECK_EQ(count_logs("can tap 'mini': CAN port 1"), 1u);
  CHECK(!log.warning);
  log.port.health_value = PortHealth::BUS_OFF;
  log.loop();
  CHECK_EQ(count_logs("bus-off"), 0u);  // down-to-down is not a transition
  log.port.health_value = PortHealth::UP;
  log.loop();
  log.loop();
  CHECK_EQ(count_logs("recovered"), 1u);
}
TEST(sd_tap_drain_unaffected_by_health) {
  for (auto health : {PortHealth::UP, PortHealth::BUS_OFF, PortHealth::NOT_RUNNING}) {
    SdLogger log;
    log.port.health_value = health;
    log.mounted_ = false;
    can_gateway::TapRecord tap{};
    log.port.rx.push(tap);
    log.port.tx.push(tap);
    timer_us = (1ULL << 32) + 10;  // Past the queue age on its own, not via an earlier test's clock.
    delay_hook = [&] { log.dying_ = true; };
    std::thread drain([&] { log.tap_drain_loop_(); });
    drain.join();
    delay_hook = {};
    CHECK(log.port.rx.empty());
    CHECK(log.port.tx.empty());
    CHECK_EQ(log.card_dropped_.load(), 2u);
  }
}
TEST(sd_tap_cause_once_per_transition) {
  logs.clear();
  log_levels.clear();
  SdLogger log;
  log.mounted_ = true;
  for (int cycle = 0; cycle < 2; cycle++) {
    log.port.health_value = PortHealth::BUS_OFF;
    for (int i = 0; i < 20; i++)
      log.loop();
    CHECK_EQ(count_logs("bus-off"), cycle + 1u);
    CHECK_EQ(std::count(log_levels.begin(), log_levels.end(), 'W'), cycle + 1u);
    log.port.health_value = PortHealth::UP;
    log.loop();
    log.loop();
    CHECK_EQ(count_logs("recovered"), cycle + 1u);
    CHECK_EQ(std::count(log_levels.begin(), log_levels.end(), 'I'), cycle + 1u);
  }
  CHECK_EQ(logs.size(), 4u);
  CHECK(!log.warning);
}
TEST(sd_tap_healthy_no_health_lines) {
  logs.clear();
  SdLogger log;
  log.mounted_ = true;
  for (int i = 0; i < 20; i++)
    log.loop();
  CHECK_EQ(count_logs("can tap"), 0u);
  CHECK(logs.empty());
}
}  // namespace sd_glue_test_health

TEST(sd_tap_ignores_switch) {
  logs.clear();
  SdLogger log;
  log.mounted_ = false;
  log.port.tx_enabled = false;
  for (int i = 0; i < 20; i++)
    log.loop();
  CHECK_EQ(sd_glue_test_health::count_logs("CAN port"), 0u);
  can_gateway::TapRecord tap{};
  log.port.rx.push(tap);
  log.port.tx.push(tap);
  timer_us = (1ULL << 32) + 10;  // Past the queue age on its own, not via an earlier test's clock.
  delay_hook = [&] { log.dying_ = true; };
  std::thread drain([&] { log.tap_drain_loop_(); });
  drain.join();
  delay_hook = {};
  CHECK(log.port.rx.empty());
  CHECK(log.port.tx.empty());
  CHECK_EQ(log.card_dropped_.load(), 2u);
}

// SDL-W and SDL-COL acceptance tests. Boundary callbacks inspect state at the actual I/O call.
TEST(sdl_w1_open_append_and_sector_writes) {
  reset_fakes();
  SdLogger log;
  log.open_log("synthetic.LOG");
  CHECK_EQ(open_flags, O_WRONLY | O_CREAT | O_APPEND);
  log.block_.commit(777);
  log.file_bytes_ = 777;
  CHECK(log.flush_block_(false));
  CHECK(write_lengths == std::vector<size_t>{512});
  CHECK_EQ(log.block_.pending(), 265u);
  CHECK(log.close_file_("clean"));
  CHECK_EQ(write_lengths.size(), 2u);
  CHECK(written_bytes.find(",clean\n") != std::string::npos);
  CHECK_EQ(log.block_.pending(), 0u);
}

TEST(sdl_w1_short_write_retries_the_remainder_to_a_sector_boundary) {
  reset_fakes();
  SdLogger log;
  log.block_.commit(1100);
  log.file_bytes_ = 1100;
  write_cap = 300;
  CHECK(log.flush_block_(false));
  // The retry's own length is not a sector multiple; the flush's total and the file offset are.
  CHECK(write_lengths == std::vector<size_t>({1024, 724}));
  CHECK_EQ(written_bytes.size(), 1024u);
  CHECK_EQ(written_bytes.size() % 512, 0u);
  CHECK_EQ(log.block_.pending(), 76u);
  CHECK(log.mounted_);
}

TEST(sdl_writer_runs_at_loop_priority) {
  reset_fakes();
  create_result = pdPASS;
  SdLogger log;
  CHECK(log.start_writer_());
  CHECK_EQ(created_priority, 1);
  CHECK_EQ(esphome::sd_logger::SD_COLLECTION_HTTPD_PRIORITY, 1);
}

TEST(sdl_w2_batch_waits_for_eight_sectors_and_carries_line_suffix) {
  reset_fakes();
  SdLogger log;
  constexpr size_t batch = SdLogger::BLOCK_BATCH_SIZE;
  log.commit_line_(batch - 1);
  log.flush_batch_if_due_();
  CHECK(write_lengths.empty());
  CHECK(log.ensure_room_(SD_LOG_MAX_LINE));
  CHECK(write_lengths.empty());
  log.commit_line_(17);
  log.flush_batch_if_due_();
  CHECK(write_lengths == std::vector<size_t>{batch});
  CHECK_EQ(log.block_.pending(), 16u);

  log.commit_line_(batch);
  CHECK(log.ensure_room_(SD_LOG_MAX_LINE));
  CHECK(write_lengths == std::vector<size_t>({batch, batch}));
  CHECK_EQ(log.block_.pending(), 16u);
}

TEST(sdl_w2_batch_ages_from_first_full_sector) {
  reset_fakes();
  SdLogger log;
  log.commit_line_(SD_LOG_SECTOR - 1);
  timer_us += 200000;
  log.flush_batch_if_due_();
  CHECK(write_lengths.empty());
  log.commit_line_(1);
  timer_us += 50000;
  log.commit_line_(SD_LOG_SECTOR + 11);
  timer_us += 50000;
  log.flush_batch_if_due_();
  CHECK(write_lengths.empty());
  ++timer_us;
  log.flush_batch_if_due_();
  CHECK(write_lengths == std::vector<size_t>{2 * SD_LOG_SECTOR});
  CHECK_EQ(log.block_.pending(), 11u);

  timer_us += 200000;
  log.commit_line_(SD_LOG_SECTOR - 11);
  log.flush_batch_if_due_();
  CHECK_EQ(write_lengths.size(), 1u);
}

TEST(sdl_w2_sync_flushes_a_young_sector_and_keeps_partial_tail) {
  reset_fakes();
  SdLogger log;
  log.commit_line_(SD_LOG_SECTOR + 13);
  log.flush_batch_if_due_();
  CHECK(events.empty());
  log.sync_file_();
  CHECK(events == std::vector<std::string>({"write", "fsync"}));
  CHECK(write_lengths == std::vector<size_t>{SD_LOG_SECTOR});
  CHECK_EQ(log.block_.pending(), 13u);
}

TEST(sdl_stats_report_port_and_record_high_water_after_drain) {
  reset_fakes();
  SdLogger log;
  TapPort second_port;
  second_port.log_tap_tx_ring_ = nullptr;
  log.can_taps_[1].port = &second_port;
  log.can_tap_count_ = 2;
  for (int i = 0; i < 2; ++i)
    CHECK(log.port.rx.push({}));
  for (int i = 0; i < 3; ++i)
    CHECK(log.port.tx.push({}));
  CHECK(second_port.rx.push({}));
  CHECK_EQ(log.get_tap_high_water(), 0u);

  unsigned passes = 0;
  delay_hook = [&] {
    LogRecord rec{};
    while (log.pop_record_(rec)) {
    }
    if (++passes == 2)
      log.dying_ = true;
  };
  std::thread drain([&] { log.tap_drain_loop_(); });
  drain.join();
  CHECK_EQ(log.port.log_tap_high_water(), 5u);
  CHECK_EQ(second_port.log_tap_high_water(), 1u);
  CHECK_EQ(log.get_tap_high_water(), 5u);
  CHECK_EQ(log.get_ring_high_water(), 3u);
  log.log_stats_();
  const std::string suffix = "capacity=healthy tap_hw=5 ring_hw=3";
  CHECK(logs.back().size() >= suffix.size());
  CHECK_EQ(logs.back().substr(logs.back().size() - suffix.size()), suffix);
}

TEST(sdl_w2_writer_sync_cadence) {
  reset_fakes();
  SdLogger log;
  log.sync_interval_ms_ = 2000;
  unsigned passes = 0;
  wait_hook = [&] {
    timer_us += 20000;
    CHECK(log.push_record(LogRecord{}));
    if (++passes == 501)
      log.dying_ = true;
  };
  log.writer_loop_();
  // Five cadence syncs, then the shutdown's initial protection sync and final close sync.
  CHECK_EQ(std::count(events.begin(), events.end(), "fsync"), 7);
  CHECK_EQ(log.records_written_.load(), 501u);
  CHECK_EQ(log.last_sync_ms_, 10000u);
  CHECK(log.writer_stopped_);
}

TEST(sdl_w2_sync_cadence_reads_the_clock_after_the_drain) {
  reset_fakes();
  SdLogger log;
  log.sync_interval_ms_ = 2000;
  timer_us = 1999000;
  CHECK(log.push_record(LogRecord{}));
  file_ok_hook = [&] {
    if (log.tail_ != 0 && timer_us == 1999000)
      timer_us = 2001000;  // the drain crosses the interval
  };
  wait_hook = [&] {
    CHECK_EQ(std::count(events.begin(), events.end(), "fsync"), 1);
    CHECK_EQ(log.last_sync_ms_, 2001u);
    log.dying_ = true;
  };
  log.writer_loop_();
  reset_fakes();
}

// The writer's pass is bounded by what was queued at its start, so a producer that keeps the rings
// non-empty cannot postpone fsync, the text ring, or the empty-ring wait.
TEST(sdl_w2_writer_pass_is_bounded_under_an_endless_producer) {
  reset_fakes();
  SdLogger log;
  log.sync_interval_ms_ = 2000;
  unsigned waits = 0, calls = 0;
  file_ok_hook = [&] {
    calls++;
    if (log.dying_ || timer_us >= 10000000)
      return;
    timer_us += 1000;
    if (((log.head_ + 1) & log.ring_mask_) != log.tail_)
      CHECK(log.push_record(LogRecord{}));
    log.texts[log.text_head_].t_us = 0;
    if (((log.text_head_ + 1) & log.text_mask_) != log.text_tail_)
      log.text_head_ = (log.text_head_ + 1) & log.text_mask_;
  };
  wait_hook = [&] {
    // The only wait is the one with nothing left to write.
    CHECK_EQ(log.head_.load(), log.tail_.load());
    CHECK_EQ(log.text_head_, log.text_tail_);
    waits++;
    log.dying_ = true;
  };
  log.writer_loop_();
  CHECK_EQ(waits, 1u);
  // Four cadence syncs at least (pass granularity), plus the two of the close.
  CHECK(std::count(events.begin(), events.end(), "fsync") >= 6);
  CHECK(calls > 0u);
  reset_fakes();
}

TEST(sdl_w2_writer_waits_on_a_backlog_it_cannot_write) {
  reset_fakes();
  SdLogger log;
  log.held_write_len_ = 1;  // card-full hold: the file is open, nothing may drain
  CHECK(log.push_record(LogRecord{}));
  unsigned waits = 0, calls = 0;
  wait_hook = [&] {
    waits++;
    log.dying_ = true;
  };
  file_ok_hook = [&] {
    if (++calls > 1000)
      log.dying_ = true;  // a spinning writer ends the test instead of hanging it
  };
  log.writer_loop_();
  CHECK_EQ(waits, 1u);
  reset_fakes();
}

TEST(sdl_w19_writer_pass_leaves_the_drain_on_dying) {
  // The hold-up budget starts at the first fsync, so the running pass may not empty the rings first.
  for (bool text_only : {false, true}) {
    reset_fakes();
    SdLogger log;
    log.sync_interval_ms_ = 0;  // a cadence sync is always due: housekeeping must not take it
    if (!text_only) {
      while (((log.head_ + 1) & log.ring_mask_) != log.tail_)
        CHECK(log.push_record(LogRecord{}));
    }
    log.text_head_ = 3;
    file_ok_hook = [&] {
      if (text_only ? log.text_tail_ == 1 : log.records_written_.load() == 1)
        log.dying_ = true;
    };
    unsigned syncs = 0;
    sync_hook = [&] {
      if (syncs++ != 0)
        return;
      CHECK(!log.mounted_);  // the first sync is emergency_close_()'s own
      CHECK_EQ(log.records_written_.load() <= 1u, true);
      CHECK_EQ(log.text_tail_, text_only ? 1 : 0);
    };
    wait_hook = [&] { log.dying_ = true; };
    log.writer_loop_();
    CHECK(syncs >= 1u);
    CHECK(log.writer_stopped_);
  }
  reset_fakes();
}

TEST(sdl_w4_close_orders_flush_sync_close_seal) {
  for (const char *reason : {"rotate", "clean", "emergency"}) {
    reset_fakes();
    SdLogger log;
    log.collection_.add(0, 0, ChunkState::CHUNK_STATE_OPEN);
    bool sync_saw_open = false, close_saw_open = false;
    sync_hook = [&] {
      sync_saw_open = log.collection_.find(0)->state == ChunkState::CHUNK_STATE_OPEN;
      CHECK(written_bytes.find(std::string(",") + reason + "\n") != std::string::npos);
      CHECK_EQ(log.block_.pending(), 0u);
    };
    close_hook = [&] { close_saw_open = log.collection_.find(0)->state == ChunkState::CHUNK_STATE_OPEN; };
    CHECK(log.close_file_(reason));
    CHECK(sync_saw_open && close_saw_open);
    CHECK(events == std::vector<std::string>({"clock", "write", "fsync", "close"}));
    CHECK_EQ(log.collection_.find(0)->state, ChunkState::CHUNK_STATE_SEALED);
    CHECK_EQ(log.collection_.find(0)->bytes, written_bytes.size());
    CHECK_EQ(log.fd_, -1);
  }
  reset_fakes();
}

TEST(sdl_w4_sync_failure_never_seals) {
  for (bool closing : {false, true}) {
    reset_fakes();
    SdLogger log;
    log.recovery_.configure(1000, 30000, 0);
    log.collection_.add(0, 0, ChunkState::CHUNK_STATE_OPEN);
    fsync_result = -1;
    // The chunk must still be OPEN when the failing fsync runs: enter_failed_() clears the index
    // afterwards, so the end state alone cannot tell "never sealed" from "sealed, then cleared".
    bool sync_saw_open = false;
    sync_hook = [&] {
      const ChunkEntry *entry = log.collection_.find(0);
      sync_saw_open = entry != nullptr && entry->state == ChunkState::CHUNK_STATE_OPEN;
    };
    if (closing)
      CHECK(!log.close_file_("clean"));
    else
      log.sync_file_();
    CHECK(sync_saw_open);
    CHECK(!log.mounted_);
    CHECK_EQ(log.fd_, -1);
    CHECK_EQ(log.collection_.count(), 0u);
    CHECK(log.recovery_.due(1000));
    CHECK_EQ(sd_glue_test_health::count_logs("log file lost (fsync)"), 1u);
  }
}

TEST(sdl_w6_failure_accounts_before_reset_and_arms_ladder) {
  reset_fakes();
  SdLogger log;
  log.recovery_.configure(1000, 30000, 0);
  log.block_.commit(300);
  log.unflushed_records_.commit_record(100);
  log.unflushed_records_.commit_record(300);
  log.write_lost_ = 5;
  log.collection_.add(0, 300, ChunkState::CHUNK_STATE_OPEN);
  log.collection_.add(7, 512, ChunkState::CHUNK_STATE_SEALED);
  log.enter_failed_("injected");
  CHECK(!log.mounted_);
  CHECK_EQ(log.fd_, -1);
  CHECK_EQ(closed, 1);
  CHECK_EQ(log.write_lost_.load(), 7u);
  CHECK_EQ(log.block_.pending(), 0u);
  CHECK_EQ(log.unflushed_records_.count(), 0u);
  CHECK_EQ(log.collection_.count(), 0u);
  CHECK(!log.recovery_.due(999));
  CHECK(log.recovery_.due(1000));
  log.loop();
  CHECK(log.warning);
  log.mounted_ = true;
  log.loop();
  CHECK(!log.warning);
}

TEST(sdl_w7_no_bus_traffic_stops_configured_recovery) {
  reset_fakes();
  SdLogger log;
  log.recovery_.configure(1000, 30000, 0);
  log.enter_failed_("write", WriteFailureAction::WRITE_FAILURE_ACTION_STOP_NO_BUS_TRAFFIC);
  CHECK(log.write_recovery_stopped_);
  CHECK(!log.recovery_.due(100000));
  CHECK(!log.recovery_.armed());
  CHECK_EQ(sd_glue_test_health::count_logs("before any SD command was issued"), 1u);
  CHECK_EQ(std::string(log.recovery_state_pub_.load()), std::string("stopped_no_bus_traffic"));
}

TEST(sdl_w9_unmounted_push_counts_one_and_writer_drains_nothing) {
  reset_fakes();
  SdLogger log;
  log.mounted_ = false;
  log.fd_ = -1;
  log.card_dropped_ = 9;
  CHECK(!log.push_record(LogRecord{}));
  CHECK_EQ(log.card_dropped_.load(), 10u);
  CHECK_EQ(log.head_.load(), 0u);
  // A queued record predating the outage must survive passes with no open file.
  log.head_ = 1;
  wait_hook = [&] { log.dying_ = true; };
  log.writer_loop_();
  // It reaches the shutdown still queued (not routed through card_dropped_), where the close
  // discards it counted as a ring_shutdown loss.
  CHECK_EQ(log.ring_shutdown_lost_.load(), 1u);
  CHECK_EQ(log.tail_.load(), 1u);
  CHECK_EQ(log.records_written_.load(), 0u);
  CHECK_EQ(log.card_dropped_.load(), 10u);
}

TEST(sdl_w11_recovery_never_formats_and_power_requires_both) {
  for (bool power : {false, true}) {
    for (int pin : {-1, 2}) {
      reset_fakes();
      SdLogger log;
      log.recovery_.configure(1000, 30000, 0);
      log.recovery_.configure_reset(true, 2000, 10000);
      log.recovery_.arm(0);
      log.recovery_.note_attempt(1000);
      log.recovery_power_cycle_ = power;
      log.card_power_pin_ = pin;
      CHECK(log.try_recover_());
      CHECK(log.reset_budgets.empty());
      CHECK_EQ(std::count(events.begin(), events.end(), "mount_no_format"), 1);
      CHECK_EQ(std::count(events.begin(), events.end(), "mount_format"), 0);
      CHECK_EQ(log.seq_.load(), 42u);
      CHECK(log.mounted_);
      CHECK_EQ(log.reopens, 1);
      CHECK_EQ(events.front(), std::string("close"));
      CHECK(std::find(events.begin(), events.end(), "bus_free") <
            std::find(events.begin(), events.end(), "mount_no_format"));
      if (power && pin >= 0) {
        CHECK((gpio_levels == std::vector<std::pair<int, int>>({{2, 0}, {2, 1}})));
        CHECK(sleeps == std::vector<int>({150, 10}));
      } else {
        CHECK(gpio_levels.empty());
        CHECK(sleeps.empty());
      }
      log.recovery_.note_attempt(3000);
      log.reset_result.outcome = CardResetOutcome::CARD_RESET_OUTCOME_ABORTED;
      events.clear();
      CHECK(!log.try_recover_());
      CHECK(log.reset_budgets == std::vector<uint32_t>{2000});
      CHECK(std::find(events.begin(), events.end(), "mount_no_format") == events.end());
    }
  }
}

TEST(sdl_w14_idle_override_preserves_every_other_response_bit) {
  for (bool armed : {false, true}) {
    for (int result : {0, -1}) {
      for (uint32_t opcode : {13u, 41u, 17u}) {
        for (uint32_t response : {0u, 1u, 0xffffu, 0xa5a5a5a5u}) {
          reset_fakes();
          SdSpiState::idle_bit_override = armed;
          transaction_result = result;
          sdmmc_command_t cmd;
          cmd.opcode = opcode;
          cmd.response[0] = response;
          cmd.response[1] = 0x12345678;
          CHECK_EQ(sd_forced_do_transaction(0, &cmd), result);
          const bool mask = armed && result == 0 && (opcode == 13 || opcode == 41);
          CHECK_EQ(cmd.response[0], mask ? response & ~1u : response);
          CHECK_EQ(cmd.response[1], 0x12345678u);
        }
      }
    }
  }
  SdLogger log;
  SdSpiState::idle_bit_override = true;
  log.degraded_identification_ = true;
  log.unmount_card_();
  CHECK(!SdSpiState::idle_bit_override);
  CHECK(!log.degraded_identification_);
}

TEST(sdl_w15_all_loss_baselines_survive_header_as_is) {
  // Documented behaviour (spec §7 Layer C, SDL-W-15; #194): a header resets no baseline. Do not delete.
  reset_fakes();
  SdLogger log;
  log.marked_dropped_ = log.marked_card_dropped_ = log.marked_write_lost_ = log.marked_text_dropped_ = 2;
  log.can_taps_[0].marked_dropped = 2;
  log.can_taps_[0].marked_shutdown_lost = 2;
  log.dropped_records_ = log.card_dropped_ = log.write_lost_ = log.text_dropped_ = 5;
  log.port.lost = 5;
  log.can_taps_[0].shutdown_lost = 5;
  log.header_baselines();
  CHECK_EQ(log.marked_dropped_, 2u);
  CHECK_EQ(log.marked_card_dropped_, 2u);
  CHECK_EQ(log.marked_write_lost_, 2u);
  CHECK_EQ(log.marked_text_dropped_, 2u);
  CHECK_EQ(log.can_taps_[0].marked_dropped, 2u);
  CHECK_EQ(log.can_taps_[0].marked_shutdown_lost, 2u);
  log.write_drop_markers_(0);
  const std::string first(log.block_.data(), log.block_.pending());
  for (const char *name : {"ring", "card", "write", "text"})
    CHECK(first.find(std::string(",") + name + ",3,5\n") != std::string::npos);
  CHECK(first.find(",tap:mini,3,5\n") != std::string::npos);
  const auto pending = log.block_.pending();
  log.header_baselines();
  log.write_drop_markers_(0);
  CHECK_EQ(log.block_.pending(), pending);
}

TEST(sdl_w16_monitor_requires_two_consecutive_low_samples) {
  reset_fakes();
  SdLogger log;
  log.vcc_threshold_v_ = 10.5f;
  log.vcc_divider_ = 4.0f;
  log.vcc_full_scale_mv_ = 3100;
  adc_samples = {1000, 4095, 1000, 1000};
  delay_hook = [&] {
    CHECK(!log.dying_);
    CHECK_EQ(notifications.load(), 0);
    CHECK_EQ(log.monitor_task_, reinterpret_cast<void *>(2));
  };
  log.monitor_task_ = reinterpret_cast<void *>(2);
  log.monitor_loop_();
  CHECK_EQ(adc_position, 4u);
  CHECK(sleeps == std::vector<int>({5, 5, 5}));
  CHECK(log.dying_);
  CHECK_EQ(notifications.load(), 1);
  CHECK(log.monitor_task_ == nullptr);
  CHECK_EQ(sd_glue_test_health::count_logs("VCC sag: rail 3028 mV < threshold 10500 mV"), 1u);
  CHECK_EQ(sd_glue_test_health::count_logs("UNCALIBRATED estimate"), 1u);
  CHECK_EQ(closed, 0);
  CHECK_EQ(unmounted, 0);
}

TEST(sdl_w17_adc_initialization_failures_disable_monitor_visibly) {
  for (bool unit : {false, true}) {
    reset_fakes();
    SdLogger log;
    log.vcc_adc_gpio_ = 1;
    if (unit)
      adc_unit_result = -1;
    else
      adc_channel_result = -1;
    create_result = pdPASS;
    log.start_monitor();
    CHECK(log.monitor_task_ == nullptr);
    CHECK(log.vcc_monitor_unavailable_);
    CHECK_EQ(sd_glue_test_health::count_logs(unit ? "ADC init failed" : "ADC GPIO1 channel 0 config failed"), 1u);
    CHECK_EQ(sd_glue_test_health::count_logs("VCC emergency-close disabled"), 1u);
    log.loop();
    CHECK(log.warning);
    CHECK(log.mounted_);
    CHECK(std::find(events.begin(), events.end(), "calibration") == events.end());
  }
}

TEST(sdl_w18_request_only_notifies_without_card_access) {
  reset_fakes();
  SdLogger log;
  log.request_emergency_close("emergency");
  CHECK(log.dying_);
  CHECK_EQ(std::string(log.close_reason_.load()), std::string("emergency"));
  CHECK_EQ(notifications.load(), 1);
  CHECK(events.empty());
  CHECK_EQ(log.fd_, 10);
  CHECK(log.mounted_);
}

TEST(sdl_w19_emergency_orders_gate_drain_unmount_power) {
  for (bool file : {false, true}) {
    reset_fakes();
    SdLogger log;
    log.card_power_pin_ = 2;
    log.recovery_.configure(1000, 30000, 0);
    log.recovery_.arm(0);
    CHECK(log.push_record(LogRecord{}));
    log.text_head_ = 1;
    log.texts[0] = TextRecord{};
    log.port.rx.push(can_gateway::TapRecord{});
    log.port.tx.push(can_gateway::TapRecord{});
    log.collection_.add(0, 0, ChunkState::CHUNK_STATE_OPEN);
    log.fd_ = file ? 10 : -1;
    log.dying_ = true;
    write_hook = [&] {
      CHECK(!log.mounted_);
      CHECK(!log.serving_open_);
      CHECK(log.transfers_cancelled_);
      CHECK(!log.recovery_.enabled());
    };
    unmount_hook = [&] {
      CHECK(!log.mounted_);
      CHECK(!log.serving_open_);
      CHECK(log.transfers_cancelled_);
      CHECK(!log.recovery_.enabled());
      CHECK_EQ(log.fd_, -1);
      CHECK(gpio_levels.empty());
    };
    gpio_hook = [&] { CHECK_EQ(unmounted, 1); };
    log.emergency_close_();
    CHECK(!log.mounted_);
    CHECK_EQ(log.can_taps_[0].shutdown_lost.load(), 2u);
    // Drained into the file, or (no file) discarded counted: either way nothing stays queued.
    CHECK_EQ(log.tail_.load(), 1u);
    CHECK_EQ(log.text_tail_, 1u);
    CHECK_EQ(log.ring_shutdown_lost_.load(), file ? 0u : 1u);
    CHECK_EQ(log.text_shutdown_lost_.load(), file ? 0u : 1u);
    CHECK_EQ(log.records_written_.load(), file ? 1u : 0u);
    CHECK_EQ(log.reopens, 0);
    CHECK((gpio_levels == std::vector<std::pair<int, int>>({{2, 0}})));
    CHECK_EQ(events.back(), std::string("server_stop"));
    CHECK_EQ(events[events.size() - 2], std::string("power_off"));
    if (file) {
      CHECK(written_bytes.find(",emergency\n") != std::string::npos);
      CHECK(written_bytes.find(",tap_shutdown:mini,2,2\n") != std::string::npos);
    } else
      CHECK(write_lengths.empty());
  }
  reset_fakes();
}

TEST(sdl_w20_dying_blocks_rotation_retention_and_recovery) {
  reset_fakes();
  SdLogger log;
  log.collection_.configure_rotation(1, 1);
  log.collection_.configure(80);
  log.collection_.add(7, 512, ChunkState::CHUNK_STATE_CONFIRMED);
  log.file_bytes_ = 1024;
  log.dying_ = true;
  log.maybe_rotate_(2000000);
  log.retention_pass_();
  CHECK(events.empty());
  CHECK_EQ(log.reopens, 0);
  CHECK_EQ(log.collection_.count(), 1u);
  log.fd_ = -1;
  log.recovery_.configure(1000, 30000, 0);
  log.recovery_.arm(0);
  timer_us = 1000000;
  CHECK(log.recovery_.due(1000));
  // The sag lands mid-pass: past the loop's own dying_ check at the top, before the no-file branch.
  log.dying_ = false;
  file_ok_hook = [&] { log.dying_ = true; };
  log.writer_loop_();
  CHECK(log.dying_);
  CHECK(log.writer_stopped_);
  CHECK_EQ(log.recovery_.attempts(), 0u);
  CHECK(std::find(events.begin(), events.end(), "mount_no_format") == events.end());
}

TEST(sdl_w21_shutdown_requests_clean_without_blocking) {
  reset_fakes();
  SdLogger log;
  log.on_shutdown();
  CHECK_EQ(std::string(log.close_reason_.load()), std::string("clean"));
  CHECK_EQ(notifications.load(), 1);
  CHECK(log.dying_);
  CHECK(!log.teardown());
  CHECK(events.empty());
  log.writer_loop_();
  CHECK(written_bytes.find(",clean\n") != std::string::npos);
  CHECK(log.teardown());
}

TEST(sdl_col4_handler_confirms_on_enqueue_and_a_failed_rename_is_counted) {
  // Documented behaviour (sdlog-collection-design.md §3, SDL-COL-4; #194, #266 item 11). Seeded
  // through the production handler, the only way an intent reaches the queue: the chunk is CONFIRMED
  // when the intent is queued. A rename that fails (not ENOENT) is counted; with retention on the
  // entry stays CONFIRMED (retention reclaims the `.LOG`), without it the entry goes back to SEALED,
  // because nothing else would ever list or reclaim that file before the next mount.
  for (bool retention : {true, false}) {
    for (int error : {0, ENOENT, EIO}) {
      reset_fakes();
      SdLogger log;
      if (retention)
        log.collection_.configure(90);
      log.collection_.add(7, 512, ChunkState::CHUNK_STATE_SEALED);
      CHECK(log.collection_confirm(7) == SdLogger::ConfirmResult::CONFIRM_RESULT_CONFIRMED);
      CHECK_EQ(log.collection_.find(7)->state, ChunkState::CHUNK_STATE_CONFIRMED);
      CHECK_EQ(log.queue.values.size(), 1u);
      CHECK(log.collection_confirm(7) == SdLogger::ConfirmResult::CONFIRM_RESULT_CONFIRMED);
      CHECK_EQ(log.queue.values.size(), 1u);
      rename_result = error == 0 ? 0 : -1;
      rename_error = error;
      log.drain_confirms_();
      const bool relisted = error == EIO && !retention;
      CHECK_EQ(log.collection_.find(7)->state,
               relisted ? ChunkState::CHUNK_STATE_SEALED : ChunkState::CHUNK_STATE_CONFIRMED);
      CHECK_EQ(log.confirm_rename_failed_.load(), error == EIO ? 1u : 0u);
      CHECK(!log.collection_.is_serving(7));
      CHECK(log.queue.values.empty());
      CHECK_EQ(rename_from, std::string("sdlog-host-missing/L0000007.LOG"));
      CHECK_EQ(rename_to, std::string("sdlog-host-missing/L0000007.UPL"));
      CHECK_EQ(sd_glue_test_health::count_logs("failed (errno"), error == EIO ? 1u : 0u);
      if (relisted) {
        // Listed again, so the collector's next confirm retries the rename.
        rename_result = 0;
        rename_error = 0;
        CHECK(log.collection_confirm(7) == SdLogger::ConfirmResult::CONFIRM_RESULT_CONFIRMED);
        log.drain_confirms_();
        CHECK_EQ(log.collection_.find(7)->state, ChunkState::CHUNK_STATE_CONFIRMED);
        CHECK_EQ(log.confirm_rename_failed_.load(), 1u);
      }
    }
  }
  reset_fakes();
  SdLogger log;
  log.collection_.add(3, 0, ChunkState::CHUNK_STATE_OPEN);
  CHECK(log.collection_confirm(3) == SdLogger::ConfirmResult::CONFIRM_RESULT_IS_OPEN);
  CHECK(log.queue.values.empty());
  CHECK_EQ(log.collection_.find(3)->state, ChunkState::CHUNK_STATE_OPEN);
}

TEST(sdl_col7_gap_restatement_depends_on_written_bytes) {
  for (bool written : {false, true}) {
    reset_fakes();
    SdLogger log;
    log.owe_gap_(DiscardStats{2, 1024, 9999999, 0});
    log.write_drop_markers_(0);
    CHECK_EQ(log.gap_inflight_.chunks, 2u);
    CHECK_EQ(log.gap_owed_.chunks, 0u);
    if (written)
      CHECK(log.flush_block_(true));
    log.enter_failed_("injected");
    CHECK_EQ(log.gap_owed_.chunks, written ? 0u : 2u);
    CHECK_EQ(log.gap_inflight_.chunks, 0u);
    log.fd_ = 10;
    log.file_bytes_ = 0;
    log.write_drop_markers_(1000);
    std::string next(log.block_.data(), log.block_.pending());
    CHECK_EQ(next.find("#gap,") != std::string::npos, !written);
    if (!written)
      CHECK(next.find(",2,1024,9999999,0\n") != std::string::npos);
    const size_t pending = log.block_.pending();
    log.write_drop_markers_(2000);
    CHECK_EQ(log.block_.pending(), pending);
  }
}

TEST(sdl_col8_backpressure_threshold_and_sleep_budget) {
  for (bool mounted : {false, true}) {
    for (unsigned fill : {1u, 2u, 3u}) {
      reset_fakes();
      SdLogger log;
      log.mounted_ = mounted;
      log.head_ = fill;  // 25, 50, 75 percent in the production ring getter.
      CollectionServer server{&log};
      server.backpressure_();
      CHECK_EQ(sleeps.size(), mounted && fill >= 2 ? 8u : 0u);
      for (auto ms : sleeps)
        CHECK_EQ(ms, 5);
    }
  }
  reset_fakes();
  SdLogger log;
  log.head_ = 2;
  delay_hook = [&] { log.tail_ = 1; };
  CollectionServer server{&log};
  server.backpressure_();
  CHECK_EQ(sleeps.size(), 1u);
  reset_fakes();
}

TEST(sdl_col11_transfer_pauses_on_a_low_heap_and_ends_if_it_stays_low) {
  reset_fakes();
  SdLogger log;
  CollectionServer server{&log};
  free_heap = SD_LOG_SEND_MIN_HEAP;
  CHECK(server.wait_for_heap_());
  CHECK(sleeps.empty());
  free_heap = SD_LOG_SEND_MIN_HEAP - 1;
  CHECK(!server.wait_for_heap_());
  CHECK_EQ(sleeps.size(), 20u);
  for (auto ms : sleeps)
    CHECK_EQ(ms, 50);
  reset_fakes();
  free_heap = 0;
  delay_hook = [] { free_heap = SD_LOG_SEND_MIN_HEAP; };
  CHECK(server.wait_for_heap_());
  CHECK_EQ(sleeps.size(), 1u);
  reset_fakes();
  free_heap = 0;
  log.transfers_cancelled_ = true;  // an unmount does not wait for the pause
  CHECK(!server.wait_for_heap_());
  CHECK(sleeps.empty());
  reset_fakes();
}

TEST(sdl_w7_write_failure_without_a_bounce_buffer_arms_the_ladder) {
  reset_fakes();
  SdLogger log;
  log.recovery_.configure(1000, 30000, 0);
  log.write_record_(LogRecord{}, 0);
  log.commit_line_(SdLogger::BLOCK_BATCH_SIZE - log.block_.pending());
  write_result = -1;
  spi_commands = 0;
  log.write_record_(LogRecord{}, 1);
  CHECK_EQ(std::string(log.get_last_write_action()), std::string("retry_recovery"));
  CHECK(log.recovery_.armed());
  CHECK(!log.write_recovery_stopped_);
  CHECK_EQ(std::string(log.recovery_state_pub_.load()), std::string("retrying"));
  reset_fakes();
}

TEST(sdl_col9_production_gate_refuses_after_unmount) {
  reset_fakes();
  SdLogger log;
  log.collection_.add(7, 512, ChunkState::CHUNK_STATE_SEALED);
  uint32_t bytes = 0;
  ChunkState state = ChunkState::CHUNK_STATE_NONE;
  CHECK(log.collection_begin_serve(7, &bytes, &state));
  CHECK_EQ(bytes, 512u);
  CHECK_EQ(state, ChunkState::CHUNK_STATE_SEALED);
  // Only a SEALED chunk not already being served is granted.
  CHECK(!log.collection_begin_serve(7, &bytes, &state));
  CHECK_EQ(log.transfers_in_flight_.load(), 1u);
  log.collection_.add(8, 512, ChunkState::CHUNK_STATE_CONFIRMED);
  log.collection_.add(9, 0, ChunkState::CHUNK_STATE_OPEN);
  CHECK(!log.collection_begin_serve(8, &bytes, &state));
  CHECK_EQ(state, ChunkState::CHUNK_STATE_CONFIRMED);
  CHECK(!log.collection_begin_serve(9, &bytes, &state));
  CHECK_EQ(state, ChunkState::CHUNK_STATE_OPEN);
  CHECK_EQ(log.transfers_in_flight_.load(), 1u);
  // Reader releases before unmount; an entry is restored afterwards to make the gate check nonvacuous.
  log.collection_.clear_serving(7);
  log.transfers_in_flight_ = 0;
  log.unmount_card_();
  log.collection_.add(7, 512, ChunkState::CHUNK_STATE_SEALED);
  CHECK(!log.collection_begin_serve(7, &bytes, &state));
  CHECK_EQ(state, ChunkState::CHUNK_STATE_NONE);
  CHECK_EQ(log.transfers_in_flight_.load(), 0u);
}

TEST(sdl_w3_mount_allocation_unit_is_16k) { CHECK_EQ(allocation_unit(), 16384u); }

TEST(sdl_w16_monitor_start_uses_sd_vcc_monitor_priority) {
  reset_fakes();
  SdLogger log;
  log.vcc_adc_gpio_ = 1;
  create_result = pdPASS;
  log.start_monitor();
  CHECK(log.monitor_task_ != nullptr);
  CHECK_EQ(created_priority, static_cast<int>(SD_VCC_MONITOR_PRIORITY));
  CHECK(events == std::vector<std::string>({"adc_unit", "adc_channel", "calibration"}));
  CHECK(!log.vcc_monitor_unavailable_);
}

TEST(sdl_w20_dying_refuses_latched_idle_probe) {
  reset_fakes();
  SdLogger log;
  log.dying_ = true;
  int attempts = 0;
  auto attempt = [](void *p) {
    ++*static_cast<int *>(p);
    return ESP_ERR_TIMEOUT;
  };
  auto cleanup = [](void *) { events.push_back("cleanup"); };
  CHECK_EQ(log.init_card_with_latched_idle_recovery_(attempt, cleanup, &attempts), ESP_ERR_TIMEOUT);
  CHECK_EQ(attempts, 1);
  CHECK(events.empty());
  CHECK(!SdSpiState::idle_bit_override);
}

TEST(sdl_w19_emergency_syncs_before_a_bounded_ring_drain) {
  // Inverted D11 reproduction: one slow write must leave a tail, after an initial fsync.
  for (bool text_only : {false, true}) {
    reset_fakes();
    SdLogger log;
    uint32_t pushed = 0;
    if (text_only) {
      log.text_head_ = 3;
      pushed = 3;
    } else {
      while (log.push_record(LogRecord{}))
        pushed++;
      log.text_head_ = 3;
    }
    CHECK(pushed >= 3u);
    // Force the first drained record to write a sector batch.
    log.block_.commit(log.block_.room() - 1);
    log.file_bytes_ = log.block_.pending();
    log.dying_ = true;
    unsigned syncs = 0;
    sync_hook = [&] {
      if (syncs++ == 0) {
        CHECK_EQ(log.tail_.load(), 0u);
        CHECK_EQ(log.text_tail_, 0u);
        CHECK(write_lengths.empty());
        CHECK(!log.mounted_);
        CHECK(!log.serving_open_);
        CHECK(!log.recovery_.enabled());
      } else {
        CHECK(written_bytes.find(",emergency\n") != std::string::npos);
      }
    };
    // An in-flight VFS operation can overrun the budget; no next record may start.
    write_hook = [&] { timer_us += 1000000; };
    log.emergency_close_();
    CHECK_EQ(syncs, 2u);
    CHECK_EQ(log.records_written_.load(), text_only ? 0u : 1u);
    // The undrained tail is discarded *counted*, and the file says so before its `#close`.
    CHECK_EQ(log.tail_.load(), log.head_.load());
    CHECK_EQ(log.text_tail_, log.text_head_);
    CHECK_EQ(log.ring_shutdown_lost_.load(), text_only ? 0u : pushed - 1);
    CHECK_EQ(log.text_shutdown_lost_.load(), text_only ? 2u : 3u);
    const size_t close_at = written_bytes.find(",emergency\n");
    CHECK(close_at != std::string::npos);
    const size_t ring_at = written_bytes.find(",ring_shutdown,2,2\n");
    const size_t text_at = written_bytes.find(text_only ? ",text_shutdown,2,2\n" : ",text_shutdown,3,3\n");
    if (text_only) {
      CHECK_EQ(ring_at, std::string::npos);
    } else {
      CHECK(ring_at != std::string::npos);
      CHECK(ring_at < close_at);
    }
    CHECK(text_at != std::string::npos);
    CHECK(text_at < close_at);
    CHECK_EQ(sd_glue_test_health::count_logs(text_only ? "discarded 0 queued records, 2 queued log lines"
                                                       : "discarded 2 queued records, 3 queued log lines"),
             1u);
    CHECK_EQ(events.front(), std::string("fsync"));
  }
  reset_fakes();
}

TEST(sdl_w19_clean_close_drains_the_whole_ring_without_the_budget) {
  // The 50 ms budget spends hold-up energy on a sag; an orderly shutdown (OTA, restart) has a
  // healthy rail and must not shed queued data however slow the card is.
  reset_fakes();
  SdLogger log;
  uint32_t pushed = 0;
  while (log.push_record(LogRecord{}))
    pushed++;
  CHECK(pushed >= 3u);
  log.text_head_ = 3;
  log.block_.commit(log.block_.room() - 1);
  log.file_bytes_ = log.block_.pending();
  log.on_shutdown();
  write_hook = [&] { timer_us += 1000000; };
  log.emergency_close_();
  CHECK_EQ(log.records_written_.load(), pushed);
  CHECK_EQ(log.tail_.load(), log.head_.load());
  CHECK_EQ(log.text_tail_, 3u);
  CHECK_EQ(log.ring_shutdown_lost_.load(), 0u);
  CHECK_EQ(log.text_shutdown_lost_.load(), 0u);
  CHECK(timer_us.load() >= 50000u);
  CHECK_EQ(written_bytes.find("_shutdown,"), std::string::npos);
  CHECK(written_bytes.find(",clean\n") != std::string::npos);
  CHECK_EQ(sd_glue_test_health::count_logs("discarded"), 0u);
  reset_fakes();
}

TEST(sdl_w19_custom_close_reason_is_budgeted_like_a_sag) {
  // Only "clean" drains fully; a caller's own reason may be spending hold-up energy too.
  reset_fakes();
  SdLogger log;
  uint32_t pushed = 0;
  while (log.push_record(LogRecord{}))
    pushed++;
  CHECK(pushed >= 3u);
  log.block_.commit(log.block_.room() - 1);
  log.file_bytes_ = log.block_.pending();
  log.request_emergency_close("low_battery");
  write_hook = [&] { timer_us += 1000000; };
  log.emergency_close_();
  CHECK_EQ(log.records_written_.load(), 1u);
  CHECK_EQ(log.ring_shutdown_lost_.load(), pushed - 1);
  CHECK(written_bytes.find(",ring_shutdown,") != std::string::npos);
  CHECK(written_bytes.find(",low_battery\n") != std::string::npos);
  reset_fakes();
}

TEST(sdl_w19_emergency_initial_sync_spends_the_shared_drain_budget) {
  // The 50 ms budget includes the first fsync and is shared by both rings.
  for (uint64_t sync_us : {49999u, 50000u}) {
    reset_fakes();
    SdLogger log;
    CHECK(log.push_record(LogRecord{}));
    log.text_head_ = 1;
    log.dying_ = true;
    sync_hook = [&] { timer_us = sync_us; };
    log.emergency_close_();
    const bool spent = sync_us >= 50000;
    CHECK_EQ(log.records_written_.load(), spent ? 0u : 1u);
    CHECK_EQ(log.ring_shutdown_lost_.load(), spent ? 1u : 0u);
    CHECK_EQ(log.text_shutdown_lost_.load(), spent ? 1u : 0u);
    CHECK_EQ(written_bytes.find(",ring_shutdown,1,1\n") != std::string::npos, spent);
    CHECK_EQ(written_bytes.find(",text_shutdown,1,1\n") != std::string::npos, spent);
    CHECK(written_bytes.find(",emergency\n") != std::string::npos);
  }
  reset_fakes();
}

TEST(sdl_w19_emergency_initial_sync_failure_skips_the_drain) {
  reset_fakes();
  SdLogger log;
  CHECK(log.push_record(LogRecord{}));
  log.text_head_ = 1;
  log.dying_ = true;
  fsync_result = -1;
  log.emergency_close_();
  // No file is left to carry a `#drop`, so the discarded tail is counted and logged instead.
  CHECK_EQ(log.tail_.load(), 1u);
  CHECK_EQ(log.text_tail_, 1u);
  CHECK_EQ(log.records_written_.load(), 0u);
  CHECK_EQ(log.ring_shutdown_lost_.load(), 1u);
  CHECK_EQ(log.text_shutdown_lost_.load(), 1u);
  CHECK(write_lengths.empty());
  CHECK_EQ(sd_glue_test_health::count_logs("fsync failed"), 1u);
  CHECK_EQ(sd_glue_test_health::count_logs("discarded 1 queued records, 1 queued log lines (no file to mark)"), 1u);
  CHECK(!log.recovery_.enabled());
  CHECK_EQ(log.fd_, -1);
  CHECK_EQ(unmounted, 1);
  reset_fakes();
}

namespace {
struct InitScript {
  std::vector<int> results;
  size_t calls = 0, cleanups = 0;
};
int scripted_attempt(void *p) {
  auto *s = static_cast<InitScript *>(p);
  return s->results[s->calls++];
}
void scripted_cleanup(void *p) { static_cast<InitScript *>(p)->cleanups++; }
}  // namespace

TEST(sdl_w14_latched_idle_retry_only_after_a_usable_probe) {
  struct Case {
    std::vector<int> results;
    bool usable;
    int expect_err;
    size_t attempts, probes;
    bool armed, degraded;
  };
  const Case cases[] = {
      {{ESP_OK}, true, ESP_OK, 1, 0, false, false},                                     // healthy card
      {{-1}, true, -1, 1, 0, false, false},                                             // other error stands
      {{ESP_ERR_TIMEOUT}, false, ESP_ERR_TIMEOUT, 1, 1, false, false},                  // not usable
      {{ESP_ERR_TIMEOUT, ESP_OK}, true, ESP_OK, 2, 1, true, true},                      // latched but working
      {{ESP_ERR_TIMEOUT, ESP_ERR_TIMEOUT}, true, ESP_ERR_TIMEOUT, 2, 1, false, false},  // mask did not help
  };
  for (const auto &c : cases) {
    reset_fakes();
    SdLogger log;
    log.probe_usable = c.usable;
    InitScript script{c.results};
    CHECK_EQ(log.init_card_with_latched_idle_recovery_(scripted_attempt, scripted_cleanup, &script), c.expect_err);
    CHECK_EQ(script.calls, c.attempts);
    CHECK_EQ(script.cleanups, c.probes);
    CHECK_EQ(static_cast<size_t>(std::count(events.begin(), events.end(), "probe")), c.probes);
    CHECK_EQ(SdSpiState::idle_bit_override.load(), c.armed);
    CHECK_EQ(log.degraded_identification_, c.degraded);
  }
  SdSpiState::idle_bit_override = false;
}

// Rotation driven through the production per-record check, past each bound in turn.
static void check_rotation_seals_and_opens_successor(uint32_t max_bytes, uint32_t max_seconds) {
  reset_fakes();
  SdLogger log;
  log.recovery_.configure(1000, 30000, 0);
  log.seq_ = 42;
  log.collection_.add(42, 0, ChunkState::CHUNK_STATE_OPEN);
  log.collection_.configure_rotation(max_bytes, max_seconds);
  log.file_opened_us_ = 1000;
  const uint64_t bound_us = static_cast<uint64_t>(max_seconds) * 1000000ull;
  log.file_bytes_ = max_bytes ? max_bytes - 1 : 0;
  log.maybe_rotate_(max_seconds ? 1000 + bound_us - 1 : 1000);
  CHECK(events.empty());
  CHECK_EQ(log.reopens, 0);
  if (max_bytes)
    log.file_bytes_ = max_bytes;
  const uint32_t bytes_before = log.file_bytes_;
  bool close_saw_open = false;
  close_hook = [&] { close_saw_open = log.collection_.find(42)->state == ChunkState::CHUNK_STATE_OPEN; };
  log.maybe_rotate_(max_seconds ? 1000 + bound_us : 1000);
  CHECK(close_saw_open);
  CHECK(events == std::vector<std::string>({"clock", "write", "fsync", "close", "open_next"}));
  const size_t rotate_at = written_bytes.find("#rotate,");
  const size_t close_at = written_bytes.find("#close,");
  CHECK(rotate_at != std::string::npos);
  CHECK(close_at != std::string::npos && rotate_at < close_at);
  CHECK(written_bytes.find(",L0000043.LOG\n", rotate_at) < close_at);
  CHECK(written_bytes.find(",rotate\n", close_at) != std::string::npos);
  CHECK_EQ(log.collection_.find(42)->state, ChunkState::CHUNK_STATE_SEALED);
  CHECK_EQ(log.collection_.find(42)->bytes, bytes_before + written_bytes.size());
  CHECK_EQ(log.seq_.load(), 43u);
  CHECK_EQ(log.reopens, 1);
  CHECK_EQ(log.fd_, 10);
  CHECK(log.mounted_);
  CHECK(!log.recovery_.armed());
}

TEST(sdl_w4_rotation_through_maybe_rotate_seals_and_opens_successor) {
  check_rotation_seals_and_opens_successor(4096, 0);  // size bound
  check_rotation_seals_and_opens_successor(0, 60);    // time bound
  reset_fakes();
}

TEST(sdl_w6_rotation_successor_open_failure_enters_failed) {
  reset_fakes();
  SdLogger log;
  log.recovery_.configure(1000, 30000, 0);
  log.seq_ = 42;
  log.collection_.add(42, 0, ChunkState::CHUNK_STATE_OPEN);
  log.collection_.configure_rotation(4096, 0);
  log.file_bytes_ = 4096;
  log.open_next_ok = false;
  bool close_saw_open = false;
  close_hook = [&] { close_saw_open = log.collection_.find(42)->state == ChunkState::CHUNK_STATE_OPEN; };
  log.maybe_rotate_(0);
  CHECK(close_saw_open);
  CHECK(written_bytes.find(",rotate\n") != std::string::npos);
  CHECK_EQ(log.seq_.load(), 43u);
  CHECK_EQ(log.reopens, 1);
  CHECK(!log.mounted_);
  CHECK(log.fd_ < 0);
  CHECK_EQ(log.collection_.count(), 0u);
  CHECK(log.recovery_.armed());
  CHECK(!log.recovery_.due(999));
  CHECK(log.recovery_.due(1000));
  CHECK_EQ(sd_glue_test_health::count_logs("rotate: could not open L0000043.LOG"), 1u);
  CHECK_EQ(sd_glue_test_health::count_logs("log file lost (rotate)"), 1u);
  CHECK(!log.push_record(LogRecord{}));
  log.loop();
  CHECK(log.warning);
  reset_fakes();
}

TEST(sdl_w8_boot_without_card_arms_ladder_and_logs_once_a_card_appears) {
  for (bool recovery : {false, true}) {
    reset_fakes();
    SdLogger log;
    log.mounted_ = false;
    log.card_ = nullptr;
    log.fd_ = -1;
    log.mount_result = false;
    log.format_if_mount_failed_ = true;
    if (recovery)
      log.recovery_.configure(1000, 30000, 0);
    log.setup_mount();
    // Only the boot mount may format, and only because the flag allows it.
    CHECK(events == std::vector<std::string>({"mount_format"}));
    CHECK(!log.mounted_);
    CHECK(log.card_ == nullptr);
    CHECK(!log.failed);
    CHECK_EQ(log.reached_writer_start_, recovery);
    if (!recovery) {
      CHECK(!log.recovery_.armed());
      CHECK_EQ(sd_glue_test_health::count_logs("recovery is off — logging disabled, buses unaffected"), 1u);
      continue;
    }
    CHECK_EQ(sd_glue_test_health::count_logs("SD card not available — retrying in 1000 ms, buses unaffected"), 1u);
    CHECK(log.recovery_.armed());
    CHECK(!log.recovery_.due(999));
    CHECK(log.recovery_.due(1000));
    // A card is inserted; the writer's own ladder mounts it, without formatting, and logs to it.
    log.mount_result = true;
    unsigned passes = 0;
    wait_hook = [&] {
      timer_us += 500000;
      if (log.mounted_)
        CHECK(log.push_record(LogRecord{}));
      if (++passes == 4)
        log.dying_ = true;
    };
    log.writer_loop_();
    CHECK_EQ(std::count(events.begin(), events.end(), "mount_no_format"), 1);
    CHECK_EQ(std::count(events.begin(), events.end(), "mount_format"), 1);
    CHECK_EQ(log.reopens, 1);
    CHECK(log.records_written_.load() >= 1u);
    CHECK_EQ(sd_glue_test_health::count_logs("card recovered after 1 attempt(s)"), 1u);
  }
  reset_fakes();
}

TEST(sdl_w16_monitor_failed_read_breaks_the_low_streak_and_is_counted) {
  // #266 item 9, inverting the D14 as-is pin: VCC_TRIP_SAMPLES means consecutive *measured*
  // samples, so two low samples with failed reads between them do not trip, and every failed read
  // is counted. Three failures stay below VCC_READ_FAIL_LIMIT: no warning, no log line.
  struct StopMonitor {};
  reset_fakes();
  SdLogger log;
  log.monitor_task_ = reinterpret_cast<void *>(2);
  adc_samples = {1000, ADC_READ_FAILS, ADC_READ_FAILS, ADC_READ_FAILS, 1000};
  delay_hook = [&] {
    if (sleeps.size() == adc_samples.size())
      throw StopMonitor{};
  };
  bool stopped = false;
  try {
    log.monitor_loop_();
  } catch (const StopMonitor &) {
    stopped = true;
  }
  CHECK(stopped);
  CHECK_EQ(adc_position, 5u);
  CHECK(!log.dying_);
  CHECK_EQ(notifications.load(), 0);
  CHECK_EQ(log.vcc_read_failures_.load(), 3u);
  CHECK(!log.vcc_read_failing_);
  CHECK(logs.empty());
  log.loop();
  CHECK(!log.warning);
  reset_fakes();
}

TEST(sdl_w16_monitor_blind_after_failed_reads_warns_logs_once_and_recovers) {
  // #266 item 9: VCC_READ_FAIL_LIMIT failed reads in a row raise the component warning and log
  // once per boot; the next good read clears the warning. A failed read never trips a power loss.
  static_assert(VCC_READ_FAIL_LIMIT == 4, "the sample script below assumes four");
  struct StopMonitor {};
  reset_fakes();
  SdLogger log;
  log.monitor_task_ = reinterpret_cast<void *>(2);
  const int high = 4000;  // well above the 10.5 V threshold through the uncalibrated estimate
  adc_samples = {ADC_READ_FAILS, ADC_READ_FAILS, ADC_READ_FAILS, ADC_READ_FAILS, high,
                 ADC_READ_FAILS, ADC_READ_FAILS, ADC_READ_FAILS, ADC_READ_FAILS};
  std::vector<bool> warnings;
  delay_hook = [&] {
    log.loop();
    warnings.push_back(log.warning);
    if (sleeps.size() == adc_samples.size())
      throw StopMonitor{};
  };
  bool stopped = false;
  try {
    log.monitor_loop_();
  } catch (const StopMonitor &) {
    stopped = true;
  }
  CHECK(stopped);
  CHECK(warnings == std::vector<bool>({false, false, false, true, false, false, false, false, true}));
  CHECK_EQ(log.vcc_read_failures_.load(), 8u);
  CHECK_EQ(sd_glue_test_health::count_logs("ADC reads failed in a row"), 1u);
  CHECK(!log.dying_);
  CHECK_EQ(notifications.load(), 0);
  reset_fakes();
}

TEST(sdl_col_server_start_failure_retries_with_backoff_and_warns) {
  // #266 item 4: a failed start stays pending, is retried after 5 s, then 10 s, and the component
  // warning stays up until a start succeeds.
  reset_fakes();
  SdLogger log;
  log.collection_server_pending_ = true;
  log.collection_server_.ok = false;
  const auto starts = [] { return std::count(events.begin(), events.end(), std::string("server_start")); };
  log.loop();
  CHECK_EQ(starts(), 1);
  CHECK(log.warning);
  CHECK(log.collection_server_pending_);
  timer_us = 4999000;
  log.loop();
  CHECK_EQ(starts(), 1);
  CHECK(log.warning);
  timer_us = 5000000;
  log.loop();
  CHECK_EQ(starts(), 2);
  timer_us = 14999000;
  log.loop();
  CHECK_EQ(starts(), 2);
  log.collection_server_.ok = true;
  timer_us = 15000000;
  log.loop();
  CHECK_EQ(starts(), 3);
  CHECK(!log.warning);
  CHECK(!log.collection_server_pending_);
  log.loop();
  CHECK_EQ(starts(), 3);
  CHECK_EQ(sd_glue_test_health::count_logs("collection server not running"), 2u);
  reset_fakes();
}

TEST(sdl_col_server_start_is_not_retried_once_closing) {
  reset_fakes();
  SdLogger log;
  log.collection_server_pending_ = true;
  log.request_emergency_close("clean");
  log.loop();
  CHECK_EQ(std::count(events.begin(), events.end(), std::string("server_start")), 0);
  reset_fakes();
}

TEST(sdl_col_server_started_while_closing_is_stopped_again) {
  // A close requested between loop()'s dying_ check and start() may already have stopped the
  // (absent) server; the fresh one must not outlive it.
  reset_fakes();
  SdLogger log;
  log.collection_server_pending_ = true;
  log.collection_server_.on_start = [&] { log.request_emergency_close("clean"); };
  log.loop();
  CHECK(events == std::vector<std::string>({"server_start", "server_stop"}));
  CHECK(!log.collection_server_pending_);
  reset_fakes();
}

TEST(sdl_col_card_fill_is_unknown_without_a_card_and_read_at_mount) {
  // #266 item 8: an outage and an unmount stop the old card's fill being served as current, and a
  // mount (also a read-only one, which never reaches retention_pass_) publishes its own reading.
  reset_fakes();
  SdLogger log;
  log.card_fill_pub_ = 95;
  log.enter_failed_("write");
  CHECK_EQ(log.card_fill_pub_.load(), SdLogger::CARD_FILL_UNKNOWN);
  log.card_fill_pub_ = 95;
  log.unmount_card_();
  CHECK_EQ(log.card_fill_pub_.load(), SdLogger::CARD_FILL_UNKNOWN);
  // Retention off: the FAT walk is not paid at mount, and the fill is null until retention reads it.
  log.card_fill_pub_ = 95;
  log.mount_fill();
  CHECK_EQ(log.card_fill_pub_.load(), SdLogger::CARD_FILL_UNKNOWN);
  CHECK_EQ(std::count(events.begin(), events.end(), std::string("fill")), 0);
  log.collection_.configure(90);
  log.mount_fill();
  CHECK_EQ(log.card_fill_pub_.load(), 99u);
  log.fill_ok = false;
  log.mount_fill();
  CHECK_EQ(log.card_fill_pub_.load(), SdLogger::CARD_FILL_UNKNOWN);
  reset_fakes();
}

TEST(sdl_e2_card_fill_sensor_reads_the_fill_at_mount_without_retention) {
  // The first f_getfree walks the FAT, so it has to happen here and not in a pass that is logging.
  reset_fakes();
  SdLogger log;
  CARD_FILL_SENSOR = true;
  log.mount_fill();
  CARD_FILL_SENSOR = false;
  CHECK_EQ(log.card_fill_pub_.load(), 99u);
  CHECK_EQ(sd_glue_test_health::count_logs("retention arms"), 0u);
  reset_fakes();
}

TEST(sdl_e1_state_entities_agree_and_publish_changes_only) {
  reset_fakes();
  SdLogger log;
  binary_sensor::BinarySensor logging;
  text_sensor::TextSensor state;
  log.publish_state_entities_();  // no entity configured
  log.logging_binary_sensor_ = &logging;
  log.state_text_sensor_ = &state;
  log.mounted_ = true;
  log.publish_state_entities_();
  log.publish_state_entities_();
  CHECK(state.published == std::vector<std::string>({"logging"}));
  CHECK(logging.published.back());
  log.card_full_hold_ = true;
  log.publish_state_entities_();
  CHECK_EQ(state.published.back(), "card_full");
  CHECK(!logging.published.back());
  log.card_full_hold_ = false;
  log.recovery_.configure(1000, 30000, 0);
  log.enter_failed_("write");
  log.publish_state_entities_();
  CHECK_EQ(state.published.back(), "retrying");
  CHECK(!logging.published.back());
  CHECK_EQ(state.published.size(), 3u);
  reset_fakes();
}

TEST(sdl_e3_a_block_held_at_the_close_counts_as_lost) {
  // enter_failed_() counts the block once; a close during a card-full hold reaches only the unmount.
  reset_fakes();
  SdLogger log;
  log.unflushed_records_.commit_record(100);
  log.unflushed_records_.commit_text(200);
  log.unmount_card_();
  log.unmount_card_();
  CHECK_EQ(log.write_lost_.load(), 1u);
  CHECK_EQ(log.write_lost_text_.load(), 1u);
  reset_fakes();
}

TEST(sdl_e1_failure_reason_is_out_before_the_file_closes) {
  reset_fakes();
  using Action = WriteFailureAction;
  for (const auto &[action, word] :
       {std::pair{Action::WRITE_FAILURE_ACTION_RETRY_RECOVERY, "retrying"},
        std::pair{Action::WRITE_FAILURE_ACTION_CARD_FULL, "card_full"},
        std::pair{Action::WRITE_FAILURE_ACTION_STOP_NO_BUS_TRAFFIC, "stopped_no_bus_traffic"}}) {
    SdLogger log;
    log.mounted_ = true;
    log.fd_ = 10;
    log.recovery_.configure(1000, 30000, 0);
    std::string seen;
    close_hook = [&] { seen = log.get_recovery_state(); };
    log.enter_failed_("write", action);
    close_hook = nullptr;
    CHECK_EQ(seen, word);
    CHECK_EQ(std::string(log.get_recovery_state()), word);
  }
  reset_fakes();
}

TEST(sdl_e3_number_entities_publish_changes_and_unknown_without_a_card) {
  reset_fakes();
  SdLogger log;
  sensor::Sensor fill, lost, files;
  log.publish_number_entities_();  // no entity configured
  log.card_fill_sensor_ = &fill;
  log.lost_records_sensor_ = &lost;
  log.uncollected_files_sensor_ = &files;
  log.card_fill_pub_ = 42;
  log.collection_.add(1, 100, ChunkState::CHUNK_STATE_CONFIRMED);
  log.collection_.add(2, 100, ChunkState::CHUNK_STATE_SEALED);
  log.collection_.add(3, 100, ChunkState::CHUNK_STATE_SEALED);
  log.collection_.add(4, 0, ChunkState::CHUNK_STATE_OPEN);
  log.publish_uncollected_();
  log.publish_number_entities_();
  log.publish_number_entities_();
  CHECK(fill.published == std::vector<float>({42.0f}));
  CHECK(files.published == std::vector<float>({2.0f}));
  CHECK(lost.published == std::vector<float>({0.0f}));
  // Every counter once, each with its own power of two.
  log.dropped_records_ = 1;
  log.text_dropped_ = 2;
  log.card_dropped_ = 4;
  log.write_lost_ = 8;
  log.write_lost_text_ = 16;
  log.ring_shutdown_lost_ = 32;
  log.text_shutdown_lost_ = 64;
  log.publish_number_entities_();
  CHECK_EQ(lost.published.back(), 127.0f);
  log.unmount_card_();
  log.publish_number_entities_();
  log.publish_number_entities_();
  CHECK_EQ(fill.published.size(), 2u);
  CHECK(std::isnan(fill.published.back()));
  CHECK_EQ(files.published.size(), 2u);
  CHECK(std::isnan(files.published.back()));
  reset_fakes();
}

TEST(sdl_open_seek_failure_refuses_the_file) {
  // #266 item 10: a failed lseek(SEEK_END) is an unknown size, not an empty file.
  reset_fakes();
  {
    SdLogger log;
    seek_error = true;
    CHECK(!log.seed_size("sdlog-host-missing/L0000001.LOG"));
    CHECK_EQ(log.fd_, -1);
    CHECK_EQ(closed, 1);
    CHECK_EQ(sd_glue_test_health::count_logs("size unknown"), 1u);
  }
  reset_fakes();
  {
    SdLogger log;
    written_bytes.assign(700, 'x');
    CHECK(log.seed_size("sdlog-host-missing/L0000001.LOG"));
    CHECK_EQ(log.fd_, 10);
    CHECK_EQ(log.file_bytes_, 700u);
    CHECK_EQ(closed, 0);
  }
  reset_fakes();
}

TEST(sdl_write_lost_text_counts_log_lines_lost_with_the_block) {
  // #266 item 6: captured log lines lost with a failed block are counted in their own twin of
  // write_lost; lines that already reached write() and meta lines (#drop replays) are not.
  reset_fakes();
  SdLogger log;
  log.write_text_(TextRecord{}, 0);
  CHECK(log.flush_block_(true));
  log.write_text_(TextRecord{}, 1);
  log.write_record_(LogRecord{}, 1);
  log.dropped_records_ = 1;
  log.write_drop_markers_(2);
  log.enter_failed_("write");
  CHECK_EQ(log.write_lost_text_.load(), 1u);
  CHECK_EQ(log.write_lost_.load(), 1u);
  reset_fakes();
}

TEST(sdl_records_include_write_lost_and_the_difference_reached_write) {
  // #266 item 7, the documented contract: `records` counts frame records formatted into the block,
  // including those later lost with it; records - write_lost is what reached write().
  reset_fakes();
  SdLogger log;
  log.write_record_(LogRecord{}, 1);
  CHECK(log.flush_block_(true));
  const size_t flushed = written_bytes.size();
  log.write_record_(LogRecord{}, 2);
  log.write_record_(LogRecord{}, 3);
  log.enter_failed_("write");
  CHECK_EQ(written_bytes.size(), flushed);
  CHECK_EQ(log.records_written_.load(), 3u);
  CHECK_EQ(log.write_lost_.load(), 2u);
  CHECK_EQ(log.records_written_.load() - log.write_lost_.load(), 1u);
  reset_fakes();
}

TEST(sdl_w15_drop_recovery_replays_only_unwritten_lines) {
  for (bool unmount : {false, true}) {
    reset_fakes();
    SdLogger log;
    log.card_dropped_ = 3;
    log.write_drop_markers_(0);
    CHECK(log.flush_block_(true));
    CHECK(written_bytes.find(",card,3,3\n") != std::string::npos);
    log.card_dropped_ = 7;
    log.write_drop_markers_(1);
    log.card_dropped_ = 8;
    log.write_drop_markers_(2);
    CHECK(log.block_.pending() < SD_LOG_SECTOR);
    CHECK(log.flush_block_(false));
    if (unmount)
      log.unmount_card_();
    else
      log.enter_failed_("injected");
    log.card_dropped_ = 10;
    CHECK(log.try_recover_());
    log.write_drop_markers_(3);
    const std::string next(log.block_.data(), log.block_.pending());
    CHECK(next.find(",card,7,10\n") != std::string::npos);
  }
}

TEST(sdl_w15_sector_split_replays_only_the_torn_marker) {
  reset_fakes();
  SdLogger log;
  log.card_dropped_ = 2;
  log.write_drop_markers_(0);
  const size_t padding = SD_LOG_SECTOR - log.block_.pending() - 3;
  std::memset(log.block_.cursor(), ' ', padding);
  log.commit_line_(padding);
  log.card_dropped_ = 5;
  log.write_drop_markers_(1);
  CHECK(log.flush_block_(false));
  log.enter_failed_("injected");
  CHECK(log.try_recover_());
  log.write_drop_markers_(2);
  CHECK(std::string(log.block_.data(), log.block_.pending()).find(",card,3,5\n") != std::string::npos);
}

TEST(sdl_confirm_longest_chunk_path) {
  reset_fakes();
  SdLogger log;
  log.mount_point_ = std::string(SD_LOG_PATH_SIZE - SD_LOG_NAME_LEN - 1, 'm');
  log.collection_.add(7, 512, ChunkState::CHUNK_STATE_SEALED);
  CHECK(log.collection_confirm(7) == SdLogger::ConfirmResult::CONFIRM_RESULT_CONFIRMED);
  log.drain_confirms_();
  CHECK_EQ(rename_from, log.mount_point_ + "/L0000007.LOG");
  CHECK_EQ(rename_to, log.mount_point_ + "/L0000007.UPL");
}

TEST(sdl_w15_full_pending_drop_table_waits_for_sync) {
  reset_fakes();
  SdLogger log;
  for (uint32_t total = 1; total <= 100; ++total) {
    log.card_dropped_ = total;
    log.write_drop_markers_(total);
  }
  CHECK(written_bytes.empty());
  CHECK(log.pending_drops_.full());
  log.sync_file_();
  CHECK(!written_bytes.empty());
  CHECK_EQ(written_bytes.size() % SD_LOG_SECTOR, 0u);
  const auto complete = std::count(written_bytes.begin(), written_bytes.end(), '\n');
  log.enter_failed_("injected");
  CHECK_EQ(log.marked_card_dropped_, static_cast<uint32_t>(complete));
}

TEST(sdl_pending_drops_refuses_overflow_without_spending_baseline) {
  PendingDrops pending;
  uint32_t baseline = 0;
  while (!pending.full() && baseline < SD_LOG_SECTOR) {
    const auto next = baseline + 1;
    CHECK(pending.mark(baseline, next, next * 18));
  }
  CHECK(pending.full());
  const auto last = baseline;
  CHECK(!pending.mark(baseline, last + 1, (last + 1) * 18));
  CHECK_EQ(baseline, last);
  pending.rollback();
  CHECK_EQ(baseline, 0u);
}

TEST(sd_write_failure) {
  for (int result : {0, -1}) {
    reset_fakes();
    SdLogger log;
    char sector;
    log.dma_sector_ = &sector;  // the driver needs no memory: a refusal without a command is final
    log.recovery_.configure(1000, 30000, 0);
    log.write_record_(LogRecord{}, 0);
    log.commit_line_(SdLogger::BLOCK_BATCH_SIZE - log.block_.pending());
    write_result = result;
    spi_commands = result < 0 ? 1 : 0;
    log.write_record_(LogRecord{}, 1);
    log.write_text_(TextRecord{}, 2);
    CHECK_EQ(log.get_write_failures(), 1u);
    CHECK_EQ(log.get_last_write_result(), result);
    CHECK_EQ(log.get_last_write_errno(), result < 0 ? EIO : 0);
    CHECK_EQ(log.get_last_write_len(), 4096u);
    CHECK_EQ(log.get_last_write_committed_end(), 4096u);
    CHECK_EQ(log.get_last_write_derived_offset(), 0u);
    CHECK_EQ(log.get_last_write_spi_commands(), spi_commands);
    CHECK_EQ(std::string(log.get_last_write_action()), result < 0 ? "retry_recovery" : "stop_no_bus_traffic");
    CHECK_EQ(log.recovery_.armed(), result < 0);
    CHECK_EQ(log.write_lost_.load(), 1u);
    CHECK_EQ(log.card_dropped_.load(), 2u);
    CHECK_EQ(log.block_.pending(), 0u);
    CHECK(!log.mounted_);
    CHECK_EQ(closed, 1);
    log.sync_file_();
    CHECK(!log.close_file_("clean"));
    CHECK(!log.flush_block_(true));
    CHECK(written_bytes.empty());
    CHECK_EQ(write_lengths.size(), 1u);
  }
}

TEST(sdl_mount_discards_before_opening_the_first_log) {
  reset_fakes();
  scan_extra_chunk = true;
  SdLogger log;
  log.fd_ = -1;
  log.mounted_ = false;
  log.collection_.configure(80);
  log.reclaim_victims = true;
  log.setup_mount();
  CHECK(log.reached_writer_start_);
  const auto discard_at = std::find(events.begin(), events.end(), "discard");
  const auto open_at = std::find(events.begin(), events.end(), "open_next");
  const auto clock_at = std::find(events.begin(), events.end(), "learn_clock");
  CHECK(discard_at < clock_at);
  CHECK(clock_at < open_at);
  CHECK(open_at != events.end());
  CHECK_EQ(log.collection_.count(), 1u);
  CHECK(log.collection_.has_pending_discards());
  CHECK(written_bytes.empty());
}

static void add_card_chunk(uint32_t seq, ChunkState state, uint64_t bytes, int error = 0) {
  char name[SD_LOG_NAME_LEN];
  format_chunk_name(name, seq, state);
  card_files->push_back({name, bytes, error});
}

static size_t live_card_files() {
  return std::count_if(card_files->begin(), card_files->end(), [](const FakeCardFile &file) { return file.present; });
}

static void seed_mount_surplus(int unlink_error = 0) {
  card_files.emplace();
  add_card_chunk(4, ChunkState::CHUNK_STATE_SEALED, 4096, unlink_error);
  add_card_chunk(9000, ChunkState::CHUNK_STATE_CONFIRMED, 512);
  for (uint32_t i = SD_LOG_MAX_CHUNKS - 1; i > 0; --i)
    add_card_chunk(99 + i, ChunkState::CHUNK_STATE_SEALED, 512);
  add_card_chunk(2, ChunkState::CHUNK_STATE_SEALED, 2048);
  add_card_chunk(50, ChunkState::CHUNK_STATE_CONFIRMED, 512);
}

TEST(sdl_mount_scan_prunes_unordered_surplus_before_clock_and_open) {
  for (const bool recovery : {false, true}) {
    reset_fakes();
    seed_mount_surplus();
    SdLogger log;
    log.fd_ = -1;
    log.mounted_ = false;
    log.card_fill = 25;
    log.serving_open_ = false;
    log.transfers_cancelled_ = true;
    log.mount_generation_ = 7;
    log.collection_.configure(90);
    if (recovery)
      CHECK(log.try_recover_());
    else
      log.setup_mount();
    CHECK(log.mounted_);
    CHECK(log.serving_open_);
    CHECK(!log.transfers_cancelled_);
    CHECK_EQ(log.mount_generation_, 8u);
    CHECK_EQ(directory_walks, 2u);
    CHECK_EQ(log.seq_.load(), 9001u);
    CHECK_EQ(log.collection_.count(), SD_LOG_MAX_CHUNKS);
    CHECK_EQ(log.index_refused_.load(), 1u);
    CHECK_EQ(live_card_files(), SD_LOG_MAX_CHUNKS + 1u);
    CHECK_EQ(unlink_names.size(), 3u);
    for (uint32_t seq = 100; seq < 99 + SD_LOG_MAX_CHUNKS; ++seq)
      CHECK(log.collection_.is_servable(seq));
    CHECK(log.collection_.find(4) == nullptr);
    CHECK(log.collection_.find(9001)->state == ChunkState::CHUNK_STATE_OPEN);
    CHECK(std::find(events.begin(), events.end(), "unlink") < std::find(events.begin(), events.end(), "fill"));
    CHECK(std::find(events.begin(), events.end(), "fill") < std::find(events.begin(), events.end(), "learn_clock"));
    CHECK(std::find(events.begin(), events.end(), "learn_clock") <
          std::find(events.begin(), events.end(), "open_next"));
    CHECK_EQ(log.collection_.discarded_chunks(), 2u);
    CHECK_EQ(log.collection_.discarded_bytes(), 6144u);
    CHECK_EQ(log.discarded_chunks_.load(), 2u);
    CHECK_EQ(log.discarded_kib_.load(), 6u);
    const auto gap = log.collection_.take_pending_discards();
    CHECK_EQ(gap.chunks, 2u);
    CHECK_EQ(gap.bytes, 6144u);
    CHECK_EQ(gap.first_seq, 2u);
    CHECK_EQ(gap.last_seq, 4u);
    CHECK_EQ(sd_glue_test_health::count_logs("deleted confirmed=1, deleted never collected=2, failed=0, kept newest=1"),
             1u);
  }
}

TEST(sdl_mount_prune_preserves_next_seq_across_a_power_cut) {
  for (const auto fault : {ScanFault::NONE, ScanFault::READ}) {
    reset_fakes();
    seed_mount_surplus();
    prune_fault = fault;
    prune_read_limit = 1;  // Fail before the second walk reaches the newest name.
    SdLogger log;
    log.fd_ = -1;
    log.card_fill = 25;
    log.collection_.configure(90);
    CHECK(log.scan_next_seq_());
    CHECK_EQ(log.seq_.load(), 9001u);
    CHECK(log.collection_.find(9000) == nullptr);
    log.retention_at_mount_();
    CHECK_EQ(log.index_refused_.load(), fault == ScanFault::READ ? 3u : 1u);
    CHECK_EQ(sd_glue_test_health::count_logs(fault == ScanFault::READ ? "failed=2, kept newest=1"
                                                                      : "failed=0, kept newest=1"),
             1u);
    CHECK(std::find(events.begin(), events.end(), "open_next") == events.end());

    // A fresh logger sees only the files on the card. The next log has never been created.
    prune_fault = ScanFault::NONE;
    SdLogger rebooted;
    rebooted.fd_ = -1;
    CHECK(rebooted.scan_next_seq_());
    CHECK_EQ(rebooted.seq_.load(), 9001u);

    if (fault == ScanFault::NONE) {
      CHECK(rebooted.open_next_file_());
      SdLogger next_mount;
      next_mount.fd_ = -1;
      next_mount.card_fill = 25;
      next_mount.collection_.configure(90);
      CHECK(next_mount.scan_next_seq_());
      CHECK_EQ(next_mount.seq_.load(), 9002u);
      next_mount.retention_at_mount_();
      CHECK(find_card_file("/L0009000.UPL") == card_files->end());
      CHECK_EQ(next_mount.index_refused_.load(), 0u);
    }
  }
}

TEST(sdl_recovery_finishes_mount_retention_before_granting_transfers) {
  reset_fakes();
  seed_mount_surplus();
  SdLogger log;
  log.fd_ = -1;
  log.mounted_ = false;
  log.card_fill = 25;
  log.collection_.configure(90);
  uint32_t bytes = 0;
  ChunkState state = ChunkState::CHUNK_STATE_NONE;
  const auto check_gate = [&] {
    CHECK(!log.collection_begin_serve(100, &bytes, &state));
    CHECK(log.collection_confirm(100) == SdLogger::ConfirmResult::CONFIRM_RESULT_BUSY);
    CollectionIndexCursor cursor{};
    CollectionIndexPage page{};
    CHECK(log.collection_snapshot(cursor, page));
    CHECK_EQ(page.count, 0u);
  };
  readdir_hook = [&](bool) { check_gate(); };
  unlink_hook = [&](const char *) { check_gate(); };
  CHECK(log.try_recover_());
  CHECK_EQ(unlink_names.size(), 3u);
  CHECK_EQ(closed_walks, 2u);
  CHECK(log.collection_begin_serve(100, &bytes, &state));
  CHECK_EQ(bytes, 512u);
  log.collection_end_serve(100);
}

TEST(sdl_mount_scan_counts_only_unkept_seqs_as_surplus) {
  for (const bool retention : {false, true}) {
    reset_fakes();
    card_files.emplace();
    add_card_chunk(100, ChunkState::CHUNK_STATE_CONFIRMED, 384);
    for (uint32_t i = 0; i + 1 < SD_LOG_MAX_CHUNKS; ++i)
      add_card_chunk(100 + i, ChunkState::CHUNK_STATE_SEALED, 512);
    card_files->push_back({"L0009000.CSV", 100});
    SdLogger log;
    log.fd_ = -1;
    log.card_fill = 25;
    if (retention)
      log.collection_.configure(90);
    log.setup_mount();
    CHECK(log.mounted_);
    CHECK_EQ(log.seq_.load(), 9001u);
    CHECK_EQ(log.collection_.count(), SD_LOG_MAX_CHUNKS);
    CHECK_EQ(log.collection_.find(100)->bytes, 512u);
    CHECK(log.collection_.is_servable(100));
    CHECK_EQ(directory_walks, 2u);
    CHECK_EQ(log.index_refused_.load(), 0u);
    CHECK(unlink_names.empty());
  }
}

TEST(sdl_mount_prune_unlink_errors_and_missing_files_are_distinct) {
  for (const int error : {EIO, ENOENT}) {
    reset_fakes();
    seed_mount_surplus(error);
    SdLogger log;
    log.fd_ = -1;
    log.card_fill = 25;
    log.collection_.configure(90);
    log.setup_mount();
    CHECK(log.mounted_);
    CHECK_EQ(directory_walks, 2u);
    CHECK_EQ(unlink_names.size(), 3u);
    CHECK_EQ(log.index_refused_.load(), error == EIO ? 2u : 1u);
    CHECK_EQ(live_card_files(), SD_LOG_MAX_CHUNKS + (error == EIO ? 2u : 1u));
    CHECK_EQ(log.collection_.discarded_chunks(), 1u);
    CHECK_EQ(log.collection_.discarded_bytes(), 2048u);
    const auto gap = log.collection_.take_pending_discards();
    CHECK_EQ(gap.first_seq, 2u);
    CHECK_EQ(gap.last_seq, 2u);
    CHECK_EQ(gap.chunks, 1u);
    CHECK_EQ(gap.bytes, 2048u);
  }
}

TEST(sdl_mount_prune_counts_leftovers_after_directory_failure) {
  for (const auto fault : {ScanFault::OPEN, ScanFault::READ, ScanFault::CLOSE}) {
    reset_fakes();
    seed_mount_surplus();
    prune_fault = fault;
    prune_read_limit = 1;
    SdLogger log;
    log.fd_ = -1;
    log.card_fill = 25;
    log.collection_.configure(90);
    log.setup_mount();
    const uint32_t removed = fault == ScanFault::CLOSE ? 3 : (fault == ScanFault::READ ? 1 : 0);
    CHECK(log.mounted_);
    CHECK_EQ(directory_walks, 2u);
    CHECK_EQ(closed_walks, fault == ScanFault::OPEN ? 1u : 2u);
    CHECK_EQ(unlink_names.size(), removed);
    CHECK_EQ(log.collection_.discarded_chunks(), fault == ScanFault::CLOSE ? 2u : removed);
    CHECK_EQ(log.index_refused_.load(), 4u - removed);
    CHECK_EQ(live_card_files(), SD_LOG_MAX_CHUNKS + 4u - removed);
    CHECK_EQ(sd_glue_test_health::count_logs("walk incomplete, FatFs result"), 1u);
  }
}

TEST(sdl_mount_prune_stops_as_soon_as_the_logger_is_dying) {
  reset_fakes();
  seed_mount_surplus();
  SdLogger log;
  log.fd_ = -1;
  log.collection_.configure(90);
  log.serving_open_ = false;
  log.transfers_cancelled_ = true;
  log.mount_generation_ = 7;
  unlink_hook = [&](const char *) { log.dying_ = true; };
  log.setup_mount();
  CHECK_EQ(directory_walks, 2u);
  CHECK_EQ(unlink_names.size(), 1u);
  CHECK_EQ(log.collection_.discarded_chunks(), 1u);
  CHECK_EQ(log.index_refused_.load(), 3u);
  CHECK(!log.serving_open_);
  CHECK(log.transfers_cancelled_);
  CHECK_EQ(log.mount_generation_, 7u);
  CHECK(std::find(events.begin(), events.end(), "fill") == events.end());
}

TEST(sdl_mount_scan_leaves_surplus_with_retention_off_or_card_read_only) {
  for (const bool writable : {false, true}) {
    reset_fakes();
    seed_mount_surplus();
    SdLogger log;
    log.fd_ = -1;
    log.mounted_ = false;
    log.writable = writable;
    if (!writable)
      log.collection_.configure(90);
    log.setup_mount();
    CHECK_EQ(log.mounted_.load(), writable);
    CHECK_EQ(directory_walks, 2u);
    CHECK(log.collection_.is_servable(100));
    CHECK(log.collection_.is_servable(98 + SD_LOG_MAX_CHUNKS));
    CHECK(unlink_names.empty());
    CHECK_EQ(log.collection_.discarded_chunks(), 0u);
    CHECK_EQ(log.index_refused_.load(), 4u);
  }
}

TEST(sdl_mount_services_watchdog_and_idle_in_both_walks) {
  for (const bool loop_task : {true, false}) {
    reset_fakes();
    wdt_watches_task = loop_task;
    seed_mount_surplus();
    for (uint32_t i = 0; i < 1600; ++i)
      add_card_chunk(10000 + i, ChunkState::CHUNK_STATE_CONFIRMED, 512);
    SdLogger log;
    log.fd_ = -1;
    log.card_fill = 25;
    log.collection_.configure(90);
    readdir_hook = [](bool) { timer_us += 4000; };
    CHECK(log.scan_next_seq_());
    CHECK(sleeps.size() > 500u);
    CHECK(loop_task ? wdt_feeds > 500u : wdt_feeds == 0);
    readdir_hook = {};
    sleeps.clear();
    const unsigned last_feed = wdt_feeds;
    unlink_hook = [](const char *) { timer_us += 4000; };
    log.retention_at_mount_();
    CHECK_EQ(unlink_names.size(), 1603u);
    CHECK(sleeps.size() > 500u);
    CHECK(loop_task ? wdt_feeds > last_feed + 500 : wdt_feeds == 0);
    CHECK_EQ(log.index_refused_.load(), 1u);
  }
}

TEST(sdl_mount_counts_ambiguous_surplus_without_pruning) {
  for (const uint32_t foreign : {6000000u, SD_LOG_SEQ_MAX}) {
    reset_fakes();
    seed_mount_surplus();
    add_card_chunk(foreign, ChunkState::CHUNK_STATE_SEALED, 512);
    // Test the sequence ceiling even when the numeric span alone would be safe.
    if (foreign == SD_LOG_SEQ_MAX) {
      for (auto &file : *card_files) {
        uint32_t seq = 0;
        ChunkState state;
        CHECK(parse_chunk_name(file.name.c_str(), &seq, &state));
        if (seq != foreign) {
          char name[SD_LOG_NAME_LEN];
          format_chunk_name(name, seq + 9900000, state);
          file.name = name;
        }
      }
    }
    const size_t files = live_card_files();
    SdLogger log;
    log.fd_ = -1;
    log.collection_.configure(90);
    CHECK(log.scan_next_seq_());
    CHECK_EQ(log.seq_.load(), foreign + 1);
    log.retention_at_mount_();
    CHECK_EQ(live_card_files(), files);
    CHECK(unlink_names.empty());
    CHECK_EQ(log.index_refused_.load(), 5u);
    CHECK_EQ(sd_glue_test_health::count_logs("ambiguous chunk numbering"), 1u);
    if (foreign < SD_LOG_SEQ_MAX) {
      CHECK(log.open_next_file_());
      log.rotate_file_();
      CHECK(unlink_names.empty());
      CHECK_EQ(log.index_refused_.load(), 6u);
    }
  }
}

TEST(sdl_mount_prunes_both_twins_with_fatfs_sizes_and_counts_directory_sequences) {
  reset_fakes();
  seed_mount_surplus();
  add_card_chunk(4, ChunkState::CHUNK_STATE_CONFIRMED, 4096);
  card_files->push_back({"L0099999.LOG", 65536, 0, true, true});
  card_files->push_back({"L0000001.UPL", 65536, 0, true, true});
  SdLogger log;
  log.fd_ = -1;
  log.card_fill = 25;
  log.collection_.configure(90);
  log.setup_mount();
  CHECK_EQ(directory_walks, 2u);
  CHECK(find_card_file("/L0000004.LOG") == card_files->end());
  CHECK(find_card_file("/L0000004.UPL") == card_files->end());
  CHECK(find_card_file("/L0099999.LOG") != card_files->end());
  CHECK(find_card_file("/L0000001.UPL") != card_files->end());
  CHECK_EQ(log.seq_.load(), 100000u);
  CHECK(log.collection_.find(99999) == nullptr);
  CHECK(log.collection_.find(1) == nullptr);
  CHECK_EQ(log.collection_.discarded_chunks(), 2u);
  CHECK_EQ(log.collection_.discarded_bytes(), 6144u);
  CHECK_EQ(log.index_refused_.load(), 0u);
  CHECK_EQ(closed_walks, 2u);
}

TEST(sdl_rotation_keeps_the_newest_chunks_tracked_without_confirms) {
  for (const bool retention : {false, true}) {
    reset_fakes();
    card_files.emplace();
    SdLogger log;
    log.fd_ = -1;
    log.card_fill = 25;
    if (retention)
      log.collection_.configure(90);
    log.setup_mount();
    const uint32_t rotations = SD_LOG_MAX_CHUNKS + 5;
    for (uint32_t i = 1; i <= rotations; ++i) {
      log.rotate_file_();
      CHECK_EQ(log.seq_.load(), i);
      const auto *current = log.collection_.find(i);
      if (retention || i < SD_LOG_MAX_CHUNKS)
        CHECK(current != nullptr && current->state == ChunkState::CHUNK_STATE_OPEN);
      else
        CHECK(current == nullptr);
    }
    const uint32_t overflow = rotations + 1 - SD_LOG_MAX_CHUNKS;
    CHECK_EQ(log.collection_.count(), SD_LOG_MAX_CHUNKS);
    CHECK_EQ(log.index_refused_.load(), retention ? 0u : overflow);
    CHECK_EQ(log.collection_.discarded_chunks(), retention ? overflow : 0u);
    CHECK_EQ(live_card_files(), retention ? SD_LOG_MAX_CHUNKS : rotations + 1);
    CHECK_EQ(unlink_names.size(), retention ? 2 * overflow : 0u);
    for (uint32_t seq = overflow; seq < rotations; ++seq)
      CHECK_EQ(log.collection_.is_servable(seq), retention || seq < SD_LOG_MAX_CHUNKS);
  }
}

TEST(sdl_rotation_retries_unlink_in_both_tiers_with_a_serving_guard) {
  reset_fakes();
  card_files.emplace();
  SdLogger log;
  log.fd_ = -1;
  log.collection_.configure(90);
  for (uint32_t seq = 0; seq < SD_LOG_MAX_CHUNKS; ++seq) {
    const auto state = seq < 2 ? ChunkState::CHUNK_STATE_CONFIRMED : ChunkState::CHUNK_STATE_SEALED;
    CHECK(log.collection_.add(seq, 4096, state));
    // Seq 1 was acknowledged but its rename failed. Both its .LOG and the oldest SEALED
    // chunk refuse unlink, so rotation has to advance within the SEALED tier.
    add_card_chunk(seq, seq == 1 ? ChunkState::CHUNK_STATE_SEALED : state, 4096, (seq == 1 || seq == 2) ? EIO : 0);
  }
  add_card_chunk(3, ChunkState::CHUNK_STATE_CONFIRMED, 4096);
  CHECK(log.collection_.mark_serving(0));
  unlink_hook = [&](const char *path) {
    uint32_t seq = 0;
    CHECK(parse_chunk_name(std::strrchr(path, '/') + 1, &seq, nullptr));
    IndexLock lock(log.index_mux_, log.index_lock_stalls_);
    CHECK(log.collection_.is_serving(seq));
  };
  log.seq_ = SD_LOG_MAX_CHUNKS;
  CHECK(log.open_next_file_());
  CHECK(unlink_names ==
        std::vector<std::string>({"L0000001.UPL", "L0000001.LOG", "L0000002.LOG", "L0000003.LOG", "L0000003.UPL"}));
  CHECK(log.collection_.is_serving(0));
  CHECK(!log.collection_.is_serving(1));
  CHECK(!log.collection_.is_serving(2));
  CHECK(log.collection_.find(3) == nullptr);
  CHECK(log.collection_.find(SD_LOG_MAX_CHUNKS)->state == ChunkState::CHUNK_STATE_OPEN);
  CHECK_EQ(log.index_refused_.load(), 0u);
  CHECK(find_card_file("/L0000003.UPL") == card_files->end());
  CHECK_EQ(log.collection_.discarded_chunks(), 1u);
  CHECK_EQ(log.collection_.discarded_bytes(), 4096u);
}

TEST(sdl_index_pressure_checks_write_guards_and_bounds_unlink_attempts) {
  reset_fakes();
  card_files.emplace();
  SdLogger log;
  log.collection_.configure(90);
  for (uint32_t seq = 0; seq < SD_LOG_MAX_CHUNKS; ++seq) {
    CHECK(log.collection_.add(seq, 4096, ChunkState::CHUNK_STATE_SEALED));
    add_card_chunk(seq, ChunkState::CHUNK_STATE_SEALED, 4096, EIO);
  }
  uint16_t attempts = 8;
  log.writable = false;
  CHECK(!log.reclaim_index_pressure_slot_(attempts, false));
  CHECK(unlink_names.empty());
  log.writable = true;
  log.dying_ = true;
  CHECK(!log.reclaim_index_pressure_slot_(attempts, false));
  CHECK(unlink_names.empty());
  log.dying_ = false;
  CHECK(!log.reclaim_index_pressure_slot_(attempts, false));
  CHECK_EQ(unlink_names.size(), 8u);
  CHECK(log.collection_.full());
}

TEST(sdl_confine_format_finishes_the_mount_before_opening) {
  reset_fakes();
  SdLogger log;
  log.fd_ = -1;
  log.serving_open_ = false;
  log.transfers_cancelled_ = true;
  log.mount_generation_ = 7;
  create_result = pdPASS;
  log.format_remount();
  CHECK(log.mounted_);
  CHECK(log.serving_open_);
  CHECK(!log.transfers_cancelled_);
  CHECK_EQ(log.mount_generation_, 8u);
  CHECK(std::find(events.begin(), events.end(), "learn_clock") < std::find(events.begin(), events.end(), "open_next"));
}

TEST(sdl_mount_advances_past_a_directory_with_the_next_sequence) {
  reset_fakes();
  card_files.emplace();
  add_card_chunk(138, ChunkState::CHUNK_STATE_CONFIRMED, 512);
  add_card_chunk(139, ChunkState::CHUNK_STATE_SEALED, 512);
  card_files->push_back({"L0000140.LOG", 0, 0, true, true});
  SdLogger log;
  log.fd_ = -1;
  log.mounted_ = false;
  log.card_fill = 2;
  log.collection_.configure(90);
  log.setup_mount();
  CHECK(log.mounted_);
  CHECK_EQ(log.seq_.load(), 141u);
  CHECK(log.collection_.find(140) == nullptr);
  CHECK_EQ(log.index_refused_.load(), 0u);
  CHECK_EQ(open_calls, 1u);
  CHECK(unlink_names.empty());
}

TEST(sdl_rotation_with_an_occupied_target_does_not_reclaim) {
  for (const bool directory : {true, false}) {
    reset_fakes();
    card_files.emplace();
    SdLogger log;
    log.fd_ = -1;
    log.collection_.configure(90);
    for (uint32_t seq = 0; seq + 1 < SD_LOG_MAX_CHUNKS; ++seq) {
      CHECK(log.collection_.add(seq, 4096, ChunkState::CHUNK_STATE_CONFIRMED));
      add_card_chunk(seq, ChunkState::CHUNK_STATE_CONFIRMED, 4096);
    }
    log.seq_ = 1000;
    CHECK(log.open_next_file_());
    CHECK(log.collection_.full());
    card_files->push_back({"L0001001.LOG", 0, 0, true, directory});
    if (!directory) {
      failed_opens = 1;
      open_error = EACCES;
    }
    const size_t files = live_card_files();
    log.rotate_file_();
    CHECK_EQ(log.seq_.load(), 1001u);
    CHECK(!log.file_ok_());
    CHECK_EQ(open_calls, 2u);
    CHECK(unlink_names.empty());
    CHECK_EQ(live_card_files(), files);
  }
}

TEST(sdl_open_reclaims_space_below_index_capacity) {
  for (const int error : {EACCES, ENOSPC}) {
    reset_fakes();
    card_files.emplace();
    add_card_chunk(1, ChunkState::CHUNK_STATE_SEALED, 4096);
    add_card_chunk(2, ChunkState::CHUNK_STATE_CONFIRMED, 2048);
    card_files->push_back({"L0000003.CSV", 512});
    SdLogger log;
    log.fd_ = -1;
    log.card_fill = 2;
    log.collection_.configure(90);
    failed_opens = 1;
    open_error = error;
    log.setup_mount();
    CHECK(log.mounted_);
    CHECK_EQ(open_calls, 2u);
    CHECK(unlink_names == std::vector<std::string>({"L0000001.LOG", "L0000001.UPL"}));
    CHECK(log.collection_.find(2) != nullptr);  // Preserve the newest chunk even with a newer .CSV.
    CHECK(log.collection_.find(4) != nullptr);
    CHECK_EQ(log.collection_.discarded_bytes(), 4096u);
  }
}

TEST(sdl_mount_open_stops_when_only_the_newest_chunk_can_be_reclaimed) {
  reset_fakes();
  card_files.emplace();
  add_card_chunk(1, ChunkState::CHUNK_STATE_SEALED, 4096);
  SdLogger log;
  log.fd_ = -1;
  log.mounted_ = false;
  log.card_fill = 2;
  log.collection_.configure(90);
  failed_opens = 1;
  open_error = EACCES;
  log.setup_mount();
  CHECK(!log.mounted_);
  CHECK_EQ(open_calls, 1u);
  CHECK(unlink_names.empty());
  CHECK_EQ(live_card_files(), 1u);
}

TEST(sdl_open_retries_after_space_reclaim_at_rotation) {
  for (const int error : {EACCES, ENOSPC}) {
    reset_fakes();
    card_files.emplace();
    add_card_chunk(1, ChunkState::CHUNK_STATE_SEALED, 4096);
    add_card_chunk(2, ChunkState::CHUNK_STATE_CONFIRMED, 2048);
    SdLogger log;
    log.fd_ = -1;
    log.collection_.configure(90);
    CHECK(log.scan_next_seq_());
    add_card_chunk(2, ChunkState::CHUNK_STATE_SEALED, 2048);
    failed_opens = 1;
    open_error = error;
    CHECK(log.open_next_file_());
    CHECK_EQ(open_calls, 2u);
    CHECK(unlink_names == std::vector<std::string>({"L0000002.UPL", "L0000002.LOG"}));
    CHECK(find_card_file("/L0000002.LOG") == card_files->end());
    CHECK(log.collection_.is_servable(1));
    CHECK_EQ(log.collection_.discarded_chunks(), 0u);
    CHECK_EQ(sd_glue_test_health::count_logs("directory or card is full"), 1u);
  }
}

TEST(sdl_open_bounds_space_reclaims_and_keeps_retention_guards) {
  for (const bool full_index : {false, true}) {
    for (const bool retention : {false, true}) {
      reset_fakes();
      card_files.emplace();
      SdLogger log;
      log.fd_ = -1;
      if (retention)
        log.collection_.configure(90);
      const uint32_t chunks = full_index ? SD_LOG_MAX_CHUNKS : 12;
      for (uint32_t seq = 0; seq < chunks; ++seq) {
        CHECK(log.collection_.add(seq, 4096, ChunkState::CHUNK_STATE_CONFIRMED));
        add_card_chunk(seq, ChunkState::CHUNK_STATE_CONFIRMED, 4096);
      }
      log.seq_ = chunks;
      open_error = EACCES;
      failed_opens = 20;
      CHECK(!log.open_next_file_());
      CHECK(log.fd_ < 0);
      CHECK_EQ(open_calls, retention ? 9u : 1u);
      CHECK_EQ(unlink_names.size(), retention ? 16u : 0u);
      CHECK_EQ(sd_glue_test_health::count_logs("directory or card is full"), retention ? 1u : 0u);
    }
  }
}

TEST(sdl_mount_retention_keeps_newest_indexed_chunk) {
  reset_fakes();
  SdLogger log;
  log.collection_.configure(80);
  log.reclaim_victims = true;
  CHECK(log.collection_.add(9, 512, ChunkState::CHUNK_STATE_CONFIRMED));
  CHECK(log.collection_.add(8, 512, ChunkState::CHUNK_STATE_CONFIRMED));
  CHECK(log.collection_.add(7, 512, ChunkState::CHUNK_STATE_SEALED));
  log.retention_at_mount_();
  CHECK_EQ(log.collection_.count(), 2u);
  CHECK(log.collection_.find(9) != nullptr);
  CHECK(log.collection_.find(7) != nullptr);
  CHECK_EQ(std::count(events.begin(), events.end(), "discard"), 1);
}

TEST(sdl_retention_skips_failed_unlink_within_tier) {
  reset_fakes();
  SdLogger log;
  log.collection_.configure(80);
  log.reclaim_victims = true;
  log.unlink_failure_seq = 7;
  CHECK(log.collection_.add(6, 512, ChunkState::CHUNK_STATE_SEALED));
  CHECK(log.collection_.add(7, 512, ChunkState::CHUNK_STATE_CONFIRMED));
  CHECK(log.collection_.add(8, 512, ChunkState::CHUNK_STATE_CONFIRMED));
  CHECK(log.discard_retention_victim_(100));
  CHECK(log.collection_.find(8) == nullptr);
  CHECK(!log.discard_retention_victim_(100));
  CHECK(log.collection_.find(6) != nullptr);
  CHECK(log.collection_.find(7) != nullptr);
  CHECK(!log.collection_.find(7)->serving);
  CHECK_EQ(std::count(events.begin(), events.end(), "discard"), 3);
}

TEST(sdl_card_full_syncs_at_entry_on_cadence_and_at_emergency_close) {
  reset_fakes();
  SdLogger log;
  log.collection_.configure(80);
  log.commit_line_(512);
  write_result = -1;
  injected_write_errno = ENOSPC;
  CHECK(!log.flush_block_(false));
  CHECK(events == std::vector<std::string>({"write", "fsync"}));
  unsigned passes = 0;
  wait_hook = [&] {
    if (++passes == 1) {
      timer_us = 2000000;
    } else {
      CHECK_EQ(std::count(events.begin(), events.end(), "fsync"), 2);
      CHECK_EQ(log.block_.pending(), 512u);
      log.dying_ = true;
    }
  };
  log.writer_loop_();
  CHECK_EQ(passes, 2u);
  CHECK_EQ(std::count(events.begin(), events.end(), "fsync"), 3);
  CHECK_EQ(write_lengths.size(), 1u);
}

TEST(sdl_card_full_hold_updates_status_and_warning) {
  reset_fakes();
  SdLogger log;
  log.collection_.configure(80);
  log.commit_line_(512);
  write_result = -1;
  injected_write_errno = ENOSPC;
  CHECK(!log.flush_block_(false));
  CHECK(log.get_card_full_hold());
  log.loop();
  CHECK(log.warning);

  timer_us = 5000000;
  write_result.reset();
  CHECK(log.flush_block_(false));
  CHECK(!log.get_card_full_hold());
  log.loop();
  CHECK(!log.warning);
}

TEST(sdl_card_full_retries_same_block_after_discard) {
  reset_fakes();
  SdLogger log;
  log.collection_.configure(80);
  log.reclaim_victims = true;
  CHECK(log.collection_.add(7, 512, ChunkState::CHUNK_STATE_SEALED));
  std::memset(log.block_.cursor(), 'a', 512);
  log.commit_line_(512);
  write_result = -1;
  injected_write_errno = ENOSPC;
  write_hook = [&] {
    if (log.collection_.count() == 0)
      write_result.reset();
  };
  CHECK(log.flush_block_(false));
  CHECK_EQ(log.card_full_holds_.load(), 0u);
  CHECK_EQ(log.write_lost_.load(), 0u);
  CHECK(log.mounted_);
  CHECK_EQ(closed, 0);
  CHECK(write_lengths == std::vector<size_t>({512, 512}));
  CHECK(written_bytes == std::string(512, 'a'));
}

TEST(sdl_card_full_holds_final_rotation_flush_until_retention_cadence) {
  reset_fakes();
  SdLogger log;
  log.collection_.configure(80);
  log.reclaim_victims = true;
  std::memset(log.block_.cursor(), 'a', 512);
  log.commit_line_(512);
  write_result = -1;
  injected_write_errno = ENOSPC;
  log.rotate_file_();
  CHECK(log.close_flush_pending_);
  CHECK(log.held_write_len_ > 512u);
  CHECK_EQ(log.card_full_holds_.load(), 1u);
  CHECK_EQ(closed, 0);
  const std::string held(log.block_.data(), log.block_.pending());
  CHECK(log.push_record(LogRecord{}));
  unsigned passes = 0;
  wait_hook = [&] {
    if (++passes == 1) {
      CHECK_EQ(write_lengths.size(), 1u);
      CHECK_EQ(log.tail_.load(), 0u);
      CHECK_EQ(std::count(events.begin(), events.end(), "fsync"), 1);
      CHECK(log.collection_.add(7, 512, ChunkState::CHUNK_STATE_SEALED));
      write_result.reset();
      timer_us = 5000000;
    } else {
      CHECK_EQ(log.held_write_len_, 0u);
      CHECK_EQ(log.card_full_hold_ms_.load(), 5000u);
      CHECK_EQ(log.reopens, 1);
      CHECK(written_bytes == held);
      log.fd_ = -1;
      log.dying_ = true;
    }
  };
  log.writer_loop_();
  CHECK_EQ(passes, 2u);
  CHECK_EQ(std::count(events.begin(), events.end(), "discard"), 1);
}

TEST(sdl_card_full_with_retention_off_stops_without_recovery) {
  reset_fakes();
  SdLogger log;
  log.recovery_.configure(1000, 30000, 0);
  log.commit_line_(512);
  write_result = -1;
  injected_write_errno = ENOSPC;
  spi_commands = 1;
  CHECK(!log.flush_block_(false));
  CHECK(!log.mounted_);
  CHECK(!log.recovery_.armed());
  CHECK_EQ(log.card_full_holds_.load(), 0u);
  CHECK_EQ(sd_glue_test_health::count_logs("card full (retention off)"), 1u);
}

TEST(sd_failed_flush) {
  for (bool rotate : {true, false}) {
    reset_fakes();
    SdLogger log;
    log.commit_line_(512);
    write_result = -1;
    if (rotate)
      log.rotate_file_();
    else
      log.sync_file_();
    CHECK(!log.mounted_);
    CHECK_EQ(log.reopens, 0);
    CHECK_EQ(log.seq_.load(), 0u);
    CHECK_EQ(closed, 1);
    CHECK(std::find(events.begin(), events.end(), "fsync") == events.end());
  }
}

TEST(sd_gap_retry) {
  reset_fakes();
  SdLogger log;
  log.owe_gap_({1, 200, 3, 3});
  CHECK(log.collection_.add(7, 300, ChunkState::CHUNK_STATE_SEALED));
  CHECK(log.collection_.discard(7));
  log.write_drop_markers_(0);
  write_result = -1;
  CHECK(!log.flush_block_(true));
  CHECK_EQ(log.gap_owed_.chunks, 2u);
  write_result.reset();
  CHECK(log.try_recover_());
  log.write_drop_markers_(1);
  CHECK(log.flush_block_(true));
  log.write_drop_markers_(2);
  CHECK_EQ(log.block_.pending(), 0u);
  CHECK(written_bytes.find(",2,500,3,7\n") != std::string::npos);
}

TEST(sd_mount_modes) {
  for (int mode : {0, 1, 2}) {
    reset_fakes();
    SdLogger log;
    log.fd_ = -1;
    log.mounted_ = false;
    log.writable = mode != 0;
    log.open_next_ok = mode == 2;
    log.recovery_.configure(1000, 30000, 0);
    log.setup_mount();
    CHECK_EQ(log.mounted_.load(), mode == 2);
    CHECK_EQ(log.recovery_.armed(), mode == 1);
    CHECK_EQ(log.reopens, mode == 0 ? 0 : 1);
    CHECK_EQ(log.card_ == nullptr, mode == 1);
    if (mode == 1) {
      CHECK(!log.try_recover_());
      CHECK(log.card_ == nullptr);
      CHECK_EQ(unmounted, 2);
      log.open_next_ok = true;
      CHECK(log.try_recover_());
      CHECK(log.mounted_);
    }
  }
}

TEST(sd_retry_limit) {
  for (bool readonly : {false, true}) {
    reset_fakes();
    SdLogger log;
    log.mounted_ = false;
    log.fd_ = -1;
    log.card_ = nullptr;
    log.recovery_.configure(1000, 30000, 2);
    log.recovery_.configure_reset(true, 2000, 10000);
    log.recovery_.arm(0);
    log.mount_result = false;
    log.writable = false;
    log.reset_result.reached = CardResetStep::CARD_RESET_STEP_STATUS;
    log.reset_result.status_valid = true;
    log.reset_result.outcome = CardResetOutcome::CARD_RESET_OUTCOME_IDLE;
    int passes = 0;
    wait_hook = [&] {
      timer_us += 4000000;
      if (log.recovery_.attempts() == 1)
        log.mount_result = readonly;
      if (++passes > 5) {
        CHECK_EQ(log.recovery_.exhausted(), !readonly);
        log.dying_ = true;
      }
    };
    log.writer_loop_();
    CHECK_EQ(std::count(events.begin(), events.end(), "mount_no_format"), 2);
    CHECK_EQ(log.reset_budgets.size(), 1u);
    CHECK_EQ(log.reopens, 0);

    CHECK_EQ(sd_glue_test_health::count_logs(readonly ? "card recovered read-only" : "card recovery gave up"), 1u);
  }
}

TEST(sd_debug_freeze_polls_for_shutdown_without_notification) {
  reset_fakes();
  SdLogger log;
  log.debug_writer_freeze_requested_ = true;
  wait_hook = [&] { log.dying_ = true; };
  log.debug_freeze_writer_();
  CHECK_EQ(last_notify_wait_ms, WRITER_POLL_MS);
  CHECK_EQ(notifications.load(), 0);
  CHECK(!log.debug_writer_frozen_);
}

TEST(sd_freeze_failures) {
  for (int mode : {0, 1, 2}) {
    reset_fakes();
    SdLogger log;
    log.debug_writer_freeze_requested_ = true;
    fsync_result = mode == 0 ? -1 : 0;
    log.open_next_ok = mode == 2;
    wait_hook = [&] {
      CHECK(log.debug_writer_frozen_);
      log.debug_writer_freeze_requested_ = false;
    };
    log.debug_freeze_writer_();
    CHECK_EQ(log.reopens, mode == 0 ? 0 : 1);
    CHECK_EQ(log.mounted_.load(), mode == 2);
    CHECK(!log.debug_writer_frozen_);
  }
}

TEST(sd_scan_failure_refuses_append) {
  for (auto fault : {ScanFault::OPEN, ScanFault::READ}) {
    reset_fakes();
    SdLogger log;
    log.mounted_ = false;
    log.fd_ = -1;
    log.recovery_.configure(1000, 30000, 0);
    scan_fault = fault;
    log.setup_mount();
    log.publish_runtime_status_();
    CHECK_EQ(log.reopens, 0);
    CHECK(!log.mounted_);
    CHECK(log.card_ == nullptr);
    CHECK(log.recovery_.armed());
    CHECK_EQ(std::string(log.recovery_state_pub_.load()), std::string("retrying"));
    CHECK(!log.try_recover_());
    CHECK_EQ(log.collection_.count(), 0);
    CHECK_EQ(log.reopens, 0);
    scan_fault = ScanFault::NONE;
    CHECK(log.try_recover_());
    CHECK_EQ(log.seq_.load(), 42u);
    CHECK_EQ(log.reopens, 1);
  }
}

TEST(sd_retrying_clears_previous_scan_failure) {
  reset_fakes();
  SdLogger log;
  log.mounted_ = false;
  log.fd_ = -1;
  log.recovery_.configure(1000, 30000, 2);
  scan_fault = ScanFault::READ;
  log.setup_mount();
  // First retry fails before reaching the scan. The final retry fails mid-scan.
  log.mount_result = false;
  timer_us = 1000000;
  unsigned passes = 0;
  wait_hook = [&] {
    if (++passes == 1) {
      CHECK(log.recovery_.armed());
      CHECK_EQ(std::string(log.recovery_state_pub_.load()), std::string("retrying"));
      CHECK(log.card_failure_ == nullptr);
      log.mount_result = true;
      timer_us += 2000000;
    } else {
      CHECK(log.recovery_.exhausted());
      CHECK_EQ(log.recovery_.attempts(), 2u);
      CHECK_EQ(std::string(log.recovery_state_pub_.load()), std::string("exhausted"));
      log.dying_ = true;
    }
  };
  log.writer_loop_();
  CHECK_EQ(passes, 2u);
  CHECK_EQ(log.reopens, 0);
}

TEST(sd_failed_format_restarts_recovery) {
  for (auto fault : {ScanFault::NONE, ScanFault::OPEN, ScanFault::READ, ScanFault::CLOSE}) {
    reset_fakes();
    SdLogger log;
    create_result = pdPASS;
    log.recovery_.configure(1000, 30000, 0);
    log.confine_format_in_progress_ = true;
    log.writer_stopped_ = true;
    log.writer_task_ = nullptr;
    log.fd_ = -1;
    log.unmount_card_();
    scan_fault = fault;
    log.mount_result = fault != ScanFault::NONE;
    log.format_remount();
    CHECK_EQ(log.reopens, 0);
    CHECK(log.card_ == nullptr);
    CHECK(!log.mounted_);
    CHECK(log.writer_task_.load() != nullptr);
    CHECK(!log.writer_stopped_);
    CHECK(log.format_writer_state_ == SdLogger::FormatWriterState::FORMAT_WRITER_STATE_IDLE);
    CHECK(!log.confine_format_in_progress_);
    CHECK(log.warning);
    CHECK(log.recovery_.armed());
    log.publish_runtime_status_();
    const std::string reason = fault == ScanFault::NONE ? "format_failed" : "scan_failed";
    CHECK_EQ(std::string(log.card_failure_), reason);
    CHECK_EQ(std::string(log.recovery_state_pub_.load()), std::string("retrying"));
    scan_fault = ScanFault::NONE;
    log.mount_result = false;
    timer_us += 1000000;
    wait_hook = [&] {
      if (!log.mount_result) {
        CHECK(log.card_failure_ == nullptr);
        CHECK_EQ(std::string(log.recovery_state_pub_.load()), std::string("retrying"));
        log.mount_result = true;
        timer_us += 2000000;
      } else {
        CHECK_EQ(std::string(log.recovery_state_pub_.load()), std::string("idle"));
        log.dying_ = true;
      }
    };
    log.writer_loop_();
    CHECK_EQ(log.reopens, 1);
  }
}

TEST(sd_format_parks_and_resumes_the_same_static_writer) {
  for (bool cancel : {false, true}) {
    reset_fakes();
    SdLogger log;
    create_result = pdPASS;
    log.setup_writer();
    auto writer = log.writer_task_.load();
    CHECK(writer != nullptr);
    log.confine_format_in_progress_ = true;
    log.format_writer_state_ = SdLogger::FormatWriterState::FORMAT_WRITER_STATE_REQUESTED;
    wait_hook = [&] {
      if (log.format_writer_state_ == SdLogger::FormatWriterState::FORMAT_WRITER_STATE_PARKED) {
        CHECK_EQ(log.writer_task_.load(), writer);
        CHECK(!log.writer_stopped_);
        CHECK(written_bytes.find(",confine-format\n") != std::string::npos);
        if (cancel) {
          log.format_writer_state_ = SdLogger::FormatWriterState::FORMAT_WRITER_STATE_IDLE;
        } else {
          log.mounted_ = false;
          log.unmount_card_();
          log.format_remount();
          CHECK(log.mounted_);
          CHECK(!log.confine_format_in_progress_);
        }
      } else {
        CHECK_EQ(log.reopens, 1);
        CHECK_EQ(log.writer_task_.load(), writer);
        log.dying_ = true;
      }
    };
    log.writer_loop_();
    CHECK_EQ(writer_creations, 1u);
    CHECK(log.writer_stopped_);
  }
}

TEST(sd_index_stall_returns_busy_and_writer_keeps_waiting) {
  reset_fakes();
  SdLogger log;
  std::atomic<bool> locked{false};
  std::thread holder([&] {
    std::lock_guard lock(log.index_mutex);
    locked = true;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    while (semaphore_timeouts.load() < 3 && std::chrono::steady_clock::now() < deadline)
      std::this_thread::yield();
  });
  while (!locked)
    std::this_thread::yield();
  uint32_t bytes;
  bool busy = false;
  ChunkState state = ChunkState::CHUNK_STATE_NONE;
  const bool granted = log.collection_begin_serve(7, &bytes, &state, &busy);
  // One handler timeout, then at least two writer timeouts in a single episode.
  {
    IndexLock lock(log.index_mux_, log.index_lock_stalls_);
    log.collection_.add(7, 42, ChunkState::CHUNK_STATE_SEALED);
  }
  holder.join();
  CHECK(!granted);
  CHECK(busy);
  CHECK_EQ(log.index_lock_stalls_.load(), 2u);
  CHECK_EQ(logs.size(), 2u);
  CHECK(log.collection_begin_serve(7, &bytes, &state, &busy));
  CHECK_EQ(bytes, 42u);
  CHECK(!busy);
}

TEST(sd_collection_snapshot_and_status_share_the_sealed_index) {
  reset_fakes();
  SdLogger log;
  CHECK(log.collection_.add(7, 42, ChunkState::CHUNK_STATE_SEALED));
  CHECK(log.collection_.add(8, 24, ChunkState::CHUNK_STATE_CONFIRMED));
  CHECK(log.collection_.add(9, 73, ChunkState::CHUNK_STATE_OPEN));
  CollectionIndexCursor cursor;
  CollectionIndexPage page;
  CHECK(log.collection_snapshot(cursor, page));
  CHECK_EQ(page.count, 1);
  CHECK_EQ(page.chunks[0].seq, 7u);
  CHECK_EQ(page.chunks[0].bytes, 42u);
  uint32_t sealed = 0, confirmed = 0, discarded, oldest;
  uint64_t discarded_bytes;
  bool has_oldest;
  CHECK(log.collection_status(&sealed, &confirmed, &discarded, &discarded_bytes, &has_oldest, &oldest));
  CHECK_EQ(sealed, 1u);
  CHECK_EQ(confirmed, 1u);
  CHECK(has_oldest);
  CHECK_EQ(oldest, 7u);
}

TEST(sd_serve_index_pages_in_insertion_order_with_sparse_sealed_entries) {
  reset_fakes();
  SdLogger log;
  CollectionServer server{&log};
  for (uint32_t i = 0; i < CollectionIndexPage::CAPACITY; i++)
    CHECK(log.collection_.add(i, i, ChunkState::CHUNK_STATE_CONFIRMED));
  CHECK(log.collection_.add(99, 123, ChunkState::CHUNK_STATE_SEALED));
  CHECK(log.collection_.add(40, 456, ChunkState::CHUNK_STATE_SEALED));

  httpd_req_t req;
  CHECK_EQ(server.serve_index_(&req), ESP_OK);
  CHECK(req.terminated);
  CHECK(
      req.body ==
      R"({"device":"host","chunks":[{"name":"L0000099.LOG","seq":99,"bytes":123},{"name":"L0000040.LOG","seq":40,"bytes":456}]})");
}

TEST(sd_serve_index_rejects_first_and_later_page_timeouts) {
  reset_fakes();
  SdLogger log;
  CollectionServer server{&log};
  for (uint32_t i = 0; i <= CollectionIndexPage::CAPACITY; i++)
    CHECK(log.collection_.add(i, i, ChunkState::CHUNK_STATE_SEALED));

  httpd_req_t busy;
  force_index_timeout = true;
  CHECK_EQ(server.serve_index_(&busy), ESP_OK);
  force_index_timeout = false;
  CHECK(busy.status == "503 Service Unavailable");
  CHECK(busy.body == R"({"error":"index busy"})");

  httpd_req_t partial;
  partial.on_chunk = [] { force_index_timeout = true; };
  CHECK_EQ(server.serve_index_(&partial), ESP_OK);
  force_index_timeout = false;
  CHECK(partial.terminated);
  CHECK(partial.body.find(R"("seq":31)") != std::string::npos);
  CHECK(partial.body.find(R"("seq":32)") == std::string::npos);
  CHECK(partial.body.find("]}") == std::string::npos);
}

TEST(sd_collection_snapshot_rejects_a_shifted_cursor) {
  reset_fakes();
  SdLogger log;
  CollectionIndexCursor cursor;
  CollectionIndexPage page;
  for (uint32_t i = 0; i <= CollectionIndexPage::CAPACITY; i++)
    CHECK(log.collection_.add(i, i, ChunkState::CHUNK_STATE_SEALED));
  CHECK(log.collection_snapshot(cursor, page));
  CHECK_EQ(page.count, CollectionIndexPage::CAPACITY);
  CHECK(log.collection_.remove(0));
  CHECK(!log.collection_snapshot(cursor, page));
}

TEST(sd_stats_registers_only_a_nonzero_interval) {
  reset_fakes();
  SdLogger log;
  log.setup_stats();
  CHECK(!log.stats_callback);
  log.stats_log_interval_ms_ = 3500;
  log.setup_stats();
  CHECK_EQ(log.scheduled_ms, 3500u);
  CHECK(static_cast<bool>(log.stats_callback));
  if (log.stats_callback)
    log.stats_callback();
  CHECK_EQ(sd_glue_test_health::count_logs("records="), 1u);
  log.loop();
  CHECK_EQ(sd_glue_test_health::count_logs("records="), 1u);
}

TEST(sd_stall_warning_reports_suppressed_events_after_one_second) {
  StallWarning warning;
  uint32_t suppressed = UINT32_MAX;
  CHECK(warning.allow(100, &suppressed));
  CHECK_EQ(suppressed, 0u);
  CHECK(!warning.allow(200, &suppressed));
  CHECK(!warning.allow(1000099, &suppressed));
  CHECK(warning.allow(1000100, &suppressed));
  CHECK_EQ(suppressed, 2u);
}

TEST(sd_confirm_defer) {
  reset_fakes();
  SdLogger log;
  using Result = SdLogger::ConfirmResult;
  CHECK(log.collection_confirm(5) == Result::CONFIRM_RESULT_NOT_TRACKED);
  CHECK(log.collection_.add(5, 23, ChunkState::CHUNK_STATE_SEALED));
  log.serving_open_ = false;
  CHECK(log.collection_confirm(5) == Result::CONFIRM_RESULT_BUSY);
  log.serving_open_ = true;
  log.confirm_q_ = nullptr;
  CHECK(log.collection_confirm(5) == Result::CONFIRM_RESULT_BUSY);
  CHECK(log.collection_.find(5)->state == ChunkState::CHUNK_STATE_SEALED);
  log.confirm_q_ = &log.queue;
  CHECK(log.collection_confirm(5) == Result::CONFIRM_RESULT_CONFIRMED);
  CHECK(log.collection_.mark_serving(5));
  log.drain_confirms_();
  CHECK_EQ(log.queue.values.size(), 1u);
  CHECK(rename_from.empty());
  log.collection_.clear_serving(5);
  log.fd_ = -1;
  log.drain_confirms_();
  CHECK_EQ(log.queue.values.size(), 1u);
  log.fd_ = 10;
  log.queue.receive_ok = false;
  log.drain_confirms_();
  CHECK(!log.collection_.is_serving(5));
  CHECK_EQ(log.queue.values.size(), 1u);
  log.mount_generation_++;
  log.drain_confirms_();
  CHECK_EQ(log.queue.values.size(), 1u);
  CHECK(rename_from.empty());
  log.queue.receive_ok = true;
  log.mount_generation_--;
  log.collection_.clear();
  CHECK(log.collection_.add(5, 0, ChunkState::CHUNK_STATE_OPEN));
  log.drain_confirms_();
  CHECK(log.queue.values.empty());
  CHECK(rename_from.empty());
}

TEST(sd_fill_failure) {
  reset_fakes();
  SdLogger log;
  log.collection_.configure(80);
  log.fill_ok = false;
  CHECK(log.collection_.add(3, 100, ChunkState::CHUNK_STATE_SEALED));
  log.retention_pass_();
  CHECK(log.mounted_);
  CHECK(!log.collection_.is_serving(3));
  CHECK_EQ(std::count(events.begin(), events.end(), "discard"), 0);
  log.fill_ok = true;
  log.retention_pass_();
  CHECK(log.collection_.is_serving(3));
  log.retention_pass_();
  CHECK_EQ(std::count(events.begin(), events.end(), "discard"), 1);
}

TEST(sd_geometry_io) {
  for (int bad : {0, 1}) {
    reset_fakes();
    partition_fixture();
    failed_lba = bad;
    SdLogger log;
    uint32_t first = 99, count = 88;
    RawFat32Geometry g{};
    char error[128]{};
    CHECK(!mounted_volume_bounds(log.card_, &first, &count));
    CHECK_EQ(first, 99u);
    CHECK_EQ(count, 88u);
    CHECK(!load_raw_fat32_geometry(log.card_, &g, error, sizeof(error)));
    CHECK(std::string(error).find("LBA " + std::to_string(bad)) != std::string::npos);
    log_fat_geometry(log.card_);
    CHECK_EQ(sd_glue_test_health::count_logs(bad ? "LBA 2" : "LBA 0 failed"), 1u);
    uint8_t sector[512]{};
    CHECK(!log.collection_raw_read_sector(bad, sector, error, sizeof(error)));
    failed_lba = -1;
    CHECK(log.collection_raw_read_sector(2, sector, error, sizeof(error)));
    CHECK_BYTES(sector, sectors[2], 512);
  }
}

TEST(sd_geometry_bounds) {
  reset_fakes();
  partition_fixture();
  sdmmc_card_t card;
  uint32_t first = 0, count = 0;
  RawFat32Geometry g{};
  char error[128]{};
  CHECK(!load_raw_fat32_geometry(nullptr, &g, error, sizeof(error)));
  CHECK(std::strstr(error, "not mounted") != nullptr);
  card.csd.sector_size = 1024;
  CHECK(!load_raw_fat32_geometry(&card, &g, error, sizeof(error)));
  CHECK(!mounted_volume_bounds(&card, &first, &count));
  log_fat_geometry(&card);
  CHECK(sector_reads.empty());
  card.csd.sector_size = 512;
  sectors[0][454] = 0;
  sectors[2][13] = 0;
  CHECK(!mounted_volume_bounds(&card, &first, &count));
  CHECK(!load_raw_fat32_geometry(&card, &g, error, sizeof(error)));
  CHECK(std::strstr(error, "no readable") != nullptr);
  log_fat_geometry(&card);
  CHECK_EQ(sd_glue_test_health::count_logs("could not find a readable BPB"), 1u);
  partition_fixture();
  std::memcpy(sectors[0], sectors[2], 512);
  sectors[0][12] = 4;
  CHECK(!mounted_volume_bounds(&card, &first, &count));
  sectors[0][12] = 2;
  card.csd.capacity = 99;
  CHECK(!mounted_volume_bounds(&card, &first, &count));
  card.csd.capacity = 100;
  CHECK(mounted_volume_bounds(&card, &first, &count));
  CHECK_EQ(count, 100u);
  CHECK(load_raw_fat32_geometry(&card, &g, error, sizeof(error)));
  CHECK_EQ(g.volume_lba, 0u);
}

TEST(sd_unmount_error) {
  reset_fakes();
  SdLogger log;
  unmount_result = -1;
  log.unmount_card_();
  CHECK_EQ(log.last_unmount_err_, -1);
  CHECK_EQ(log.unmounts_ok_, 0u);
  CHECK_EQ(sd_glue_test_health::count_logs("unmount failed"), 1u);
  CHECK(log.card_ == nullptr);
  CHECK(!log.spi_bus_ok_);
}

TEST(sd_drop_flush_failure) {
  reset_fakes();
  SdLogger log;
  write_result = -1;
  for (unsigned i = 1; i <= 100; i++) {
    log.card_dropped_ = i;
    log.write_drop_markers_(i);
  }
  log.sync_file_();
  CHECK(!log.mounted_);
  CHECK_EQ(log.marked_card_dropped_, 0u);
  CHECK_EQ(log.marked_write_lost_, 0u);
  CHECK(written_bytes.empty());
  write_result.reset();
  CHECK(log.try_recover_());
  log.write_drop_markers_(200);
  CHECK(log.flush_block_(true));
  const auto total = std::to_string(log.card_dropped_.load());
  CHECK(written_bytes.find(",card," + total + "," + total + "\n") != std::string::npos);
}

TEST(sd_sync_stall) {
  reset_fakes();
  SdLogger log;
  sync_hook = [] { timer_us += 5000000; };
  log.sync_file_();
  CHECK_EQ(sd_glue_test_health::count_logs("fsync() held"), 1u);
  CHECK(log.mounted_);
  sync_hook = {};
  fsync_result = -1;
  log.recovery_.configure(1000, 30000, 0);
  log.sync_file_();
  CHECK(!log.mounted_);
  CHECK(log.recovery_.armed());
  CHECK_EQ(closed, 1);
}

TEST(sd_clock_restate) {
  for (bool text : {true, false}) {
    reset_fakes();
    SdLogger log;
    log.clock_bytes_since_ = SD_LOG_CLOCK_RESTATE_BYTES - 1;
    if (text) {
      log.texts[0] = TextRecord{};
      log.texts[0].len = 1;
      log.texts[0].buf[0] = 'q';
      log.text_head_ = 1;
    } else {
      log.text_ring_ = nullptr;
      CHECK(log.push_record(LogRecord{}));
    }
    wait_hook = [&] {
      // Check before close_file_() makes its own final clock statement.
      CHECK_EQ(std::count(events.begin(), events.end(), "clock"), 1);
      log.dying_ = true;
    };
    log.writer_loop_();
    CHECK_EQ(log.records_written_.load(), text ? 0u : 1u);
    if (text)
      CHECK(written_bytes.find("q\n") != std::string::npos);
  }
}

TEST(sd_drop_no_room) {
  reset_fakes();
  SdLogger log;
  log.commit_line_(log.block_.room());
  log.card_dropped_ = 3;
  write_result = -1;
  log.write_drop_markers_(0);
  CHECK(!log.mounted_);
  CHECK_EQ(log.marked_card_dropped_, 0u);
  CHECK_EQ(log.block_.pending(), 0u);
  CHECK_EQ(log.card_dropped_.load(), 3u);
}

TEST(sd_disabled_tap) {
  reset_fakes();
  SdLogger log;
  log.port.enabled = false;
  delay_hook = [&] { log.dying_ = true; };
  log.tap_drain_loop_();
  CHECK_EQ(log.card_dropped_.load(), 0u);
  CHECK_EQ(log.can_taps_[0].drained.load(), 0u);
  CHECK_EQ(sleeps.size(), 1u);
}

TEST(sd_status_without_card) {
  reset_fakes();
  SdLogger log;
  log.mounted_ = false;
  log.collection_server_pending_ = true;
  log.loop();
  log.loop();
  CHECK(log.warning);
  CHECK_EQ(std::count(events.begin(), events.end(), "server_start"), 1);
}

TEST(sd_calibrated_rail) {
  SdLogger log;
  log.adc_cali_ = &log;
  // The fake returns the sample in millivolts. The uncalibrated formula would trip at this voltage.
  CHECK_EQ(log.vcc_rail_volts_(3000), 12.0f);
}

namespace action_test {
using std::optional;
template<typename... Ts> struct Action {
  virtual void play(const Ts &...) = 0;
};
struct SdLogger {
  uint8_t bytes[8]{};
  uint8_t len{0};
  uint8_t flags{0};
  void log_frame(uint8_t, uint32_t, uint8_t f, const uint8_t *data, uint8_t size) {
    flags = f;
    len = size;
    std::memcpy(bytes, data, size);
  }
};
struct CanId {
  uint32_t value() const { return 1; }
};
#define TEMPLATABLE_VALUE(type, name) CanId name##_;
#include "sd_logger_action.inc"
#undef TEMPLATABLE_VALUE
}  // namespace action_test

TEST(sdl_log_action_static_play_does_not_allocate) {
  action_test::SdLogger sink;
  action_test::LogAction<> action(&sink);
  action.set_data_static({1, 2, 3, 4, 5, 6, 7, 8});
  allocation_count = 0;
  count_allocations = true;
  action.play();
  action.play();
  count_allocations = false;
  CHECK_EQ(allocation_count, 0u);
  CHECK_EQ(sink.len, 8);
  CHECK_EQ(sink.bytes[7], 8);
  CHECK_EQ(sink.flags, 0);
  action.set_data_template([] { return std::vector<uint8_t>(9, 42); });
  action.play();
  CHECK_EQ(sink.len, 8);
  CHECK_EQ(sink.bytes[7], 42);
  CHECK_EQ(sink.flags, REC_FLAG_TRUNCATED);
}

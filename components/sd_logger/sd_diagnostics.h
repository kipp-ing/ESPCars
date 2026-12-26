#pragma once

// The two SD read-path instruments share these small, dependency-free pieces so
// their boundary and ring behaviour can run in tests/host without ESP-IDF.

#ifdef SD_LOGGER_HOST_TEST
#include "sd_logger_host_helpers.h"
#else
#include "esphome/core/defines.h"
#include "esphome/core/progmem.h"
#endif

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace esphome::sd_logger {

static constexpr uint32_t SD_RAW_READ_MAX_SECTORS = 128;
static constexpr uint32_t SD_CHAIN_PAGE_MAX_LINKS = 20;
// A short tail feeds worst_err of a failed write. Classification uses the command counter.
// Increase spi_trace_depth when /sdlog/spitrace needs a longer diagnostic window.
#ifdef SD_LOGGER_SPI_TRACE_DEPTH
static constexpr size_t SD_SPI_TRACE_ENTRIES = SD_LOGGER_SPI_TRACE_DEPTH;
#else
static constexpr size_t SD_SPI_TRACE_ENTRIES = 16;
#endif
// SDMMC/SDSPI raw-sector commands always address these physical 512-byte blocks. FAT may expose
// larger logical sectors, but its BPB itself still resides in the first physical block.
static constexpr size_t SD_LOGGER_CARD_SECTOR_BYTES = 512;
/// FAT VFS files sd_logger may hold at once:
///   1. the writer's append fd (`SdLogger::open_next_file_()`),
///   2. one collection-server chunk read fd (`CollectionServer::serve_chunk_()`),
///   3. one spare VFS opener for diagnostics/future read-only tooling.
/// ESP-IDF's esp_http_server runs one handler task, so the chunk read fd cannot overlap itself even
/// though the socket limit is higher. If the collection server ever becomes multi-tasked, this
/// number must grow with the maximum simultaneous chunk handlers.
/// `opendir()` is not counted either: IDF's FAT VFS allocates a directory object with ff_memalloc()
/// rather than taking one of the mount context's FIL entries.
/// `confine_format()` is deliberately absent: it stops the writer, unmounts the VFS, and uses
/// FatFs directly before remounting, so it is not concurrent with the mounted logger.
static constexpr uint32_t SD_LOGGER_FAT_MAX_FILES = 3;
static constexpr uint32_t SD_LOGGER_FAT_ALLOC_WARN_NUMERATOR = 3;
static constexpr uint32_t SD_LOGGER_FAT_ALLOC_WARN_DENOMINATOR = 1;

inline uint32_t sd_fat_fil_array_bytes(uint32_t fil_size, uint32_t max_files) { return fil_size * max_files; }

inline bool sd_fat_fil_array_is_large(uint32_t fil_array_bytes, uint32_t largest_default_block) {
  return fil_array_bytes > 0 && largest_default_block > 0 &&
         static_cast<uint64_t>(fil_array_bytes) * SD_LOGGER_FAT_ALLOC_WARN_NUMERATOR >=
             static_cast<uint64_t>(largest_default_block) * SD_LOGGER_FAT_ALLOC_WARN_DENOMINATOR;
}

/// Facts gathered when a mount fails. Deliberately no verdict field: ESP_ERR_NO_MEM
/// has three different causes in IDF and only these numbers separate them, so the
/// line reports state and the operator concludes.
struct MountFailureFacts {
  int32_t err;                     ///< esp_err_t the mount returned
  uint32_t free_internal;          ///< heap_caps_get_free_size(MALLOC_CAP_INTERNAL)
  uint32_t largest_block;          ///< heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)
  uint32_t largest_block_default;  ///< heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT) — the pool ff_memalloc()
                                   ///< actually uses
  uint32_t vfs_fil_array_bytes;    ///< sizeof(FIL) * max_files, the visible part of the one VFS-context malloc;
                                   ///< excludes private IDF vfs_fat_ctx_t fixed overhead
  uint32_t fatfs_volume_slots;     ///< FF_VOLUMES: how many mounts can exist at once
  int32_t last_unmount_err;        ///< last esp_vfs_fat_sdcard_unmount() result
  bool last_unmount_skipped;       ///< card_ was null, so no unmount was attempted
  uint32_t mounts_ok;
  uint32_t unmounts_ok;
};

/// Renders the facts in one fixed-order line. Returns snprintf's result.
inline int format_mount_failure(char *out, size_t len, const MountFailureFacts &f) {
  return std::snprintf(out, len,
                       "free=%u B largest_block=%u B largest_block_default=%u B vfs_fil_array=%u B fatfs_slots=%u "
                       "mounts_ok=%u unmounts_ok=%u last_unmount=0x%04X unmount_skipped=%s",
                       static_cast<unsigned>(f.free_internal), static_cast<unsigned>(f.largest_block),
                       static_cast<unsigned>(f.largest_block_default), static_cast<unsigned>(f.vfs_fil_array_bytes),
                       static_cast<unsigned>(f.fatfs_volume_slots), static_cast<unsigned>(f.mounts_ok),
                       static_cast<unsigned>(f.unmounts_ok),
                       // %X wants unsigned int; last_unmount_err is a signed esp_err_t, so this cast is
                       // a reinterpretation of the same bit pattern, not a truncation. On a negative
                       // esp_err_t that renders as the full 8 hex digits (e.g. -1 -> 0xFFFFFFFF), because
                       // %04X is a MINIMUM field width, never a mask — the whole point of the field is to
                       // carry a real error code legibly.
                       static_cast<unsigned>(f.last_unmount_err), f.last_unmount_skipped ? "yes" : "no");
}

/// Worst-case rendered length of format_mount_failure(), excluding the terminating NUL:
/// every %u at 10 digits, last_unmount at its full 8 hex digits, and "yes" (the longer of the
/// two unmount_skipped spellings). MEASURED at 217 on 2026-09-21; the host test re-derives it
/// from the real formatter every run and fails if this drifts, so it cannot go stale silently.
static constexpr size_t SD_MOUNT_FAILURE_LINE_WORST_CASE = 217;

/// What a caller must provide. Lives here, beside the format string, so adding a field to
/// MountFailureFacts cannot silently outgrow a literal at a call site in another file — which
/// is exactly what happened when largest_block_default was added.
static constexpr size_t SD_MOUNT_FAILURE_LINE_BYTES = 256;

static_assert(SD_MOUNT_FAILURE_LINE_BYTES > SD_MOUNT_FAILURE_LINE_WORST_CASE,
              "mount-failure line buffer must hold the worst-case render plus its NUL");

enum class WriteFailureAction : uint8_t {
  WRITE_FAILURE_ACTION_RETRY_RECOVERY,
  WRITE_FAILURE_ACTION_STOP_NO_BUS_TRAFFIC,
  WRITE_FAILURE_ACTION_CARD_FULL,
};

PROGMEM_STRING_TABLE(WriteFailureActionStrings, "retry_recovery", "stop_no_bus_traffic", "card_full");

inline const char *write_failure_action_str(WriteFailureAction action) {
  return WriteFailureActionStrings::get_progmem_str(static_cast<uint8_t>(action), 0);
}

/// The recovery ladder can only repair the layers it touches: card state, SPI device state, VFS
/// registration and a freshly opened FatFs file. If a failed write() did not issue even one SDSPI
/// transaction, the card and block driver were not involved in that failure; the refusal happened
/// inside FatFs/VFS before the ladder's remount work can change the outcome. A real card-gone
/// failure has to be discovered by asking the card something, so it advances the trace and remains
/// recoverable by the existing ladder.
///
/// One refusal without a command does pass by itself: the SD driver found no memory for its bounce buffer. It
/// reaches write() as a plain EIO. It cannot happen while the logger's own buffer exists.
inline WriteFailureAction classify_write_failure(int write_errno, uint32_t spi_commands_issued,
                                                 bool has_bounce_buffer) {
  if (write_errno == ENOSPC)
    return WriteFailureAction::WRITE_FAILURE_ACTION_CARD_FULL;
  return spi_commands_issued == 0 && has_bounce_buffer ? WriteFailureAction::WRITE_FAILURE_ACTION_STOP_NO_BUS_TRAFFIC
                                                       : WriteFailureAction::WRITE_FAILURE_ACTION_RETRY_RECOVERY;
}

enum class CardFullAction : uint8_t {
  CARD_FULL_ACTION_RETRY,
  CARD_FULL_ACTION_HOLD,
  CARD_FULL_ACTION_STOP,
};

inline CardFullAction card_full_action(WriteFailureAction failure, bool retaining, bool reclaimed) {
  if (failure != WriteFailureAction::WRITE_FAILURE_ACTION_CARD_FULL || !retaining)
    return CardFullAction::CARD_FULL_ACTION_STOP;
  return reclaimed ? CardFullAction::CARD_FULL_ACTION_RETRY : CardFullAction::CARD_FULL_ACTION_HOLD;
}

struct RawSectorRequest {
  uint32_t lba{0};
  uint32_t count{1};
};

struct ChainPageRequest {
  char name[13]{};
  uint32_t from{0};
  uint32_t count{SD_CHAIN_PAGE_MAX_LINKS};
};

/// Parse exactly the numeric query parameters used by `/sdlog/raw`. Values are
/// decimal uint32s; an absent count is one sector. Unknown parameters are
/// ignored so a browser cache-buster cannot alter the requested raw read.
inline bool parse_raw_sector_query(const char *query, RawSectorRequest *out) {
  if (query == nullptr || out == nullptr)
    return false;
  bool got_lba = false;
  bool got_count = false;
  RawSectorRequest request{};
  const char *p = query;
  while (*p != '\0') {
    const char *key = p;
    while (*p != '\0' && *p != '=' && *p != '&')
      p++;
    const size_t key_len = static_cast<size_t>(p - key);
    if (*p != '=')
      return false;
    p++;
    const bool is_lba = key_len == 3 && std::memcmp(key, "lba", 3) == 0;
    const bool is_count = key_len == 5 && std::memcmp(key, "count", 5) == 0;
    uint64_t value = 0;
    if (is_lba || is_count) {
      if (*p < '0' || *p > '9')
        return false;
      while (*p >= '0' && *p <= '9') {
        value = value * 10 + static_cast<uint64_t>(*p - '0');
        if (value > 0xFFFFFFFFull)
          return false;
        p++;
      }
    } else {
      while (*p != '\0' && *p != '&')
        p++;
    }
    if (is_lba) {
      if (got_lba)
        return false;
      request.lba = static_cast<uint32_t>(value);
      got_lba = true;
    } else if (is_count) {
      if (got_count)
        return false;
      request.count = static_cast<uint32_t>(value);
      got_count = true;
    }
    if (*p == '\0')
      break;
    if (*p != '&')
      return false;
    p++;
    if (*p == '\0')
      return false;
  }
  if (!got_lba || request.count == 0 || request.count > SD_RAW_READ_MAX_SECTORS)
    return false;
  *out = request;
  return true;
}

/// Parse the bounded page controls for `/sdlog/chain`. `name` remains subject
/// to the component's normal 8.3 chunk-name validation after this transport
/// parser has copied it. An omitted `from` starts at the first link; an omitted
/// `count` returns one fixed-size page.
inline bool parse_chain_page_query(const char *query, ChainPageRequest *out) {
  if (query == nullptr || out == nullptr)
    return false;
  bool got_name = false;
  bool got_from = false;
  bool got_count = false;
  ChainPageRequest request{};
  const char *p = query;
  while (*p != '\0') {
    const char *key = p;
    while (*p != '\0' && *p != '=' && *p != '&')
      p++;
    const size_t key_len = static_cast<size_t>(p - key);
    if (*p != '=')
      return false;
    p++;
    const char *value_start = p;
    while (*p != '\0' && *p != '&')
      p++;
    const size_t value_len = static_cast<size_t>(p - value_start);
    const bool is_name = key_len == 4 && std::memcmp(key, "name", 4) == 0;
    const bool is_from = key_len == 4 && std::memcmp(key, "from", 4) == 0;
    const bool is_count = key_len == 5 && std::memcmp(key, "count", 5) == 0;
    if (is_name) {
      if (got_name || value_len != sizeof(request.name) - 1)
        return false;
      std::memcpy(request.name, value_start, value_len);
      got_name = true;
    } else if (is_from || is_count) {
      if (value_len == 0)
        return false;
      uint64_t value = 0;
      for (size_t i = 0; i < value_len; i++) {
        if (value_start[i] < '0' || value_start[i] > '9')
          return false;
        value = value * 10 + static_cast<uint64_t>(value_start[i] - '0');
        if (value > 0xFFFFFFFFull)
          return false;
      }
      if (is_from) {
        if (got_from)
          return false;
        request.from = static_cast<uint32_t>(value);
        got_from = true;
      } else {
        if (got_count)
          return false;
        request.count = static_cast<uint32_t>(value);
        got_count = true;
      }
    }
    if (*p == '\0')
      break;
    p++;
    if (*p == '\0')
      return false;
  }
  if (!got_name || request.count == 0 || request.count > SD_CHAIN_PAGE_MAX_LINKS)
    return false;
  *out = request;
  return true;
}

struct SdSpiTraceEntry {
  uint32_t seq{0};
  int64_t us{0};
  uint32_t arg{0};
  uint32_t blklen{0};
  uint32_t datalen{0};
  uint32_t flags{0};
  uint32_t response_raw{0};
  uint32_t response{0};
  int32_t err{0};
  int32_t opcode{0};
  char task[9]{};
};

struct SdSpiTraceSummary {
  uint32_t commands{0};
  uint32_t available{0};
  uint32_t missing{0};
  int32_t worst_err{0};
};

/// A lossy append-only ring. Readers snapshot `write_index()` and may observe
/// an overwritten or in-progress tail entry; the sequence in every entry lets
/// the CSV consumer detect either case without making SDSPI wait on a reader.
class SdSpiTraceRing {
 public:
  void append(const SdSpiTraceEntry &entry) {
    const uint32_t seq = this->write_index_.fetch_add(1, std::memory_order_relaxed);
    TraceSlot &slot = this->entries_[seq % SD_SPI_TRACE_ENTRIES];
    uint32_t version = slot.version.load(std::memory_order_relaxed);
    // Never wait on a reader or another appender. If an appender is preempted for an entire
    // ring, leave this ticket missing rather than mix two writers in the same slot.
    if ((version & 1u) != 0 || !slot.version.compare_exchange_strong(version, version + 1, std::memory_order_relaxed))
      return;
    // Publish "writing" before any payload store, including on weakly ordered CPUs.
    std::atomic_thread_fence(std::memory_order_release);
    slot.us_low.store(static_cast<uint32_t>(entry.us), std::memory_order_relaxed);
    slot.us_high.store(static_cast<uint32_t>(static_cast<uint64_t>(entry.us) >> 32), std::memory_order_relaxed);
    slot.arg.store(entry.arg, std::memory_order_relaxed);
    slot.blklen.store(entry.blklen, std::memory_order_relaxed);
    slot.datalen.store(entry.datalen, std::memory_order_relaxed);
    slot.flags.store(entry.flags, std::memory_order_relaxed);
    slot.response_raw.store(entry.response_raw, std::memory_order_relaxed);
    slot.response.store(entry.response, std::memory_order_relaxed);
    slot.err.store(entry.err, std::memory_order_relaxed);
    slot.opcode.store(entry.opcode, std::memory_order_relaxed);
    uint32_t task_low = 0;
    uint32_t task_high = 0;
    std::memcpy(&task_low, entry.task, sizeof(task_low));
    std::memcpy(&task_high, entry.task + sizeof(task_low), sizeof(task_high));
    slot.task_low.store(task_low, std::memory_order_relaxed);
    slot.task_high.store(task_high, std::memory_order_relaxed);
    slot.seq.store(seq, std::memory_order_relaxed);
    slot.version.store(version + 2, std::memory_order_release);
  }

  uint32_t write_index() const { return this->write_index_.load(std::memory_order_relaxed); }
  uint32_t dropped() const {
    const uint32_t baseline = this->clear_index_.load(std::memory_order_relaxed);
    const uint32_t distance = this->write_index() - baseline;
    return distance > SD_SPI_TRACE_ENTRIES ? distance - static_cast<uint32_t>(SD_SPI_TRACE_ENTRIES) : 0;
  }
  uint32_t count(uint32_t write_index) const {
    const uint32_t distance = write_index - this->clear_index_.load(std::memory_order_relaxed);
    return distance < SD_SPI_TRACE_ENTRIES ? distance : static_cast<uint32_t>(SD_SPI_TRACE_ENTRIES);
  }
  uint32_t oldest(uint32_t write_index) const { return write_index - this->count(write_index); }
  SdSpiTraceEntry read(uint32_t seq) const {
    const TraceSlot &slot = this->entries_[seq % SD_SPI_TRACE_ENTRIES];
    // Bounded retries: diagnostics must not stall SDSPI or the HTTP task under continuous writes.
    for (unsigned attempt = 0; attempt < 3; attempt++) {
      const uint32_t before = slot.version.load(std::memory_order_acquire);
      if (before == 0 || (before & 1u) != 0)
        continue;
      SdSpiTraceEntry entry{};
      entry.seq = slot.seq.load(std::memory_order_relaxed);
      const uint64_t us = static_cast<uint64_t>(slot.us_low.load(std::memory_order_relaxed)) |
                          (static_cast<uint64_t>(slot.us_high.load(std::memory_order_relaxed)) << 32);
      entry.us = static_cast<int64_t>(us);
      entry.arg = slot.arg.load(std::memory_order_relaxed);
      entry.blklen = slot.blklen.load(std::memory_order_relaxed);
      entry.datalen = slot.datalen.load(std::memory_order_relaxed);
      entry.flags = slot.flags.load(std::memory_order_relaxed);
      entry.response_raw = slot.response_raw.load(std::memory_order_relaxed);
      entry.response = slot.response.load(std::memory_order_relaxed);
      entry.err = slot.err.load(std::memory_order_relaxed);
      entry.opcode = slot.opcode.load(std::memory_order_relaxed);
      const uint32_t task_low = slot.task_low.load(std::memory_order_relaxed);
      const uint32_t task_high = slot.task_high.load(std::memory_order_relaxed);
      std::memcpy(entry.task, &task_low, sizeof(task_low));
      std::memcpy(entry.task + sizeof(task_low), &task_high, sizeof(task_high));
      entry.task[sizeof(entry.task) - 1] = '\0';
      // Keep the payload loads before the second generation sample. Atomic payload fields
      // make even a rejected copy data-race-free; the generation check makes accepted copies coherent.
      std::atomic_thread_fence(std::memory_order_acquire);
      if (before == slot.version.load(std::memory_order_relaxed))
        return entry;
    }
    SdSpiTraceEntry unavailable{};
    unavailable.seq = seq + 1;  // Always differs, including across uint32_t wrap; CSV readers detect loss.
    return unavailable;
  }
  SdSpiTraceSummary summarize(uint32_t begin, uint32_t end) const {
    SdSpiTraceSummary summary{};
    summary.commands = end - begin;
    const uint32_t limit =
        summary.commands < SD_SPI_TRACE_ENTRIES ? summary.commands : static_cast<uint32_t>(SD_SPI_TRACE_ENTRIES);
    summary.missing = summary.commands - limit;
    for (uint32_t i = 0; i < limit; i++) {
      const uint32_t seq = end - limit + i;
      const SdSpiTraceEntry entry = this->read(seq);
      if (entry.seq != seq) {
        summary.missing++;
        continue;
      }
      summary.available++;
      if (entry.err != 0) {
        const int64_t current =
            summary.worst_err < 0 ? -static_cast<int64_t>(summary.worst_err) : static_cast<int64_t>(summary.worst_err);
        const int64_t candidate = entry.err < 0 ? -static_cast<int64_t>(entry.err) : static_cast<int64_t>(entry.err);
        if (summary.worst_err == 0 || candidate > current)
          summary.worst_err = entry.err;
      }
    }
    return summary;
  }
  void clear() {
    // Clear the display, never the command counter sampled around writer operations.
    this->clear_index_.store(this->write_index(), std::memory_order_relaxed);
  }

 private:
  struct TraceSlot {
    std::atomic<uint32_t> version{0};  // odd: writing; nonzero even: published
    std::atomic<uint32_t> seq{0};
    std::atomic<uint32_t> us_low{0};
    std::atomic<uint32_t> us_high{0};
    std::atomic<uint32_t> arg{0};
    std::atomic<uint32_t> blklen{0};
    std::atomic<uint32_t> datalen{0};
    std::atomic<uint32_t> flags{0};
    std::atomic<uint32_t> response_raw{0};
    std::atomic<uint32_t> response{0};
    std::atomic<int32_t> err{0};
    std::atomic<int32_t> opcode{0};
    std::atomic<uint32_t> task_low{0};
    std::atomic<uint32_t> task_high{0};
  };

  TraceSlot entries_[SD_SPI_TRACE_ENTRIES]{};
  std::atomic<uint32_t> write_index_{0};
  std::atomic<uint32_t> clear_index_{0};
};

/// Writer task stack, in BYTES. On the ESP-IDF RISC-V port `StackType_t` is
/// `uint8_t`, so xTaskCreatePinnedToCore()'s depth argument and
/// uxTaskGetStackHighWaterMark()'s return value are both already in bytes.
static constexpr uint32_t SD_WRITER_STACK_BYTES = 8192;

/// Worst-case depth of writer_trampoline() -> try_recover_() -> mount_card_()
/// -> run_capacity_self_test_() -> sdmmc/sdspi, measured by static call-graph
/// analysis of the flashed ELF (orange-webui-14, IDF 5.5.4, -Os).
static constexpr uint32_t SD_WRITER_STACK_MEASURED_NEED_BYTES = 4816;

/// Below this much free stack the writer says so. One quarter of the budget.
static constexpr uint32_t SD_WRITER_STACK_WARN_FREE_BYTES = 2048;

static_assert(SD_WRITER_STACK_BYTES >= SD_WRITER_STACK_MEASURED_NEED_BYTES + SD_WRITER_STACK_WARN_FREE_BYTES,
              "writer stack must clear its measured worst case by the warn margin");

// Writer-owned; each warning reports how many events it suppressed since the previous line.
class StallWarning {
 public:
  bool allow(int64_t now_us, uint32_t *suppressed) {
    if (now_us < this->next_us_) {
      if (this->suppressed_ != UINT32_MAX)
        ++this->suppressed_;
      return false;
    }
    this->next_us_ = now_us + 1000000;
    *suppressed = this->suppressed_;
    this->suppressed_ = 0;
    return true;
  }

 private:
  int64_t next_us_{0};
  uint32_t suppressed_{0};
};

enum class StackHeadroom : uint8_t { STACK_HEADROOM_OK = 0, STACK_HEADROOM_LOW = 1, STACK_HEADROOM_CRITICAL = 2 };

/// Classify a uxTaskGetStackHighWaterMark() reading (free bytes).
/// CRITICAL: at or below what one more mount attempt would need beyond what has
/// already been used — i.e. free < the warn margin's half. LOW: free below the
/// warn margin. OK otherwise. A reading of 0 is CRITICAL, never OK.
inline StackHeadroom classify_stack_headroom(uint32_t free_bytes) {
  if (free_bytes < SD_WRITER_STACK_WARN_FREE_BYTES / 2)
    return StackHeadroom::STACK_HEADROOM_CRITICAL;
  if (free_bytes < SD_WRITER_STACK_WARN_FREE_BYTES)
    return StackHeadroom::STACK_HEADROOM_LOW;
  return StackHeadroom::STACK_HEADROOM_OK;
}

PROGMEM_STRING_TABLE(StackHeadroomStrings, "ok", "low", "critical");

inline const char *stack_headroom_str(StackHeadroom h) {
  return StackHeadroomStrings::get_progmem_str(static_cast<uint8_t>(h), 0);
}

}  // namespace esphome::sd_logger

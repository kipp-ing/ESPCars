#pragma once

#include <cinttypes>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>

namespace esphome::sd_logger {

/// The complete, additive wire view of `GET /sdlog/status`.
///
/// Kept ESPHome- and IDF-free so the host tests exercise the production JSON
/// formatter, including its no-truncation boundary.
struct StatusFields {
  const char *device;
  uint32_t sealed;
  uint32_t confirmed;
  uint32_t card_percent;
  uint32_t discarded_chunks;
  uint64_t discarded_bytes;
  bool has_oldest_uncollected;
  uint32_t oldest_uncollected;
  uint32_t index_refused;
  uint32_t torn_unsealed;  ///< F2c R3: torn files the boot could not seal (lifetime)
  bool mounted;
  bool degraded;
  const char *capacity;
  uint32_t records;
  uint32_t dropped;
  uint32_t card_dropped;
  uint32_t write_lost;
  uint32_t tap_shutdown_lost;
  uint32_t tap_accepted;
  uint32_t tap_drained;
  uint32_t tap_record_ring_accepted;
  const char *recovery_state;
  uint32_t write_failures;
  const char *last_write_action;
  int32_t last_write_errno;
  int32_t last_write_result;
  uint32_t last_write_offset;
  uint32_t last_write_derived_offset;
  int32_t last_write_lseek_errno;
  uint32_t last_write_committed_end;
  uint32_t last_write_len;
  uint32_t last_write_elapsed_us;
  uint32_t last_write_spi_begin;
  uint32_t last_write_spi_end;
  uint32_t last_write_spi_commands;
  uint32_t last_write_spi_available;
  uint32_t last_write_spi_missing;
  int32_t last_write_spi_worst_err;
  uint32_t last_write_card_sectors;
  uint32_t last_write_volume_first_lba;
  uint32_t last_write_volume_sectors;
  uint32_t last_write_heap_default_free;
  uint32_t last_write_heap_default_largest;
  uint32_t last_write_heap_dma_free;
  uint32_t last_write_heap_dma_largest;
  uint32_t writer_stack_free;  // bytes; 0 == never sampled
  // Added after the fields above so existing positional initialisers stay valid; rendered before
  // writer_stack_free, which stays the last key.
  uint32_t tap_dropped;            ///< CAN RX ISR found a tap ring full (all ports)
  uint32_t text_dropped;           ///< a captured log line found the text ring full
  uint32_t write_lost_text;        ///< text twin of write_lost
  uint32_t vcc_read_failures;      ///< VCC monitor ADC reads that returned no sample
  uint32_t confirm_rename_failed;  ///< confirm renames that failed (not ENOENT)
  uint32_t index_lock_stalls{0};
  bool card_full_hold{false};
  uint32_t card_full_holds{0};
  uint32_t card_full_hold_ms{0};
};

/// `GET /sdlog/status` response buffer (collection_server.cpp). The maximum-value object is 1717 B
/// (tests/host/test_status_json.cpp); the httpd stack has 8 KiB with 2752 B measured in use.
static constexpr size_t SD_LOG_STATUS_BODY_SIZE = 2048;

/// Appends one formatted field to a `format_status_json` result. Counts every append even
/// after truncation, without advancing beyond the caller's buffer, so `total` keeps
/// snprintf's would-have-written length, including for a zero-sized buffer. The format
/// attribute keeps -Wformat checking every call site.
__attribute__((format(printf, 4, 5))) inline void append_status_json(char *out, size_t len, int &total,
                                                                     const char *format, ...) {
  if (total < 0)
    return;
  const size_t offset = static_cast<size_t>(total);
  const bool fits = offset < len;
  va_list args;
  va_start(args, format);
  const int n = vsnprintf(fits ? out + offset : nullptr, fits ? len - offset : 0, format, args);
  va_end(args);
  total = n < 0 ? n : total + n;
}

/// Formats the status response and returns `snprintf`'s result. A card percent
/// above 100 means its fill is not known yet and is intentionally rendered null.
/// The last_write_* facts are absent until write_failures > 0: the action is
/// "none" and the per-failure numeric fields are null rather than sentinel
/// numbers that look like a real offset, errno or heap reading.
inline int format_status_json(char *out, size_t len, const StatusFields &fields) {
  char oldest_text[16] = "null";
  if (fields.has_oldest_uncollected)
    snprintf(oldest_text, sizeof(oldest_text), "%" PRIu32, fields.oldest_uncollected);
  char fill_text[16] = "null";
  if (fields.card_percent <= 100)
    snprintf(fill_text, sizeof(fill_text), "%" PRIu32, fields.card_percent);

  int total = snprintf(out, len,
                       "{\"device\":\"%s\",\"sealed\":%" PRIu32 ",\"confirmed\":%" PRIu32
                       ",\"card_percent\":%s,\"discarded_chunks\":%" PRIu32 ",\"discarded_bytes\":%" PRIu64
                       ",\"oldest_uncollected\":%s,\"index_refused\":%" PRIu32 ",\"torn_unsealed\":%" PRIu32
                       ",\"mounted\":%s,\"degraded\":%s"
                       ",\"capacity\":\"%s\""
                       ",\"records\":%" PRIu32 ",\"dropped\":%" PRIu32 ",\"card_dropped\":%" PRIu32
                       ",\"write_lost\":%" PRIu32 ",\"tap_shutdown_lost\":%" PRIu32 ",\"tap_accepted\":%" PRIu32
                       ",\"tap_drained\":%" PRIu32 ",\"tap_record_ring_accepted\":%" PRIu32
                       ",\"recovery_state\":\"%s\",\"write_failures\":%" PRIu32 ",\"last_write_action\":\"%s\"",
                       fields.device, fields.sealed, fields.confirmed, fill_text, fields.discarded_chunks,
                       fields.discarded_bytes, oldest_text, fields.index_refused, fields.torn_unsealed,
                       fields.mounted ? "true" : "false", fields.degraded ? "true" : "false", fields.capacity,
                       fields.records, fields.dropped, fields.card_dropped, fields.write_lost, fields.tap_shutdown_lost,
                       fields.tap_accepted, fields.tap_drained, fields.tap_record_ring_accepted, fields.recovery_state,
                       fields.write_failures, fields.write_failures == 0 ? "none" : fields.last_write_action);

  const auto append_nullable_number = [&](const char *key, int64_t value) {
    char number[21] = "null";  // Space for any int64_t and its NUL; all facts are 32-bit.
    if (fields.write_failures != 0)
      snprintf(number, sizeof(number), "%" PRId64, value);
    append_status_json(out, len, total, ",\"%s\":%s", key, number);
  };
  append_nullable_number("last_write_errno", fields.last_write_errno);
  append_nullable_number("last_write_result", fields.last_write_result);
  append_nullable_number("last_write_offset", fields.last_write_offset);
  append_nullable_number("last_write_derived_offset", fields.last_write_derived_offset);
  append_nullable_number("last_write_lseek_errno", fields.last_write_lseek_errno);
  append_nullable_number("last_write_committed_end", fields.last_write_committed_end);
  append_nullable_number("last_write_len", fields.last_write_len);
  append_nullable_number("last_write_elapsed_us", fields.last_write_elapsed_us);
  append_nullable_number("last_write_spi_begin", fields.last_write_spi_begin);
  append_nullable_number("last_write_spi_end", fields.last_write_spi_end);
  append_nullable_number("last_write_spi_commands", fields.last_write_spi_commands);
  append_nullable_number("last_write_spi_available", fields.last_write_spi_available);
  append_nullable_number("last_write_spi_missing", fields.last_write_spi_missing);
  append_nullable_number("last_write_spi_worst_err", fields.last_write_spi_worst_err);
  append_nullable_number("last_write_card_sectors", fields.last_write_card_sectors);
  append_nullable_number("last_write_volume_first_lba", fields.last_write_volume_first_lba);
  append_nullable_number("last_write_volume_sectors", fields.last_write_volume_sectors);
  append_nullable_number("last_write_heap_default_free", fields.last_write_heap_default_free);
  append_nullable_number("last_write_heap_default_largest", fields.last_write_heap_default_largest);
  append_nullable_number("last_write_heap_dma_free", fields.last_write_heap_dma_free);
  append_nullable_number("last_write_heap_dma_largest", fields.last_write_heap_dma_largest);
  append_status_json(out, len, total,
                     ",\"tap_dropped\":%" PRIu32 ",\"text_dropped\":%" PRIu32 ",\"write_lost_text\":%" PRIu32
                     ",\"vcc_read_failures\":%" PRIu32 ",\"confirm_rename_failed\":%" PRIu32,
                     fields.tap_dropped, fields.text_dropped, fields.write_lost_text, fields.vcc_read_failures,
                     fields.confirm_rename_failed);
  append_status_json(out, len, total, ",\"index_lock_stalls\":%" PRIu32, fields.index_lock_stalls);
  append_status_json(out, len, total,
                     ",\"card_full_hold\":%s,\"card_full_holds\":%" PRIu32 ",\"card_full_hold_ms\":%" PRIu32,
                     fields.card_full_hold ? "true" : "false", fields.card_full_holds, fields.card_full_hold_ms);
  append_status_json(out, len, total, ",\"writer_stack_free\":%" PRIu32 "}", fields.writer_stack_free);
  return total;
}

}  // namespace esphome::sd_logger

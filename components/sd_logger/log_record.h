#pragma once

#include <cstdint>
#include <type_traits>

#if defined(ESPT_LATENCY) && defined(ESPCARS_SD_LATENCY)
#if defined(ESPCARS_UDS_LATENCY) || defined(ESPCARS_ISOTP_LATENCY_RX) || defined(ESPCARS_ISOTP_LATENCY_TX)
#error "SD, UDS and ISO-TP latency profiling share esp_timing slots 2 and 3"
#endif
#define ESPCARS_SD_LATENCY_ACTIVE
#endif

namespace esphome::sd_logger {

// One captured frame. Packed to ~20 bytes so the RAM ring stays small: a
// 500 ms SD stall at 60 % of 500 kbps (~1050 frames) fits in ~21 KB.
struct LogRecord {
  uint32_t t_us;   // esp_timer timestamp, wraps ~71 min (fine for deltas)
  uint32_t id;     // CAN or LIN identifier
  uint8_t source;  // producer tag (0 = user/action, room for CAN-port/LIN)
  uint8_t flags;   // bit0 extended, bit1 rtr, bit2 tx, bit3 shed, bit7 truncated
  uint8_t len;     // payload length, 0..8
  uint8_t data[8];
#ifdef ESPCARS_SD_LATENCY_ACTIVE
  uint8_t espt_tag;  // Nonzero only for a sampled CAN tap.
#endif
};

static_assert(sizeof(LogRecord) == 20, "LogRecord must stay a compact 20 bytes");
static_assert(std::is_trivially_default_constructible_v<LogRecord>, "The record ring allocates uninitialized slots");

// Record flag bits.
static constexpr uint8_t REC_FLAG_EXTENDED = 1 << 0;
static constexpr uint8_t REC_FLAG_RTR = 1 << 1;
static constexpr uint8_t REC_FLAG_TX = 1 << 2;
// "Dropped before forwarding was attempted" — the frame Issue #1 is about, and
// the one a log must never lose. Deliberately NOT bit 2:
// can_gateway's TAP_FLAG_SHED is 0x04 and means this, while REC_FLAG_TX is 0x04
// and means something else entirely. See tap_translate.h.
static constexpr uint8_t REC_FLAG_SHED = 1 << 3;
static constexpr uint8_t REC_FLAG_TRUNCATED = 1 << 7;

}  // namespace esphome::sd_logger

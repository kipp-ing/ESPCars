#pragma once

// Host equivalents of the ESPHome primitives used by the SD logger. The firmware
// includes ESPHome's headers and the standalone host target needs no SDK.
#include <cstddef>
#include <cstdint>

namespace esphome {
template<typename T> constexpr T encode_value_le(const uint8_t *bytes) {
  T value = 0;
  for (size_t i = 0; i < sizeof(T); i++)
    value |= static_cast<T>(bytes[i]) << (8 * i);
  return value;
}

inline void put_be32(uint8_t *dst, uint32_t value) {
  for (size_t i = 0; i < sizeof(value); i++)
    dst[i] = static_cast<uint8_t>(value >> (24 - 8 * i));
}

inline uint8_t crc8(const uint8_t *data, uint8_t len, uint8_t crc, uint8_t poly, bool msb_first) {
  for (uint8_t i = 0; i < len; i++) {
    crc ^= data[i];
    for (uint8_t bit = 0; bit < 8; bit++) {
      if (msb_first)
        crc = (crc << 1) ^ ((crc & 0x80) ? poly : 0);
      else
        crc = (crc >> 1) ^ ((crc & 1) ? poly : 0);
    }
  }
  return crc;
}
}  // namespace esphome

#define PROGMEM_STRING_TABLE(Name, ...) \
  struct Name { \
    static constexpr const char *VALUES[] = {__VA_ARGS__}; \
    static constexpr uint8_t LAST_INDEX = sizeof(VALUES) / sizeof(*VALUES) - 1; \
    static const char *get_progmem_str(uint8_t index, uint8_t fallback) { \
      return VALUES[index <= LAST_INDEX ? index : fallback]; \
    } \
  }

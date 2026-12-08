#pragma once

// The capacity-confinement decisions are intentionally ESPHome- and IDF-free:
// the failure is in the card, not the framework, and the exact boundary and
// echo verdict need host coverage without a card attached.

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace esphome::sd_logger {

static constexpr uint32_t SD_CONFINE_SECTOR_BYTES = 512;
static constexpr uint64_t SD_CONFINE_MIN_BYTES = 1ull * 1024 * 1024;
// A typo guard, not a policy. The safe size for a given card is whatever its capacity
// self-test proves at runtime, which this compile-time bound cannot know; pinning it to
// one card's measured region would silently refuse the next card. The bound is the MBR's
// own: a partition's sector count is a 32-bit field, so ~2 TiB is the most f_fdisk can
// describe. (It was 32 GiB, which refused every card above that for no reason.)
static constexpr uint64_t SD_CONFINE_MAX_BYTES = static_cast<uint64_t>(UINT32_MAX) * SD_CONFINE_SECTOR_BYTES;
// f_fdisk starts the single MBR partition at LBA 63 (measured: the confined volume mounts
// at "LBA 63"), so a partition fits when it ends at or before the card's last sector.
static constexpr uint32_t SD_CONFINE_FIRST_LBA = 63;

/// Convert a requested confined volume size into FatFs' absolute-sector plist
/// value. f_fdisk treats 1..100 as percentages, so the minimum deliberately
/// remains well above that ambiguity.
inline bool confine_sector_count(uint64_t bytes, uint32_t *sectors_out) {
  if (sectors_out == nullptr || bytes < SD_CONFINE_MIN_BYTES || bytes > SD_CONFINE_MAX_BYTES ||
      bytes % SD_CONFINE_SECTOR_BYTES != 0)
    return false;
  const uint64_t sectors = bytes / SD_CONFINE_SECTOR_BYTES;
  if (sectors <= 100 || sectors > UINT32_MAX)
    return false;
  *sectors_out = static_cast<uint32_t>(sectors);
  return true;
}

/// Whether a confined partition of `sectors` fits on a card of `card_sectors` (CSD
/// capacity). Checked before f_fdisk so an oversized confine_bytes is refused with the card's
/// real size in the log, instead of surfacing afterwards as an unexpected MBR.
inline bool confine_fits_card(uint32_t sectors, uint64_t card_sectors) {
  return card_sectors > SD_CONFINE_FIRST_LBA && static_cast<uint64_t>(sectors) <= card_sectors - SD_CONFINE_FIRST_LBA;
}

inline bool confine_volume_fits(uint64_t volume_bytes, uint64_t confine_bytes) {
  return confine_bytes == 0 || volume_bytes <= confine_bytes;
}

enum class CapacitySelfTestVerdict : uint8_t {
  CAPACITY_SELF_TEST_VERDICT_PASS,
  CAPACITY_SELF_TEST_VERDICT_READ_ERROR,
  CAPACITY_SELF_TEST_VERDICT_TARGET_CHANGED,
  CAPACITY_SELF_TEST_VERDICT_TARGET_ECHOED_PRIMER,
};

/// Decide the four-read counterfeit test. The caller reads A, T, B, T in
/// precisely that order. A target read that repeats the low-sector buffer it
/// immediately follows is the documented silent no-op; two differing target
/// reads catch the less tidy variants of the same lie.
inline CapacitySelfTestVerdict capacity_self_test_verdict(bool reads_ok, const uint8_t *primer_a,
                                                          const uint8_t *target_first, const uint8_t *primer_b,
                                                          const uint8_t *target_second, size_t sector_bytes) {
  if (!reads_ok || primer_a == nullptr || target_first == nullptr || primer_b == nullptr || target_second == nullptr ||
      sector_bytes == 0)
    return CapacitySelfTestVerdict::CAPACITY_SELF_TEST_VERDICT_READ_ERROR;
  if (std::memcmp(target_first, target_second, sector_bytes) != 0)
    return CapacitySelfTestVerdict::CAPACITY_SELF_TEST_VERDICT_TARGET_CHANGED;
  if (std::memcmp(target_first, primer_a, sector_bytes) == 0 || std::memcmp(target_second, primer_b, sector_bytes) == 0)
    return CapacitySelfTestVerdict::CAPACITY_SELF_TEST_VERDICT_TARGET_ECHOED_PRIMER;
  return CapacitySelfTestVerdict::CAPACITY_SELF_TEST_VERDICT_PASS;
}

}  // namespace esphome::sd_logger

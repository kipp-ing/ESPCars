#pragma once

// Bench-only request correlation and cumulative round-trip summaries.
#include <cstddef>
#include <cstdint>

namespace hil {

struct DiagRttStats {
  uint32_t count{0};
  uint32_t min_us{UINT32_MAX};
  uint32_t max_us{0};
  uint64_t sum_us{0};

  void add(uint32_t elapsed_us) {
    ++this->count;
    if (elapsed_us < this->min_us)
      this->min_us = elapsed_us;
    if (elapsed_us > this->max_us)
      this->max_us = elapsed_us;
    this->sum_us += elapsed_us;
  }

  uint32_t min_or_zero() const { return this->count ? this->min_us : 0; }
  uint32_t mean_us() const { return this->count ? static_cast<uint32_t>(this->sum_us / this->count) : 0; }
};

class DiagRtt {
 public:
  static constexpr uint32_t REPLY_TIMEOUT_US = 1000000;
  static constexpr uint32_t REPLY_GAP_US = 20000;

  // Each accepted request uses a rolling fictional DID. Yellow echoes it so late responses
  // cannot be attributed to the next request. The first DID matches the mini fixture.
  uint16_t next_did() const { return static_cast<uint16_t>(this->did_ + 1); }

  bool ready(uint32_t now_us) {
    this->expire_(now_us);
    return !this->waiting_ && (!this->in_gap_ || now_us - this->event_us_ >= REPLY_GAP_US);
  }

  void on_accept(uint32_t now_us) {
    this->did_ = this->next_did();
    this->event_us_ = now_us;
    this->waiting_ = true;
    this->in_gap_ = false;
  }

  bool on_response(const uint8_t *data, size_t size, uint32_t now_us) {
    this->expire_(now_us);
    if (!this->waiting_ || size < 3 || data[0] != 0x62 || ((data[1] << 8) | data[2]) != this->did_)
      return false;
    const uint32_t elapsed_us = now_us - this->event_us_;
    switch (size) {
      case 7:
        this->size7.add(elapsed_us);
        break;
      case 62:
        this->size62.add(elapsed_us);
        break;
      case 180:
        this->size180.add(elapsed_us);
        break;
      case 4000:
        this->size4000.add(elapsed_us);
        break;
      default:
        return false;
    }
    this->waiting_ = false;
    this->in_gap_ = true;
    this->event_us_ = now_us;
    return true;
  }

  uint32_t unanswered{0};
  DiagRttStats size7, size62, size180, size4000;

 private:
  void expire_(uint32_t now_us) {
    if (this->waiting_ && now_us - this->event_us_ >= REPLY_TIMEOUT_US) {
      ++this->unanswered;
      this->waiting_ = false;
    }
  }

  uint32_t event_us_{0};  // acceptance while waiting, completion while in the gap
  uint16_t did_{0x0100};
  bool waiting_{false};
  bool in_gap_{false};
};

inline DiagRtt diag_rtt;

}  // namespace hil

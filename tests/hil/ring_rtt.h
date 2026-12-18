#pragma once
// Ring CAN round-trip time on Cyan (#282). Bench only, included by ring-cyan.yaml.
//
// One sample per lap: first submit of token n on can1 -> first return carrying n
// on can2. Counts only a return that matches the token in flight, so a stale or
// repeated echo never makes a sample. Cumulative since the first matched return
// (the boot transient arms it, it is not counted). Fixed storage, no heap.
//
// Pure C++: host-tested by tests/host/test_ring_rtt.cpp.
#include <cstdint>

namespace hil {

struct RingRtt {
  // 20 us buckets to 10 ms, 1 ms buckets to 110 ms, above that only `over`
  // and the exact max. Percentiles report the bucket's upper edge.
  static constexpr uint32_t FINE_US = 20;
  static constexpr uint32_t FINE_END_US = 10000;
  static constexpr uint32_t COARSE_US = 1000;
  static constexpr uint32_t COARSE_END_US = 110000;
  static constexpr uint16_t FINE_N = FINE_END_US / FINE_US;
  static constexpr uint16_t COARSE_N = (COARSE_END_US - FINE_END_US) / COARSE_US;
  static constexpr uint16_t BUCKETS = FINE_N + COARSE_N;

  uint32_t counts[BUCKETS]{};
  uint32_t n{0};
  uint32_t over{0};
  // Tokens whose return arrived only after Cyan had resent them: the first
  // frame or its immediate echo was lost, the 50 ms restage carried it.
  uint32_t lost{0};
  uint32_t min_us{UINT32_MAX};
  uint32_t max_us{0};
  uint64_t sum_us{0};

  // Optional free-running counters read at each sample's two ends (bench
  // measurement packages only, e.g. rtt_cache_c6.yaml). Read after the stamps,
  // so they add nothing to the RTT. Null = off; sums are per counted sample.
  static constexpr uint8_t PROBES = 2;
  uint32_t (*probe[PROBES])(){};
  uint32_t probe_at_send[PROBES]{};
  uint64_t probe_sum[PROBES]{};

  // Optional RX-ISR stamp of the return (rtt_split.yaml): splits each counted
  // sample into wire (send -> Cyan RX ISR: Yellow hop, Purple echo, arbitration)
  // and wait (RX ISR -> return stamp: Cyan's loop). First matching frame only.
  volatile uint16_t isr_lap{0};
  volatile uint32_t isr_us{0};
  uint32_t split_n{0};
  uint64_t sum_wire_us{0};
  uint64_t sum_wait_us{0};
  uint32_t min_wire_us{UINT32_MAX};
  uint32_t max_wire_us{0};
  uint32_t max_wait_us{0};

  uint16_t sent_lap{0};
  uint32_t sent_us{0};
  bool armed{false};
  bool pending{false};
  bool resent{false};

  /// Every token submit. Only the first submit of a lap starts its clock.
  void on_send(uint16_t lap, uint32_t now_us) {
    if (lap != this->sent_lap) {  // lap_n is never 0, so the first submit starts too
      this->sent_lap = lap;
      this->sent_us = now_us;
      this->pending = true;
      this->resent = false;
      for (uint8_t i = 0; i < PROBES; i++)
        if (this->probe[i] != nullptr)
          this->probe_at_send[i] = this->probe[i]();
    } else if (this->pending) {
      this->resent = true;
    }
  }

  /// RX ISR, every frame carrying a token value. Keeps the first one per lap in flight.
  void on_return_isr(uint16_t value, uint32_t t_us) {
    if (this->pending && value == this->sent_lap && this->isr_lap != value) {
      this->isr_us = t_us;
      this->isr_lap = value;
    }
  }

  /// Every decoded return. True iff it made a sample.
  bool on_return(uint16_t value, uint32_t now_us) {
    if (!this->pending || value != this->sent_lap)
      return false;
    this->pending = false;
    if (!this->armed) {
      this->armed = true;
      return false;
    }
    this->add(now_us - this->sent_us);  // modular: micros() wrap is harmless
    for (uint8_t i = 0; i < PROBES; i++)
      if (this->probe[i] != nullptr)
        this->probe_sum[i] += this->probe[i]() - this->probe_at_send[i];  // modular
    if (this->resent)
      this->lost++;
    if (this->isr_lap == this->sent_lap) {
      const uint32_t wire = this->isr_us - this->sent_us;  // modular
      const uint32_t wait = now_us - this->isr_us;
      this->split_n++;
      this->sum_wire_us += wire;
      this->sum_wait_us += wait;
      if (wire < this->min_wire_us)
        this->min_wire_us = wire;
      if (wire > this->max_wire_us)
        this->max_wire_us = wire;
      if (wait > this->max_wait_us)
        this->max_wait_us = wait;
    }
    return true;
  }

  void add(uint32_t us) {
    this->n++;
    this->sum_us += us;
    if (us < this->min_us)
      this->min_us = us;
    if (us > this->max_us)
      this->max_us = us;
    if (us < FINE_END_US) {
      this->counts[us / FINE_US]++;
    } else if (us < COARSE_END_US) {
      this->counts[FINE_N + (us - FINE_END_US) / COARSE_US]++;
    } else {
      this->over++;
    }
  }

  static uint32_t upper_edge(uint16_t bucket) {
    if (bucket < FINE_N)
      return (bucket + 1u) * FINE_US;
    return FINE_END_US + (bucket - FINE_N + 1u) * COARSE_US;
  }

  /// Smallest bucket upper edge with at least ceil(permille/1000 * n) samples
  /// at or below it; the exact max once the rank falls past the histogram.
  uint32_t percentile(uint16_t permille) const {
    if (this->n == 0)
      return 0;
    uint64_t rank = (static_cast<uint64_t>(this->n) * permille + 999) / 1000;
    if (rank == 0)
      rank = 1;
    uint64_t seen = 0;
    for (uint16_t i = 0; i < BUCKETS; i++) {
      seen += this->counts[i];
      if (seen >= rank)
        return upper_edge(i) < this->max_us ? upper_edge(i) : this->max_us;
    }
    return this->max_us;
  }

  uint32_t probe_mean(uint8_t i) const { return this->n ? static_cast<uint32_t>(this->probe_sum[i] / this->n) : 0; }
  uint32_t mean_us() const { return this->n ? static_cast<uint32_t>(this->sum_us / this->n) : 0; }
  uint32_t min_or_zero() const { return this->n ? this->min_us : 0; }
};

inline RingRtt ring_rtt;

}  // namespace hil

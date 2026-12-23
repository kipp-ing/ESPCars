#pragma once
// Bench only (#70, #77): what the port under test does with its frames while it is bus-off.
// Used by the busoff-gate-*.yaml and busoff-flap-*.yaml images and nothing else. Never copy this
// into a component.
#include "esp_twai.h"
#include "soc/soc_caps.h"
#include "hal/twai_types.h"
#include "busoff_bench.h"  // CAN_GATEWAY_TWAI_FD
#ifdef CAN_GATEWAY_TWAI_FD
#include "hal/twaifd_ll.h"
#endif

namespace busoff {

/// Read access to the TX bookkeeping of a port. Bench only.
struct DutPeek : GatewayPort {
  static constexpr auto NODE = &DutPeek::node_;
  static constexpr auto DEPTH = &DutPeek::tx_queue_depth_;
  static constexpr auto TRACKER = &DutPeek::outstanding_;
  static constexpr auto POOL = &DutPeek::inject_pool_;
  static constexpr auto MUX = &DutPeek::mux_;
};

/// #70: wraps the driver callbacks and records, per bus-off, how many frames sat in hardware
/// slots and in the driver queue, and which completions came while the port was off.
class TxWatch {
 public:
  void attach(GatewayPort *port, const char *name) {
    port_ = port;
    name_ = name;
    twai_event_callbacks_t cbs{};
    cbs.on_rx_done = on_rx;
    cbs.on_tx_done = on_tx;
    cbs.on_state_change = on_state;
    cbs.on_error = on_error;
    const auto node = port_->*DutPeek::NODE;
    if (twai_node_disable(node) != ESP_OK || twai_node_register_event_callbacks(node, &cbs, this) != ESP_OK ||
        twai_node_enable(node) != ESP_OK)
      ESP_LOGE("busoff", "BO dut %s attach failed", name_);
  }

  void report() {
    const uint32_t closed = closed_.load(std::memory_order_acquire);
    for (; printed_ != closed; printed_++) {
      const Episode &e = episodes_[printed_ % EPISODES];
      char buf[120];
      int w = 0;
      for (uint32_t i = 0; i < e.fail_off && i < SEQS; i++)
        w += snprintf(buf + w, sizeof(buf) - w, "%s%u", i == 0 ? "" : ",", (unsigned) e.seq[i]);
      ESP_LOGI("busoff",
               "BO ep %s k=%u slots=%u out=%u queued=%u mounted=%u fail_off=%u ok_off=%u last_us=%u left=%u seqs=%s",
               name_, (unsigned) printed_, slots_(), e.out, e.queued, e.out - e.queued, (unsigned) e.fail_off,
               (unsigned) e.ok_off, (unsigned) e.last_us, e.left, w == 0 ? "-" : buf);
    }
    auto &mux = port_->*DutPeek::MUX;
    portENTER_CRITICAL(&mux);
    const unsigned out = (port_->*DutPeek::TRACKER).size(), pool = (port_->*DutPeek::POOL).in_use();
    portEXIT_CRITICAL(&mux);
    ESP_LOGI("busoff", "BO own %s t=%u out=%u pool=%u done=%u ooo=%u eps=%u", name_, (unsigned) esphome::millis(), out,
             pool, (unsigned) done_, (unsigned) ooo_, (unsigned) closed);
  }

 protected:
  static constexpr uint32_t EPISODES = 8, SEQS = 12;
  struct Episode {
    uint32_t us, last_us, fail_off, ok_off, seq[SEQS];
    uint8_t out, queued, left;
  };

  unsigned slots_() const {
#ifdef CAN_GATEWAY_TWAI_FD
    return twaifd_ll_get_tx_buffer_total(TWAIFD_LL_GET_HW(port_->index()));
#else
    return 1;
#endif
  }

  static bool on_rx(twai_node_handle_t, const twai_rx_done_event_data_t *, void *ctx);
  static bool on_tx(twai_node_handle_t, const twai_tx_done_event_data_t *e, void *ctx);
  static bool on_state(twai_node_handle_t, const twai_state_change_event_data_t *e, void *ctx);
  static bool on_error(twai_node_handle_t, const twai_error_event_data_t *e, void *ctx);

  GatewayPort *port_{nullptr};
  const char *name_{""};
  Episode episodes_[EPISODES]{};
  std::atomic<uint32_t> closed_{0};
  uint32_t printed_{0};
  volatile uint32_t done_{0}, ooo_{0}, last_seq_{0};
  volatile bool open_{false};
};

// Out of the class and not inline: Xtensa cannot place literals of inline IRAM functions.
bool IRAM_ATTR TxWatch::on_rx(twai_node_handle_t, const twai_rx_done_event_data_t *, void *ctx) {
  GatewayPort *port = static_cast<TxWatch *>(ctx)->port_;
  port->handle_rx_isr();
  return port->take_rx_isr_yield();
}

bool IRAM_ATTR TxWatch::on_error(twai_node_handle_t, const twai_error_event_data_t *e, void *ctx) {
  static_cast<TxWatch *>(ctx)->port_->handle_error_isr(e->err_flags);
  return false;
}

bool IRAM_ATTR TxWatch::on_state(twai_node_handle_t, const twai_state_change_event_data_t *e, void *ctx) {
  auto *self = static_cast<TxWatch *>(ctx);
  Episode &ep = self->episodes_[self->closed_.load(std::memory_order_relaxed) % EPISODES];
  if (e->new_sta == TWAI_ERROR_BUS_OFF && !self->open_) {
    // The driver reports the state before it reports the frames of the same interrupt.
    twai_node_status_t s{};
    twai_node_get_info(self->port_->*DutPeek::NODE, &s, nullptr);
    ep = {};
    ep.us = (uint32_t) esp_timer_get_time();
    ep.out = (self->port_->*DutPeek::TRACKER).size();
    ep.queued = self->port_->*DutPeek::DEPTH - s.tx_queue_remaining;
    self->open_ = true;
  } else if (e->new_sta != TWAI_ERROR_BUS_OFF && self->open_) {
    ep.left = (self->port_->*DutPeek::TRACKER).size();
    self->open_ = false;
    self->closed_.fetch_add(1, std::memory_order_release);
  }
  self->port_->handle_state_change_isr(e);
  return false;
}

bool IRAM_ATTR TxWatch::on_tx(twai_node_handle_t, const twai_tx_done_event_data_t *e, void *ctx) {
  auto *self = static_cast<TxWatch *>(ctx);
  const uint8_t *d = e->done_tx_frame->buffer;
  const uint32_t seq = (uint32_t) d[0] << 16 | (uint32_t) d[1] << 8 | d[2];
  if (self->done_ != 0 && seq <= self->last_seq_)
    self->ooo_ = self->ooo_ + 1;
  self->last_seq_ = seq;
  self->done_ = self->done_ + 1;
  if (self->open_) {
    Episode &ep = self->episodes_[self->closed_.load(std::memory_order_relaxed) % EPISODES];
    if (e->is_tx_success) {
      ep.ok_off++;
    } else {
      if (ep.fail_off < SEQS)
        ep.seq[ep.fail_off] = seq;
      ep.fail_off++;
    }
    ep.last_us = (uint32_t) esp_timer_get_time() - ep.us;
  }
  self->port_->handle_tx_done_isr(e);
  return false;
}

/// "QUIET" ends the numbered traffic until reboot, so that ownership can drain.
struct Quiet {
  bool on{false};
  Console console;
  void poll() {
    if (console.poll() && strcmp(console.line, "QUIET") == 0) {
      on = true;
      ESP_LOGI("busoff", "BO QUIET t=%u", (unsigned) esphome::millis());
    }
  }
};

/// #77: one port of a forwarding pair with a periodic can_gateway.send onto it.
struct FlapPort {
  SeqCheck rx;
  uint32_t att{0}, att_off{0}, dec_n{0}, dec_last{0};

  /// Payload for can_gateway.send. The number advances also when the port refuses the frame.
  std::vector<uint8_t> next(GatewayPort *port) {
    const uint32_t seq = att++;
    att_off += port->is_bus_off();
    return {(uint8_t) (seq >> 16), (uint8_t) (seq >> 8), (uint8_t) seq, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
  }
  void decoded(float value) {
    dec_n++;
    dec_last = (uint32_t) value;
  }
  void report(const char *name, GatewayPort *port, esphome::can_gateway::GatewayRoute *route) {
    const auto &c = port->counters();
    const auto &r = route->counters();
    ESP_LOGI("busoff",
             "BO flap %s t=%u off=%u recov=%u n=%u last=%u miss=%u dup=%u back=%u ovf=%u dec=%u declast=%u att=%u "
             "attoff=%u injref=%u txfail=%u untr=%u dbl=%u",
             name, (unsigned) esphome::millis(), port->is_bus_off(), (unsigned) c.recoveries.load(), (unsigned) rx.n,
             (unsigned) rx.last, (unsigned) rx.missing, (unsigned) rx.dup, (unsigned) rx.back,
             (unsigned) c.observe_overflow.load(), (unsigned) dec_n, (unsigned) dec_last, (unsigned) att,
             (unsigned) att_off, (unsigned) c.inject_refused.load(), (unsigned) c.tx_fail.load(),
             (unsigned) c.untracked_completions.load(), (unsigned) c.double_release_refusals.load());
    ESP_LOGI("busoff", "BO route %s t=%u fwd=%u shed=%u full=%u filt=%u dis=%u", name, (unsigned) esphome::millis(),
             (unsigned) r.forwarded.load(), (unsigned) r.bus_off.load(), (unsigned) r.tx_full.load(),
             (unsigned) r.filtered.load(), (unsigned) r.disabled.load());
  }
};

inline TxWatch watches[2];  // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)
inline Quiet quiet;         // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)
inline FlapPort flaps[2];   // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)

}  // namespace busoff

#pragma once
// Bench only (#298): the board under test loses its own RXD for a bounded time while it sends.
// Used by the busoff-rx-*.yaml images and nothing else. Never copy this into a component.
//
// Mechanism: the TWAI RX input is switched in the GPIO matrix from the pin to constant dominant
// or constant recessive and back. No cable, no supply and no transceiver is touched. The driver
// callbacks are wrapped, so every state change is recorded next to the hardware status.
#include <cinttypes>

#include "esp_random.h"
#include "esp_rom_gpio.h"
#include "esp_twai.h"
#include "hal/twai_types.h"
#include "soc/soc_caps.h"
#include "soc/twai_periph.h"
#if SOC_TWAI_SUPPORT_FD
#include "hal/twaifd_ll.h"
#else
#include "hal/twai_ll.h"
#endif

#include "busoff_bench.h"

namespace busoff {

/// Read access to the port internals that explain a mute port. Bench only.
struct Peek : GatewayPort {
  static constexpr auto NODE = &Peek::node_;
  static constexpr auto LOOP_STATE = &Peek::last_loop_state_;
  static constexpr auto BACKOFF = &Peek::backoff_;
  static constexpr auto TRACKER = &Peek::outstanding_;
  static constexpr auto HELD = &Peek::held_count_;
  static constexpr auto PRIORITY = &Peek::tx_priority_;
  static constexpr auto POOL = &Peek::inject_pool_;
  static constexpr auto MUX = &Peek::mux_;
  static constexpr auto ON_RX = &Peek::handle_rx_isr;
  static constexpr auto ON_TX = &Peek::handle_tx_done_isr;
  static constexpr auto ON_STATE = &Peek::handle_state_change_isr;
  static constexpr auto ON_ERROR = &Peek::handle_error_isr;
  static constexpr auto RECLAIM = &Peek::reclaim_orphan_;
};

class RxFault {
 public:
  static constexpr uint32_t MAX_MS = 1000, MAX_RUNS = 40, MAX_STALL_MS = 30, MUTE_MS = 3000;

  void attach(GatewayPort *port, const char *name, gpio_num_t rx, uint32_t own_id, uint32_t peer_id) {
    port_ = port;
    name_ = name;
    rx_ = rx;
    own_id_ = own_id;
    peer_id_ = peer_id;
    esp_timer_create_args_t args{};
    args.arg = this;
    args.name = "bo_rx";
    args.callback = [](void *arg) { static_cast<RxFault *>(arg)->restore_(); };
    bool ok = esp_timer_create(&args, &restore_timer_) == ESP_OK;
    args.callback = [](void *arg) { static_cast<RxFault *>(arg)->sample_(); };
    ok = ok && esp_timer_create(&args, &sample_timer_) == ESP_OK;
    args.callback = [](void *arg) { static_cast<RxFault *>(arg)->swap_(); };
    ok = ok && esp_timer_create(&args, &swap_timer_) == ESP_OK;
    twai_event_callbacks_t cbs{};
    cbs.on_rx_done = on_rx;
    cbs.on_tx_done = on_tx;
    cbs.on_state_change = on_state;
    cbs.on_error = on_error;
    const auto node = port_->*Peek::NODE;
    ok = ok && twai_node_disable(node) == ESP_OK && twai_node_register_event_callbacks(node, &cbs, this) == ESP_OK &&
         twai_node_enable(node) == ESP_OK;
    attached_ = ok;
    if (!ok)
      ESP_LOGE("busoff", "RX %s attach failed", name_);
  }

  /// Setup variant only: call after attach(), from on_boot. One run per boot, no rail and no
  /// listen gate, as in the boot that showed #298.
  void boot_run(char kind, uint32_t dur_ms) {
    if (!attached_)
      return;
    kind_ = kind;
    mode_ = 'B';
    order_ = 'P';
    dur_ms_ = dur_ms > MAX_MS ? MAX_MS : dur_ms;
    runs_ = 1;
    begin_();
  }

  void loop_event(char what) { this->rec_(what, 0, 0); }

  void on_frame(uint32_t can_id, bool extended, uint8_t dlc) {
    heard_++;
    if (can_id == peer_id_ && !extended && dlc == 8) {
      peer_n_++;
      return;
    }
    if (foreign_++ == 0)
      ESP_LOGE("busoff", "RX %s foreign id=0x%X: locked until reboot", name_, (unsigned) can_id);
  }

  /// "RX <port> <D|R|N> <L|S> <P|F> <dur_ms> <stall_ms> <runs> <watch_s>"
  /// D dominant, R recessive, N no fault, X dominant 10 ms then recessive (REC >= 128 at bus-off),
  /// Z recessive 5 ms then dominant (dominant during recovery), T random level every 250 us; L live, S node enabled
  /// under the fault; P priority, F fifo.
  void command(const char *line, bool rail_ok) {
    char port[8], kind, mode, order;
    unsigned dur, stall, runs, watch;
    if (sscanf(line, "RX %7s %c %c %c %u %u %u %u", port, &kind, &mode, &order, &dur, &stall, &runs, &watch) != 8 ||
        strcmp(port, name_) != 0)
      return;
    const char *why = nullptr;
    if (!attached_ || phase_ != IDLE) {
      why = "busy";
    } else if (!rail_ok || esphome::millis() < LISTEN_MS) {
      why = "rail or listen phase";
    } else if (foreign_ != 0) {
      why = "foreign id seen";
    } else if (dur == 0 || dur > MAX_MS || stall > MAX_STALL_MS || runs == 0 || runs > MAX_RUNS || watch > 60) {
      why = "limits";
    }
    if (why != nullptr) {
      ESP_LOGW("busoff", "RX %s REFUSED %s", name_, why);
      return;
    }
    kind_ = kind;
    mode_ = mode;
    order_ = order;
    dur_ms_ = dur;
    stall_ms_ = stall;
    runs_ = runs;
    watch_ms_ = watch * 1000;
    run_ = mutes_ = 0;
    enter_(PREP);
  }

  /// Call every 4 ms from an interval: the cadence and the context of a cyclic send.
  void tick() {
    if (phase_ == IDLE)
      return;
    const uint32_t now = esphome::millis();
    if (mode_ == 'B' && !boot_timer_) {
      boot_timer_ = true;
      phase_ms_ = now;
      esp_timer_start_once(restore_timer_, dur_ms_ * 1000);
    }
    this->send_(now);
    const uint32_t in_phase = now - phase_ms_;
    switch (phase_) {
      case PREP:
        if (ok_ >= 20 && (port_->*Peek::TRACKER).size() <= 1) {
          begin_();
        } else if (in_phase > 3000) {
          ESP_LOGE("busoff", "RX %s no healthy start, batch stopped", name_);
          phase_ = IDLE;
        }
        break;
      case FORCED:
        if (in_phase > dur_ms_ + 50 && !restored_)
          this->restore_();
        if (restored_) {
          ok_ = 0;
          enter_(WATCH);
        }
        break;
      case WATCH:
        if (ok_ >= 20) {
          this->finish_("GOOD");
        } else if (in_phase > MUTE_MS && (!port_->is_bus_off() || in_phase > 2 * MUTE_MS)) {
          this->snapshot_("MUTE");
          this->print_();
          mutes_++;
          ok_mark_ = ok_;
          enter_(HEAL);
        }
        break;
      case HEAL:  // does it come back without help?
        if (in_phase >= (mutes_ == 1 ? watch_ms_ : 0)) {
          ESP_LOGW("busoff", "RX %s heal watch_ms=%u done_ok=%u", name_, (unsigned) in_phase,
                   (unsigned) (ok_ - ok_mark_));
          if (ok_ - ok_mark_ >= 20) {
            this->finish_("HEALED");
            break;
          }
          ok_ = 0;
          first_age_ = 0;
          max_age_ = 0;
          const auto node = port_->*Peek::NODE;
          const esp_err_t idle = twai_node_transmit_wait_all_done(node, 0);
          const esp_err_t off = twai_node_disable(node);
          const esp_err_t on = twai_node_enable(node);
          ESP_LOGW("busoff", "RX %s reenable driver_idle=%s disable=%s enable=%s", name_, esp_err_to_name(idle),
                   esp_err_to_name(off), esp_err_to_name(on));
          enter_(REENABLED);
        }
        break;
      case REENABLED:
        if (in_phase >= 1500) {
          this->snapshot_(ok_ >= 20 ? "REENABLE_OK" : "REENABLE_MUTE");
          if (ok_ >= 20) {
            this->finish_(nullptr);
            break;
          }
          // Free the tracker entry the driver no longer owns, to see if that alone was the block.
          TxSlot *orphan = nullptr;
          ok_ = 0;
          first_age_ = 0;
          portENTER_CRITICAL(&(port_->*Peek::MUX));
          if ((port_->*Peek::TRACKER).peek_head(orphan)) {
            auto &tracker = port_->*Peek::TRACKER;
            tracker.complete(orphan, [](TxSlot *) {});
            (port_->*Peek::RECLAIM)(orphan);
          }
          portEXIT_CRITICAL(&(port_->*Peek::MUX));
          enter_(RECLAIMED);
        }
        break;
      case RECLAIMED:
        if (in_phase >= 1500) {
          this->snapshot_(ok_ >= 20 ? "RECLAIM_OK" : "RECLAIM_MUTE");
#if !SOC_TWAI_SUPPORT_FD
          if (ok_ < 20) {
            // Reset mode by register, because twai_node_disable() refuses a node that is bus-off.
            twai_ll_enter_reset_mode(TWAI_LL_GET_HW(port_->index()));
            const esp_err_t on = twai_node_enable(port_->*Peek::NODE);
            ESP_LOGW("busoff", "RX %s reset mode, enable=%s", name_, esp_err_to_name(on));
            ok_ = 0;
            enter_(RESET);
            break;
          }
#endif
          this->finish_(nullptr);
        }
        break;
      case RESET:
        if (in_phase >= 1500) {
          this->snapshot_(ok_ >= 20 ? "RESET_OK" : "RESET_MUTE");
          this->finish_(nullptr);
        }
        break;
      default:
        break;
    }
  }

  void report() {
    ESP_LOGI("busoff", "RX %s last=%s offs=%u idle=%u heard=%u peer=%u foreign=%u up=%u", name_, last_,
             (unsigned) offs_, phase_ == IDLE, (unsigned) heard_, (unsigned) peer_n_, (unsigned) foreign_,
             port_ != nullptr && port_->operational());
  }

  bool healthy() const { return attached_ && foreign_ == 0 && port_->operational(); }

 protected:
  using TxSlot = esphome::can_gateway::TxSlot;
  enum Phase : uint8_t { IDLE, PREP, FORCED, WATCH, HEAL, REENABLED, RECLAIMED, RESET };
  struct Hw {
    uint8_t status;  // v1: SJA1000 status byte; v2: BS and ES bits at the same places
    bool reset;
    uint8_t tec, rec;
  };
  struct Rec {
    uint32_t us;
    char what;
    uint8_t a, b, out, held, pool;
    uint16_t err;
    Hw hw;
  };
  static constexpr uint32_t DEPTH = 160;

  inline __attribute__((always_inline)) Hw hw_() const {
    Hw h{};
#if SOC_TWAI_SUPPORT_FD
    auto *dev = TWAIFD_LL_GET_HW(port_->index());
    const auto fault = twaifd_ll_get_fault_state(dev);
    const uint32_t tec = twaifd_ll_get_tec(dev), rec = twaifd_ll_get_rec(dev);
    h.status = fault == TWAI_ERROR_BUS_OFF ? 0x80 : fault == TWAI_ERROR_PASSIVE ? 0x40 : 0;
#else
    auto *dev = TWAI_LL_GET_HW(port_->index());
    const uint32_t tec = twai_ll_get_tec(dev), rec = twai_ll_get_rec(dev);
    h.status = (uint8_t) twai_ll_get_status(dev);
    h.reset = twai_ll_is_in_reset_mode(dev);
#endif
    h.tec = tec > 255 ? 255 : tec;
    h.rec = rec > 255 ? 255 : rec;
    return h;
  }

  inline __attribute__((always_inline)) void rec_(char what, uint8_t a, uint8_t b) {
    if (!tracing_)
      return;
    const uint32_t i = n_.fetch_add(1, std::memory_order_relaxed);
    if (i >= DEPTH)
      return;
    Rec &r = trace_[i];
    r.us = (uint32_t) esp_timer_get_time();
    r.what = what;
    r.a = a;
    r.b = b;
    r.out = (port_->*Peek::TRACKER).size();
    r.held = port_->*Peek::HELD;
    r.pool = 0;
    r.err = err_;
    r.hw = hw_();
  }

  static bool on_rx(twai_node_handle_t, const twai_rx_done_event_data_t *, void *ctx);
  static bool on_error(twai_node_handle_t, const twai_error_event_data_t *e, void *ctx);
  static bool on_state(twai_node_handle_t, const twai_state_change_event_data_t *e, void *ctx);
  static bool on_tx(twai_node_handle_t, const twai_tx_done_event_data_t *e, void *ctx);

  void swap_() {
    if (restored_)
      return;
    this->connect_(kind_ == 'X' ? GPIO_MATRIX_CONST_ONE_INPUT : GPIO_MATRIX_CONST_ZERO_INPUT);
    this->rec_('x', 0, 0);
  }

  void sample_() {
    if (kind_ == 'T' && !restored_)
      this->connect_(esp_random() & 1 ? GPIO_MATRIX_CONST_ONE_INPUT : GPIO_MATRIX_CONST_ZERO_INPUT);
    const Hw h = hw_();
    const uint8_t key = (h.status & 0xC0) | (h.reset ? 1 : 0) | (h.tec >= 128 ? 2 : 0) | (h.rec >= 128 ? 4 : 0);
    if (key == key_)
      return;
    key_ = key;
    this->rec_('H', 0, 0);
  }

  void connect_(uint32_t source) {
    esp_rom_gpio_connect_in_signal(source, twai_controller_periph_signals.controllers[port_->index()].rx_sig, false);
  }
  void restore_() {
    if (restored_)
      return;
    restored_ = true;
    this->connect_(rx_);
    this->rec_('r', 0, 0);
  }
  void force_() {
    if (kind_ == 'D' || kind_ == 'X') {
      this->connect_(GPIO_MATRIX_CONST_ZERO_INPUT);
    } else if (kind_ == 'R' || kind_ == 'Z') {
      this->connect_(GPIO_MATRIX_CONST_ONE_INPUT);
    }
  }

  void enter_(Phase phase) {
    phase_ = phase;
    phase_ms_ = esphome::millis();
    if (phase == PREP)
      ok_ = 0;
  }

  void begin_() {
    port_->*Peek::BACKOFF = {};  // every run starts with the delays of a fresh boot
    port_->*Peek::PRIORITY = order_ != 'F';
    const auto &c = port_->counters();
    fail0_ = c.tx_fail.load();
    recov0_ = c.recoveries.load();
    untracked0_ = c.untracked_completions.load();
    n_ = 0;
    err_ = 0;
    offs_ = 0;
    ok_ = 0;
    max_age_ = 0;
    first_age_ = 0;
    stalls_ = 0;
    restored_ = false;
    key_ = 0xFF;
    tracing_ = true;
    first_inject_ = true;
    start_us_ = (uint32_t) esp_timer_get_time();
    esp_timer_start_periodic(sample_timer_, 250);
    if (kind_ == 'X' || kind_ == 'Z')
      esp_timer_start_once(swap_timer_, kind_ == 'X' ? 10000 : 5000);
    // Before the enable: on the C5 twai_node_enable() spins until the bus has been recessive.
    if (mode_ != 'B')
      esp_timer_start_once(restore_timer_, dur_ms_ * 1000);
    const auto node = port_->*Peek::NODE;
    if (mode_ == 'L') {
      this->force_();
    } else {
      twai_node_disable(node);
      this->force_();
      twai_node_enable(node);
    }
    this->rec_('f', 0, 0);
    enter_(FORCED);
  }

  void send_(uint32_t now) {
    const bool unseen = port_->*Peek::LOOP_STATE == (uint8_t) TWAI_ERROR_BUS_OFF && !port_->is_bus_off();
    const uint32_t seq = seq_++;
    const uint8_t d[8] = {(uint8_t) (seq >> 16), (uint8_t) (seq >> 8), (uint8_t) seq, (uint8_t) (now >> 24),
                          (uint8_t) (now >> 16), (uint8_t) (now >> 8), (uint8_t) now, 0xA5};
    const bool first = first_inject_;
    if (!port_->inject(own_id_, false, false, d, sizeof(d)))
      return;
    if (first) {
      first_inject_ = false;
      this->rec_(unseen ? 'i' : 'I', d[2], 0);
    }
    if (unseen && stall_ms_ != 0 && phase_ == FORCED) {
      stalls_++;
      esphome::delay(stall_ms_);  // a slow loop pass, as any other component can cause
    }
  }

  void snapshot_(const char *what) {
    last_ = what;
    const Hw h = hw_();
    twai_node_status_t s{};
    twai_node_get_info(port_->*Peek::NODE, &s, nullptr);
    const auto &c = port_->counters();
    ESP_LOGW("busoff",
             "RX %s %s run=%u drv=%u hw=%02X rm=%u tec=%u rec=%u qfree=%u idle=%u out=%u held=%u pool=%u loop=%u "
             "offs=%u err=%u fail=%u recov=%u untr=%u ok=%u age1=%u agemax=%u stalls=%u",
             name_, what, (unsigned) run_, (unsigned) s.state, h.status, h.reset, h.tec, h.rec,
             (unsigned) s.tx_queue_remaining, twai_node_transmit_wait_all_done(port_->*Peek::NODE, 0) == ESP_OK,
             (port_->*Peek::TRACKER).size(), port_->*Peek::HELD, (port_->*Peek::POOL).in_use(),
             port_->*Peek::LOOP_STATE, (unsigned) offs_, (unsigned) err_, (unsigned) (c.tx_fail.load() - fail0_),
             (unsigned) (c.recoveries.load() - recov0_), (unsigned) (c.untracked_completions.load() - untracked0_),
             (unsigned) ok_, (unsigned) first_age_, (unsigned) max_age_, (unsigned) stalls_);
  }

  /// us since the fault: event a>b, hardware status, tec/rec, tracker/held, error count.
  void print_() {
    tracing_ = false;
    esp_timer_stop(sample_timer_);
    const uint32_t n = n_ < DEPTH ? n_.load() : DEPTH;
    for (uint32_t i = 0; i < n; i += 4) {
      char buf[220];
      int w = 0;
      for (uint32_t j = i; j < n && j < i + 4; j++) {
        const Rec &r = trace_[j];
        w += snprintf(buf + w, sizeof(buf) - w, " |%" PRIu32 " %c%u>%u %02X%s %u/%u o%u h%u e%u", r.us - start_us_,
                      r.what, r.a, r.b, r.hw.status, r.hw.reset ? "R" : "", r.hw.tec, r.hw.rec, r.out, r.held, r.err);
      }
      ESP_LOGI("busoff", "RXT %s %u%s", name_, (unsigned) run_, buf);
    }
    if (n_ > DEPTH)
      ESP_LOGW("busoff", "RXT %s lost=%u", name_, (unsigned) (n_ - DEPTH));
  }

  void finish_(const char *verdict) {
    if (verdict != nullptr) {
      this->snapshot_(verdict);
      const bool show = run_ == 0 || offs_ > 1;
      if (show && tracing_)
        this->print_();
    }
    tracing_ = false;
    esp_timer_stop(sample_timer_);
    if (++run_ < runs_) {
      enter_(PREP);
      return;
    }
    ESP_LOGW("busoff", "RX %s BATCH %c%c%c dur=%u stall=%u runs=%u mute=%u", name_, kind_, mode_, order_,
             (unsigned) dur_ms_, (unsigned) stall_ms_, (unsigned) runs_, (unsigned) mutes_);
    port_->*Peek::PRIORITY = true;
    phase_ = IDLE;
  }

  GatewayPort *port_{nullptr};
  const char *name_{""}, *last_{"none"};
  gpio_num_t rx_{GPIO_NUM_NC};
  uint32_t own_id_{0}, peer_id_{0};
  esp_timer_handle_t restore_timer_{nullptr}, sample_timer_{nullptr}, swap_timer_{nullptr};
  bool attached_{false}, boot_timer_{false};
  Phase phase_{IDLE};
  uint32_t phase_ms_{0};
  char kind_{'N'}, mode_{'L'}, order_{'P'};
  uint32_t dur_ms_{0}, stall_ms_{0}, runs_{0}, watch_ms_{0}, run_{0}, mutes_{0}, seq_{0}, stalls_{0};
  uint32_t heard_{0}, peer_n_{0}, foreign_{0}, ok_mark_{0};
  uint32_t fail0_{0}, recov0_{0}, untracked0_{0}, start_us_{0};
  volatile bool restored_{true}, tracing_{false}, first_inject_{false};
  volatile uint32_t ok_{0}, offs_{0}, first_age_{0}, max_age_{0};
  volatile uint16_t err_{0};
  uint8_t key_{0};
  std::atomic<uint32_t> n_{0};
  Rec trace_[DEPTH]{};
};

// Out of the class and not inline: Xtensa cannot place literals of inline IRAM functions.
bool IRAM_ATTR RxFault::on_rx(twai_node_handle_t, const twai_rx_done_event_data_t *, void *ctx) {
  (static_cast<RxFault *>(ctx)->port_->*Peek::ON_RX)();
  return false;
}

bool IRAM_ATTR RxFault::on_error(twai_node_handle_t, const twai_error_event_data_t *e, void *ctx) {
  auto *self = static_cast<RxFault *>(ctx);
  self->err_ = self->err_ + 1;
  (self->port_->*Peek::ON_ERROR)(e->err_flags);
  return false;
}

bool IRAM_ATTR RxFault::on_state(twai_node_handle_t, const twai_state_change_event_data_t *e, void *ctx) {
  auto *self = static_cast<RxFault *>(ctx);
  (self->port_->*Peek::ON_STATE)(e);
  self->rec_('S', e->old_sta, e->new_sta);
  self->first_inject_ = true;
  if (e->new_sta == TWAI_ERROR_BUS_OFF)
    self->offs_ = self->offs_ + 1;
  return false;
}

bool IRAM_ATTR RxFault::on_tx(twai_node_handle_t, const twai_tx_done_event_data_t *e, void *ctx) {
  auto *self = static_cast<RxFault *>(ctx);
  const uint8_t *d = e->done_tx_frame->buffer;
  const uint32_t t = (uint32_t) d[3] << 24 | (uint32_t) d[4] << 16 | (uint32_t) d[5] << 8 | d[6];
  const uint32_t age = (uint32_t) (esp_timer_get_time() / 1000) - t;
  const bool ok = e->is_tx_success;
  const uint8_t seq = d[2];
  (self->port_->*Peek::ON_TX)(e);
  if (ok) {
    if (self->ok_ == 0)
      self->first_age_ = age;
    if (age > self->max_age_)
      self->max_age_ = age;
    if (self->ok_ < 3 && self->restored_)
      self->rec_('T', seq, 1);
    self->ok_ = self->ok_ + 1;
  } else {
    self->rec_('T', seq, 0);
  }
  return false;
}

inline RxFault rx_faults[2];  // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)
inline Console rx_console;    // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)

/// Call every 50 ms. One console serves both ports; "REBOOT" restarts the setup variant.
inline void rx_commands(bool rail_ok, uint8_t ports) {
  if (!rx_console.poll())
    return;
  if (strcmp(rx_console.line, "REBOOT") == 0)
    esp_restart();
  for (uint8_t i = 0; i < ports; i++)
    rx_faults[i].command(rx_console.line, rail_ok);
}

}  // namespace busoff

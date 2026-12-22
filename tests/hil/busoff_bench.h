#pragma once
// Bench only (#298, #77, #70): bus-off injector, victim trace and numbered-frame witness.
// Used by the busoff-*.yaml images and nothing else. Never copy this into a component.
//
// Mechanism: the injector finds the victim's start of frame on its own RXD, waits until the
// frame is inside the 0xFF part of the payload and drives its TXD low for PULSE_BITS. The
// victim sends recessive, reads dominant and takes a bit error: TEC +8 per hit, bus-off at 256.
// TXD is switched in the GPIO matrix from the TWAI signal to the GPIO output register and back;
// the TWAI controller stays enabled and is the witness afterwards.
#include <atomic>
#include <cstdint>
#include <cstdio>

#include "driver/gpio.h"
#ifdef USE_ESP32_VARIANT_ESP32
#include "driver/uart.h"
#else
#include "driver/usb_serial_jtag.h"
#endif
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "soc/gpio_reg.h"
#include "soc/gpio_sig_map.h"

#include "esphome/components/can_gateway/can_gateway.h"
#include "esphome/core/hal.h"
#include "esphome/core/log.h"

namespace busoff {

using esphome::can_gateway::GatewayPort;

static constexpr uint32_t BIT_US = 8;  // 125 kbit/s
static constexpr uint32_t IDLE_US = 9 * BIT_US;
static constexpr uint32_t PULSE_BITS = 3;  // stuffing leaves at least one recessive bit in any two
// Payload is seq[3] + 5 x 0xFF: the recessive part spans about bit 51 to 99 after SOF.
static constexpr uint32_t PULSE_AT_US = 66 * BIT_US;
static constexpr uint32_t MAX_PULSES = 48;
static constexpr uint32_t MAX_RUN_US = 150000;
static constexpr uint32_t SILENCE_US = 40000;
static constexpr uint32_t LISTEN_MS = 5000;

inline uint32_t get_seq(const uint8_t *d) { return ((uint32_t) d[0] << 16) | ((uint32_t) d[1] << 8) | d[2]; }

inline bool send_seq(GatewayPort *port, uint32_t can_id, uint32_t seq) {
  const uint8_t d[8] = {(uint8_t) (seq >> 16), (uint8_t) (seq >> 8), (uint8_t) seq, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
  return port->inject(can_id, false, false, d, sizeof(d));
}

/// Checks the numbered frames of one sender. Loop context.
struct SeqCheck {
  uint32_t n{0}, last{0}, missing{0}, dup{0}, back{0}, last_ms{0};
  void feed(const char *who, uint32_t seq) {
    const uint32_t now = esphome::millis();
    if (n != 0 && seq != last + 1) {
      if (seq == last) {
        dup++;
      } else if (seq < last) {
        back++;
      } else {
        missing += seq - last - 1;
      }
      ESP_LOGW("busoff", "BO seq %s last=%u got=%u silent_ms=%u", who, (unsigned) last, (unsigned) seq,
               (unsigned) (now - last_ms));
    }
    n++;
    last = seq;
    last_ms = now;
  }
};

/// Reads whole lines from the console the logger already owns. Returns true on a complete line.
struct Console {
  char line[24]{};
  uint8_t len{0};
  bool poll() {
    uint8_t c;
    while (read_(&c)) {
      if (c == '\n' || c == '\r') {
        line[len] = 0;
        const bool some = len != 0;
        len = 0;
        if (some)
          return true;
      } else if (len < sizeof(line) - 1) {
        line[len++] = (char) c;
      }
    }
    return false;
  }

 protected:
  static bool read_(uint8_t *c) {
#ifdef USE_ESP32_VARIANT_ESP32
    return uart_read_bytes(UART_NUM_0, c, 1, 0) == 1;
#else
    return usb_serial_jtag_read_bytes(c, 1, 0) == 1;
#endif
  }
};

/// One command gives one bounded run. Nothing stays armed between runs or after boot.
class Injector {
 public:
  void configure(gpio_num_t tx, gpio_num_t rx, uint32_t victim_id, uint32_t own_id) {
    tx_ = tx;
    rx_ = rx;
    victim_id_ = victim_id;
    own_id_ = own_id;
  }

  SeqCheck victim;
  uint32_t foreign{0};

  void on_frame(uint32_t can_id, bool extended, bool rtr, uint8_t dlc, const uint8_t *data) {
    if (can_id == victim_id_ && !extended && !rtr && dlc == 8) {
      victim.feed("witness", get_seq(data));
      return;
    }
    if (foreign++ == 0)
      ESP_LOGE("busoff", "BO foreign id=0x%X ext=%u: injector locked until reboot", (unsigned) can_id, extended);
  }

  /// Call every 10 ms.
  void tick(GatewayPort *port, bool rail_ok) {
    const uint32_t now = esphome::millis();
    if (!rail_ok || !port->operational()) {
      listening_ = false;
    } else if (!listening_) {
      listening_ = true;
      listen_start_ms_ = now;
    }
    if (console_.poll())
      this->command_(now);
    if (pending_ != 0 && now - pending_ms_ >= 50) {  // own frames are off the wire by now
      const uint32_t pulses = pending_;
      pending_ = 0;
      const char *why = this->refusal_(now);
      if (why != nullptr) {
        ESP_LOGW("busoff", "BO REFUSED %s", why);
      } else {
        this->fire_(port, pulses);
      }
    }
    // Own traffic: only after the listen phase and only while the victim is there to acknowledge.
    if (pending_ == 0 && now - sent_ms_ >= 100 && this->refusal_(now) == nullptr) {
      sent_ms_ = now;
      if (send_seq(port, own_id_, tx_seq_)) {
        tx_seq_++;
      } else {
        tx_refused_++;
      }
    }
  }

  void report(GatewayPort *port) {
    uint16_t tec = 0, rec = 0;
    port->read_error_counters(tec, rec);
    ESP_LOGI("busoff", "BO wit t=%u n=%u last=%u miss=%u dup=%u back=%u foreign=%u tx=%u txref=%u tec=%u rec=%u",
             (unsigned) esphome::millis(), (unsigned) victim.n, (unsigned) victim.last, (unsigned) victim.missing,
             (unsigned) victim.dup, (unsigned) victim.back, (unsigned) foreign, (unsigned) tx_seq_,
             (unsigned) tx_refused_, tec, rec);
  }

 protected:
  void command_(uint32_t now) {
    unsigned pulses = 0;
    if (sscanf(console_.line, "BUSOFF %u", &pulses) != 1 || pulses == 0 || pulses > MAX_PULSES) {
      ESP_LOGW("busoff", "BO REFUSED command");
      return;
    }
    pending_ = pulses;
    pending_ms_ = now;
  }

  const char *refusal_(uint32_t now) const {
    if (!listening_)
      return "port or rail not ready";
    if (now - listen_start_ms_ < LISTEN_MS)
      return "still listening";
    if (foreign != 0)
      return "foreign id seen";
    if (victim.n == 0 || now - victim.last_ms > 500)
      return "victim not heard";
    return nullptr;
  }

  void fire_(GatewayPort *port, uint32_t max_pulses) {
    const uint32_t reg = GPIO_FUNC0_OUT_SEL_CFG_REG + 4 * (uint32_t) tx_;
    const uint32_t twai_sel = REG_READ(reg);
    const uint32_t gpio_sel = (twai_sel & ~GPIO_FUNC0_OUT_SEL_M) | SIG_GPIO_OUT_IDX;
    gpio_set_level(tx_, 0);  // takes effect only while the matrix selects the GPIO register
    static uint16_t tec[MAX_PULSES], rec[MAX_PULSES];
    static uint32_t at[MAX_PULSES];
    uint32_t pulses = 0, dominant = 0, sofs = 0;
    static portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
    const int64_t start = esp_timer_get_time();
    int64_t high_since = start, last_sof = start;
    bool high = false;
    while (pulses < max_pulses) {
      const int level = gpio_get_level(rx_);
      const int64_t now = esp_timer_get_time();
      if (now - start > MAX_RUN_US || now - last_sof > SILENCE_US)
        break;
      if (level != 0) {
        if (!high)
          high_since = now;
        high = true;
        continue;
      }
      const bool sof = high && now - high_since >= IDLE_US;
      high = false;
      if (!sof)
        continue;
      sofs++;
      last_sof = now;
      portENTER_CRITICAL(&mux);
      while (esp_timer_get_time() - now < PULSE_AT_US) {
      }
      const int64_t on = esp_timer_get_time();
      REG_WRITE(reg, gpio_sel);
      while (esp_timer_get_time() - on < PULSE_BITS * BIT_US) {
      }
      const int echo = gpio_get_level(rx_);
      REG_WRITE(reg, twai_sel);
      portEXIT_CRITICAL(&mux);
      dominant += echo == 0;
      at[pulses] = (uint32_t) (on - start);
      port->read_error_counters(tec[pulses], rec[pulses]);
      pulses++;
    }
    const uint32_t took = (uint32_t) (esp_timer_get_time() - start);
    gpio_set_level(tx_, 1);
    ESP_LOGI("busoff", "BO FIRED t=%u pulses=%u limit=%u dominant=%u sofs=%u took_us=%u matrix_restored=%u",
             (unsigned) (start / 1000), (unsigned) pulses, (unsigned) max_pulses, (unsigned) dominant, (unsigned) sofs,
             (unsigned) took, REG_READ(reg) == twai_sel);
    for (uint32_t i = 0; i < pulses; i += 8) {
      char buf[160];
      int w = 0;
      for (uint32_t j = i; j < pulses && j < i + 8; j++)
        w += snprintf(buf + w, sizeof(buf) - w, " %u:%u/%u", (unsigned) at[j], tec[j], rec[j]);
      ESP_LOGI("busoff", "BO own us:tec/rec%s", buf);
    }
  }

  gpio_num_t tx_{GPIO_NUM_NC}, rx_{GPIO_NUM_NC};
  uint32_t victim_id_{0}, own_id_{0};
  Console console_;
  bool listening_{false};
  uint32_t listen_start_ms_{0}, pending_{0}, pending_ms_{0}, sent_ms_{0}, tx_seq_{0}, tx_refused_{0};
};

/// Numbered sender on the port under test, with a 500 us trace of TEC, REC and bus-off.
class Victim {
 public:
  SeqCheck witness;

  void start(GatewayPort *port, const char *name, uint32_t own_id, uint32_t witness_id) {
    name_ = name;
    own_id_ = own_id;
    witness_id_ = witness_id;
    port_ = port;
    esp_timer_create_args_t args{};
    args.callback = [](void *arg) { static_cast<Victim *>(arg)->sample_(); };
    args.arg = this;
    args.name = "bo_trace";
    esp_timer_handle_t timer = nullptr;
    if (esp_timer_create(&args, &timer) != ESP_OK || esp_timer_start_periodic(timer, 500) != ESP_OK)
      ESP_LOGE("busoff", "BO trace timer failed");
  }

  void on_frame(uint32_t can_id, uint8_t dlc, const uint8_t *data) {
    if (can_id == witness_id_ && dlc == 8)
      witness.feed(name_, get_seq(data));
  }

  /// Call every 10 ms. Every attempt takes a number, so a refused one is a known gap.
  void tick(bool enabled) {
    if (!enabled || port_ == nullptr)
      return;
    const uint32_t seq = seq_++;
    if (send_seq(port_, own_id_, seq)) {
      accepted_++;
      if (run_ != 0)
        ESP_LOGW("busoff", "BO refused %s first=%u last=%u n=%u", name_, (unsigned) run_first_, (unsigned) (seq - 1),
                 (unsigned) run_);
      run_ = 0;
    } else {
      if (run_++ == 0)
        run_first_ = seq;
      refused_++;
    }
  }

  void report() {
    if (port_ == nullptr)
      return;
    const auto &c = port_->counters();
    uint16_t tec = 0, rec = 0;
    port_->read_error_counters(tec, rec);
    ESP_LOGI("busoff",
             "BO vic %s t=%u seq=%u acc=%u ref=%u run=%u off=%u tec=%u rec=%u recov=%u txfail=%u injref=%u untr=%u "
             "dbl=%u wn=%u wmiss=%u wdup=%u wback=%u",
             name_, (unsigned) esphome::millis(), (unsigned) seq_, (unsigned) accepted_, (unsigned) refused_,
             (unsigned) run_, port_->is_bus_off(), tec, rec, (unsigned) c.recoveries.load(),
             (unsigned) c.tx_fail.load(), (unsigned) c.inject_refused.load(), (unsigned) c.untracked_completions.load(),
             (unsigned) c.double_release_refusals.load(), (unsigned) witness.n, (unsigned) witness.missing,
             (unsigned) witness.dup, (unsigned) witness.back);
    const uint32_t head = head_.load(std::memory_order_acquire);
    if (head - tail_ > DEPTH) {
      ESP_LOGW("busoff", "BO trace %s lost=%u", name_, (unsigned) (head - tail_ - DEPTH));
      tail_ = head - DEPTH;
    }
    while (tail_ != head) {
      char buf[200];
      int w = 0;
      for (int i = 0; i < 8 && tail_ != head; i++, tail_++) {
        const Sample &s = ring_[tail_ % DEPTH];
        w += snprintf(buf + w, sizeof(buf) - w, " %u:%u/%u%s", (unsigned) s.us, s.tec, s.rec, s.off ? "B" : "");
      }
      ESP_LOGI("busoff", "BO trace %s us:tec/rec%s", name_, buf);
    }
  }

 protected:
  static constexpr uint32_t DEPTH = 512;
  struct Sample {
    uint32_t us;
    uint16_t tec, rec;
    bool off;
  };

  void sample_() {
    Sample s{(uint32_t) esp_timer_get_time(), 0, 0, port_->is_bus_off()};
    if (!port_->read_error_counters(s.tec, s.rec))
      return;
    if (s.tec == prev_.tec && s.rec == prev_.rec && s.off == prev_.off)
      return;
    prev_ = s;
    const uint32_t head = head_.load(std::memory_order_relaxed);
    ring_[head % DEPTH] = s;
    head_.store(head + 1, std::memory_order_release);
  }

  const char *name_{""};
  uint32_t own_id_{0}, witness_id_{0};
  GatewayPort *port_{nullptr};
  uint32_t seq_{0}, accepted_{0}, refused_{0}, run_{0}, run_first_{0};
  Sample ring_[DEPTH]{};
  Sample prev_{};
  std::atomic<uint32_t> head_{0};
  uint32_t tail_{0};
};

// One injector per image, one victim per port.
inline Injector injector;  // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)
inline Victim victims[2];  // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)

}  // namespace busoff

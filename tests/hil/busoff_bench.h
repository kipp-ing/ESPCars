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
// Repeat mode: every shot passes the same refusal checks as a single one.
static constexpr uint32_t MAX_SHOTS = 60, MIN_SHOT_PERIOD_MS = 1000, MAX_REPEAT_S = 60;
// Own numbered traffic: 100 ms by default, faster only for a bounded time.
static constexpr uint32_t OWN_PERIOD_MS = 100, MIN_OWN_PERIOD_MS = 10, MAX_LOAD_S = 90;
// After a shot: own frames wait for the victim. Without its acknowledge every one costs TEC here,
// until the injector goes bus-off itself. Frames still in the ring count as heard this long.
static constexpr uint32_t DRAIN_MS = 50;
static constexpr uint32_t NO_ID = UINT32_MAX;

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
  char line[40]{};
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

/// Commands: "BUSOFF <pulses>" gives one run, "REPEAT <pulses> <period_ms> <seconds>" a bounded
/// series, "LOAD <period_ms> <seconds>" faster own traffic. Nothing is armed at boot.
class Injector {
 public:
  /// relay_id: numbered frames of the other segment that the victim may forward to this one.
  void configure(gpio_num_t tx, gpio_num_t rx, uint32_t victim_id, uint32_t own_id, uint32_t relay_id = NO_ID) {
    tx_ = tx;
    rx_ = rx;
    victim_id_ = victim_id;
    own_id_ = own_id;
    relay_id_ = relay_id;
  }

  SeqCheck victim, relay;
  uint32_t foreign{0};

  void on_frame(uint32_t can_id, bool extended, bool rtr, uint8_t dlc, const uint8_t *data) {
    if (can_id == victim_id_ && !extended && !rtr && dlc == 8) {
      victim.feed("witness", get_seq(data));
      return;
    }
    if (can_id == relay_id_ && !extended && !rtr && dlc == 8) {
      relay.feed("relay", get_seq(data));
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
    this->repeat_(now);
    if (pending_ != 0 && now - pending_ms_ >= 50) {  // own frames are off the wire by now
      const uint32_t pulses = pending_;
      pending_ = 0;
      const char *why = this->refusal_(now);
      if (why != nullptr) {
        ESP_LOGW("busoff", "BO REFUSED %s", why);
      } else {
        this->fire_(port, pulses);
        fired_ = true;
        fired_ms_ = esphome::millis();
      }
    }
    // Own traffic: only after the listen phase and only while the victim is there to acknowledge.
    if (own_period_ms_ != OWN_PERIOD_MS && now - load_start_ms_ >= load_ms_) {
      own_period_ms_ = OWN_PERIOD_MS;
      ESP_LOGI("busoff", "BO LOAD done tx=%u", (unsigned) tx_seq_);
    }
    if (pending_ == 0 && now - sent_ms_ >= own_period_ms_ && this->refusal_(now) == nullptr &&
        (!fired_ || victim.last_ms - fired_ms_ - DRAIN_MS < 0x80000000u)) {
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
    if (relay_id_ != NO_ID)
      ESP_LOGI("busoff", "BO relay t=%u n=%u last=%u miss=%u dup=%u back=%u", (unsigned) esphome::millis(),
               (unsigned) relay.n, (unsigned) relay.last, (unsigned) relay.missing, (unsigned) relay.dup,
               (unsigned) relay.back);
  }

 protected:
  void command_(uint32_t now) {
    unsigned pulses = 0, period = 0, seconds = 0;
    if (sscanf(console_.line, "LOAD %u %u", &period, &seconds) == 2 && period >= MIN_OWN_PERIOD_MS &&
        period < OWN_PERIOD_MS && seconds != 0 && seconds <= MAX_LOAD_S) {
      own_period_ms_ = period;
      load_start_ms_ = now;
      load_ms_ = seconds * 1000;
      ESP_LOGI("busoff", "BO LOAD period_ms=%u s=%u tx=%u", period, seconds, (unsigned) tx_seq_);
      return;
    }
    if (pending_ == 0 && repeat_ms_ == 0) {
      if (sscanf(console_.line, "BUSOFF %u", &pulses) == 1 && pulses != 0 && pulses <= MAX_PULSES) {
        pending_ = pulses;
        pending_ms_ = now;
        return;
      }
      if (sscanf(console_.line, "REPEAT %u %u %u", &pulses, &period, &seconds) == 3 && pulses != 0 &&
          pulses <= MAX_PULSES && period >= MIN_SHOT_PERIOD_MS && period <= 60000 && seconds != 0 &&
          seconds <= MAX_REPEAT_S) {
        repeat_pulses_ = pulses;
        repeat_period_ms_ = period;
        repeat_start_ms_ = now;
        repeat_ms_ = seconds * 1000;
        repeat_shots_ = 0;
        ESP_LOGI("busoff", "BO REPEAT start t=%u s=%u", (unsigned) now, seconds);
        return;
      }
    }
    ESP_LOGW("busoff", "BO REFUSED command");
  }

  /// A shot waits until the victim is back on the bus, so its recovery backoff sets the real rate.
  void repeat_(uint32_t now) {
    if (repeat_ms_ == 0 || pending_ != 0)
      return;
    if (foreign != 0 || repeat_shots_ >= MAX_SHOTS || now - repeat_start_ms_ >= repeat_ms_) {
      ESP_LOGI("busoff", "BO REPEAT done t=%u shots=%u foreign=%u", (unsigned) now, (unsigned) repeat_shots_,
               (unsigned) foreign);
      repeat_ms_ = 0;
      return;
    }
    if ((repeat_shots_ != 0 && now - repeat_shot_ms_ < repeat_period_ms_) || this->refusal_(now) != nullptr)
      return;
    repeat_shots_++;
    repeat_shot_ms_ = now;
    pending_ = repeat_pulses_;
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
  uint32_t victim_id_{NO_ID}, own_id_{0}, relay_id_{NO_ID};
  uint32_t repeat_pulses_{0}, repeat_period_ms_{0}, repeat_start_ms_{0}, repeat_ms_{0}, repeat_shots_{0},
      repeat_shot_ms_{0};
  uint32_t own_period_ms_{OWN_PERIOD_MS}, load_start_ms_{0}, load_ms_{0};
  Console console_;
  bool listening_{false}, fired_{false};
  uint32_t fired_ms_{0};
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

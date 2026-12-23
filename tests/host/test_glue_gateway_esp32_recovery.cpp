// CG-HLT-11, CG-HLT-12: the classic ESP32 counts receive errors while bus-off and then never ends its recovery (#328).
// The register model follows the traces in #328 and the SJA1000 rules the chip inherits: the counters are writable
// in reset mode only, REC not while bus-off, and TEC = 255 starts a new bus-off, which clears REC. Receive errors
// while bus-off also leave `dirty` state inside: TEC then rises with every frame sent. Only a peripheral reset ends it.
#define CAN_GATEWAY_TWAI_FD 0
#define USE_ESP32_VARIANT_ESP32
#include "harness.h"
#include <cstdint>

struct twai_dev_t {
  static constexpr uint32_t SEQUENCES = 128;  // of 11 recessive bits, ISO 11898-1
  bool reset = false, bus_off = false, irq = false, dirty = false, configured = true;
  uint32_t tec = 0, rec = 0, writes = 0;
  struct {
    struct {
      uint32_t val;
    } acr[4], amr[4];
  } acceptance_filter{{{1}, {2}, {3}, {4}}, {{5}, {6}, {7}, {8}}};  // in reset mode also the TX buffer

  void enter_bus_off() {
    bus_off = reset = irq = true;
    tec = SEQUENCES;
    rec = 0;
  }
  void receive_errors(uint32_t value) {
    rec = value;
    dirty = true;
  }
  void idle(uint32_t sequences) {
    if (!bus_off || reset)
      return;
    tec = sequences < tec ? tec - sequences : 0;
    if (tec == 0 && rec == 0) {
      bus_off = false;
      irq = true;
    }
  }
};
static twai_dev_t twai_hw;
#define TWAI_LL_GET_HW(controller_id) ((controller_id) == 0 ? &twai_hw : nullptr)
static constexpr uint32_t TWAI_LL_STATUS_BS = 0x80;
static uint32_t twai_ll_get_status(twai_dev_t *hw) { return hw->bus_off ? TWAI_LL_STATUS_BS : 0; }
static uint32_t twai_ll_get_rec(twai_dev_t *hw) { return hw->rec; }
static uint32_t twai_ll_get_tec(twai_dev_t *hw) { return hw->tec; }
static bool twai_ll_is_in_reset_mode(twai_dev_t *hw) { return hw->reset; }
static void twai_ll_enter_reset_mode(twai_dev_t *hw) {
  hw->reset = true;
  hw->writes++;
}
static void twai_ll_set_tec(twai_dev_t *hw, uint32_t tec) {
  hw->writes++;
  if (!hw->reset)
    return;
  hw->tec = tec;
  if (tec == 255)
    hw->enter_bus_off();
}
struct twai_ll_reg_save_t {
  uint8_t tx_error_counter_reg, rx_error_counter_reg;
  bool configured;
};
static void twai_ll_save_reg(twai_dev_t *hw, twai_ll_reg_save_t *regs) {
  CHECK(hw->reset);
  *regs = {static_cast<uint8_t>(hw->tec), static_cast<uint8_t>(hw->rec), hw->configured};
}
static void twai_ll_restore_reg(twai_dev_t *hw, const twai_ll_reg_save_t *regs) {
  CHECK(hw->reset);
  hw->tec = regs->tx_error_counter_reg;
  hw->rec = regs->rx_error_counter_reg;
  hw->configured = regs->configured;
}
static void twai_ll_enable_extended_reg_layout(twai_dev_t *) {}
static void twai_ll_reset_register(int) {
  const uint32_t writes = twai_hw.writes;
  twai_hw = {};
  twai_hw.reset = true;  // the reset state of the controller
  twai_hw.configured = false;
  twai_hw.writes = writes + 1;
}
#define PERIPH_RCC_ATOMIC()
static uint32_t twai_ll_get_and_clear_intrs(twai_dev_t *hw) {
  const bool was = hw->irq;
  hw->irq = false;
  return was;
}

#include "gateway_rec_clear.inc"
#include "gateway_priority_test.inc"

namespace gateway_diagnostics_test {

struct Esp32Fixture : PriorityFixture {
  DriverModel driver{*this, true};

  Esp32Fixture() {
    dest.tx_priority_ = false;
    twai_hw = {};
    recover_node = [inner = recover_node] {
      inner();
      twai_hw.reset = false;  // all that twai_node_recover() does to the controller
    };
  }
  void enter_bus_off() {
    driver.enter_bus_off();
    twai_hw.enter_bus_off();
    twai_hw.irq = false;  // the driver's ISR took it
  }
  // The driver's ISR: a recovery is reported by the controller, never by the port.
  void isr() {
    if (twai_hw.irq && !twai_hw.bus_off)
      driver.recovered();
    twai_hw.irq = false;
  }
  // The driver's workaround for an invalid receive frame resets the controller in the bus-off interrupt (#331):
  // the bus-off is over, TEC stays at 128, and the driver then reports each `state` it sees.
  void lose_bus_off(std::initializer_list<int> states, uint32_t tec = 128) {
    twai_hw.bus_off = twai_hw.reset = false;
    twai_hw.tec = tec;
    for (int sta : states) {
      if (sta == TWAI_ERROR_ACTIVE && driver_state == TWAI_ERROR_BUS_OFF) {
        driver.recovering = true;
        driver.recovered();  // restarts TX on exactly this transition
        if (driver.mounted != nullptr && twai_hw.reset)
          twai_hw.acceptance_filter.acr[0].val = 0xEE;
      } else {
        state(sta);
      }
      driver_state = sta;
      if (!twai_hw.irq || !twai_hw.bus_off)
        continue;
      twai_hw.irq = false;
      driver_state = TWAI_ERROR_BUS_OFF;
      if (driver.mounted != nullptr) {
        driver.enter_bus_off();
      } else {
        driver.bus_off = true;
        state(TWAI_ERROR_BUS_OFF);
      }
      return;
    }
  }
  int driver_state = TWAI_ERROR_BUS_OFF;
  void check_full_recovery(uint32_t due) {
    CHECK(dest.is_bus_off());
    CHECK(twai_hw.bus_off);
    dest.loop_(due - 1);
    const unsigned before = driver.recovers;
    dest.loop_(due);
    CHECK_EQ(driver.recovers, before + 1);
    twai_hw.idle(twai_dev_t::SEQUENCES - 1);
    isr();
    CHECK(dest.is_bus_off());  // never early
    twai_hw.idle(1);
    isr();
    CHECK(!dest.is_bus_off());
    dest.loop_(due + 1);
    CHECK_EQ(dest.counters_.recoveries.load(), 1u);
    CHECK_EQ(twai_hw.acceptance_filter.acr[0].val, 1u);
    driver.check_ownership();
  }
};

// Traced on Purple: the workaround at bus-off entry leaves REC 0, 1.6 ms later noise has it at 128.
TEST(esp32_rec_risen_before_the_recovery_does_not_block_it) {
  Esp32Fixture f;
  CHECK(f.inject(0x700));
  CHECK(f.inject(0x500, 0xA5));
  f.enter_bus_off();
  f.dest.loop_(1);
  twai_hw.receive_errors(128);
  f.dest.loop_(101);
  CHECK(!twai_hw.irq);  // the re-triggered bus-off is not reported as a new one
  CHECK(f.dest.is_bus_off());
  twai_hw.idle(twai_dev_t::SEQUENCES - 1);
  f.isr();
  CHECK(f.dest.is_bus_off());  // never early
  twai_hw.idle(1);
  f.isr();
  CHECK(!f.dest.is_bus_off());
  CHECK(!twai_hw.dirty && twai_hw.configured);
  f.dest.loop_(102);
  f.driver.sent();
  CHECK(f.driver.wire == (std::vector<DriverModel::Wire>{{0x500, 0xA5}}));  // queued before, sent once
  CHECK_EQ(f.dest.counters_.tx_fail.load(), 1u);
  CHECK_EQ(f.dest.counters_.recoveries.load(), 1u);
  CHECK_EQ(f.dest.tx_pending_(), 0);
}

TEST(esp32_rec_risen_during_the_recovery_restarts_it_in_full) {
  Esp32Fixture f;
  CHECK(f.inject(0x700));
  f.enter_bus_off();
  f.dest.loop_(1);
  f.dest.loop_(101);
  twai_hw.idle(100);
  twai_hw.receive_errors(16);
  twai_hw.idle(1000);
  f.isr();
  CHECK(f.dest.is_bus_off());
  f.dest.loop_(300);
  CHECK_EQ(f.driver.recovers, 1u);
  f.dest.loop_(301);  // the next attempt of the unchanged schedule
  CHECK_EQ(f.driver.recovers, 2u);
  twai_hw.idle(twai_dev_t::SEQUENCES - 1);
  f.isr();
  CHECK(f.dest.is_bus_off());
  twai_hw.idle(1);
  f.isr();
  CHECK(!f.dest.is_bus_off());
  CHECK(!twai_hw.dirty && twai_hw.configured);
}

// 128 sequences can take longer than one backoff step on a slow or busy bus.
TEST(esp32_running_recovery_is_not_restarted) {
  Esp32Fixture f;
  CHECK(f.inject(0x700));
  f.enter_bus_off();
  f.dest.loop_(1);
  f.dest.loop_(101);
  twai_hw.idle(100);
  f.dest.loop_(301);
  CHECK_EQ(f.driver.recovers, 2u);
  CHECK_EQ(twai_hw.writes, 0u);
  twai_hw.idle(28);
  f.isr();
  CHECK(!f.dest.is_bus_off());
}

// The recovery ended, its interrupt is still pending, and a receive error came already.
TEST(esp32_finished_recovery_keeps_its_interrupt) {
  Esp32Fixture f;
  CHECK(f.inject(0x700));
  f.enter_bus_off();
  f.dest.loop_(1);
  f.dest.loop_(101);
  twai_hw.idle(twai_dev_t::SEQUENCES);
  twai_hw.rec = 1;
  f.dest.loop_(301);
  CHECK_EQ(twai_hw.writes, 0u);
  CHECK(twai_hw.irq);
  f.isr();
  CHECK(!f.dest.is_bus_off());
}

// Traced on Purple: BUS_OFF, 6 us later PASSIVE, then ACTIVE. The driver restarts TX on BUS_OFF to ACTIVE only.
TEST(esp32_bus_off_lost_to_passive_takes_the_full_recovery) {
  Esp32Fixture f;
  CHECK(f.inject(0x700));
  CHECK(f.inject(0x500, 0xA5));
  f.enter_bus_off();
  f.lose_bus_off({TWAI_ERROR_PASSIVE, TWAI_ERROR_ACTIVE});
  f.dest.loop_(1);
  f.check_full_recovery(101);
  f.driver.sent();
  CHECK(f.driver.wire == (std::vector<DriverModel::Wire>{{0x500, 0xA5}}));
  CHECK_EQ(f.dest.counters_.tx_fail.load(), 1u);
  CHECK_EQ(f.dest.tx_pending_(), 0);
}

// Straight to ACTIVE the driver would send at once, without the 128 x 11 recessive bits.
TEST(esp32_bus_off_lost_to_active_takes_the_full_recovery) {
  Esp32Fixture f;
  CHECK(f.inject(0x700));
  CHECK(f.inject(0x500, 0xA5));
  CHECK(f.inject(0x400, 0xA6));
  f.enter_bus_off();
  f.lose_bus_off({TWAI_ERROR_ACTIVE});
  f.dest.loop_(1);
  f.check_full_recovery(101);
  f.driver.sent();
  CHECK(f.driver.wire == (std::vector<DriverModel::Wire>{{0x400, 0xA6}}));  // the driver had mounted 0x500: failed
  CHECK_EQ(f.dest.counters_.tx_fail.load(), 2u);
  CHECK_EQ(f.dest.tx_pending_(), 0);
}

TEST(esp32_bus_off_lost_during_the_recovery_waits_for_the_next_attempt) {
  Esp32Fixture f;
  CHECK(f.inject(0x700));
  CHECK(f.inject(0x500, 0xA5));
  f.enter_bus_off();
  f.dest.loop_(1);
  f.dest.loop_(101);
  CHECK_EQ(f.driver.recovers, 1u);
  f.lose_bus_off({TWAI_ERROR_PASSIVE, TWAI_ERROR_ACTIVE});
  f.check_full_recovery(301);
  f.driver.sent();
  CHECK(f.driver.wire == (std::vector<DriverModel::Wire>{{0x500, 0xA5}}));
}

// TEC 0 alone does not make it a recovery: after PASSIVE the driver never restarts TX.
TEST(esp32_bus_off_lost_to_passive_with_tec_0_is_restarted) {
  Esp32Fixture f;
  CHECK(f.inject(0x700));
  CHECK(f.inject(0x500, 0xA5));
  f.enter_bus_off();
  f.lose_bus_off({TWAI_ERROR_PASSIVE, TWAI_ERROR_ACTIVE}, 0);
  f.dest.loop_(1);
  f.check_full_recovery(101);
  f.driver.sent();
  CHECK(f.driver.wire == (std::vector<DriverModel::Wire>{{0x500, 0xA5}}));
}

// The reset can also hit a running recovery, or a second bus-off after a good recovery.
TEST(esp32_bus_off_lost_to_active_during_the_recovery_is_restarted) {
  Esp32Fixture f;
  CHECK(f.inject(0x700));
  CHECK(f.inject(0x500, 0xA5));
  f.enter_bus_off();
  f.dest.loop_(1);
  f.dest.loop_(101);
  f.lose_bus_off({TWAI_ERROR_ACTIVE}, 50);
  f.check_full_recovery(301);
  CHECK_EQ(f.dest.tx_pending_(), 0);
}

// TEC below every threshold: no interrupt, so no report. The next attempt finds the port on the bus with TEC left.
TEST(esp32_bus_off_lost_without_a_report_is_restarted_by_the_next_attempt) {
  Esp32Fixture f;
  CHECK(f.inject(0x700));
  CHECK(f.inject(0x500, 0xA5));
  f.enter_bus_off();
  f.dest.loop_(1);
  f.dest.loop_(101);
  f.lose_bus_off({}, 50);
  f.dest.loop_(300);
  CHECK(!twai_hw.bus_off);
  f.dest.loop_(301);
  CHECK(twai_hw.bus_off);
  twai_hw.idle(twai_dev_t::SEQUENCES - 1);
  f.isr();
  CHECK(f.dest.is_bus_off());
  twai_hw.idle(1);
  f.isr();
  CHECK(!f.dest.is_bus_off());
  f.driver.sent();
  CHECK(f.driver.wire == (std::vector<DriverModel::Wire>{{0x500, 0xA5}}));
}

}  // namespace gateway_diagnostics_test

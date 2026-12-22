// The CTU CAN FD enable path as IDF 5.5.6 uses it, on a bus given as a function of time.
// Included inside a namespace: the including file provides <functional>.
// FCSI rises after ENA once 11 recessive bits in a row were seen (reintegration), like the silicon.
static int64_t fake_us = 0;
static int64_t esp_timer_get_time() { return fake_us; }
static constexpr uint32_t TWAIFD_LL_INTR_FSM_CHANGE = 1u << 4;
struct FakeTwaiFd {
  std::function<bool(int64_t)> recessive = [](int64_t) { return true; };  // level of a bit
  int64_t us_per_bit = 2;
  bool ena = false, fcsi = false, hung = false;
  int64_t next_bit = 0;
  unsigned run = 0, enables = 0;
};
static FakeTwaiFd fake_twai[8];
static FakeTwaiFd *fake_hw(unsigned index) { return &fake_twai[index]; }
#define TWAIFD_LL_GET_HW(index) fake_hw(index)
static void twaifd_ll_clr_intr_status(FakeTwaiFd *hw, uint32_t mask) {
  if (mask & TWAIFD_LL_INTR_FSM_CHANGE)
    hw->fcsi = false;
}
static void twaifd_ll_enable_hw(FakeTwaiFd *hw, bool on) {
  if (on) {
    // Also when already on: the port tests never delete a node, so a new one finds ENA set.
    // FCSI is kept, so the driver's second write is a no-op as on the silicon.
    hw->run = 0;
    hw->next_bit = fake_us / hw->us_per_bit;
    hw->enables += !hw->ena;
  }
  hw->ena = on;
}
static uint32_t twaifd_ll_get_intr_status(FakeTwaiFd *hw) {
  // One register read costs 1 us; every bit that passed meanwhile reaches the controller.
  ++fake_us;
  for (; hw->ena && (hw->next_bit + 1) * hw->us_per_bit <= fake_us; ++hw->next_bit) {
    hw->run = hw->recessive(hw->next_bit) ? hw->run + 1 : 0;
    if (hw->run == 11)
      hw->fcsi = true;
  }
  return hw->fcsi ? TWAIFD_LL_INTR_FSM_CHANGE : 0;
}
/// twai_hal_start(): no limit in the driver. Here 1 s without FCSI count as a hang.
static void driver_enable(unsigned index) {
  auto *hw = fake_hw(index);
  twaifd_ll_enable_hw(hw, true);
  const int64_t start = fake_us;
  while (!twaifd_ll_get_intr_status(hw)) {
    if (fake_us - start > 1000000) {
      hw->hung = true;
      return;
    }
  }
}

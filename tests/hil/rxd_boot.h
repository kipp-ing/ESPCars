#pragma once
// Bench only (#329): port 1 boots with its TWAI RX input held dominant in the GPIO matrix, from
// just before the node is enabled until HOLD_MS later. No cable, supply or transceiver is touched.
// Linked with --wrap, because the pin is routed and the node enabled inside CanGateway::setup().
// A boot after a watchdog reset or a panic is free of the fault, so the board always comes back.
#include "esp_rom_gpio.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_twai.h"
#include "soc/twai_periph.h"

namespace rxd_boot {
static constexpr uint32_t HOLD_MS = 12000;  // the task watchdog fires after 5 s
static constexpr int CONTROLLER = 1;
static constexpr gpio_num_t RX_PIN = GPIO_NUM_12;
inline volatile bool held = false;
inline int registered = 0;

inline void connect(uint32_t source) {
  esp_rom_gpio_connect_in_signal(source, twai_controller_periph_signals.controllers[CONTROLLER].rx_sig, false);
}
inline void hold() {
  const esp_reset_reason_t reason = esp_reset_reason();
  if (reason == ESP_RST_TASK_WDT || reason == ESP_RST_INT_WDT || reason == ESP_RST_WDT || reason == ESP_RST_PANIC)
    return;
  static esp_timer_handle_t timer;
  esp_timer_create_args_t args{};
  args.name = "rxd_boot";
  args.callback = [](void *) {
    connect(RX_PIN);
    held = false;
  };
  if (esp_timer_create(&args, &timer) != ESP_OK || esp_timer_start_once(timer, HOLD_MS * 1000ULL) != ESP_OK)
    return;
  held = true;
  connect(GPIO_MATRIX_CONST_ZERO_INPUT);
}
}  // namespace rxd_boot

extern "C" {
esp_err_t __real_twai_node_register_event_callbacks(twai_node_handle_t node, const twai_event_callbacks_t *cbs,
                                                    void *ctx);
esp_err_t __wrap_twai_node_register_event_callbacks(twai_node_handle_t node, const twai_event_callbacks_t *cbs,
                                                    void *ctx) {
  const esp_err_t err = __real_twai_node_register_event_callbacks(node, cbs, ctx);
  if (rxd_boot::registered++ == rxd_boot::CONTROLLER)
    rxd_boot::hold();
  return err;
}
}

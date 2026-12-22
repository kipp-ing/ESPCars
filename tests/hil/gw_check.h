#pragma once
// Yellow side of script/hil/gateway_check.py. Bench only.
#include <atomic>
#include "esp_attr.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esphome/components/can_gateway/can_gateway.h"

namespace gw_check {

constexpr uint32_t MAGIC = 0x47574331;

// Survives the software reboots of the restore rows.
struct Keep {
  uint32_t magic;
  uint32_t boot;
  uint32_t inverted;
  uint32_t step;
};
RTC_NOINIT_ATTR inline Keep keep;

inline void boot() {
  if (keep.magic != MAGIC)
    keep = {MAGIC, 0, 0, 0};
  keep.boot++;
}

// Direct RX-ISR hook on can1: counts an ID the route rejects.
constexpr uint32_t REJECTED_ID = 0x5D0;
inline volatile uint32_t hook_rejected = 0;
inline void IRAM_ATTR hook(void *, uint32_t, uint32_t can_id, bool extended, bool rtr, uint8_t, const uint8_t *) {
  if (can_id == REJECTED_ID && !extended && !rtr)
    hook_rejected = hook_rejected + 1;
}

// inject() from a foreign task: every call must be refused.
inline std::atomic<uint32_t> off_task_calls{0};
inline std::atomic<uint32_t> off_task_accepted{0};
inline void off_task(void *arg) {
  auto *port = static_cast<esphome::can_gateway::GatewayPort *>(arg);
  const uint8_t data[1] = {0xE1};
  for (int i = 0; i < 20; i++) {
    if (port->inject(0x5E1, false, false, data, 1))
      off_task_accepted++;
    off_task_calls++;
    vTaskDelay(pdMS_TO_TICKS(10));
  }
  vTaskDelete(nullptr);
}

}  // namespace gw_check

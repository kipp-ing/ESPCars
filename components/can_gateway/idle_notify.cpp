#include "idle_notify.h"

#ifdef USE_CAN_GATEWAY_IDLE_NOTIFY
#include "idle_notify_state.h"

#include "esp_attr.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "freertos/timers.h"

static_assert(CONFIG_FREERTOS_NUMBER_OF_CORES == 1, "TWAI TX-idle suppression requires single-core FreeRTOS");

namespace {
// Shared by the setup task and the IRAM wrapper. The ISR needs mutable state in internal DRAM.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
DRAM_ATTR esphome::can_gateway::IdleNotifyState idle_notify;
}  // namespace

namespace esphome::can_gateway {
bool idle_notify_begin(unsigned port) { return idle_notify.begin(port, xTaskGetCurrentTaskHandle()); }
bool idle_notify_end(bool node_created) { return idle_notify.end(node_created); }
unsigned idle_notify_captured(unsigned port) { return idle_notify.captured(port); }
bool idle_notify_enabled(unsigned port) { return idle_notify.enabled(port); }
uint32_t idle_notify_suppressed(unsigned port) { return idle_notify.suppressed(port); }
}  // namespace esphome::can_gateway

// GNU ld --wrap requires the exact __wrap_ and __real_ symbol names.
// NOLINTBEGIN(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp,readability-identifier-naming)
extern "C" EventGroupHandle_t __real_xEventGroupCreateWithCaps(UBaseType_t caps);
extern "C" BaseType_t __real_xTimerPendFunctionCallFromISR(PendedFunction_t fn, void *arg, uint32_t bits,
                                                           BaseType_t *woken);

extern "C" EventGroupHandle_t __wrap_xEventGroupCreateWithCaps(UBaseType_t caps) {
  auto *group = __real_xEventGroupCreateWithCaps(caps);
  idle_notify.record(xTaskGetCurrentTaskHandle(), group);
  return group;
}

extern "C" BaseType_t IRAM_ATTR __wrap_xTimerPendFunctionCallFromISR(PendedFunction_t fn, void *arg, uint32_t bits,
                                                                     BaseType_t *woken) {
  if (idle_notify.suppress(fn == vEventGroupSetBitsCallback, arg, bits))
    return pdPASS;  // Preserve any yield already requested by the caller.
  return __real_xTimerPendFunctionCallFromISR(fn, arg, bits, woken);
}
// NOLINTEND(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp,readability-identifier-naming)
#endif

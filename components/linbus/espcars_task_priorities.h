#ifndef ESPCARS_TASK_PRIORITIES_H
#define ESPCARS_TASK_PRIORITIES_H

#include <cstdint>

// Byte-identical copy in sd_logger: explicit external_components lists must work
// with either component alone. tests/ci_custom/test_task_priorities.py guards this.
namespace esphome::espcars {

inline constexpr uint8_t LIN_UART_EVT_PRIORITY = 18;
inline constexpr uint8_t SD_VCC_MONITOR_PRIORITY = 17;
inline constexpr uint8_t SD_TAP_DRAIN_PRIORITY = 7;
inline constexpr uint8_t SD_WRITER_PRIORITY = 6;
inline constexpr uint8_t SD_COLLECTION_HTTPD_PRIORITY = 5;
// Mirror of ESPHome 2026.11.0 components/esp32/core.cpp:42; ESPHome sets this,
// not ESPCars. Recheck the mirror when the pinned ESPHome version changes.
inline constexpr uint8_t ESPHOME_LOOP_TASK_PRIORITY = 1;

static_assert(LIN_UART_EVT_PRIORITY > SD_VCC_MONITOR_PRIORITY,
              "LIN UART event task must outrank SD VCC monitor so sag detection cannot starve bus timing");
static_assert(SD_VCC_MONITOR_PRIORITY > SD_TAP_DRAIN_PRIORITY,
              "SD VCC monitor must outrank SD tap drain so a voltage sag is caught promptly");
static_assert(SD_TAP_DRAIN_PRIORITY > SD_WRITER_PRIORITY,
              "SD tap drain must outrank SD writer so card busy-polling cannot stall the tap consumer");
static_assert(SD_WRITER_PRIORITY > SD_COLLECTION_HTTPD_PRIORITY,
              "SD writer must outrank SD collection httpd so serving cannot preempt logging");
static_assert(SD_COLLECTION_HTTPD_PRIORITY > ESPHOME_LOOP_TASK_PRIORITY,
              "SD collection httpd must outrank ESPHome loop to preserve the existing IDF serving priority");

}  // namespace esphome::espcars

#endif  // ESPCARS_TASK_PRIORITIES_H

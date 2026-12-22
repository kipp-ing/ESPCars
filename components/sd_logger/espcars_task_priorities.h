#pragma once

#include <cstdint>

// Copies in linbus/ and sd_logger/, identical except for the namespace; explicit external_components lists must work
// with either component alone. tests/ci_custom/test_task_priorities.py guards this.
namespace esphome::sd_logger {

inline constexpr uint8_t LIN_UART_EVT_PRIORITY = 18;
inline constexpr uint8_t SD_VCC_MONITOR_PRIORITY = 17;
inline constexpr uint8_t SD_TAP_DRAIN_PRIORITY = 7;
// Mirror of ESPHome 2026.12.2 components/esp32/core.cpp:42; ESPHome sets this,
// not ESPCars. Recheck the mirror when the pinned ESPHome version changes.
inline constexpr uint8_t ESPHOME_LOOP_TASK_PRIORITY = 1;
inline constexpr uint8_t SD_WRITER_PRIORITY = ESPHOME_LOOP_TASK_PRIORITY;
inline constexpr uint8_t SD_COLLECTION_HTTPD_PRIORITY = 1;

static_assert(LIN_UART_EVT_PRIORITY > SD_VCC_MONITOR_PRIORITY,
              "LIN UART event task must outrank SD VCC monitor so sag detection cannot starve bus timing");
static_assert(SD_VCC_MONITOR_PRIORITY > SD_TAP_DRAIN_PRIORITY,
              "SD VCC monitor must outrank SD tap drain so a voltage sag is caught promptly");
static_assert(SD_TAP_DRAIN_PRIORITY > SD_WRITER_PRIORITY,
              "SD tap drain must outrank SD writer so card busy-polling cannot stall the tap consumer");
static_assert(SD_WRITER_PRIORITY == ESPHOME_LOOP_TASK_PRIORITY,
              "SD writer must share CPU time with the ESPHome loop during card busy-polling");
static_assert(SD_COLLECTION_HTTPD_PRIORITY <= SD_WRITER_PRIORITY, "SD collection httpd must not outrank logging");

}  // namespace esphome::sd_logger

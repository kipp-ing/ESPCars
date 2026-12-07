#pragma once
#include <cstdint>
#include <functional>
using TickType_t = uint32_t;
using BaseType_t = int;
using UBaseType_t = unsigned;
using TaskHandle_t = void *;
using QueueHandle_t = void *;
constexpr int pdTRUE = 1;
constexpr int pdPASS = 1;
constexpr TickType_t portMAX_DELAY = UINT32_MAX;
constexpr int configMAX_PRIORITIES = 25;
constexpr int tskNO_AFFINITY = -1;
#define pdMS_TO_TICKS(ms) (ms)
namespace linbus_test {
inline std::function<int(void *, TickType_t)> queue_receive;
inline unsigned queue_resets = 0;
}  // namespace linbus_test
inline int xQueueReceive(QueueHandle_t, void *evt, TickType_t ticks) {
  return linbus_test::queue_receive ? linbus_test::queue_receive(evt, ticks) : 0;
}
inline void xQueueReset(QueueHandle_t) { ++linbus_test::queue_resets; }

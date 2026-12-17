#pragma once
#include "FreeRTOS.h"

namespace linbus_test {
inline std::function<int(const void *)> queue_send;
}  // namespace linbus_test

inline BaseType_t xQueueSend(QueueHandle_t, const void *event, TickType_t) {
  return linbus_test::queue_send ? linbus_test::queue_send(event) : pdTRUE;
}

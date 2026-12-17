#pragma once
#include <chrono>
#include <mutex>
#include <functional>
#include "FreeRTOS.h"
using SemaphoreHandle_t = std::timed_mutex *;
namespace linbus_test {
inline bool fail_mutex = false;
inline bool fail_timed_take = false;
inline unsigned mutex_deletions = 0;
inline std::function<void()> before_take;
inline std::function<void(TickType_t)> taking;
}  // namespace linbus_test
inline SemaphoreHandle_t xSemaphoreCreateMutex() { return linbus_test::fail_mutex ? nullptr : new std::timed_mutex; }
inline int xSemaphoreTake(SemaphoreHandle_t mutex, TickType_t timeout) {
  if (linbus_test::taking)
    linbus_test::taking(timeout);
  if (linbus_test::before_take)
    linbus_test::before_take();
  if (timeout == 0)
    return mutex->try_lock() ? pdTRUE : 0;
  if (timeout == portMAX_DELAY) {
    mutex->lock();
    return pdTRUE;
  }
  return !linbus_test::fail_timed_take && mutex->try_lock_for(std::chrono::milliseconds(timeout)) ? pdTRUE : 0;
}
inline void xSemaphoreGive(SemaphoreHandle_t mutex) { mutex->unlock(); }
inline void vSemaphoreDelete(SemaphoreHandle_t mutex) {
  ++linbus_test::mutex_deletions;
  delete mutex;
}

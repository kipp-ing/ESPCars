#pragma once
#include "FreeRTOS.h"
#include "esp_timer.h"
#include <functional>
namespace linbus_test {
inline unsigned task_deletions = 0;
inline bool fail_task = false;
inline std::function<void(void *)> task_created;
inline void (*task_entry)(void *) = nullptr;
inline unsigned task_stack = 0, task_priority = 0, task_creations = 0;
inline int task_core = 0;
inline const char *task_name = nullptr;
}  // namespace linbus_test
// Never run the infinite task; observe its startup boundary instead.
inline int xTaskCreatePinnedToCore(void (*entry)(void *), const char *name, unsigned stack, void *arg,
                                   UBaseType_t priority, TaskHandle_t *handle, int core) {
  linbus_test::task_entry = entry;
  linbus_test::task_name = name;
  linbus_test::task_stack = stack;
  linbus_test::task_priority = priority;
  linbus_test::task_core = core;
  ++linbus_test::task_creations;
  if (linbus_test::task_created)
    linbus_test::task_created(arg);
  if (!linbus_test::fail_task && handle != nullptr)
    *handle = arg;
  return linbus_test::fail_task ? 0 : pdPASS;
}
inline void vTaskDelete(TaskHandle_t handle) {
  if (handle != nullptr)
    ++linbus_test::task_deletions;
}

inline TickType_t xTaskGetTickCount() { return static_cast<TickType_t>(esp_timer_get_time() / 1000); }

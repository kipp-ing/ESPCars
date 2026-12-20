// Pin the task priorities used by both standalone external components.
#include "harness.h"
#include "../../components/linbus/espcars_task_priorities.h"
#include "../../components/sd_logger/espcars_task_priorities.h"

TEST(linbus_task_priorities_match_scheduling_contract) {
  using namespace esphome::linbus;
  CHECK_EQ(LIN_UART_EVT_PRIORITY, 18);
  CHECK_EQ(SD_VCC_MONITOR_PRIORITY, 17);
  CHECK_EQ(SD_TAP_DRAIN_PRIORITY, 7);
  CHECK_EQ(SD_WRITER_PRIORITY, ESPHOME_LOOP_TASK_PRIORITY);
  CHECK_EQ(SD_COLLECTION_HTTPD_PRIORITY, 1);
  CHECK_EQ(ESPHOME_LOOP_TASK_PRIORITY, 1);
}

TEST(sd_logger_task_priorities_match_scheduling_contract) {
  using namespace esphome::sd_logger;
  CHECK_EQ(LIN_UART_EVT_PRIORITY, 18);
  CHECK_EQ(SD_VCC_MONITOR_PRIORITY, 17);
  CHECK_EQ(SD_TAP_DRAIN_PRIORITY, 7);
  CHECK_EQ(SD_WRITER_PRIORITY, ESPHOME_LOOP_TASK_PRIORITY);
  CHECK_EQ(SD_COLLECTION_HTTPD_PRIORITY, 1);
  CHECK_EQ(ESPHOME_LOOP_TASK_PRIORITY, 1);
}

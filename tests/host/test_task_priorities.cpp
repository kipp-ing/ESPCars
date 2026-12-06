// Pre-A2 literals are the behavior-neutrality contract, not derived from the table.
#include "harness.h"
#include "../../components/linbus/espcars_task_priorities.h"

using namespace esphome::espcars;

TEST(task_priorities_match_pre_a2_literals) {
  CHECK_EQ(LIN_UART_EVT_PRIORITY, 18);
  CHECK_EQ(SD_VCC_MONITOR_PRIORITY, 17);
  CHECK_EQ(SD_TAP_DRAIN_PRIORITY, 7);
  CHECK_EQ(SD_WRITER_PRIORITY, 6);
  CHECK_EQ(SD_COLLECTION_HTTPD_PRIORITY, 5);
  CHECK_EQ(ESPHOME_LOOP_TASK_PRIORITY, 1);
}

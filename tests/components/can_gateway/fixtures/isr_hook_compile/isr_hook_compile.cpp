#include "isr_hook_compile.h"

#include <esp_attr.h>

namespace esphome::isr_hook_compile {

// The callback touches only this internal-RAM word, with no calls or flash data.
uint32_t DRAM_ATTR last_can_id{0};

void IRAM_ATTR on_frame(void *ctx, uint32_t, uint32_t can_id, bool, bool, uint8_t, const uint8_t *) {
  *static_cast<volatile uint32_t *>(ctx) = can_id;
}

}  // namespace esphome::isr_hook_compile

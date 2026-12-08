#pragma once
#include "esphome/core/gpio_pin.h"
namespace esphome {
class InternalGPIOPin : public GPIOPin {
 public:
  bool is_internal() override { return true; }
  int get_pin() { return 4; }
};
}  // namespace esphome

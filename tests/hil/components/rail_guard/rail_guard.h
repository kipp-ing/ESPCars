#pragma once

#include "esphome/core/component.h"

namespace esphome::hil {

class RailGuard : public Component {
 public:
  explicit RailGuard(bool (*ready)()) : ready_(ready) {}

  // App continues to run the earlier components and scheduler while setup waits here.
  bool can_proceed() override { return this->ready_(); }

 protected:
  bool (*ready_)();
};

}  // namespace esphome::hil

#pragma once
namespace esphome::sensor {
class Sensor {
 public:
  void publish_state(float value) {
    state = value;
    ++publications;
  }
  float state = -1;
  unsigned publications = 0;
};
}  // namespace esphome::sensor

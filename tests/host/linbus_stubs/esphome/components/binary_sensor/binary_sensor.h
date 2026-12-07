#pragma once
namespace esphome::binary_sensor {
class BinarySensor {
 public:
  void publish_state(float value) {
    state = value;
    ++publications;
  }
  float state = -1;
  unsigned publications = 0;
};
}  // namespace esphome::binary_sensor

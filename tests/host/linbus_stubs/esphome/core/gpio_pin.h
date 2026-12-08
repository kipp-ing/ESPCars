#pragma once
namespace esphome {
class GPIOPin {
 public:
  virtual ~GPIOPin() = default;
  virtual void setup() {}
  virtual bool is_internal() { return false; }
  virtual bool is_held() const { return held; }
  virtual void digital_write(bool value) {
    ++writes;
    physical = value != inverted;
  }
  unsigned writes = 0;
  bool inverted = false;
  bool physical = false;
  bool held = false;
};
}  // namespace esphome
#define LOG_PIN(...) ((void) 0)

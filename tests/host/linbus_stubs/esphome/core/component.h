#pragma once
#include <functional>
#include <string>
#include <vector>
#include "gpio.h"
#include "hal.h"
namespace esphome {
namespace setup_priority {
constexpr float BUS = 100;
}
class Component {
 public:
  virtual ~Component() = default;
  virtual void setup() {}
  virtual void loop() {}
  virtual void dump_config() {}
  virtual float get_setup_priority() const { return 0; }
  void mark_failed(const char *reason = "") {
    failed = true;
    failure_reason = reason;
  }
  bool is_failed() const { return failed; }
  void status_set_warning(const char *reason = "") {
    warning = true;
    warning_reason = reason;
  }
  void status_clear_warning() {
    warning = false;
    warning_reason = "";
  }
  // The host chooses zero jitter for the first ESPHome interval invocation.
  void set_interval(uint32_t interval, std::function<void()> &&callback) {
    intervals.push_back({interval, millis(), std::move(callback)});
  }
  void run_scheduler() {
    const uint32_t now = millis();
    for (auto &item : intervals) {
      if (now < item.next)
        continue;
      item.next = now + item.period;
      item.callback();
    }
  }

  bool failed = false, warning = false;
  const char *warning_reason = "";
  std::string failure_reason;

 private:
  struct Interval {
    uint32_t period;
    uint32_t next;
    std::function<void()> callback;
  };
  std::vector<Interval> intervals;
};
}  // namespace esphome

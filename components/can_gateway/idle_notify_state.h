#pragma once

#include <cstdint>

namespace esphome::can_gateway {

class IdleNotifyState {
 public:
  // ESPHome setup serializes begin/end. Other tasks can allocate event groups
  // concurrently, but only the owning setup task writes the capture fields.
  bool begin(unsigned port, void *task) {
    if (task == nullptr || port >= PORTS || __atomic_load_n(&this->entries_[port].group, __ATOMIC_RELAXED) != nullptr ||
        __atomic_load_n(&this->capture_task_, __ATOMIC_RELAXED) != nullptr)
      return false;
    this->capture_port_ = port;
    this->captured_ = 0;
    this->captured_group_ = nullptr;
    __atomic_store_n(&this->capture_task_, task, __ATOMIC_RELEASE);
    return true;
  }

  void record(void *task, void *group) {
    if (task != nullptr && __atomic_load_n(&this->capture_task_, __ATOMIC_ACQUIRE) == task) {
      this->captured_group_ = group;
      ++this->captured_;
    }
  }

  bool end(bool node_created) {
    __atomic_store_n(&this->capture_task_, nullptr, __ATOMIC_RELEASE);
    this->entries_[this->capture_port_].captured = this->captured_;
    if (!node_created || this->captured_ != 1 || this->captured_group_ == nullptr)
      return false;
    __atomic_store_n(&this->entries_[this->capture_port_].group, this->captured_group_, __ATOMIC_RELEASE);
    return true;
  }

  __attribute__((always_inline)) inline bool suppress(bool event_set, void *group, uint32_t bits) {
    if (!event_set || group == nullptr || bits != 1)
      return false;
    for (auto &entry : this->entries_) {
      if (__atomic_load_n(&entry.group, __ATOMIC_ACQUIRE) == group) {
        // Only this node's core-local TWAI interrupt writes its count. A
        // load/store pair avoids an atomic RMW helper on targets without one.
        const uint32_t count = __atomic_load_n(&entry.suppressed, __ATOMIC_RELAXED);
        __atomic_store_n(&entry.suppressed, count + 1, __ATOMIC_RELAXED);
        return true;
      }
    }
    return false;
  }

  // Setup and dump_config run on the owning task.
  unsigned captured(unsigned port) const { return port < PORTS ? this->entries_[port].captured : 0; }
  bool enabled(unsigned port) const {
    return port < PORTS && __atomic_load_n(&this->entries_[port].group, __ATOMIC_RELAXED) != nullptr;
  }

  uint32_t suppressed(unsigned port) const {
    return port < PORTS ? __atomic_load_n(&this->entries_[port].suppressed, __ATOMIC_RELAXED) : 0;
  }

 private:
  static constexpr unsigned PORTS = 2;
  struct Entry {
    void *group;
    uint32_t suppressed;
    unsigned captured;
  } entries_[PORTS]{};
  void *capture_task_{nullptr};
  unsigned capture_port_{0};
  unsigned captured_{0};
  void *captured_group_{nullptr};
};

}  // namespace esphome::can_gateway

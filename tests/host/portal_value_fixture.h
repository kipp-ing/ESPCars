#pragma once

#include "portal_core.h"

#include <algorithm>
#include <vector>

namespace portal_test {
namespace core = esphome::portal::core;

struct ValueFixture {
  core::ValueDef def{};
  core::ValueReading reading{};
  const char *text{nullptr};

  core::ValueView view() const { return {this->def, this->reading, this->text}; }
};

// Test cases build values together for readability. Own the split buffers for the same
// lifetime as the snapshot used by the real emitter and resolver.
struct ValueSnapshot : core::Snapshot {
  std::vector<core::ValueDef> value_defs;
  std::vector<core::ValueReading> value_readings;
  std::vector<char> value_texts;

  ValueSnapshot() : core::Snapshot{} {}
  ValueSnapshot(const ValueSnapshot &) = delete;
  ValueSnapshot &operator=(const ValueSnapshot &) = delete;
  ValueSnapshot(ValueSnapshot &&) = default;
  ValueSnapshot &operator=(ValueSnapshot &&) = default;

  void set_values(const ValueFixture *values, size_t count) {
    this->text_stride = 0;
    for (size_t i = 0; i < count; i++) {
      if (values[i].text != nullptr)
        this->text_stride = std::max(this->text_stride, std::strlen(values[i].text) + 1);
    }
    this->value_defs.resize(count);
    this->value_readings.resize(count);
    this->value_texts.assign(this->text_stride * count, '\0');
    for (size_t i = 0; i < count; i++) {
      this->value_defs[i] = values[i].def;
      this->value_defs[i].text_slot = static_cast<uint16_t>(i);
      this->value_readings[i] = values[i].reading;
      if (values[i].text != nullptr)
        std::memcpy(this->value_texts.data() + i * this->text_stride, values[i].text, std::strlen(values[i].text) + 1);
    }
    this->defs = this->value_defs.data();
    this->readings = this->value_readings.data();
    this->texts = this->value_texts.data();
    this->value_count = count;
  }
};
}  // namespace portal_test

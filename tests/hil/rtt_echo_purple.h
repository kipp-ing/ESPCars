#pragma once
// See rtt_echo_purple.yaml. Purple: token TWAI RX ISR -> echo submitted to the MCP2515.
#include "esp_attr.h"
#include "ring_rtt.h"

namespace hil {

inline RingRtt purple_echo;  // add()/percentile() only: one sample per new token
inline volatile uint16_t echo_isr_lap{0};
inline volatile uint32_t echo_isr_us{0};
inline uint16_t echo_done_lap{0};

// First frame of each new token value; restaged repeats keep the first stamp.
IRAM_ATTR void rtt_isr_stamp(uint16_t value, uint32_t t_us) {
  if (value != echo_isr_lap) {
    echo_isr_us = t_us;
    echo_isr_lap = value;
  }
}

// Loop, from the probe sensor that dispatches after the ring's echo sensor.
inline void echo_done(uint16_t value, uint32_t now_us) {
  if (value == echo_isr_lap && value != echo_done_lap) {
    echo_done_lap = value;
    purple_echo.add(now_us - echo_isr_us);
  }
}

}  // namespace hil

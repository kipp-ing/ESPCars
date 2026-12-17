#pragma once

#include "driver/uart.h"
#include "esp_err.h"
#include <cstdint>
#include <cstddef>

namespace esphome::linbus {

// ESP32 dependant
// INTENTIONAL: High-level UART driver ONLY. No custom LL ISR / uart_ll_* usage.

class LinSerial {
 public:
  LinSerial(uart_port_t uart_num, int tx_pin, int rx_pin, int baud_rate);
  ~LinSerial();

  // Configure + install the UART driver. Returns the driver error instead of aborting,
  // so a bad config (e.g. UART already owned by the logger) can mark_failed() rather than
  // bootloop. Must be called once before use.
  esp_err_t init();

  bool available();
  bool read_byte(uint8_t &byte);
  bool write_bytes(const uint8_t *data, size_t len);
  void flush();
  uart_port_t get_port() const { return this->uart_num_; }

  // Send LIN break signal. Returns false on TX error/timeout (bounded wait).
  bool send_break();

  // Event queue accessor (driver-owned ISR pushes events here)
  QueueHandle_t get_event_queue() const { return this->uart_queue_; }

 private:
  uart_port_t uart_num_;
  int tx_pin_;
  int rx_pin_;
  int baud_rate_;
  bool normal_baud_restored_{true};  // UART-task-owned; a subsequent successful break restore reopens TX.

  QueueHandle_t uart_queue_{nullptr};  // driver event queue
};

}  // namespace esphome::linbus

#include "lin_serial.h"
#include "driver/uart.h"
#include "esp_idf_version.h"
#include "esphome/core/log.h"
#include "freertos/FreeRTOS.h"
#include <cstring>

#include "esp_intr_alloc.h"

namespace esphome::linbus {

ESPHOME_LOG_TAG(TAG, "LinSerial");

LinSerial::LinSerial(uart_port_t uart_num, int tx_pin, int rx_pin, int baud_rate)
    : uart_num_(uart_num), tx_pin_(tx_pin), rx_pin_(rx_pin), baud_rate_(baud_rate) {}

esp_err_t LinSerial::init() {
  if (uart_is_driver_installed(this->uart_num_)) {
    ESP_LOGE(TAG, "UART port %d already has a driver; refusing to reconfigure it", this->uart_num_);
    return ESP_ERR_INVALID_STATE;
  }

  uart_config_t uart_config = {.baud_rate = this->baud_rate_,
                               .data_bits = UART_DATA_8_BITS,
                               .parity = UART_PARITY_DISABLE,
                               .stop_bits = UART_STOP_BITS_1,
                               .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
                               .rx_flow_ctrl_thresh = 0,
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 0, 0)
                               .source_clk = UART_SCLK_DEFAULT};
#else
                               .source_clk = UART_SCLK_APB};
#endif

  esp_err_t err = uart_param_config(this->uart_num_, &uart_config);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "uart_param_config failed: %s", esp_err_to_name(err));
    return err;
  }
  err = uart_set_pin(this->uart_num_, this->tx_pin_, this->rx_pin_, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "uart_set_pin failed: %s", esp_err_to_name(err));
    return err;
  }

  // Install driver WITH event queue (RX only buffer)
  const int rx_buf = 512;
  const int tx_buf = 0;
  const int queue_sz = 20;
  err = uart_driver_install(this->uart_num_, rx_buf, tx_buf, queue_sz, &this->uart_queue_, 0);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "uart_driver_install failed on port %d: %s", this->uart_num_, esp_err_to_name(err));
    return err;
  }

  // Faster delivery (1 char timeout + threshold 1)
  uart_set_rx_full_threshold(this->uart_num_, 1);
  uart_set_rx_timeout(this->uart_num_, 1);
  return ESP_OK;
}

LinSerial::~LinSerial() {
  if (this->uart_queue_) {
    uart_driver_delete(this->uart_num_);
    this->uart_queue_ = nullptr;
  }
}

bool LinSerial::send_break() {
  // Set baud rate to half speed for the break signal, trusted and works good
  uint32_t break_baud_rate = this->baud_rate_ / 2;
  if (uart_set_baudrate(this->uart_num_, break_baud_rate) != ESP_OK)
    return false;

  // Send 0x00 byte to create the break condition
  uint8_t break_byte = 0x00;
  int written = uart_write_bytes(this->uart_num_, (const char *) &break_byte, 1);
  // Bounded wait so a wedged transceiver (bus held dominant) can't hang the main loop -> WDT.
  esp_err_t wait_err = uart_wait_tx_done(this->uart_num_, pdMS_TO_TICKS(20));

  // Always restore original baud rate, even if the break TX failed.
  this->normal_baud_restored_ = uart_set_baudrate(this->uart_num_, this->baud_rate_) == ESP_OK;
  return written == 1 && wait_err == ESP_OK && this->normal_baud_restored_;
}

bool LinSerial::available() {
  size_t bytes = 0;
  ESP_ERROR_CHECK(uart_get_buffered_data_len(uart_num_, &bytes));
  return bytes > 0;
}

bool LinSerial::read_byte(uint8_t &byte) {
  int len = uart_read_bytes(this->uart_num_, &byte, 1, 0);
  return len == 1;
}

bool LinSerial::write_bytes(const uint8_t *data, size_t len) {
  if (!this->normal_baud_restored_)
    return false;
  int written = uart_write_bytes(this->uart_num_, (const char *) data, len);
  return written == (int) len;
}

void LinSerial::flush() { uart_flush_input(this->uart_num_); }

}  // namespace esphome::linbus

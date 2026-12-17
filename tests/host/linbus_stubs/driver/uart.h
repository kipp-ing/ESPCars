#pragma once
#include <cstddef>
#include <array>
#include <functional>
#include <cstring>
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
enum uart_port_t { UART_NUM_0, UART_NUM_1, UART_NUM_2 };
enum { UART_DATA, UART_BREAK, UART_FRAME_ERR, UART_PARITY_ERR, UART_FIFO_OVF, UART_BUFFER_FULL, UART_EVENT_MAX };
struct uart_event_t {
  int type;
  size_t size;
};
namespace linbus_test {
inline bool installed = false, fail_write = false, fail_wait = false, busy_tx = false;
inline bool fail_baud = false;
inline int refused_baud = 0;
inline unsigned fail_init_at = 0;
inline int param_calls = 0, pin_calls = 0, deletes = 0;
inline int rx_buffer = 0, tx_buffer = -1, queue_size = 0, threshold = 0, rx_timeout = 0, baud = 0;
inline size_t buffered_data_len = 0;
inline unsigned write_count = 0, flush_count = 0, fail_write_at = UINT32_MAX;
struct Write {
  std::array<uint8_t, 16> bytes{};
  size_t len = 0;
  int baud = 0;
};
inline std::array<Write, 4096> writes{};
inline std::function<int(void *, size_t)> read;
inline std::function<void()> flush;
inline TickType_t last_tx_wait = 0;
}  // namespace linbus_test
inline int uart_read_bytes(uart_port_t, void *buf, size_t len, TickType_t) {
  return linbus_test::read ? linbus_test::read(buf, len) : 0;
}
inline void uart_flush_input(uart_port_t) {
  ++linbus_test::flush_count;
  if (linbus_test::flush)
    linbus_test::flush();
}
inline esp_err_t uart_wait_tx_done(uart_port_t, TickType_t ticks) {
  linbus_test::last_tx_wait = ticks;
  return (ticks == 0 ? linbus_test::busy_tx : linbus_test::fail_wait) ? ESP_FAIL : ESP_OK;
}

constexpr int UART_DATA_8_BITS = 0, UART_PARITY_DISABLE = 0, UART_STOP_BITS_1 = 0;
constexpr int UART_HW_FLOWCTRL_DISABLE = 0, UART_SCLK_DEFAULT = 0, UART_PIN_NO_CHANGE = -1;
struct uart_config_t {
  int baud_rate, data_bits, parity, stop_bits, flow_ctrl, rx_flow_ctrl_thresh, source_clk;
};
inline bool uart_is_driver_installed(uart_port_t) { return linbus_test::installed; }
inline int uart_param_config(uart_port_t, const uart_config_t *config) {
  linbus_test::baud = config->baud_rate;
  ++linbus_test::param_calls;
  return linbus_test::fail_init_at == 1 ? ESP_FAIL : ESP_OK;
}
inline int uart_set_pin(uart_port_t, int, int, int, int) {
  ++linbus_test::pin_calls;
  return linbus_test::fail_init_at == 2 ? ESP_FAIL : ESP_OK;
}
inline int uart_driver_install(uart_port_t, int rx, int tx, int size, QueueHandle_t *q, int) {
  if (linbus_test::installed || linbus_test::fail_init_at == 3)
    return ESP_FAIL;
  linbus_test::rx_buffer = rx;
  linbus_test::tx_buffer = tx;
  linbus_test::queue_size = size;
  linbus_test::installed = true;
  *q = reinterpret_cast<QueueHandle_t>(1);
  return ESP_OK;
}
inline int uart_driver_delete(uart_port_t) {
  ++linbus_test::deletes;
  linbus_test::installed = false;
  return ESP_OK;
}
inline int uart_set_rx_full_threshold(uart_port_t, int value) {
  linbus_test::threshold = value;
  return ESP_OK;
}
inline int uart_set_rx_timeout(uart_port_t, int value) {
  linbus_test::rx_timeout = value;
  return ESP_OK;
}
inline int uart_set_baudrate(uart_port_t, int value) {
  if (linbus_test::fail_baud || value == linbus_test::refused_baud)
    return ESP_FAIL;
  linbus_test::baud = value;
  return ESP_OK;
}
inline int uart_write_bytes(uart_port_t, const char *data, size_t len) {
  auto &write = linbus_test::writes.at(linbus_test::write_count++);
  write.len = len;
  write.baud = linbus_test::baud;
  std::memcpy(write.bytes.data(), data, len);
  return (linbus_test::fail_write || linbus_test::write_count - 1 == linbus_test::fail_write_at) ? -1 : int(len);
}
inline int uart_get_buffered_data_len(uart_port_t, size_t *len) {
  *len = linbus_test::buffered_data_len;
  return ESP_OK;
}

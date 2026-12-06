#pragma once
#include "hil_gate_logic.h"
#include "driver/gpio.h"
#include "esp_rom_sys.h"
#include "esphome/core/application.h"
#include "esphome/core/hal.h"

namespace hil {
// Bench only, before stock SPI/MCP2515 setup. No partner or probe connection.
// Bit-banged SPI mode 0, same wiring as purple_common.yaml's stock MCP2515.
inline uint8_t mcp_echo() {
  for (auto pin : {GPIO_NUM_5, GPIO_NUM_18, GPIO_NUM_23}) {
    gpio_set_level(pin, pin == GPIO_NUM_5 ? 1 : 0);
    gpio_set_direction(pin, GPIO_MODE_OUTPUT);
  }
  gpio_set_direction(GPIO_NUM_19, GPIO_MODE_INPUT);
  auto xfer = [](uint8_t out) {
    uint8_t in = 0;
    for (int bit = 7; bit >= 0; bit--) {
      gpio_set_level(GPIO_NUM_23, (out >> bit) & 1);
      esp_rom_delay_us(2);
      gpio_set_level(GPIO_NUM_18, 1);
      esp_rom_delay_us(2);
      in = (in << 1) | gpio_get_level(GPIO_NUM_19);
      gpio_set_level(GPIO_NUM_18, 0);
    }
    return in;
  };
  auto command = [&](uint8_t cmd) {
    gpio_set_level(GPIO_NUM_5, 0);
    xfer(cmd);
    gpio_set_level(GPIO_NUM_5, 1);
  };
  auto read = [&](uint8_t reg) {
    gpio_set_level(GPIO_NUM_5, 0);
    xfer(0x03);
    xfer(reg);
    uint8_t value = xfer(0);
    gpio_set_level(GPIO_NUM_5, 1);
    return value;
  };
  auto write = [&](uint8_t reg, uint8_t value) {
    gpio_set_level(GPIO_NUM_5, 0);
    xfer(0x02);
    xfer(reg);
    xfer(value);
    gpio_set_level(GPIO_NUM_5, 1);
  };
  command(0xC0);
  esp_rom_delay_us(10000);
  bool valid = read(0x0E) == 0x80 && read(0x0F) == 0x87;
  uint8_t result = 3;
  if (valid) {
    // 16MHz / 125kbps: stock MCP2515 timing constants. OSM=0: retry.
    write(0x2A, 0x03);
    write(0x29, 0xF0);
    write(0x28, 0x86);
    write(0x31, 0x7C);  // standard ID 0x3E0 (selftest probe, never forwarded)
    write(0x32, 0);
    write(0x33, 0);
    write(0x34, 0);
    write(0x35, 1);
    write(0x36, 0xA5);
    write(0x0F, 0);  // normal mode, retransmit, CLKOUT disabled
    esp_rom_delay_us(1000);
    valid = (read(0x0E) & 0xE0) == 0;
    if (valid) {
      command(0x81);  // RTS TXB0
      // Latch evidence that RTS was accepted, including very fast ACK completion.
      valid = (read(0x30) & 0x08) || (read(0x2C) & 0x04);
      bool txbo_seen = false;
      uint8_t tec_before = 0;
      const uint32_t start = esphome::millis();
      while (esphome::millis() - start < 300) {
        esphome::App.feed_wdt();
        txbo_seen |= (read(0x2D) & 0x20) != 0;
        if (esphome::millis() - start < 250)
          tec_before = read(0x1C);
        esphome::delay(1);
      }
      // Read TXREQ BEFORE ABAT: abort itself clears TXREQ, never proof of ACK.
      const uint8_t tec = read(0x1C), eflg = read(0x2D), txctrl = read(0x30);
      write(0x0F, 0x10);  // ABAT, bounded cleanup even for a stuck dominant bus
      esp_rom_delay_us(1000);
      const uint8_t after_abort = read(0x30);
      result = mcp_echo_verdict(valid, tec_before, tec, eflg, txctrl, txbo_seen);
      if (after_abort & 0x08)
        result = 3;
      ESP_LOGI("probe", "MCP echo TEC=%u EFLG=0x%02X TXCTRL=0x%02X after_ABAT=0x%02X gate=%u", tec, eflg, txctrl,
               after_abort, result);
    }
  }
  // Reset even on SPI/mode failure. Stock driver re-initializes after this hook.
  command(0xC0);
  esp_rom_delay_us(10000);
  if (read(0x1C) != 0 || read(0x0E) != 0x80)
    result = 3;
  gpio_set_level(GPIO_NUM_5, 1);
  for (auto pin : {GPIO_NUM_18, GPIO_NUM_23})
    gpio_set_direction(pin, GPIO_MODE_INPUT);
  return result;
}
}  // namespace hil

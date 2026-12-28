// Q3-1 fuzz target: the LIN receive decoder, LinProtocolHandler::receive_decode
// (components/linbus/lin_protocol_handler.cpp), driven through the same host fixture as
// test_glue_linbus_runtime.cpp: the real LinBusComponent, LINCommunication and LinSerial
// compiled against linbus_stubs/.
//
// Input layout:
//   byte 0   config: bits 0-1 mode (0 commander, 1 responder, 2 listener, 3 commander);
//            bit 2 publish a response for ID 0x12 (so headers for it trigger TX and the echo
//            FIFO); bit 3 declare RX length 2 + classic checksum for ID 0x05 (the length-aware
//            finalize path); bits 4-6 payload length - 1 of the closing well-formed frame.
//   rest     one UART event per byte: 0xFD on_uart_break, 0xFE on_inter_byte_timeout,
//            0xFF on_frame_error, anything else receive_decode(byte, 0).
//
// Invariants (abort on violation):
//   - in the data phase, the in-flight data count never exceeds LIN_MAX_DATA_SIZE + 1
//     (payload + checksum);
//   - lifetime *_total counters never decrease, across statistics windows that close;
//   - whatever the noise left behind, a hardware break followed by a well-formed frame
//     (sync, calculate_pid_, payload, calculate_checksum, inter-byte timeout) is delivered:
//     frames_received_total rises by exactly one and the frame's payload is readable back.

#include "fuzz_common.h"

#include "esphome/core/log.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#define private public
#define protected public
#include "linbus.h"
#undef protected
#undef private

using namespace esphome::linbus;

namespace {

FUZZ_COUNTER(lin_events);
FUZZ_COUNTER(lin_noise_frame_accepted);
FUZZ_COUNTER(lin_frame_delivered);
FUZZ_COUNTER(lin_echo_pending_at_delivery);

constexpr uint8_t RESPONSE_ID = 0x12;
constexpr uint8_t LENGTH_ID = 0x05;
constexpr uint8_t DELIVERY_ID = 0x21;

struct Bus : LinBusComponent {
  ~Bus() { delete this->lin_comm_; }
};

void reset_stubs() {
  linbus_test::installed = linbus_test::fail_write = linbus_test::fail_task = linbus_test::fail_mutex = false;
  linbus_test::fail_wait = linbus_test::busy_tx = false;
  linbus_test::fail_write_at = UINT32_MAX;
  linbus_test::write_count = 0;
  linbus_test::now_us = 1'000'000;
  linbus_test::read = {};
  linbus_test::flush = {};
  linbus_test::capture_logs = false;  // the host log collector would grow without bound
}

struct Totals {
  uint32_t v[13];
};

Totals totals(const LinStatistics &s) {
  return Totals{{s.commander_requests_total, s.id_requests_answered_total, s.data_bytes_received_total,
                 s.frames_received_total, s.checksum_errors_total, s.commander_send_failures_total, s.pid_errors_total,
                 s.frame_errors_total, s.collisions_total, s.no_responses_total, s.checksum_fallback_total,
                 s.frames_coalesced_total, s.uart_breaks_total}};
}

void check_monotonic(const Totals &before, const Totals &after) {
  for (size_t i = 0; i < 13; i++)
    FUZZ_CHECK(after.v[i] >= before.v[i]);
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  fuzz::Reader in(data, size);
  const uint8_t config = in.u8();

  reset_stubs();
  Bus bus;
  static const uint8_t MODES[4] = {LIN_MODE_COMMANDER, LIN_MODE_RESPONDER, LIN_MODE_LISTENER, LIN_MODE_COMMANDER};
  bus.set_mode(MODES[config & 0x03]);
  if (config & 0x04)
    bus.add_response(RESPONSE_ID, {0x12, 0x34}, true);
  bus.setup();
  FUZZ_CHECK(bus.lin_comm_ != nullptr);
  LinProtocolHandler &h = *bus.lin_comm_->lin_protocol_handler_;
  if (config & 0x08) {
    h.set_rx_expected_length(LENGTH_ID, 2);
    h.set_rx_checksum_mode(LENGTH_ID, false);
  }

  Totals last = totals(h.get_statistics());
  size_t events = 0;
  while (!in.exhausted()) {
    const uint8_t b = in.u8();
    linbus_test::now_us += 520;  // one byte time at 19200 baud
    const uint32_t accepted_before = h.statistics_.frames_received_total;
    if (b == 0xFD) {
      h.on_uart_break();
    } else if (b == 0xFE) {
      h.on_inter_byte_timeout();
    } else if (b == 0xFF) {
      h.on_frame_error();
    } else {
      (void) h.receive_decode(b, 0);
    }
    FUZZ_HIT(lin_events);
    if (h.statistics_.frames_received_total != accepted_before)
      FUZZ_HIT(lin_noise_frame_accepted);
    // Scoped to the data phase: the constructor leaves response_byte_count_ uninitialised and only
    // the BREAK byte, a UART break or a valid PID zero it, so outside LIN_DECODE_RESPONSE it is not a
    // count (nothing reads it there).
    FUZZ_CHECK(h.state_ != LIN_DECODE_RESPONSE || h.response_byte_count_ <= LIN_MAX_DATA_SIZE + 1);
    if (++events % 32 == 0) {
      // Close a statistics window: windowed counters reset, lifetime totals must not.
      linbus_test::now_us += 10'500'000;
      h.update_statistics();
      const Totals now = totals(h.get_statistics());
      check_monotonic(last, now);
      last = now;
    }
  }
  const Totals after_noise = totals(h.get_statistics());
  check_monotonic(last, after_noise);

  // A break resyncs whatever state the noise left; it may finalize a pending noise frame,
  // so the delivery baseline is taken after it.
  if (h.echo_count_ > 0)
    FUZZ_HIT(lin_echo_pending_at_delivery);
  h.on_uart_break();
  const uint32_t accepted_before = h.get_statistics().frames_received_total;
  const uint8_t len = static_cast<uint8_t>(((config >> 4) & 0x07) + 1);
  uint8_t payload[LIN_MAX_DATA_SIZE];
  for (uint8_t i = 0; i < len; i++)
    payload[i] = static_cast<uint8_t>(0xA0 + 7 * i + size);
  h.receive_decode(0x55, 0);
  h.receive_decode(h.calculate_pid_(DELIVERY_ID), 0);
  for (uint8_t i = 0; i < len; i++)
    h.receive_decode(payload[i], 0);
  h.receive_decode(h.calculate_checksum(DELIVERY_ID, payload, len), 0);
  h.on_inter_byte_timeout();

  const Totals final_totals = totals(h.get_statistics());
  check_monotonic(after_noise, final_totals);
  FUZZ_CHECK(h.get_statistics().frames_received_total == accepted_before + 1);
  LinDiscoveredId got{};
  FUZZ_CHECK(bus.lin_comm_->get_response_4id(DELIVERY_ID, &got) == LINCommunication::FrameLookup::FOUND);
  FUZZ_CHECK(got.data_length == len);
  FUZZ_CHECK(std::memcmp(got.data, payload, len) == 0);
  FUZZ_HIT(lin_frame_delivered);
  return 0;
}

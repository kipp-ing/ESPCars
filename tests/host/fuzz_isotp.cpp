// Q3-2 fuzz target: ISO-TP reassembly, RxTransfer::on_frame + poll
// (components/isotp/isotp_core.h), plus a TxTransfer -> RxTransfer round trip under the same
// fuzzed configuration.
//
// Input layout:
//   byte 0     bit 0 extended addressing, bit 1 padding, bits 2-7 round-trip refusal pattern
//   byte 1     block_size we grant (0 is mapped to 1: the schema's range is 1..255)
//   byte 2     st_min_raw we request (any raw value, reserved ones included)
//   bytes 3-4  capacity = max_message_size, 8..4095 (the schema's range)
//   byte 5     receive_address, byte 6 target_address (extended addressing only)
//   bytes 7-8  round-trip message length selector
//   rest       received frames, each [ctl][dlc bytes]: dlc = (ctl & 0x0F) % 9, clipped to what is
//              left; ctl >> 4 picks how far the clock advances before the frame.
//
// Invariants (abort on violation):
//   - size() <= capacity after every on_frame/poll;
//   - MESSAGE_COMPLETE => size() equals the declared length (single frame: its PCI length and
//     payload; multi-frame: the accepted first frame's length);
//   - every flow control we are told to send decodes as FLOW_CONTROL with the status the action
//     implies (CONTINUE with our block size and STmin, or BUFFER_OVERFLOW only for a first frame
//     larger than capacity);
//   - TxTransfer + encode_* -> RxTransfer under the same config delivers identical bytes, even
//     when the CAN layer refuses frames (B12 re-offer).

#include "fuzz_common.h"
#include "isotp_core.h"

#include <cstring>

using namespace esphome::isotp;

namespace {

FUZZ_COUNTER(isotp_frames);
FUZZ_COUNTER(isotp_single_complete);
FUZZ_COUNTER(isotp_multi_complete);
FUZZ_COUNTER(isotp_flow_control_sent);
FUZZ_COUNTER(isotp_overflow);
FUZZ_COUNTER(isotp_roundtrip_ok);

const uint32_t CLOCK_STEPS[16] = {0, 1, 1, 2, 5, 10, 20, 50, 100, 200, 500, 999, 1000, 1001, 2000, 60000};

/// The flow control `out` must decode as one, from the peer's side of the addressing.
PciInfo decode_our_flow_control(const IsoTpConfig &cfg, const Frame &out) {
  FUZZ_CHECK(out.dlc <= FRAME_LEN);
  IsoTpConfig peer = cfg;
  peer.receive_address = cfg.target_address;
  auto bytes = fuzz::exact_copy(out.data, out.dlc);
  const PciInfo info = decode_pci(peer, bytes.get(), out.dlc);
  FUZZ_CHECK(info.type == PciType::PCI_TYPE_FLOW_CONTROL);
  return info;
}

void round_trip(const IsoTpConfig &base, uint8_t refuse_pattern, uint16_t len, const uint8_t *seed, size_t seed_len) {
  IsoTpConfig tx_cfg = base;
  IsoTpConfig rx_cfg = base;
  tx_cfg.target_address = base.target_address;
  tx_cfg.receive_address = base.receive_address;
  rx_cfg.receive_address = base.target_address;  // what the sender stamps, the receiver accepts
  rx_cfg.target_address = base.receive_address;

  // Every buffer is exactly as large as the capacity under test, so a write (or read) past it is
  // an ASan report rather than a silent store into the slack of a larger array.
  auto msg = fuzz::exact_buffer(len);
  for (uint16_t i = 0; i < len; i++)
    msg[i] = static_cast<uint8_t>((seed_len ? seed[(i * 31u) % seed_len] : 0) ^ i);
  auto tx_buf = fuzz::exact_buffer(base.max_message_size);
  auto rx_buf = fuzz::exact_buffer(base.max_message_size);
  TxTransfer tx;
  tx.init(tx_buf.get(), base.max_message_size);
  RxTransfer rx;
  rx.init(rx_buf.get(), base.max_message_size);

  uint32_t now = 5000;
  FUZZ_CHECK(tx.begin(msg.get(), len, now));
  bool refused_last = false;
  bool delivered = false;
  for (uint32_t step = 0; step < 100000 && !delivered; step++) {
    Frame f{};
    const TxAction ta = tx.poll(tx_cfg, now, now * 1000u, &f);
    FUZZ_CHECK(ta != TxAction::TX_ACTION_FAILED);
    if (ta == TxAction::TX_ACTION_NOTHING) {
      now += 1 + (st_min_to_us(rx_cfg.st_min_raw) + 999) / 1000;
      continue;
    }
    if (ta == TxAction::TX_ACTION_COMPLETE)
      break;
    // SEND_FRAME: refuse at most once in a row, per the pattern, so B12 re-offers are exercised
    // without ever reaching the stall timeout.
    if (!refused_last && ((refuse_pattern >> (step % 6)) & 1)) {
      refused_last = true;
      now += 1;
      continue;
    }
    refused_last = false;
    tx.confirm_sent(tx_cfg, now, now * 1000u);
    auto bytes = fuzz::exact_copy(f.data, f.dlc);
    Frame fc{};
    const RxAction ra = rx.on_frame(rx_cfg, bytes.get(), f.dlc, now, &fc);
    FUZZ_CHECK(rx.size() <= base.max_message_size);
    FUZZ_CHECK(ra != RxAction::RX_ACTION_FAILED && ra != RxAction::RX_ACTION_SEND_FLOW_CONTROL_FAILED);
    if (ra == RxAction::RX_ACTION_SEND_FLOW_CONTROL) {
      // Route it back the way the component does: decoded from the sender's side.
      FUZZ_CHECK(fc.dlc <= FRAME_LEN);
      auto fc_bytes = fuzz::exact_copy(fc.data, fc.dlc);
      const PciInfo info = decode_pci(tx_cfg, fc_bytes.get(), fc.dlc);
      FUZZ_CHECK(info.type == PciType::PCI_TYPE_FLOW_CONTROL);
      tx.on_flow_control(info, now);
    } else if (ra == RxAction::RX_ACTION_MESSAGE_COMPLETE) {
      FUZZ_CHECK(rx.size() == len);
      FUZZ_CHECK(std::memcmp(rx.data(), msg.get(), len) == 0);
      delivered = true;
    }
    FUZZ_CHECK(rx.poll(rx_cfg, now) == RxAction::RX_ACTION_NOTHING);
    now += 1;
  }
  FUZZ_CHECK(delivered);
  FUZZ_HIT(isotp_roundtrip_ok);
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  fuzz::Reader in(data, size);
  const uint8_t flags = in.u8();
  IsoTpConfig cfg;
  cfg.address_extension_len = (flags & 0x01) ? 1 : 0;
  cfg.padding_enabled = (flags & 0x02) != 0;
  const uint8_t bs = in.u8();
  cfg.block_size = bs != 0 ? bs : 1;
  cfg.st_min_raw = in.u8();
  cfg.max_message_size = static_cast<uint16_t>(8 + in.u16() % (4095 - 8 + 1));
  cfg.receive_address = in.u8();
  cfg.target_address = in.u8();
  const uint16_t rt_selector = in.u16();

  // Exactly `capacity` bytes: a reassembly write past capacity must be an ASan report (a planted
  // consecutive-frame over-copy at isotp_core.h's memcpy is caught only this way).
  auto buffer = fuzz::exact_buffer(cfg.max_message_size);
  RxTransfer rx;
  rx.init(buffer.get(), cfg.max_message_size);

  uint32_t now = 1000;
  uint16_t declared = 0;  // length of the first frame currently being reassembled
  while (!in.exhausted()) {
    const uint8_t ctl = in.u8();
    now += CLOCK_STEPS[ctl >> 4];
    size_t dlc = 0;
    const uint8_t *frame = in.take((ctl & 0x0F) % 9, &dlc);
    auto bytes = fuzz::exact_copy(frame, dlc);
    const uint8_t d = static_cast<uint8_t>(dlc);
    const PciInfo info = decode_pci(cfg, bytes.get(), d);
    Frame out{};
    const RxAction ra = rx.on_frame(cfg, bytes.get(), d, now, &out);
    FUZZ_HIT(isotp_frames);
    FUZZ_CHECK(rx.size() <= cfg.max_message_size);
    switch (ra) {
      case RxAction::RX_ACTION_MESSAGE_COMPLETE:
        if (info.type == PciType::PCI_TYPE_SINGLE) {
          FUZZ_CHECK(rx.size() == info.length);
          FUZZ_CHECK(std::memcmp(rx.data(), bytes.get() + info.payload_offset, info.length) == 0);
          FUZZ_HIT(isotp_single_complete);
        } else {
          FUZZ_CHECK(info.type == PciType::PCI_TYPE_CONSECUTIVE);
          FUZZ_CHECK(declared != 0 && rx.size() == declared);
          FUZZ_HIT(isotp_multi_complete);
        }
        declared = 0;
        break;
      case RxAction::RX_ACTION_SEND_FLOW_CONTROL: {
        const PciInfo fc = decode_our_flow_control(cfg, out);
        FUZZ_CHECK(fc.status == FlowStatus::FLOW_STATUS_CONTINUE);
        FUZZ_CHECK(fc.block_size == cfg.block_size && fc.st_min_raw == cfg.st_min_raw);
        if (info.type == PciType::PCI_TYPE_FIRST) {
          FUZZ_CHECK(info.length <= cfg.max_message_size);
          declared = info.length;
        } else {
          FUZZ_CHECK(info.type == PciType::PCI_TYPE_CONSECUTIVE);
        }
        FUZZ_HIT(isotp_flow_control_sent);
        break;
      }
      case RxAction::RX_ACTION_SEND_FLOW_CONTROL_FAILED: {
        const PciInfo fc = decode_our_flow_control(cfg, out);
        FUZZ_CHECK(fc.status == FlowStatus::FLOW_STATUS_BUFFER_OVERFLOW);
        FUZZ_CHECK(info.type == PciType::PCI_TYPE_FIRST && info.length > cfg.max_message_size);
        FUZZ_CHECK(rx.error() == IsoTpError::OVERFLOW_LOCAL);
        declared = 0;
        FUZZ_HIT(isotp_overflow);
        break;
      }
      case RxAction::RX_ACTION_FAILED:
        FUZZ_CHECK(rx.error() == IsoTpError::WRONG_SEQUENCE);
        declared = 0;
        break;
      case RxAction::RX_ACTION_NOTHING:
        break;
    }
    if (!rx.is_busy())
      declared = 0;
    const RxAction pa = rx.poll(cfg, now);
    FUZZ_CHECK(pa == RxAction::RX_ACTION_NOTHING ||
               (pa == RxAction::RX_ACTION_FAILED && rx.error() == IsoTpError::TIMEOUT_CF));
    FUZZ_CHECK(rx.size() <= cfg.max_message_size);
  }

  const uint16_t rt_cap = cfg.max_message_size < 512 ? cfg.max_message_size : 512;
  const uint16_t rt_len = static_cast<uint16_t>(1 + rt_selector % rt_cap);
  round_trip(cfg, static_cast<uint8_t>(flags >> 2), rt_len, data, size);
  return 0;
}

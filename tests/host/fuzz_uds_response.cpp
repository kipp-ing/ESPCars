// Q3-3 fuzz target: UDS response handling — classify_response (components/uds/uds_proto.h) and
// the field extractors field_covered / extract_raw_bits / extract_ascii / extract_hexdump
// (components/uds/uds_decode.h) over an arbitrary response and an arbitrary field geometry.
//
// Input layout:
//   byte 0       request length 1..8 (0 is mapped to 1), then that many request bytes
//   bytes        resp_min_len (u16 LE)
//   bytes        FieldView: bit_pos (u16), bit_size (u8), flags (u8), repeat_count (u8),
//                repeat_stride (u16), element (u16)
//   byte         output capacity for ASCII/hexdump, 0..255
//   rest         the response
//
// Invariants (abort on violation), from docs/uds-spec.md UDS-RX-2 / UDS-RX-4 and uds_decode.h.
// The verdict oracle is hard-coded from the spec (spec_echo_len, spec_nrc_class below), never
// production's echo_len() / classify_nrc(), so a regression in either table is a finding:
//   - the verdict equals the spec's ordered classification (spec_verdict), in both directions;
//     in particular a well-formed positive response (resp[0] == SID + 0x40, resp_len >= 1 + echo,
//     echo matching) is ACCEPT or PARTIAL, and `7F <SID> <NRC>` with resp_len >= 3 is NEGATIVE;
//   - ACCEPT/PARTIAL: resp[0] == SID + 0x40, resp_len >= 1 + echo_len, the identifier echo
//     matches the request byte for byte, nrc 0 / NONE; ACCEPT => resp_len >= resp_min_len,
//     PARTIAL => resp_len < resp_min_len (so never PARTIAL for resp_min_len 0);
//   - NEGATIVE: resp_len >= 3, resp = 7F <SID> <NRC>, nrc is the NRC byte and nrc_class its
//     UDS-RX-4 class;
//   - any other verdict carries no NRC;
//   - field_covered <=> extract_raw_bits succeeds, for every numeric width (bit_size <= 64);
//     for a byte-aligned field of any width, field_covered <=> the bytes are in range;
//   - an extracted unsigned, unswapped value fits in bit_size bits;
//   - extract_hexdump returns 0 or exactly 2 x the field's bytes, and then that many hex digits;
//     extract_ascii, when it succeeds, copies exactly the field's bytes and NUL-terminates.

#include "fuzz_common.h"
#include "uds_decode.h"
#include "uds_proto.h"

#include <cstring>

using namespace esphome::uds;

namespace {

FUZZ_COUNTER(uds_classified);
FUZZ_COUNTER(uds_accept);
FUZZ_COUNTER(uds_partial);
FUZZ_COUNTER(uds_negative);
FUZZ_COUNTER(uds_field_extracted);
FUZZ_COUNTER(uds_bytes_extracted);

// The spec's tables, written out here rather than taken from production (UDS-RX-2: echo 2 for
// 0x22, 1 for 0x1A/0x21/0x19, 0 otherwise, capped at req_len - 1; UDS-RX-4: the NRC classes).
size_t spec_echo_len(uint8_t sid, size_t req_len) {
  size_t n = 0;
  if (sid == 0x22)
    n = 2;
  else if (sid == 0x1A || sid == 0x21 || sid == 0x19)
    n = 1;
  return n < req_len - 1 ? n : req_len - 1;  // req_len >= 1 here
}

NrcClass spec_nrc_class(uint8_t nrc) {
  if (nrc == 0x78)
    return NrcClass::NRC_CLASS_PENDING;
  if (nrc == 0x21 || nrc == 0x22)
    return NrcClass::NRC_CLASS_BUSY;
  if (nrc == 0x31)
    return NrcClass::NRC_CLASS_UNSUPPORTED;
  if (nrc == 0x33 || nrc == 0x35)
    return NrcClass::NRC_CLASS_DENIED;
  return NrcClass::NRC_CLASS_OTHER;
}

// UDS-RX-2, in the spec's order.
RespVerdict spec_verdict(const uint8_t *req, size_t req_len, const uint8_t *resp, size_t resp_len, uint16_t min_len) {
  const uint8_t sid = req[0];
  if (resp[0] == 0x7F) {
    if (resp_len < 3)
      return RespVerdict::RESP_VERDICT_TOO_SHORT;
    return resp[1] == sid ? RespVerdict::RESP_VERDICT_NEGATIVE : RespVerdict::RESP_VERDICT_NOT_OURS;
  }
  if (resp[0] != static_cast<uint8_t>(sid + 0x40))
    return RespVerdict::RESP_VERDICT_NOT_OURS;
  const size_t n = spec_echo_len(sid, req_len);
  if (resp_len < 1 + n)
    return RespVerdict::RESP_VERDICT_TOO_SHORT;
  for (size_t i = 1; i <= n; i++)
    if (resp[i] != req[i])
      return RespVerdict::RESP_VERDICT_NOT_OURS;
  return resp_len < min_len ? RespVerdict::RESP_VERDICT_PARTIAL : RespVerdict::RESP_VERDICT_ACCEPT;
}

void check_verdict(const uint8_t *req, size_t req_len, const uint8_t *resp, size_t resp_len, uint16_t min_len) {
  const ResponseCheck r = classify_response(req, req_len, resp, resp_len, min_len);
  FUZZ_HIT(uds_classified);
  const uint8_t sid = req[0];
  const size_t n = spec_echo_len(sid, req_len);
  FUZZ_CHECK(r.verdict == spec_verdict(req, req_len, resp, resp_len, min_len));
  // The converse directions, spelled out: a well-formed answer is never rejected.
  if (resp[0] != 0x7F && resp[0] == static_cast<uint8_t>(sid + 0x40) && resp_len >= 1 + n &&
      (n == 0 || std::memcmp(resp + 1, req + 1, n) == 0))
    FUZZ_CHECK(r.verdict == RespVerdict::RESP_VERDICT_ACCEPT || r.verdict == RespVerdict::RESP_VERDICT_PARTIAL);
  if (resp_len >= 3 && resp[0] == 0x7F && resp[1] == sid)
    FUZZ_CHECK(r.verdict == RespVerdict::RESP_VERDICT_NEGATIVE);
  switch (r.verdict) {
    case RespVerdict::RESP_VERDICT_ACCEPT:
    case RespVerdict::RESP_VERDICT_PARTIAL: {
      FUZZ_CHECK(resp_len >= 1);
      FUZZ_CHECK(resp[0] == static_cast<uint8_t>(sid + UDS_POSITIVE_OFFSET));
      FUZZ_CHECK(resp[0] != UDS_NEGATIVE_SID);
      FUZZ_CHECK(resp_len >= 1 + n);
      FUZZ_CHECK(n == 0 || std::memcmp(resp + 1, req + 1, n) == 0);
      FUZZ_CHECK(r.nrc == 0 && r.nrc_class == NrcClass::NRC_CLASS_NONE);
      if (r.verdict == RespVerdict::RESP_VERDICT_ACCEPT) {
        FUZZ_CHECK(resp_len >= min_len);
        FUZZ_HIT(uds_accept);
      } else {
        FUZZ_CHECK(min_len != 0 && resp_len < min_len);
        FUZZ_HIT(uds_partial);
      }
      break;
    }
    case RespVerdict::RESP_VERDICT_NEGATIVE:
      FUZZ_CHECK(resp_len >= 3);
      FUZZ_CHECK(resp[0] == UDS_NEGATIVE_SID && resp[1] == sid);
      FUZZ_CHECK(r.nrc == resp[2] && r.nrc_class == spec_nrc_class(resp[2]));
      FUZZ_CHECK(r.nrc_class != NrcClass::NRC_CLASS_NONE);
      FUZZ_HIT(uds_negative);
      break;
    case RespVerdict::RESP_VERDICT_NOT_OURS:
    case RespVerdict::RESP_VERDICT_TOO_SHORT:
      FUZZ_CHECK(r.nrc == 0 && r.nrc_class == NrcClass::NRC_CLASS_NONE);
      break;
    default:
      FUZZ_CHECK(!"unknown verdict");
  }
}

void check_field(const uint8_t *resp, size_t resp_len, const FieldView &f, uint16_t element, size_t out_cap) {
  const bool covered = field_covered(f, resp_len, element);
  uint64_t raw = 0xA5A5A5A5A5A5A5A5ULL;
  const bool extracted = extract_raw_bits(resp, resp_len, f, element, &raw);
  if (f.bit_size <= 64)
    FUZZ_CHECK(covered == extracted);
  else
    FUZZ_CHECK(!extracted);
  if (!extracted)
    FUZZ_CHECK(raw == 0xA5A5A5A5A5A5A5A5ULL);  // "writes nothing" on refusal
  if (extracted) {
    FUZZ_HIT(uds_field_extracted);
    if ((f.flags & (FIELD_FLAG_SIGNED | FIELD_FLAG_BYTESWAP)) == 0 && f.bit_size < 64)
      FUZZ_CHECK((raw >> f.bit_size) == 0);
    int64_t value = 0;
    (void) extract_raw(resp, resp_len, f, element, &value);
  }

  const uint32_t start = static_cast<uint32_t>(f.bit_pos) + static_cast<uint32_t>(element) * f.repeat_stride;
  const bool aligned = (start & 7u) == 0 && (f.bit_size & 7u) == 0;
  const uint8_t *bytes = nullptr;
  size_t n = 0;
  const bool in_range = field_bytes(resp, resp_len, f, element, &bytes, &n);
  if (aligned)
    FUZZ_CHECK(in_range == covered);
  else
    FUZZ_CHECK(!in_range);
  if (in_range) {
    FUZZ_CHECK(n == f.bit_size / 8u && bytes >= resp && bytes + n <= resp + resp_len);
    FUZZ_HIT(uds_bytes_extracted);
  }

  // Exact-size output buffers, so an off-by-one in the terminator is an ASan report.
  auto out = fuzz::exact_buffer(out_cap);
  const size_t hex = extract_hexdump(resp, resp_len, f, element, reinterpret_cast<char *>(out.get()), out_cap);
  FUZZ_CHECK(hex == 0 || (in_range && hex == 2 * n));
  if (hex != 0) {
    FUZZ_CHECK(std::strlen(reinterpret_cast<const char *>(out.get())) == hex);
    for (size_t i = 0; i < hex; i++) {
      const char c = static_cast<char>(out[i]);
      FUZZ_CHECK((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F'));
    }
  }
  FUZZ_CHECK(hex != 0 || !in_range || out_cap < 2 * n + 1);

  auto ascii = fuzz::exact_buffer(out_cap);
  const bool copied = extract_ascii(resp, resp_len, f, element, reinterpret_cast<char *>(ascii.get()), out_cap);
  FUZZ_CHECK(copied == (in_range && out_cap >= n + 1));
  if (copied) {
    FUZZ_CHECK(std::memcmp(ascii.get(), bytes, n) == 0);
    FUZZ_CHECK(ascii[n] == 0);
  }
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  fuzz::Reader in(data, size);
  size_t req_len = in.u8() % 9;
  if (req_len == 0)
    req_len = 1;
  uint8_t req_bytes[8] = {0};
  size_t got = 0;
  const uint8_t *r = in.take(req_len, &got);
  std::memcpy(req_bytes, r, got);
  auto req = fuzz::exact_copy(req_bytes, req_len);
  const uint16_t min_len = in.u16();

  FieldView f{};
  f.name = "";
  f.unit = "";
  f.bit_pos = in.u16();
  f.bit_size = in.u8();
  f.flags = in.u8();
  f.repeat_count = in.u8();
  f.repeat_stride = in.u16();
  const uint16_t element = in.u16();
  const size_t out_cap = in.u8();

  const size_t resp_len = in.remaining();
  const uint8_t *resp_src = in.take(resp_len, &got);
  auto resp = fuzz::exact_copy(resp_src, resp_len);

  if (resp_len > 0)
    check_verdict(req.get(), req_len, resp.get(), resp_len, min_len);
  else
    FUZZ_CHECK(classify_response(req.get(), req_len, resp.get(), 0, min_len).verdict ==
               RespVerdict::RESP_VERDICT_NOT_OURS);
  check_field(resp.get(), resp_len, f, element, out_cap);
  // Elements other than the chosen one walk the stride arithmetic at its extremes.
  if (f.repeat_count != 0)
    check_field(resp.get(), resp_len, f, static_cast<uint16_t>(f.repeat_count - 1), out_cap);
  return 0;
}

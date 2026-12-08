// Q3-5 fuzz target: CCP DTO decoding. Three entry points on the same frames:
//   - decode_dto (components/ccp/ccp_proto.h), pure;
//   - daq_anchor_matches (ccp_proto.h), pure;
//   - CcpHub::on_frame (components/ccp/ccp.cpp), the real hub through the ccp_s3 fixture of
//     test_glue_ccp_spec.cpp: the generated transport_runtime.h extract, response ID 0x701,
//     receive IDs 0x702/0x703 registered, allow_write on, USE_CCP_WRITE.
//
// Input layout:
//   byte 0   config: bit 0 configure a DAQ anchor; bit 1 anchor is 2 bytes (else 1); bit 2 start a
//            daq_read; bit 3 require_anchor; bits 4-5 field count - 1 (1..3); bit 6 DTO ID 0x703
//            (else 0x702); bit 7 send GET_CCP_VERSION first when no daq_read starts.
//   byte 1-2 anchor bytes
//   byte 3   field sizes, 2 bits each (size = 1 + bits), fields 0..2
//   byte 4   bits 0-2 samples - 1; bits 4-7 the offset for the direct daq_anchor_matches call
//   rest     ops, one control byte each; lo = ctl & 0x0F:
//              0..8   a raw frame of dlc = lo bytes taken from the input (clipped); bits 4-5 pick
//                     the ID {0x701, 0x702, 0x703, 0x704 (unregistered)}; bit 6 extended; bit 7 rtr;
//              9, 15  a well-formed positive CRM for the last sent counter, payload 1 0 3 4 5 (as a
//                     GET_DAQ_SIZE reply: one ODT, first PID 0);
//              10     a CRM for the last sent counter: [rc][5 payload bytes] from the input;
//              11     advance the clock by next byte * 16 ms, then loop();
//              12     GET_CCP_VERSION (refused while something is in flight);
//              13     daq_read again with the same request;
//              14     a DAQ sample on the DTO ID: [0x00][next byte % 8 bytes from the input]; it counts
//                     only while the GET_DAQ_SIZE reply's first PID is 0 (op 9/15, or op 10 with byte 4 0).
//
// Invariants (abort on violation):
//   - decode_dto: RESPONSE => len >= 3, in[0] == 0xFF, data == in + 3, data_len == len - 3,
//     return_code/ctr are in[1]/in[2]; DAQ => len >= 1, in[0] <= 0xFD, pid == in[0],
//     data == in + 1, data_len == len - 1; EVENT => PID FE, len >= 2, same payload layout;
//     INVALID => len == 0, (in[0] == 0xFF and len < 3), or (in[0] == 0xFE and len < 2).
//     Never past the input (ASan, exact-size copies).
//   - daq_anchor_matches equals an independent reference (offset + expect_len <= len and the
//     bytes equal).
//   - on_frame: an extended, RTR or unregistered-ID frame triggers no callback and no TX; a DAQ
//     callback carries pid == in[0] and exactly in[1..dlc); a response callback carries rc ==
//     in[1] and exactly in[3..dlc); frames_seen rises by at most one per frame, only on the DTO
//     ID and with the first PID from GET_DAQ_SIZE, which the harness takes itself from CRM byte 4
//     of the positive reply to the GET_DAQ_SIZE it saw sent, never from the hub; a completed
//     DaqReadResult has anchor_ok <= frames_seen <= samples, and on ok one value per requested
//     field with the field's size.

#include "fuzz_common.h"

#define USE_CCP_WRITE
#include "transport_runtime.h"

#include <cstring>
#include <vector>

using namespace esphome;

namespace {

FUZZ_COUNTER(ccp_frames);
FUZZ_COUNTER(ccp_dto_response);
FUZZ_COUNTER(ccp_dto_daq);
FUZZ_COUNTER(ccp_dto_invalid);
FUZZ_COUNTER(ccp_filtered);
FUZZ_COUNTER(ccp_anchor_match);
FUZZ_COUNTER(ccp_response_delivered);
FUZZ_COUNTER(ccp_daq_delivered);
FUZZ_COUNTER(ccp_daq_collected);
FUZZ_COUNTER(ccp_daq_read_done);
FUZZ_COUNTER(ccp_daq_read_ok);

constexpr uint32_t IDS[4] = {0x701, 0x702, 0x703, 0x704};

struct ProbeHub : ccp::CcpHub {
  using CcpHub::CcpHub;
  uint16_t frames_seen() const { return this->daq_read_result_.frames_seen; }
};

struct Observed {
  unsigned daq{0}, responses{0}, errors{0}, completions{0};
  const uint8_t *frame{nullptr};
  uint8_t frame_len{0};
  int first_pid{-1};  // The harness's own D4 oracle; -1 until a GET_DAQ_SIZE reply names one.
  ccp::DaqReadRequest req;
};

void check_decode(const uint8_t *in, uint8_t len) {
  const ccp::Dto dto = ccp::decode_dto(in, len);
  switch (dto.kind) {
    case ccp::DtoKind::DTO_KIND_RESPONSE:
      FUZZ_HIT(ccp_dto_response);
      FUZZ_CHECK(len >= 3 && in[0] == ccp::CCP_RESPONSE_MARKER);
      FUZZ_CHECK(dto.data == in + 3 && dto.data_len == len - 3);
      FUZZ_CHECK(dto.return_code == in[1] && dto.ctr == in[2]);
      break;
    case ccp::DtoKind::DTO_KIND_DAQ:
      FUZZ_HIT(ccp_dto_daq);
      FUZZ_CHECK(len >= 1 && in[0] <= 0xFD);
      FUZZ_CHECK(dto.pid == in[0] && dto.data == in + 1 && dto.data_len == len - 1);
      break;
    case ccp::DtoKind::DTO_KIND_EVENT:
      FUZZ_CHECK(len >= 2 && in[0] == ccp::CCP_EVENT_MARKER);
      FUZZ_CHECK(dto.pid == in[0] && dto.data == in + 1 && dto.data_len == len - 1);
      break;
    case ccp::DtoKind::DTO_KIND_INVALID:
      FUZZ_HIT(ccp_dto_invalid);
      FUZZ_CHECK(len == 0 || (in[0] == ccp::CCP_RESPONSE_MARKER && len < 3) ||
                 (in[0] == ccp::CCP_EVENT_MARKER && len < 2));
      break;
  }
  if (dto.data != nullptr)
    FUZZ_CHECK(dto.data + dto.data_len == in + len);
}

void check_anchor(const uint8_t *in, uint8_t len, uint8_t offset, const uint8_t *expect, uint8_t expect_len) {
  // exact_copy(_, 0) is still a real pointer: nullptr would be the production "no anchor" refusal.
  auto exp = fuzz::exact_copy(expect, expect_len);
  const uint8_t *exp_ptr = exp.get();
  const bool got = ccp::daq_anchor_matches(in, len, offset, exp_ptr, expect_len);
  bool want = static_cast<size_t>(offset) + expect_len <= len;
  for (uint8_t i = 0; want && i < expect_len; i++)
    want = in[offset + i] == exp_ptr[i];
  FUZZ_CHECK(got == want);
  if (got)
    FUZZ_HIT(ccp_anchor_match);
}

void feed(ProbeHub &hub, can_gateway::GatewayPort &port, Observed &obs, uint32_t id, const uint8_t *bytes, uint8_t dlc,
          bool extended, bool rtr, uint8_t anchor_offset, const uint8_t *anchor, uint8_t anchor_len) {
  FUZZ_HIT(ccp_frames);
  auto in = fuzz::exact_copy(bytes, dlc);
  check_decode(in.get(), dlc);
  check_anchor(in.get(), dlc, anchor_offset, anchor, anchor_len);

  const Observed before = obs;
  const size_t sent_before = port.sent.size();
  const uint16_t seen_before = hub.frames_seen();
  // A positive CRM for the GET_DAQ_SIZE just sent carries the list's first PID in CRM byte 4.
  if (id == 0x701 && !extended && !rtr && dlc >= 5 && in[0] == ccp::CCP_RESPONSE_MARKER && in[1] == 0 &&
      !port.sent.empty() && port.sent.back().data[0] == ccp::GET_DAQ_SIZE && in[2] == port.sent.back().data[1])
    obs.first_pid = in[4];
  obs.frame = in.get();
  obs.frame_len = dlc;
  hub.on_frame({id, in.get(), dlc, extended, rtr});
  obs.frame = nullptr;
  const bool filtered = extended || rtr || id == 0x704;
  if (filtered) {
    FUZZ_HIT(ccp_filtered);
    FUZZ_CHECK(obs.daq == before.daq && obs.responses == before.responses && obs.errors == before.errors);
    FUZZ_CHECK(obs.completions == before.completions && port.sent.size() == sent_before);
  }
  if (hub.frames_seen() != seen_before && obs.completions == before.completions) {
    FUZZ_HIT(ccp_daq_collected);
    FUZZ_CHECK(hub.frames_seen() == seen_before + 1);
    FUZZ_CHECK(id == obs.req.dto_id && dlc >= 1 && in[0] == obs.first_pid);
  }
}

uint8_t last_ctr(const can_gateway::GatewayPort &port) { return port.sent.empty() ? 0 : port.sent.back().data[1]; }

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  fuzz::Reader in(data, size);
  const uint8_t config = in.u8();
  const uint8_t anchor[2] = {in.u8(), in.u8()};
  const uint8_t sizes = in.u8();
  const uint8_t b4 = in.u8();
  const uint8_t anchor_len = (config & 0x01) ? ((config & 0x02) ? 2 : 1) : 0;
  const uint8_t anchor_offset = static_cast<uint8_t>(b4 >> 4);

  transport_now = 0;
  transport_capture_logs = false;  // the host log vectors would grow without bound
  transport_logs.clear();
  transport_log_levels.clear();
  can_gateway::GatewayPort port;
  ProbeHub hub{&port};
  hub.set_allow_write(true);
  hub.register_receive_id(0x701);
  hub.register_receive_id(0x702);
  hub.register_receive_id(0x703);
  if (anchor_len != 0)
    hub.set_daq_anchor(0, 0x1000, std::vector<uint8_t>(anchor, anchor + anchor_len));

  Observed obs;
  hub.add_on_daq_callback([&obs](uint8_t pid, std::vector<uint8_t> payload) {
    FUZZ_CHECK(obs.frame != nullptr && obs.frame_len >= 1 && pid <= 0xFD && pid == obs.frame[0]);
    FUZZ_CHECK(payload.size() == static_cast<size_t>(obs.frame_len - 1));
    FUZZ_CHECK(payload.empty() || std::memcmp(payload.data(), obs.frame + 1, payload.size()) == 0);
    FUZZ_HIT(ccp_daq_delivered);
    obs.daq++;
  });
  hub.add_on_response_callback([&obs](uint8_t, uint8_t rc, std::vector<uint8_t> payload) {
    FUZZ_CHECK(obs.frame != nullptr && obs.frame_len >= 3 && rc == obs.frame[1]);
    FUZZ_CHECK(payload.size() == static_cast<size_t>(obs.frame_len - 3));
    FUZZ_CHECK(payload.empty() || std::memcmp(payload.data(), obs.frame + 3, payload.size()) == 0);
    FUZZ_HIT(ccp_response_delivered);
    obs.responses++;
  });
  hub.add_on_error_callback([&obs](uint8_t, uint8_t) { obs.errors++; });

  ccp::DaqReadRequest &req = obs.req;
  const unsigned field_count = ((config >> 4) & 0x03) % 3 + 1;
  req.fields.clear();
  for (unsigned i = 0; i < field_count; i++)
    req.fields.push_back({static_cast<uint8_t>(1 + ((sizes >> (2 * i)) & 0x03)), 0, 0x2000u + 0x10u * i});
  req.require_anchor = (config & 0x08) != 0;
  req.samples = static_cast<uint16_t>((b4 & 0x07) + 1);
  req.collect_timeout = 200;
  req.dto_id = (config & 0x40) ? 0x703 : 0x702;
  auto on_done = [&obs](const ccp::DaqReadResult &r) {
    obs.completions++;
    FUZZ_HIT(ccp_daq_read_done);
    FUZZ_CHECK(r.anchor_ok <= r.frames_seen && r.frames_seen <= obs.req.samples);
    if (r.ok) {
      FUZZ_HIT(ccp_daq_read_ok);
      FUZZ_CHECK(r.failed_step == nullptr && r.values.size() == obs.req.fields.size());
      for (size_t i = 0; i < r.values.size(); i++)
        FUZZ_CHECK(r.values[i].size() == obs.req.fields[i].size);
    }
  };
  if (config & 0x04) {
    (void) hub.daq_read(req, on_done);
  } else if (config & 0x80) {
    (void) hub.get_ccp_version();
  }

  while (!in.exhausted()) {
    const uint8_t ctl = in.u8();
    const uint8_t lo = ctl & 0x0F;
    uint8_t buf[8] = {};
    if (lo <= 8) {
      size_t got = 0;
      const uint8_t *p = in.take(lo, &got);
      if (got != 0)
        std::memcpy(buf, p, got);
      feed(hub, port, obs, IDS[(ctl >> 4) & 0x03], buf, static_cast<uint8_t>(got), (ctl & 0x40) != 0, (ctl & 0x80) != 0,
           anchor_offset, anchor, anchor_len);
    } else if (lo == 9 || lo == 15 || lo == 10) {
      uint8_t crm[8] = {ccp::CCP_RESPONSE_MARKER, 0, last_ctr(port), 1, 0, 3, 4, 5};
      if (lo == 10) {
        crm[1] = in.u8();
        for (int i = 3; i < 8; i++)
          crm[i] = in.u8();
      }
      feed(hub, port, obs, 0x701, crm, 8, false, false, anchor_offset, anchor, anchor_len);
    } else if (lo == 11) {
      transport_now += 16u * in.u8();
      hub.loop();
    } else if (lo == 12) {
      (void) hub.get_ccp_version();
    } else if (lo == 13) {
      (void) hub.daq_read(req, on_done);
    } else {  // 14
      const uint8_t n = in.u8() % 8;
      size_t got = 0;
      const uint8_t *p = in.take(n, &got);
      if (got != 0)
        std::memcpy(buf + 1, p, got);
      feed(hub, port, obs, req.dto_id, buf, static_cast<uint8_t>(1 + got), false, false, anchor_offset, anchor,
           anchor_len);
    }
  }
  return 0;
}

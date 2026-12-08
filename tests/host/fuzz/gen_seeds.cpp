// Seed-corpus generator for the host fuzz targets (Q3, #129): `make -C tests/host fuzz-seeds`.
//
// Every seed is synthetic and generic — built from this repo's own encoders (isotp_core.h,
// uds_blob_builder.h), a re-derivation of the LIN PID/checksum rules, and the fictional `mini`
// UDS fixture. No bench capture and no vehicle data, ever (CLAUDE.md, script/check_no_private_data.py).
// Output is deterministic: rerunning rewrites the checked-in files byte for byte.
//
// Each section encodes the input layout documented at the top of the matching fuzz_<name>.cpp;
// change both together.
//
//   gen_seeds <corpus-root>    writes <corpus-root>/<target>/<seed-name>

#include "isotp_core.h"
#include "uds_blob_builder.h"
#include "uds_catalog.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <sys/stat.h>

using Bytes = std::vector<uint8_t>;

namespace {

std::string g_root;
int g_written = 0;

void write_seed(const char *target, const char *name, const Bytes &bytes) {
  if (bytes.size() > 4096) {
    std::fprintf(stderr, "seed %s/%s is %zu bytes; the limit is 4 KiB\n", target, name, bytes.size());
    std::exit(1);
  }
  const std::string dir = g_root + "/" + target;
  mkdir(g_root.c_str(), 0755);
  mkdir(dir.c_str(), 0755);
  const std::string path = dir + "/" + name;
  FILE *f = std::fopen(path.c_str(), "wb");
  if (f == nullptr || std::fwrite(bytes.data(), 1, bytes.size(), f) != bytes.size()) {
    std::fprintf(stderr, "cannot write %s\n", path.c_str());
    std::exit(1);
  }
  std::fclose(f);
  g_written++;
}

void append(Bytes &v, std::initializer_list<uint8_t> b) { v.insert(v.end(), b.begin(), b.end()); }
void append(Bytes &v, const Bytes &b) { v.insert(v.end(), b.begin(), b.end()); }

// ------------------------------------------------------------------------------------------
// LIN (fuzz_lin.cpp): [config][events...]; 0xFD break, 0xFE timeout, 0xFF frame error.
// PID parity and checksums per LIN 2.x, derived independently of the production code.
// ------------------------------------------------------------------------------------------

uint8_t lin_pid(uint8_t id) {
  const uint8_t p0 = ((id >> 0) ^ (id >> 1) ^ (id >> 2) ^ (id >> 4)) & 1;
  const uint8_t p1 = static_cast<uint8_t>(~((id >> 1) ^ (id >> 3) ^ (id >> 4) ^ (id >> 5)) & 1);
  return static_cast<uint8_t>(id | p0 << 6 | p1 << 7);
}

uint8_t lin_checksum(uint8_t id, const Bytes &data, bool enhanced) {
  unsigned sum = enhanced && id != 0x3C && id != 0x3D ? lin_pid(id) : 0;
  for (uint8_t b : data) {
    sum += b;
    if (sum > 0xFF)
      sum -= 0xFF;
  }
  return static_cast<uint8_t>(~sum);
}

/// break byte, sync, PID, payload, checksum. Payloads are chosen so no byte collides with the
/// 0xFD..0xFF event codes; the generator refuses a seed that would.
Bytes lin_frame(uint8_t id, const Bytes &data, bool enhanced = true) {
  Bytes f{0x00, 0x55, lin_pid(id)};
  append(f, data);
  f.push_back(lin_checksum(id, data, enhanced));
  for (size_t i = 1; i < f.size(); i++) {
    if (f[i] >= 0xFD) {
      std::fprintf(stderr, "LIN seed byte 0x%02X collides with an event code; change the payload\n", f[i]);
      std::exit(1);
    }
  }
  return f;
}

void lin_seeds() {
  Bytes s;
  // Commander, a clean 4-byte frame closed by the inter-byte timeout; closing frame 4 bytes.
  s = {0x30};
  append(s, lin_frame(0x10, {0x01, 0x02, 0x03, 0x04}));
  s.push_back(0xFE);
  write_seed("lin", "commander_clean_frame", s);

  // Responder publishing 0x12: the header triggers TX; the echo of 0x12 0x34 + checksum follows.
  s = {0x05};
  append(s, lin_frame(0x12, {0x12, 0x34}));
  s.push_back(0xFE);
  append(s, lin_frame(0x12, {0x12, 0x35}));  // an echo mismatch: a collision
  s.push_back(0xFE);
  write_seed("lin", "responder_echo_and_collision", s);

  // Listener with a declared 2-byte classic frame for 0x05: back-to-back frames, no timeout.
  s = {0x1A};
  append(s, lin_frame(0x05, {0x11, 0x22}, false));
  append(s, lin_frame(0x05, {0x33, 0x44}, false));
  append(s, lin_frame(0x05, {0x55, 0x66}, true));  // the other checksum mode: fallback
  s.push_back(0xFE);
  write_seed("lin", "listener_length_aware", s);

  // UART break events instead of 0x00 bytes, finalizing on the next break.
  s = {0x72};
  Bytes f = lin_frame(0x20, {0xAA, 0xBB, 0xCC});
  f[0] = 0xFD;
  append(s, f);
  append(s, f);
  s.push_back(0xFD);
  write_seed("lin", "uart_break_events", s);

  // A framing error mid-frame, then a trailing one right after a break (N3/B3).
  s = {0x40};
  Bytes partial = lin_frame(0x31, {0x01, 0x02, 0x03, 0x04, 0x05});
  partial.resize(5);
  append(s, partial);
  s.push_back(0xFF);
  s.push_back(0xFD);
  s.push_back(0xFF);
  append(s, lin_frame(0x31, {0x01, 0x02, 0x03, 0x04, 0x05}));
  s.push_back(0xFE);
  write_seed("lin", "frame_errors", s);

  // Unknown length: more bytes than LIN_MAX_DATA_SIZE + 1 hit the overflow guard.
  s = {0x70};
  append(s, {0x00, 0x55, lin_pid(0x11)});
  for (uint8_t i = 0; i < 14; i++)
    s.push_back(static_cast<uint8_t>(0x10 + i));
  s.push_back(0xFE);
  write_seed("lin", "overflow_unknown_length", s);

  // PID parity errors, stray zeros before sync, an empty slot.
  s = {0x00};
  append(s, {0x00, 0x55, static_cast<uint8_t>(lin_pid(0x22) ^ 0x80), 0x01, 0x02});
  append(s, {0x00, 0x00, 0x00, 0x55, lin_pid(0x22), 0xFE});
  append(s, {0x00, 0x55, lin_pid(0x23), 0x07, 0xFE});
  write_seed("lin", "parity_and_empty_slots", s);

  // Diagnostic frame 0x3C: 8 bytes, always classic.
  s = {0x70};
  append(s, lin_frame(0x3C, {0x7F, 0x06, 0xB2, 0x00, 0x01, 0x02, 0x03, 0x04}, false));
  s.push_back(0xFE);
  write_seed("lin", "diagnostic_3c_classic", s);
}

// ------------------------------------------------------------------------------------------
// ISO-TP (fuzz_isotp.cpp): [flags][bs][stmin][cap u16][rx][tx][rt u16] then [ctl][frame]...
// cap is encoded as max_message_size - 8.
// ------------------------------------------------------------------------------------------

using esphome::isotp::Frame;
using esphome::isotp::IsoTpConfig;

Bytes isotp_header(uint8_t flags, uint8_t bs, uint8_t stmin, uint16_t cap, uint8_t rx, uint8_t tx, uint16_t rt) {
  const uint16_t c = static_cast<uint16_t>(cap - 8);
  return Bytes{flags,
               bs,
               stmin,
               static_cast<uint8_t>(c & 0xFF),
               static_cast<uint8_t>(c >> 8),
               rx,
               tx,
               static_cast<uint8_t>(rt & 0xFF),
               static_cast<uint8_t>(rt >> 8)};
}

void put_frame(Bytes &s, const Frame &f, uint8_t clock_step = 1) {
  s.push_back(static_cast<uint8_t>(clock_step << 4 | f.dlc));
  s.insert(s.end(), f.data, f.data + f.dlc);
}

void put_raw(Bytes &s, std::initializer_list<uint8_t> bytes, uint8_t clock_step = 1) {
  s.push_back(static_cast<uint8_t>(clock_step << 4 | bytes.size()));
  append(s, bytes);
}

/// Every frame a sender emits for `msg` (first/single, then consecutive frames in order).
std::vector<Frame> isotp_frames(const IsoTpConfig &cfg, const Bytes &msg) {
  using namespace esphome::isotp;
  std::vector<Frame> out;
  Frame f{};
  if (msg.size() <= single_frame_capacity(cfg)) {
    encode_single_frame(cfg, msg.data(), static_cast<uint16_t>(msg.size()), &f);
    out.push_back(f);
    return out;
  }
  size_t sent = encode_first_frame(cfg, msg.data(), static_cast<uint16_t>(msg.size()), &f);
  out.push_back(f);
  uint8_t seq = 1;
  while (sent < msg.size()) {
    sent += encode_consecutive_frame(cfg, msg.data() + sent, static_cast<uint16_t>(msg.size() - sent), seq, &f);
    out.push_back(f);
    seq = static_cast<uint8_t>((seq + 1) & 0x0F);
  }
  return out;
}

Bytes pattern(size_t n, uint8_t mul, uint8_t add) {
  Bytes b(n);
  for (size_t i = 0; i < n; i++)
    b[i] = static_cast<uint8_t>(i * mul + add);
  return b;
}

void isotp_seeds() {
  IsoTpConfig normal;
  IsoTpConfig padded;
  padded.padding_enabled = true;
  IsoTpConfig extended;
  extended.address_extension_len = 1;
  extended.target_address = 0xF1;  // the sender stamps what our receive_address accepts

  Bytes s = isotp_header(0x00, 8, 0, 256, 0, 0, 9);
  for (const Frame &f : isotp_frames(normal, {0x62, 0x02, 0x07, 0x01, 0x02}))
    put_frame(s, f);
  write_seed("isotp", "single_frame", s);

  s = isotp_header(0x00, 8, 0, 256, 0, 0, 40);
  for (const Frame &f : isotp_frames(normal, pattern(20, 7, 3)))
    put_frame(s, f);
  write_seed("isotp", "multi_frame_20", s);

  s = isotp_header(0x02, 1, 5, 512, 0, 0, 120);
  for (const Frame &f : isotp_frames(padded, pattern(62, 5, 1)))
    put_frame(s, f);
  write_seed("isotp", "padded_block_size_1", s);

  s = isotp_header(0x01, 8, 0, 256, 0xF1, 0x10, 30);
  for (const Frame &f : isotp_frames(extended, pattern(30, 3, 9)))
    put_frame(s, f);
  write_seed("isotp", "extended_addressing", s);

  // A first frame larger than the buffer: overflow flow control.
  s = isotp_header(0x00, 8, 0, 8, 0, 0, 5);
  put_raw(s, {0x10, 0x64, 1, 2, 3, 4, 5, 6});
  write_seed("isotp", "overflow_local", s);

  // A consecutive frame out of order; a stray one with nothing in flight.
  s = isotp_header(0x00, 8, 0, 256, 0, 0, 3);
  put_raw(s, {0x21, 9, 9, 9, 9, 9, 9, 9});
  put_raw(s, {0x10, 0x14, 1, 2, 3, 4, 5, 6});
  put_raw(s, {0x22, 7, 8, 9, 10, 11, 12, 13});
  write_seed("isotp", "wrong_sequence", s);

  // N_Cr expiry between the first and the consecutive frame (clock step 13 = 1001 ms).
  s = isotp_header(0x00, 8, 0, 256, 0, 0, 7);
  put_raw(s, {0x10, 0x0A, 1, 2, 3, 4, 5, 6});
  put_raw(s, {0x21, 7, 8, 9, 10}, 13);
  write_seed("isotp", "timeout_cf", s);

  // Malformed PCIs: empty, SF length 0 and 8, FF declaring <= 7, short FC, unknown type.
  s = isotp_header(0x00, 8, 0xFA, 64, 0, 0, 64);
  put_raw(s, {});
  put_raw(s, {0x00});
  put_raw(s, {0x08, 1, 2, 3, 4, 5, 6, 7});
  put_raw(s, {0x10, 0x07, 1, 2, 3, 4, 5, 6});
  put_raw(s, {0x30, 0x00});
  put_raw(s, {0x30, 0x00, 0x00});
  put_raw(s, {0x40, 1, 2});
  put_raw(s, {0x20});
  write_seed("isotp", "malformed_pci", s);

  // A repeated first frame restarts reassembly; then a large round trip with refusals and a
  // reserved STmin.
  s = isotp_header(0xFC, 2, 0xF5, 4095, 0, 0, 511);
  put_raw(s, {0x10, 0x10, 1, 2, 3, 4, 5, 6});
  for (const Frame &f : isotp_frames(normal, pattern(16, 11, 0)))
    put_frame(s, f);
  write_seed("isotp", "restart_and_large_round_trip", s);
}

// ------------------------------------------------------------------------------------------
// UDS response (fuzz_uds_response.cpp): [req_len][req][min u16][bit_pos u16][bit_size][flags]
// [repeat_count][stride u16][element u16][out_cap][response...]
// ------------------------------------------------------------------------------------------

Bytes uds_case(const Bytes &req, uint16_t min_len, uint16_t bit_pos, uint8_t bit_size, uint8_t flags,
               uint8_t repeat_count, uint16_t stride, uint16_t element, uint8_t out_cap, const Bytes &resp) {
  Bytes s{static_cast<uint8_t>(req.size())};
  append(s, req);
  append(s, {static_cast<uint8_t>(min_len & 0xFF), static_cast<uint8_t>(min_len >> 8)});
  append(s, {static_cast<uint8_t>(bit_pos & 0xFF), static_cast<uint8_t>(bit_pos >> 8), bit_size, flags, repeat_count,
             static_cast<uint8_t>(stride & 0xFF), static_cast<uint8_t>(stride >> 8),
             static_cast<uint8_t>(element & 0xFF), static_cast<uint8_t>(element >> 8), out_cap});
  append(s, resp);
  return s;
}

void uds_response_seeds() {
  using namespace esphome::uds;
  const Bytes rdbi{0x22, 0x02, 0x07};
  const Bytes positive{0x62, 0x02, 0x07, 0x12, 0x34, 0x56, 0x78, 0x9A, 0xBC};
  write_seed("uds_response", "accept_u16", uds_case(rdbi, 9, 24, 16, 0, 1, 0, 0, 32, positive));
  write_seed("uds_response", "partial_short", uds_case(rdbi, 12, 56, 16, 0, 1, 0, 0, 32, positive));
  write_seed("uds_response", "negative_pending", uds_case(rdbi, 9, 24, 16, 0, 1, 0, 0, 8, {0x7F, 0x22, 0x78}));
  write_seed("uds_response", "negative_unsupported", uds_case(rdbi, 9, 24, 8, 0, 1, 0, 0, 8, {0x7F, 0x22, 0x31, 0x00}));
  write_seed("uds_response", "negative_foreign_sid", uds_case(rdbi, 9, 0, 8, 0, 1, 0, 0, 8, {0x7F, 0x2E, 0x22}));
  write_seed("uds_response", "stale_did", uds_case(rdbi, 9, 24, 16, 0, 1, 0, 0, 8, {0x62, 0x02, 0x08, 0, 0, 0}));
  write_seed("uds_response", "too_short", uds_case(rdbi, 9, 24, 16, 0, 1, 0, 0, 8, {0x62, 0x02}));
  write_seed("uds_response", "signed_byteswap",
             uds_case(rdbi, 0, 29, 12, FIELD_FLAG_SIGNED | FIELD_FLAG_BYTESWAP, 1, 0, 0, 8, positive));
  write_seed("uds_response", "u64_field", uds_case(rdbi, 0, 8, 64, 0, 1, 0, 0, 8, positive));
  write_seed("uds_response", "array_last_element_uncovered",
             uds_case(rdbi, 0, 24, 16, FIELD_FLAG_ENUM, 4, 16, 3, 8, positive));
  write_seed("uds_response", "ascii_ecu_identification",
             uds_case({0x1A, 0x90}, 0, 16, 64, FIELD_FLAG_ASCII, 1, 0, 0, 9,
                      {0x5A, 0x90, 'D', 'E', 'M', 'O', '-', '0', '0', '1'}));
  write_seed("uds_response", "hexdump_exact_capacity",
             uds_case({0x21, 0x01}, 0, 16, 32, FIELD_FLAG_HEXDUMP, 1, 0, 0, 9, {0x61, 0x01, 0xDE, 0xAD, 0xBE, 0xEF}));
  write_seed("uds_response", "dtc_subfunction",
             uds_case({0x19, 0x02, 0xFF}, 3, 16, 8, 0, 2, 32, 1, 0, {0x59, 0x02, 0xFF, 0x01, 0x23, 0x45, 0x08}));
  write_seed("uds_response", "no_echo_service", uds_case({0x3E, 0x00}, 0, 8, 8, 0, 1, 0, 0, 4, {0x7E, 0x00}));
}

// ------------------------------------------------------------------------------------------
// UDS catalog (fuzz_uds_catalog.cpp): [mode][blob]; mode bit 0 = fix CRC, bit 1 = 16 B slack.
// ------------------------------------------------------------------------------------------

/// Same calls as test_uds_catalog.cpp's make_mini_blob() (kept in step by hand: that one lives in
/// an anonymous namespace of a test binary).
Bytes make_mini_blob() {
  using namespace esphome::uds;
  udstest::BlobBuilder b;
  b.add_ecu({"DEMO", 0x7E7, 0x7EF, 0, 8, 0, 500, 5000, 0, 2});
  b.add_group({"DT_Demo_Voltage", {0x22, 0x02, 0x07}, GROUP_FLAG_SAFE_READ, 0, 3, 0x0207, 9});
  b.add_group({"DT_Demo_Contactor", {0x22, 0xD0, 0x00}, GROUP_FLAG_SAFE_READ, 3, 1, 0xD000, 4});
  b.add_field({"PRES_Demo_Voltage_Averaged_2Byte", "V", 24, 16, 0, 0, 2, 1, 0, 0});
  b.add_field({"PRES_Demo_Voltage_Maximum_2Byte", "V", 40, 16, 0, 0, 2, 1, 0, 0});
  b.add_field({"PRES_Demo_Voltage_Minimum_2Byte", "V", 56, 16, 0, 0, 2, 1, 0, 0});
  b.add_field({"PRES_Demo_Contactor_State", "", 24, 8, FIELD_FLAG_ENUM, 2, 3, 1, 0, 1});
  b.add_scale({0, 64999, 0.001f, 0.0f, "", 0});
  b.add_scale({65535, 65535, 0.0f, 0.0f, "SNA", SCALE_FLAG_TEXT | SCALE_FLAG_INVALID});
  b.add_scale({0, 0, 1.0f, 0.0f, "OPEN", SCALE_FLAG_TEXT});
  b.add_scale({1, 1, 1.0f, 0.0f, "CLOSED", SCALE_FLAG_TEXT});
  b.add_scale({7, 7, 0.0f, 0.0f, "not available", SCALE_FLAG_TEXT | SCALE_FLAG_INVALID});
  b.add_name("DT_Demo_Voltage_Maximum_Cell_Voltage", NameKind::NAME_KIND_GROUP, 0);
  return b.build();
}

Bytes read_file(const char *path) {
  FILE *f = std::fopen(path, "rb");
  if (f == nullptr) {
    std::fprintf(stderr, "cannot read %s (run from tests/host)\n", path);
    std::exit(1);
  }
  Bytes out;
  int c;
  while ((c = std::fgetc(f)) != EOF)
    out.push_back(static_cast<uint8_t>(c));
  std::fclose(f);
  return out;
}

Bytes with_mode(uint8_t mode, const Bytes &blob) {
  Bytes s{mode};
  append(s, blob);
  return s;
}

void uds_catalog_seeds() {
  const Bytes mini = make_mini_blob();
  write_seed("uds_catalog", "mini_blob_fix_crc", with_mode(0x01, mini));
  write_seed("uds_catalog", "mini_blob_raw", with_mode(0x00, mini));
  write_seed("uds_catalog", "mini_blob_slack", with_mode(0x03, mini));
  write_seed("uds_catalog", "fixture_mini_fix_crc", with_mode(0x01, read_file("../uds/fixtures/mini.dcat")));
  write_seed("uds_catalog", "fixture_mini_multi_fix_crc",
             with_mode(0x01, read_file("../uds/fixtures/mini-multi.dcat")));
}

// ------------------------------------------------------------------------------------------
// CCP (fuzz_ccp.cpp): [config][anchor0][anchor1][field sizes][samples-1 | anchor offset << 4][ops...]
// Op 0x09 is the fixture's well-formed CRM for the last sent counter, 0x0E a DAQ sample on the
// DTO ID, 0x0B a clock step + loop(); the sequences mirror test_glue_ccp_spec.cpp's ccp_s3 cases.
// ------------------------------------------------------------------------------------------

Bytes crms(unsigned n) { return Bytes(n, 0x09); }

void ccp_seeds() {
  // ccp_s3_anchor_collection_counts_and_last_valid_sample: anchor 0xAA required, one 1-byte
  // field, 4 samples; setup is 4 + fields + anchor CRMs, teardown 3.
  Bytes s{0x0D, 0xAA, 0x00, 0x00, 0x13};
  append(s, crms(6));
  append(s, {0x0E, 2, 0xBB, 99, 0x0E, 2, 0xAA, 42, 0x0E, 2, 0xAA, 43, 0x0E, 1, 0xAA});
  append(s, crms(3));
  write_seed("ccp", "daq_anchor_collect", s);
  // Three 2-byte fields + a 1-byte anchor fill the 7-byte ODT exactly.
  s = {0x2D, 0x5A, 0x00, 0x15, 0x11};
  append(s, crms(8));
  append(s, {0x0E, 7, 0x5A, 1, 2, 3, 4, 5, 6, 0x0E, 7, 0x5A, 6, 5, 4, 3, 2, 1});
  append(s, crms(3));
  write_seed("ccp", "daq_full_odt", s);
  // No anchor, collect timeout (200 ms) after setup, on DTO ID 0x703.
  s = {0x44, 0x00, 0x00, 0x01, 0x02};
  append(s, crms(5));
  append(s, {0x0B, 0x10});
  append(s, crms(3));
  write_seed("ccp", "daq_collect_timeout", s);
  // A command timeout mid-setup, then a second daq_read (op 0x0D).
  s = {0x04, 0x00, 0x00, 0x00, 0x00, 0x09, 0x0B, 0xFF, 0x0D, 0x09, 0x09};
  write_seed("ccp", "daq_command_timeout_retry", s);
  // GET_CCP_VERSION: a positive CRM, then a negative one ([rc][5 bytes]) after a second request.
  s = {0x80, 0x00, 0x00, 0x00, 0x00, 0x09, 0x0C, 0x0A, 0x33, 1, 2, 3, 4, 5, 0x0C, 0x09};
  write_seed("ccp", "command_responses", s);
  // Short and foreign CRMs on 0x701 (dlc 0..3, wrong counter) while a command is in flight.
  s = {0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0xFF, 0x02, 0xFF, 0x00,
       0x03, 0xFF, 0x00, 0x07, 0x04, 0xFF, 0x00, 0x00, 0x2A, 0x09};
  write_seed("ccp", "short_and_foreign_crm", s);
  // ccp_s3_receive_filters_preserve_inflight_and_triggers: extended, RTR and unregistered-ID frames.
  s = {0x80, 0x00, 0x00, 0x00, 0x00};
  append(s, {0x44, 0xFF, 0x00, 0x00, 0x2A, 0x84, 0xFF, 0x00, 0x00, 0x2A, 0x32, 0x00, 0x2A, 0x52, 0x00, 0x2A});
  append(s, {0x09});
  write_seed("ccp", "receive_filters", s);
  // ccp_s3_event_message_on_all_subscribed_ids_fires_on_error: DAQ PIDs on every registered ID, all DLCs.
  s = {0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0xFE, 9, 8, 0x13, 0xFE, 9, 8, 0x23, 0xFE, 9, 8, 0x10, 0x21, 0x00, 0x18};
  append(s, {0, 1, 2, 3, 4, 5, 6, 7});
  write_seed("ccp", "daq_callbacks_all_ids", s);
  // Direct anchor check: a 2-byte anchor at offset 3 of 8-byte frames.
  s = {0x03, 0xAA, 0xBB, 0x00, 0x30, 0x18, 0x00, 0x01, 0x02, 0xAA,
       0xBB, 0x05, 0x06, 0x07, 0x14, 0x00, 0x01, 0x02, 0xAA};
  write_seed("ccp", "anchor_offsets", s);
}

// ------------------------------------------------------------------------------------------
// Portal (fuzz_portal.cpp): [cfg][min][max][form cap][flags][oversize][body...]
// cfg: bits 0-1 control (0 switch, 1 button, 2 select, 3 number), bit 2 enabled, bit 3 busy,
// bit 4 has_min, bit 5 has_max, bit 6 has_value, bit 7 NUL-terminated text mode.
// flags: bit 0 oversized, bit 1 POST, bit 2 has_actions, bit 3 ap_active. Bodies follow
// test_portal_actions.cpp / test_portal_core.cpp.
// ------------------------------------------------------------------------------------------

Bytes portal_case(uint8_t cfg, int8_t lo, int8_t hi, uint8_t cap, uint8_t flags, uint8_t over, const char *body) {
  Bytes s{cfg, static_cast<uint8_t>(lo), static_cast<uint8_t>(hi), cap, flags, over};
  for (const char *p = body; *p != '\0'; p++)
    s.push_back(static_cast<uint8_t>(*p));
  return s;
}

void portal_seeds() {
  write_seed("portal", "switch_json_true", portal_case(0x44, 0, 0, 64, 0, 0, "{\"value\":true}"));
  write_seed("portal", "switch_text_off", portal_case(0x40, 0, 0, 64, 0, 0, "OFF"));
  write_seed("portal", "select_json_option", portal_case(0x06, 0, 0, 64, 0, 0, "{\"value\":\"two\"}"));
  write_seed("portal", "select_json_nested_escape",
             portal_case(0x46, 0, 0, 64, 0, 0, "{\"x\":[1,{\"y\":\"z\"}],\"value\":\"t\\u0077o\",\"n\":null}"));
  write_seed("portal", "number_json_in_range", portal_case(0x37, -8, 40, 64, 0, 0, "{\"value\":2.5}"));
  write_seed("portal", "number_text_exponent", portal_case(0x77, -8, 40, 64, 0, 0, "+1.25e0"));
  write_seed("portal", "number_text_inf", portal_case(0xF7, -8, 40, 64, 0, 0, "-inf"));
  write_seed("portal", "button_empty", portal_case(0x05, 0, 0, 64, 0, 0, " "));
  write_seed("portal", "busy_switch", portal_case(0x4C, 0, 0, 64, 0, 0, "{\"value\":false}"));
  write_seed("portal", "disabled_select", portal_case(0x42, 0, 0, 64, 0, 0, "{\"value\":\"one\"}"));
  write_seed("portal", "oversized_body", portal_case(0x47, 0, 0, 64, 0x01, 10, "{\"value\":1}"));
  write_seed("portal", "form_percent_plus", portal_case(0x46, 0, 0, 64, 0, 0, "a=1&value=t%77o+x&value=y"));
  write_seed("portal", "form_small_cap", portal_case(0x44, 0, 0, 3, 0, 0, "value=on"));
  write_seed("portal", "route_action", portal_case(0x04, 0, 0, 64, 0x06, 0, "/api/v1/actions/node1/key_a?x=1"));
  // Rejected boundaries: an empty node id, and a node id with a '/'.
  write_seed("portal", "route_action_empty_node", portal_case(0x04, 0, 0, 64, 0x06, 0, "/api/v1/actions//key"));
  write_seed("portal", "route_action_nested", portal_case(0x04, 0, 0, 64, 0x06, 0, "/api/v1/actions/a/b/c"));
  write_seed("portal", "route_state_ap", portal_case(0x04, 0, 0, 64, 0x08, 0, "/api/v1/state?t=1"));
  write_seed("portal", "route_redirect_ap", portal_case(0x04, 0, 0, 64, 0x08, 0, "/generate_204"));
  write_seed("portal", "after_max", portal_case(0x04, 0, 0, 64, 0, 0, "4294967295"));
  write_seed("portal", "after_leading_zero", portal_case(0x04, 0, 0, 64, 0, 0, "007"));
}

// ------------------------------------------------------------------------------------------
// Collection HTTP (fuzz_collection.cpp): [cfg][seq u32 LE][text...]
// cfg: bit 0 PREFIX_DONE (else PREFIX_CHUNK), bit 1 prepend the prefix, bits 2-3 ChunkState
// (0 NONE, 1 OPEN, 2 SEALED, 3 CONFIRMED) for the format round trip. Texts follow
// test_collection_policy.cpp / test_sd_diagnostics.cpp and the collector's two Range forms;
// boundary values (count=128, lowercase percent escapes) so off-by-one mutations are one byte away.
// ------------------------------------------------------------------------------------------

Bytes collection_case(uint8_t cfg, uint32_t seq, const char *text) {
  Bytes s{cfg, static_cast<uint8_t>(seq), static_cast<uint8_t>(seq >> 8), static_cast<uint8_t>(seq >> 16),
          static_cast<uint8_t>(seq >> 24)};
  for (const char *p = text; *p != '\0'; p++)
    s.push_back(static_cast<uint8_t>(*p));
  return s;
}

void collection_seeds() {
  write_seed("collection", "range_head", collection_case(0x08, 42, "bytes=0-255"));
  write_seed("collection", "range_resume", collection_case(0x0C, 43, "  bytes=1024- "));
  write_seed("collection", "range_multi", collection_case(0x08, 1, "bytes=0-1,5-6"));
  write_seed("collection", "range_suffix", collection_case(0x08, 1, "bytes=-500"));
  write_seed("collection", "range_end_clamped", collection_case(0x08, 1, "bytes=4294967295-99999999999"));
  write_seed("collection", "range_inverted", collection_case(0x08, 1, "bytes=10-9"));
  write_seed("collection", "chunk_name_log", collection_case(0x08, 42, "L0000042.LOG"));
  write_seed("collection", "chunk_name_upl", collection_case(0x0C, 9999999, "L9999999.UPL"));
  write_seed("collection", "chunk_name_csv", collection_case(0x04, 10000000, "L0000042.CSV"));
  write_seed("collection", "uri_chunk_query", collection_case(0x00, 42, "/sdlog/f/L0000042.LOG?x=1"));
  write_seed("collection", "uri_done_percent", collection_case(0x03, 42, "%4c00000%342.UPL"));
  write_seed("collection", "uri_traversal", collection_case(0x02, 0, "..%2F..%2Fetc"));
  write_seed("collection", "uri_too_long", collection_case(0x02, 0, "L0000042.LOGX"));
  write_seed("collection", "uri_percent_truncated", collection_case(0x02, 0, "L000004%"));
  write_seed("collection", "raw_query", collection_case(0x00, 0, "lba=2048&count=128&_=1"));
  write_seed("collection", "raw_query_duplicate", collection_case(0x00, 0, "lba=1&lba=2"));
  write_seed("collection", "chain_query", collection_case(0x00, 0, "name=L0000042.LOG&from=3&count=20"));
  write_seed("collection", "chain_query_count_high", collection_case(0x00, 0, "name=L0000042.LOG&count=21"));
  write_seed("collection", "format_seq_wraps", collection_case(0x04, 0xFFFFFFFFu, ""));
}

// ------------------------------------------------------------------------------------------
// sdlog (Q3-8): fuzz_sdlog.cpp layout. Raw files are hand-written synthetic log text in the
// spec's line shapes (docs/sd_logger-spec.md: #sdlog / #clock / #utc / #drop / #gap / #close),
// with fictional values; boundary lines sit one byte either side of the scanner limits (the
// 48-byte TornTailScanner head, the 512-byte ClockTailScanner line). Boot sectors are built
// field by field.
// ------------------------------------------------------------------------------------------

Bytes sdlog_raw(uint8_t flags, uint16_t ws_minus_1, const std::string &text) {
  Bytes s{flags, 0x5D, static_cast<uint8_t>(ws_minus_1), static_cast<uint8_t>(ws_minus_1 >> 8)};
  s.insert(s.end(), text.begin(), text.end());
  return s;
}

/// A '#' line of exactly `len` bytes (no terminator) whose stamp field `stamp` ends at its second
/// comma, at offset `comma2`: `#ppp…,<stamp>,qqq…`.
std::string sdlog_padded_meta(size_t len, size_t comma2, const char *stamp) {
  std::string line = "#";
  line.resize(comma2 - std::strlen(stamp) - 1, 'p');
  line += std::string(",") + stamp + ",";
  line.resize(len, 'q');
  return line;
}

/// fuzz_sdlog's take_t: a length byte (0..8), then that many bytes, most significant first.
void sdlog_t(Bytes &s, uint64_t v) {
  uint8_t k = 0;
  while (k < 8 && (v >> (8 * k)) != 0)
    k++;
  s.push_back(k);
  for (uint8_t i = k; i > 0; i--)
    s.push_back(static_cast<uint8_t>(v >> (8 * (i - 1))));
}

void sdlog_le(Bytes &s, uint32_t v, size_t n) {
  for (size_t i = 0; i < n; i++)
    s.push_back(static_cast<uint8_t>(v >> (8 * i)));
}

/// One formatted-mode line: its op byte and its stamp.
void sdlog_op(Bytes &s, uint8_t op, uint64_t t) {
  s.push_back(op);
  sdlog_t(s, t);
}

void put_le(Bytes &b, size_t at, uint32_t v, size_t n) {
  for (size_t i = 0; i < n; i++)
    b[at + i] = static_cast<uint8_t>(v >> (8 * i));
}

Bytes sdlog_bpb(uint8_t flags, uint8_t error_size, uint32_t volume_lba, uint16_t bps, uint8_t spc, uint16_t reserved,
                uint8_t fats, uint16_t root_entries, uint32_t fat_sectors, uint32_t root_cluster, bool signature) {
  Bytes s{static_cast<uint8_t>(0x03 | flags), error_size};
  Bytes v(4);
  put_le(v, 0, volume_lba, 4);
  append(s, v);
  Bytes boot(512, 0);
  boot[0] = 0xEB;
  boot[1] = 0x58;
  boot[2] = 0x90;
  put_le(boot, 11, bps, 2);
  boot[13] = spc;
  put_le(boot, 14, reserved, 2);
  boot[16] = fats;
  put_le(boot, 17, root_entries, 2);
  put_le(boot, 36, fat_sectors, 4);
  put_le(boot, 44, root_cluster, 4);
  if (signature) {
    boot[510] = 0x55;
    boot[511] = 0xAA;
  }
  append(s, boot);
  return s;
}

void sdlog_seeds() {
  const std::string head = "#sdlog,3,7,@1F4,2026.12.0\n#clock,@3E8,17E0B5C4D2A1F000,utc,sync\n";
  write_seed("sdlog", "raw_closed", sdlog_raw(0x00, 0, head + "3E8,R,0,123,8,0102030405060708\n#close,@7D0,clean\n"));
  write_seed(
      "sdlog", "raw_torn_nul_tail",
      sdlog_raw(0x00, 0, head + "#drop,@5DC,frames:can0,3,9\n10,R,0,123,8,01020304\n12,R,0,12" + std::string(6, '\0')));
  write_seed("sdlog", "raw_mid_file",
             sdlog_raw(0x0C, 999, "al line\n#gap,@20,1,4096,5,5\n#rotate,@30,L0000008.LOG\n1,t"));
  write_seed("sdlog", "raw_mid_one_newline", sdlog_raw(0x0C, 4095, "only the partial first line\n#close,@40,cle"));
  write_seed("sdlog", "raw_mid_no_newline", sdlog_raw(0x1C, 0xFFFF, "no line boundary at all"));
  write_seed("sdlog", "raw_head_boundary",
             sdlog_raw(0x00, 0,
                       sdlog_padded_meta(49, 47, "@ABCDEF012") + "\n" + sdlog_padded_meta(49, 48, "@FFFFFFFFFF") +
                           "\n" + sdlog_padded_meta(48, 40, "@123") + "\n"));
  write_seed("sdlog", "raw_clock_lines",
             sdlog_raw(0x00, 0,
                       "#clock,@1,2,est,card,42\n#clock,@0001,02,drift,sleep\n#clock,@A,B,drift,sleep,3600\n"
                       "#clock,@1,2,utc,card,3\n#clock,@1,2,est,build\n#clock,@a,2,utc,sync\n"
                       "#clock,@1,2,est,card\n#utc,1F,2E\n#utc,@1,2\n#clock,@FFFFFFFFFFFFFFFF,0,utc,warm\n"
                       "#drop,@,frames,1,1\n#gap,@10000000000000000,1,1,1,1\n"));
  std::string max_line = sdlog_padded_meta(512, 20, "@FF");
  std::string over_line = sdlog_padded_meta(513, 20, "@FFF");
  write_seed("sdlog", "raw_line_limit", sdlog_raw(0x00, 0, "#utc,10,20\n" + max_line + "\n" + over_line + "\n"));
  write_seed("sdlog", "raw_header_restarts",
             sdlog_raw(0x00, 0, head + "#close,@50,rotate\n#sdlog,3,8,@5,2026.12.0\n#drop,@6,frames,1,1\n"));
  // Formatted: 9 lines, one of each op (header, utc, clock, text, drop, gap, rotate, close,
  // origin), then a torn record tail; then 3 lines with a `#close` forced last.
  Bytes f{0x02, 0x11, 9};
  sdlog_op(f, 0, 0x1F4), sdlog_le(f, 7, 2), f.push_back(0);                                          // #sdlog, seq 7
  sdlog_op(f, 1, 0x3E8), sdlog_t(f, 0x17E0B5C4D2A1F000ull);                                          // #utc
  sdlog_op(f, 2, 0x3E9), f.push_back(4), sdlog_t(f, 0x17E0B5C4D2A1F3E9ull), sdlog_le(f, 42, 4);      // card
  sdlog_op(f, 3, 0x3EA), append(f, {5, 'h', 'i', '\n', '!', ','}), f.push_back(3);                   // text
  sdlog_op(f, 4, 0x400), f.push_back(1), sdlog_le(f, 3, 2), sdlog_le(f, 9, 4);                       // #drop
  sdlog_op(f, 5, 0x500), sdlog_le(f, 1, 2), sdlog_t(f, 4096), sdlog_le(f, 6, 4), sdlog_le(f, 6, 4);  // #gap
  sdlog_op(f, 6, 0x600), sdlog_le(f, 8, 4);                                                          // #rotate
  sdlog_op(f, 7, 0x700), f.push_back(1);                                                             // #close
  sdlog_op(f, 8, 0x800);                                                                             // #origin
  append(f, {'1', 'F', ',', 'R', ',', '0', '\n', '2'});
  write_seed("sdlog", "fmt_every_op", f);
  f = Bytes{0x02, 0x22, 0x20 | 3};
  sdlog_op(f, 1, 0x10), sdlog_t(f, 0x20);                                        // #utc
  sdlog_op(f, 2, 0x30), f.push_back(3), sdlog_t(f, 0x40), sdlog_le(f, 3600, 4);  // sleep
  sdlog_op(f, 4, 0x50), f.push_back(0), sdlog_le(f, 1, 2), sdlog_le(f, 1, 4);    // #drop
  sdlog_t(f, 0x60), f.push_back(3);                                              // the forced #close: no op byte
  write_seed("sdlog", "fmt_close_last", f);
  write_seed("sdlog", "fmt_tail_only", Bytes{0x02, 0x33, 0x00, '1', '2', ',', 'R', 0x00, 0x00});
  // Boot sectors: a FAT32/512 volume, root cluster 1 (one below the bound), 4 KiB sectors, a FAT that wraps the 32-bit
  // LBA, a missing signature with no error room, a root directory entry count (FAT16). bpb_lba_wraps is accepted by
  // production with fat_lba / data_lba wrapped modulo 2^32: current behaviour, accepted as such until #210 decides it.
  write_seed("sdlog", "bpb_fat32", sdlog_bpb(0x00, 64, 2048, 512, 8, 32, 2, 0, 1000, 2, true));
  write_seed("sdlog", "bpb_root_cluster_1", sdlog_bpb(0x00, 96, 0, 512, 64, 1, 1, 0, 1, 1, true));
  write_seed("sdlog", "bpb_4k_sectors", sdlog_bpb(0x00, 40, 8192, 4096, 1, 32, 2, 0, 100, 2, true));
  write_seed("sdlog", "bpb_lba_wraps", sdlog_bpb(0x00, 1, 0xFFFFFF00u, 512, 128, 0xFFFF, 255, 0, 0xFFFFFFFFu, 2, true));
  write_seed("sdlog", "bpb_no_signature", sdlog_bpb(0x00, 0, 63, 512, 8, 32, 2, 0, 1000, 2, false));
  write_seed("sdlog", "bpb_fat16", sdlog_bpb(0x04, 12, 63, 512, 3, 1, 2, 512, 200, 2, false));
}

}  // namespace

int main(int argc, char **argv) {
  if (argc != 2) {
    std::fprintf(stderr, "usage: %s <corpus-root>\n", argv[0]);
    return 2;
  }
  g_root = argv[1];
  lin_seeds();
  isotp_seeds();
  uds_response_seeds();
  uds_catalog_seeds();
  ccp_seeds();
  portal_seeds();
  collection_seeds();
  sdlog_seeds();
  std::printf("wrote %d seeds under %s\n", g_written, g_root.c_str());
  return 0;
}

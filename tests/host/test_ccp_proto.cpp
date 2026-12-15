// CCP CRO/DTO protocol cases, including firmware-verified Intel address order and read chunk planning.
#include "../../components/ccp/ccp_proto.h"
#include "harness.h"

#include <cstdint>

using namespace esphome::ccp;

TEST(ccp_proto_connect_and_set_mta_are_little_endian) {
  const Cro connect_frame = connect(0x12, 0x1234, ByteOrder::LITTLE);
  const uint8_t expected_connect[] = {CONNECT, 0x12, 0x34, 0x12, 0, 0, 0, 0};
  CHECK_BYTES(connect_frame.data, expected_connect, CCP_FRAME_LEN);
  const Cro mta = set_mta(0x13, 0, 0, 0x10203040, ByteOrder::LITTLE);
  const uint8_t expected_mta[] = {SET_MTA, 0x13, 0, 0, 0x40, 0x30, 0x20, 0x10};
  CHECK_BYTES(mta.data, expected_mta, CCP_FRAME_LEN);
}

TEST(ccp_proto_transfer_encoders) {
  const Cro up = upload(2, 5);
  CHECK_EQ(up.data[0], UPLOAD);
  CHECK_EQ(up.data[1], 2);
  CHECK_EQ(up.data[2], 5);
  const Cro short_read = short_up(3, 2, 1, 0x10203040, ByteOrder::LITTLE);
  const uint8_t expected_short[] = {SHORT_UP, 3, 2, 1, 0x40, 0x30, 0x20, 0x10};
  CHECK_BYTES(short_read.data, expected_short, CCP_FRAME_LEN);
  const uint8_t write[] = {1, 2, 3, 4, 5};
  const Cro down = dnload(4, write, 5);
  const uint8_t expected_down[] = {DNLOAD, 4, 5, 1, 2, 3, 4, 5};
  CHECK_BYTES(down.data, expected_down, CCP_FRAME_LEN);
}

TEST(ccp_proto_start_stop_prescaler_uses_requested_byte_order) {
  const Cro little = start_stop(0x20, 1, 0, 0, 0, 10, ByteOrder::LITTLE);
  const uint8_t expected_little[] = {START_STOP, 0x20, 1, 0, 0, 0, 0x0A, 0x00};
  CHECK_BYTES(little.data, expected_little, CCP_FRAME_LEN);
  const Cro big = start_stop(0x21, 1, 0, 0, 0, 10, ByteOrder::BIG);
  const uint8_t expected_big[] = {START_STOP, 0x21, 1, 0, 0, 0, 0x00, 0x0A};
  CHECK_BYTES(big.data, expected_big, CCP_FRAME_LEN);
}

TEST(ccp_proto_decodes_response_matches_counter_and_routes_daq) {
  const uint8_t response[] = {0xFF, 0x00, 0x42, 1, 2, 3, 4, 5};
  const Dto dto = decode_dto(response, sizeof(response));
  CHECK_EQ(dto.kind, DtoKind::DTO_KIND_RESPONSE);
  CHECK_EQ(dto.return_code, 0);
  CHECK_EQ(dto.ctr, 0x42);
  CHECK_EQ(dto.data_len, 5);
  CHECK_BYTES(dto.data, response + 3, 5);
  CHECK(matches_response(dto, 0x42));
  CHECK(!matches_response(dto, 0x43));
  const uint8_t daq[] = {0x01, 9, 8, 7};
  const Dto sample = decode_dto(daq, sizeof(daq));
  CHECK_EQ(sample.kind, DtoKind::DTO_KIND_DAQ);
  CHECK_EQ(sample.pid, 1);
  CHECK_EQ(sample.data_len, 3);
  CHECK_BYTES(sample.data, daq + 1, 3);
  const uint8_t runt[] = {0xFF, 0x00};
  CHECK_EQ(decode_dto(runt, sizeof(runt)).kind, DtoKind::DTO_KIND_INVALID);
}

TEST(ccp_proto_return_codes_and_write_classification) {
  CHECK(std::string(return_code_name(0x00)) == "acknowledge");
  CHECK(std::string(return_code_name(0x33)) == "access denied");
  CHECK(is_write_command(DNLOAD));
  CHECK(is_write_command(PROGRAM_6));
  CHECK(is_write_command(SELECT_CAL_PAGE));
  CHECK(is_write_command(SET_S_STATUS));
  CHECK(!is_write_command(UPLOAD));
  CHECK(!is_write_command(SHORT_UP));
  CHECK(!is_write_command(GET_S_STATUS));
  CHECK(!is_write_command(GET_ACTIVE_CAL_PAGE));
  CHECK(!is_write_command(START_STOP));
  CHECK(!is_write_command(START_STOP_ALL));
}

TEST(ccp_proto_daq_layout_totals_fit_and_offsets) {
  const DaqField fields[] = {{4, 0, 0x10203050}, {1, 0, 0x10203060}, {2, 0, 0x10203070}};
  CHECK_EQ(CCP_ODT_PAYLOAD, 7);
  CHECK_EQ(daq_total_size(fields, 3), 7);
  CHECK(daq_fits_one_odt(fields, 3));
  CHECK_EQ(daq_field_offset(fields, 3, 0), 1);
  CHECK_EQ(daq_field_offset(fields, 3, 1), 5);
  CHECK_EQ(daq_field_offset(fields, 3, 2), 6);

  const DaqField no_anchor[] = {{1, 0, 0x10203060}, {2, 0, 0x10203070}};
  CHECK_EQ(daq_total_size(no_anchor, 2), 3);
  CHECK_EQ(daq_field_offset(no_anchor, 2, 0), 1);
  CHECK_EQ(daq_field_offset(no_anchor, 2, 1), 2);

  const DaqField too_large[] = {{4, 0, 1}, {4, 0, 2}};
  CHECK_EQ(daq_total_size(too_large, 2), 8);
  CHECK(!daq_fits_one_odt(too_large, 2));
}

TEST(ccp_proto_daq_anchor_comparison) {
  const uint8_t frame[] = {0x00, 0x01, 0xAD, 0x04, 0x02, 0xAA, 0x55, 0x66};
  const uint8_t expect[] = {0x01, 0xAD, 0x04, 0x02};
  const uint8_t wrong[] = {0x01, 0xAD, 0x04, 0x03};
  CHECK(daq_anchor_matches(frame, sizeof(frame), 1, expect, sizeof(expect)));
  CHECK(!daq_anchor_matches(frame, sizeof(frame), 1, wrong, sizeof(wrong)));
  CHECK(!daq_anchor_matches(frame, 4, 1, expect, sizeof(expect)));
}

TEST(ccp_proto_read_memory_chunks_twelve_bytes_as_five_five_two) {
  uint16_t remaining = 12;
  const uint8_t expected[] = {5, 5, 2};
  for (uint8_t n : expected) {
    CHECK_EQ(read_chunk(remaining), n);
    remaining -= n;
  }
  CHECK_EQ(remaining, 0);
}

TEST(ccp_port_down_code_is_distinct) {
  static_assert(CCP_SHORT_UPLOAD == 0xFB);
  static_assert(CCP_PORT_DOWN == 0xFC);
  static_assert(CCP_PORT_DOWN != CCP_TIMEOUT && CCP_PORT_DOWN != CCP_SEND_REFUSED && CCP_PORT_DOWN != 0xFF);
}

// Mutation: alter any parameter offset, zero padding, or byte order in an encoder.
TEST(ccp_s3_encoder_layouts_both_byte_orders) {
  const auto check = [](const Cro &frame, const uint8_t *expected) { CHECK_BYTES(frame.data, expected, 8); };
  for (ByteOrder order : {ByteOrder::LITTLE, ByteOrder::BIG}) {
    const bool little = order == ByteOrder::LITTLE;
    const uint8_t address[]{static_cast<uint8_t>(little ? 0x40 : 0x10), static_cast<uint8_t>(little ? 0x30 : 0x20),
                            static_cast<uint8_t>(little ? 0x20 : 0x30), static_cast<uint8_t>(little ? 0x10 : 0x40)};
    const uint8_t lo = little ? 0x34 : 0x12, hi = little ? 0x12 : 0x34;
    const uint8_t station[]{0x01, 0x42, lo, hi, 0, 0, 0, 0};
    check(connect(0x42, 0x1234, order), station);
    for (bool end : {false, true}) {
      const uint8_t expected[]{0x07, 0x42, static_cast<uint8_t>(end), 0, lo, hi, 0, 0};
      check(disconnect(0x42, end, 0x1234, order), expected);
    }
    const uint8_t mta[]{0x02, 0x42, 1, 2, address[0], address[1], address[2], address[3]};
    check(set_mta(0x42, 1, 2, 0x10203040, order), mta);
    const uint8_t short_read[]{0x0F, 0x42, 5, 2, address[0], address[1], address[2], address[3]};
    check(short_up(0x42, 5, 2, 0x10203040, order), short_read);
    const uint8_t daq[]{0x14, 0x42, 3, 0, address[0], address[1], address[2], address[3]};
    check(get_daq_size(0x42, 3, 0x10203040, order), daq);
    const uint8_t ptr[]{0x15, 0x42, 3, 4, 5, 0, 0, 0};
    check(set_daq_ptr(0x42, 3, 4, 5), ptr);
    const uint8_t field[]{0x16, 0x42, 4, 2, address[0], address[1], address[2], address[3]};
    check(write_daq(0x42, 4, 2, 0x10203040, order), field);
    const uint8_t start[]{0x06, 0x42, 1, 2, 3, 4, lo, hi};
    check(start_stop(0x42, 1, 2, 3, 4, 0x1234, order), start);
    const uint8_t all[]{0x08, 0x42, 1, 0, 0, 0, 0, 0};
    check(start_stop_all(0x42, 1), all);
    const uint8_t status[]{0x0C, 0x42, 0x82, 0, 0, 0, 0, 0};
    check(set_s_status(0x42, 0x82), status);
    const uint8_t bytes[]{9, 8, 7, 6, 5, 4};
    const uint8_t six[]{0x23, 0x42, 9, 8, 7, 6, 5, 4};
    check(dnload6(0x42, bytes), six);
    const uint8_t down[]{0x03, 0x42, 2, 9, 8, 0, 0, 0};
    check(dnload(0x42, bytes, 2), down);
    const uint8_t up[]{0x04, 0x42, 5, 0, 0, 0, 0, 0};
    check(upload(0x42, 5), up);
  }
}

// D5 (fixed in #217): decode FE separately; a missing event error code is invalid.
TEST(ccp_s3_empty_dto_invalid_and_event_pid_decodes_event) {
  const uint8_t data[]{0xFE, 9, 8};
  CHECK_EQ(decode_dto(data, 0).kind, DtoKind::DTO_KIND_INVALID);
  CHECK_EQ(decode_dto(nullptr, 0).kind, DtoKind::DTO_KIND_INVALID);
  const Dto dto = decode_dto(data, 3);
  CHECK_EQ(dto.kind, DtoKind::DTO_KIND_EVENT);
  CHECK_EQ(decode_dto(data, 1).kind, DtoKind::DTO_KIND_INVALID);
  CHECK_EQ(dto.pid, 0xFE);
  CHECK_EQ(dto.data_len, 2);
  CHECK_BYTES(dto.data, data + 1, 2);
  static_assert(CCP_PORT_DOWN != CCP_TIMEOUT && CCP_PORT_DOWN != CCP_SEND_REFUSED);
  static_assert(CCP_TIMEOUT != CCP_SEND_REFUSED && CCP_TIMEOUT != CCP_RESPONSE_MARKER);
  static_assert(CCP_SEND_REFUSED != CCP_RESPONSE_MARKER);
}

// Mutation: copy size 6 in dnload, overrunning the CRO under ASan.
TEST(ccp_s3_oversize_dnload_codec_copies_no_data) {
  const uint8_t data[]{1, 2, 3, 4, 5, 6};
  const uint8_t expected[]{0x03, 0x42, 6, 0, 0, 0, 0, 0};
  const Cro frame = dnload(0x42, data, 6);
  CHECK_BYTES(frame.data, expected, 8);
}

TEST(ccp_daq_invalid_offsets_and_size_byte_order) {
  const DaqField field{1, 2, 0x1000};
  CHECK_EQ(daq_total_size(nullptr, 1), 0);
  CHECK_EQ(daq_field_offset(nullptr, 1, 0), 0);
  CHECK_EQ(daq_field_offset(&field, 1, 1), 0);
  const uint8_t size[]{0x12, 0x34, 0x56, 0x78};
  CHECK_EQ(get_u32(size, ByteOrder::BIG), 0x12345678u);
  CHECK_EQ(get_u32(size, ByteOrder::LITTLE), 0x78563412u);
  const auto cro = sized_u32(BUILD_CHKSUM, 3, 0x12345678, ByteOrder::BIG);
  CHECK_BYTES(cro.data + 2, size, sizeof(size));
}

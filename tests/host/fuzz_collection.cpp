// Q3-7 fuzz target: the collection server's HTTP-facing parsers, on the same fuzzed text:
//   - parse_range, decode_chunk_name and hex_value: anonymous-namespace helpers of
//     components/sd_logger/collection_server.cpp, extracted verbatim (with the PREFIX_CHUNK /
//     PREFIX_DONE URI prefixes) by extract_sd_logger_runtime.py into
//     $(BUILD)/sd_logger_collection_http.inc;
//   - parse_chunk_name / format_chunk_name (collection_policy.h);
//   - parse_raw_sector_query and parse_chain_page_query (sd_diagnostics.h).
//
// Input layout:
//   byte 0   bit 0 decode_chunk_name prefix PREFIX_DONE (else PREFIX_CHUNK); bit 1 prepend that
//            prefix to the text; bits 2-3 ChunkState for the format round trip
//   byte 1-4 seq for the format round trip (LE)
//   rest     the text (NUL-terminated copy): Range header, URI, chunk name and query at once
//
// Invariants (abort on violation):
//   - parse_range: equals a reference parse of ` *bytes=<digits>-<digits>? *` (start <=
//     UINT32_MAX, end clamped to UINT32_MAX); ok => !has_end || end >= start; rejection leaves
//     all three out-params untouched. The reference mirrors production's rules line by line
//     (leading spaces, the clamp), so it is not independent: it catches memory errors and
//     regressions, not a misreading of the Range format that both share;
//   - parse_chunk_name ok <=> the text is L + 7 digits + .LOG/.UPL, and then format_chunk_name
//     reproduces it byte for byte; rejection leaves seq/state untouched; format_chunk_name of any
//     (seq, state) parses back to seq % 10^7 and the state its extension names (NONE: empty);
//   - decode_chunk_name equals an independent percent-decode + 8.3 check; ok => the URI starts
//     with the prefix, out is that 12-character name and parse_chunk_name accepts it with the
//     same seq; rejection leaves seq untouched; never writes
//     past its SD_LOG_NAME_LEN buffer (ASan, exact buffer);
//   - parse_raw_sector_query / parse_chain_page_query: rejection leaves *out untouched; ok =>
//     1 <= count <= the page maximum, the query holds the key, and the chain name buffer is
//     NUL-terminated at its last byte. Its 8.3 shape is not checked: production leaves that to
//     the caller (sd_diagnostics.h), and the parsed values are not compared with the query.

#include "fuzz_common.h"
#include "collection_policy.h"
#include "sd_diagnostics.h"

#include <cstring>
#include <string>

namespace esphome::sd_logger {
namespace {
#include "sd_logger_collection_http.inc"
}  // namespace
}  // namespace esphome::sd_logger

using namespace esphome::sd_logger;

namespace {

FUZZ_COUNTER(coll_range_ok);
FUZZ_COUNTER(coll_range_rejected);
FUZZ_COUNTER(coll_name_ok);
FUZZ_COUNTER(coll_name_rejected);
FUZZ_COUNTER(coll_uri_ok);
FUZZ_COUNTER(coll_uri_rejected);
FUZZ_COUNTER(coll_raw_query_ok);
FUZZ_COUNTER(coll_chain_query_ok);
FUZZ_COUNTER(coll_query_rejected);

bool digit(char c) { return c >= '0' && c <= '9'; }

void check_range(const char *text) {
  uint32_t start = 0xA5A5A5A5, end = 0x5A5A5A5A;
  bool has_end = true;
  const bool ok = parse_range(text, &start, &end, &has_end);
  // Reference.
  const char *p = text;
  while (*p == ' ')
    p++;
  bool want = std::strncmp(p, "bytes=", 6) == 0;
  uint64_t rs = 0, re = 0;
  bool rhas = false;
  if (want) {
    p += 6;
    want = digit(*p);
    for (; want && digit(*p); p++) {
      rs = rs * 10 + static_cast<uint64_t>(*p - '0');
      want = rs <= 0xFFFFFFFFull;
    }
  }
  if (want) {
    want = *p == '-';
    p++;
  }
  if (want) {
    for (; digit(*p); p++) {
      rhas = true;
      re = re * 10 + static_cast<uint64_t>(*p - '0');
      if (re > 0xFFFFFFFFull)
        re = 0xFFFFFFFFull;
    }
    while (*p == ' ')
      p++;
    want = *p == '\0' && (!rhas || re >= rs);
  }
  FUZZ_CHECK(ok == want);
  if (!ok) {
    FUZZ_HIT(coll_range_rejected);
    FUZZ_CHECK(start == 0xA5A5A5A5 && end == 0x5A5A5A5A && has_end);
    return;
  }
  FUZZ_HIT(coll_range_ok);
  FUZZ_CHECK(start == rs && has_end == rhas && (!has_end || (end == re && end >= start)));
}

bool reference_chunk_name(const char *text) {
  if (text[0] != 'L')
    return false;
  for (int i = 1; i <= 7; i++)
    if (!digit(text[i]))
      return false;
  return std::strcmp(text + 8, ".LOG") == 0 || std::strcmp(text + 8, ".UPL") == 0;
}

void check_chunk_name(const char *text) {
  uint32_t seq = 0xDEADBEEF;
  ChunkState state = ChunkState::CHUNK_STATE_OPEN;
  const bool ok = parse_chunk_name(text, &seq, &state);
  FUZZ_CHECK(ok == reference_chunk_name(text));
  if (!ok) {
    FUZZ_HIT(coll_name_rejected);
    FUZZ_CHECK(seq == 0xDEADBEEF && state == ChunkState::CHUNK_STATE_OPEN);
    return;
  }
  FUZZ_HIT(coll_name_ok);
  FUZZ_CHECK(seq < 10000000u &&
             (state == ChunkState::CHUNK_STATE_SEALED || state == ChunkState::CHUNK_STATE_CONFIRMED));
  auto name = fuzz::exact_buffer(SD_LOG_NAME_LEN);
  format_chunk_name(reinterpret_cast<char *>(name.get()), seq, state);
  FUZZ_CHECK(std::strcmp(reinterpret_cast<char *>(name.get()), text) == 0);
}

void check_format(uint32_t seq, ChunkState state) {
  auto name = fuzz::exact_buffer(SD_LOG_NAME_LEN);
  char *out = reinterpret_cast<char *>(name.get());
  format_chunk_name(out, seq, state);
  uint32_t back = 0;
  ChunkState back_state = ChunkState::CHUNK_STATE_NONE;
  const bool ok = parse_chunk_name(out, &back, &back_state);
  if (state == ChunkState::CHUNK_STATE_NONE) {
    FUZZ_CHECK(out[0] == '\0' && !ok);
    return;
  }
  FUZZ_CHECK(ok && back == seq % 10000000u);
  FUZZ_CHECK(back_state == (state == ChunkState::CHUNK_STATE_CONFIRMED ? ChunkState::CHUNK_STATE_CONFIRMED
                                                                       : ChunkState::CHUNK_STATE_SEALED));
}

/// Reference for decode_chunk_name: percent-decode up to '?'/'#', then the 8.3 chunk-name rule.
bool reference_uri(const char *uri, const char *prefix, std::string *name) {
  const size_t plen = std::strlen(prefix);
  if (std::strncmp(uri, prefix, plen) != 0)
    return false;
  name->clear();
  for (const char *p = uri + plen; *p != '\0' && *p != '?' && *p != '#'; p++) {
    char c = *p;
    if (c == '%') {
      int v[2];
      for (int i = 0; i < 2; i++) {
        const char h = p[1 + i];
        v[i] = digit(h) ? h - '0' : (h >= 'a' && h <= 'f') ? h - 'a' + 10 : (h >= 'A' && h <= 'F') ? h - 'A' + 10 : -1;
        if (v[i] < 0)
          return false;
      }
      c = static_cast<char>(v[0] << 4 | v[1]);
      p += 2;
    }
    name->push_back(c);
    if (name->size() >= SD_LOG_NAME_LEN)
      return false;
  }
  return name->size() == SD_LOG_NAME_LEN - 1 && std::strlen(name->c_str()) == name->size() &&
         reference_chunk_name(name->c_str());
}

void check_uri(const char *uri, const char *prefix) {
  auto out = fuzz::exact_buffer(SD_LOG_NAME_LEN);
  char *name = reinterpret_cast<char *>(out.get());
  uint32_t seq = 0xDEADBEEF;
  const bool ok = decode_chunk_name(uri, prefix, name, &seq);
  std::string want;
  FUZZ_CHECK(ok == reference_uri(uri, prefix, &want));
  if (!ok) {
    FUZZ_HIT(coll_uri_rejected);
    FUZZ_CHECK(seq == 0xDEADBEEF);
    return;
  }
  FUZZ_HIT(coll_uri_ok);
  FUZZ_CHECK(std::strncmp(uri, prefix, std::strlen(prefix)) == 0);
  FUZZ_CHECK(std::memchr(name, '\0', SD_LOG_NAME_LEN) == name + SD_LOG_NAME_LEN - 1 && want == name);
  uint32_t again = 0;
  FUZZ_CHECK(parse_chunk_name(name, &again, nullptr) && again == seq);
}

void check_queries(const char *query) {
  RawSectorRequest raw{0xDEADBEEF, 0xFEEDFACE};
  const bool raw_ok = parse_raw_sector_query(query, &raw);
  if (raw_ok) {
    FUZZ_HIT(coll_raw_query_ok);
    FUZZ_CHECK(raw.count >= 1 && raw.count <= SD_RAW_READ_MAX_SECTORS);
    FUZZ_CHECK(std::strstr(query, "lba=") != nullptr);
  } else {
    FUZZ_CHECK(raw.lba == 0xDEADBEEF && raw.count == 0xFEEDFACE);
  }
  ChainPageRequest chain;
  std::memset(chain.name, 'x', sizeof(chain.name));
  chain.from = 0xDEADBEEF;
  chain.count = 0xFEEDFACE;
  const bool chain_ok = parse_chain_page_query(query, &chain);
  if (chain_ok) {
    FUZZ_HIT(coll_chain_query_ok);
    FUZZ_CHECK(chain.count >= 1 && chain.count <= SD_CHAIN_PAGE_MAX_LINKS);
    FUZZ_CHECK(chain.name[sizeof(chain.name) - 1] == '\0' && std::strstr(query, "name=") != nullptr);
  } else {
    for (char c : chain.name)
      FUZZ_CHECK(c == 'x');
    FUZZ_CHECK(chain.from == 0xDEADBEEF && chain.count == 0xFEEDFACE);
  }
  if (!raw_ok && !chain_ok)
    FUZZ_HIT(coll_query_rejected);
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  fuzz::Reader in(data, size);
  const uint8_t cfg = in.u8();
  // Two statements: the evaluation order of two reads in one expression is unspecified, which
  // would make the byte-to-value mapping compiler-dependent.
  const uint32_t seq_lo = in.u16();
  const uint32_t seq = seq_lo | static_cast<uint32_t>(in.u16()) << 16;
  size_t len = 0;
  const uint8_t *rest = in.take(in.remaining(), &len);
  const char *prefix = (cfg & 0x01) ? PREFIX_DONE : PREFIX_CHUNK;

  // NUL-terminated exact copy: production sees C strings (req->uri, header and query buffers).
  auto text = fuzz::exact_buffer(len + 1);
  if (len != 0)
    std::memcpy(text.get(), rest, len);
  text[len] = '\0';
  const char *ctext = reinterpret_cast<const char *>(text.get());

  check_range(ctext);
  check_chunk_name(ctext);
  check_format(seq, static_cast<ChunkState>((cfg >> 2) & 0x03));
  check_queries(ctext);
  if (cfg & 0x02) {
    const size_t plen = std::strlen(prefix);
    auto uri = fuzz::exact_buffer(plen + len + 1);
    std::memcpy(uri.get(), prefix, plen);
    std::memcpy(uri.get() + plen, text.get(), len + 1);
    check_uri(reinterpret_cast<const char *>(uri.get()), prefix);
  } else {
    check_uri(ctext, prefix);
  }
  return 0;
}

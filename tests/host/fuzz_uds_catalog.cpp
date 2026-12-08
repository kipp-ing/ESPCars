// Q3-4 fuzz target: the UDS catalog reader, Catalog::open (components/uds/uds_catalog.h), and
// everything a component does with an opened catalog: every accessor, request_bytes /
// build_request, the scale rows via decode_numeric, and the name index via find().
//
// Deterministic counterpart: test_uds_catalog.cpp's truncation case (every prefix of a valid
// blob must be refused). This target covers the contents instead of the length.
//
// Input layout:
//   byte 0   mode: bit 0 recompute the CRC first (udstest::fix_crc), so mutations get past the
//            checksum and reach the record-level checks — without it only the header checks
//            and the CRC itself are exercised; bit 1 map 16 bytes of 0xFF slack after the blob
//            (the partition is usually larger than the catalog).
//   rest     the blob. Seeds: test_uds_catalog.cpp's make_mini_blob() and the Python
//            compiler's tests/uds/fixtures/mini*.dcat.
//
// Invariants (abort on violation):
//   - open() ok => a full walk stays inside the mapping (ASan) and inside its pools: every
//     string resolves to "" or into the string pool and terminates there, every request
//     pointer lies wholly inside the request-byte pool; accessors succeed for i < count and
//     refuse i == count;
//   - deterministic: a second Catalog over a second copy opens identically and walks to the
//     same digest;
//   - find() hit => the index really holds an entry whose name strcmp-equals the query and
//     whose target is that kind and index, the index is in range, and a scoped lookup stays
//     inside its scope.

#include "fuzz_common.h"
#include "uds_blob_builder.h"
#include "uds_catalog.h"
#include "uds_decode.h"
#include "uds_proto.h"

#include <cstring>
#include <vector>

using namespace esphome::uds;

namespace {

FUZZ_COUNTER(catalog_open_attempts);
FUZZ_COUNTER(catalog_opened);
FUZZ_COUNTER(catalog_request_built);
FUZZ_COUNTER(catalog_name_hit);
FUZZ_COUNTER(catalog_scale_row_used);

struct Digest {
  uint64_t h = 1469598103934665603ULL;
  void add(const void *p, size_t n) {
    const auto *b = static_cast<const uint8_t *>(p);
    for (size_t i = 0; i < n; i++) {
      h ^= b[i];
      h *= 1099511628211ULL;
    }
  }
  template<typename T> void num(T v) { this->add(&v, sizeof(v)); }
  void str(const char *s) { this->add(s, std::strlen(s) + 1); }
};

struct Mapping {
  const uint8_t *base;
  uint32_t strings_off, strings_len, req_off, req_len, index_off;
};

uintptr_t addr(const void *p) { return reinterpret_cast<uintptr_t>(p); }

/// A string from the catalog: the empty literal for an out-of-pool ref, otherwise inside the
/// string pool and NUL-terminated before its end.
void check_string(const Mapping &m, const char *s, Digest *d) {
  FUZZ_CHECK(s != nullptr);
  const uintptr_t lo = addr(m.base + m.strings_off);
  const uintptr_t hi = lo + m.strings_len;
  if (addr(s) >= lo && addr(s) < hi) {
    FUZZ_CHECK(addr(s) + std::strlen(s) < hi);
  } else {
    FUZZ_CHECK(*s == '\0');
  }
  d->str(s);
}

/// Every index entry whose name equals `name` and whose target is (kind, idx): the hit's proof.
bool index_holds(const Catalog &cat, const Mapping &m, const char *name, NameKind kind, uint32_t idx) {
  for (uint32_t i = 0; i < cat.index_count(); i++) {
    const uint8_t *e = m.base + m.index_off + static_cast<size_t>(i) * INDEX_RECORD_SIZE;
    const uint32_t target = load_u32(e + 8);
    if (static_cast<uint8_t>(target >> 28) == static_cast<uint8_t>(kind) && (target & 0x0FFFFFFF) == idx &&
        std::strcmp(cat.string(load_u32(e + 4)), name) == 0)
      return true;
  }
  return false;
}

uint32_t kind_count(const Catalog &cat, NameKind kind) {
  switch (kind) {
    case NameKind::NAME_KIND_ECU:
      return cat.ecu_count();
    case NameKind::NAME_KIND_GROUP:
      return cat.group_count();
    case NameKind::NAME_KIND_FIELD:
      return cat.field_count();
  }
  return 0;
}

void check_lookup(const Catalog &cat, const Mapping &m, const char *name, NameKind kind, Digest *d) {
  uint32_t idx = 0xFFFFFFFF;
  const bool hit = cat.find(name, kind, &idx);
  d->num(hit);
  if (!hit)
    return;
  FUZZ_HIT(catalog_name_hit);
  d->num(idx);
  FUZZ_CHECK(idx < kind_count(cat, kind));
  FUZZ_CHECK(index_holds(cat, m, name, kind, idx));
  // A scope that excludes the hit must not return it; a scope of exactly the hit must find it
  // or another entry of the same name inside the scope.
  uint32_t scoped = 0xFFFFFFFF;
  if (cat.find(name, kind, &scoped, idx, 1))
    FUZZ_CHECK(scoped == idx);
  else
    FUZZ_CHECK(!"a scope of exactly the hit lost it");
  if (cat.find(name, kind, &scoped, idx + 1, 0xFFFFFFFF - idx - 1))
    FUZZ_CHECK(scoped > idx && index_holds(cat, m, name, kind, scoped));
}

uint64_t header_digest(const Catalog &cat) {
  Digest d;
  d.num(cat.ecu_count());
  d.num(cat.group_count());
  d.num(cat.field_count());
  d.num(cat.scale_count());
  d.num(cat.index_count());
  d.num(cat.total_size());
  d.num(cat.crc32());
  d.num(cat.header_flags());
  return d.h;
}

uint64_t full_walk(const Catalog &cat, const Mapping &m, const uint8_t *resp, size_t resp_len, const char *query) {
  Digest d;
  d.num(header_digest(cat));
  for (uint32_t i = 0; i < cat.ecu_count(); i++) {
    EcuView e;
    FUZZ_CHECK(cat.ecu(i, &e));
    check_string(m, e.name, &d);
    d.num(e.request_id);
    d.num(e.response_id);
    d.num(e.group_first);
    d.num(e.group_count);
    check_lookup(cat, m, e.name, NameKind::NAME_KIND_ECU, &d);
  }
  EcuView e_end;
  FUZZ_CHECK(!cat.ecu(cat.ecu_count(), &e_end));

  for (uint32_t i = 0; i < cat.group_count(); i++) {
    GroupView g;
    FUZZ_CHECK(cat.group(i, &g));
    check_string(m, g.name, &d);
    d.num(g.req_off);
    d.num(g.req_len);
    d.num(g.sid);
    d.num(g.field_first);
    d.num(g.field_count);
    d.num(g.resp_min_len);
    const uint8_t *req = cat.request_bytes(g);
    if (req != nullptr) {
      const uintptr_t lo = addr(m.base + m.req_off);
      FUZZ_CHECK(g.req_len > 0 && addr(req) >= lo && addr(req) + g.req_len <= lo + m.req_len);
      d.add(req, g.req_len);
    }
    uint8_t out[255];
    const uint8_t n = build_request(cat, g, out, sizeof(out));
    d.num(n);
    if (n != 0) {
      FUZZ_CHECK(req != nullptr && n == g.req_len && out[0] == g.sid && std::memcmp(out, req, n) == 0);
      FUZZ_HIT(catalog_request_built);
      if (resp_len > 0)
        d.num(classify_response(out, n, resp, resp_len, g.resp_min_len).verdict);
    }
    check_lookup(cat, m, g.name, NameKind::NAME_KIND_GROUP, &d);
  }
  GroupView g_end;
  FUZZ_CHECK(!cat.group(cat.group_count(), &g_end));

  for (uint32_t i = 0; i < cat.field_count(); i++) {
    FieldView f;
    FUZZ_CHECK(cat.field(i, &f));
    check_string(m, f.name, &d);
    check_string(m, f.unit, &d);
    d.num(f.bit_pos);
    d.num(f.bit_size);
    d.num(f.flags);
    d.num(f.scale_first);
    d.num(f.scale_count);
    const Decoded v = decode_numeric(cat, f, resp, resp_len);
    d.num(v.valid);
    d.num(v.is_text);
    d.num(v.value);
    if (v.text != nullptr)
      check_string(m, v.text, &d);
    if (v.text != nullptr || (v.valid && f.scale_count != 0))
      FUZZ_HIT(catalog_scale_row_used);
    check_lookup(cat, m, f.name, NameKind::NAME_KIND_FIELD, &d);
  }
  FieldView f_end;
  FUZZ_CHECK(!cat.field(cat.field_count(), &f_end));

  for (uint32_t i = 0; i < cat.scale_count(); i++) {
    ScaleView s;
    FUZZ_CHECK(cat.scale(i, &s));
    check_string(m, s.text, &d);
    d.num(s.low);
    d.num(s.high);
    d.num(s.flags);
  }
  ScaleView s_end;
  FUZZ_CHECK(!cat.scale(cat.scale_count(), &s_end));

  check_lookup(cat, m, query, NameKind::NAME_KIND_ECU, &d);
  check_lookup(cat, m, query, NameKind::NAME_KIND_GROUP, &d);
  check_lookup(cat, m, query, NameKind::NAME_KIND_FIELD, &d);
  return d.h;
}

Mapping mapping_of(const uint8_t *base) {
  return Mapping{base,
                 load_u32(base + 0x3C),
                 load_u32(base + 0x40),
                 load_u32(base + 0x34),
                 load_u32(base + 0x38),
                 load_u32(base + 0x44)};
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  if (size == 0)
    return 0;
  const uint8_t mode = data[0];
  std::vector<uint8_t> blob(data + 1, data + size);
  if (mode & 0x01)
    udstest::fix_crc(blob);
  const size_t slack = (mode & 0x02) ? 16 : 0;
  const size_t mapped = blob.size() + slack;

  auto a = fuzz::exact_buffer(mapped);
  auto b = fuzz::exact_buffer(mapped);
  if (!blob.empty()) {
    std::memcpy(a.get(), blob.data(), blob.size());
    std::memcpy(b.get(), blob.data(), blob.size());
  }
  std::memset(a.get() + blob.size(), 0xFF, slack);
  std::memset(b.get() + blob.size(), 0xFF, slack);

  FUZZ_HIT(catalog_open_attempts);
  Catalog first;
  Catalog second;
  const bool ok = first.open(a.get(), mapped);
  FUZZ_CHECK(ok == second.open(b.get(), mapped));
  FUZZ_CHECK(first.is_open() == ok);
  if (!ok)
    return 0;
  FUZZ_HIT(catalog_opened);
  FUZZ_CHECK(first.total_size() <= mapped);

  // A synthetic "response": the blob's own tail, as an exact-size copy. A NUL-terminated query
  // from the input's last bytes exercises misses and accidental hits of the name index.
  const size_t resp_len = blob.size() < 64 ? blob.size() : 64;
  auto resp = fuzz::exact_copy(blob.data() + blob.size() - resp_len, resp_len);
  char query[17] = {0};
  for (size_t i = 0; i < 16 && i < blob.size(); i++)
    query[i] = static_cast<char>(blob[blob.size() - 1 - i]);

  const uint64_t d1 = full_walk(first, mapping_of(a.get()), resp.get(), resp_len, query);
  const uint64_t d2 = full_walk(second, mapping_of(b.get()), resp.get(), resp_len, query);
  FUZZ_CHECK(d1 == d2);
  return 0;
}

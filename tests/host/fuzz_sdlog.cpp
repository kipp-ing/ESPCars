// Q3-8 fuzz target: reading a card back at boot (sd_logger).
//   - TornTailScanner (torn_seal.h): the F2c tail classifier, kind/cut/end/stamp;
//   - ClockTailScanner (clock_basis.h): the C4 clock recovery over a file tail;
//   - parse_clock_line, parse_utc_line, parse_meta_stamp (clock_basis.h) on every line;
//   - parse_raw_fat32_bpb and fat_bpb_cluster_bytes: anonymous-namespace helpers of
//     components/sd_logger/sd_logger.cpp, extracted verbatim (with RawFat32Geometry, read_le16,
//     read_le32) by extract_sd_logger_runtime.py into $(BUILD)/sd_logger_fat_bpb.inc.
//
// Input layout:
//   byte 0   bits 0-1 mode: 0/1 raw text, 2 formatted file, 3 boot sector
//            raw: bit 2 TornTailScanner window starts mid-file, bit 3 ClockTailScanner starts
//            mid-file, bit 4 add 2^40 to the window start
//            boot sector: bit 2 force the 0x55AA signature
//   byte 1   seed of the chunking PRNG (scanner modes); error buffer size % 97 (boot sector)
//   raw:       bytes 2-3 window start - 1 (LE, used when mid-file); rest the file bytes
//   formatted: byte 2 bits 0-4 line count, bit 5 end with `#close`; then per line one op byte
//              (% 9: header, utc, clock, text, drop, gap, rotate, close, origin) and its
//              arguments; whatever is left is the torn tail, its '\n' bytes turned into NUL
//   boot:      bytes 2-5 volume LBA (LE); rest the sector, zero-padded to 512 bytes
//
// Invariants (abort on violation):
//   - split invariance: one feed() of the whole file and a PRNG chunking (zero-length chunks
//     included, each chunk an exact copy) give identical kind/cut/end/stamp and an identical
//     ClockTailScanner::end() result and point;
//   - TornTailScanner equals an independent reference: end == window start + bytes fed,
//     cut <= end, cut is the offset after the last '\n' (0 without one), kind per the F2c rules
//     (skipped partial first line mid-file, CLOSED iff the last complete line starts "#close,"),
//     stamp the newest `@` field of a '#' line since the last "#sdlog," header, counted only when
//     the 48-byte head holds the whole field; read_failed() gives READ_ERR;
//   - ClockTailScanner equals a line-by-line reference (mid-file skip, lines over
//     SD_LOG_MAX_LINE dropped whole, header reset, newest clock restated at the newest stamp).
//     Only the scanning and reset logic is independent: the reference parses each line with the
//     production parse_clock_line / parse_utc_line / parse_meta_stamp, so it mirrors them;
//   - parse_clock_line / parse_utc_line: rejection leaves *out untouched; ok => a writer-legal
//     point that format_clock / format_utc writes back no longer than the input and that parses
//     back identical. There is no independent model of these two, only that round trip;
//     parse_meta_stamp equals a harness parse (ref_meta_stamp) and leaves *t untouched on
//     rejection;
//   - formatted file: every formatter line ends in its only '\n'; with a torn tail the scanner
//     says TORN with the cut at the last newline (CLOSED when the last line is `#close`), the
//     stamp and the recovered clock are those the lines were written with;
//   - parse_raw_fat32_bpb ok <=> the BPB checks it documents (signature, 512-byte sectors,
//     nonzero cluster/reserved/FAT fields, no root entries, root cluster >= 2); ok => the
//     geometry is the BPB's fields and fat_lba / data_lba are their sums modulo 2^32, the error
//     buffer untouched; rejection => geometry untouched, a NUL-terminated non-empty message.
//     The modulo is deliberate: production does not refuse a corrupt BPB whose sums overflow 32
//     bits, and that wrap is accepted here as current behaviour, tracked in #210 (the seed
//     bpb_lba_wraps hits it). When #210 lands, the invariant becomes "ok => no overflow";
//     fat_bpb_cluster_bytes ok <=> signature + power-of-two sizes, cluster = sector * count.

#include "fuzz_common.h"
#include "sd_diagnostics.h"
#include "torn_seal.h"

#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <string>

namespace esphome::sd_logger {
namespace {
#include "sd_logger_fat_bpb.inc"
}  // namespace
}  // namespace esphome::sd_logger

using namespace esphome::sd_logger;

namespace {

FUZZ_COUNTER(sdlog_torn);
FUZZ_COUNTER(sdlog_closed);
FUZZ_COUNTER(sdlog_no_cut);
FUZZ_COUNTER(sdlog_stamp);
FUZZ_COUNTER(sdlog_clock_end);
FUZZ_COUNTER(sdlog_clock_line_ok);
FUZZ_COUNTER(sdlog_utc_line_ok);
FUZZ_COUNTER(sdlog_meta_stamp_ok);
FUZZ_COUNTER(sdlog_hash_line_rejected);
FUZZ_COUNTER(sdlog_formatted);
FUZZ_COUNTER(sdlog_bpb_ok);
FUZZ_COUNTER(sdlog_bpb_rejected);
FUZZ_COUNTER(sdlog_cluster_ok);

const size_t HEAD = 48;  // TornTailScanner::head_

bool starts_with(const std::string &s, const char *p) { return s.compare(0, std::strlen(p), p) == 0; }

bool same(const ClockPoint &a, const ClockPoint &b) {
  return a.t_us == b.t_us && a.utc_us == b.utc_us && a.basis == b.basis && a.src == b.src &&
         a.has_detail == b.has_detail && a.detail == b.detail;
}

ClockPoint sentinel_point() {
  ClockPoint p;
  p.t_us = 0xA5A5A5A5A5A5A5A5ull;
  p.utc_us = 0x5A5A5A5A5A5A5A5Aull;
  p.basis = ClockBasis::CLOCK_BASIS_DRIFT;
  p.src = ClockSrc::CLOCK_SRC_BUILD;
  p.has_detail = true;
  p.detail = 77;
  return p;
}

/// `@` + 1..16 uppercase hex digits in the field after the first comma of a '#' line. With
/// `head` nonzero and the line longer than it, the field's closing comma must lie inside it.
bool ref_meta_stamp(const std::string &line, size_t head, uint64_t *t) {
  if (line.empty() || line[0] != '#')
    return false;
  const size_t c1 = line.find(',');
  if (c1 == std::string::npos)
    return false;
  const size_t c2 = line.find(',', c1 + 1);
  if (head != 0 && line.size() > head && (c2 == std::string::npos || c2 >= head))
    return false;
  const size_t fend = c2 == std::string::npos ? line.size() : c2;
  const std::string field = line.substr(c1 + 1, fend - c1 - 1);
  if (field.size() < 2 || field.size() > 17 || field[0] != '@')
    return false;
  uint64_t v = 0;
  for (size_t i = 1; i < field.size(); i++) {
    const char c = field[i];
    if (c >= '0' && c <= '9') {
      v = v * 16 + static_cast<uint64_t>(c - '0');
    } else if (c >= 'A' && c <= 'F') {
      v = v * 16 + static_cast<uint64_t>(c - 'A' + 10);
    } else {
      return false;
    }
  }
  *t = v;
  return true;
}

bool writer_legal(const ClockPoint &p) {
  switch (p.src) {
    case ClockSrc::CLOCK_SRC_SYNC:
    case ClockSrc::CLOCK_SRC_WARM:
      return p.basis == ClockBasis::CLOCK_BASIS_UTC && !p.has_detail;
    case ClockSrc::CLOCK_SRC_SLEEP:
      return p.basis == ClockBasis::CLOCK_BASIS_DRIFT;
    case ClockSrc::CLOCK_SRC_CARD:
      return p.basis == ClockBasis::CLOCK_BASIS_EST && p.has_detail;
    case ClockSrc::CLOCK_SRC_BUILD:
      return p.basis == ClockBasis::CLOCK_BASIS_EST && !p.has_detail;
    default:
      return false;
  }
}

/// The three line parsers on one line (no terminator), from an exact copy.
void check_line(const std::string &line) {
  const size_t n = line.size();
  auto copy = fuzz::exact_copy(reinterpret_cast<const uint8_t *>(line.data()), n);
  const char *s = reinterpret_cast<const char *>(copy.get());
  char out[SD_LOG_MAX_LINE];
  bool any = false;

  ClockPoint p = sentinel_point();
  if (parse_clock_line(s, n, &p)) {
    FUZZ_HIT(sdlog_clock_line_ok);
    any = true;
    FUZZ_CHECK(p.valid() && writer_legal(p));
    const size_t m = format_clock(out, sizeof(out), p);
    FUZZ_CHECK(m >= 2 && out[m - 1] == '\n' && m - 1 <= n);
    ClockPoint q = sentinel_point();
    FUZZ_CHECK(parse_clock_line(out, m - 1, &q) && same(p, q));
  } else {
    FUZZ_CHECK(same(p, sentinel_point()));
  }

  p = sentinel_point();
  if (parse_utc_line(s, n, &p)) {
    FUZZ_HIT(sdlog_utc_line_ok);
    any = true;
    FUZZ_CHECK(p.basis == ClockBasis::CLOCK_BASIS_UTC && p.src == ClockSrc::CLOCK_SRC_SYNC && !p.has_detail);
    const size_t m = format_utc(out, sizeof(out), p.t_us, p.utc_us);
    FUZZ_CHECK(m >= 2 && out[m - 1] == '\n' && m - 1 <= n);
    ClockPoint q = sentinel_point();
    FUZZ_CHECK(parse_utc_line(out, m - 1, &q) && q.t_us == p.t_us && q.utc_us == p.utc_us);
  } else {
    FUZZ_CHECK(same(p, sentinel_point()));
  }

  uint64_t t = 0xC3C3C3C3C3C3C3C3ull, want = 0;
  const bool ok = parse_meta_stamp(s, n, &t);
  const bool ref = ref_meta_stamp(line, 0, &want);
  FUZZ_CHECK(ok == ref);
  if (ok) {
    FUZZ_HIT(sdlog_meta_stamp_ok);
    any = true;
    FUZZ_CHECK(t == want);
  } else {
    FUZZ_CHECK(t == 0xC3C3C3C3C3C3C3C3ull);
  }
  if (!any && n > 0 && line[0] == '#')
    FUZZ_HIT(sdlog_hash_line_rejected);
}

struct TornResult {
  TailKind kind;
  uint64_t cut, end, stamp;
};

TornResult torn_reference(const std::string &f, uint64_t ws) {
  TornResult r{TailKind::TAIL_KIND_TORN, 0, ws + f.size(), 0};
  const size_t last = f.rfind('\n');
  if (last == std::string::npos) {
    r.kind = ws == 0 ? TailKind::TAIL_KIND_TORN : TailKind::TAIL_KIND_NO_CUT;
    return r;
  }
  r.cut = ws + last + 1;
  bool skip = ws > 0, known = false, closed = false;
  size_t begin = 0;
  for (size_t nl = f.find('\n'); nl != std::string::npos; nl = f.find('\n', begin)) {
    const std::string line = f.substr(begin, nl - begin);
    begin = nl + 1;
    if (skip) {
      skip = false;
      known = false;
      continue;
    }
    known = true;
    closed = starts_with(line, "#close,");
    uint64_t t = 0;
    if (starts_with(line, "#sdlog,")) {
      r.stamp = 0;
    } else if (ref_meta_stamp(line, HEAD, &t) && t > r.stamp) {
      r.stamp = t;
    }
  }
  r.kind = !known ? TailKind::TAIL_KIND_NO_CUT : closed ? TailKind::TAIL_KIND_CLOSED : TailKind::TAIL_KIND_TORN;
  return r;
}

bool clock_reference(const std::string &f, bool mid, ClockPoint *out) {
  ClockPoint clock{};
  uint64_t max_t = 0;
  bool skip = mid;
  size_t begin = 0;
  for (size_t nl = f.find('\n'); nl != std::string::npos; nl = f.find('\n', begin)) {
    const std::string line = f.substr(begin, nl - begin);
    begin = nl + 1;
    if (skip) {
      skip = false;
      continue;
    }
    if (line.size() > SD_LOG_MAX_LINE || line.empty() || line[0] != '#')
      continue;
    if (starts_with(line, "#sdlog,")) {
      clock = ClockPoint{};
      max_t = 0;
      continue;
    }
    ClockPoint p;
    if (starts_with(line, "#clock,") || starts_with(line, "#utc,")) {
      if (starts_with(line, "#clock,") ? parse_clock_line(line.data(), line.size(), &p)
                                       : parse_utc_line(line.data(), line.size(), &p)) {
        clock = p;
        max_t = p.t_us;
      }
      continue;
    }
    uint64_t t = 0;
    if (clock.valid() && parse_meta_stamp(line.data(), line.size(), &t) && t > max_t)
      max_t = t;
  }
  if (!clock.valid())
    return false;
  *out = clock_at(clock, max_t);
  return true;
}

struct Chunker {
  uint32_t s;
  size_t next(size_t left) {
    this->s ^= this->s << 13;
    this->s ^= this->s >> 17;
    this->s ^= this->s << 5;
    size_t n = this->s % 67;
    if (((this->s >> 8) & 7) == 0)
      n = this->s % 700;
    return n < left ? n : left;
  }
};

/// Both scanners over `f`, whole and chunked, against each other and the references.
void run_scanners(const std::string &f, uint64_t ws, bool clock_mid, uint8_t chunk_seed, TornResult *torn_out,
                  bool *clock_ok_out, ClockPoint *clock_out) {
  auto whole_copy = fuzz::exact_copy(reinterpret_cast<const uint8_t *>(f.data()), f.size());
  const char *whole = reinterpret_cast<const char *>(whole_copy.get());

  TornTailScanner tw(ws), tc(ws);
  ClockTailScanner cw(clock_mid), cc(clock_mid);
  tw.feed(whole, f.size());
  cw.feed(whole, f.size());
  Chunker ch{static_cast<uint32_t>(chunk_seed) * 2654435761u | 1u};
  for (size_t at = 0; at <= f.size();) {
    const size_t n = ch.next(f.size() - at);
    auto piece = fuzz::exact_copy(reinterpret_cast<const uint8_t *>(f.data()) + at, n);
    tc.feed(reinterpret_cast<const char *>(piece.get()), n);
    cc.feed(reinterpret_cast<const char *>(piece.get()), n);
    at += n;
    if (at == f.size() && n == 0)
      break;
  }

  FUZZ_CHECK(tw.kind() == tc.kind() && tw.cut() == tc.cut() && tw.end() == tc.end() && tw.stamp() == tc.stamp());
  FUZZ_CHECK(tw.end() == ws + f.size() && tw.cut() <= tw.end());
  const TornResult ref = torn_reference(f, ws);
  FUZZ_CHECK(tw.kind() == ref.kind);
  FUZZ_CHECK(tw.cut() == ref.cut);
  FUZZ_CHECK(tw.stamp() == ref.stamp);
  TornTailScanner failed = tw;
  failed.read_failed();
  FUZZ_CHECK(failed.kind() == TailKind::TAIL_KIND_READ_ERR);
  switch (tw.kind()) {
    case TailKind::TAIL_KIND_TORN:
      FUZZ_HIT(sdlog_torn);
      break;
    case TailKind::TAIL_KIND_CLOSED:
      FUZZ_HIT(sdlog_closed);
      break;
    case TailKind::TAIL_KIND_NO_CUT:
      FUZZ_HIT(sdlog_no_cut);
      break;
    default:
      FUZZ_CHECK(false);
  }
  if (tw.stamp() != 0)
    FUZZ_HIT(sdlog_stamp);
  *torn_out = TornResult{tw.kind(), tw.cut(), tw.end(), tw.stamp()};

  ClockPoint pw = sentinel_point(), pc = sentinel_point(), pr = sentinel_point();
  const bool ow = cw.end(&pw), oc = cc.end(&pc), orf = clock_reference(f, clock_mid, &pr);
  FUZZ_CHECK(ow == oc && same(pw, pc));
  FUZZ_CHECK(ow == orf && same(pw, pr));
  if (ow) {
    FUZZ_HIT(sdlog_clock_end);
    FUZZ_CHECK(pw.valid());
  } else {
    FUZZ_CHECK(same(pw, sentinel_point()));
  }
  *clock_ok_out = ow;
  *clock_out = pw;

  // Every line, the partial first and the torn last included.
  size_t begin = 0;
  while (begin <= f.size()) {
    size_t nl = f.find('\n', begin);
    if (nl == std::string::npos)
      nl = f.size();
    check_line(f.substr(begin, nl - begin));
    begin = nl + 1;
  }
}

uint64_t take_t(fuzz::Reader &r) {
  const size_t k = r.u8() % 9;
  uint64_t t = 0;
  for (size_t i = 0; i < k; i++)
    t = (t << 8) | r.u8();
  return t;
}

uint32_t take_u32(fuzz::Reader &r) {
  const uint32_t lo = r.u16();
  return lo | static_cast<uint32_t>(r.u16()) << 16;
}

void run_formatted(fuzz::Reader &r, uint8_t chunk_seed) {
  static const char *const VERSIONS[] = {"2026.12.0", "", "dev,1"};
  static const char *const REASONS[] = {"clean", "rotate", "emergency", SD_LOG_CLOSE_RECOVERED};
  const uint8_t ctl = r.u8();
  const size_t lines = ctl & 31u;
  std::string f;
  bool last_close = false;
  uint64_t stamp = 0, max_t = 0;
  ClockPoint clock{};
  DeltaClock delta;
  delta.reset();
  char out[SD_LOG_MAX_LINE];
  for (size_t i = 0; i < lines + ((ctl & 0x20u) ? 1 : 0); i++) {
    const uint8_t op = i == lines ? 7 : r.u8() % 9;
    const uint64_t t = take_t(r);
    size_t m = 0;
    bool timed = false;  // a `#…,@t,…` meta line other than #clock
    switch (op) {
      case 0: {
        const uint16_t seq = r.u16();
        m = format_header(out, sizeof(out), seq, t, VERSIONS[r.u8() % 3]);
        stamp = 0;
        clock = ClockPoint{};
        max_t = 0;
        break;
      }
      case 1: {
        const uint64_t utc = take_t(r);
        m = format_utc(out, sizeof(out), t, utc);
        clock = ClockPoint{};
        clock.t_us = t;
        clock.utc_us = utc;
        clock.basis = ClockBasis::CLOCK_BASIS_UTC;
        clock.src = ClockSrc::CLOCK_SRC_SYNC;
        max_t = t;
        break;
      }
      case 2: {
        static const ClockBasis BASES[] = {ClockBasis::CLOCK_BASIS_UTC,   ClockBasis::CLOCK_BASIS_UTC,
                                           ClockBasis::CLOCK_BASIS_DRIFT, ClockBasis::CLOCK_BASIS_DRIFT,
                                           ClockBasis::CLOCK_BASIS_EST,   ClockBasis::CLOCK_BASIS_EST};
        static const ClockSrc SRCS[] = {ClockSrc::CLOCK_SRC_SYNC,  ClockSrc::CLOCK_SRC_WARM, ClockSrc::CLOCK_SRC_SLEEP,
                                        ClockSrc::CLOCK_SRC_SLEEP, ClockSrc::CLOCK_SRC_CARD, ClockSrc::CLOCK_SRC_BUILD};
        const uint8_t k = r.u8() % 6;
        ClockPoint p;
        p.t_us = t;
        p.utc_us = take_t(r);
        p.basis = BASES[k];
        p.src = SRCS[k];
        p.has_detail = k == 3 || k == 4;
        p.detail = p.has_detail ? take_u32(r) : 0;
        m = format_clock(out, sizeof(out), p);
        clock = p;
        max_t = t;
        if (t > stamp)
          stamp = t;
        break;
      }
      case 3: {
        size_t got = 0;
        const size_t want = r.u8() % 64;
        const uint8_t *src = r.take(want, &got);
        const uint8_t level = r.u8() % 6;
        // Exact copies (CONVENTIONS § Fuzzing): an over-read of msg or tag is an ASan report,
        // not a read of the next input bytes or the literal's NUL.
        auto msg = fuzz::exact_copy(src, got);
        auto tag = fuzz::exact_copy(reinterpret_cast<const uint8_t *>("tag"), 3);
        m = format_text(out, sizeof(out), delta, t, level, reinterpret_cast<const char *>(tag.get()), 3,
                        reinterpret_cast<const char *>(msg.get()), got);
        break;
      }
      case 4: {
        const char *label = (r.u8() & 1) ? "can0" : nullptr;
        const uint16_t dropped = r.u16();
        m = format_drop(out, sizeof(out), t, "frames", label, dropped, take_u32(r));
        timed = true;
        break;
      }
      case 5: {
        const uint16_t chunks = r.u16();
        const uint64_t bytes = take_t(r);
        const uint32_t first = take_u32(r);
        m = format_gap(out, sizeof(out), t, chunks, bytes, first, take_u32(r));
        timed = true;
        break;
      }
      case 6:
        m = format_rotate(out, sizeof(out), t, take_u32(r));
        timed = true;
        break;
      case 7:
        m = format_close(out, sizeof(out), t, REASONS[r.u8() % 4]);
        timed = true;
        break;
      default:
        m = format_origin(out, sizeof(out), "fixture");
        break;
    }
    FUZZ_CHECK(m >= 2 && out[m - 1] == '\n' && std::memchr(out, '\n', m - 1) == nullptr);
    f.append(out, m);
    last_close = op == 7;
    if (timed) {
      if (t > stamp)
        stamp = t;
      if (clock.valid() && t > max_t)
        max_t = t;
    }
  }
  const size_t body = f.size();
  size_t got = 0;
  const uint8_t *tail = r.take(r.remaining(), &got);
  for (size_t i = 0; i < got; i++)
    f.push_back(tail[i] == '\n' ? '\0' : static_cast<char>(tail[i]));

  TornResult torn;
  bool clock_ok = false;
  ClockPoint got_clock;
  run_scanners(f, 0, false, chunk_seed, &torn, &clock_ok, &got_clock);
  FUZZ_HIT(sdlog_formatted);
  FUZZ_CHECK(torn.kind == (last_close ? TailKind::TAIL_KIND_CLOSED : TailKind::TAIL_KIND_TORN));
  FUZZ_CHECK(torn.cut == body);
  FUZZ_CHECK(torn.stamp == stamp);
  FUZZ_CHECK(clock_ok == clock.valid());
  if (clock_ok)
    FUZZ_CHECK(same(got_clock, clock_at(clock, max_t)));
}

void run_bpb(fuzz::Reader &r, uint8_t flags, uint8_t esz_byte) {
  const uint32_t volume_lba = take_u32(r);
  auto boot = fuzz::exact_buffer(512);
  std::memset(boot.get(), 0, 512);
  size_t got = 0;
  const uint8_t *src = r.take(512, &got);
  if (got != 0)
    std::memcpy(boot.get(), src, got);
  uint8_t *b = boot.get();
  if (flags & 0x04) {
    b[510] = 0x55;
    b[511] = 0xAA;
  }
  const bool sig = b[510] == 0x55 && b[511] == 0xAA;
  const uint32_t bps = b[11] | b[12] << 8;
  const uint32_t spc = b[13];
  const uint32_t reserved = b[14] | b[15] << 8;
  const uint32_t fats = b[16];
  const uint32_t root_entries = b[17] | b[18] << 8;
  const uint32_t fat_sectors = b[36] | b[37] << 8 | b[38] << 16 | static_cast<uint32_t>(b[39]) << 24;
  const uint32_t root_cluster = b[44] | b[45] << 8 | b[46] << 16 | static_cast<uint32_t>(b[47]) << 24;

  // fat_bpb_cluster_bytes
  uint32_t sector_bytes = 0xA5A5A5A5u, cluster_bytes = 0x5A5A5A5Au;
  const bool cl_ok = fat_bpb_cluster_bytes(b, &sector_bytes, &cluster_bytes);
  const bool cl_ref =
      sig && (bps == 512 || bps == 1024 || bps == 2048 || bps == 4096) && spc != 0 && (spc & (spc - 1)) == 0;
  FUZZ_CHECK(cl_ok == cl_ref);
  if (cl_ok) {
    FUZZ_HIT(sdlog_cluster_ok);
    FUZZ_CHECK(sector_bytes == bps && cluster_bytes == bps * spc);
  } else {
    FUZZ_CHECK(sector_bytes == 0xA5A5A5A5u && cluster_bytes == 0x5A5A5A5Au);
  }

  // parse_raw_fat32_bpb
  const size_t esz = esz_byte % 97;
  auto error = fuzz::exact_buffer(esz);
  if (esz != 0)
    std::memset(error.get(), 0x5A, esz);
  RawFat32Geometry g, untouched;
  std::memset(&g, 0xA5, sizeof(g));
  std::memcpy(&untouched, &g, sizeof(g));
  const bool ok = parse_raw_fat32_bpb(b, volume_lba, &g, reinterpret_cast<char *>(error.get()), esz);
  const bool ref = sig && bps == 512 && spc != 0 && reserved != 0 && fats != 0 && fat_sectors != 0 &&
                   root_entries == 0 && root_cluster >= 2;
  FUZZ_CHECK(ok == ref);
  if (ok) {
    FUZZ_HIT(sdlog_bpb_ok);
    FUZZ_CHECK(g.volume_lba == volume_lba && g.bytes_per_sector == 512 && g.sectors_per_cluster == spc &&
               g.reserved_sectors == reserved && g.fat_count == fats && g.fat_sectors == fat_sectors &&
               g.root_cluster == root_cluster);
    FUZZ_CHECK(g.sectors_per_cluster != 0 && g.reserved_sectors != 0 && g.fat_count != 0 && g.fat_sectors != 0 &&
               g.root_cluster >= 2);
    // Sums modulo 2^32, computed wide and truncated on purpose: the overflow on a corrupt BPB is
    // current behaviour, accepted until #210 decides it (see the header).
    const uint64_t fat_lba = static_cast<uint64_t>(volume_lba) + reserved;
    const uint64_t data_lba = fat_lba + static_cast<uint64_t>(fats) * fat_sectors;
    FUZZ_CHECK(g.fat_lba == static_cast<uint32_t>(fat_lba & 0xFFFFFFFFu));
    FUZZ_CHECK(g.data_lba == static_cast<uint32_t>(data_lba & 0xFFFFFFFFu));
    for (size_t i = 0; i < esz; i++)
      FUZZ_CHECK(error.get()[i] == 0x5A);
  } else {
    FUZZ_HIT(sdlog_bpb_rejected);
    FUZZ_CHECK(std::memcmp(&g, &untouched, sizeof(g)) == 0);
    if (esz != 0) {
      const void *nul = std::memchr(error.get(), 0, esz);
      FUZZ_CHECK(nul != nullptr);
      FUZZ_CHECK(esz == 1 || error.get()[0] != 0);
    }
  }
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  fuzz::Reader r(data, size);
  const uint8_t flags = r.u8();
  const uint8_t seed = r.u8();
  switch (flags & 3u) {
    case 2:
      run_formatted(r, seed);
      break;
    case 3:
      run_bpb(r, flags, seed);
      break;
    default: {
      uint64_t ws = 0;
      const uint16_t lo = r.u16();
      if (flags & 0x04)
        ws = static_cast<uint64_t>(lo) + 1 + ((flags & 0x10) ? (1ull << 40) : 0);
      size_t got = 0;
      const uint8_t *text = r.take(r.remaining(), &got);
      TornResult torn;
      bool clock_ok = false;
      ClockPoint clock;
      run_scanners(std::string(reinterpret_cast<const char *>(text), got), ws, (flags & 0x08) != 0, seed, &torn,
                   &clock_ok, &clock);
      break;
    }
  }
  return 0;
}

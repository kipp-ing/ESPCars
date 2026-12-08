#pragma once
// Shared by every fuzz_<name>.cpp target and by fuzz_driver.cpp (Q3, #129).
//
// A fuzz target is one translation unit that defines only
//   extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);
// and is linked twice: with fuzz_driver.cpp (`make fuzz-smoke`, any compiler, ASan+UBSan,
// blocking) and with libFuzzer (`make fuzz`, clang only, CI report-only). This header is
// not harness.h on purpose: a target has no cases, and an invariant break must abort() so
// that both drivers see a crash and keep the input that caused it.
//
// Hit counters prove that a target reaches the parser it claims to fuzz. Declare one at
// file scope with FUZZ_COUNTER(name) and bump it with FUZZ_HIT(name) where the interesting
// thing happened; fuzz_driver prints every counter and fails if one stayed at zero, so a
// harness that silently stops reaching its parser (an input-layout change, an early return)
// turns the blocking smoke run red instead of fuzzing nothing. libFuzzer ignores them.

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>

namespace fuzz {

struct Counter {
  const char *name;
  unsigned long long hits;
  Counter *next;
};

/// Registry head. A function-local static, so registration from any translation unit's
/// static initialisers is safe regardless of initialisation order.
inline Counter *&counters() {
  static Counter *head = nullptr;
  return head;
}

struct CounterReg {
  Counter c;
  explicit CounterReg(const char *name) : c{name, 0, counters()} { counters() = &this->c; }
};

[[noreturn]] inline void fail(const char *file, int line, const char *expr) {
  std::fprintf(stderr, "%s:%d: fuzz invariant failed: %s\n", file, line, expr);
  std::fflush(stderr);
  std::abort();
}

/// An exact-size heap copy, so any read past `n` is an ASan report rather than a read of the
/// neighbouring input bytes. n == 0 still yields a distinct non-null allocation.
inline std::unique_ptr<uint8_t[]> exact_copy(const uint8_t *data, size_t n) {
  std::unique_ptr<uint8_t[]> out(new uint8_t[n]);
  if (n != 0)
    std::memcpy(out.get(), data, n);
  return out;
}

/// An uninitialised exact-size heap buffer for a parser's output, for the same reason.
inline std::unique_ptr<uint8_t[]> exact_buffer(size_t n) { return std::unique_ptr<uint8_t[]>(new uint8_t[n]); }

/// Sequential consumer of the fuzz input. Reads past the end yield zeros, so a target's input
/// layout never needs a length check before each field; `exhausted()` says when to stop.
class Reader {
 public:
  Reader(const uint8_t *data, size_t size) : data_(data), size_(size) {}
  bool exhausted() const { return this->pos_ >= this->size_; }
  size_t remaining() const { return this->exhausted() ? 0 : this->size_ - this->pos_; }
  uint8_t u8() { return this->exhausted() ? 0 : this->data_[this->pos_++]; }
  uint16_t u16() {
    const uint16_t lo = this->u8();
    return static_cast<uint16_t>(lo | static_cast<uint16_t>(this->u8()) << 8);
  }
  /// Up to `n` bytes; `*got` receives how many were really available.
  const uint8_t *take(size_t n, size_t *got) {
    const size_t avail = this->remaining();
    *got = n < avail ? n : avail;
    const uint8_t *p = this->data_ + this->pos_;
    this->pos_ += *got;
    return p;
  }

 private:
  const uint8_t *data_;
  size_t size_;
  size_t pos_{0};
};

}  // namespace fuzz

#define FUZZ_CHECK(cond) ((cond) ? (void) 0 : ::fuzz::fail(__FILE__, __LINE__, #cond))
#define FUZZ_COUNTER(id) static ::fuzz::CounterReg fuzz_counter_##id(#id)
#define FUZZ_HIT(id) (++fuzz_counter_##id.c.hits)

// Portable fuzz driver: the `main` for `make -C tests/host fuzz-smoke` (Q3, #129).
//
// Apple clang ships no libFuzzer, and the blocking CI gate should not depend on one either, so
// every fuzz_<name>.cpp target is also linked against this file under the ordinary host
// ASan+UBSan flags. It does two things, both deterministic:
//
//   1. replays every input file given (files, or directories of files in sorted order) — the
//      checked-in seed corpus, or a single reproducer;
//   2. runs a seeded mutation loop over those inputs: bit flips, byte sets, arithmetic,
//      insert/erase, chunk duplication and splices of two inputs. Fixed seed and fixed
//      iteration count, so a failure here reproduces bit for bit on any machine.
//
// It is not coverage guided; that is `make fuzz` (libFuzzer, CI report-only). Its job is to
// keep each target honest on every push: the seeds still parse, the invariants still hold
// near them, and every FUZZ_COUNTER the target declares was reached at least once.
//
// On a crash (ASan/UBSan report or a FUZZ_CHECK abort) the current input is written to
// --artifact-dir as crash-<hash> before the process dies, and the replay command is printed.
//
//   fuzz_<name> [--iterations N] [--seed S] [--max-len N] [--artifact-dir DIR] PATH...
//   fuzz_<name> --replay-only PATH...
//
// --iterations must be a positive decimal number: a typo or a 0 must not silently skip the
// mutation loop and with it the reach check. Replaying inputs alone (a reproducer) is the
// explicit --replay-only, which also waives the reach check.

#include "fuzz_common.h"

#include <algorithm>
#include <chrono>
#include <csignal>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define FUZZ_DRIVER_ASAN 1
#endif
#endif
#if defined(__SANITIZE_ADDRESS__)
#define FUZZ_DRIVER_ASAN 1
#endif
#ifdef FUZZ_DRIVER_ASAN
#include <sanitizer/common_interface_defs.h>
#endif

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

namespace {

// ---- crash artifact (written from a death callback or signal handler: no allocation) ----
const uint8_t *g_current = nullptr;
size_t g_current_len = 0;
char g_artifact_dir[512] = ".";
volatile sig_atomic_t g_dumped = 0;

uint64_t fnv1a64(const uint8_t *p, size_t n) {
  uint64_t h = 1469598103934665603ULL;
  for (size_t i = 0; i < n; i++) {
    h ^= p[i];
    h *= 1099511628211ULL;
  }
  return h;
}

void put(const char *s) { (void) !write(STDERR_FILENO, s, std::strlen(s)); }

void dump_current_input() {
  if (g_dumped || g_current == nullptr)
    return;
  g_dumped = 1;
  char path[600];
  size_t n = 0;
  for (const char *s = g_artifact_dir; *s != '\0' && n < 520; s++)
    path[n++] = *s;
  const char prefix[] = "/crash-";
  for (const char *s = prefix; *s != '\0'; s++)
    path[n++] = *s;
  const uint64_t h = fnv1a64(g_current, g_current_len);
  for (int shift = 60; shift >= 0; shift -= 4)
    path[n++] = "0123456789abcdef"[(h >> shift) & 0xF];
  path[n] = '\0';
  const int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd < 0) {
    put("fuzz_driver: could not write the crashing input to ");
    put(path);
    put("\n");
    return;
  }
  size_t off = 0;
  while (off < g_current_len) {
    const ssize_t w = write(fd, g_current + off, g_current_len - off);
    if (w <= 0)
      break;
    off += static_cast<size_t>(w);
  }
  close(fd);
  put("fuzz_driver: crashing input written to ");
  put(path);
  put("\nfuzz_driver: replay it with: <this binary> --replay-only ");
  put(path);
  put("\n");
}

void on_fatal_signal(int sig) {
  dump_current_input();
  std::signal(sig, SIG_DFL);
  std::raise(sig);
}

void install_crash_hooks() {
#ifdef FUZZ_DRIVER_ASAN
  // ASan and UBSan (with -fno-sanitize-recover) report, then die through this callback. Their
  // own SEGV handler stays installed, so it still prints the report.
  __sanitizer_set_death_callback(dump_current_input);
#else
  std::signal(SIGSEGV, on_fatal_signal);
  std::signal(SIGBUS, on_fatal_signal);
  std::signal(SIGFPE, on_fatal_signal);
  std::signal(SIGILL, on_fatal_signal);
#endif
  // FUZZ_CHECK and std::abort; with ASan on macOS (abort_on_error=1) also the post-report abort,
  // which the g_dumped latch turns into a no-op.
  std::signal(SIGABRT, on_fatal_signal);
}

// ---- deterministic PRNG and mutator ----
struct Rng {
  uint64_t state;
  uint64_t next() {  // splitmix64
    uint64_t z = (this->state += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
  }
  size_t below(size_t n) { return n == 0 ? 0 : static_cast<size_t>(this->next() % n); }
};

const uint8_t INTERESTING[] = {0x00, 0x01, 0x02, 0x07, 0x08, 0x0F, 0x10, 0x20, 0x30, 0x3F,
                               0x40, 0x55, 0x7E, 0x7F, 0x80, 0x81, 0xF1, 0xFD, 0xFE, 0xFF};

void mutate_once(std::vector<uint8_t> &buf, const std::vector<std::vector<uint8_t>> &pool, Rng &rng, size_t max_len) {
  const std::vector<uint8_t> &other = pool.empty() ? buf : pool[rng.below(pool.size())];
  switch (rng.below(10)) {
    case 0:  // flip one bit
      if (!buf.empty())
        buf[rng.below(buf.size())] ^= static_cast<uint8_t>(1u << rng.below(8));
      break;
    case 1:  // set a random byte
      if (!buf.empty())
        buf[rng.below(buf.size())] = static_cast<uint8_t>(rng.next());
      break;
    case 2:  // set an interesting byte
      if (!buf.empty())
        buf[rng.below(buf.size())] = INTERESTING[rng.below(sizeof(INTERESTING))];
      break;
    case 3: {  // small arithmetic
      if (!buf.empty()) {
        const int delta = static_cast<int>(rng.below(33)) - 16;
        uint8_t &b = buf[rng.below(buf.size())];
        b = static_cast<uint8_t>(b + delta);
      }
      break;
    }
    case 4: {  // insert 1..8 random bytes
      const size_t n = 1 + rng.below(8);
      const size_t at = rng.below(buf.size() + 1);
      std::vector<uint8_t> ins(n);
      for (auto &b : ins)
        b = rng.below(2) ? INTERESTING[rng.below(sizeof(INTERESTING))] : static_cast<uint8_t>(rng.next());
      buf.insert(buf.begin() + static_cast<std::ptrdiff_t>(at), ins.begin(), ins.end());
      break;
    }
    case 5: {  // erase 1..8 bytes
      if (!buf.empty()) {
        const size_t at = rng.below(buf.size());
        const size_t n = std::min(buf.size() - at, 1 + rng.below(8));
        buf.erase(buf.begin() + static_cast<std::ptrdiff_t>(at), buf.begin() + static_cast<std::ptrdiff_t>(at + n));
      }
      break;
    }
    case 6: {  // duplicate a chunk of this input at another position
      if (!buf.empty()) {
        const size_t from = rng.below(buf.size());
        const size_t n = std::min(buf.size() - from, 1 + rng.below(16));
        const std::vector<uint8_t> chunk(buf.begin() + static_cast<std::ptrdiff_t>(from),
                                         buf.begin() + static_cast<std::ptrdiff_t>(from + n));
        const size_t at = rng.below(buf.size() + 1);
        buf.insert(buf.begin() + static_cast<std::ptrdiff_t>(at), chunk.begin(), chunk.end());
      }
      break;
    }
    case 7: {  // splice: our prefix + the other input's suffix
      const size_t cut = rng.below(buf.size() + 1);
      const size_t from = rng.below(other.size() + 1);
      std::vector<uint8_t> out(buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(cut));
      out.insert(out.end(), other.begin() + static_cast<std::ptrdiff_t>(from), other.end());
      buf.swap(out);
      break;
    }
    case 8: {  // overwrite a chunk with one from the other input
      if (!buf.empty() && !other.empty()) {
        const size_t from = rng.below(other.size());
        const size_t at = rng.below(buf.size());
        const size_t n = std::min({other.size() - from, buf.size() - at, 1 + rng.below(16)});
        std::copy_n(other.begin() + static_cast<std::ptrdiff_t>(from), n,
                    buf.begin() + static_cast<std::ptrdiff_t>(at));
      }
      break;
    }
    default:  // truncate
      if (!buf.empty())
        buf.resize(rng.below(buf.size()));
      break;
  }
  if (buf.size() > max_len)
    buf.resize(max_len);
}

void run_one(const uint8_t *data, size_t size) {
  // Exact-size heap copy, so the target's reads past `size` are ASan reports.
  std::unique_ptr<uint8_t[]> copy = fuzz::exact_copy(data, size);
  g_current = copy.get();
  g_current_len = size;
  (void) LLVMFuzzerTestOneInput(copy.get(), size);
  g_current = nullptr;
  g_current_len = 0;
}

/// False on an open or read error: a seed cut short by an I/O error must not be replayed as if
/// it were the whole file.
bool read_file(const std::string &path, std::vector<uint8_t> *out) {
  FILE *f = std::fopen(path.c_str(), "rb");
  if (f == nullptr)
    return false;
  out->clear();
  uint8_t buf[4096];
  size_t n;
  while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0)
    out->insert(out->end(), buf, buf + n);
  const bool ok = std::ferror(f) == 0;
  std::fclose(f);
  return ok;
}

/// Collect `path` (a file) or the regular, non-hidden files directly inside it (a directory),
/// sorted by name so replay order is identical everywhere.
bool collect(const std::string &path, std::vector<std::string> *files) {
  struct stat st;
  if (stat(path.c_str(), &st) != 0)
    return false;
  if (!S_ISDIR(st.st_mode)) {
    files->push_back(path);
    return true;
  }
  DIR *dir = opendir(path.c_str());
  if (dir == nullptr)
    return false;
  std::vector<std::string> found;
  while (const dirent *e = readdir(dir)) {
    if (e->d_name[0] == '.')
      continue;
    const std::string full = path + "/" + e->d_name;
    struct stat fst;
    if (stat(full.c_str(), &fst) == 0 && S_ISREG(fst.st_mode))
      found.push_back(full);
  }
  closedir(dir);
  std::sort(found.begin(), found.end());
  files->insert(files->end(), found.begin(), found.end());
  return true;
}

int usage(const char *argv0) {
  std::fprintf(stderr,
               "usage: %s [--iterations N] [--seed S] [--max-len N] [--artifact-dir DIR] PATH...\n"
               "       %s --replay-only [--artifact-dir DIR] PATH...\n",
               argv0, argv0);
  return 2;
}

/// A whole decimal number, nothing else: strtoull alone maps "abc" to 0 and "1e5" to 1.
bool parse_number(const char *text, unsigned long long *out) {
  if (text[0] < '0' || text[0] > '9')
    return false;
  char *end = nullptr;
  errno = 0;
  const unsigned long long v = std::strtoull(text, &end, 10);
  if (errno != 0 || *end != '\0')
    return false;
  *out = v;
  return true;
}

}  // namespace

int main(int argc, char **argv) {
  unsigned long long iterations = 100000;
  unsigned long long seed = 1;
  unsigned long long max_len = 4096;
  bool replay_only = false;
  bool iterations_given = false;
  std::vector<std::string> paths;
  for (int i = 1; i < argc; i++) {
    const std::string arg = argv[i];
    const bool has_value = i + 1 < argc;
    if (arg == "--iterations" && has_value) {
      iterations_given = true;
      if (!parse_number(argv[++i], &iterations) || iterations == 0) {
        std::fprintf(stderr, "%s: --iterations needs a positive number, got '%s' (use --replay-only to replay)\n",
                     argv[0], argv[i]);
        return 2;
      }
    } else if (arg == "--replay-only") {
      replay_only = true;
    } else if (arg == "--seed" && has_value) {
      if (!parse_number(argv[++i], &seed))
        return usage(argv[0]);
    } else if (arg == "--max-len" && has_value) {
      if (!parse_number(argv[++i], &max_len) || max_len == 0)
        return usage(argv[0]);
    } else if (arg == "--artifact-dir" && has_value) {
      std::snprintf(g_artifact_dir, sizeof(g_artifact_dir), "%s", argv[++i]);
    } else if (arg.rfind("--", 0) == 0) {
      return usage(argv[0]);
    } else {
      paths.push_back(arg);
    }
  }
  if (paths.empty() || (replay_only && iterations_given))
    return usage(argv[0]);
  if (replay_only)
    iterations = 0;

  const char *name = std::strrchr(argv[0], '/');
  name = name != nullptr ? name + 1 : argv[0];

  std::vector<std::string> files;
  for (const std::string &p : paths) {
    if (!collect(p, &files)) {
      // A typo'd corpus path must not turn into "replayed nothing, exit 0".
      std::fprintf(stderr, "%s: cannot read %s\n", name, p.c_str());
      return 2;
    }
  }
  if (files.empty()) {
    std::fprintf(stderr, "%s: no input files under the given paths\n", name);
    return 2;
  }

  install_crash_hooks();
  const auto start = std::chrono::steady_clock::now();

  std::vector<std::vector<uint8_t>> pool;
  for (const std::string &f : files) {
    std::vector<uint8_t> bytes;
    if (!read_file(f, &bytes)) {
      std::fprintf(stderr, "%s: cannot read %s\n", name, f.c_str());
      return 2;
    }
    run_one(bytes.data(), bytes.size());
    pool.push_back(std::move(bytes));
  }

  Rng rng{seed};
  std::vector<uint8_t> buf;
  for (unsigned long long it = 0; it < iterations; it++) {
    buf = pool[rng.below(pool.size())];
    const size_t rounds = 1 + rng.below(4);
    for (size_t r = 0; r < rounds; r++)
      mutate_once(buf, pool, rng, static_cast<size_t>(max_len));
    run_one(buf.data(), buf.size());
  }

  const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
  std::printf("%s: %zu corpus inputs replayed, %llu mutated inputs (seed %llu), %.2f s\n", name, files.size(),
              iterations, seed, secs);
  // Registration prepends, so reverse for declaration order.
  std::vector<const fuzz::Counter *> counters;
  for (const fuzz::Counter *c = fuzz::counters(); c != nullptr; c = c->next)
    counters.insert(counters.begin(), c);
  int status = 0;
  for (const fuzz::Counter *c : counters) {
    std::printf("  %-32s %llu\n", c->name, c->hits);
    // Only a full run proves reach; replaying a reproducer (--replay-only) need not.
    if (c->hits == 0 && !replay_only) {
      std::fprintf(stderr, "%s: ERROR: the harness never reached %s; the target is not fuzzing what it claims\n", name,
                   c->name);
      status = 3;
    }
  }
  if (counters.empty()) {
    std::fprintf(stderr, "%s: ERROR: the target declares no FUZZ_COUNTER, so reaching its parser is unproven\n", name);
    status = 3;
  }
  std::fflush(stdout);
  return status;
}

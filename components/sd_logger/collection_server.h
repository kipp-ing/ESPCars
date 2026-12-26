#pragma once

/// M6 Phase B — the on-device collection surface (docs/sdlog-collection-design.md §5).
///
/// A private `esp_http_server` instance on its own port, deliberately **not** esphome's
/// `web_server` (§5a): `web_server_base`'s handler API is the Arduino path, what the IDF path
/// exposes to external components is not contractual, and coupling to it would put this component
/// one esphome refactor away from needing a core edit.
///
/// Eight routes: four collection routes and four read-only SD diagnostics for hardware diagnosis.
/// The shape of every collection route is fixed by a client that already exists and is already
/// tested — `script/sdlog_collect.py` and the `FakeDevice`/`_Handler` pair in
/// `tests/sd_logger/test_collect.py`, whose own docstring calls itself "the contract". That is the
/// hazard this file is written against: those tests stay green whatever the firmware does, so a
/// deviation here is invisible everywhere except on a board nobody can collect from.
///
///     GET  /sdlog/index      SEALED chunks only, as JSON. Streamed (chunked) from a compact index snapshot.
///     GET  /sdlog/f/<name>   the bytes. `Range` honoured; 409 for the OPEN file; 404 otherwise.
///     POST /sdlog/done/<n>   the confirm. **Exactly 200**, answered from the index by seq.
///     GET  /sdlog/status     counters. The one route no client reads.
///
/// The five ways to break the collector without breaking anything visible, all of them settled in
/// the code below and each worth re-reading before editing it:
///
///   1. `Content-Length` on a 206 is the length of *that body*, not of the file. The client raises
///      on `got < promised`, so an inflated one makes every successful resume look like a cut
///      connection, permanently. That is also why the chunk body does not use
///      `httpd_resp_send_chunk()` — see `serve_chunk_()`.
///   2. A successful confirm must be exactly `200`. The client tests `status == 200`, not 2xx; a
///      `204` is reported as an error and the chunk is never collected.
///   3. The confirm is answered from the **index by seq**, never from the filesystem: the first
///      confirm renames `.LOG` -> `.UPL`, so a handler that `stat()`s would 404 the retry — which
///      is exactly the case where the first 200 was lost on the wire.
///   4. `Range` may be ignored **only** by answering 200 with the whole file from byte 0. A 206 is
///      a promise that the body starts at the requested offset; answering 206 and sending from 0
///      splices two files into a hybrid that parses clean and verifies clean.
///   5. The index is streamed. At V26's default of 256 entries it is ~25 KB of JSON against a ~10 KB
///      heap budget, and the schema allows 2048.
///
/// Everything here runs on the httpd task, which per §8 may **read** the card and must not mutate
/// it: the confirm posts an intent that `SdLogger::drain_confirms_()` executes on the writer task.
/// Every read of the chunk index goes through the `SdLogger::collection_*()` accessors, which hold
/// the index mutex (§8a) — `CollectionPolicy` itself is a passive data structure that knows nothing
/// about tasks, and `discard()` memmoves its array out from under an unlocked reader.

#include "esphome/core/defines.h"

#ifdef USE_SD_LOGGER_COLLECTION_SERVER

#include "collection_policy.h"
#include "sd_diagnostics.h"

#include <atomic>
#include <cstddef>
#include <cstdint>

#include <esp_http_server.h>

namespace esphome::sd_logger {

class SdLogger;

/// Compact snapshot entries let the handler release the index mutex before writing to the socket.
struct CollectionChunk {
  uint32_t seq;
  uint32_t bytes;
};

struct CollectionIndexCursor {
  uint16_t position{0};
  uint16_t limit{0};
  uint32_t previous_seq{0};
};

struct CollectionIndexPage {
  static constexpr uint16_t CAPACITY = 32;
  CollectionChunk chunks[CAPACITY];
  uint16_t count;
};

/// The IDF HTTP server task has 8 KiB of independent headroom. The committed high-water-mark
/// instrumentation reports 2752 B used after multi-megabyte responses, so stack overflow is not a
/// cause of transfer corruption. Keep the 4 KiB card/socket buffer off the task stack and re-measure if
/// this task's call graph changes.
static constexpr uint32_t SD_LOG_HTTPD_STACK_SIZE = 8192;

/// `SO_SNDTIMEO` on the server's sockets, in whole seconds — `httpd_config_t` takes no finer unit.
/// It is how long a blocked `httpd_send()` can stall the httpd task, and the httpd task is the one
/// holding a read fd on the card, so it is also the floor for the reader-release warning deadline
/// in sd_logger.cpp. Unmount always waits for release, including after that diagnostic deadline.
static constexpr uint32_t SD_LOG_SEND_WAIT_S = 2;

/// Ring fill above which a transfer sleeps before the next card read (§6). "Logging always wins":
/// a collection run must never be able to turn into `dropped_records`.
static constexpr uint8_t SD_LOG_BACKPRESSURE_PERCENT = 50;
/// One sleep, and how many of them a single block may pay. The bound is what keeps backpressure
/// from becoming a cut connection: the client's socket timeout is 10 s, and a gap longer than that
/// between socket writes is indistinguishable from a car that drove away (§10.4). 8 x 5 ms is two
/// orders of magnitude inside it, and the throughput it gives up is throughput the writer needs.
static constexpr uint32_t SD_LOG_BACKPRESSURE_SLEEP_MS = 5;
static constexpr uint8_t SD_LOG_BACKPRESSURE_MAX_SLEEPS = 8;
/// Limits in free DMA-capable internal heap. A transfer holds about 15 KB of it in TCP and WiFi buffers. Measured on
/// the ESP32-C5: started at 24 KB it leaves 9 KB, at 20 KB 5 KB, at 16 KB under 2 KB. A new one is refused below this.
static constexpr size_t SD_LOG_SERVE_MIN_HEAP = 20 * 1024;
/// A running transfer pauses below this. Its buffers drain meanwhile; if the heap stays low for all sleeps, the
/// transfer ends and the client resumes it later.
static constexpr size_t SD_LOG_SEND_MIN_HEAP = 6 * 1024;
static constexpr uint32_t SD_LOG_LOW_HEAP_SLEEP_MS = 50;
static constexpr uint8_t SD_LOG_LOW_HEAP_MAX_SLEEPS = 20;

/// A single card read held longer than this gets a warning with its duration — the same 50 ms
/// threshold the writer uses for write()/fsync (STALL_WARN_US in sd_logger.cpp), so one grep
/// collects both sides of a stall. On the read side the usual cause is not the read itself but the
/// FATFS volume mutex: the writer holds it while sdspi busy-polls a card stall, and this is where
/// the httpd task inherits that wait.
static constexpr int64_t SD_LOG_READ_WARN_US = 50000;

class CollectionServer {
 public:
  explicit CollectionServer(SdLogger *parent) : parent_(parent) {}

  /// Bind and start. On failure logging continues and the main loop retries with backoff.
  bool start(uint16_t port);
  /// Idempotent. Blocks until the httpd task has finished any handler in flight, which is what
  /// makes it safe to call before the writer's own shutdown.
  ///
  /// **Reachable from two tasks**: the main loop (`SdLogger::on_shutdown()`) and the writer task
  /// (`emergency_close_()`, on the `dying_` path a VCC sag or `request_emergency_close()` starts).
  /// Those can overlap — a shutdown during a sag — so the handle is claimed with an atomic exchange
  /// and only the winner calls `httpd_stop()` and frees the block. The loser returns immediately,
  /// which means it returns while a handler may still be running; both callers survive that, and it
  /// is strictly better than the double `httpd_stop()` / double `delete[]` the alternative gives.
  void stop();

  bool running() const { return this->handle_.load(std::memory_order_acquire) != nullptr; }
  uint16_t port() const { return this->port_; }

 protected:
  // The eight routes. `user_ctx` carries the instance, so these stay ordinary members.
  static esp_err_t index_route(httpd_req_t *req);
  static esp_err_t chunk_route(httpd_req_t *req);
  static esp_err_t done_route(httpd_req_t *req);
  static esp_err_t status_route(httpd_req_t *req);
  static esp_err_t fsdebug_route(httpd_req_t *req);
  static esp_err_t raw_route(httpd_req_t *req);
  static esp_err_t chain_route(httpd_req_t *req);
  static esp_err_t spitrace_route(httpd_req_t *req);

  esp_err_t serve_index_(httpd_req_t *req);
  esp_err_t serve_chunk_(httpd_req_t *req);
  esp_err_t serve_done_(httpd_req_t *req);
  esp_err_t serve_status_(httpd_req_t *req);
  esp_err_t serve_fsdebug_(httpd_req_t *req);
  esp_err_t serve_raw_(httpd_req_t *req);
  esp_err_t serve_chain_(httpd_req_t *req);
  esp_err_t serve_spitrace_(httpd_req_t *req);

  /// `httpd_send()` returns a short count like `send()` does, so every raw write loops. `false`
  /// means the peer is gone — the normal end of an abandoned transfer (§10.5), not an error.
  bool send_all_(httpd_req_t *req, const char *buf, size_t len);
  /// §6: hold the card still while the ring drains. Bounded — see the constants above.
  void backpressure_();
  /// Pause while the internal heap is low. False: end the transfer.
  bool wait_for_heap_();

  SdLogger *parent_;
  /// Atomic because `stop()` can be entered from the main loop and the writer task at once; see
  /// there. `httpd_handle_t` is a `void *`, so this is a lock-free word on every target.
  std::atomic<httpd_handle_t> handle_{nullptr};
  StallWarning low_heap_warning_;  // httpd task only
  alignas(4) char block_[SD_LOG_SERVE_BLOCK];
  uint16_t port_{0};
  /// Half the collector's dedup key (§2.4), so it has to be stable across reboots and DHCP leases.
  /// Rendered once at start() rather than per request: it never changes, and JSON-escaping it on
  /// every index request would be work done for a string that came from the node name.
  char device_[40]{};
};

}  // namespace esphome::sd_logger

#endif  // USE_SD_LOGGER_COLLECTION_SERVER

#pragma once

// Pure data-plane logic for the can_gateway component.
//
// This header is deliberately freestanding: no ESPHome and no ESP-IDF includes, so the exact code
// that runs in the RX interrupt on the ESP32-C6 also compiles and runs under a plain host
// toolchain for unit testing. Driver glue (TWAI node bring-up, ISR registration) lives in
// can_gateway.cpp and never in this file.
//
// Concurrency model: single core, both TWAI interrupts at the SAME
// priority. Interrupts run to completion — an ISR can preempt loop code, but nothing preempts an
// ISR. Every structure here is lock-free under exactly that model and additionally uses
// acquire/release atomics where contexts exchange ownership. Plain seqlock/banked payloads
// still require this same-core execution model; atomics alone do not make them multi-core-safe.

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

// Forced inlining for the per-frame hot path: the ISR callbacks in can_gateway.cpp are placed in
// IRAM; these helpers must dissolve into those callers so no fast-path code can end up
// as a flash-resident out-of-line symbol while the cache is disabled (CONFIG_TWAI_ISR_CACHE_SAFE).
#if defined(__GNUC__) || defined(__clang__)
#define CAN_GATEWAY_CORE_INLINE inline __attribute__((always_inline))
#else
#define CAN_GATEWAY_CORE_INLINE inline
#endif

namespace esphome::can_gateway {

/// Controller health, independent of forwarding policy. Read in loop context.
enum class PortHealth : uint8_t { UP, BUS_OFF, NOT_RUNNING, TX_OFF };

constexpr PortHealth port_health(bool running, bool bus_off) {
  return !running ? PortHealth::NOT_RUNNING : (bus_off ? PortHealth::BUS_OFF : PortHealth::UP);
}

inline const char *port_health_str(PortHealth health) {
  switch (health) {
    case PortHealth::UP:
      return "up";
    case PortHealth::BUS_OFF:
      return "bus-off";
    case PortHealth::NOT_RUNNING:
      return "not running (can_gateway port not started)";
    case PortHealth::TX_OFF:
      return "transmit switched off";
  }
  return "unknown";
}

/// Loop-only TX availability; controller failures outrank the transmit switch.
constexpr PortHealth tx_state(PortHealth health, bool tx_enabled) {
  return health != PortHealth::UP ? health : (tx_enabled ? PortHealth::UP : PortHealth::TX_OFF);
}

/// A listen-only port never transmits, so the switch has nothing to gate there: its TX state is its health.
constexpr PortHealth port_tx_state(PortHealth health, bool listen_only, bool tx_enabled) {
  return listen_only ? health : tx_state(health, tx_enabled);
}

enum class InjectRefusal : uint8_t { NONE, WRONG_TASK, CANNOT_TRANSMIT, NOT_RUNNING, TX_OFF, BUS_OFF };

// Unguarded on purpose: this header does not include defines.h, so a
// USE_CAN_GATEWAY_TX_PRIORITY guard here depends on include order (clang-tidy).
// ISO 11898-1 arbitration field: the base ID comes first. At equal base IDs,
// standard data wins at RTR/SRR and standard remote wins at IDE. Within
// extended frames, the extension comes before RTR. Lower rank wins.
CAN_GATEWAY_CORE_INLINE uint32_t tx_arbitration_rank(uint32_t id, bool extended, bool rtr) {
  return extended ? ((id >> 18) << 20) | (1u << 19) | ((id & 0x3FFFFu) << 1) | rtr : (id << 20) | rtr;
}

constexpr InjectRefusal inject_gate(bool on_loop_task, bool can_transmit, bool running, bool tx_enabled, bool bus_off) {
  // Preserve A4's refusal precedence, including NOT_RUNNING before CANNOT_TRANSMIT.
  if (!on_loop_task)
    return InjectRefusal::WRONG_TASK;
  if (!running)
    return InjectRefusal::NOT_RUNNING;
  if (!can_transmit)
    return InjectRefusal::CANNOT_TRANSMIT;
  if (!tx_enabled)
    return InjectRefusal::TX_OFF;
  return bus_off ? InjectRefusal::BUS_OFF : InjectRefusal::NONE;
}

constexpr const char *inject_refusal_str(InjectRefusal refusal) {
  switch (refusal) {
    case InjectRefusal::NONE:
      return "none";
    case InjectRefusal::WRONG_TASK:
      return "inject requires ESPHome main-loop task";
    case InjectRefusal::CANNOT_TRANSMIT:
      return "port cannot transmit";
    case InjectRefusal::NOT_RUNNING:
      return "port not running";
    case InjectRefusal::TX_OFF:
      return "transmit switched off";
    case InjectRefusal::BUS_OFF:
      return "bus off";
  }
  return "unknown";
}

class HealthWatch {
 public:
  enum Edge : uint8_t { NONE, WENT_DOWN, CAME_UP };
  Edge update(PortHealth health) {
    const bool up = health == PortHealth::UP;
    const Edge edge = up == this->up_ ? NONE : (up ? CAME_UP : WENT_DOWN);
    this->up_ = up;
    return edge;
  }
  bool is_up() const { return this->up_; }

 protected:
  bool up_{true};
};

/// Told on the main loop that a port's transmit health changed between up and not-up, so a component may
/// disable its own loop while it has nothing to do. It only says "look again": the listener reads the state.
class PortHealthListener {
 public:
  virtual void on_port_health_edge() = 0;

 protected:
  ~PortHealthListener() = default;
};

/// One port's edge detector and its codegen-sized listener list.
template<size_t N> class PortHealthNotifier {
 public:
  void add(PortHealthListener *listener) {
    if (this->count_ < N)
      this->listeners_[this->count_++] = listener;
  }
  void update(PortHealth health) {
    if (this->watch_.update(health) == HealthWatch::NONE)
      return;
    for (size_t i = 0; i < this->count_; i++)
      this->listeners_[i]->on_port_health_edge();
  }
  /// The up/not-up state the listeners were last told. A listener that sees otherwise must keep looping.
  bool reported_up() const { return this->watch_.is_up(); }

 protected:
  HealthWatch watch_;
  std::array<PortHealthListener *, N> listeners_{};
  size_t count_{0};
};

/// Classic CAN payload limit (ISO 11898-1); CAN FD is out of scope.
static constexpr uint8_t MAX_FRAME_DATA_LEN = 8;
/// Largest valid 11-bit (standard) CAN identifier.
static constexpr uint32_t MAX_STANDARD_ID = 0x7FF;
/// Largest valid 29-bit (extended) CAN identifier.
static constexpr uint32_t MAX_EXTENDED_ID = 0x1FFFFFFF;

/// Returned by SlotPool::acquire() when no slot is free.
static constexpr uint8_t SLOT_NONE = 0xFF;

// ---------------------------------------------------------------------------------------------
// Prepared modifications
// ---------------------------------------------------------------------------------------------

/// One prepared modification: optional ID replacement plus per-byte AND/OR payload patch.
/// The YAML entry {index, value, mask} compiles to and_mask[index] = ~mask,
/// or_value[index] = value & mask, so application is branch-free per byte:
/// byte = (byte & and_mask[i]) | or_value[i].
/// The *shape* (replace_id, new_extended, which masks differ from identity) is fixed at codegen;
/// only the values may be re-staged at runtime through PatchBanks.
struct PatchData {
  uint32_t new_can_id{0};
  bool replace_id{false};
  /// Frame type after an ID replacement (only meaningful when replace_id is set).
  bool new_extended{false};
  uint8_t and_mask[MAX_FRAME_DATA_LEN]{0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
  uint8_t or_value[MAX_FRAME_DATA_LEN]{0, 0, 0, 0, 0, 0, 0, 0};
};

/// Double-banked storage for a runtime-updatable patch (rules with an `id`).
///
/// Writer side (loop context only): stage() returns the inactive bank, copying the active bank
/// into it on the first call of a staging cycle; commit() publishes it by flipping one atomic
/// index with release ordering. Reader side (ISR): active_patch() loads the index exactly once
/// with acquire ordering. Because the ISR never runs concurrently with itself and always runs to
/// completion, a frame observes either the complete old or the complete new patch — never a torn
/// mix — and the fast path takes no lock and never retries.
class PatchBanks {
 public:
  /// ISR side: the currently published patch. Index is read once; the returned reference stays
  /// valid for the whole frame because writers only ever touch the *inactive* bank.
  CAN_GATEWAY_CORE_INLINE const PatchData &active_patch() const {
    return this->banks_[this->active_.load(std::memory_order_acquire)];
  }

  /// Loop side: bank to write staged changes into. First call in a cycle seeds it from the
  /// active bank so partial updates keep the untouched values.
  PatchData &stage() {
    uint8_t active = this->active_.load(std::memory_order_relaxed);
    if (!this->staging_) {
      this->banks_[1 - active] = this->banks_[active];
      this->staging_ = true;
    }
    return this->banks_[1 - active];
  }

  /// Loop side: atomically publish all staged changes. No-op when nothing was staged.
  void commit() {
    if (!this->staging_)
      return;
    uint8_t active = this->active_.load(std::memory_order_relaxed);
    this->active_.store(1 - active, std::memory_order_release);
    this->staging_ = false;
  }

  /// Codegen/setup only (single-threaded): set the initial patch in both banks.
  void init(const PatchData &initial) {
    this->banks_[0] = initial;
    this->banks_[1] = initial;
    this->active_.store(0, std::memory_order_release);
    this->staging_ = false;
  }

 private:
  // Invariant coupling (banks_ vs active_ vs staging_): writers only touch banks_[1 - active_],
  // the ISR only reads banks_[active_]; staging_ belongs to loop context exclusively.
  PatchData banks_[2]{};
  std::atomic<uint8_t> active_{0};
  bool staging_{false};
};

// ---------------------------------------------------------------------------------------------
// E2E: keep a frame's CRC byte valid across a patch
// ---------------------------------------------------------------------------------------------
//
// Many vehicle frames end in a CRC-8 over some payload bytes plus a message counter. A gateway
// that patches such a frame must fix the CRC or the receiver discards the frame. We do NOT
// recompute the CRC from scratch — that needs init, xor-out and any data-ID folded into it,
// which are often undocumented. A CRC is affine over GF(2): for a fixed length n,
// crc(x) = L(x) ^ K, where L is the plain CRC (init 0, xor-out 0) and K depends only on
// init / xor-out / a *leading* data-ID. So for the original payload a and the patched payload b:
//     crc(b) = crc(a) ^ L(a ^ b)
// We correct the received CRC by L of what we changed. Only the polynomial and the covered byte
// range must be known; an unpatched frame keeps its CRC bit-for-bit, and a frame that arrived
// with a wrong CRC stays wrong (a corrupt frame is never laundered). Limits: MSB-first
// (non-reflected) CRC-8 only (e.g. SAE J1850, poly 0x1D), and a data-ID appended AFTER the data
// breaks the identity. The message counter is untouched: it is the sender's, forwarded as received.

/// Plain CRC-8, MSB-first, init 0, no xor-out — the linear part L(x). Runs in the ISR.
CAN_GATEWAY_CORE_INLINE uint8_t crc8_linear(const uint8_t *data, uint8_t len, uint8_t poly) {
  uint8_t crc = 0;
  for (uint8_t i = 0; i < len; i++) {
    crc ^= data[i];
    for (uint8_t b = 0; b < 8; b++)
      crc = (crc & 0x80u) ? static_cast<uint8_t>((crc << 1) ^ poly) : static_cast<uint8_t>(crc << 1);
  }
  return crc;
}

/// crc_index value that means "this rule has no E2E protection".
static constexpr uint8_t E2E_NONE = 0xFF;

/// Per-rule E2E description, fixed at codegen.
struct E2eCrc {
  uint8_t crc_index{E2E_NONE};  ///< payload byte holding the CRC
  uint8_t first{0};             ///< first covered payload byte
  uint8_t last{0};              ///< last covered payload byte (inclusive); crc_index lies outside [first, last]
  uint8_t poly{0x1D};

  CAN_GATEWAY_CORE_INLINE bool enabled() const { return this->crc_index != E2E_NONE; }
};

/// After a patch: fold the change (before ^ after over [first, last]) into the CRC byte. Needs the
/// whole covered range and the CRC byte below dlc; a shorter frame is left as it is. Runs in the ISR.
CAN_GATEWAY_CORE_INLINE void e2e_fix_crc(const E2eCrc &e2e, const uint8_t *before, uint8_t *data, uint8_t dlc) {
  if (!e2e.enabled() || e2e.last >= dlc || e2e.crc_index >= dlc || e2e.first > e2e.last)
    return;
  uint8_t delta[MAX_FRAME_DATA_LEN];
  uint8_t n = static_cast<uint8_t>(e2e.last - e2e.first + 1);
  uint8_t any = 0;
  for (uint8_t i = 0; i < n; i++) {
    delta[i] = static_cast<uint8_t>(before[e2e.first + i] ^ data[e2e.first + i]);
    any |= delta[i];
  }
  if (any == 0)
    return;  // nothing covered changed: the received CRC is already right
  data[e2e.crc_index] ^= crc8_linear(delta, n, e2e.poly);
}

// ---------------------------------------------------------------------------------------------
// Rule table and matching
// ---------------------------------------------------------------------------------------------

/// Rule flag bits (kept in one byte per entry).
static constexpr uint8_t RULE_FLAG_EXTENDED = 1 << 0;   ///< Rule matches 29-bit frames (else 11-bit only).
static constexpr uint8_t RULE_FLAG_CHECK_RTR = 1 << 1;  ///< Rule additionally compares the RTR flag.
static constexpr uint8_t RULE_FLAG_RTR_VALUE = 1 << 2;  ///< Required RTR value when RULE_FLAG_CHECK_RTR.
static constexpr uint8_t RULE_FLAG_DROP = 1 << 3;       ///< action: drop (default is accept).
static constexpr uint8_t RULE_FLAG_HAS_PATCH = 1 << 4;  ///< A modify block is attached.

/// One filter rule, emitted by codegen into a static array.
struct RuleEntry {
  uint32_t match_id;
  uint32_t match_mask;
  uint8_t flags;
  /// Patch used when the rule is not runtime-updatable (banks == nullptr).
  PatchData static_patch{};
  /// Non-null for rules with an `id` (runtime-updatable); points at the RulePatch
  /// handle's banks. Null for plain rules.
  const PatchBanks *banks{nullptr};
  /// CRC repair after the patch (modify.e2e); disabled by default.
  E2eCrc e2e{};

  CAN_GATEWAY_CORE_INLINE bool matches(uint32_t can_id, bool extended, bool rtr) const {
    if (extended != ((this->flags & RULE_FLAG_EXTENDED) != 0))
      return false;
    if ((can_id & this->match_mask) != this->match_id)
      return false;
    if ((this->flags & RULE_FLAG_CHECK_RTR) != 0 && rtr != ((this->flags & RULE_FLAG_RTR_VALUE) != 0))
      return false;
    return true;
  }

  CAN_GATEWAY_CORE_INLINE bool is_drop() const { return (this->flags & RULE_FLAG_DROP) != 0; }
  CAN_GATEWAY_CORE_INLINE bool has_patch() const { return (this->flags & RULE_FLAG_HAS_PATCH) != 0; }

  /// The patch to apply right now: the published bank for updatable rules, the static data
  /// otherwise. Call once per frame (the bank index is read exactly once).
  CAN_GATEWAY_CORE_INLINE const PatchData &effective_patch() const {
    return this->banks != nullptr ? this->banks->active_patch() : this->static_patch;
  }
};

/// A route's compiled rule set. `rules` points into a codegen-emitted static array.
struct RouteTable {
  const RuleEntry *rules{nullptr};
  uint8_t rule_count{0};
  /// default_action: drop — frames matching no rule are dropped (allow-list mode).
  bool default_drop{false};
};

/// Fate of a processed frame, mapped 1:1 onto the route counters it must increment.
enum class FrameAction : uint8_t {
  FORWARD = 0,        ///< Transmit on the destination port (counter: forwarded on success).
  DROP_FILTERED = 1,  ///< Dropped by a rule or the default action (counter: filtered).
};

/// First matching rule in table order, or nullptr when nothing matches (first match wins;
/// standard and extended ID spaces are strictly separate).
CAN_GATEWAY_CORE_INLINE const RuleEntry *match_rule(const RouteTable &table, uint32_t can_id, bool extended, bool rtr) {
  for (uint8_t i = 0; i < table.rule_count; i++) {
    if (table.rules[i].matches(can_id, extended, rtr))
      return &table.rules[i];
  }
  return nullptr;
}

/// Apply a prepared patch in place. Payload bytes are patched only below the
/// frame's DLC and only for data frames — an RTR frame carries no data bytes to patch. DLC never
/// changes.
CAN_GATEWAY_CORE_INLINE void apply_patch(const PatchData &patch, uint32_t &can_id, bool &extended, bool rtr,
                                         uint8_t *data, uint8_t dlc) {
  if (patch.replace_id) {
    can_id = patch.new_can_id;
    extended = patch.new_extended;
  }
  if (rtr)
    return;
  uint8_t limit = dlc < MAX_FRAME_DATA_LEN ? dlc : MAX_FRAME_DATA_LEN;
  for (uint8_t i = 0; i < limit; i++) {
    data[i] = static_cast<uint8_t>((data[i] & patch.and_mask[i]) | patch.or_value[i]);
  }
}

/// Full per-frame decision for one route (match -> drop or patch). Mutates
/// header/payload in place when forwarding. Never allocates, never blocks.
CAN_GATEWAY_CORE_INLINE FrameAction process_frame(const RouteTable &table, uint32_t &can_id, bool &extended, bool rtr,
                                                  uint8_t *data, uint8_t dlc) {
  const RuleEntry *rule = match_rule(table, can_id, extended, rtr);
  if (rule == nullptr)
    return table.default_drop ? FrameAction::DROP_FILTERED : FrameAction::FORWARD;
  if (rule->is_drop())
    return FrameAction::DROP_FILTERED;
  if (rule->has_patch()) {
    if (rule->e2e.enabled() && !rtr) {
      uint8_t before[MAX_FRAME_DATA_LEN];
      uint8_t limit = dlc < MAX_FRAME_DATA_LEN ? dlc : MAX_FRAME_DATA_LEN;
      for (uint8_t i = 0; i < limit; i++)
        before[i] = data[i];
      apply_patch(rule->effective_patch(), can_id, extended, rtr, data, dlc);
      e2e_fix_crc(rule->e2e, before, data, limit);
    } else {
      apply_patch(rule->effective_patch(), can_id, extended, rtr, data, dlc);
    }
  }
  return FrameAction::FORWARD;
}

// ---------------------------------------------------------------------------------------------
// TX slot pools — also used for the per-port inject slots
// ---------------------------------------------------------------------------------------------

/// Occupancy tracker for a static array of TX slots. The slot storage itself (driver frame
/// struct + payload buffer) lives next to this in the component, sized by codegen; the pool only
/// hands out indices, so this logic stays driver-agnostic and host-testable.
///
/// Safe under the single-core model for every combination that occurs: acquire from an RX ISR or
/// from loop context (inject), release from the destination port's on_tx_done ISR. The
/// compare-free exchange makes a loop-context acquire that gets preempted by an ISR still claim
/// atomically; ISRs themselves never race each other (equal priority).
template<uint8_t N> class SlotPool {
  static_assert(N > 0 && N < SLOT_NONE, "slot count must fit the index byte");

 public:
  /// Claim a free slot; returns its index or SLOT_NONE when exhausted (caller sheds the frame
  /// and counts it — never silently).
  CAN_GATEWAY_CORE_INLINE uint8_t acquire() {
    for (uint8_t i = 0; i < N; i++) {
      if (!this->used_[i].load(std::memory_order_relaxed) && !this->used_[i].exchange(1, std::memory_order_acquire)) {
        return i;
      }
    }
    return SLOT_NONE;
  }

  /// Return a slot to the pool (on_tx_done, or immediately after a filter drop).
  CAN_GATEWAY_CORE_INLINE void release(uint8_t index) { this->used_[index].store(0, std::memory_order_release); }

  CAN_GATEWAY_CORE_INLINE bool is_used(uint8_t index) const {
    return this->used_[index].load(std::memory_order_relaxed);
  }

  static constexpr uint8_t capacity() { return N; }

  /// Approximate occupancy for dump_config(); exact only while no ISR is active.
  uint8_t in_use() const {
    uint8_t count = 0;
    for (uint8_t i = 0; i < N; i++) {
      if (this->is_used(i))
        count++;
    }
    return count;
  }

 private:
  std::atomic<uint8_t> used_[N]{};
};

// ---------------------------------------------------------------------------------------------
// Outstanding-TX tracker (bus-off orphan reclamation)
// ---------------------------------------------------------------------------------------------

/// Tracks accepted driver pointers under these contracts, the same in ESP-IDF 5.5.6 and 6.1.1:
///  - HAL v1 (C6/classic ESP32): one mounted frame, FIFO completions. On the C6 bus-off
///    clears TX_BUFF_OCCUPIED without TX0_DONE; recovery replaces p_curr_tx[0]. The
///    halted frame never completes. complete() reclaims older orphans (lazy self-healing),
///    or the loop reclaims the head once per bus-off entry, before it starts recovery.
///    On the classic ESP32, the driver's fix for a lost TX interrupt adds TX0_DONE to the same
///    interrupt, after the state change: on_tx_done(false) pops the frame and the new
///    head is a pointer the driver still queues, so the loop must not reclaim it.
///  - HAL v2 (CAN_GATEWAY_TWAI_FD): up to tx_slot_num mounted frames (HAL limit 8).
///    SETTINGS.TBFBO defaults to 1 and IDF 6.1.1 sets it again: bus-off fails every
///    mounted frame, each with on_tx_done(false). FSM callbacks precede TX callbacks
///    in the ISR. Queued frames remain owned and restart on recovery on BOTH HALs.
///    AllComplete=true therefore forbids eager reclaim and removes only `done`;
///    submission order within a batch is NOT assumed. Earlier entries cannot be
///    inferred to be orphans: missing callbacks retain ownership, visible at idle.
/// Sources (ESP-IDF 6.1.1, pinned in the repo's configs):
/// https://github.com/espressif/esp-idf/blob/v6.1.1/components/esp_driver_twai/esp_twai_onchip.c
/// https://github.com/espressif/esp-idf/blob/v6.1.1/components/esp_hal_twai/twai_hal_v1.c
/// https://github.com/espressif/esp-idf/blob/v6.1.1/components/esp_hal_twai/twai_hal_v2.c
/// https://github.com/espressif/esp-idf/blob/v6.1.1/components/soc/esp32c5/register/soc/twaifd_struct.h
/// CTU CAN FD datasheet v2.7.0 sections 2.9.6 / 2.12.3:
/// https://canbus.pages.fel.cvut.cz/ctucanfd_ip_core/doc/Datasheet.pdf
///
/// Synchronization is the CALLER's job: every call must be mutually exclusive.
/// TWAI ISRs run on the setup core at equal priority; loop calls mask those ISRs.
/// A batch does not add tracker entries: each mounted pointer was already pushed
/// when accepted. The component caps TOTAL mounted + queued at tx_queue_depth,
/// conservatively below the driver's queue + hardware capacity, on both HALs.
template<typename T, uint8_t N, bool AllComplete = false> class OutstandingTracker {
  static_assert(N > 0, "tracker needs capacity");

 public:
  /// Record an accepted hand-off to the driver. Returns false when full (cannot happen when N
  /// covers every slot that can be in flight; callers may treat it as a logic error).
  CAN_GATEWAY_CORE_INLINE bool push(T item) {
    if (this->count_ >= N)
      return false;
    this->items_[(this->head_ + this->count_) % N] = item;
    this->count_++;
    return true;
  }

  /// on_tx_done: pop `done`. On v1 reclaim older orphans via `reclaim(T)` first;
  /// on v2 retain all other entries, even if callbacks arrive out of order.
  /// Returns the number reclaimed. Unknown `done` mutates/reclaims nothing.
  template<typename F> CAN_GATEWAY_CORE_INLINE uint8_t complete(T done, F &&reclaim) {
    const uint8_t depth = this->find_depth_(done);
    if (depth == this->count_)
      return 0;  // not tracked: leave state untouched
    if constexpr (AllComplete) {
      // Remove only done, retaining earlier mounted entries and all queued ones.
      // Move the prefix rather than the queue suffix: within a batch depth < 8.
      for (uint8_t i = depth; i > 0; i--)
        this->items_[(this->head_ + i) % N] = this->items_[(this->head_ + i - 1) % N];
      this->head_ = (this->head_ + 1) % N;
      this->count_--;
      return 0;
    }
    for (uint8_t i = 0; i < depth; i++) {
      reclaim(this->items_[this->head_]);
      this->head_ = (this->head_ + 1) % N;
    }
    this->head_ = (this->head_ + 1) % N;  // pop `done` itself; caller releases it
    this->count_ -= depth + 1;
    return depth;
  }

  /// Check ownership by pointer value before reading the completed slot.
  CAN_GATEWAY_CORE_INLINE bool contains(T item) const { return this->find_depth_(item) != this->count_; }

  /// Inspect the candidate before eager reclaim (owner/pool checks in the component).
  CAN_GATEWAY_CORE_INLINE bool peek_head(T &out) const {
    if (this->count_ == 0)
      return false;
    out = this->items_[this->head_];
    return true;
  }

  /// Eager orphan reclaim while the port is bus-off: pops the halted head, if any. Only valid
  /// while the port state is bus-off and the mounted frame got no completion (see the contract above);
  /// at most once per bus-off entry.
  CAN_GATEWAY_CORE_INLINE bool reclaim_head(T &out) {
    if (AllComplete || this->count_ == 0)
      return false;
    out = this->items_[this->head_];
    this->head_ = (this->head_ + 1) % N;
    this->count_--;
    return true;
  }

  CAN_GATEWAY_CORE_INLINE uint8_t size() const { return this->count_; }

 private:
  CAN_GATEWAY_CORE_INLINE uint8_t find_depth_(T item) const {
    uint8_t depth = 0;
    while (depth < this->count_ && this->items_[(this->head_ + depth) % N] != item)
      depth++;
    return depth;
  }

  // Invariant coupling: items_[head_ .. head_+count_) is the FIFO of in-driver frames, oldest
  // first; mutations are serialized by the caller (see class comment).
  T items_[N]{};
  uint8_t head_{0};
  uint8_t count_{0};
};

// ---------------------------------------------------------------------------------------------
// Counters
// ---------------------------------------------------------------------------------------------

/// Per-route counters. Each is written from exactly one context (the route's RX ISR); the
/// control plane only reads. Monotonic, never reset (Home Assistant handles wrap).
struct RouteCounters {
  std::atomic<uint32_t> forwarded{0};
  std::atomic<uint32_t> filtered{0};
  std::atomic<uint32_t> tx_full{0};
  std::atomic<uint32_t> bus_off{0};
  std::atomic<uint32_t> disabled{0};

  /// Accounting invariant: everything the route ever received.
  uint32_t total() const {
    return this->forwarded.load(std::memory_order_relaxed) + this->filtered.load(std::memory_order_relaxed) +
           this->tx_full.load(std::memory_order_relaxed) + this->bus_off.load(std::memory_order_relaxed) +
           this->disabled.load(std::memory_order_relaxed);
  }
};

/// Per-port counters. injected/bus_err/recoveries: loop context; tx_fail/err_events:
/// that port's ISRs. bus_err is the genuine-fault signal, derived in loop_() from
/// upward TEC/REC movement (a benign arbitration loss leaves TEC/REC untouched, and
/// on the C6 TWAIFD its error flag is indistinguishable from a real one, see
/// handle_error_isr). err_events is the raw count of every reported error event
/// (genuine + benign arbitration loss) -- a bus-activity/contention diagnostic that
/// is expected to climb on any bus the gateway transmits into a lower-id flood.
struct PortCounters {
  std::atomic<uint32_t> injected{0};
  /// Task-context refusals except intentional TX_OFF, including foreign tasks.
  std::atomic<uint32_t> inject_refused{0};
  /// Rejected before task APIs, TX state or logging; ISR writers only.
  std::atomic<uint32_t> inject_isr_refusals{0};
  std::atomic<uint32_t> tx_fail{0};
  std::atomic<uint32_t> bus_err{0};
  std::atomic<uint32_t> err_events{0};
  std::atomic<uint32_t> recoveries{0};
  /// TX ownership diagnostics, never reset. A refused untracked completion increments
  /// both counters; invalid/already-free pool ownership increments only the refusal.
  std::atomic<uint32_t> untracked_completions{0};
  std::atomic<uint32_t> double_release_refusals{0};
  /// Observation (v0.6): frames pushed to the observation ring for the decode /
  /// subscription consumers, and frames shed because the ring was full. Written
  /// only from the RX ISR when a consumer targets the port; zero otherwise.
  std::atomic<uint32_t> observed{0};
  std::atomic<uint32_t> observe_overflow{0};
};

/// Relaxed increment helper — every counter has a single writer context (see above), readers
/// only need eventual visibility.
CAN_GATEWAY_CORE_INLINE void count(std::atomic<uint32_t> &counter) { counter.fetch_add(1, std::memory_order_relaxed); }

// ---------------------------------------------------------------------------------------------
// Snapshot ring — ISR producer, loop consumer, keep-newest
// ---------------------------------------------------------------------------------------------

/// Copy of one received RX frame for the last_frame debug text sensor.
/// Captured before rule filtering: the sensor shows everything the port
/// retrieves off the wire, including frames a rule subsequently drops.
struct FrameSnapshot {
  uint32_t can_id{0};
  uint8_t dlc{0};
  bool extended{false};
  bool rtr{false};
  uint8_t data[MAX_FRAME_DATA_LEN]{};
};

/// Single-producer (ISR) / single-consumer (loop) ring that overwrites the oldest entry when
/// full (the debug sensor wants the newest frame; losing older ones is fine and is
/// counted). Every entry carries a sequence stamp (seqlock style): the producer marks it odd
/// while writing and (ticket * 2 + 2) when complete, so a consumer preempted mid-copy detects
/// the overwrite and retries with the newer head. The producer is wait-free and never reads
/// consumer state. The plain payload copy requires same-core ISR/loop execution; it is NOT
/// a portable concurrent-thread seqlock. Host threads must serialize access (see test_snapshot.cpp).
template<uint8_t N> class SnapshotRing {
  static_assert(N >= 2, "snapshot ring needs at least two entries");

 public:
  /// Producer (ISR): store one snapshot, overwriting the oldest when the ring is full.
  CAN_GATEWAY_CORE_INLINE void push(const FrameSnapshot &snapshot) {
    uint32_t ticket = this->head_.load(std::memory_order_relaxed);
    Entry &entry = this->entries_[ticket % N];
    entry.seq.store(ticket * 2 + 1, std::memory_order_release);  // odd: write in progress
    entry.value = snapshot;
    entry.seq.store(ticket * 2 + 2, std::memory_order_release);  // even: complete for this ticket
    this->head_.store(ticket + 1, std::memory_order_release);
  }

  /// Consumer (loop): copy out the newest snapshot. Returns false when the ring is empty or the
  /// producer outpaces the copy attempts (extremely busy bus — the next throttle tick retries).
  /// Accumulates the number of pushes that were never observed (reported in dump_config).
  bool read_latest(FrameSnapshot &out) {
    for (uint8_t attempt = 0; attempt < 3; attempt++) {
      uint32_t head = this->head_.load(std::memory_order_acquire);
      // Both start at zero. After rollover zero is a valid new head.
      if (head == this->last_seen_)
        return false;  // nothing new since the last drain
      uint32_t ticket = head - 1;
      const Entry &entry = this->entries_[ticket % N];
      uint32_t seq_before = entry.seq.load(std::memory_order_acquire);
      FrameSnapshot copy = entry.value;
      // Seqlock reader fence. The acquire on seq_before keeps the copy from being hoisted above it,
      // but an acquire load orders only what FOLLOWS it — without this fence the non-atomic copy may
      // sink below the seq_after load (compiler or weakly-ordered CPU), and a torn record would then
      // pass validation on the target. Host threads serialize payload access; see test_snapshot.cpp.
      std::atomic_thread_fence(std::memory_order_acquire);
      uint32_t seq_after = entry.seq.load(std::memory_order_relaxed);
      if (seq_before == seq_after && seq_before == ticket * 2 + 2) {
        this->missed_ += (head - this->last_seen_) - 1;
        this->last_seen_ = head;
        out = copy;
        return true;
      }
      // Overwritten mid-copy; retry against the newer head.
    }
    return false;
  }

  /// Pushes the consumer never got to see (loop context only).
  uint32_t missed() const { return this->missed_; }

  /// Total frames ever pushed (loop context diagnostic).
  uint32_t pushed() const { return this->head_.load(std::memory_order_relaxed); }

 private:
  struct Entry {
    std::atomic<uint32_t> seq{0};
    FrameSnapshot value{};
  };

  Entry entries_[N]{};
  std::atomic<uint32_t> head_{0};
  // Consumer-side bookkeeping; loop context only.
  uint32_t last_seen_{0};
  uint32_t missed_{0};
};

// ---------------------------------------------------------------------------------------------
// Bus statistics — ISR producer, loop consumer
// ---------------------------------------------------------------------------------------------

/// Approximate on-wire bit count of one classic CAN frame, for the bus-load
/// statistic. Counts framing + control + CRC + ACK + EOF + IFS: a standard
/// frame is 47 bits + 8*DLC, an extended frame 67 bits + 8*DLC. Bit stuffing is
/// not modeled (worst case adds ~20 % on the stuffed region), so a busy bus with
/// dense payloads reads a few percent low — good enough for a usage gauge, and
/// deliberately branch-poor so it can live in the RX ISR.
CAN_GATEWAY_CORE_INLINE uint32_t estimate_frame_bits(bool extended, bool rtr, uint8_t dlc) {
  // 44 = SOF+ID(11)+control+CRC+ACK+EOF; +20 for the extended-ID fields; +3 IFS.
  uint32_t overhead = extended ? 64u : 44u;
  uint32_t data_bits = rtr ? 0u : 8u * dlc;
  return overhead + data_bits + 3u;
}

/// One tracked CAN ID's arrival statistics. `sum_period_us` accumulates the
/// inter-arrival gaps (wall-clock microseconds, wrap-safe per gap); the loop
/// derives the average period as sum / (count - 1). Kept in microseconds so the
/// ISR never divides and the value is already in the logged unit.
struct IdTimingEntry {
  uint64_t sum_period_us{0};
  uint32_t can_id{0};
  uint32_t count{0};
  uint32_t last_us{0};
  bool extended{false};
};
static_assert(sizeof(IdTimingEntry) == 24, "ID timing entries must stay compact");

/// Per-port table of per-ID arrival timings (opt-in `id_timings`).
/// Single writer: the port's RX ISR calls record() for every received frame.
/// Single reader: the control plane reads size()/entry()/overflow() while the
/// port's interrupts are masked (single-core: the ISR cannot then preempt, so
/// the reader sees no torn 64-bit sum). Entries are append-only: an ID keeps its
/// index for the lifetime of the table, so a reader that captures size() once
/// and walks [0, size) is always consistent even as the ISR appends.
template<uint16_t N> class IdTimingTable {
  static_assert(N > 0, "id-timing table needs capacity");

 public:
  /// ISR: fold one received RX frame into the table (pre-filter, like the
  /// bus-load accounting). `now_us` is a monotonic
  /// wall-clock microsecond stamp (esp_timer_get_time()), which — unlike a CPU
  /// cycle count — keeps advancing while the core idles in WFI. Bounded work: at
  /// most N comparisons, then either an in-place update, an append, or an
  /// overflow tally when the table is full.
  CAN_GATEWAY_CORE_INLINE void record(uint32_t can_id, bool extended, uint32_t now_us) {
    for (uint16_t i = 0; i < this->used_; i++) {
      IdTimingEntry &entry = this->entries_[i];
      if (entry.can_id == can_id && entry.extended == extended) {
        entry.sum_period_us += static_cast<uint32_t>(now_us - entry.last_us);
        entry.last_us = now_us;
        entry.count++;
        return;
      }
    }
    if (this->used_ >= N) {
      this->overflow_++;
      return;
    }
    IdTimingEntry &entry = this->entries_[this->used_];
    entry.can_id = can_id;
    entry.extended = extended;
    entry.count = 1;
    entry.last_us = now_us;
    entry.sum_period_us = 0;
    // Publish the populated entry last: a reader that observes the new size()
    // then reads this index sees fully-written fields (single-core: the store
    // ordering below the ISR is program order, and the reader masks interrupts).
    this->used_++;
  }

  uint16_t size() const { return this->used_; }
  uint32_t overflow() const { return this->overflow_; }
  const IdTimingEntry &entry(uint16_t index) const { return this->entries_[index]; }

 private:
  IdTimingEntry entries_[N]{};
  uint16_t used_{0};
  uint32_t overflow_{0};
};

// ---------------------------------------------------------------------------------------------
// Bus-off recovery backoff — pure schedule, no driver calls
// ---------------------------------------------------------------------------------------------

/// Exponential backoff schedule for bus-off recovery: 100 ms, 200 ms, 400 ms ... capped at
/// 3.2 s. The escalated delay is kept across a completed recovery and resets to the base
/// delay only after the bus has stayed healthy for STABLE_RESET_MS (resetting on every
/// recovery would make a permanently dead bus cycle recover→bus-off at ~5 Hz;
/// it must settle at the cap instead). The component's loop() feeds it wall-clock millis and
/// the port state; it answers "call twai_node_recover() now?". Loop context only.
class RecoveryBackoff {
 public:
  static constexpr uint32_t INITIAL_DELAY_MS = 100;
  static constexpr uint32_t MAX_DELAY_MS = 3200;
  static constexpr uint32_t STABLE_RESET_MS = 10000;

  /// Port just entered bus-off (edge, not level): schedule the next recovery attempt.
  /// Any stable-period measurement in progress is void — the bus was not stable after all.
  void on_bus_off(uint32_t now_ms) {
    this->pending_ = true;
    this->stable_since_valid_ = false;
    this->due_at_ms_ = now_ms + this->delay_ms_;
  }

  /// True exactly once per scheduled attempt, when it is due. The caller then invokes
  /// twai_node_recover(); if the bus stays dead the next on_bus_off() doubles the delay.
  bool should_attempt(uint32_t now_ms) {
    if (!this->pending_ || static_cast<int32_t>(now_ms - this->due_at_ms_) < 0)
      return false;
    this->pending_ = false;
    uint32_t next = this->delay_ms_ * 2;
    this->delay_ms_ = next > MAX_DELAY_MS ? MAX_DELAY_MS : next;
    return true;
  }

  /// Port left bus-off for any non-bus-off state: recovery completed. The escalated delay is kept;
  /// the stable-period clock starts now.
  void on_recovered(uint32_t now_ms) {
    this->pending_ = false;
    this->stable_since_ms_ = now_ms;
    this->stable_since_valid_ = true;
  }

  /// Called from loop() while the port is healthy: once the bus has been stable for
  /// STABLE_RESET_MS since the last recovery, the schedule resets to the base delay.
  void on_stable_tick(uint32_t now_ms) {
    if (this->stable_since_valid_ && now_ms - this->stable_since_ms_ >= STABLE_RESET_MS) {
      this->delay_ms_ = INITIAL_DELAY_MS;
      this->stable_since_valid_ = false;
    }
  }

  uint32_t current_delay_ms() const { return this->delay_ms_; }
  bool pending() const { return this->pending_; }

 private:
  uint32_t delay_ms_{INITIAL_DELAY_MS};
  uint32_t due_at_ms_{0};
  uint32_t stable_since_ms_{0};
  bool pending_{false};
  bool stable_since_valid_{false};
};

// ---------------------------------------------------------------------------------------------
// Observation plane (v0.6) — deliver received frames to the application
// ---------------------------------------------------------------------------------------------
//
// One-directional bridge from the RX ISR to loop context, so the application can *read* frames
// (single-bus node, bulk signal decode, or a C++ transport layer). It adds a bounded, constant
// amount of work to the RX ISR (N7): one membership test (SubscribedSet::contains, a binary
// search) plus, on a hit, one ring-slot write (ObserveRing::push). It never allocates after
// setup (N8) and is compiled out entirely when no consumer targets a port (B26).

/// Non-owning view of a received frame, valid only for the duration of a subscriber callback
/// (spec §9 interface contract). Points at loop-owned storage; the subscriber must copy anything
/// it needs to keep.
struct FrameView {
  uint32_t can_id;
  const uint8_t *data;
  uint8_t dlc;
  bool extended;
  bool rtr;
#ifdef USE_CAN_GATEWAY_OBSERVE_TIMESTAMPS
  uint32_t t_us;
#endif
};

/// One captured frame in the observation ring (A13): header + full payload.
/// Captured pre-filter and pre-patch, so the application sees the wire, not the routed result.
struct FrameRecord {
  uint32_t can_id{0};
  uint8_t data[MAX_FRAME_DATA_LEN]{};
  uint8_t dlc{0};
  bool extended{false};
  bool rtr{false};
  uint8_t reserved{0};  // pad to a round 16 bytes
#ifdef USE_CAN_GATEWAY_OBSERVE_TIMESTAMPS
  uint32_t t_us{0};  ///< Same clock and wrap as TapRecord::t_us.
#endif
};
#ifdef USE_CAN_GATEWAY_OBSERVE_TIMESTAMPS
static_assert(sizeof(FrameRecord) == 20, "Timestamped FrameRecord must be 20 bytes");
#else
static_assert(sizeof(FrameRecord) == 16, "FrameRecord must stay a compact 16 bytes");
#endif

/// One captured frame for a datalogger tap (sd_logger spec D1). Includes the source port and
/// an ISR timestamp independent of the writer task's latency.
///
/// 20 bytes, and the static_assert holds it there: at the design load (90% of 500 kbps on two
/// segments, ~7200 frames/s) every byte is ~7 KB/s of ring bandwidth.
struct TapRecord {
  uint32_t t_us{0};  ///< esp_timer_get_time() truncated to 32 bits: wraps every ~71 min, which
                     ///< the reader stitches from the monotonic sequence of records.
  uint32_t can_id{0};
  uint8_t data[MAX_FRAME_DATA_LEN]{};
  uint8_t dlc{0};
  uint8_t flags{0};     ///< bit0 extended, bit1 rtr, bit2 shed (dropped pre-forward), bit3 tx
                        ///< (this node transmitted)
  uint8_t source{0};    ///< producer id: gateway port index for S2, or a linbus/user id (S1/S3)
  uint8_t reserved{0};  ///< nonzero sd_rec sample tag in profiling builds
};
static_assert(sizeof(TapRecord) == 20, "TapRecord must stay a compact 20 bytes");

#ifdef ESPCARS_SD_LATENCY
static constexpr uint8_t SD_RECORD_LATENCY_ENDPOINT = 2;
static constexpr uint8_t SD_RECORD_SAMPLE_INTERVAL = 16;

class TapLatencySampler {
 public:
  CAN_GATEWAY_CORE_INLINE uint8_t next_tag() {
    if (++this->frames_ != SD_RECORD_SAMPLE_INTERVAL)
      return 0;
    this->frames_ = 0;
    // Skip the entire first group of 16 at wrap, preserving slot order.
    if (++this->tag_ == 0)
      this->tag_ = 16;
    return this->tag_;
  }

 private:
  uint8_t frames_{0};
  uint8_t tag_{15};
};

CAN_GATEWAY_CORE_INLINE uint32_t tap_latency_key(uint32_t t_us, uint8_t tag) { return (t_us << 8) | tag; }
#endif

/// Bit positions in TapRecord::flags. Kept next to the struct so the writer and the ISR producer
/// cannot drift apart on the encoding.
static constexpr uint8_t TAP_FLAG_EXTENDED = 0x01;
static constexpr uint8_t TAP_FLAG_RTR = 0x02;
static constexpr uint8_t TAP_FLAG_SHED = 0x04;
static constexpr uint8_t TAP_FLAG_TX = 0x08;

/// Single-producer / single-consumer bounded FIFO of frame records (A13).
///
/// Unlike SnapshotRing (keep-newest, for a debug sensor), this preserves arrival order and sheds
/// the NEWEST record on overflow (B22): a stalled loop must never build an unbounded backlog of
/// stale frames delivered late. Lock-free under the single-core model (the ISR produces, the loop
/// consumes, ISRs run to completion); acquire/release atomics keep it correct on the host too.
/// head_/tail_ are free-running counters; their difference is the occupancy (always <= N, so the
/// unsigned subtraction never wraps meaningfully). Non-power-of-two depths use separate physical
/// indices: reducing a wrapped uint32_t ticket modulo N would revisit unread slots at rollover.
/// RecordT is templated so the datalogger tap (TapRecord) reuses this exact queue rather than
/// growing a second copy of a concurrency contract that took a real-thread host test to get right.
/// Each instance has exactly one producer: the RX ISR uses one instance and the TX-completion ISR
/// uses another. Sharing an instance between those ISRs would tear records: push() deliberately
/// makes its slot write and tail publication a single-producer operation.
/// It defaults to FrameRecord, so every existing ObserveRing<N> is unchanged.
template<uint16_t N, typename RecordT = FrameRecord> class ObserveRing {
  static_assert(N >= 2, "observation ring needs at least two slots");

 public:
  using Record = RecordT;

  /// Producer (ISR): enqueue one record. Returns false and mutates nothing when the ring is full,
  /// so the caller counts observe_overflow and drops the newest frame (B22). Never overwrites an
  /// unread record.
  CAN_GATEWAY_CORE_INLINE bool push(const RecordT &record) {
    uint32_t tail = this->tail_.load(std::memory_order_relaxed);
    uint32_t head = this->head_.load(std::memory_order_acquire);
    if (tail - head >= N)
      return false;  // full
    if constexpr ((N & (N - 1)) == 0) {
      this->entries_[tail % N] = record;
    } else {
      uint16_t index = this->write_index_;
      this->write_index_ = index == N - 1 ? 0 : index + 1;
      this->entries_[index] = record;
    }
    this->tail_.store(tail + 1, std::memory_order_release);
    return true;
  }

  /// Consumer: copy the oldest record into `out` without dequeuing it. Returns false when empty.
  /// The slot stays owned by the consumer until commit().
  bool peek(RecordT &out) const {
    uint32_t head = this->head_.load(std::memory_order_relaxed);
    uint32_t tail = this->tail_.load(std::memory_order_acquire);
    if (head == tail)
      return false;
    if constexpr ((N & (N - 1)) == 0) {
      out = this->entries_[head % N];
    } else {
      out = this->entries_[this->read_index_];
    }
    return true;
  }

  /// Consumer: dequeue the record the last successful peek() returned; only valid after one. The
  /// slot is freed for the producer as soon as head_ advances, so the copy-out happens first.
  void commit() {
    if constexpr ((N & (N - 1)) != 0)
      this->read_index_ = this->read_index_ == N - 1 ? 0 : this->read_index_ + 1;
    this->head_.store(this->head_.load(std::memory_order_relaxed) + 1, std::memory_order_release);
  }

  /// Consumer: dequeue the oldest record into `out`. Returns false when empty.
  bool pop(RecordT &out) {
    if (!this->peek(out))
      return false;
    this->commit();
    return true;
  }

  bool empty() const {
    return this->head_.load(std::memory_order_relaxed) == this->tail_.load(std::memory_order_acquire);
  }
  /// Occupancy (loop-context diagnostic; approximate while the ISR produces).
  uint16_t size() const {
    return static_cast<uint16_t>(this->tail_.load(std::memory_order_acquire) -
                                 this->head_.load(std::memory_order_relaxed));
  }
  static constexpr uint16_t capacity() { return N; }

 private:
  RecordT entries_[N]{};
  std::atomic<uint32_t> head_{0};  // consumer index (loop)
  std::atomic<uint32_t> tail_{0};  // producer index (ISR)
  uint16_t read_index_{0};         // consumer-owned physical index (non-power-of-two N only)
  uint16_t write_index_{0};        // producer-owned physical index (non-power-of-two N only)
};

/// Sorted set of subscribed (can_id, extended) keys for the RX ISR's membership test (A14/N7).
/// Keys pack the frame type into the low bit — (can_id << 1) | extended — so 11-bit and 29-bit
/// IDs stay distinct (a decode entry or subscriber names one frame type). Built once at setup
/// (insert keeps the array sorted and unique); the ISR calls contains(), a bounded binary search
/// over <= N keys — the only per-frame cost observation adds to the fast path. No division or
/// modulo (both bounds move by shifts), so the search stays a handful of IRAM-resident branches.
template<uint16_t N> class SubscribedSet {
  static_assert(N > 0, "subscribed set needs capacity");

 public:
  static CAN_GATEWAY_CORE_INLINE uint32_t key_of(uint32_t can_id, bool extended) {
    return (can_id << 1) | (extended ? 1u : 0u);
  }

  /// Setup only: insert one (can_id, extended). Keeps the array sorted and de-duplicated. Returns
  /// false only when full (> N distinct IDs); the caller then logs and drops the surplus.
  bool insert(uint32_t can_id, bool extended) {
    uint32_t key = key_of(can_id, extended);
    uint16_t lo = 0;
    uint16_t hi = this->count_;
    while (lo < hi) {
      uint16_t mid = (lo + hi) >> 1;
      if (this->keys_[mid] < key) {
        lo = mid + 1;
      } else {
        hi = mid;
      }
    }
    if (lo < this->count_ && this->keys_[lo] == key)
      return true;  // already present
    if (this->count_ >= N)
      return false;  // full
    for (uint16_t i = this->count_; i > lo; i--)
      this->keys_[i] = this->keys_[i - 1];
    this->keys_[lo] = key;
    this->count_++;
    return true;
  }

  /// ISR: is this frame's (id, extended) subscribed? Bounded binary search (the N7 cost).
  CAN_GATEWAY_CORE_INLINE bool contains(uint32_t can_id, bool extended) const {
    uint32_t key = key_of(can_id, extended);
    uint16_t lo = 0;
    uint16_t hi = this->count_;
    while (lo < hi) {
      uint16_t mid = (lo + hi) >> 1;
      uint32_t probe = this->keys_[mid];
      if (probe < key) {
        lo = mid + 1;
      } else if (probe > key) {
        hi = mid;
      } else {
        return true;
      }
    }
    return false;
  }

  uint16_t size() const { return this->count_; }
  static constexpr uint16_t capacity() { return N; }

 private:
  uint32_t keys_[N]{};
  uint16_t count_{0};
};

/// One frame subscriber: a callback plus the key it matches (or "all frames"). The callback is a
/// plain function pointer + context, not a std::function, so the registry stays pure (host-
/// testable), allocation-free, and pointer-sized. Object consumers (decode sensors, the transport
/// layer) pass a static trampoline that recovers themselves from ctx — the project's forwarder
/// convention, zero heap.
using FrameCallbackFn = void (*)(void *ctx, const FrameView &view);

struct FrameSubscriber {
  uint32_t can_id{0};
  bool extended{false};
  bool all{false};  ///< subscribe_all(): matches every frame, ignores can_id/extended.
  FrameCallbackFn fn{nullptr};
  void *ctx{nullptr};

  CAN_GATEWAY_CORE_INLINE bool matches(uint32_t id, bool ext) const {
    return this->all || (this->can_id == id && this->extended == ext);
  }
};

/// Dispatch one record to every matching subscriber in registration order (A14/B24). Loop context
/// only. Each callback gets a non-owning FrameView valid just for the call. `subs` is the
/// registration-ordered array; a linear scan keeps ordering trivial and, since the ISR already
/// filtered to subscribed IDs, only frames a consumer wants ever reach here.
inline void dispatch_record(const FrameSubscriber *subs, uint16_t count, const FrameRecord &record) {
  FrameView view{
      record.can_id, record.data, record.dlc, record.extended, record.rtr,
#ifdef USE_CAN_GATEWAY_OBSERVE_TIMESTAMPS
      record.t_us,
#endif
  };
  for (uint16_t i = 0; i < count; i++) {
    if (subs[i].matches(record.can_id, record.extended))
      subs[i].fn(subs[i].ctx, view);
  }
}

// ---------------------------------------------------------------------------------------------
// Signal decode (v0.6) — extract a raw integer from a CAN payload
// ---------------------------------------------------------------------------------------------
//
// Byte-aligned and bit-level forms, both bounded to 32 bits (either byte order; the Motorola
// bit-level form is extract_bits_be() below). Signals wider than 32 bits are deferred (spec).
// Pure and branch-poor; the decode sensor calls these from loop context, not the ISR.

/// Byte-aligned extraction: `byte_len` bytes (1-4) starting at `byte_offset`, assembled either
/// little-endian (Intel, LSB first) or big-endian (Motorola, MSB first). Reads only within the
/// frame's `dlc`; bytes at or beyond dlc read as 0 (the decode sensor checks presence first).
CAN_GATEWAY_CORE_INLINE uint32_t extract_bytes(const uint8_t *data, uint8_t dlc, uint8_t byte_offset, uint8_t byte_len,
                                               bool big_endian) {
  uint32_t value = 0;
  for (uint8_t i = 0; i < byte_len; i++) {
    uint8_t index = static_cast<uint8_t>(byte_offset + i);
    uint8_t byte = index < dlc ? data[index] : 0;
    if (big_endian) {
      value = (value << 8) | byte;
    } else {
      value |= static_cast<uint32_t>(byte) << (8 * i);
    }
  }
  return value;
}

/// Bit-level extraction: `bit_len` bits (1-32) starting at `bit_offset`, using little-endian
/// (Intel) bit numbering — the 8 payload bytes form a 64-bit little-endian word and the field is
/// the bits [bit_offset, bit_offset + bit_len). The Motorola ordering is extract_bits_be().
/// Bytes beyond dlc contribute 0.
CAN_GATEWAY_CORE_INLINE uint32_t extract_bits(const uint8_t *data, uint8_t dlc, uint8_t bit_offset, uint8_t bit_len) {
  uint64_t word = 0;
  uint8_t limit = dlc < MAX_FRAME_DATA_LEN ? dlc : MAX_FRAME_DATA_LEN;
  for (uint8_t i = 0; i < limit; i++)
    word |= static_cast<uint64_t>(data[i]) << (8 * i);
  uint64_t mask = bit_len >= 64 ? ~0ull : ((1ull << bit_len) - 1);
  return static_cast<uint32_t>((word >> bit_offset) & mask);
}

// ---------------------------------------------------------------------------------------------
// Bit-level signal geometry — Intel and Motorola, shared by decode and the signal patch
// ---------------------------------------------------------------------------------------------
//
// A bit-level signal is (start_bit, bit_len, big_endian) exactly as a DBC writes it:
//   - Intel (`@1`, little-endian): start_bit is the LSB; the field is the bits
//     [start_bit, start_bit + bit_len) of the payload read as a 64-bit little-endian word.
//   - Motorola (`@0`, big-endian): start_bit is the MSB in DBC "sawtooth" numbering (bit b of
//     byte B is 8*B + b). Walking from the MSB towards the LSB goes down within a byte and then
//     continues at bit 7 of the NEXT byte — so a 13-bit signal with start_bit 4 occupies byte 0
//     bits 4..0 and byte 1 bits 7..0, LSB at byte 1 bit 0.
// Both are bounded to 32 bits. A field that would leave the 8-byte payload is rejected at config
// time (validate_signal_position); at runtime such bits are skipped, never read or written.
// Loop context only (decode sensors, set_signal) — not on the ISR path.

/// Call fn(byte, bit, k) for every bit of the field, k = significance (0 = LSB). Intel visits
/// LSB→MSB, Motorola MSB→LSB; callers must not depend on the order. Bits past byte 7 are skipped.
template<typename F> inline void for_each_signal_bit(uint8_t start_bit, uint8_t bit_len, bool big_endian, F &&fn) {
  if (bit_len == 0 || bit_len > 32)
    return;
  if (!big_endian) {
    for (uint8_t k = 0; k < bit_len; k++) {
      uint16_t pos = static_cast<uint16_t>(start_bit + k);
      if (pos >= 64)
        return;
      fn(static_cast<uint8_t>(pos >> 3), static_cast<uint8_t>(pos & 7), k);
    }
    return;
  }
  uint8_t byte = start_bit >> 3;
  uint8_t bit = start_bit & 7;
  for (uint8_t step = 0; step < bit_len; step++) {
    if (byte >= MAX_FRAME_DATA_LEN)
      return;
    fn(byte, bit, static_cast<uint8_t>(bit_len - 1 - step));
    if (bit == 0) {
      bit = 7;
      byte++;
    } else {
      bit--;
    }
  }
}

/// Does the field lie entirely inside an 8-byte payload? (Mirrors the config-time check.)
inline bool signal_fits_frame(uint8_t start_bit, uint8_t bit_len, bool big_endian) {
  if (bit_len == 0 || bit_len > 32 || start_bit >= 64)
    return false;
  uint8_t visited = 0;
  for_each_signal_bit(start_bit, bit_len, big_endian, [&visited](uint8_t, uint8_t, uint8_t) { visited++; });
  return visited == bit_len;
}

/// Motorola bit-level extraction (see the geometry note above). Bytes at or beyond dlc read as 0,
/// like extract_bits().
inline uint32_t extract_bits_be(const uint8_t *data, uint8_t dlc, uint8_t start_bit, uint8_t bit_len) {
  uint32_t value = 0;
  for_each_signal_bit(start_bit, bit_len, true, [&](uint8_t byte, uint8_t bit, uint8_t k) {
    if (byte < dlc && ((data[byte] >> bit) & 1u))
      value |= 1u << k;
  });
  return value;
}

/// The payload bits the field covers (mask[i] bit b set = byte i bit b belongs to it) and the
/// field's bits for `raw` (raw truncated to bit_len). OR-accumulates into both 8-byte arrays, so
/// several fields can be collected into one pair.
inline void signal_encode(uint8_t start_bit, uint8_t bit_len, bool big_endian, uint32_t raw, uint8_t *mask,
                          uint8_t *bits) {
  for_each_signal_bit(start_bit, bit_len, big_endian, [&](uint8_t byte, uint8_t bit, uint8_t k) {
    uint8_t b = static_cast<uint8_t>(1u << bit);
    mask[byte] |= b;
    if ((raw >> k) & 1u)
      bits[byte] |= b;
  });
}

/// Physical value -> raw field bits for a `bit_len`-bit field (1-32): raw = round((value -
/// offset) / factor), saturated to the field's range (two's complement when is_signed) and
/// masked to bit_len. factor 0 is treated as 1 (config rejects it). Loop context (set_signal).
inline uint32_t physical_to_raw(double value, double factor, double offset, uint8_t bit_len, bool is_signed) {
  if (bit_len == 0)
    return 0;
  if (bit_len > 32)
    bit_len = 32;
  double scaled = (value - offset) / (factor != 0.0 ? factor : 1.0);
  double span = static_cast<double>(1ull << bit_len);
  double lo = is_signed ? -span / 2 : 0.0;
  double hi = is_signed ? span / 2 - 1 : span - 1;
  // Saturate first (also maps NaN to lo), so the rounding cast below stays in range.
  if (!(scaled >= lo))
    scaled = lo;
  if (scaled > hi)
    scaled = hi;
  // Round half away from zero.
  // SetSignalAction::play() calls this only in loop context. After saturation, scaled is in
  // [-2^31, 2^31-1] (signed) or [0, 2^32-1] (unsigned); each cast sees a nonnegative magnitude.
  // Keep the addition's double rounding immediately below a half (e.g. 0.5 - 2^-54 becomes 1).
  // NOLINTNEXTLINE(bugprone-incorrect-roundings) -- Preserve half-edge results and unsigned range beyond 32-bit long.
  int64_t rounded = scaled < 0 ? -static_cast<int64_t>(-scaled + 0.5) : static_cast<int64_t>(scaled + 0.5);
  if (rounded > static_cast<int64_t>(hi))
    rounded = static_cast<int64_t>(hi);
  if (rounded < static_cast<int64_t>(lo))
    rounded = static_cast<int64_t>(lo);
  uint64_t width_mask = (1ull << bit_len) - 1ull;
  return static_cast<uint32_t>(static_cast<uint64_t>(rounded) & width_mask);
}

/// Sign-extend a `width`-bit raw value (1-32 bits) to a signed 32-bit integer. Unsigned callers
/// skip this and reinterpret the raw bits directly.
CAN_GATEWAY_CORE_INLINE int32_t sign_extend(uint32_t raw, uint8_t width) {
  if (width >= 32)
    return static_cast<int32_t>(raw);
  // The sole production caller, CanGatewayDecodeSensor::on_frame(), uses schema-validated
  // bit_length (1-32) or 8 * length (length 1-4); defaults are length 1, byte mode.
  // NOLINTNEXTLINE(clang-analyzer-core.BitwiseShift) -- Width is 1-31 here; schema/codegen cannot supply zero.
  uint32_t sign_bit = 1u << (width - 1);
  if (raw & sign_bit)
    return static_cast<int32_t>(raw | (~0u << width));
  return static_cast<int32_t>(raw);
}

/// How a signal marks "signal not available" (SNA), the DBC convention for a reading that does
/// not exist right now — sensor asleep, ECU not reporting, value not yet valid. Without this the
/// reserved raw value decodes as a confident number: a 10-bit state-of-charge field at SNA
/// publishes 1023, i.e. "102.3 %".
///
/// NONE is the default and is bit-for-bit the pre-SNA behavior: every raw value is a reading.
/// ALL_ONES is the dominant convention — in a real 165-message HV-battery DBC, all 377 SNA
/// entries in its VAL_ tables are all-ones for the signal's own bit width (a 2-bit signal uses
/// raw 3, a 10-bit signal raw 1023) and none is anything else. EXPLICIT is the escape hatch for
/// the DBC that reserves some other raw value.
enum class SnaMode : uint8_t { NONE = 0, ALL_ONES = 1, EXPLICIT = 2 };

/// The all-ones raw value of a `width`-bit field (1-32 bits). Width 32 is answered literally:
/// `1u << 32` is undefined behavior, not 0.
CAN_GATEWAY_CORE_INLINE uint32_t width_all_ones(uint8_t width) {
  return width >= 32 ? 0xFFFFFFFFu : ((1u << width) - 1u);
}

/// Is this field value the configured SNA marker? Deliberately tested on the RAW extracted value,
/// before sign_extend() and before any ESPHome `filters:`: a signed 8-bit signal at SNA is raw
/// 0xFF, which sign-extends to -1 — a perfectly plausible reading that no later stage can tell
/// apart from the real thing. The width is the signal's own (`bit_length`, or 8 * byte length),
/// so the same raw 0xFF is SNA in an 8-bit field and a plain 255 in a 16-bit one.
CAN_GATEWAY_CORE_INLINE bool raw_is_sna(uint32_t raw, uint8_t width, SnaMode mode, uint32_t sna_raw) {
  switch (mode) {
    case SnaMode::ALL_ONES:
      return raw == width_all_ones(width);
    case SnaMode::EXPLICIT:
      return raw == sna_raw;
    case SnaMode::NONE:
    default:
      return false;
  }
}

}  // namespace esphome::can_gateway

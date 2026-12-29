#pragma once

#ifdef USE_ESP32

#include "gateway_core.h"

#include "esphome/core/automation.h"
#include "esphome/core/component.h"
#include "esphome/core/defines.h"
#include "esphome/core/helpers.h"

#ifdef USE_BINARY_SENSOR
#include "esphome/components/binary_sensor/binary_sensor.h"
#endif
#ifdef USE_SENSOR
#include "esphome/components/sensor/sensor.h"
#endif
#ifdef USE_SWITCH
#include "esphome/components/switch/switch.h"
#endif
#ifdef USE_TEXT_SENSOR
#include "esphome/components/text_sensor/text_sensor.h"
#endif

#include <soc/soc_caps.h>
#include <esp_twai.h>
#include <esp_twai_onchip.h>
#include <esp_twai_types.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>
#if defined(USE_CAN_GATEWAY_ID_STATS) || defined(USE_CAN_GATEWAY_LOG_TAP) || defined(USE_CAN_GATEWAY_ISR_HOOK) || \
    defined(USE_CAN_GATEWAY_OBSERVE_TIMESTAMPS) || defined(USE_CAN_GATEWAY_OBSERVE_TX)
#include <esp_timer.h>
#endif

// Codegen-sized static pools: esphome/core/defines.h carries the
// static-analysis defaults, __init__.py emits the real values via add_define().

// Derived here, never emitted by codegen: true when at least one non-forwarding
// consumer of a received frame is compiled in (bus-load / per-ID statistics,
// the last_frame snapshot ring, the observation ring). The RX tap block and the
// staging receive that feeds it on the shed path exist only in that case; with
// none of them built in, a shed frame has nowhere to go and is left to the
// driver, exactly as before.
#if defined(USE_CAN_GATEWAY_STATS) || defined(USE_CAN_GATEWAY_SNAPSHOT) || defined(USE_CAN_GATEWAY_OBSERVE) || \
    defined(USE_CAN_GATEWAY_LOG_TAP) || defined(USE_CAN_GATEWAY_ISR_HOOK)
#define CAN_GATEWAY_HAS_RX_TAPS
#endif

// The TWAI-FD controller and HAL v2 (ESP32-C5). ESP-IDF 6 renamed the capability: testing the old name
// alone would build the HAL v1 path for the C5 without an error (#326).
#if (defined(SOC_TWAI_SUPPORT_FD) && SOC_TWAI_SUPPORT_FD) || (defined(SOC_TWAI_FD_SUPPORTED) && SOC_TWAI_FD_SUPPORTED)
#define CAN_GATEWAY_TWAI_FD
#endif
#if defined(USE_ESP32_VARIANT_ESP32C5) && !defined(CAN_GATEWAY_TWAI_FD)
#error "can_gateway: the ESP32-C5 needs the TWAI-FD path; this ESP-IDF names the capability differently"
#endif

// TWAI-FD HAL (v2) only: twai_node_enable() blocks until RXD has been idle. On v1 it only leaves
// reset mode and never waits, so none of the waiting-port code is built there.
#ifdef CAN_GATEWAY_TWAI_FD
#define CAN_GATEWAY_ENABLE_WAITS_FOR_BUS
#endif

namespace esphome::can_gateway {

class CanGateway;
class GatewayPort;
class GatewayRoute;

#ifdef USE_CAN_GATEWAY_ISR_HOOK
/// Direct RX-ISR frame sink. For an RTR frame `data` is undefined (the driver copies no bytes): read `dlc` only.
/// The consumer's Python emits USE_CAN_GATEWAY_ISR_HOOK with cg.add_define(); this is
/// intentionally not an ESPHome-core define or a YAML option.
using IsrFrameHook = void (*)(void *ctx, uint32_t t_us, uint32_t can_id, bool extended, bool rtr, uint8_t dlc,
                              const uint8_t *data);
#endif

// Contract-level rule flag bits emitted by codegen (see the symbol contract in
// __init__.py). Bits 0-4 are identical to the core RULE_FLAG_* bits and pass
// straight into RuleEntry::flags; bits 5-6 are consumed by add_rule() when it
// builds the prepared PatchData.
static constexpr uint8_t RULE_FLAG_OUT_EXT = 1 << 5;     ///< Frame type after modification.
static constexpr uint8_t RULE_FLAG_REPLACE_ID = 1 << 6;  ///< Modification rewrites ID / frame type.

/// One TX slot: the driver frame plus its payload storage. The driver TX queue
/// keeps a *pointer* to `frame` until on_tx_done, so slots live in static
/// arrays owned by the route (forwarding) or the port (inject).
/// `route`/`port`/`index` let the destination port's on_tx_done ISR return the
/// slot to the right pool.
struct TxSlot {
  twai_frame_t frame{};
  uint8_t payload[MAX_FRAME_DATA_LEN]{};
  GatewayRoute *route{nullptr};  // owning route (forward slots), or ...
  GatewayPort *port{nullptr};    // ... owning port (inject slots)
  uint8_t index{0};
#ifdef ESPT_LATENCY
  uint32_t latency_key{0};
#endif
};

/// Runtime-updatable patch handle for rules with an `id`.
/// set_byte()/set_can_id()/set_signal() stage into the inactive bank; commit()
/// publishes atomically. Writers enforce the task captured by codegen init_()
/// (the ESPHome main-loop task) and refuse ISR callers. The ISR refusal is a
/// backstop, not IRAM safety: the writers live in flash, so an ISR hook must
/// still not call them. Config validation guarantees only declared entries are
/// touched, and the byte's codegen-fixed mask is re-applied on every stage.
///
/// set_signal() is the one writer that changes the mask at runtime: a declared
/// `modify.signals` field can be switched between "stamp this value" and
/// "pass the original bits through". It can never reach beyond the bits the
/// rule declared at codegen (declared_), so a runtime value cannot widen what
/// the rule may touch.
class RulePatch {
 public:
  void set_byte(uint8_t index, uint8_t value) {
    if (!this->writer_context_() || index >= MAX_FRAME_DATA_LEN)
      return;
    PatchData &staged = this->banks_.stage();
    staged.or_value[index] = value & static_cast<uint8_t>(~staged.and_mask[index]);
  }
  /// Stamp `raw` into a declared signal field (enabled) or restore pass-through
  /// for it (!enabled). Returns false when part of the field was not declared by
  /// the rule, or the caller is outside the loop task; undeclared bits are left alone.
  bool set_signal(uint8_t start_bit, uint8_t bit_len, bool big_endian, uint32_t raw, bool enabled) {
    if (!this->writer_context_())
      return false;
    uint8_t field[MAX_FRAME_DATA_LEN]{};
    uint8_t bits[MAX_FRAME_DATA_LEN]{};
    signal_encode(start_bit, bit_len, big_endian, raw, field, bits);
    PatchData &staged = this->banks_.stage();
    bool inside = true;
    for (uint8_t i = 0; i < MAX_FRAME_DATA_LEN; i++) {
      uint8_t m = static_cast<uint8_t>(field[i] & this->declared_[i]);
      if (m != field[i])
        inside = false;
      if (enabled) {
        staged.and_mask[i] = static_cast<uint8_t>(staged.and_mask[i] & ~m);
        staged.or_value[i] = static_cast<uint8_t>((staged.or_value[i] & ~m) | (bits[i] & m));
      } else {
        staged.and_mask[i] = static_cast<uint8_t>(staged.and_mask[i] | m);
        staged.or_value[i] = static_cast<uint8_t>(staged.or_value[i] & ~m);
      }
    }
    return inside;
  }
  void set_can_id(uint32_t can_id) {
    if (!this->writer_context_())
      return;
    PatchData &staged = this->banks_.stage();
    // The rule's output frame type is fixed at codegen; mask runtime-staged
    // IDs to that type's width so a templated value can never make the
    // hardware truncate a too-wide ID on the wire. Static values are bounded
    // at validation time already.
    staged.new_can_id = can_id & (staged.new_extended ? MAX_EXTENDED_ID : MAX_STANDARD_ID);
  }
  void commit() {
    if (this->writer_context_())
      this->banks_.commit();
  }

 protected:
  friend class GatewayRoute;
  /// `declared` = every payload bit the rule may ever touch (modify.data masks
  /// plus modify.signals fields, byte i at bits 8*i); set_signal() is confined to it.
  /// `match_id` names the rule in the foreign-writer WARN.
  void init_(const PatchData &initial, uint64_t declared = 0, uint32_t match_id = 0) {
    // GatewayRoute::add_rule runs during codegen construction on the loop task,
    // before setup enables the forwarding interrupts. Immutable thereafter.
    this->loop_task_ = xTaskGetCurrentTaskHandle();
    this->match_id_ = match_id;
    this->banks_.init(initial);
    for (uint8_t i = 0; i < MAX_FRAME_DATA_LEN; i++)
      this->declared_[i] = static_cast<uint8_t>(declared >> (8 * i));
  }
  const PatchBanks *banks_ptr_() const { return &this->banks_; }

 private:
  bool writer_context_();

  /// Stamp value before the first WARN, so a refusal right after boot (millis() < 1000) still logs.
  static constexpr uint32_t WRITER_WARN_NEVER = UINT32_MAX;

  TaskHandle_t loop_task_{};
  std::atomic<uint32_t> last_writer_warn_ms_{WRITER_WARN_NEVER};
  uint32_t match_id_{0};
  PatchBanks banks_;
  uint8_t declared_[MAX_FRAME_DATA_LEN]{};
};

/// One directed route. Owns its compiled rule table, its counters, and the
/// TX slot pool frames travel in.
class GatewayRoute {
 public:
  GatewayRoute(GatewayPort *from, GatewayPort *to, uint8_t rule_count, bool default_accept);

  /// Codegen: append one compiled rule (see the symbol contract in __init__.py
  /// for the argument encoding). Runs at construction time, before setup().
  void add_rule(uint32_t match_id, uint32_t match_mask, uint8_t flags, uint32_t new_id, uint64_t and_mask,
                uint64_t or_value, RulePatch *patch, uint64_t declared_mask = 0);
  /// Codegen: attach modify.e2e to the rule added last.
  void set_last_rule_e2e(uint8_t crc_index, uint8_t first, uint8_t last, uint8_t poly);

  const RouteCounters &counters() const { return this->counters_; }
  /// A diagnostics consumer (sensor hub) reads this route's counters; the
  /// hardware filter offload must then stay off so every frame is counted.
  void mark_observed() { this->observed_ = true; }

 protected:
  friend class CanGateway;
  friend class GatewayPort;

  GatewayPort *from_;
  GatewayPort *to_;
  bool observed_{false};
  FixedVector<RuleEntry> rules_;
  RouteTable table_{};
  RouteCounters counters_{};
  // Invariant coupling: pool_ tracks occupancy of slots_; the driver holds
  // pointers into slots_ until on_tx_done.
  SlotPool<CAN_GATEWAY_TX_SLOTS> pool_{};
  TxSlot slots_[CAN_GATEWAY_TX_SLOTS]{};
};

#ifdef USE_CAN_GATEWAY_OBSERVE
/// Base for anything that consumes decoded/observed frames from a port (the
/// signal-decode entities; a future transport layer can subscribe the same
/// way). A single static trampoline recovers the consumer from the ring-drain
/// dispatch's `void *ctx`, so the port's subscriber registry stays a flat array
/// of pointer-sized {fn, ctx} entries — no std::function, no per-frame heap.
class CanGatewayFrameConsumer {
 public:
  virtual ~CanGatewayFrameConsumer() = default;
  /// Called in loop context (ring drain) with a non-owning view valid only for
  /// the call. Registration order across consumers is preserved (B24).
  virtual void on_frame(const FrameView &view) = 0;
};

inline void can_gateway_consumer_trampoline(void *ctx, const FrameView &view) {
  static_cast<CanGatewayFrameConsumer *>(ctx)->on_frame(view);
}
#endif

#ifdef USE_CAN_GATEWAY_OBSERVE_TX
/// View of a successful transmission. The payload is valid only during the callback.
struct TxFrameView {
  uint32_t can_id;
  const uint8_t *data;
  uint8_t dlc;
  bool extended;
  bool rtr;
  uint32_t t_us;
  bool injected;
};
using TxFrameCallbackFn = void (*)(void *ctx, const TxFrameView &view);
#endif

/// One TWAI controller. Created by codegen in declaration order — port
/// index 0 becomes TWAI0, index 1 TWAI1 (driver allocates controllers in
/// creation order).
class GatewayPort {
 public:
  GatewayPort(uint8_t index, int8_t rx_pin, int8_t tx_pin, uint32_t bit_rate)
      : index_(index), rx_pin_(rx_pin), tx_pin_(tx_pin), bit_rate_(bit_rate) {}

  void set_listen_only(bool listen_only) { this->listen_only_ = listen_only; }
  void set_self_test(bool self_test) { this->self_test_ = self_test; }
  void set_open_drain_tx(bool open_drain_tx) { this->open_drain_tx_ = open_drain_tx; }
#ifdef USE_CAN_GATEWAY_TX_PRIORITY
  void set_tx_priority() { this->tx_priority_ = true; }
#endif
  void set_tx_queue_depth(uint8_t tx_queue_depth) { this->tx_queue_depth_ = tx_queue_depth; }

  template<typename F> void add_on_bus_off_callback(F &&callback) {
    this->bus_off_callback_.add(std::forward<F>(callback));
  }
  template<typename F> void add_on_recovered_callback(F &&callback) {
    this->recovered_callback_.add(std::forward<F>(callback));
  }

  /// Frame injection, ESPHome main-loop task only, never from an ISR. Other
  /// tasks are rejected before touching slots or the driver. setup() records
  /// the owning task, on whose pinned core both TWAI interrupts are allocated;
  /// masking interrupts there serializes hand-off/tracker publication without
  /// adding locks to the ISRs. `data` need only live until this call returns.
  /// Returns false (with a throttled warning) for a wrong task, unavailable
  /// port (listen-only, bus-off), exhausted slots, or a full TX queue; each such
  /// refusal counts inject_refused (a switched-off transmit counts nothing).
  /// True means accepted for transmission. It does not confirm transmission.
  /// ISR callers return false and increment inject_isr_refusals without logging.
  // Definition is IRAM_ATTR (in can_gateway.cpp, like the ISR entry points below;
  // IRAM_ATTR's per-use section name forbids repeating it here). Only the ISR
  // guard is in IRAM, so the refusal stays safe while the flash cache is off;
  // the task-context body is inject_task_() in flash.
  bool inject(uint32_t can_id, bool extended, bool rtr, const uint8_t *data, uint8_t len);

#ifdef USE_CAN_GATEWAY_ISR_HOOK
  /// Register the optional direct RX hook before this port's setup() starts.
  /// The hook runs first in the RX ISR with a non-owning payload view valid
  /// only for the call. It must be IRAM-resident, bounded, allocation-free and
  /// log-free; anything else stalls the gateway fast path for every port.
  void set_isr_frame_hook(IsrFrameHook fn, void *ctx) {
    this->isr_frame_hook_ = fn;
    this->isr_frame_hook_ctx_ = ctx;
  }
#endif

#ifdef USE_CAN_GATEWAY_OBSERVE
  /// Observation registration (A14). Must run before the component's setup()
  /// (codegen emits these), which freezes the subscribed-ID set. A later call
  /// is refused with an error log and has no effect. Every added
  /// subscriber marks the port observed so the hardware filter offload stays
  /// off (B25) — hardware-rejected frames would silently vanish from the view.
  ///
  /// Subscribe to one message ID: the {fn, ctx} pair is invoked in loop context
  /// with a FrameView for each matching frame. The transport layer passes a
  /// static trampoline + its object pointer; decode entities use
  /// subscribe_consumer() below.
  void subscribe(uint32_t can_id, bool extended, FrameCallbackFn fn, void *ctx);
  /// Subscribe to every received frame (a raw sniffer). Sets observe_all.
  void subscribe_all(FrameCallbackFn fn, void *ctx);
  /// Register a decode entity (or any CanGatewayFrameConsumer). Convenience over
  /// subscribe() that wires the shared consumer trampoline.
  void subscribe_consumer(uint32_t can_id, bool extended, CanGatewayFrameConsumer *consumer) {
    this->subscribe(can_id, extended, &can_gateway_consumer_trampoline, consumer);
  }
  bool observes() const { return this->observed_; }
#endif

#ifdef USE_CAN_GATEWAY_OBSERVE_TX
  /// Register before setup. Successful, tracked transmissions are dispatched in loop context.
  void subscribe_tx(TxFrameCallbackFn fn, void *ctx);
  uint32_t observe_tx_overflow() const { return this->observe_tx_overflow_.load(std::memory_order_relaxed); }
#endif

  // Bounds the number of records drained from each observation ring per loop pass.
  void set_max_frames_per_loop(uint8_t max_frames_per_loop) { this->max_frames_per_loop_ = max_frames_per_loop; }

  bool is_bus_off() const {
    return this->state_.load(std::memory_order_relaxed) == static_cast<uint8_t>(TWAI_ERROR_BUS_OFF);
  }
  /// Loop-only: controller health excludes the transmit switch and listen-only policy.
  PortHealth health() const {
    return port_health(this->running_.load(std::memory_order_relaxed) != 0, this->is_bus_off());
  }
  /// Loop-only: true while TWAI-FD bring-up waits for bus idle.
  bool waiting_for_bus() const {
#ifdef CAN_GATEWAY_ENABLE_WAITS_FOR_BUS
    return this->waiting_for_bus_;
#else
    return false;
#endif
  }
  bool is_listen_only() const { return this->listen_only_; }
  bool operational() const { return this->health() == PortHealth::UP; }
  /// Loop-only: TX availability includes the gateway transmit switch. A listen-only port
  /// never transmits, so the switch does not pause its passive consumers: it reports health().
  PortHealth tx_state() const {
    return port_tx_state(this->health(), this->listen_only_,
                         this->gateway_enabled_ && this->gateway_enabled_->load(std::memory_order_relaxed));
  }
  /// Loop-only: tx_state() == UP. inject() still refuses a listen-only port (CANNOT_TRANSMIT).
  bool tx_ready() const { return this->tx_state() == PortHealth::UP; }
#ifdef CAN_GATEWAY_HEALTH_LISTENER_COUNT
  /// Loop-only: call `listener` from the gateway loop whenever tx_state() goes up or not-up.
  void add_health_listener(PortHealthListener *listener) { this->health_notifier_.add(listener); }
  /// The up/not-up state the listeners were last told.
  bool reported_up() const { return this->health_notifier_.reported_up(); }
#endif
  uint8_t index() const { return this->index_; }
  const PortCounters &counters() const { return this->counters_; }
  uint32_t tx_switch_drops() const {
#ifdef USE_CAN_GATEWAY_TX_PRIORITY
    return this->tx_switch_drops_.load(std::memory_order_relaxed);
#else
    return 0;  // FIFO has no held backlog.
#endif
  }
  uint32_t bit_rate() const { return this->bit_rate_; }
  /// TEC/REC gauges for the sensor hub, via twai_node_get_info().
  bool read_error_counters(uint16_t &tec, uint16_t &rec) const;

#ifdef USE_CAN_GATEWAY_STATS
  /// Cumulative estimated on-wire bits seen (RX) and driven (TX) on this port's
  /// bus. Monotonic; the reader derives a load percentage from the delta over
  /// its own interval. Written only in ISR context, read in loop.
  uint32_t rx_bits() const { return this->rx_bits_.load(std::memory_order_relaxed); }
  uint32_t tx_bits() const { return this->tx_bits_.load(std::memory_order_relaxed); }
#endif

#ifdef USE_CAN_GATEWAY_LOG_TAP
  /// The datalogger tap (sd_logger source S2). This component only *offers* the
  /// ring — it never knows who drains it — so a logger can layer on top without
  /// can_gateway growing a dependency on it, and the RX ISR keeps a direct
  /// inlined push instead of an indirect call through a registered sink.
  /// Null on a port with `log_tap: false`. Drained by the consumer's task.
  ObserveRing<CAN_GATEWAY_LOG_TAP_DEPTH, TapRecord> *log_tap_ring() { return this->log_tap_ring_; }
  /// TX completion has its own ring: ObserveRing is SPSC and RX is already the producer of the
  /// primary ring. Null unless `log_tap_tx: true` was armed before setup.
  ObserveRing<CAN_GATEWAY_LOG_TAP_TX_DEPTH, TapRecord> *log_tap_tx_ring() { return this->log_tap_tx_ring_; }

  /// Called by the tap drain before it consumes either ring. The ISR only publishes entries.
  void sample_log_tap_fill() {
    const uint32_t rx = this->log_tap_ring_ == nullptr ? 0 : this->log_tap_ring_->size();
    const uint32_t tx = this->log_tap_tx_ring_ == nullptr ? 0 : this->log_tap_tx_ring_->size();
    const uint32_t fill = rx + tx;
    if (fill > this->log_tap_high_water())
      this->log_tap_high_water_.store(static_cast<uint16_t>(fill), std::memory_order_relaxed);
  }
  uint32_t log_tap_high_water() const { return this->log_tap_high_water_.load(std::memory_order_relaxed); }

  /// Arm the tap on this port (codegen, before setup). Allocating the ring is
  /// what makes the ISR push live; a port left unarmed pays one null test.
  void set_log_tap(bool enable) { this->log_tap_enabled_ = enable; }
  /// Include this port's successful transmissions in the datalogger tap.
  void set_log_tap_tx(bool enable) { this->log_tap_tx_ = enable; }
  /// Frames the tap had to drop because the consumer fell behind and the ring
  /// was full (D4: drop-newest, never block the producer). A logger reports this
  /// as its own dropped count — a stalled SD write must never stall the ISR.
  uint32_t log_tap_dropped() const { return this->log_tap_dropped_.load(std::memory_order_relaxed); }
  /// Accepted is deliberately per ring. RX and TX have independent producers and capacities;
  /// callers that need one port total add these two monotonic counters.
  uint32_t log_tap_rx_accepted() const { return this->log_tap_rx_accepted_.load(std::memory_order_relaxed); }
  uint32_t log_tap_tx_accepted() const { return this->log_tap_tx_accepted_.load(std::memory_order_relaxed); }
#endif

  // Fast path, ISR context (definitions in can_gateway.cpp, IRAM_ATTR).
  // Not public API: these are the driver-callback entry points and must only
  // be invoked by the TWAI driver through the registered callbacks.
  void handle_rx_isr();
  /// RX callback return value: true when the ISR woke a higher-priority task
  /// (the main loop) and the driver must yield at ISR exit. Read-and-clear.
  CAN_GATEWAY_CORE_INLINE bool take_rx_isr_yield() {
    bool woken = this->rx_isr_yield_;
    this->rx_isr_yield_ = false;
    return woken;
  }
  void handle_tx_done_isr(const twai_tx_done_event_data_t *edata);
#ifdef USE_CAN_GATEWAY_OBSERVE_TX
  CAN_GATEWAY_CORE_INLINE bool take_tx_isr_yield() {
    bool woken = this->tx_isr_yield_;
    this->tx_isr_yield_ = false;
    return woken;
  }
#endif
  void handle_state_change_isr(const twai_state_change_event_data_t *edata);
  void handle_error_isr(twai_error_flags_t err_flags);

 protected:
  friend class CanGateway;
  friend class GatewayRoute;
  friend class CyclicSend;

#ifdef CAN_GATEWAY_HEALTH_LISTENER_COUNT
  PortHealthNotifier<CAN_GATEWAY_HEALTH_LISTENER_COUNT> health_notifier_;
#endif

  /// Node bring-up: create, filter-offload, register callbacks, enable.
  /// `route_out` is the port's future outbound route, passed in because
  /// route_out_ itself is only wired once every port is up. Non-const so an
  /// observing port can mark it observed (B25) before the filter-offload check.
  bool start_(GatewayRoute *route_out, const std::atomic<uint8_t> *gateway_enabled, uint8_t interrupt_priority);
  /// Last step of the bring-up: enable the node and publish its first state.
  bool enable_();
#ifdef CAN_GATEWAY_ENABLE_WAITS_FOR_BUS
  /// Longest wait for bus idle: three maximum classic frames (160 bits each, stuffed, with
  /// intermission). A back-to-back bus shows 11 recessive bits at least once per frame.
  static constexpr uint32_t JOIN_LIMIT_BITS = 480;
  static constexpr uint32_t JOIN_RETRY_MS = 1000;
  /// Let the controller join the bus within JOIN_LIMIT_BITS; false leaves it switched off.
  bool join_bus_();
  bool retry_start_();
#endif
  /// inject() past its IRAM ISR guard: task context only, flash-resident.
  /// noinline keeps the body out of the IRAM caller. The optional output flags proven queue or slot exhaustion.
  __attribute__((noinline)) bool inject_task_(uint32_t can_id, bool extended, bool rtr, const uint8_t *data,
                                              uint8_t len, bool *backpressure = nullptr);
  /// Program the hardware mask filter when the outbound rule set collapses
  /// onto it and no diagnostics consumer needs to see rejected frames.
  void try_hw_filter_offload_(const GatewayRoute *route);
  /// Control-plane duties: recovery backoff, edge automations,
  /// diagnostics publishing. Called from CanGateway::loop().
  void loop_(uint32_t now_ms);

#ifdef USE_CAN_GATEWAY_STATS
  /// Log one port line and sample the load window in loop context.
  void log_statistics_(uint32_t now_ms);
#ifdef USE_CAN_GATEWAY_ID_STATS
  void arm_id_timings_log_();
  /// Emit at most ID_LOG_LINES_PER_PASS lines of the armed per-ID timing dump
  /// and remember where to resume. Called from CanGateway::loop() on EVERY
  /// pass, not just the log interval, so a table of up to id_timings_max
  /// entries drains over consecutive passes instead of stalling one of them.
  /// No-op (one bool test) while no dump is in flight.
  void log_id_timings_step_();
#endif
#endif

#ifdef CAN_GATEWAY_HAS_RX_TAPS
  /// Every non-forwarding consumer of a frame this port took off the wire, in
  /// one place: the optional direct RX-ISR hook, bus-load bits, per-ID timing,
  /// the snapshot ring and the observation ring. Runs for every frame
  /// retrieved — forwarded, filtered or shed — and always before
  /// process_frame(), so observation sees the wire pre-patch. always_inline
  /// like release_slot_(): it dissolves into its ISR callers, so it needs no
  /// flash symbol of its own and the forwarding fast path keeps the straight
  /// line it had when this block was written out inline.
  /// `shed` marks a frame dropped before forwarding was attempted (early gate).
  /// It is a compile-time constant at every call site and this function is
  /// always_inline, so the forwarding fast path folds it away to nothing.
  CAN_GATEWAY_CORE_INLINE void run_rx_taps_(uint32_t can_id, bool extended, bool rtr, uint8_t dlc, const uint8_t *data,
                                            bool shed = false) {
#ifdef USE_CAN_GATEWAY_ISR_HOOK
    // This is deliberately the first tap: its consumer is on the response
    // deadline, whereas the remaining taps are diagnostic. Take the timestamp
    // once in the ISR immediately before the direct call.
    if (this->isr_frame_hook_ != nullptr) {
      const uint32_t t_us = static_cast<uint32_t>(esp_timer_get_time());
      this->isr_frame_hook_(this->isr_frame_hook_ctx_, t_us, can_id, extended, rtr, dlc, data);
    }
#endif
#ifdef USE_CAN_GATEWAY_STATS
    this->rx_bits_.fetch_add(estimate_frame_bits(extended, rtr, dlc), std::memory_order_relaxed);
#ifdef USE_CAN_GATEWAY_ID_STATS
    if (this->id_timing_ != nullptr)
      this->id_timing_->record(can_id, extended, static_cast<uint32_t>(esp_timer_get_time()));
#endif
#endif
#ifdef USE_CAN_GATEWAY_SNAPSHOT
    if (this->snapshot_ring_ != nullptr) {
      FrameSnapshot snapshot;
      snapshot.can_id = can_id;
      snapshot.dlc = dlc;
      snapshot.extended = extended;
      snapshot.rtr = rtr;
      for (uint8_t i = 0; i < dlc; i++)
        snapshot.data[i] = data[i];
      this->snapshot_ring_->push(snapshot);
    }
#endif
#ifdef USE_CAN_GATEWAY_OBSERVE
#ifdef USE_CAN_GATEWAY_OBSERVE_TIMESTAMPS
    int64_t capture_us = -1;  // A nonnegative value means RX observation read the clock.
    this->observe_frame_(can_id, extended, rtr, dlc, capture_us, data);
#else
    this->observe_frame_(can_id, extended, rtr, dlc, data);
#endif
#endif
#ifdef USE_CAN_GATEWAY_LOG_TAP
    if (this->log_tap_ring_ != nullptr) {
      TapRecord record;
      // Stamped here, in the RX ISR, not when the writer task gets round to it:
      // an SD write-latency spike must shift nothing in the log's time base.
#if defined(USE_CAN_GATEWAY_OBSERVE) && defined(USE_CAN_GATEWAY_OBSERVE_TIMESTAMPS)
      record.t_us = static_cast<uint32_t>(capture_us >= 0 ? capture_us : esp_timer_get_time());
#else
      record.t_us = static_cast<uint32_t>(esp_timer_get_time());
#endif
      record.can_id = can_id;
      record.dlc = dlc;
      record.flags = static_cast<uint8_t>((extended ? TAP_FLAG_EXTENDED : 0) | (rtr ? TAP_FLAG_RTR : 0) |
                                          (shed ? TAP_FLAG_SHED : 0));
      record.source = this->index_;
      for (uint8_t i = 0, n = rtr ? 0 : dlc; i < n; i++)  // RTR: dlc only, buffer bytes are stale (#171)
        record.data[i] = data[i];
#if defined(ESPT_LATENCY) && defined(ESPCARS_SD_LATENCY)
      this->sample_tap_latency_(record);
#endif
      if (this->log_tap_ring_->push(record)) {
        this->log_tap_rx_accepted_.fetch_add(1, std::memory_order_relaxed);
      } else {
        this->log_tap_dropped_.fetch_add(1, std::memory_order_relaxed);
      }
    }
#endif
  }
  /// Does any tap on this port have a consumer at all? Constant true once
  /// statistics are built in — bus load is measured for every frame on the
  /// wire — otherwise null checks. Both route-less and shed paths ask: a port
  /// that consumes nothing must not pay a receive for a frame nobody wants.
  CAN_GATEWAY_CORE_INLINE bool rx_taps_active_() const {
#ifdef USE_CAN_GATEWAY_STATS
    return true;
#else
    bool active = false;
#ifdef USE_CAN_GATEWAY_SNAPSHOT
    active = active || this->snapshot_ring_ != nullptr;
#endif
#ifdef USE_CAN_GATEWAY_OBSERVE
    active = active || this->observe_ring_ != nullptr;
#endif
#ifdef USE_CAN_GATEWAY_LOG_TAP
    // A tapped port has a consumer even in a build with no diagnostics at all,
    // and a shed frame is exactly the one a log must not silently lose.
    active = active || this->log_tap_ring_ != nullptr;
#endif
#ifdef USE_CAN_GATEWAY_ISR_HOOK
    active = active || this->isr_frame_hook_ != nullptr;
#endif
    return active;
#endif
  }
  /// RX-ISR receive for every frame that is not forwarded into a TX slot:
  /// retrieve into the static staging frame, then tap it. Used by a route-less
  /// port with any RX consumer (statistics, snapshot, observation, datalogger
  /// or direct ISR hook) and by the shed path.
  void receive_into_staging_(bool shed = false);
  /// RX-ISR shed path: forwarding was declined (disabled / destination bus-off
  /// / no slot), but the frame was on this port's wire all the same, so its
  /// taps must still see it — shedding forwarding must not shed observation
  /// (Issue #1). One predicate on a port with no consumer, which then leaves
  /// the frame to the driver.
  void tap_shed_frame_();
#else
  /// Nothing consumes a received frame in this build beyond forwarding it, so
  /// both taps compile away: the fast path runs straight from receive into the
  /// rule engine, and a shed stays a counter increment and a return with no
  /// receive at all — the v0.5 data plane, byte for byte.
  CAN_GATEWAY_CORE_INLINE void run_rx_taps_(uint32_t, bool, bool, uint8_t, const uint8_t *, bool = false) {}
  CAN_GATEWAY_CORE_INLINE void tap_shed_frame_() {}
#endif

  uint8_t index_;
  int8_t rx_pin_;
  int8_t tx_pin_;
  uint32_t bit_rate_;
  bool listen_only_{false};
  bool self_test_{false};
  bool open_drain_tx_{false};
  uint8_t tx_queue_depth_{8};
#ifdef CAN_GATEWAY_ENABLE_WAITS_FOR_BUS
  /// Loop-only: created but not enabled, because RXD has not shown bus idle yet.
  bool waiting_for_bus_{false};
#endif

  twai_node_handle_t node_{nullptr};
  bool hw_filter_engaged_{false};
  /// Written by on_state_change (ISR), read by the fast path (peer bus-off
  /// check) and the control plane (recovery).
  std::atomic<uint8_t> state_{static_cast<uint8_t>(TWAI_ERROR_ACTIVE)};
  uint8_t last_loop_state_{static_cast<uint8_t>(TWAI_ERROR_ACTIVE)};
  // Published once, after all ports started successfully. Next to state_ so it fills that group's padding.
  std::atomic<uint8_t> running_{0};
  RecoveryBackoff backoff_{};
  PortCounters counters_{};
  /// The (single) route whose `from` is this port; nullptr for
  /// destination-only ports. Wired in CanGateway::setup().
  GatewayRoute *route_out_{nullptr};
  const std::atomic<uint8_t> *gateway_enabled_{nullptr};
  SlotPool<CAN_GATEWAY_INJECT_SLOTS> inject_pool_{};
  TxSlot inject_slots_[CAN_GATEWAY_INJECT_SLOTS]{};
  // inject's task gate, captured before allocating the TWAI interrupts. Kept after
  // the 8-aligned inject_slots_: before them it opens an alignment hole (Padding).
  TaskHandle_t loop_task_{nullptr};
  std::atomic<uint32_t> last_inject_warn_ms_{0};
  std::atomic<uint32_t> last_inject_off_ms_{0};  // TX_OFF DEBUG throttle, separate from WARN
  /// Previous TEC/REC read, for deriving bus_err from their upward movement in
  /// loop_() (loop context only; see the bus_err comment there).
  static constexpr uint32_t ERR_POLL_INTERVAL_MS = 500;
  uint16_t last_tec_{0};
  uint16_t last_rec_{0};
  bool err_counters_seeded_{false};
  uint32_t last_err_poll_ms_{0};
  /// FIFO mirror of every frame handed to THIS port's driver node (forwards
  /// from the inbound route + own injects), for bus-off orphan reclamation
  /// (see OutstandingTracker's driver-contract comment). Mutated from the
  /// peer's RX ISR, this port's tx_done ISR, and loop context under mux_.
#ifdef CAN_GATEWAY_TWAI_FD
  OutstandingTracker<TxSlot *, CAN_GATEWAY_TX_SLOTS + CAN_GATEWAY_INJECT_SLOTS, true> outstanding_{};
#else
  OutstandingTracker<TxSlot *, CAN_GATEWAY_TX_SLOTS + CAN_GATEWAY_INJECT_SLOTS> outstanding_{};
#endif
  /// Serializes loop-context tracker access against both TWAI ISRs
  /// (same pinned core: masking interrupts is sufficient; ISRs never lock).
  portMUX_TYPE mux_ = portMUX_INITIALIZER_UNLOCKED;
  /// HAL v1: bus-off halted the mounted frame and no completion came for it. Set by the
  /// state-change ISR on entry, cleared by a completion or by the loop's reclaim.
  std::atomic<bool> bus_off_head_halted_{false};
#ifdef USE_ESP32_VARIANT_ESP32
  /// Acceptance filter over a restarted bus-off (#331): ACR0-3, AMR0-3. State-change ISR only.
  uint32_t saved_filter_[8]{};
  bool filter_saved_{false};
#endif
  /// Verify the candidate still belongs to this destination and its original pool.
  /// This cannot identify the driver's mounted pointer (no public API exposes it),
  /// but it refuses an invalid index, wrong owner or already-free slot before pop.
  CAN_GATEWAY_CORE_INLINE bool owns_slot_(const TxSlot *slot) const {
    if (slot == nullptr)
      return false;
    if (slot->route != nullptr) {
      return slot->route->to_ == this && slot->index < CAN_GATEWAY_TX_SLOTS &&
             &slot->route->slots_[slot->index] == slot && slot->route->pool_.is_used(slot->index);
    }
    return slot->port == this && slot->index < CAN_GATEWAY_INJECT_SLOTS && &this->inject_slots_[slot->index] == slot &&
           this->inject_pool_.is_used(slot->index);
  }
  CAN_GATEWAY_CORE_INLINE void release_slot_(TxSlot *slot) {
    if (!this->owns_slot_(slot)) {
      count(this->counters_.double_release_refusals);
      return;
    }
    if (slot->route != nullptr) {
      slot->route->pool_.release(slot->index);
    } else {
      slot->port->inject_pool_.release(slot->index);
    }
  }
  // Caller uses the tracker exclusion. The admission limit covers both
  // driver-owned and held slots, which share the existing frame pools.
  CAN_GATEWAY_CORE_INLINE uint8_t tx_pending_() const {
#ifdef USE_CAN_GATEWAY_TX_PRIORITY
    return this->outstanding_.size() + this->held_count_;
#else
    return this->outstanding_.size();
#endif
  }
  CAN_GATEWAY_CORE_INLINE bool submit_to_driver_(TxSlot *slot) {
    if (twai_node_transmit(this->node_, &slot->frame, 0) != ESP_OK)
      return false;
    this->outstanding_.push(slot);
    return true;
  }
  CAN_GATEWAY_CORE_INLINE bool submit_or_hold_(TxSlot *slot) {
#ifdef USE_CAN_GATEWAY_TX_PRIORITY
    if (this->tx_priority_ && (this->outstanding_.size() != 0 || this->held_count_ != 0)) {
      const auto &header = slot->frame.header;
      const uint32_t rank = tx_arbitration_rank(header.id, header.ide, header.rtr);
      uint8_t i = this->held_count_;
      while (i > 0) {
        const auto &previous = this->held_[i - 1]->frame.header;
        if (tx_arbitration_rank(previous.id, previous.ide, previous.rtr) <= rank)
          break;  // Insert after equal ranks.
        this->held_[i] = this->held_[i - 1];
        i--;
      }
      this->held_[i] = slot;
      this->held_count_++;
      return true;
    }
#endif
    return this->submit_to_driver_(slot);
  }
#ifdef USE_CAN_GATEWAY_TX_PRIORITY
  void kick_held_();
  void drop_held_(std::atomic<uint32_t> &counter);
  TxSlot *held_[CAN_GATEWAY_TX_SLOTS + CAN_GATEWAY_INJECT_SLOTS]{};
  uint8_t held_count_{0};
  bool tx_priority_{false};
  std::atomic<uint32_t> tx_switch_drops_{0};
#endif
  /// Release a bus-off orphan back to its pool and account it (tx_fail).
  void reclaim_orphan_(TxSlot *orphan);
  LazyCallbackManager<void()> bus_off_callback_{};
  LazyCallbackManager<void()> recovered_callback_{};

#ifdef USE_CAN_GATEWAY_ISR_HOOK
  // Set once before setup, then read-only from the RX ISR. Plain pointer +
  // context keeps the call direct: std::function would allocate and can route
  // through flash-resident code.
  IsrFrameHook isr_frame_hook_{nullptr};
  void *isr_frame_hook_ctx_{nullptr};
#endif

#ifdef USE_CAN_GATEWAY_STATS
  /// Estimated on-wire bits, accumulated in the RX ISR (rx) and the tx_done ISR
  /// (tx). Single writer each; the control plane only reads.
  std::atomic<uint32_t> rx_bits_{0};
  std::atomic<uint32_t> tx_bits_{0};
  /// Loop-context bookkeeping for the periodic log's load delta.
  uint32_t last_log_rx_bits_{0};
  uint32_t last_log_tx_bits_{0};
  uint32_t last_log_ms_{0};
  bool log_seeded_{false};
#ifdef USE_CAN_GATEWAY_ID_STATS
  /// Per-ID arrival timings (opt-in). Allocated once at setup in internal RAM;
  /// null when id_timings is off, so the ISR path is one pointer check.
  IdTimingTable<CAN_GATEWAY_ID_STATS_MAX> *id_timing_{nullptr};
  /// Per-ID dump budget: lines written per port per loop pass. Sized so the
  /// dump never blocks rather than merely blocks less. ESPHome's ESP32 logger
  /// is uart_write_bytes into a 512-byte driver TX ring at 115200 baud, which
  /// drains ~184 bytes per ~16 ms loop pass; an ID line is ~70 characters, so
  /// one line on each of two ports (~140 bytes) stays under the drain rate and
  /// uart_write_bytes returns without waiting. Anything above that saturates
  /// the ring and every further line costs its full ~6 ms of wire time. A full
  /// 128-entry table then takes ~128 passes (~2 s of drip) instead of one
  /// ~1.5 s stall that trips ESPHome's 50 ms blocking warning.
  static constexpr uint16_t ID_LOG_LINES_PER_PASS = 1;
  /// Cursor into the armed per-ID dump: next entry to write, and the table size
  /// captured when the interval armed it. Loop context only.
  uint16_t id_log_cursor_{0};
  uint16_t id_log_total_{0};
  bool id_log_active_{false};
#endif
#endif

#ifdef USE_BINARY_SENSOR
  binary_sensor::BinarySensor *bus_off_sensor_{nullptr};
#endif
#ifdef USE_CAN_GATEWAY_SNAPSHOT
  static constexpr uint8_t SNAPSHOT_RING_SIZE = 4;
  SnapshotRing<SNAPSHOT_RING_SIZE> *snapshot_ring_{nullptr};
#ifdef USE_TEXT_SENSOR
  text_sensor::TextSensor *last_frame_sensor_{nullptr};
  uint32_t snapshot_throttle_ms_{1000};
  uint32_t last_snapshot_publish_ms_{0};
#endif
#endif

#ifdef USE_CAN_GATEWAY_OBSERVE
  /// Setup (start_) builds the observation structures from the subscribers
  /// registered at codegen: the static sorted ID set for the ISR membership
  /// test and the ISR->loop ring. Both are null (and unallocated) on a port
  /// with no consumer, so an unobserved port pays nothing (B26). Marks
  /// `route_out` observed when the port both forwards and observes (B25).
  void build_observation_(GatewayRoute *route_out);
  /// RX-ISR push of one received frame to the ring, gated by the subscribed-ID
  /// set (the bounded N7 cost). Counts observed / observe_overflow. A port that
  /// both forwards and observes keeps its route's hardware filter offload off
  /// (B25), so every frame the port accepts reaches this.
  void observe_frame_(uint32_t can_id, bool extended, bool rtr, uint8_t dlc,
#ifdef USE_CAN_GATEWAY_OBSERVE_TIMESTAMPS
                      int64_t &capture_us,
#endif
                      const uint8_t *data);
  /// RX ISR: wake the main loop and record whether the driver must yield.
  void wake_loop_from_isr_();
  /// Loop: drain up to max_frames_per_loop records and dispatch each to its
  /// subscribers in registration order (A14/B21/B24).
  void drain_observations_();

  // Subscriber registry, populated by subscribe*() before setup and const
  // afterward; iterated (read-only) by the loop-side dispatch. The one-time
  // build allocates; nothing here allocates per frame (N8).
  std::vector<FrameSubscriber> subscribers_;
  SubscribedSet<CAN_GATEWAY_MAX_OBSERVE_IDS> *subscribed_set_{nullptr};
#ifdef ESPT_LATENCY
  struct ObservationRecord : FrameRecord {
    uint32_t latency_key;
  };
#else
  using ObservationRecord = FrameRecord;
#endif
  ObserveRing<CAN_GATEWAY_OBSERVE_QUEUE_DEPTH, ObservationRecord> *observe_ring_{nullptr};
  // Loop wake from the RX ISR (#243 option A). observe_wake_pending_ coalesces:
  // set when a wake is requested, cleared by the drain. uint8_t, not bool:
  // GCC on Xtensa calls out of line for atomic<bool> (see core wake.h, #246).
  std::atomic<uint8_t> observe_wake_pending_{0};
  bool observed_{false};
  bool observe_all_{false};
#endif
#if defined(USE_CAN_GATEWAY_OBSERVE) || defined(USE_CAN_GATEWAY_OBSERVE_TX)
  bool observation_built_{false};
#endif

#ifdef USE_CAN_GATEWAY_OBSERVE_TX
  struct TxObservationRecord {
    uint32_t can_id;
    uint32_t t_us;
    uint8_t data[MAX_FRAME_DATA_LEN];
    uint8_t dlc;
    bool extended;
    bool rtr;
    bool injected;
  };
  static_assert(sizeof(TxObservationRecord) == 20);
  using TxObservationRing = ObserveRing<CAN_GATEWAY_OBSERVE_QUEUE_DEPTH, TxObservationRecord>;

  void observe_tx_frame_(const TxSlot &slot, uint32_t t_us);
  void drain_tx_observations_();

  struct TxSubscriber {
    TxFrameCallbackFn fn;
    void *ctx;
  };
  std::vector<TxSubscriber> tx_subscribers_;
  TxObservationRing *observe_tx_ring_{nullptr};
  std::atomic<uint32_t> observe_tx_overflow_{0};
  std::atomic<uint8_t> observe_tx_wake_pending_{0};
  bool tx_isr_yield_{false};
#endif

#ifdef USE_CAN_GATEWAY_LOG_TAP
#if defined(ESPT_LATENCY) && defined(ESPCARS_SD_LATENCY)
  static void sample_tap_latency_(TapRecord &record);
#endif
  ObserveRing<CAN_GATEWAY_LOG_TAP_DEPTH, TapRecord> *log_tap_ring_{nullptr};
  ObserveRing<CAN_GATEWAY_LOG_TAP_TX_DEPTH, TapRecord> *log_tap_tx_ring_{nullptr};
  std::atomic<uint32_t> log_tap_dropped_{0};
  std::atomic<uint32_t> log_tap_rx_accepted_{0};
  std::atomic<uint32_t> log_tap_tx_accepted_{0};
  // 16 bit keeps the tap block free of an alignment hole (Padding); both rings together stay below 2^16.
  static_assert(CAN_GATEWAY_LOG_TAP_DEPTH + CAN_GATEWAY_LOG_TAP_TX_DEPTH <= UINT16_MAX, "tap high water is 16 bit");
  std::atomic<uint16_t> log_tap_high_water_{0};
  bool log_tap_enabled_{false};
  bool log_tap_tx_{false};
#endif

#ifdef CAN_GATEWAY_HAS_RX_TAPS
  /// Static RX staging frame for every receive that has no TX slot to land in:
  /// the observe-only (no-route) path (A12) and the shed path. Written and read
  /// only inside this port's RX ISR, and only for a frame that is not being
  /// forwarded — the forwarding fast path receives straight into its TX slot
  /// and never touches this.
  twai_frame_t rx_staging_frame_{};
  uint8_t rx_staging_payload_[MAX_FRAME_DATA_LEN]{};
#endif
  // Set by the RX ISR's loop wake, returned to the driver by on_rx_done_cb.
  bool rx_isr_yield_{false};
  // Always present (codegen always sets it); consumed only when observing.
  uint8_t max_frames_per_loop_{CAN_GATEWAY_OBSERVE_QUEUE_DEPTH};
};

/// A timed (cyclic) frame sender (`cyclic_sends` in YAML). Transmits the latest
/// staged payload on its port every `interval_ms`, entirely from the main loop
/// (like `inject`): it never touches the RX fast path and makes no
/// latency promise. "Preprepared" data — the payload is staged off-path by
/// set_data() and the timer only hands the most recent bytes to the driver, so
/// no value is computed per tick. Update, start/stop and send are all loop
/// context, so the payload needs no cross-context synchronization.
class CyclicSend {
 public:
  CyclicSend(GatewayPort *port, uint32_t can_id, bool extended, bool rtr, uint32_t interval_ms, bool enabled)
      : port_(port), can_id_(can_id), interval_ms_(interval_ms), extended_(extended), rtr_(rtr), enabled_(enabled) {}

  /// Codegen: initial static payload. Loop-context runtime updates go through
  /// set_data() (identical semantics).
  void set_data(const uint8_t *data, uint8_t len) {
    if (len > MAX_FRAME_DATA_LEN)
      len = MAX_FRAME_DATA_LEN;
    for (uint8_t i = 0; i < len; i++)
      this->data_[i] = data[i];
    this->len_ = len;
  }
  void setup(CanGateway *gateway);
  void start();
  void stop();
  bool is_running() const { return this->enabled_; }

  uint32_t can_id() const { return this->can_id_; }
  uint32_t interval_ms() const { return this->interval_ms_; }
  const GatewayPort *port() const { return this->port_; }

 protected:
  void arm_timer_(uint32_t now);
  void on_timer_();

  GatewayPort *port_;
  uint32_t can_id_;
  uint32_t interval_ms_;
  uint32_t last_ms_{0};
  uint8_t data_[MAX_FRAME_DATA_LEN]{};
  uint8_t len_{0};
  bool extended_;
  bool rtr_;
  bool enabled_;
  bool retry_pending_{false};
  bool attempt_in_progress_{false};
  CanGateway *gateway_{nullptr};
};

/// The gateway component: owns both ports, wires the routes, runs the control
/// plane. The data plane never enters this class after setup().
class CanGateway : public Component {
 public:
  static constexpr float SETUP_PRIORITY = setup_priority::HARDWARE;

  explicit CanGateway(uint8_t interrupt_priority) : interrupt_priority_(interrupt_priority) {}

  void setup() override;
  void loop() override;
  void dump_config() override;
  float get_setup_priority() const override { return SETUP_PRIORITY; }

  void add_port(GatewayPort *port) { this->ports_.push_back(port); }
  void add_route(GatewayRoute *route) { this->routes_.push_back(route); }

#ifdef USE_CAN_GATEWAY_CYCLIC
  void add_cyclic_send(CyclicSend *cyclic) { this->cyclic_sends_.push_back(cyclic); }
#endif
#ifdef USE_CAN_GATEWAY_STATS
  /// Enable the periodic statistics log; 0 leaves only the dump_config summary.
  void set_stats_log_interval(uint32_t interval_ms) { this->stats_log_interval_ms_ = interval_ms; }
  /// Request per-port per-ID timing tables (allocated in setup()).
  void set_id_timings_enabled(bool enabled) { this->id_timings_ = enabled; }
#endif

  /// Any-task switch write. The next port loop pass that sees TX off drops
  /// held priority frames. Driver-owned frames can still transmit or retry,
  /// and frames queued in the FIFO driver can replay after bus-off.
  void set_enabled(bool enabled) { this->enabled_.store(enabled, std::memory_order_relaxed); }
  bool is_enabled() const { return this->enabled_.load(std::memory_order_relaxed); }

#ifdef USE_BINARY_SENSOR
  void set_bus_off_binary_sensor(GatewayPort *port, binary_sensor::BinarySensor *sensor) {
    port->bus_off_sensor_ = sensor;
  }
#endif
#ifdef USE_TEXT_SENSOR
  void set_last_frame_text_sensor(GatewayPort *port, text_sensor::TextSensor *sensor, uint32_t throttle_ms);
#endif

 protected:
  /// Set every started port running and wire the routes whose two ports run.
  void publish_ports_();
#ifdef CAN_GATEWAY_ENABLE_WAITS_FOR_BUS
  void retry_waiting_ports_(uint32_t now);
  uint32_t last_join_ms_{0};
#endif

  uint8_t interrupt_priority_;
  std::atomic<uint8_t> enabled_{1};
  StaticVector<GatewayPort *, 2> ports_;
  StaticVector<GatewayRoute *, 2> routes_;
#ifdef ESPT_MEMORY_GAUGE
  uint32_t memory_first_loop_ms_{0};
  bool memory_loop_started_{false};
  bool memory_steady_marked_{false};
#endif
#ifdef USE_CAN_GATEWAY_CYCLIC
  StaticVector<CyclicSend *, CAN_GATEWAY_CYCLIC_COUNT> cyclic_sends_;
#endif
#ifdef USE_CAN_GATEWAY_STATS
  uint32_t stats_log_interval_ms_{0};
  uint32_t last_stats_log_ms_{0};
  size_t stats_log_pending_{0};
  bool id_timings_{false};
#endif
};

// ---------------------------------------------------------------------------
// Entity platforms
// ---------------------------------------------------------------------------

#ifdef USE_SWITCH
/// Gateway transmit switch. Boot state follows restore_mode
/// (default RESTORE_DEFAULT_ON); without a switch the gateway boots enabled.
class CanGatewaySwitch : public switch_::Switch, public Component, public Parented<CanGateway> {
 public:
  void setup() override {
    // restore_mode: DISABLED yields no value — take no action and publish
    // nothing, leaving the gateway at its boot default (enabled).
    this->restore();
  }
  /// Runs before CanGateway::setup() (HARDWARE priority), so a persisted OFF
  /// state is applied before the controllers come up — otherwise frames would
  /// cross during the boot window between the two setups. Safe this early:
  /// the ESP32 arch initializes preferences in app_main, before any
  /// component's setup().
  float get_setup_priority() const override { return setup_priority::HARDWARE + 1.0f; }

 protected:
  void write_state(bool state) override;
};
#endif

#ifdef USE_SENSOR
/// Polling hub for route counters, port counters, and TEC/REC gauges.
class CanGatewaySensorHub : public PollingComponent {
 public:
  /// Sensor slot indices. Must match ALL_KINDS in sensor.py exactly — the
  /// Python side emits these indices positionally, and its test suite locks
  /// the order. Extend both together, appending only.
  enum KindIndex : uint8_t {
    KIND_FORWARDED = 0,
    KIND_FILTERED,
    KIND_TX_FULL,
    KIND_BUS_OFF,
    KIND_DISABLED,
    KIND_INJECTED,
    KIND_TX_FAIL,
    KIND_BUS_ERR,
    KIND_RECOVERIES,
    KIND_TEC,
    KIND_REC,
    KIND_BUS_LOAD,
    KIND_OBSERVED,
    KIND_OBSERVE_OVERFLOW,
    KIND_INJECT_REFUSED,
    KIND_TX_SWITCH_DROPS,
    KIND_COUNT,
  };

  void set_route(GatewayRoute *route) {
    this->route_ = route;
    // Counters become externally observable; the hardware filter offload
    // must stay off so hardware-rejected frames keep being counted.
    route->mark_observed();
  }
  void set_port(GatewayPort *port) { this->port_ = port; }
  void set_counter_sensor(uint8_t kind, sensor::Sensor *sensor) {
    if (kind < KIND_COUNT)
      this->sensors_[kind] = sensor;
  }

  void update() override;
  void dump_config() override;

 protected:
  GatewayRoute *route_{nullptr};
  GatewayPort *port_{nullptr};
  sensor::Sensor *sensors_[KIND_COUNT]{};
#ifdef USE_CAN_GATEWAY_STATS
  /// Delta bookkeeping for the bus_load gauge (loop context).
  uint32_t last_bus_load_rx_bits_{0};
  uint32_t last_bus_load_tx_bits_{0};
  uint32_t last_bus_load_ms_{0};
  bool bus_load_seeded_{false};
#endif
};
#endif

// ---------------------------------------------------------------------------
// Signal decode entities (v0.6, S9)
// ---------------------------------------------------------------------------
// Each decode entity is an ordinary ESPHome entity that also names where in the
// CAN traffic its value lives (the modbus_controller model). It self-registers
// into its source port as a per-ID subscriber at codegen; the port's loop-side
// ring drain hands it a FrameView, which it decodes and publishes on change
// (B23). Nothing here runs in the ISR or allocates per frame.

#ifdef USE_CAN_GATEWAY_OBSERVE
/// Owning automation argument: copied across delays like canbus's payload,
/// with fixed storage instead of a per-frame allocation. Pointer conversion
/// preserves existing data[i] and pointer-taking lambda calls; a pointer
/// retained separately still borrows this value's lifetime.
struct CanGatewayFrameData {
  uint8_t bytes[MAX_FRAME_DATA_LEN]{};
  operator const uint8_t *() const { return this->bytes; }
};

/// `on_frame:` — every received frame on this port, to a YAML automation.
///
/// The one subscriber that does not name an ID: it exists so a config can
/// answer "what is on this wire?" without knowing in advance what to expect.
/// The bench topology catcher is the motivating case — nodes announce
/// themselves by MAC, so the ids cannot be enumerated at codegen time.
///
/// Costs: `subscribe_all()` sets `observe_all_`, which keeps the hardware
/// filter offload off for the port (B25) and routes every frame through the
/// observation ring, so a port with this trigger pays the full per-frame
/// observe cost. Fine for diagnostics, deliberately not the default. The
/// payload owns its bytes so deferred automation actions keep a valid copy,
/// without allocating per frame.
class CanGatewayFrameTrigger : public Trigger<uint32_t, CanGatewayFrameData, uint8_t, bool, bool>,
                               public CanGatewayFrameConsumer {
 public:
  explicit CanGatewayFrameTrigger(GatewayPort *port) {
    port->subscribe_all(&can_gateway_consumer_trampoline, static_cast<CanGatewayFrameConsumer *>(this));
  }
  void on_frame(const FrameView &view) override {
    CanGatewayFrameData data;
    for (uint8_t i = 0; i < view.dlc; i++)
      data.bytes[i] = view.data[i];
    this->trigger(view.can_id, data, view.dlc, view.extended, view.rtr);
  }
};

#ifdef USE_SENSOR
/// Numeric signal: a byte-aligned or bit-level field (<= 32 bits, either byte
/// order, optionally signed). Engineering-units scaling is left to the standard
/// sensor `filters:` — this publishes the raw integer.
class CanGatewayDecodeSensor : public sensor::Sensor, public CanGatewayFrameConsumer {
 public:
  /// bit_mode false: `offset`/`length` are a byte offset (0-7) and byte count
  /// (1-4). bit_mode true: a bit offset (0-63) and bit length (1-32).
  void set_signal(uint8_t offset, uint8_t length, bool bit_mode, bool big_endian, bool is_signed) {
    this->offset_ = offset;
    this->length_ = length;
    this->bit_mode_ = bit_mode;
    this->big_endian_ = big_endian;
    this->is_signed_ = is_signed;
  }
  void set_throttle(uint32_t throttle_ms) { this->throttle_ms_ = throttle_ms; }
  /// Opt-in SNA handling: an SNA raw value publishes NaN (rendered as unknown)
  /// instead of a bogus reading. `raw` is read only in SnaMode::EXPLICIT; in
  /// ALL_ONES the marker is derived from the signal's own width per frame.
  void set_sna(SnaMode mode, uint32_t raw) {
    this->sna_mode_ = mode;
    this->sna_raw_ = raw;
  }
  void on_frame(const FrameView &view) override;

 protected:
  uint8_t offset_{0};
  uint8_t length_{1};
  bool bit_mode_{false};
  bool big_endian_{false};
  bool is_signed_{false};
  SnaMode sna_mode_{SnaMode::NONE};
  uint32_t sna_raw_{0};
  uint32_t throttle_ms_{0};
  uint32_t last_raw_{0};
  uint32_t last_publish_ms_{0};
  bool have_last_{false};
};
#endif  // USE_SENSOR

#ifdef USE_BINARY_SENSOR
/// Single-bit signal: `bit` is a whole-frame bit index (byte * 8 + bit).
class CanGatewayDecodeBinarySensor : public binary_sensor::BinarySensor, public CanGatewayFrameConsumer {
 public:
  void set_bit(uint8_t bit) { this->bit_ = bit; }
  void on_frame(const FrameView &view) override;

 protected:
  uint8_t bit_{0};
  bool last_state_{false};
  bool have_last_{false};
};
#endif  // USE_BINARY_SENSOR

#ifdef USE_TEXT_SENSOR
/// One raw-integer -> string mapping entry for the enum text sensor. Values are
/// codegen-emitted string literals in flash.
struct CanGatewayEnumEntry {
  uint32_t key;
  const char *value;
};

/// Enum signal: decode a byte-aligned field and map it to a string; an
/// unmapped value publishes as raw hex (0x...).
class CanGatewayDecodeTextSensor : public text_sensor::TextSensor, public CanGatewayFrameConsumer {
 public:
  void set_signal(uint8_t offset, uint8_t length, bool big_endian) {
    this->offset_ = offset;
    this->length_ = length;
    this->big_endian_ = big_endian;
  }
  void set_throttle(uint32_t throttle_ms) { this->throttle_ms_ = throttle_ms; }
  void set_map(const CanGatewayEnumEntry *entries, uint16_t count) {
    this->map_ = entries;
    this->map_count_ = count;
  }
  void on_frame(const FrameView &view) override;

 protected:
  uint8_t offset_{0};
  uint8_t length_{1};
  bool big_endian_{false};
  const CanGatewayEnumEntry *map_{nullptr};
  uint16_t map_count_{0};
  uint32_t throttle_ms_{0};
  uint32_t last_raw_{0};
  uint32_t last_publish_ms_{0};
  bool have_last_{false};
};
#endif  // USE_TEXT_SENSOR
#endif  // USE_CAN_GATEWAY_OBSERVE

// ---------------------------------------------------------------------------
// Actions
// ---------------------------------------------------------------------------

/// Shared payload plumbing for the data-carrying actions: either a pointer to
/// codegen-emitted static data (lives in flash, no RAM copy) or a templated
/// producer. Loop context; the temporary vector is the documented cost of
/// templated data, mirroring canbus.send.
template<typename... Ts> class DataPayload {
 public:
  void set_data_static(const uint8_t *data, uint8_t len) {
    this->static_data_ = data;
    this->static_len_ = static_cast<int8_t>(len);
  }
  // Stateless lambdas (generated by ESPHome) convert to function pointers.
  void set_data_template(std::vector<uint8_t> (*func)(Ts...)) {
    this->template_func_ = func;
    this->static_len_ = -1;
  }

 protected:
  /// Resolve the payload and hand it to `sink(data, len)`.
  template<typename F> void with_payload_(F &&sink, const Ts &...x) {
    if (this->static_len_ >= 0) {
      sink(this->static_data_, static_cast<uint8_t>(this->static_len_));
      return;
    }
    std::vector<uint8_t> data = this->template_func_(x...);
    uint8_t len = data.size() > MAX_FRAME_DATA_LEN ? MAX_FRAME_DATA_LEN : static_cast<uint8_t>(data.size());
    sink(data.data(), len);
  }

  const uint8_t *static_data_{nullptr};
  int8_t static_len_{0};  ///< >= 0: static mode with length; -1: template mode.
  std::vector<uint8_t> (*template_func_)(Ts...){nullptr};
};

template<typename... Ts> class SetPatchAction : public Action<Ts...>, public Parented<RulePatch> {
 public:
  /// Codegen: size the byte list before the add_*_byte calls (count is fixed
  /// by the YAML).
  void init_bytes(uint8_t count) { this->bytes_.init(count); }
  void add_static_byte(uint8_t index, uint8_t value) {
    this->bytes_.push_back(ByteEntry{index, TemplatableValue<uint8_t, Ts...>(value)});
  }
  // Stateless lambdas (generated by ESPHome) implicitly convert to function pointers.
  void add_templated_byte(uint8_t index, uint8_t (*value)(Ts...)) {
    this->bytes_.push_back(ByteEntry{index, TemplatableValue<uint8_t, Ts...>(value)});
  }
  void set_can_id(uint32_t can_id) { this->can_id_ = TemplatableValue<uint32_t, Ts...>(can_id); }
  void set_can_id_template(uint32_t (*can_id)(Ts...)) { this->can_id_ = TemplatableValue<uint32_t, Ts...>(can_id); }

  void play(const Ts &...x) override {
    if (this->can_id_.has_value())
      this->parent_->set_can_id(this->can_id_.value().value(x...));
    for (size_t i = 0; i < this->bytes_.size(); i++)
      this->parent_->set_byte(this->bytes_[i].index, this->bytes_[i].value.value(x...));
    this->parent_->commit();
  }

 protected:
  struct ByteEntry {
    uint8_t index;
    TemplatableValue<uint8_t, Ts...> value;
  };
  FixedVector<ByteEntry> bytes_;
  optional<TemplatableValue<uint32_t, Ts...>> can_id_{};
};

/// can_gateway.set_signal: stamp a value into one declared modify.signals field
/// of a rule, or hand the field back to pass-through. `value` is physical:
/// raw = round((value - offset) / factor), saturated to the field's range
/// (two's complement when signed). NaN or enabled == false restores
/// pass-through. Loop context; publishes with one atomic bank flip.
template<typename... Ts> class SetSignalAction : public Action<Ts...>, public Parented<RulePatch> {
 public:
  TEMPLATABLE_VALUE(float, value)
  TEMPLATABLE_VALUE(bool, enabled)

  void set_field(uint8_t start_bit, uint8_t bit_len, bool big_endian, bool is_signed, float factor, float offset) {
    this->start_bit_ = start_bit;
    this->bit_len_ = bit_len;
    this->big_endian_ = big_endian;
    this->signed_ = is_signed;
    this->factor_ = factor;
    this->offset_ = offset;
  }

  void play(const Ts &...x) override {
    bool enabled = this->enabled_.has_value() ? this->enabled_.value(x...) : true;
    float value = this->value_.has_value() ? this->value_.value(x...) : NAN;
    uint32_t raw = 0;
    if (std::isnan(value)) {
      enabled = false;
    } else if (enabled) {
      raw = physical_to_raw(value, this->factor_, this->offset_, this->bit_len_, this->signed_);
    }
    this->parent_->set_signal(this->start_bit_, this->bit_len_, this->big_endian_, raw, enabled);
    this->parent_->commit();
  }

 protected:
  uint8_t start_bit_{0};
  uint8_t bit_len_{1};
  bool big_endian_{false};
  bool signed_{false};
  float factor_{1.0f};
  float offset_{0.0f};
};

/// can_gateway.send (v0.6; can_gateway.inject alias). Sends a frame on a port
/// from any automation. can_id is templatable; the payload comes from
/// DataPayload (static or templated).
template<typename... Ts>
class InjectAction : public Action<Ts...>, public Parented<GatewayPort>, public DataPayload<Ts...> {
 public:
  void set_flags(bool extended, bool rtr) {
    this->extended_ = extended;
    this->rtr_ = rtr;
  }
  void set_can_id(uint32_t can_id) { this->can_id_ = TemplatableValue<uint32_t, Ts...>(can_id); }
  void set_can_id_template(uint32_t (*func)(Ts...)) { this->can_id_ = TemplatableValue<uint32_t, Ts...>(func); }

  void play(const Ts &...x) override {
    uint32_t can_id = this->can_id_.value(x...);
    this->with_payload_(
        [this, can_id](const uint8_t *data, uint8_t len) {
          this->parent_->inject(can_id, this->extended_, this->rtr_, data, len);
        },
        x...);
  }

 protected:
  TemplatableValue<uint32_t, Ts...> can_id_{};
  bool extended_{false};
  bool rtr_{false};
};

// ---------------------------------------------------------------------------
// Cyclic-send actions: update the staged payload, start, or stop a timed
// sender. Loop context, like the timer itself.
// ---------------------------------------------------------------------------

template<typename... Ts>
class SetCyclicDataAction : public Action<Ts...>, public Parented<CyclicSend>, public DataPayload<Ts...> {
 public:
  void play(const Ts &...x) override {
    this->with_payload_([this](const uint8_t *data, uint8_t len) { this->parent_->set_data(data, len); }, x...);
  }
};

template<typename... Ts> class StartCyclicAction : public Action<Ts...>, public Parented<CyclicSend> {
 public:
  void play(const Ts &...x) override { this->parent_->start(); }
};

template<typename... Ts> class StopCyclicAction : public Action<Ts...>, public Parented<CyclicSend> {
 public:
  void play(const Ts &...x) override { this->parent_->stop(); }
};

}  // namespace esphome::can_gateway

#endif  // USE_ESP32

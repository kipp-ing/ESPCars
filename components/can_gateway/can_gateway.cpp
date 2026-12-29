#include "can_gateway.h"
#include "idle_notify.h"

#ifdef USE_ESP32

#if defined(ESPT_LATENCY) || defined(ESPT_MEMORY_GAUGE)
#include "esphome/components/loop_metrics/loop_metrics.h"
#endif

#include "esphome/core/application.h"
#include "esphome/core/hal.h"
#include "esphome/core/log.h"
#include "esphome/core/wake.h"

#include <esp_attr.h>
#include <driver/gpio.h>

#include <esp_idf_version.h>
#include <soc/soc_caps.h>

#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <type_traits>
#ifdef USE_CAN_GATEWAY_OBSERVE_TX
#include <esp_heap_caps.h>
#include <new>
#endif

// The bus-off orphan reclamation (OutstandingTracker, gateway_core.h) and the
// TX-queue occupancy gates encode driver-internal behavior of esp_driver_twai
// that was established by reading and hardware-testing IDF 5.5.6 and 6.1.1. A newer IDF
// may change any of it — e.g. mounting the next frame without a completion for
// the last one would turn the head reclaim into a double release. Before raising
// this bound, re-verify the contract points listed on OutstandingTracker, on
// join_bus_() (HAL v2) and on restart_bus_off() (classic ESP32).
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 2, 0) || \
    (ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 6, 0) && ESP_IDF_VERSION < ESP_IDF_VERSION_VAL(6, 1, 0))
#error \
    "can_gateway: revalidate the esp_driver_twai driver contract before building with an ESP-IDF other than 5.5.x or 6.1.x; set esp32: framework: version: 6.1.1"
#endif

// Private driver headers, below the guard so that a newer IDF reports the reason first.
#ifdef CAN_GATEWAY_TWAI_FD
#include <esp_timer.h>
#include <hal/twaifd_ll.h>
#endif
#ifdef USE_ESP32_VARIANT_ESP32
#include <esp_private/periph_ctrl.h>
#include <hal/twai_ll.h>
#endif

// IDF 5.5.6 and 6.1.1: v1 has one mounted frame. The C6 halts it silently at bus-off:
// eager reclaim + complete() self-healing remain required. The classic ESP32
// reports it failed (TX_INTR_LOST errata fix): no reclaim then. v2 (C5)
// mounts batches up to tx_slot_num; TBFBO=1 fails every mounted frame with a
// callback, including while bus-off. Never eagerly reclaim on v2 and never
// infer an orphan from completion order inside a batch. Both retain queued
// pointers and restart them on recovery. Sources and synchronization contract:
// OutstandingTracker in gateway_core.h; driver FSM precedes TX callbacks:
// https://github.com/espressif/esp-idf/blob/v6.1.1/components/esp_driver_twai/esp_twai_onchip.c
// https://github.com/espressif/esp-idf/blob/v6.1.1/components/esp_hal_twai/twai_hal_v1.c
// https://github.com/espressif/esp-idf/blob/v6.1.1/components/esp_hal_twai/twai_hal_v2.c
// The v2 part is proven on the C5 only (script/hil/busoff_check.py); V27 keeps other v2 chips out.

namespace esphome::can_gateway {

#ifdef ESPT_LATENCY
namespace {
constexpr uint8_t FORWARD_LATENCY_ENDPOINT = 0;
constexpr uint8_t OBSERVE_LATENCY_ENDPOINT = 1;
#if defined(USE_CAN_GATEWAY_LOG_TAP) && defined(ESPCARS_SD_LATENCY)
DRAM_ATTR TapLatencySampler tap_latency_sampler;
#endif
// Both TWAI IRQs are allocated by the same setup task at the same priority.
// RX callbacks serialize starts across both ports, and TX callbacks serialize cg_fwd ends.
DRAM_ATTR uint32_t forward_latency_sequence = 0;
#ifdef USE_CAN_GATEWAY_OBSERVE
DRAM_ATTR uint32_t observe_latency_sequence = 0;
#endif
}  // namespace
#endif

#if defined(ESPT_LATENCY) && defined(ESPCARS_SD_LATENCY) && defined(USE_CAN_GATEWAY_LOG_TAP)
void IRAM_ATTR GatewayPort::sample_tap_latency_(TapRecord &record) {
  // RX and TX-done callbacks share the TWAI IRQ level and core. Start before
  // publishing to the drain task. A dropped sample ages out as a lost start.
  if ((record.reserved = tap_latency_sampler.next_tag()) != 0)
    loop_metrics::latency_start(SD_RECORD_LATENCY_ENDPOINT, tap_latency_key(record.t_us, record.reserved));
}
#endif

ESPHOME_LOG_TAG(TAG, "can_gateway");

// on_tx_done recovers the owning TxSlot from the driver's frame pointer.
static_assert(offsetof(TxSlot, frame) == 0, "twai_frame_t must be the first TxSlot member");
static_assert(std::is_standard_layout<TxSlot>::value, "TxSlot must be standard layout");

// ---------------------------------------------------------------------------
// ISR callback shims (IRAM: they can run while flash cache is disabled, and
// CONFIG_TWAI_ISR_CACHE_SAFE requires it)
// ---------------------------------------------------------------------------

static bool IRAM_ATTR on_rx_done_cb(twai_node_handle_t handle, const twai_rx_done_event_data_t *edata, void *user_ctx) {
  auto *port = static_cast<GatewayPort *>(user_ctx);
  port->handle_rx_isr();
  return port->take_rx_isr_yield();
}

static bool IRAM_ATTR on_tx_done_cb(twai_node_handle_t, const twai_tx_done_event_data_t *edata, void *user_ctx) {
  auto *port = static_cast<GatewayPort *>(user_ctx);
  port->handle_tx_done_isr(edata);
#ifdef USE_CAN_GATEWAY_OBSERVE_TX
  return port->take_tx_isr_yield();
#else
  return false;
#endif
}

static bool IRAM_ATTR on_state_change_cb(twai_node_handle_t handle, const twai_state_change_event_data_t *edata,
                                         void *user_ctx) {
  static_cast<GatewayPort *>(user_ctx)->handle_state_change_isr(edata);
  return false;
}

static bool IRAM_ATTR on_error_cb(twai_node_handle_t handle, const twai_error_event_data_t *edata, void *user_ctx) {
  static_cast<GatewayPort *>(user_ctx)->handle_error_isr(edata->err_flags);
  return false;
}

// ---------------------------------------------------------------------------
// RulePatch: loop-task writer gate
// ---------------------------------------------------------------------------

bool RulePatch::writer_context_() {
  // Never log or query the interrupted task from an ISR.
  if (xPortInIsrContext())
    return false;
  if (xTaskGetCurrentTaskHandle() == this->loop_task_)
    return true;
  uint32_t now = millis();
  uint32_t last = this->last_writer_warn_ms_.load(std::memory_order_relaxed);
  if ((last == WRITER_WARN_NEVER || now - last >= 1000) &&
      this->last_writer_warn_ms_.compare_exchange_strong(last, now, std::memory_order_relaxed)) {
    ESP_LOGW(TAG, "Rule 0x%" PRIX32 ": rewrite requires ESPHome main-loop task", this->match_id_);
  }
  return false;
}

// ---------------------------------------------------------------------------
// GatewayRoute
// ---------------------------------------------------------------------------

GatewayRoute::GatewayRoute(GatewayPort *from, GatewayPort *to, uint8_t rule_count, bool default_accept)
    : from_(from), to_(to) {
  this->rules_.init(rule_count);
  this->table_.default_drop = !default_accept;
  for (uint8_t i = 0; i < CAN_GATEWAY_TX_SLOTS; i++) {
    this->slots_[i].route = this;
    this->slots_[i].index = i;
  }
}

void GatewayRoute::add_rule(uint32_t match_id, uint32_t match_mask, uint8_t flags, uint32_t new_id, uint64_t and_mask,
                            uint64_t or_value, RulePatch *patch, uint64_t declared_mask) {
  RuleEntry entry{};
  entry.match_id = match_id;
  entry.match_mask = match_mask;
  // Bits 0-4 are shared with the core; bits 5-6 are consumed here.
  entry.flags =
      flags & (RULE_FLAG_EXTENDED | RULE_FLAG_CHECK_RTR | RULE_FLAG_RTR_VALUE | RULE_FLAG_DROP | RULE_FLAG_HAS_PATCH);

  PatchData data{};
  data.replace_id = (flags & RULE_FLAG_REPLACE_ID) != 0;
  data.new_can_id = new_id;
  data.new_extended = (flags & RULE_FLAG_OUT_EXT) != 0;
  for (uint8_t i = 0; i < MAX_FRAME_DATA_LEN; i++) {
    data.and_mask[i] = static_cast<uint8_t>(and_mask >> (8 * i));
    data.or_value[i] = static_cast<uint8_t>(or_value >> (8 * i));
  }

  if (patch != nullptr) {
    patch->init_(data, declared_mask, match_id);
    entry.banks = patch->banks_ptr_();
  } else {
    entry.static_patch = data;
  }

  this->rules_.push_back(entry);
  this->table_.rules = &this->rules_[0];
  this->table_.rule_count = static_cast<uint8_t>(this->rules_.size());
}

void GatewayRoute::set_last_rule_e2e(uint8_t crc_index, uint8_t first, uint8_t last, uint8_t poly) {
  if (this->rules_.empty())
    return;
  E2eCrc &e2e = this->rules_.back().e2e;
  e2e.crc_index = crc_index;
  e2e.first = first;
  e2e.last = last;
  e2e.poly = poly;
}

// ---------------------------------------------------------------------------
// GatewayPort: bring-up and control plane (loop context)
// ---------------------------------------------------------------------------

bool GatewayPort::start_(GatewayRoute *route_out, const std::atomic<uint8_t> *gateway_enabled,
                         uint8_t interrupt_priority) {
#if defined(USE_CAN_GATEWAY_OBSERVE) || defined(USE_CAN_GATEWAY_OBSERVE_TX)
  this->observation_built_ = true;
#endif
#ifdef USE_CAN_GATEWAY_OBSERVE_TX
  if (!this->tx_subscribers_.empty()) {
    void *storage = heap_caps_malloc(sizeof(TxObservationRing), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (storage == nullptr) {
      ESP_LOGE(TAG, "Port %u: could not allocate TX observation ring", this->index_);
      return false;
    }
    this->observe_tx_ring_ = new (storage) TxObservationRing();
  }
#endif
  this->loop_task_ = xTaskGetCurrentTaskHandle();
  this->gateway_enabled_ = gateway_enabled;
  for (uint8_t i = 0; i < CAN_GATEWAY_INJECT_SLOTS; i++) {
    this->inject_slots_[i].port = this;
    this->inject_slots_[i].index = i;
  }

#ifdef USE_CAN_GATEWAY_OBSERVE
  // Build the observation set/ring from the codegen-registered subscribers and
  // mark the route observed if forwarding — before try_hw_filter_offload_ below
  // reads route->observed_ (B25).
  this->build_observation_(route_out);
#endif

#ifdef USE_CAN_GATEWAY_LOG_TAP
  // Datalogger tap (sd_logger S2). Allocated only on an armed port, so an
  // unarmed one keeps the null test and nothing else. Like the observation
  // ring this must exist before the node is enabled, or the first frames off
  // the wire would find a null ring.
  if (this->log_tap_enabled_) {
    this->log_tap_ring_ =
        new ObserveRing<CAN_GATEWAY_LOG_TAP_DEPTH, TapRecord>();  // NOLINT(cppcoreguidelines-owning-memory)
    if (this->log_tap_tx_) {
      this->log_tap_tx_ring_ =
          new ObserveRing<CAN_GATEWAY_LOG_TAP_TX_DEPTH, TapRecord>();  // NOLINT(cppcoreguidelines-owning-memory)
    }
    // A tapped port must not let the hardware filter drop frames the log wants,
    // for the same reason observation must not (B25).
    if (route_out != nullptr)
      route_out->mark_observed();
  }
#endif

#ifdef ESPT_MEMORY_GAUGE
  loop_metrics::memory_mark("cg_port_tables_ready");
#endif

  twai_onchip_node_config_t config{};
  config.io_cfg.tx = static_cast<gpio_num_t>(this->tx_pin_);
  config.io_cfg.rx = static_cast<gpio_num_t>(this->rx_pin_);
  config.io_cfg.quanta_clk_out = GPIO_NUM_NC;
  config.io_cfg.bus_off_indicator = GPIO_NUM_NC;
  config.bit_timing.bitrate = this->bit_rate_;
  // Keep unlimited retries: a bus without an ACKing peer is outside the design
  // envelope (F-069, #161). IDF 6.1.1 has no TX flush; see ARCHITECTURE row (n).
  config.fail_retry_cnt = -1;
  config.tx_queue_depth = this->tx_queue_depth_;
  config.intr_priority = interrupt_priority;
  config.flags.enable_listen_only = this->listen_only_;
  config.flags.enable_self_test = this->self_test_;
  // Note: flags.enable_loopback deliberately NOT exposed — the ESP32-C6
  // TWAI core has no loopback mode bit (twai_ll_set_mode ignores it).

  // These nodes live for the firmware lifetime. Never wait for the driver's TX-idle
  // event. If node teardown is added, unpublish its group before deleting the node.
#ifdef USE_CAN_GATEWAY_IDLE_NOTIFY
  if (!idle_notify_begin(this->index_)) {
    ESP_LOGE(TAG, "Port %u: could not start TX-idle event capture", this->index_);
    return false;
  }
#endif
  const auto allocation = twai_new_node_onchip(&config, &this->node_);
#ifdef USE_CAN_GATEWAY_IDLE_NOTIFY
  const bool captured_idle_group = idle_notify_end(allocation == ESP_OK);
#endif
  if (allocation != ESP_OK) {
    ESP_LOGE(TAG, "Port %u: controller allocation failed", this->index_);
    return false;
  }
#ifdef USE_CAN_GATEWAY_IDLE_NOTIFY
  if (!captured_idle_group) {
    ESP_LOGW(TAG,
             "Port %u: TX-idle suppression off on ESP-IDF %d.%d.%d (captured %u groups, expected one non-null group)",
             this->index_, ESP_IDF_VERSION_MAJOR, ESP_IDF_VERSION_MINOR, ESP_IDF_VERSION_PATCH,
             idle_notify_captured(this->index_));
  }
#endif

#ifdef ESPT_MEMORY_GAUGE
  loop_metrics::memory_mark("cg_node_created");
#endif

  // Filter offload must happen while the node is still disabled. The route is
  // passed in because route_out_ is only wired after all ports are up.
  this->try_hw_filter_offload_(route_out);
#ifdef ESPT_MEMORY_GAUGE
  loop_metrics::memory_mark("cg_filters_ready");
#endif

  twai_event_callbacks_t callbacks{};
  callbacks.on_rx_done = on_rx_done_cb;
  callbacks.on_tx_done = on_tx_done_cb;
  callbacks.on_state_change = on_state_change_cb;
  callbacks.on_error = on_error_cb;
  if (twai_node_register_event_callbacks(this->node_, &callbacks, this) != ESP_OK) {
    ESP_LOGE(TAG, "Port %u: callback registration failed", this->index_);
    return false;
  }

#ifdef CAN_GATEWAY_ENABLE_WAITS_FOR_BUS
  if (!this->join_bus_()) {
    this->waiting_for_bus_ = true;
    ESP_LOGE(TAG,
             "Port %u: not started, no bus idle on RXD (GPIO%d) within %" PRIu32
             " bits: held dominant, or traffic without a gap (wrong bit rate?). Retrying every %" PRIu32 " ms",
             this->index_, this->rx_pin_, JOIN_LIMIT_BITS, JOIN_RETRY_MS);
    return true;
  }
#endif
  return this->enable_();
}

#ifdef CAN_GATEWAY_ENABLE_WAITS_FOR_BUS
bool GatewayPort::join_bus_() {
  // twai_node_enable() sets ENA and then polls FCSI without a limit (IDF 6.1.1 twai_hal_v2.c
  // twai_hal_start). The controller raises FCSI once it has seen 11 recessive bits in a row.
  // Do the same with a limit: after success the driver's own poll finds FCSI set and returns at
  // once, so no RXD fault can block it, whenever it starts. The CPU interrupt is still off here,
  // so nothing else clears FCSI. Contract with the driver: the enable polls this same flag and does
  // not clear it first, and controller number = port index (first free one, ports start in order).
  auto *hw = TWAIFD_LL_GET_HW(this->index_);
  const int64_t limit_us = static_cast<int64_t>(JOIN_LIMIT_BITS) * 1000000 / this->bit_rate_;
  twaifd_ll_clr_intr_status(hw, TWAIFD_LL_INTR_FSM_CHANGE);
  const int64_t start_us = esp_timer_get_time();
  twaifd_ll_enable_hw(hw, true);
  bool expired = false;
  while ((twaifd_ll_get_intr_status(hw) & TWAIFD_LL_INTR_FSM_CHANGE) == 0) {
    if (expired) {
      // Off again: a waiting port neither acknowledges nor collects frames.
      twaifd_ll_enable_hw(hw, false);
      return false;
    }
    // One more look after the limit: a preempted loop must not discard a success.
    expired = esp_timer_get_time() - start_us >= limit_us;
  }
  return true;
}

bool GatewayPort::retry_start_() {
  if (!this->join_bus_())
    return false;
  this->waiting_for_bus_ = false;
  if (!this->enable_()) {
    this->waiting_for_bus_ = true;
    return false;
  }
  ESP_LOGI(TAG, "Port %u: bus idle seen, started", this->index_);
  return true;
}
#endif

bool GatewayPort::enable_() {
  if (twai_node_enable(this->node_) != ESP_OK) {
    ESP_LOGE(TAG, "Port %u: enable failed", this->index_);
#ifdef CAN_GATEWAY_ENABLE_WAITS_FOR_BUS
    // join_bus_() switched the controller on: off again, or it acknowledges frames nobody reads.
    twaifd_ll_enable_hw(TWAIFD_LL_GET_HW(this->index_), false);
#endif
    return false;
  }

#ifdef USE_BINARY_SENSOR
  if (this->bus_off_sensor_ != nullptr)
    this->bus_off_sensor_->publish_state(this->is_bus_off());
#endif

  if (this->open_drain_tx_) {
    // Bench aid: both controllers on one wire without
    // transceivers. Requires an external pull-up; never with a transceiver.
    gpio_set_direction(static_cast<gpio_num_t>(this->tx_pin_), GPIO_MODE_INPUT_OUTPUT_OD);
  }
  return true;
}

void GatewayPort::try_hw_filter_offload_(const GatewayRoute *route) {
  // A single accept rule + default drop + no RTR constraint collapses onto
  // the C6's one hardware mask filter; everything else keeps accept-all and
  // the software table decides. Forwarding behavior is identical either way
  // (the rule still runs in software for patching), but diagnostics are not:
  // frames the hardware rejects never reach the RX ISR, so they would vanish
  // from the filtered counter, the bus statistics, and the last_frame
  // snapshot. The offload therefore only engages when no such consumer
  // exists for this port.
#ifndef USE_CAN_GATEWAY_STATS
#ifdef USE_CAN_GATEWAY_ISR_HOOK
  if (this->isr_frame_hook_ != nullptr)
    return;  // the hook needs frames rejected by the route too
#endif
#ifdef USE_CAN_GATEWAY_SNAPSHOT
  if (this->snapshot_ring_ != nullptr)
    return;
#endif
  if (route == nullptr || !route->table_.default_drop || route->rules_.size() != 1 || route->observed_)
    return;
  const RuleEntry &rule = route->rules_[0];
  if (rule.is_drop() || (rule.flags & RULE_FLAG_CHECK_RTR) != 0)
    return;

  twai_mask_filter_config_t filter{};
  filter.id = rule.match_id;
  filter.mask = rule.match_mask;
  filter.is_ext = (rule.flags & RULE_FLAG_EXTENDED) != 0;
  this->hw_filter_engaged_ = twai_node_config_mask_filter(this->node_, 0, &filter) == ESP_OK;
#else
  (void) route;
#endif
}

bool GatewayPort::read_error_counters(uint16_t &tec, uint16_t &rec) const {
  if (this->node_ == nullptr)
    return false;
  twai_node_status_t status{};
  if (twai_node_get_info(this->node_, &status, nullptr) != ESP_OK)
    return false;
  tec = status.tx_error_count;
  rec = status.rx_error_count;
  return true;
}

bool IRAM_ATTR GatewayPort::inject(uint32_t can_id, bool extended, bool rtr, const uint8_t *data, uint8_t len) {
  // An ISR reports the interrupted task handle. Refuse before task APIs, logging
  // or any TX state access; the counter is safe even in a cache-off ISR. Only
  // this guard is IRAM; the body below runs in task context from flash.
  if (xPortInIsrContext()) {
    count(this->counters_.inject_isr_refusals);
    return false;
  }
  return this->inject_task_(can_id, extended, rtr, data, len);
}

bool GatewayPort::inject_task_(uint32_t can_id, bool extended, bool rtr, const uint8_t *data, uint8_t len,
                               bool *backpressure) {
  bool capacity_refused = false;
  const char *fail_reason = nullptr;
  InjectRefusal refusal = inject_gate(
      xTaskGetCurrentTaskHandle() == this->loop_task_, this->node_ != nullptr && !this->listen_only_,
      this->running_.load(std::memory_order_relaxed) != 0,
      this->gateway_enabled_ && this->gateway_enabled_->load(std::memory_order_relaxed), this->is_bus_off());
  if (refusal != InjectRefusal::NONE) {
    fail_reason = inject_refusal_str(refusal);
  } else {
    uint8_t slot_index = this->inject_pool_.acquire();
    if (slot_index == SLOT_NONE) {
      fail_reason = "no inject slot free";
      capacity_refused = true;
    } else {
      TxSlot &slot = this->inject_slots_[slot_index];
      if (len > MAX_FRAME_DATA_LEN)
        len = MAX_FRAME_DATA_LEN;
      slot.frame.header = {};
      slot.frame.header.id = can_id & (extended ? MAX_EXTENDED_ID : MAX_STANDARD_ID);
      slot.frame.header.ide = extended;
      slot.frame.header.rtr = rtr;
      slot.frame.header.dlc = rtr ? 0 : len;
      if (!rtr && len > 0 && data != nullptr)
        std::memcpy(slot.payload, data, len);
      slot.frame.buffer = slot.payload;
      // TX contract: the driver rejects the frame unless buffer_len agrees
      // with header.dlc (esp_twai_onchip.c _node_queue_tx).
      slot.frame.buffer_len = rtr ? 0 : len;
      // Critical section: the bus-off check, the switch re-read, the occupancy
      // gate, the transmit and the tracker push are all one atomic step against
      // the TWAI ISRs.
      // Interrupt masking on the single-core C6 is sufficient; the ISRs
      // themselves never lock. Both driver calls are non-blocking (timeout 0).
      //
      // Ordering: transmit + push must not be split, or an interleaved forward
      // from the peer's RX ISR would break the tracker's submission-order
      // mirror of the driver queue.
      //
      // Bus-off: the state mirror is re-read HERE, with interrupts already
      // masked, because that is the only point at which it stays true until the
      // hand-off. Reaching twai_node_transmit while bus-off hits
      // _node_queue_tx's ESP_RETURN_ON_FALSE_ISR guard ("node is bus off",
      // esp_twai_onchip.c), which expands to ESP_EARLY_LOGE -> esp_rom_printf:
      // a busy-wait UART write of ~48 characters, ~4 ms at 115200 baud, with
      // every interrupt masked. It takes no lock and so does not abort -- it
      // simply stops the machine long enough to overrun both TWAI RX FIFOs
      // (~20 frames on a 500 kbit/s bus), silently losing traffic on both
      // ports. Cost of the re-read: one relaxed atomic load.
      //
      // Switch: re-read here too, so a set_enabled(false) that completed on
      // either core before this point is honored at the hand-off, not only at
      // the early gate above. One more relaxed atomic load.
      //
      // Occupancy: when the driver's TX queue is full, the task-context branch
      // of _node_queue_tx reports through ESP_RETURN_ON_FALSE -> ESP_LOGE, and
      // that path does take a lock -- newlib's lock_acquire_generic sees
      // xPortCanYield() == false inside a critical section, treats it as ISR
      // context and abort()s (a device reset). outstanding_ counts mounted +
      // queued pointers; keeping that total below tx_queue_depth_ guarantees
      // spare queue capacity before calling the driver. This conservatively
      // sheds mounted capacity the driver could still accept:
      // one slot on v1, up to tx_slot_num on v2. Keep the SAME total limit on
      // both HALs: mounted + queued + held <= tx_queue_depth_. A batch was already
      // tracked at submission, so it needs no extra tracker/pool capacity.
      portENTER_CRITICAL(&this->mux_);
      bool bus_off = this->is_bus_off();
      bool tx_enabled = this->gateway_enabled_ && this->gateway_enabled_->load(std::memory_order_relaxed);
      bool accepted = false, has_capacity = false;
      if (!bus_off && tx_enabled && this->tx_pending_() < this->tx_queue_depth_) {
        has_capacity = true;
        accepted = this->submit_or_hold_(&slot);
      }
      portEXIT_CRITICAL(&this->mux_);
      if (!accepted) {
        this->inject_pool_.release(slot_index);
        refusal = !tx_enabled ? InjectRefusal::TX_OFF : (bus_off ? InjectRefusal::BUS_OFF : InjectRefusal::NONE);
        capacity_refused = refusal == InjectRefusal::NONE && !has_capacity;
        // Only the occupancy gate proves a full queue; a refusal past it may be a node not ready (#171).
        fail_reason = refusal != InjectRefusal::NONE
                          ? inject_refusal_str(refusal)
                          : (has_capacity ? "driver refused: queue full or not ready" : "tx queue full");
      } else {
        count(this->counters_.injected);
        if (backpressure != nullptr)
          *backpressure = false;
        return true;
      }
    }
  }
  // Count task refusals independently of the per-second log throttle. The
  // switch-off DEBUG line has its own stamp, so cyclic refusals while the
  // switch is off cannot mask a WARN-class refusal on the same port.
  const bool tx_off = refusal == InjectRefusal::TX_OFF;
  if (!tx_off)
    count(this->counters_.inject_refused);
  std::atomic<uint32_t> &stamp = tx_off ? this->last_inject_off_ms_ : this->last_inject_warn_ms_;
  uint32_t now = millis();
  uint32_t last = stamp.load(std::memory_order_relaxed);
  if (now - last >= 1000 && stamp.compare_exchange_strong(last, now, std::memory_order_relaxed)) {
    if (tx_off) {
      ESP_LOGD(TAG, "Port %u: inject failed (%s)", this->index_, fail_reason);
    } else {
      ESP_LOGW(TAG, "Port %u: inject failed (%s)", this->index_, fail_reason);
    }
  }
  if (backpressure != nullptr)
    *backpressure = capacity_refused;
  return false;
}

#ifdef USE_ESP32_VARIANT_ESP32
// The classic ESP32 counts receive errors in reset mode and during a recovery too, and a recovery
// ends only with TEC and REC at 0. The driver clears REC once, at bus-off entry; noise after that
// kept the port bus-off for good (#328, errata TWAI-3.13.1). REC cannot be written while bus-off,
// but a new bus-off clears it: TEC 255, after which the recovery takes the full 128 x 11 recessive
// bits. The peripheral reset before it, the driver's own errata sequence (twai_hal_backup_config,
// twai_hal_restore_config), drops what the noise left inside the controller: without it TEC rose by
// about 70 with every frame sent after the recovery, up to the next bus-off.
// Contract with the driver: TX_BUFF_OCCUPIED is already clear in its state flags at bus-off, and
// twai_node_recover() sets RECOVERING, so the reset leaves the flags true.
// Call it under mux_, right before twai_node_recover(): that masks the TWAI ISR of this core.
// https://docs.espressif.com/projects/esp-chip-errata/en/latest/esp32/03-errata-description/index.html
static void restart_bus_off() {
  twai_dev_t *hw = TWAI_LL_GET_HW(0);  // the only controller of this chip
  // Off the bus with REC 0: a recovery can run and end. Back on it with TEC 0: the recovery is complete and its
  // interrupt pending. Back on it with TEC left: the driver's errata reset ended the bus-off early, without a
  // report, and the port would stay in BUS_OFF for good (#331).
  if ((twai_ll_get_status(hw) & TWAI_LL_STATUS_BS) ? twai_ll_get_rec(hw) == 0 : twai_ll_get_tec(hw) == 0)
    return;
  twai_ll_reg_save_t regs;
  twai_ll_enter_reset_mode(hw);  // a stalled recovery has left it
  twai_ll_save_reg(hw, &regs);
  regs.tx_error_counter_reg = regs.rx_error_counter_reg = 0;
  PERIPH_RCC_ATOMIC() { twai_ll_reset_register(0); }
  twai_ll_enter_reset_mode(hw);
  twai_ll_enable_extended_reg_layout(hw);
  twai_ll_restore_reg(hw, &regs);
  twai_ll_set_tec(hw, 255);
  // The driver already reported this bus-off.
  (void) twai_ll_get_and_clear_intrs(hw);
}
#endif

void GatewayPort::loop_(uint32_t now_ms) {
  uint8_t state = this->state_.load(std::memory_order_relaxed);
#ifdef USE_CAN_GATEWAY_TX_PRIORITY
  if (this->tx_priority_) {
    portENTER_CRITICAL(&this->mux_);
    state = this->state_.load(std::memory_order_relaxed);
    if (state == static_cast<uint8_t>(TWAI_ERROR_BUS_OFF)) {
      this->drop_held_(this->counters_.tx_fail);
    } else if (!this->gateway_enabled_->load(std::memory_order_relaxed)) {
      // Drop the backlog, including frames from an RX ISR already past its switch gate.
      this->drop_held_(this->tx_switch_drops_);
    } else {
      this->kick_held_();
    }
    portEXIT_CRITICAL(&this->mux_);
  }
#endif
  if (state != this->last_loop_state_) {
    bool was_bus_off = this->last_loop_state_ == static_cast<uint8_t>(TWAI_ERROR_BUS_OFF);
    this->last_loop_state_ = state;
    if (state == static_cast<uint8_t>(TWAI_ERROR_BUS_OFF)) {
      // Schedule recovery, tell the application. Everything here is loop
      // context; the ISR only stored the state atomic.
      ESP_LOGW(TAG, "Port %u: bus-off, starting recovery", this->index_);
      this->backoff_.on_bus_off(now_ms);
      this->bus_off_callback_.call();
#ifdef USE_BINARY_SENSOR
      if (this->bus_off_sensor_ != nullptr)
        this->bus_off_sensor_->publish_state(true);
#endif
    } else if (was_bus_off) {
      ESP_LOGI(TAG, "Port %u: recovered", this->index_);
      count(this->counters_.recoveries);
      this->backoff_.on_recovered(now_ms);
      this->recovered_callback_.call();
#ifdef USE_BINARY_SENSOR
      if (this->bus_off_sensor_ != nullptr)
        this->bus_off_sensor_->publish_state(false);
#endif
    }
  }

  const bool attempt = state == static_cast<uint8_t>(TWAI_ERROR_BUS_OFF) && this->backoff_.should_attempt(now_ms);
  if (state == static_cast<uint8_t>(TWAI_ERROR_BUS_OFF)) {
    // Drop, reclaim and recover are one step against the ISRs. A recovery and the next
    // bus-off can both fall between two passes, or between the drop above and this point (#298).
    // A recovery started past them would leave an orphan in the tracker or send a held
    // frame from before the bus-off. twai_node_recover() cannot log here, state_ mirrors
    // the driver's state.
    portENTER_CRITICAL(&this->mux_);
    if (this->state_.load(std::memory_order_relaxed) == static_cast<uint8_t>(TWAI_ERROR_BUS_OFF)) {
#ifdef USE_CAN_GATEWAY_TX_PRIORITY
      if (this->tx_priority_)
        this->drop_held_(this->counters_.tx_fail);
#endif
#ifndef CAN_GATEWAY_TWAI_FD
      // Free the slot of a frame the driver halted without a completion (see
      // OutstandingTracker), else the port can stay mute. Queued frames stay
      // tracked: the driver replays them after recovery. HAL v1 only: every
      // mounted v2 frame completes through on_tx_done.
      TxSlot *orphan = nullptr;
      if (this->bus_off_head_halted_.load(std::memory_order_relaxed) && this->outstanding_.peek_head(orphan)) {
        if (this->owns_slot_(orphan)) {
          this->outstanding_.reclaim_head(orphan);
          this->reclaim_orphan_(orphan);
        } else {
          count(this->counters_.double_release_refusals);
        }
      }
      this->bus_off_head_halted_.store(false, std::memory_order_relaxed);
#endif
      if (attempt) {
#ifdef USE_ESP32_VARIANT_ESP32
        restart_bus_off();
#endif
        twai_node_recover(this->node_);
      }
    }
    portEXIT_CRITICAL(&this->mux_);
  }

  if (attempt) {
    // Re-arm at the doubled delay in case the bus stays dead; the schedule only
    // resets after a stable-on-bus period.
    this->backoff_.on_bus_off(now_ms);
  } else if (state == static_cast<uint8_t>(TWAI_ERROR_ACTIVE)) {
    this->backoff_.on_stable_tick(now_ms);
  }

#if defined(USE_CAN_GATEWAY_SNAPSHOT) && defined(USE_TEXT_SENSOR)
  if (this->snapshot_ring_ != nullptr && this->last_frame_sensor_ != nullptr &&
      now_ms - this->last_snapshot_publish_ms_ >= this->snapshot_throttle_ms_) {
    FrameSnapshot snapshot;
    if (this->snapshot_ring_->read_latest(snapshot)) {
      this->last_snapshot_publish_ms_ = now_ms;
      // e.g. "0x2A0 [8] 01 02 03 04 05 06 07 08" / "0x18DAF110 X [0] RTR"
      char buffer[48];
      int written = snprintf(buffer, sizeof(buffer), "0x%" PRIX32 "%s [%u]%s", snapshot.can_id,
                             snapshot.extended ? " X" : "", snapshot.dlc, snapshot.rtr ? " RTR" : "");
      if (!snapshot.rtr && snapshot.dlc > 0 && written < static_cast<int>(sizeof(buffer)) - 1) {
        buffer[written++] = ' ';
        format_hex_pretty_to(buffer + written, sizeof(buffer) - written, snapshot.data, snapshot.dlc, ' ');
      }
      this->last_frame_sensor_->publish_state(buffer);
    }
  }
#endif

  // bus_err = genuine bus faults, derived from upward TEC/REC movement. A benign
  // arbitration loss leaves TEC/REC untouched, and its error flag is
  // indistinguishable from a real one on the C6 TWAIFD (see handle_error_isr),
  // so counting error events would inflate bus_err on any contended bus. TEC/REC
  // are read here in loop context because they are not cache-safe to read in the
  // ISR, and only on an interval — a driver status call per loop pass would be
  // wasted work on a healthy bus. Genuine errors add +8 (TEC) or +1 (REC) each;
  // recovery resets them downward, which is ignored.
  if (now_ms - this->last_err_poll_ms_ >= ERR_POLL_INTERVAL_MS) {
    this->last_err_poll_ms_ = now_ms;
    uint16_t tec = 0;
    uint16_t rec = 0;
    if (this->read_error_counters(tec, rec)) {
      if (this->err_counters_seeded_) {
        uint32_t delta = 0;
        if (tec > this->last_tec_)
          delta += static_cast<uint32_t>(tec - this->last_tec_);
        if (rec > this->last_rec_)
          delta += static_cast<uint32_t>(rec - this->last_rec_);
        if (delta > 0)
          this->counters_.bus_err.fetch_add(delta, std::memory_order_relaxed);
      }
      this->last_tec_ = tec;
      this->last_rec_ = rec;
      this->err_counters_seeded_ = true;
    }
  }

#ifdef USE_CAN_GATEWAY_OBSERVE
  // Drain the observation ring and dispatch to the decode / subscription
  // consumers (A14). Bounded per pass (B21); allocation-free (N8).
  this->drain_observations_();
#endif
#ifdef USE_CAN_GATEWAY_OBSERVE_TX
  this->drain_tx_observations_();
#endif
}

#ifdef USE_CAN_GATEWAY_OBSERVE
void GatewayPort::subscribe(uint32_t can_id, bool extended, FrameCallbackFn fn, void *ctx) {
  if (this->observation_built_) {
    ESP_LOGE(TAG, "Port %u CAN ID 0x%" PRIX32 ": subscriptions must be registered at codegen, before setup",
             this->index_, can_id);
    return;
  }
  this->subscribers_.push_back(FrameSubscriber{can_id, extended, false, fn, ctx});
  this->observed_ = true;
}

void GatewayPort::subscribe_all(FrameCallbackFn fn, void *ctx) {
  if (this->observation_built_) {
    ESP_LOGE(TAG, "Port %u CAN ID all: subscriptions must be registered at codegen, before setup", this->index_);
    return;
  }
  this->subscribers_.push_back(FrameSubscriber{0, false, true, fn, ctx});
  this->observe_all_ = true;
  this->observed_ = true;
}

void GatewayPort::build_observation_(GatewayRoute *route_out) {
  if (!this->observed_)
    return;  // no consumer: no set, no ring, byte-identical fast path (B26)
  // Static sorted membership set for the ISR (A14). Built once from the
  // subscribers registered at codegen; const afterward.
  this->subscribed_set_ = new SubscribedSet<CAN_GATEWAY_MAX_OBSERVE_IDS>();  // NOLINT(cppcoreguidelines-owning-memory)
  for (const auto &sub : this->subscribers_) {
    if (!sub.all && !this->subscribed_set_->insert(sub.can_id, sub.extended) && !this->observe_all_) {
      ESP_LOGW(TAG, "Port %u: over %u subscribed IDs; extra IDs will not be observed", this->index_,
               CAN_GATEWAY_MAX_OBSERVE_IDS);
    }
  }
  this->observe_ring_ =
      new ObserveRing<CAN_GATEWAY_OBSERVE_QUEUE_DEPTH, ObservationRecord>();  // NOLINT(cppcoreguidelines-owning-memory)
  this->rx_staging_frame_.buffer = this->rx_staging_payload_;
  // A forwarding port that also observes must keep the hardware filter offload
  // off, or hardware-rejected frames would never reach the ring (B25).
  if (route_out != nullptr)
    route_out->mark_observed();
}

void GatewayPort::drain_observations_() {
  if (this->observe_ring_ == nullptr)
    return;
  // Clear before draining: a record staged after this point wakes again.
  this->observe_wake_pending_.store(0, std::memory_order_seq_cst);
  // Bounded drain (B21): at most max_frames_per_loop records this pass, the rest
  // wait for the next loop, so a busy bus cannot stretch one loop iteration.
  ObservationRecord record;
  uint8_t drained = 0;
  while (drained < this->max_frames_per_loop_ && this->observe_ring_->pop(record)) {
#ifdef ESPT_LATENCY
    loop_metrics::latency_end(OBSERVE_LATENCY_ENDPOINT, record.latency_key);
#endif
    dispatch_record(this->subscribers_.data(), static_cast<uint16_t>(this->subscribers_.size()), record);
    drained++;
  }
  // The bound left records behind: run the next pass now, not at the next tick.
  if (!this->observe_ring_->empty() && this->observe_wake_pending_.load(std::memory_order_seq_cst) == 0) {
    this->observe_wake_pending_.store(1, std::memory_order_seq_cst);
    wake_loop_threadsafe();
  }
}
#endif

#ifdef USE_CAN_GATEWAY_OBSERVE_TX
void GatewayPort::subscribe_tx(TxFrameCallbackFn fn, void *ctx) {
  if (this->observation_built_) {
    ESP_LOGE(TAG, "Port %u TX: subscriptions must be registered before setup", this->index_);
    return;
  }
  this->tx_subscribers_.push_back({fn, ctx});
}

void GatewayPort::drain_tx_observations_() {
  if (this->observe_tx_ring_ == nullptr)
    return;
  this->observe_tx_wake_pending_.store(0, std::memory_order_seq_cst);
  TxObservationRecord record;
  for (uint8_t drained = 0; drained < this->max_frames_per_loop_ && this->observe_tx_ring_->pop(record); drained++) {
    const TxFrameView view{record.can_id, record.data, record.dlc,     record.extended,
                           record.rtr,    record.t_us, record.injected};
    for (const auto &sub : this->tx_subscribers_)
      sub.fn(sub.ctx, view);
  }
  if (!this->observe_tx_ring_->empty() && this->observe_tx_wake_pending_.load(std::memory_order_seq_cst) == 0) {
    this->observe_tx_wake_pending_.store(1, std::memory_order_seq_cst);
    wake_loop_threadsafe();
  }
}
#endif

#ifdef USE_CAN_GATEWAY_STATS
void GatewayPort::log_statistics_(uint32_t now_ms) {
  const uint32_t rx = this->rx_bits_.load(std::memory_order_relaxed);
  const uint32_t tx = this->tx_bits_.load(std::memory_order_relaxed);
  const uint32_t elapsed_ms = now_ms - this->last_log_ms_;
  // With traffic stopped, these MUST drain to zero; retained ownership exposes
  // missing callbacks/slot leaks. Samples during traffic are diagnostics only.
  portENTER_CRITICAL(&this->mux_);
  const uint8_t tracked = this->outstanding_.size();
  const uint8_t inject_used = this->inject_pool_.in_use();
  portEXIT_CRITICAL(&this->mux_);
  const uint32_t untracked = this->counters_.untracked_completions.load(std::memory_order_relaxed);
  const uint32_t double_release = this->counters_.double_release_refusals.load(std::memory_order_relaxed);
  const uint32_t inject_refusals = this->counters_.inject_isr_refusals.load(std::memory_order_relaxed);

#ifdef USE_CAN_GATEWAY_TX_PRIORITY
  const uint32_t switch_drops = this->tx_switch_drops();
#define TX_SWITCH_DROP_FORMAT ", tx_switch_drops %" PRIu32
#define TX_SWITCH_DROP_ARG , switch_drops
#else
#define TX_SWITCH_DROP_FORMAT
#define TX_SWITCH_DROP_ARG
#endif
#ifdef USE_CAN_GATEWAY_IDLE_NOTIFY
  const uint32_t idle_skips = idle_notify_suppressed(this->index_);
#define TX_IDLE_FORMAT ", idle_skip %" PRIu32
#define TX_IDLE_ARG , idle_skips
#else
#define TX_IDLE_FORMAT
#define TX_IDLE_ARG
#endif
#define TX_OWNERSHIP_FORMAT \
  "TX ownership: untracked_completions %" PRIu32 ", double_release_refusals %" PRIu32 \
  ", outstanding %u, inject_pool_used %u, inject_isr_refusals %" PRIu32 TX_SWITCH_DROP_FORMAT TX_IDLE_FORMAT
  // Seed the load window on the first sample, excluding idle boot time.
  if (this->log_seeded_ && elapsed_ms > 0) {
    const uint32_t rx_delta = rx - this->last_log_rx_bits_;
    const uint32_t tx_delta = tx - this->last_log_tx_bits_;
    const float capacity = static_cast<float>(this->bit_rate_) * static_cast<float>(elapsed_ms) / 1000.0f;
    const float rx_load = capacity > 0.0f ? 100.0f * static_cast<float>(rx_delta) / capacity : 0.0f;
    const float tx_load = capacity > 0.0f ? 100.0f * static_cast<float>(tx_delta) / capacity : 0.0f;
    uint16_t tec = 0;
    uint16_t rec = 0;
    this->read_error_counters(tec, rec);
    ESP_LOGI(TAG,
             "Port %u stats: bus load %.1f%% (rx %.1f%% / tx %.1f%%), bus_err %" PRIu32 ", err_events %" PRIu32
             ", tx_fail %" PRIu32 ", TEC %u, REC %u; " TX_OWNERSHIP_FORMAT,
             this->index_, rx_load + tx_load, rx_load, tx_load, this->counters_.bus_err.load(std::memory_order_relaxed),
             this->counters_.err_events.load(std::memory_order_relaxed),
             this->counters_.tx_fail.load(std::memory_order_relaxed), tec, rec, untracked, double_release, tracked,
             inject_used, inject_refusals TX_SWITCH_DROP_ARG TX_IDLE_ARG);
  } else {
    ESP_LOGI(TAG, "Port %u stats: " TX_OWNERSHIP_FORMAT, this->index_, untracked, double_release, tracked, inject_used,
             inject_refusals TX_SWITCH_DROP_ARG TX_IDLE_ARG);
  }
#undef TX_OWNERSHIP_FORMAT
#undef TX_IDLE_FORMAT
#undef TX_IDLE_ARG
#undef TX_SWITCH_DROP_FORMAT
#undef TX_SWITCH_DROP_ARG
  this->log_seeded_ = true;
  this->last_log_rx_bits_ = rx;
  this->last_log_tx_bits_ = tx;
  this->last_log_ms_ = now_ms;
}

#ifdef USE_CAN_GATEWAY_ID_STATS
void GatewayPort::arm_id_timings_log_() {
  // Only ARM the per-ID dump here; the lines are emitted a bounded few per loop
  // pass by log_id_timings_step_(). Writing the whole table from this one call
  // is what made a 128-entry table (id_timings_max) cost up to 128 lines per
  // port in a single pass — ~1.5 s of blocking UART on both ports against a
  // ~16 ms loop period, which trips ESPHome's "took a long time" warning,
  // resyncs every CyclicSend schedule and overflows the observation ring.
  // Nothing is dropped: the dump resumes where it left off, and the one case
  // that does lose lines (a dump still running when the next interval arrives)
  // says so in the log below.
  if (this->id_timing_ != nullptr) {
    if (this->id_log_active_) {
      // The previous dump had not finished when this interval came round. Say
      // so rather than restart silently: the entries from id_log_cursor_ on
      // were never printed for that interval.
      ESP_LOGW(TAG, "  Port %u ID timings: previous dump cut short after %u of %u entries", this->index_,
               this->id_log_cursor_, this->id_log_total_);
    }
    // Snapshot the size: the RX ISR appends while we walk, and entries are
    // append-only (an ID keeps its index for the table's lifetime), so walking
    // [0, total) stays consistent. IDs first seen mid-dump are printed by the
    // next interval, not skipped.
    this->id_log_cursor_ = 0;
    this->id_log_total_ = this->id_timing_->size();
    this->id_log_active_ = this->id_log_total_ > 0;
  }
}

void GatewayPort::log_id_timings_step_() {
  if (!this->id_log_active_)
    return;
  uint16_t emitted = 0;
  while (this->id_log_cursor_ < this->id_log_total_ && emitted < ID_LOG_LINES_PER_PASS) {
    // Copy one entry with this port's interrupts masked so its 64-bit period
    // sum is not torn by a concurrent record() from the RX ISR (single-core).
    portENTER_CRITICAL(&this->mux_);
    IdTimingEntry entry = this->id_timing_->entry(this->id_log_cursor_);
    portEXIT_CRITICAL(&this->mux_);
    this->id_log_cursor_++;
    emitted++;
    if (entry.count > 1) {
      uint32_t avg_us = static_cast<uint32_t>(entry.sum_period_us / (entry.count - 1));
      ESP_LOGI(TAG, "  Port %u ID 0x%" PRIX32 "%s: avg %" PRIu32 " us, n %" PRIu32, this->index_, entry.can_id,
               entry.extended ? LOG_STR_LITERAL(" X") : "", avg_us, entry.count);
    } else {
      ESP_LOGI(TAG, "  Port %u ID 0x%" PRIX32 "%s: n %" PRIu32, this->index_, entry.can_id,
               entry.extended ? LOG_STR_LITERAL(" X") : "", entry.count);
    }
  }
  if (this->id_log_cursor_ < this->id_log_total_)
    return;  // the rest continues on the next loop pass
  this->id_log_active_ = false;
  uint32_t overflow = this->id_timing_->overflow();
  if (overflow > 0) {
    ESP_LOGW(TAG, "  Port %u ID table full: %" PRIu32 " frames untracked (raise id_timings_max)", this->index_,
             overflow);
  }
}
#endif
#endif

// ---------------------------------------------------------------------------
// GatewayPort: data plane (ISR context, IRAM)
// ---------------------------------------------------------------------------

void IRAM_ATTR GatewayPort::handle_rx_isr() {
  GatewayRoute *route = this->route_out_;
  if (route == nullptr) {
    // No outbound route. Any RX consumer — statistics, snapshot, direct ISR
    // hook, observation ring (A12/B20), or datalogger tap — receives into the
    // static staging frame, even without routes, decoders or triggers. Found on
    // the bench as a port with only `log_tap: true` that never received a
    // frame — bus load 0.0 % against a live, several-hundred-frames/s sender,
    // because leaving the frame to the driver also skips run_rx_taps_()
    // (private/notes/HANDOVER-guest-bms.md §8). A true destination-only port
    // has no consumer and lets the driver discard the frame (v0.5 behavior).
#ifdef CAN_GATEWAY_HAS_RX_TAPS
    if (this->rx_taps_active_())
      this->receive_into_staging_();
#endif
    return;
  }

  // These three gates decide whether the frame is FORWARDED, not whether it is
  // received. Order is unchanged — enable -> destination alive -> TX slot — and
  // each still counts its shed exactly once, before anything else. What follows
  // a shed is tap_shed_frame_(): the frame was on this port's wire regardless of
  // where it was headed, so it is still retrieved (into the staging frame) and
  // still tapped, keeping observation, snapshot and bus load alive on a port
  // whose forwarding is shed (Issue #1). Only a port that consumes nothing
  // leaves the frame to the driver, which discards it.
  if (!this->gateway_enabled_->load(std::memory_order_relaxed)) {
    count(route->counters_.disabled);
    this->tap_shed_frame_();
    return;
  }
  GatewayPort *dest = route->to_;
  if (dest->state_.load(std::memory_order_relaxed) == static_cast<uint8_t>(TWAI_ERROR_BUS_OFF)) {
    count(route->counters_.bus_off);
    this->tap_shed_frame_();
    return;
  }
  uint8_t slot_index = route->pool_.acquire();
  if (slot_index == SLOT_NONE) {
    count(route->counters_.tx_full);
    this->tap_shed_frame_();
    return;
  }

  TxSlot &slot = route->slots_[slot_index];
  slot.frame.header = {};
  slot.frame.buffer = slot.payload;
  slot.frame.buffer_len = MAX_FRAME_DATA_LEN;
  if (twai_node_receive_from_isr(this->node_, &slot.frame) != ESP_OK) {
    route->pool_.release(slot_index);
    return;  // no frame retrieved; nothing to count
  }

  uint32_t can_id = slot.frame.header.id;
  bool extended = slot.frame.header.ide != 0;
  bool rtr = slot.frame.header.rtr != 0;
  uint8_t dlc =
      slot.frame.header.dlc > MAX_FRAME_DATA_LEN ? MAX_FRAME_DATA_LEN : static_cast<uint8_t>(slot.frame.header.dlc);

  // Every non-forwarding consumer of this frame, in one inlined block: bus-load
  // bits and per-ID timing (the frame occupied this port's bus whatever becomes
  // of it), the snapshot ring, the observation ring. Runs from the freshly
  // received slot, before process_frame rewrites it, so observation sees the
  // wire pre-patch. Identical to what a shed frame gets from tap_shed_frame_();
  // a filtered frame reaches it too, by falling through to process_frame below.
  this->run_rx_taps_(can_id, extended, rtr, dlc, slot.payload);

  // The frame's single copy already happened: receive_from_isr wrote straight
  // into the TX slot. Match and patch in place, then hand the slot over.
  FrameAction action = process_frame(route->table_, can_id, extended, rtr, slot.payload, dlc);
  if (action == FrameAction::DROP_FILTERED) {
    route->pool_.release(slot_index);
    count(route->counters_.filtered);
    return;
  }

  slot.frame.header.id = can_id;
  slot.frame.header.ide = extended;
  slot.frame.header.trigger_time = 0;  // union with the RX timestamp; must not schedule the TX
  // buffer_len was the RX capacity (8); for TX it must agree with header.dlc
  // or the driver rejects the frame (esp_twai_onchip.c _node_queue_tx).
  // Classic CAN allows receiving DLC 9-15 on the wire (payload is still 8
  // bytes; the HAL passes the raw value through), but that same driver check
  // refuses to transmit dlc > 8 — normalize data-frame DLC to the clamped
  // value so such frames still cross. RTR frames keep their raw DLC: with
  // buffer_len 0 the agreement check is skipped and DLC 0-15 transmits.
  if (!rtr)
    slot.frame.header.dlc = dlc;
  slot.frame.buffer_len = rtr ? 0 : dlc;
  // Gate the hand-off on the destination's occupancy, exactly like inject():
  // when the driver TX queue is full, twai_node_transmit logs "tx queue full"
  // from inside this call even in ISR context (ESP_EARLY_LOGE — a blocking
  // UART write whose format string lives in flash, fatal if this ISR runs
  // during a cache-off OTA/NVS window). outstanding_ mirrors the driver FIFO;
  // never call the driver when it would reject and log. Reading it here is
  // safe: dest's tx_done ISR runs at the same priority (never preempts), and
  // loop-context accesses mask interrupts. Held slots consume the same
  // admission budget as tracker entries.
#ifdef ESPT_LATENCY
  slot.latency_key = forward_latency_sequence++;
  loop_metrics::latency_start(FORWARD_LATENCY_ENDPOINT, slot.latency_key);
#endif
  if (dest->tx_pending_() >= dest->tx_queue_depth_ || !dest->submit_or_hold_(&slot)) {
    route->pool_.release(slot_index);
    count(route->counters_.tx_full);
    return;
  }
  count(route->counters_.forwarded);
}

#ifdef USE_CAN_GATEWAY_OBSERVE
// Core's out-of-line IRAM entry (wake_freertos.cpp): sets wake_request so the
// component phase runs despite loop_interval_, then notifies the main task.
// The yield is handed back to the driver through on_rx_done_cb's return.
void IRAM_ATTR GatewayPort::wake_loop_from_isr_() {
  BaseType_t woken = pdFALSE;
  wake_loop_isrsafe(&woken);
  if (woken != pdFALSE)
    this->rx_isr_yield_ = true;
}

void IRAM_ATTR GatewayPort::observe_frame_(uint32_t can_id, bool extended, bool rtr, uint8_t dlc,
#ifdef USE_CAN_GATEWAY_OBSERVE_TIMESTAMPS
                                           int64_t &capture_us,
#endif
                                           const uint8_t *data) {
  if (this->observe_ring_ == nullptr)
    return;
  // The bounded N7 cost: one membership binary search. observe_all skips it.
  if (!this->observe_all_ && !this->subscribed_set_->contains(can_id, extended))
    return;
  ObservationRecord record;
#ifdef USE_CAN_GATEWAY_OBSERVE_TIMESTAMPS
  capture_us = esp_timer_get_time();
  record.t_us = static_cast<uint32_t>(capture_us);
#endif
  record.can_id = can_id;
  record.extended = extended;
  record.rtr = rtr;
  record.dlc = dlc;
  record.reserved = 0;
  for (uint8_t i = 0; i < MAX_FRAME_DATA_LEN; i++)  // RTR: dlc only, its buffer bytes are stale (#171)
    record.data[i] = !rtr && i < dlc ? data[i] : 0;
#ifdef ESPT_LATENCY
  record.latency_key = observe_latency_sequence++;
  loop_metrics::latency_start(OBSERVE_LATENCY_ENDPOINT, record.latency_key);
#endif
  if (this->observe_ring_->push(record)) {
    count(this->counters_.observed);
    // Coalesce wakes until the drain clears the flag (#243). TWAI allocates
    // this ISR on the core where loopTask runs setup. The ISR can interrupt
    // the drain, so it may request a spare wake for a record this pass drains.
    // The drain cannot interrupt the ISR between its flag load and store.
    if (this->observe_wake_pending_.load(std::memory_order_seq_cst) == 0) {
      this->observe_wake_pending_.store(1, std::memory_order_seq_cst);
      this->wake_loop_from_isr_();
    }
  } else {
    count(this->counters_.observe_overflow);  // ring full: shed newest (B22)
  }
}
#endif  // USE_CAN_GATEWAY_OBSERVE

#ifdef CAN_GATEWAY_HAS_RX_TAPS
void IRAM_ATTR GatewayPort::receive_into_staging_(bool shed) {
  // Receive path for a frame that is not being forwarded: a port with no
  // outbound route at all (A12) and the shed path below. There is no TX slot to
  // receive into, so retrieve into the static staging frame and tap from there.
  // The staging frame is per-port and used only here, and a port either has an
  // outbound route or it does not — the two callers can never be live on the
  // same port, and the forwarding fast path never reaches this function.
  this->rx_staging_frame_.header = {};
  this->rx_staging_frame_.buffer = this->rx_staging_payload_;
  this->rx_staging_frame_.buffer_len = MAX_FRAME_DATA_LEN;
  if (twai_node_receive_from_isr(this->node_, &this->rx_staging_frame_) != ESP_OK)
    return;
  uint32_t can_id = this->rx_staging_frame_.header.id;
  bool extended = this->rx_staging_frame_.header.ide != 0;
  bool rtr = this->rx_staging_frame_.header.rtr != 0;
  uint8_t dlc = this->rx_staging_frame_.header.dlc > MAX_FRAME_DATA_LEN
                    ? MAX_FRAME_DATA_LEN
                    : static_cast<uint8_t>(this->rx_staging_frame_.header.dlc);
  this->run_rx_taps_(can_id, extended, rtr, dlc, this->rx_staging_payload_, shed);
}

void IRAM_ATTR GatewayPort::tap_shed_frame_() {
  // A shed forward still occupied this port's bus and its non-forwarding
  // consumers must still see it (Issue #1), so pay one extra copy through the
  // staging frame — the price of a shed, never of a forward. When no tap on
  // this port has a consumer there is nothing to pay it for: skip the receive
  // and let the driver discard the frame, leaving a shed exactly as cheap as it
  // was before (one counter increment, already done by the caller).
  if (!this->rx_taps_active_())
    return;
  this->receive_into_staging_(/*shed=*/true);
}
#endif  // CAN_GATEWAY_HAS_RX_TAPS

#ifdef USE_CAN_GATEWAY_OBSERVE_TX
void IRAM_ATTR GatewayPort::observe_tx_frame_(const TxSlot &slot, uint32_t t_us) {
  const auto &header = slot.frame.header;
  const uint8_t dlc = header.dlc > MAX_FRAME_DATA_LEN ? MAX_FRAME_DATA_LEN : static_cast<uint8_t>(header.dlc);
  TxObservationRecord record{header.id, t_us, {}, dlc, header.ide != 0, header.rtr != 0, slot.route == nullptr};
  for (uint8_t i = 0, n = record.rtr ? 0 : dlc; i < n; i++)
    record.data[i] = slot.payload[i];
  if (!this->observe_tx_ring_->push(record)) {
    count(this->observe_tx_overflow_);
    return;
  }
  if (this->observe_tx_wake_pending_.load(std::memory_order_seq_cst) == 0) {
    this->observe_tx_wake_pending_.store(1, std::memory_order_seq_cst);
    BaseType_t woken = pdFALSE;
    wake_loop_isrsafe(&woken);
    this->tx_isr_yield_ = woken != pdFALSE;
  }
}
#endif

void IRAM_ATTR GatewayPort::handle_tx_done_isr(const twai_tx_done_event_data_t *edata) {
#ifndef CAN_GATEWAY_TWAI_FD
  // The one mounted frame completed after all: the classic ESP32 reports it in the
  // bus-off interrupt, after the state change. The next tracked frame is still queued.
  this->bus_off_head_halted_.store(false, std::memory_order_relaxed);
#endif
  if (!edata->is_tx_success)
    count(this->counters_.tx_fail);
  // frame is the first member of TxSlot (static_assert above).
  auto *slot = reinterpret_cast<TxSlot *>(const_cast<twai_frame_t *>(edata->done_tx_frame));
#ifdef USE_CAN_GATEWAY_OBSERVE_TX
  // Check membership before reading slot metadata. Reclaim and flush paths
  // never publish observations, and an untracked callback has no known origin.
  const bool observe_tx =
      edata->is_tx_success && this->observe_tx_ring_ != nullptr && this->outstanding_.contains(slot);
  const uint32_t t_us = observe_tx ? static_cast<uint32_t>(esp_timer_get_time()) : 0;
  if (observe_tx)
    this->observe_tx_frame_(*slot, t_us);
#endif
#ifdef USE_CAN_GATEWAY_LOG_TAP
  // Tap only frames that reached the bus. A failed arbitration or ACK must not
  // become a log line claiming it transmitted; tx_fail is the evidence of it.
  // This must stay before outstanding_.complete(): done_tx_frame aliases the
  // TxSlot that completion returns to the pool.
  if (this->log_tap_tx_ring_ != nullptr && edata->is_tx_success) {
    const auto &tx_header = edata->done_tx_frame->header;
    const uint8_t tx_dlc =
        tx_header.dlc > MAX_FRAME_DATA_LEN ? MAX_FRAME_DATA_LEN : static_cast<uint8_t>(tx_header.dlc);
    TapRecord record;
#ifdef USE_CAN_GATEWAY_OBSERVE_TX
    record.t_us = observe_tx ? t_us : static_cast<uint32_t>(esp_timer_get_time());
#else
    record.t_us = static_cast<uint32_t>(esp_timer_get_time());
#endif
    record.can_id = tx_header.id;
    record.dlc = tx_dlc;
    record.flags = static_cast<uint8_t>(TAP_FLAG_TX | (tx_header.ide ? TAP_FLAG_EXTENDED : 0) |
                                        (tx_header.rtr ? TAP_FLAG_RTR : 0));
    record.source = this->index_;
    if (edata->done_tx_frame->buffer != nullptr && !tx_header.rtr && tx_dlc != 0)
      std::memcpy(record.data, edata->done_tx_frame->buffer, tx_dlc);
#if defined(ESPT_LATENCY) && defined(ESPCARS_SD_LATENCY)
    this->sample_tap_latency_(record);
#endif
    if (this->log_tap_tx_ring_->push(record)) {
      this->log_tap_tx_accepted_.fetch_add(1, std::memory_order_relaxed);
    } else {
      this->log_tap_dropped_.fetch_add(1, std::memory_order_relaxed);
    }
  }
#endif
#ifdef USE_CAN_GATEWAY_STATS
  // Our own transmissions occupy this port's bus too.
  const auto &tx_header = edata->done_tx_frame->header;
  uint8_t tx_dlc = tx_header.dlc > MAX_FRAME_DATA_LEN ? MAX_FRAME_DATA_LEN : static_cast<uint8_t>(tx_header.dlc);
  this->tx_bits_.fetch_add(estimate_frame_bits(tx_header.ide != 0, tx_header.rtr != 0, tx_dlc),
                           std::memory_order_relaxed);
#endif
  // v1: complete() self-heals older bus-off orphans. v2: remove only this
  // pointer; earlier members of the mounted batch can still be driver-owned.
  // Retain the occupancy-delta guard: untracked callbacks never free a slot.
  uint8_t tracked_before = this->outstanding_.size();
  this->outstanding_.complete(slot, [this](TxSlot *orphan) { this->reclaim_orphan_(orphan); });
  if (this->outstanding_.size() != tracked_before) {
#ifdef ESPT_LATENCY
    if (edata->is_tx_success && slot->route != nullptr)
      loop_metrics::latency_end(FORWARD_LATENCY_ENDPOINT, slot->latency_key);
#endif
    this->release_slot_(slot);
#ifdef USE_CAN_GATEWAY_TX_PRIORITY
    // The driver can queue the next frame before this callback returns.
    this->kick_held_();
#endif
  } else {
    count(this->counters_.untracked_completions);
    count(this->counters_.double_release_refusals);
  }
}

#ifdef USE_CAN_GATEWAY_TX_PRIORITY
void IRAM_ATTR GatewayPort::kick_held_() {
  if (this->held_count_ == 0 || this->outstanding_.size() != 0 ||
      !this->gateway_enabled_->load(std::memory_order_relaxed) ||
      this->state_.load(std::memory_order_relaxed) == static_cast<uint8_t>(TWAI_ERROR_BUS_OFF))
    return;
  if (!this->submit_to_driver_(this->held_[0]))
    return;  // Keep ownership and retry from loop_().
  // Volatile pointer accesses prevent the compiler from replacing the shift
  // with an out-of-line memmove on the IRAM path.
  TxSlot *volatile *held = this->held_;
  for (uint8_t i = 1; i < this->held_count_; i++)
    held[i - 1] = held[i];
  this->held_count_--;
}

void GatewayPort::drop_held_(std::atomic<uint32_t> &counter) {
  while (this->held_count_ != 0) {
    this->release_slot_(this->held_[--this->held_count_]);
    count(counter);
  }
}
#endif

void IRAM_ATTR GatewayPort::reclaim_orphan_(TxSlot *orphan) {
  // A frame the driver halted at bus-off and will never complete: its
  // transmission failed on the wire, so it counts as tx_fail on this port.
  this->release_slot_(orphan);
  count(this->counters_.tx_fail);
}

void IRAM_ATTR GatewayPort::handle_state_change_isr(const twai_state_change_event_data_t *edata) {
  // Nothing but atomic stores happens in interrupt context, except in the case below.
#ifdef USE_ESP32_VARIANT_ESP32
  // The driver's workaround for an invalid receive frame resets the controller. During a bus-off that ends the
  // bus-off without the 128 x 11 recessive bits, and the driver, which restarts TX only on BUS_OFF to ACTIVE,
  // stays mute when it sees PASSIVE first (#331). Only a complete recovery leaves TEC at 0. After any other end
  // start the bus-off again: TEC 255 in reset mode raises its interrupt as soon as this one returns. state_ keeps
  // BUS_OFF, so no frame is accepted and the loop sees one outage. An end without any report is the loop's part,
  // see restart_bus_off(). Same in ESP-IDF 5.5.6 and 6.1.1, _node_isr_main():
  // https://github.com/espressif/esp-idf/blob/v6.1.1/components/esp_driver_twai/esp_twai_onchip.c
  if (this->state_.load(std::memory_order_relaxed) == static_cast<uint8_t>(TWAI_ERROR_BUS_OFF)) {
    twai_dev_t *hw = TWAI_LL_GET_HW(0);  // the only controller of this chip
    if (edata->new_sta == TWAI_ERROR_BUS_OFF) {
      if (this->filter_saved_ && twai_ll_is_in_reset_mode(hw)) {
        this->filter_saved_ = false;
        for (uint8_t i = 0; i < 4; i++) {
          hw->acceptance_filter.acr[i].val = this->saved_filter_[i];
          hw->acceptance_filter.amr[i].val = this->saved_filter_[i + 4];
        }
      }
    } else if (edata->new_sta != TWAI_ERROR_ACTIVE || (twai_ll_get_status(hw) & TWAI_LL_STATUS_BS) ||
               twai_ll_get_tec(hw) != 0) {
      twai_ll_enter_reset_mode(hw);
      // On ACTIVE the driver mounts its next frame when this returns. In reset mode the TX buffer registers are
      // the acceptance filter: keep it for the bus-off report. That frame is lost and may get no completion.
      for (uint8_t i = 0; i < 4 && !this->filter_saved_; i++) {
        this->saved_filter_[i] = hw->acceptance_filter.acr[i].val;
        this->saved_filter_[i + 4] = hw->acceptance_filter.amr[i].val;
      }
      this->filter_saved_ = true;
      if (edata->new_sta == TWAI_ERROR_ACTIVE)
        this->bus_off_head_halted_.store(true, std::memory_order_relaxed);
      twai_ll_set_tec(hw, 255);
      return;
    }
  }
#endif
#ifndef CAN_GATEWAY_TWAI_FD
  // Entry only: while bus-off the driver mounts nothing, so a repeated report halts nothing.
  if (edata->new_sta == TWAI_ERROR_BUS_OFF &&
      this->state_.load(std::memory_order_relaxed) != static_cast<uint8_t>(TWAI_ERROR_BUS_OFF))
    this->bus_off_head_halted_.store(true, std::memory_order_relaxed);
#endif
  this->state_.store(static_cast<uint8_t>(edata->new_sta), std::memory_order_relaxed);
}

void IRAM_ATTR GatewayPort::handle_error_isr(twai_error_flags_t err_flags) {
  // Count every reported error event as raw activity. This cannot be the
  // genuine-fault signal on its own: a benign arbitration loss (normal on any
  // bus the gateway transmits onto -- the frame just retransmits) is reported
  // here as an ordinary bit/form/stuff error with TEC/REC unaffected, and on the
  // ESP32-C6 TWAIFD it is indistinguishable by flag from a real error. The v2
  // HAL never sets err_flags.arb_lost (twaifd_ll_get_err_reason fills only
  // bit/form/stuff/ack; arbitration loss is a separate event bit that never
  // reaches this callback), so masking a flag does not work -- confirmed on
  // hardware: err_events climbs ~27/s with TEC/REC pinned at 0 under a
  // bidirectional flood. bus_err (the genuine-fault counter) is therefore
  // derived from upward TEC/REC movement in loop_(), which a lost arbitration
  // never causes. TEC/REC cannot be read cache-safely from an ISR.
  if (err_flags.bit_err || err_flags.form_err || err_flags.stuff_err || err_flags.ack_err)
    count(this->counters_.err_events);
}

// ---------------------------------------------------------------------------
// CanGateway
// ---------------------------------------------------------------------------

#ifdef USE_CAN_GATEWAY_CYCLIC
void CyclicSend::setup(CanGateway *gateway) {
  this->gateway_ = gateway;
  if (this->enabled_) {
    this->last_ms_ = millis();
    this->arm_timer_(this->last_ms_);
  }
}

void CyclicSend::start() {
  if (this->enabled_)
    return;
  this->enabled_ = true;
  if (this->gateway_ != nullptr && !this->gateway_->is_failed()) {
    this->last_ms_ = millis();
    this->arm_timer_(this->last_ms_);
  }
}

void CyclicSend::stop() {
  this->enabled_ = false;
  this->retry_pending_ = false;
  this->attempt_in_progress_ = false;
  if (this->gateway_ != nullptr)
    App.scheduler.cancel_timeout(this);
}

void CyclicSend::arm_timer_(uint32_t now) {
  const uint32_t elapsed = now - this->last_ms_;
  uint32_t delay = elapsed < this->interval_ms_ ? this->interval_ms_ - elapsed : 1;
  // ESPHome reserves UINT32_MAX to cancel a timer. Wake one ms early in that case.
  if (this->retry_pending_)
    delay = 1;
  if (delay == SCHEDULER_DONT_RUN)
    --delay;
  App.scheduler.set_timeout(this, delay, [this]() { this->on_timer_(); });
}

void CyclicSend::on_timer_() {
  if (!this->enabled_ || this->gateway_->is_failed())
    return;

  const uint32_t now = millis();
  const bool due = now - this->last_ms_ >= this->interval_ms_;
  if (due) {
    // At the deadline, abandon any retry and attempt the new period.
    this->last_ms_ += this->interval_ms_;
    if (now - this->last_ms_ >= this->interval_ms_)
      this->last_ms_ = now;
  }
  if (due || this->retry_pending_) {
    this->attempt_in_progress_ = true;
    bool backpressure = false;
    this->port_->inject_task_(this->can_id_, this->extended_, this->rtr_, this->data_, this->rtr_ ? 0 : this->len_,
                              &backpressure);
    // Logging a refusal can synchronously stop or restart this sender.
    // In either case stop() invalidated this attempt and owns its timer state.
    if (!this->attempt_in_progress_ || this->gateway_->is_failed())
      return;
    this->attempt_in_progress_ = false;
    this->retry_pending_ = backpressure;
  }
  this->arm_timer_(millis());
}
#endif

void CanGateway::setup() {
#ifdef ESPT_MEMORY_GAUGE
  loop_metrics::memory_mark("cg_setup_begin");
#endif
  // v0.6: 1 or 2 ports; routes optional (a single-port block is a monitor/node
  // with no forwarding). Config validation guarantees the count; guard anyway.
  if (this->ports_.empty()) {
    this->mark_failed(LOG_STR("No CAN ports configured"));
    return;
  }
  // One route per direction (enforced at config time too). Routes are only
  // collected here, NOT wired into the ports yet — see below. route_for[i] is
  // nullptr for a port with no outbound route (destination-only, or a
  // single-bus node): the port comes up and its RX ISR simply discards frames
  // (v0.6 observation, added next, gives it a receive path).
  GatewayRoute *route_for[2] = {nullptr, nullptr};
  for (auto *route : this->routes_) {
    uint8_t from = route->from_->index_;
    if (route_for[from] != nullptr) {
      ESP_LOGE(TAG, "Port %u already has an outbound route", from);
      this->mark_failed(LOG_STR("Duplicate outbound route"));
      return;
    }
    route_for[from] = route;
  }
#ifdef USE_CAN_GATEWAY_ID_STATS
  if (this->id_timings_) {
    // Allocated once, pre-enable, in internal RAM: both buses carry IDs.
    for (auto *port : this->ports_)
      port->id_timing_ = new IdTimingTable<CAN_GATEWAY_ID_STATS_MAX>();  // NOLINT(cppcoreguidelines-owning-memory)
  }
#endif
  // Declaration order = controller order: TWAI0 first, TWAI1 second.
  // Both controllers come up BEFORE any route is wired: a port's RX interrupt
  // is live from twai_node_enable on, and only a wired route makes it forward.
  // Wiring afterwards guarantees the ISR can never hand a frame to a
  // destination whose node does not exist yet (the driver rejects a null node
  // with a log from ISR context, once per received frame).
  for (size_t i = 0; i < this->ports_.size(); i++) {
    if (!this->ports_[i]->start_(route_for[i], &this->enabled_, this->interrupt_priority_)) {
      // Leave no half-alive data plane behind: no route was wired, so started
      // ports only discard frames — and disabling their nodes removes the
      // interrupt sources entirely, since a FAILED component never runs
      // loop() again to service them.
      for (size_t j = 0; j < i; j++) {
#ifdef CAN_GATEWAY_ENABLE_WAITS_FOR_BUS
        if (this->ports_[j]->waiting_for_bus_)
          continue;  // never enabled
#endif
        twai_node_disable(this->ports_[j]->node_);
      }
#ifdef CAN_GATEWAY_ENABLE_WAITS_FOR_BUS
      for (auto *port : this->ports_)
        port->waiting_for_bus_ = false;
#endif
      this->mark_failed(LOG_STR("CAN port startup failed"));
      return;
    }
  }
  this->publish_ports_();
#ifdef CAN_GATEWAY_ENABLE_WAITS_FOR_BUS
  for (auto *port : this->ports_) {
    if (port->waiting_for_bus_)
      this->status_set_error(LOG_STR("CAN port waits for bus idle on RXD"));
  }
  this->last_join_ms_ = millis();
#endif
#ifdef ESPT_MEMORY_GAUGE
  loop_metrics::memory_mark("cg_ports_started");
#endif
#ifdef USE_CAN_GATEWAY_CYCLIC
  for (auto *cyclic : this->cyclic_sends_)
    cyclic->setup(this);
#endif
}

void CanGateway::publish_ports_() {
  // The ISRs may already be running: a single aligned pointer store publishes each route (a frame
  // arriving mid-loop sees either nullptr — discarded — or the full route). A route is wired only
  // when both of its ports run, so nothing is queued for a port that still waits for its bus.
  for (auto *port : this->ports_) {
#ifdef CAN_GATEWAY_ENABLE_WAITS_FOR_BUS
    if (port->waiting_for_bus_)
      continue;
#endif
    port->running_.store(1, std::memory_order_relaxed);
  }
  for (auto *route : this->routes_) {
    if (route->from_->running_.load(std::memory_order_relaxed) != 0 &&
        route->to_->running_.load(std::memory_order_relaxed) != 0)
      route->from_->route_out_ = route;
  }
}

#ifdef CAN_GATEWAY_ENABLE_WAITS_FOR_BUS
void CanGateway::retry_waiting_ports_(uint32_t now) {
  if (now - this->last_join_ms_ < GatewayPort::JOIN_RETRY_MS)
    return;
  this->last_join_ms_ = now;
  bool waiting = false, started = false;
  for (auto *port : this->ports_) {
    if (!port->waiting_for_bus_)
      continue;
    if (port->retry_start_()) {
      started = true;
    } else {
      waiting = true;
    }
  }
  if (!started)
    return;
  this->publish_ports_();
  if (!waiting)
    this->status_clear_error();
}
#endif

void CanGateway::loop() {
  uint32_t now = millis();
#ifdef CAN_GATEWAY_ENABLE_WAITS_FOR_BUS
  this->retry_waiting_ports_(now);
#endif
  for (auto *port : this->ports_)
    port->loop_(now);
#ifdef CAN_GATEWAY_HEALTH_LISTENER_COUNT
  // Detected here, not in set_enabled(): the switch may be written from any task.
  for (auto *port : this->ports_)
    port->health_notifier_.update(port->tx_state());
#endif
#ifdef USE_CAN_GATEWAY_STATS
  if (this->stats_log_interval_ms_ > 0) {
    const size_t port_count = this->ports_.size();
    const size_t total = port_count + this->routes_.size();
    if (now - this->last_stats_log_ms_ >= this->stats_log_interval_ms_) {
      this->last_stats_log_ms_ = now;
      if (this->stats_log_pending_ > 0) {
        ESP_LOGW(TAG, "Statistics: previous set cut short after %u of %u lines",
                 static_cast<unsigned>(total - this->stats_log_pending_), static_cast<unsigned>(total));
      }
      this->stats_log_pending_ = total;
#ifdef USE_CAN_GATEWAY_ID_STATS
      for (auto *port : this->ports_)
        port->arm_id_timings_log_();
#endif
    }
    if (this->stats_log_pending_ > 0) {
      const size_t cursor = total - this->stats_log_pending_;
      --this->stats_log_pending_;
      if (cursor < port_count) {
        this->ports_[cursor]->log_statistics_(now);
      } else {
        const auto *route = this->routes_[cursor - port_count];
        ESP_LOGI(TAG, "Route %u->%u TX ownership: forward_pool_used %u", route->from_->index_, route->to_->index_,
                 route->pool_.in_use());
      }
    }
  } else {
    this->stats_log_pending_ = 0;
  }
#ifdef USE_CAN_GATEWAY_ID_STATS
  // Continue the per-ID timing dump the interval tick armed — a few lines per
  // pass, so a full table cannot monopolise one loop iteration. One bool test
  // per port when no dump is in flight (the normal case).
  for (auto *port : this->ports_)
    port->log_id_timings_step_();
#endif
#endif
#ifdef ESPT_MEMORY_GAUGE
  if (!this->memory_loop_started_) {
    this->memory_first_loop_ms_ = now;
    this->memory_loop_started_ = true;
  }
  if (!this->memory_steady_marked_ && now - this->memory_first_loop_ms_ >= 5000) {
    this->memory_steady_marked_ = true;
    loop_metrics::memory_mark("cg_steady");
  }
#endif
}

#ifdef USE_TEXT_SENSOR
void CanGateway::set_last_frame_text_sensor(GatewayPort *port, text_sensor::TextSensor *sensor, uint32_t throttle_ms) {
#ifdef USE_CAN_GATEWAY_SNAPSHOT
  port->last_frame_sensor_ = sensor;
  port->snapshot_throttle_ms_ = throttle_ms;
  // Allocated once, pre-setup, in internal RAM; ports without
  // the sensor never pay for the ring, and the ISR path checks one pointer.
  port->snapshot_ring_ = new SnapshotRing<GatewayPort::SNAPSHOT_RING_SIZE>();  // NOLINT
#endif
}
#endif

void CanGateway::dump_config() {
  ESP_LOGCONFIG(TAG,
                "CAN gateway:\n"
                "  Transmit: %s\n"
                "  Interrupt priority: %u",
                this->is_enabled() ? LOG_STR_LITERAL("enabled") : LOG_STR_LITERAL("DISABLED (switch)"),
                this->interrupt_priority_);
  for (auto *port : this->ports_) {
    ESP_LOGCONFIG(TAG,
                  "  Port %u (TWAI%u):\n"
                  "    TX pin: GPIO%d, RX pin: GPIO%d\n"
                  "    Bit rate: %" PRIu32 " bit/s\n"
                  "    TX queue depth: %u\n"
                  "    Hardware filter offload: %s",
                  port->index_, port->index_, port->tx_pin_, port->rx_pin_, port->bit_rate_, port->tx_queue_depth_,
                  YESNO(port->hw_filter_engaged_));
#ifdef CAN_GATEWAY_ENABLE_WAITS_FOR_BUS
    if (port->waiting_for_bus_) {
      ESP_LOGCONFIG(TAG, "    NOT STARTED: waits for bus idle on RXD");
    }
#endif
#ifdef USE_CAN_GATEWAY_IDLE_NOTIFY
    if (idle_notify_enabled(port->index_)) {
      ESP_LOGCONFIG(TAG, "    TX-idle suppression: on, %" PRIu32 " skipped", idle_notify_suppressed(port->index_));
    } else {
      ESP_LOGCONFIG(TAG, "    TX-idle suppression: off (captured %u groups)", idle_notify_captured(port->index_));
    }
#endif
    if (port->listen_only_) {
      ESP_LOGCONFIG(TAG, "    Listen only: YES");
    }
    if (port->self_test_) {
      ESP_LOGCONFIG(TAG, "    Self test (bench aid): YES");
    }
    if (port->open_drain_tx_) {
      ESP_LOGCONFIG(TAG, "    Open-drain TX (bench aid): YES");
    }
#if defined(USE_CAN_GATEWAY_SNAPSHOT) && defined(USE_TEXT_SENSOR)
    if (port->snapshot_ring_ != nullptr) {
      ESP_LOGCONFIG(TAG, "    Snapshot ring: %" PRIu32 " pushed, %" PRIu32 " overwritten unseen",
                    port->snapshot_ring_->pushed(), port->snapshot_ring_->missed());
    }
#endif
  }
  for (auto *route : this->routes_) {
    ESP_LOGCONFIG(TAG,
                  "  Route: port %u -> port %u\n"
                  "    Rules: %u, default: %s\n"
                  "    Slots in use: %u/%u",
                  route->from_->index_, route->to_->index_, route->table_.rule_count,
                  route->table_.default_drop ? LOG_STR_LITERAL("drop") : LOG_STR_LITERAL("accept"),
                  route->pool_.in_use(), route->pool_.capacity());
  }
#ifdef USE_CAN_GATEWAY_CYCLIC
  for (auto *cyclic : this->cyclic_sends_) {
    ESP_LOGCONFIG(TAG, "  Cyclic send: port %u, ID 0x%" PRIX32 ", every %" PRIu32 " ms, running: %s",
                  cyclic->port()->index_, cyclic->can_id(), cyclic->interval_ms(), YESNO(cyclic->is_running()));
  }
#endif
#ifdef USE_CAN_GATEWAY_STATS
  if (this->stats_log_interval_ms_ > 0) {
    ESP_LOGCONFIG(TAG, "  Statistics log interval: %" PRIu32 " ms", this->stats_log_interval_ms_);
  }
#ifdef USE_CAN_GATEWAY_ID_STATS
  ESP_LOGCONFIG(TAG, "  Per-ID timings: %s", YESNO(this->id_timings_));
#endif
#endif
}

// ---------------------------------------------------------------------------
// Sensor hub
// ---------------------------------------------------------------------------

#ifdef USE_SENSOR
void CanGatewaySensorHub::update() {
  // Kind indices follow ALL_KINDS in sensor.py; see the KindIndex enum.
  if (this->route_ != nullptr) {
    const RouteCounters &counters = this->route_->counters();
    const std::atomic<uint32_t> *route_counters[] = {&counters.forwarded, &counters.filtered, &counters.tx_full,
                                                     &counters.bus_off, &counters.disabled};
    for (uint8_t i = KIND_FORWARDED; i <= KIND_DISABLED; i++) {
      if (this->sensors_[i] != nullptr)
        this->sensors_[i]->publish_state(route_counters[i - KIND_FORWARDED]->load(std::memory_order_relaxed));
    }
  }
  if (this->port_ != nullptr) {
    const PortCounters &counters = this->port_->counters();
    const std::atomic<uint32_t> *port_counters[] = {&counters.injected, &counters.tx_fail, &counters.bus_err,
                                                    &counters.recoveries};
    for (uint8_t i = KIND_INJECTED; i <= KIND_RECOVERIES; i++) {
      if (this->sensors_[i] != nullptr)
        this->sensors_[i]->publish_state(port_counters[i - KIND_INJECTED]->load(std::memory_order_relaxed));
    }
    if (this->sensors_[KIND_TEC] != nullptr || this->sensors_[KIND_REC] != nullptr) {
      uint16_t tec = 0, rec = 0;
      if (this->port_->read_error_counters(tec, rec)) {
        if (this->sensors_[KIND_TEC] != nullptr)
          this->sensors_[KIND_TEC]->publish_state(tec);
        if (this->sensors_[KIND_REC] != nullptr)
          this->sensors_[KIND_REC]->publish_state(rec);
      }
    }
#ifdef USE_CAN_GATEWAY_STATS
    if (this->sensors_[KIND_BUS_LOAD] != nullptr) {
      uint32_t now = millis();
      uint32_t rx = this->port_->rx_bits();
      uint32_t tx = this->port_->tx_bits();
      if (this->bus_load_seeded_) {
        uint32_t elapsed_ms = now - this->last_bus_load_ms_;
        uint32_t bits = (rx - this->last_bus_load_rx_bits_) + (tx - this->last_bus_load_tx_bits_);
        float capacity = static_cast<float>(this->port_->bit_rate()) * static_cast<float>(elapsed_ms) / 1000.0f;
        if (capacity > 0.0f)
          this->sensors_[KIND_BUS_LOAD]->publish_state(100.0f * static_cast<float>(bits) / capacity);
      }
      this->last_bus_load_rx_bits_ = rx;
      this->last_bus_load_tx_bits_ = tx;
      this->last_bus_load_ms_ = now;
      this->bus_load_seeded_ = true;
    }
#endif
    // Observation counters (v0.6): always present in PortCounters, zero unless a
    // consumer targets the port.
    if (this->sensors_[KIND_OBSERVED] != nullptr)
      this->sensors_[KIND_OBSERVED]->publish_state(counters.observed.load(std::memory_order_relaxed));
    if (this->sensors_[KIND_OBSERVE_OVERFLOW] != nullptr)
      this->sensors_[KIND_OBSERVE_OVERFLOW]->publish_state(counters.observe_overflow.load(std::memory_order_relaxed));
    if (this->sensors_[KIND_INJECT_REFUSED] != nullptr)
      this->sensors_[KIND_INJECT_REFUSED]->publish_state(counters.inject_refused.load(std::memory_order_relaxed));
    if (this->sensors_[KIND_TX_SWITCH_DROPS] != nullptr)
      this->sensors_[KIND_TX_SWITCH_DROPS]->publish_state(this->port_->tx_switch_drops());
  }
}

void CanGatewaySensorHub::dump_config() {
  ESP_LOGCONFIG(
      TAG, "CAN gateway %s sensors:", this->route_ != nullptr ? LOG_STR_LITERAL("route") : LOG_STR_LITERAL("port"));
  for (auto *sensor : this->sensors_) {
    if (sensor != nullptr)
      LOG_SENSOR("  ", "Counter", sensor);
  }
}
#endif

// ---------------------------------------------------------------------------
// Signal decode entities (v0.6) — loop-context, publish on change (B23)
// ---------------------------------------------------------------------------

#ifdef USE_CAN_GATEWAY_OBSERVE
#ifdef USE_SENSOR
void CanGatewayDecodeSensor::on_frame(const FrameView &view) {
  if (view.rtr)
    return;  // remote requests carry no payload, regardless of DLC
  // Presence: every byte the signal touches must lie within this frame's DLC.
  // (A Motorola bit-level field runs from its start byte towards HIGHER bytes.)
  uint8_t last_byte;
  if (!this->bit_mode_) {
    last_byte = static_cast<uint8_t>(this->offset_ + this->length_ - 1);
  } else if (this->big_endian_) {
    last_byte = 0;
    for_each_signal_bit(this->offset_, this->length_, true, [&last_byte](uint8_t byte, uint8_t, uint8_t) {
      if (byte > last_byte)
        last_byte = byte;
    });
  } else {
    last_byte = static_cast<uint8_t>((this->offset_ + this->length_ - 1) / 8);
  }
  if (last_byte >= view.dlc)
    return;
  uint32_t raw;
  if (!this->bit_mode_) {
    raw = extract_bytes(view.data, view.dlc, this->offset_, this->length_, this->big_endian_);
  } else if (this->big_endian_) {
    raw = extract_bits_be(view.data, view.dlc, this->offset_, this->length_);
  } else {
    raw = extract_bits(view.data, view.dlc, this->offset_, this->length_);
  }
#ifdef USE_SENSOR_FILTER
  if (this->filter_list_ == nullptr)
#endif
  {
    if (this->have_last_ && raw == this->last_raw_)
      return;
  }
  uint32_t now = millis();
  if (this->throttle_ms_ > 0 && this->have_last_ && now - this->last_publish_ms_ < this->throttle_ms_)
    return;  // rate-limit a signal that changes every frame
  this->last_raw_ = raw;
  this->last_publish_ms_ = now;
  this->have_last_ = true;
  uint8_t width = this->bit_mode_ ? this->length_ : static_cast<uint8_t>(this->length_ * 8);
  // SNA is decided on the raw value, ahead of sign extension and of the sensor
  // filters: at that point 0xFF in an 8-bit signal is still the reserved marker
  // and not yet an ordinary -1. NaN publishes as unknown.
  if (raw_is_sna(raw, width, this->sna_mode_, this->sna_raw_)) {
    this->publish_state(NAN);
    return;
  }
  float value = this->is_signed_ ? static_cast<float>(sign_extend(raw, width)) : static_cast<float>(raw);
  this->publish_state(value);  // engineering-units scaling is left to sensor filters
}
#endif  // USE_SENSOR

#ifdef USE_BINARY_SENSOR
void CanGatewayDecodeBinarySensor::on_frame(const FrameView &view) {
  if (view.rtr)
    return;  // remote requests carry no payload, regardless of DLC
  uint8_t byte_index = static_cast<uint8_t>(this->bit_ / 8);
  if (byte_index >= view.dlc)
    return;
  bool state = ((view.data[byte_index] >> (this->bit_ % 8)) & 0x01) != 0;
#ifdef USE_BINARY_SENSOR_FILTER
  if (this->filter_list_ == nullptr)
#endif
  {
    if (this->have_last_ && state == this->last_state_)
      return;
  }
  this->last_state_ = state;
  this->have_last_ = true;
  this->publish_state(state);
}
#endif  // USE_BINARY_SENSOR

#ifdef USE_TEXT_SENSOR
void CanGatewayDecodeTextSensor::on_frame(const FrameView &view) {
  if (view.rtr)
    return;  // remote requests carry no payload, regardless of DLC
  uint8_t last_byte = static_cast<uint8_t>(this->offset_ + this->length_ - 1);
  if (last_byte >= view.dlc)
    return;
  uint32_t raw = extract_bytes(view.data, view.dlc, this->offset_, this->length_, this->big_endian_);
#ifdef USE_TEXT_SENSOR_FILTER
  if (this->filter_list_ == nullptr)
#endif
  {
    if (this->have_last_ && raw == this->last_raw_)
      return;
  }
  uint32_t now = millis();
  if (this->throttle_ms_ > 0 && this->have_last_ && now - this->last_publish_ms_ < this->throttle_ms_)
    return;
  this->last_raw_ = raw;
  this->last_publish_ms_ = now;
  this->have_last_ = true;
  for (uint16_t i = 0; i < this->map_count_; i++) {
    if (this->map_[i].key == raw) {
      this->publish_state(this->map_[i].value);
      return;
    }
  }
  // No mapping: publish the raw value as hex (like the last_frame snapshot).
  char buffer[16];
  snprintf(buffer, sizeof(buffer), "0x%" PRIX32, raw);
  this->publish_state(buffer);
}
#endif  // USE_TEXT_SENSOR
#endif  // USE_CAN_GATEWAY_OBSERVE

#ifdef USE_SWITCH
void CanGatewaySwitch::write_state(bool state) {
  this->parent_->set_enabled(state);
  if (state) {
    ESP_LOGI(TAG, "Transmit switched on");
  } else {
#ifdef USE_CAN_GATEWAY_TX_PRIORITY
    ESP_LOGI(TAG, "Transmit switched off: priority ports drop held frames on the next loop pass; already submitted "
                  "frames may still go out "
                  "(one per priority port, up to tx_queue_depth per FIFO port)");
#else
    ESP_LOGI(TAG, "Transmit switched off: no new CAN frame on any port; up to tx_queue_depth frames already queued per "
                  "port may still go out");
#endif
  }
  this->publish_state(state);
}
#endif

}  // namespace esphome::can_gateway

#endif  // USE_ESP32

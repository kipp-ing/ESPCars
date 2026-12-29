#include "uds.h"

#if defined(ESPCARS_UDS_LATENCY_ACTIVE) || defined(ESPT_MEMORY_GAUGE)
#include "esphome/components/loop_metrics/loop_metrics.h"
#endif

#include <algorithm>
#include <cinttypes>
#include <cmath>
#include <cstring>
#include <iterator>

#include "esphome/core/application.h"
#include "esphome/core/hal.h"
#include "esphome/core/log.h"
#include "esphome/core/wake.h"

namespace esphome::uds {

ESPHOME_LOG_TAG(TAG, "uds");

#ifdef ESPCARS_UDS_LATENCY_ACTIVE
// Names come from the esp_timing configuration. All hooks run on the loop task.
static constexpr uint8_t RTT_LATENCY_ENDPOINT = 2;       // uds_rtt
static constexpr uint8_t FOLLOWUP_LATENCY_ENDPOINT = 3;  // uds_gap / uds_pub
#endif

#ifdef USE_SENSOR
void UdsHub::add_sensor_binding(const char *group, const char *field, uint16_t element, uint32_t interval_ms,
                                sensor::Sensor *s) {
  if (this->binding_count_ >= this->binding_capacity_)
    return;  // codegen sizes the array from the same list; unreachable without a codegen bug
  UdsBinding &b = this->bindings_[this->binding_count_++];
  b.group_name = group;
  b.field_name = field;
  b.interval_ms = interval_ms;
  b.element = element;
  b.text = nullptr;
  b.value = NAN;
  b.sensor = s;
#ifdef USE_TEXT_SENSOR
  b.text_sensor = nullptr;
#endif
}
#endif

#ifdef USE_TEXT_SENSOR
void UdsHub::add_text_binding(const char *group, const char *field, uint16_t element, uint32_t interval_ms,
                              text_sensor::TextSensor *s) {
  if (this->binding_count_ >= this->binding_capacity_ || this->text_used_ >= this->text_capacity_)
    return;
  UdsBinding &b = this->bindings_[this->binding_count_++];
  b.group_name = group;
  b.field_name = field;
  b.interval_ms = interval_ms;
  b.element = element;
  b.text = this->text_block_ + static_cast<size_t>(this->text_used_++) * UDS_TEXT_SLOT_CAP;
  b.text[0] = '\0';
  b.value = NAN;
  b.text_sensor = s;
#ifdef USE_SENSOR
  b.sensor = nullptr;
#endif
}
#endif

// -------------------------------------------------------------------------------------------
// setup()
// -------------------------------------------------------------------------------------------

void UdsHub::setup() {
  // Before the inert return below: a hub without a catalog still reports port edges and refusals.
  this->isotp_->set_port_edge_listener(this);
#ifdef ESPT_MEMORY_GAUGE
  loop_metrics::memory_mark("uds_setup_begin");
#endif
#ifdef ESPCARS_UDS_LATENCY_ACTIVE
  static uint32_t next_hub = 0;
  this->latency_hub_key_ = next_hub++;
#endif
  this->sched_.init(this->poll_entries_, this->poll_capacity_, this->max_failures_);

  if (!this->open_catalog_() || !this->resolve_ecu_()) {
    // Inert, deliberately: no requests, every entity unavailable, one explanatory line. A missing
    // or stale catalog is a flashing mistake, and the failure mode has to be "no data", never a
    // decode against bytes we do not understand.
    ESP_LOGE(TAG, "%s: catalog unavailable: %s — this hub will not transmit and its entities stay unavailable",
             this->log_name_, this->catalog_error_ != nullptr ? this->catalog_error_ : LOG_STR_LITERAL("unknown"));
    this->mark_all_unavailable_();
    // Publish every unavailable binding now, including hubs with more than one slice.
    // loop() delivers deferred action refusals, without recursive automations.
    for (uint32_t i = 0; i < this->binding_count_; i += UDS_PUBLISH_PER_LOOP)
      this->publish_dirty_();
    this->status_set_error(LOG_STR("catalog or ECU unavailable; transmission disabled"));
    return;
  }

  if (this->expected_crc_ != 0 && this->expected_crc_ != this->catalog_.crc32()) {
    // Not an error: the catalog is a separately flashed artifact and may legitimately be newer
    // than the firmware. Names are what codegen emitted, so a newer catalog still resolves.
    ESP_LOGW(TAG, "%s: catalog CRC 0x%08" PRIX32 " differs from the 0x%08" PRIX32 " this firmware was built against",
             this->log_name_, this->catalog_.crc32(), this->expected_crc_);
  }

  for (uint16_t i = 0; i < this->binding_count_; i++) {
    UdsBinding &b = this->bindings_[i];
    const char *reason = this->resolve_binding_(b);
    b.resolved = reason == nullptr;
    if (!b.resolved) {
      ESP_LOGW(TAG, "%s: unresolved: field '%s' in group '%s' (%s) — entity unavailable", this->log_name_, b.field_name,
               b.group_name, reason);
    }
  }

  this->build_poll_table_();
  this->build_binding_ranges_();
  for (uint16_t i = this->resolved_count_; i < this->binding_count_; i++)
    this->mark_dirty_(this->bindings_[i]);
  if (this->sched_.size() != 0) {
    const esp_timer_create_args_t timer_args{
        // ESP Timer task: the any-context form, which also wakes the main loop.
        .callback = [](void *arg) { static_cast<UdsHub *>(arg)->enable_loop_soon_any_context(); },
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "uds_wake",
        .skip_unhandled_events = false,
    };
    if (esp_timer_create(&timer_args, &this->wake_timer_) != ESP_OK) {
      this->wake_timer_ = nullptr;
      ESP_LOGW(TAG, "%s: could not create UDS wake timer; using normal loop polling", this->log_name_);
    }
  }
  this->isotp_->set_consumer(this);
  this->log_report_();
#ifdef ESPT_MEMORY_GAUGE
  loop_metrics::memory_mark("uds_ready");
#endif
}

bool UdsHub::open_catalog_() {
  const uint8_t *base = nullptr;
  size_t size = 0;

  if (this->embedded_ != nullptr) {
    base = this->embedded_;
    size = this->embedded_len_;
  } else if (this->partition_name_ != nullptr) {
#ifdef USE_ESP32
    const esp_partition_t *part =
        esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, this->partition_name_);
    if (part == nullptr) {
      this->catalog_error_ = "no such data partition (flash the catalog, or check the partition name)";
      return false;
    }
    const void *ptr = nullptr;
    // Map the whole partition: total_size is inside the header, so the mapping has to exist before
    // it can be read, and open() then validates total_size against what we mapped.
    if (esp_partition_mmap(part, 0, part->size, ESP_PARTITION_MMAP_DATA, &ptr, &this->mmap_handle_) != ESP_OK) {
      this->catalog_error_ = "esp_partition_mmap failed";
      return false;
    }
    base = static_cast<const uint8_t *>(ptr);
    size = part->size;
    this->mapped_size_ = size;
#else
    this->catalog_error_ = "a catalog partition needs an esp32 target; use 'embed: true'";
    return false;
#endif
  } else {
    this->catalog_error_ = "no catalog source configured";
    return false;
  }

  if (!this->catalog_.open(base, size)) {
    // open() refuses magic, version, table bounds, pool framing and the CRC. A blank partition
    // lands here on the magic check, which is exactly right: nothing has been flashed yet.
    this->catalog_error_ = "not a valid .dcat blob (bad magic, version, bounds or CRC)";
    return false;
  }
  // Validate every group before resolving an ECU: a valid CRC does not make stored flags honest.
  for (uint32_t i = 0; i < this->catalog_.group_count(); i++) {
    GroupView g;
    if (this->catalog_.group(i, &g) && (g.flags & GROUP_FLAG_SAFE_READ) != 0 && !is_safe_read_sid(g.sid)) {
      ESP_LOGW(TAG, "%s: group '%s': SAFE_READ set on non-read SID 0x%02X; catalog refused", this->log_name_, g.name,
               g.sid);
      this->catalog_error_ = "SAFE_READ set on a non-read SID";
      return false;
    }
  }
  return true;
}

bool UdsHub::resolve_ecu_() {
  if (!this->catalog_.is_open())
    return false;
  uint32_t index = 0;
  if (this->ecu_name_ != nullptr) {
    if (!this->catalog_.find(this->ecu_name_, NameKind::NAME_KIND_ECU, &index)) {
      this->catalog_error_ = "the configured 'ecu:' name is not in this catalog";
      return false;
    }
  } else if (this->catalog_.ecu_count() != 1) {
    this->catalog_error_ = "catalog holds several ECUs and no 'ecu:' was configured";
    return false;
  }
  if (!this->catalog_.ecu(index, &this->ecu_)) {
    this->catalog_error_ = "ECU record out of range";
    return false;
  }
  this->ecu_valid_ = true;
  this->p2_ms_ = this->ecu_.p2_ms != 0 ? this->ecu_.p2_ms : UDS_DEFAULT_P2_MS;
  this->p2_ext_ms_ = this->ecu_.p2_ext_ms != 0 ? this->ecu_.p2_ext_ms : UDS_DEFAULT_P2_EXT_MS;
  return true;
}

bool UdsHub::find_group_(const char *name, uint16_t *out) const {
  uint32_t gi = 0;
  if (!this->ecu_valid_ ||
      !this->catalog_.find(name, NameKind::NAME_KIND_GROUP, &gi, this->ecu_.group_first, this->ecu_.group_count))
    return false;
  *out = static_cast<uint16_t>(gi);
  return true;
}

const char *UdsHub::resolve_binding_(UdsBinding &b) {
  uint16_t gi = 0;
  if (!this->find_group_(b.group_name, &gi))
    return "group or field missing";
  GroupView g;
  if (!this->catalog_.group(gi, &g))
    return "group or field missing";
  // Format §5.1a makes a group's field names unique, so a linear walk over its own fields is both
  // the cheapest and the only unambiguous lookup — the name index cannot distinguish two groups'
  // identically named fields, and codegen already decided which group this binding meant.
  for (uint16_t i = 0; i < g.field_count; i++) {
    const uint32_t fi = static_cast<uint32_t>(g.field_first) + i;
    FieldView f;
    if (!this->catalog_.field(fi, &f))
      return "group or field missing";
    if (std::strcmp(f.name, b.field_name) != 0)
      continue;
    if (b.element >= f.repeat_count)
      return "array element outside catalog repeat count";
    const bool is_text = (f.flags & (FIELD_FLAG_ASCII | FIELD_FLAG_HEXDUMP | FIELD_FLAG_ENUM)) != 0;
    if (is_text != (b.text != nullptr))
      return "catalog field kind does not match the entity";
    if (is_text) {
      size_t width = 0;
      if ((f.flags & FIELD_FLAG_ASCII) != 0) {
        width = f.bit_size / 8;
      } else if ((f.flags & FIELD_FLAG_HEXDUMP) != 0) {
        width = f.bit_size / 4;
      } else {
        for (uint8_t row = 0; row < f.scale_count; row++) {
          ScaleView scale;
          if (!this->catalog_.scale(static_cast<uint32_t>(f.scale_first) + row, &scale))
            return "invalid enum scale";
          width = std::max(width, std::strlen(scale.text));
        }
      }
      if (width >= UDS_TEXT_SLOT_CAP)
        return "catalog text exceeds the text slot";
    }
    b.group_index = gi;
    b.field_index = static_cast<uint16_t>(fi);
    return nullptr;
  }
  return "group or field missing";
}

void UdsHub::build_binding_ranges_() {
  if (this->binding_count_ == 0)
    return;
  auto *begin = this->bindings_;
  auto *end = begin + this->binding_count_;
  // Reuse the dirty link as the registration order until the queue is populated.
  for (uint16_t i = 0; i < this->binding_count_; i++)
    begin[i].next_dirty = i;
  std::sort(begin, end, [](const UdsBinding &a, const UdsBinding &b) {
    const uint16_t a_group = a.resolved ? a.group_index : UINT16_MAX;
    const uint16_t b_group = b.resolved ? b.group_index : UINT16_MAX;
    return a_group != b_group ? a_group < b_group : a.next_dirty < b.next_dirty;
  });
  uint16_t first = 0;
  while (first < this->binding_count_ && begin[first].resolved) {
    uint16_t past = first + 1;
    while (past < this->binding_count_ && begin[past].resolved && begin[past].group_index == begin[first].group_index)
      past++;
    begin[first].group_end = past;
    first = past;
  }
  this->resolved_count_ = first;
}

std::pair<UdsBinding *, UdsBinding *> UdsHub::binding_range_(uint16_t group_index) {
  if (this->resolved_count_ == 0)
    return {nullptr, nullptr};
  auto *end = this->bindings_ + this->resolved_count_;
  auto *first = std::lower_bound(this->bindings_, end, group_index,
                                 [](const UdsBinding &b, uint16_t group) { return b.group_index < group; });
  if (first == end || first->group_index != group_index)
    return {nullptr, nullptr};
  return {first, this->bindings_ + first->group_end};
}

void UdsHub::build_poll_table_() {
  const uint32_t now = millis();
  for (uint16_t i = 0; i < this->binding_count_; i++) {
    const UdsBinding &b = this->bindings_[i];
    if (!b.resolved || b.interval_ms == UDS_INTERVAL_NEVER)
      continue;
    bool seen = false;
    for (uint16_t j = 0; j < i && !seen; j++) {
      const UdsBinding &e = this->bindings_[j];
      seen = e.resolved && e.interval_ms != UDS_INTERVAL_NEVER && e.group_index == b.group_index;
    }
    if (seen)
      continue;
    // UDS-SCHED-1: the group's interval is the minimum across the entities bound to it, and every
    // one of them publishes from each response. Per-sensor due times against a shared request
    // would put the same three bytes on the wire once per sensor.
    uint32_t interval = b.interval_ms;
    for (uint16_t j = i + 1; j < this->binding_count_; j++) {
      const UdsBinding &e = this->bindings_[j];
      if (e.resolved && e.interval_ms != UDS_INTERVAL_NEVER && e.group_index == b.group_index &&
          e.interval_ms < interval)
        interval = e.interval_ms;
    }
    if (!this->sched_.add(b.group_index, interval, now)) {
      ESP_LOGW(TAG, "%s: poll table full at %u groups; '%s' will not be polled", this->log_name_,
               this->sched_.capacity(), b.group_name);
    }
  }
}

void UdsHub::log_report_() {
  uint16_t resolved = 0;
  for (uint16_t i = 0; i < this->binding_count_; i++)
    resolved = static_cast<uint16_t>(resolved + (this->bindings_[i].resolved ? 1 : 0));
  // The hub's own name leads, because two hubs reading one catalog otherwise emit a byte-identical
  // line here — which is exactly what happened on the bench: the only way to tell them apart was to
  // count the bindings.
  ESP_LOGI(TAG,
           "%s: catalog ok: ECU '%s' 0x%03" PRIX32 "/0x%03" PRIX32 ", %u groups, %u fields; %u/%u bindings resolved, "
           "%u group(s) polled",
           this->log_name_, this->ecu_.name, this->ecu_.request_id, this->ecu_.response_id,
           this->catalog_.group_count(), this->catalog_.field_count(), resolved, this->binding_count_,
           this->sched_.size());
}

// -------------------------------------------------------------------------------------------
// loop() — issue one request, then publish a bounded slice of what arrived (§4.1)
// -------------------------------------------------------------------------------------------

void UdsHub::loop() {
  // Snapshot before edge callbacks too: actions refused there wait for the next pass.
  const uint32_t refusals = this->pending_refusals_;
  const uint32_t not_ready_refusals = this->pending_not_ready_refusals_;
  const uint32_t session_refusals = this->pending_session_refusals_;
  this->pending_refusals_ = 0;
  this->pending_not_ready_refusals_ = 0;
  this->pending_session_refusals_ = 0;
  uint32_t action_refusals[ACTION_REFUSAL_COUNT];
  std::memcpy(action_refusals, this->pending_action_refusals_, sizeof(action_refusals));
  std::memset(this->pending_action_refusals_, 0, sizeof(this->pending_action_refusals_));
  const auto health = this->isotp_->port_health();
  const auto edge = this->health_watch_.update(health);
  if (edge == can_gateway::HealthWatch::WENT_DOWN) {
    ESP_LOGW(TAG, "%s: CAN port %s", this->log_name_, can_gateway::port_health_str(health));
    this->status_set_warning();
    // Release queued ownership before callbacks, including callbacks that re-enter actions.
    const uint8_t dropped = this->ondemand_count_;
    const bool raw_dropped = this->raw_pending_len_ != 0;
    this->ondemand_count_ = 0;
    this->ondemand_head_ = 0;
    this->raw_pending_len_ = 0;
    this->abort_port_down_();
    for (uint8_t i = 0; i < dropped; i++)
      this->error_callback_.call(UdsError{"CAN port down", 0});
    if (raw_dropped)
      this->error_callback_.call(UdsError{"CAN port down", 0});
    for (uint8_t i = 0; i < this->sched_.size(); i++)
      this->publish_group_unavailable_(this->sched_.entry(i).group_index, true);
  } else if (edge == can_gateway::HealthWatch::CAME_UP) {
    ESP_LOGI(TAG, "%s: CAN port recovered", this->log_name_);
  }
  for (uint32_t i = 0; i < refusals; i++)
    this->error_callback_.call(UdsError{"CAN port down; request refused, no transmission", 0});
  for (uint32_t i = 0; i < not_ready_refusals; i++)
    this->report_error_("catalog or ECU unavailable; request refused, no transmission", 0);
  for (uint32_t i = 0; i < session_refusals; i++)
    this->report_error_("group requires session or security access; request refused, no transmission", 0);
  // The action already logged the refusal. Deliver its deferred on_error now.
  static const char *const ACTION_REFUSAL_WHAT[ACTION_REFUSAL_COUNT] = {
      "group not in the flashed catalog; request refused, no transmission",
      "on-demand queue full; request dropped, no transmission",
      "raw request outside 1..32 bytes; request refused, no transmission",
      "raw request exceeds isotp max_message_size; request refused, no transmission",
      "a raw request is already queued; request refused, no transmission",
      "CAN port listen-only; request refused, no transmission",
  };
  static_assert(UDS_MAX_REQUEST == 32, "the raw-size refusal text states the request buffer size");
  for (uint8_t why = 0; why < ACTION_REFUSAL_COUNT; why++) {
    for (uint32_t i = 0; i < action_refusals[why]; i++)
      this->error_callback_.call(UdsError{ACTION_REFUSAL_WHAT[why], 0});
  }
  bool send_busy = false;
  if (health == can_gateway::PortHealth::UP && this->catalog_ready()) {
    const uint32_t now = App.get_loop_component_start_time();
    // P2 bounds the START of the response, not its completion (ISO 14229). Once the transport
    // is mid-reassembly, the answer has started: a multi-block response paced at the granted
    // STmin of 20 ms can easily run past half a second of consecutive frames, every one of them
    // on time. So while isotp is receiving, the deadline slides instead of expiring — it cannot
    // slide forever, because N_Cr bounds every inter-frame gap: once it ends the reception,
    // receiving() is false and the deadline expires one P2 later. Without this, the client
    // killed every response longer than one flow-control block (~8 CFs ≈ P2 at that pacing) and
    // blamed the ECU: the bench measured exactly that on 2026-07-30, against the rig and a real
    // battery alike, and the completed answers then landed as foreign_responses on a freed slot.
    if (this->in_flight_ != InFlight::IN_FLIGHT_NONE && this->isotp_->receiving()) {
      if (this->in_flight_ == InFlight::IN_FLIGHT_POLLED) {
        this->sched_.slide_deadline(now, this->p2_ms_);
      } else {
        sched_slide_deadline(this->own_deadline_ms_, now, this->p2_ms_);
      }
    }
    if (this->response_waiting_ && this->in_flight_ == InFlight::IN_FLIGHT_POLLED) {
      // The scheduler owns this deadline, and it is the only signal a silent ECU gives: isotp's
      // N_Bs/N_Cr timers run only during a transfer, so total silence yields no IsoTpError at all.
      const SchedTimeout to = this->sched_.poll(now);
      if (to.slot != SCHED_NONE) {
        const uint16_t gi = this->sched_.entry(static_cast<uint8_t>(to.slot)).group_index;
        this->timeouts_++;
        const char *what = this->timeout_reason_("response timeout");
        this->finish_in_flight_();
        if (to.publish_unavailable)
          this->publish_group_unavailable_(gi);
        this->report_group_error_(gi, what, 0);
      }
    } else if (this->response_waiting_ && this->in_flight_ != InFlight::IN_FLIGHT_NONE &&
               sched_time_reached(now, this->own_deadline_ms_)) {
      const uint16_t gi = this->in_flight_group_;
      this->timeouts_++;
      const char *what = this->timeout_reason_("response timeout (on demand)");
      this->finish_in_flight_();
      this->report_group_error_(gi, what, 0);
    }

    if (this->in_flight_ == InFlight::IN_FLIGHT_NONE && this->enabled_ && this->isotp_->can_transmit())
      send_busy = this->issue_next_(now);
  }
  // Runs even for an inert hub: that is how the entities of a catalog that failed to open, or of a
  // binding that failed to resolve, reach Home Assistant as unavailable rather than as nothing.
  this->publish_dirty_();
  // Evaluated after every callback, so an action run from one of them keeps the loop running.
  const bool watch_schedule = this->update_wake_timer_(send_busy);
  if (!watch_schedule && !this->has_work_())
    this->disable_loop();
}

bool UdsHub::has_work_() const {
  // A request in flight keeps the loop: its P2 deadline slides while isotp receives. The port terms are an
  // edge not yet seen, or one seen that the gateway has not reported (and so would not wake us for). The
  // live state counts too: update_wake_timer_() reads it after loop() sampled it, and a switch that went off
  // and on again between two gateway passes leaves no edge to wake a hub that armed no timer.
  const bool reported_up = this->isotp_->reported_port_up();
  if (this->in_flight_ != InFlight::IN_FLIGHT_NONE || this->ondemand_count_ != 0 || this->raw_pending_len_ != 0 ||
      this->dirty_head_ != NO_BINDING || this->health_watch_.is_up() != reported_up ||
      (this->isotp_->port_health() == can_gateway::PortHealth::UP) != reported_up)
    return true;
  if (this->pending_refusals_ != 0 || this->pending_not_ready_refusals_ != 0 || this->pending_session_refusals_ != 0)
    return true;
  return std::any_of(std::begin(this->pending_action_refusals_), std::end(this->pending_action_refusals_),
                     [](uint32_t count) { return count != 0; });
}

bool UdsHub::update_wake_timer_(bool send_busy) {
  // Use fresh time after processing and publishing. The loop timestamp used to select a
  // request can predate its next due time even when that time has already arrived.
  const uint32_t now = millis();
  std::optional<uint32_t> target;
  if (this->enabled_ && this->catalog_ready() && this->isotp_->port_health() == can_gateway::PortHealth::UP) {
    if (this->in_flight_ == InFlight::IN_FLIGHT_NONE) {
      if (this->isotp_->can_transmit())
        target = this->sched_.next_due(now);
    } else if (this->response_waiting_) {
      target = this->in_flight_ == InFlight::IN_FLIGHT_POLLED ? this->sched_.deadline_ms() : this->own_deadline_ms_;
    }
  }

  if (this->wake_timer_ == nullptr || this->wake_timer_failed_)
    return target.has_value();  // no timer: only polling notices the due time

  if (target && sched_time_reached(now, *target)) {
    this->stop_wake_timer_();
    // Let ISO-TP make progress before retrying a due request it could not admit.
    if (!send_busy)
      wake_loop_threadsafe();
    return true;
  }
  // millis() counts ticks and can still be short of a target whose one-shot has already fired.
  if (target == this->wake_target_ms_)
    return target.has_value() && !esp_timer_is_active(this->wake_timer_);

  this->stop_wake_timer_();
  if (target) {
    const uint64_t delay_us = static_cast<uint64_t>(*target - now) * 1000;
    if (esp_timer_start_once(this->wake_timer_, delay_us) == ESP_OK) {
      this->wake_target_ms_ = target;
    } else {
      this->wake_timer_failed_ = true;
      ESP_LOGW(TAG, "%s: could not arm UDS wake timer; using normal loop polling", this->log_name_);
      return true;
    }
  }
  return false;
}

void UdsHub::stop_wake_timer_() {
  if (this->wake_target_ms_) {
    // A one-shot may have already expired. Only the loop task tracks its target.
    esp_timer_stop(this->wake_timer_);
    this->wake_target_ms_.reset();
  }
}

bool UdsHub::issue_next_(uint32_t now) {
  const bool action_queued = this->raw_pending_len_ != 0 || this->ondemand_count_ != 0;
  // Reserve a scheduler slot only when a poll can take this turn.
  if (this->poll_turn_ || !action_queued) {
    const int16_t slot = this->sched_.next(now, this->p2_ms_);
    if (slot != SCHED_NONE)
      return this->issue_poll_(static_cast<uint8_t>(slot));
  }

  if (!action_queued)
    return false;
  this->poll_turn_ = false;  // The action keeps its turn if the transport is busy.

  // Raw actions take priority over the on-demand FIFO.
  if (this->raw_pending_len_ != 0) {
    const SendResult result = this->send_request_(this->raw_pending_, this->raw_pending_len_, 0xFFFF, true);
    if (result == SendResult::SEND_RESULT_BUSY)
      return true;
    if (result == SendResult::SEND_RESULT_UNSENDABLE) {
      this->raw_pending_len_ = 0;
      return false;
    }
    this->raw_in_flight_sequence_ = this->raw_sequence_;
    ESP_LOGD_HEX(TAG, this->raw_pending_, this->raw_pending_len_, UDS_MAX_REQUEST,
                 "%s: raw request #%" PRIu32 " sent: %s", this->log_name_, this->raw_in_flight_sequence_);
    std::memcpy(this->req_, this->raw_pending_, this->raw_pending_len_);
    this->req_len_ = this->raw_pending_len_;
    this->raw_pending_len_ = 0;
    this->in_flight_ = InFlight::IN_FLIGHT_RAW;
    this->poll_turn_ = this->sched_.polling();
    this->in_flight_group_ = 0xFFFF;
    this->in_flight_resp_min_ = 0;
    this->response_waiting_ = false;
    this->requests_sent_++;
    return false;
  }

  const uint8_t head = this->ondemand_head_;
  const uint16_t gi = this->ondemand_[head];
  const bool allow_active = this->ondemand_active_[head];
  // Release ownership before a refusal callback can disable the hub and clear its queue.
  this->ondemand_head_ = static_cast<uint8_t>((head + 1) % UDS_ONDEMAND_QUEUE);
  this->ondemand_count_--;
  const SendResult result = this->send_group_(gi, allow_active);
  if (result == SendResult::SEND_RESULT_BUSY) {
    // BUSY has no callback: put the identical request back at the head.
    this->ondemand_head_ = head;
    this->ondemand_count_++;
    return true;
  }
  if (result == SendResult::SEND_RESULT_UNSENDABLE)
    return false;  // dropped: retrying would log once per loop and never succeed
  this->in_flight_ = InFlight::IN_FLIGHT_ONDEMAND;
  this->poll_turn_ = this->sched_.polling();
  this->response_waiting_ = false;
  return false;
}

bool UdsHub::issue_poll_(uint8_t slot) {
  const uint16_t gi = this->sched_.entry(slot).group_index;
  const SendResult result = this->send_group_(gi);
  if (result == SendResult::SEND_RESULT_BUSY) {
    // Release the slot without judging it: isotp refuses while another transfer is in flight, and
    // that is backpressure, not an answer the ECU failed to give. on_failure() here would apply a
    // doubling backoff and an unavailability count to a request that was never asked.
    this->sched_.cancel_in_flight();
    this->poll_turn_ = true;
    return true;
  }
  if (result == SendResult::SEND_RESULT_UNSENDABLE) {
    // Suspend rather than back off: the request bytes will not become assemblable, so this is the
    // same "stop asking" case as NRC 0x31, and it keeps the warning to one line for the run.
    this->sched_.suspend(slot);
    this->groups_suspended_++;
    this->publish_group_unavailable_(gi);
    return false;
  }
  this->response_waiting_ = false;
  this->in_flight_ = InFlight::IN_FLIGHT_POLLED;
  this->in_flight_slot_ = slot;
  this->poll_turn_ = false;
  return false;
}

bool UdsHub::check_ready_() {
  if (!this->enabled_) {
    ESP_LOGW(TAG, "%s: hub disabled; request refused, no transmission", this->log_name_);
    return false;
  }
  if (this->catalog_ready())
    return true;
  this->status_set_warning();
  this->pending_not_ready_refusals_++;
  this->wake_();
  return false;
}

bool UdsHub::check_group_access_(uint16_t group_index) {
  GroupView g;
  if (!this->catalog_.group(group_index, &g))
    return false;
  if ((g.flags & GROUP_FLAG_NEEDS_SESSION) == 0 && (g.flags & GROUP_FLAG_NEEDS_SECURITY) == 0)
    return true;
  ESP_LOGW(TAG, "%s: group '%s' requires session or security access; request refused, no transmission", this->log_name_,
           g.name);
  this->status_set_warning();
  this->pending_session_refusals_++;
  this->wake_();
  return false;
}

UdsHub::SendResult UdsHub::send_request_(const uint8_t *data, uint8_t len, uint16_t group_index, bool allow_active) {
  // The only call to ISO-TP send: enforce permissions against the flashed catalog and check
  // transport capacity for polling, queued actions and raw requests alike.
  if (!this->check_ready_())
    return SendResult::SEND_RESULT_UNSENDABLE;
  const char *reason = nullptr;
  if (group_index != 0xFFFF) {
    GroupView g;
    if (group_index < this->ecu_.group_first || group_index >= this->ecu_.group_first + this->ecu_.group_count ||
        !this->catalog_.group(group_index, &g)) {
      reason = "group outside resolved ECU; request refused, no transmission";
    } else if (!this->check_group_access_(group_index)) {
      return SendResult::SEND_RESULT_UNSENDABLE;
    } else if (!allow_active && (g.flags & GROUP_FLAG_SAFE_READ) == 0) {
      reason = "group is not SAFE_READ; request refused, no transmission";
    }
  }
  if (allow_active && !this->allow_active_services_)
    reason = "active services disabled; request refused, no transmission";
  if (len > this->isotp_->get_max_message_size())
    reason = "request exceeds isotp max_message_size; request refused, no transmission";
  if (reason != nullptr) {
    this->status_set_warning();
    this->report_group_error_(group_index, reason, 0);
    return SendResult::SEND_RESULT_UNSENDABLE;
  }
  if (!this->isotp_->send(data, len))
    return SendResult::SEND_RESULT_BUSY;
#ifdef ESPCARS_UDS_LATENCY_ACTIVE
#ifndef ESPCARS_UDS_LATENCY_PUB
  if (this->latency_gap_pending_) {
    loop_metrics::latency_end(FOLLOWUP_LATENCY_ENDPOINT, this->latency_key_(this->requests_sent_));
    this->latency_gap_pending_ = false;
  }
#endif
  // The caller increments requests_sent_ after this successful admission.
  loop_metrics::latency_start(RTT_LATENCY_ENDPOINT, this->latency_key_(this->requests_sent_ + 1));
#endif
  return SendResult::SEND_RESULT_SENT;
}

UdsHub::SendResult UdsHub::send_group_(uint16_t group_index, bool allow_active) {
  GroupView g;
  if (!this->catalog_.group(group_index, &g)) {
    this->status_set_warning();
    this->report_error_("group index outside catalog; request refused, no transmission", 0);
    return SendResult::SEND_RESULT_UNSENDABLE;
  }
  const uint8_t n = build_request(this->catalog_, g, this->req_, sizeof(this->req_));
  if (n == 0) {
    // build_request() also refuses a group whose `sid` disagrees with its first request byte — a
    // compiler bug that response validation would otherwise judge with the wrong SID.
    this->status_set_warning();
    this->report_group_error_(group_index, "request cannot be assembled; request refused, no transmission", 0);
    return SendResult::SEND_RESULT_UNSENDABLE;
  }
  const SendResult result = this->send_request_(this->req_, n, group_index, allow_active);
  if (result != SendResult::SEND_RESULT_SENT) {
    this->req_len_ = 0;  // nothing on the wire, so nothing may be matched against these bytes
    return result;
  }
  this->req_len_ = n;
  this->in_flight_group_ = group_index;
  this->in_flight_resp_min_ = g.resp_min_len;
  this->pending_streak_ = 0;
  this->requests_sent_++;
  return SendResult::SEND_RESULT_SENT;
}

void UdsHub::on_sent() {
  if (this->in_flight_ == InFlight::IN_FLIGHT_NONE || this->response_waiting_)
    return;
  const uint32_t now = millis();
  this->wake_();
  this->response_waiting_ = true;
  if (this->in_flight_ == InFlight::IN_FLIGHT_POLLED) {
    this->sched_.arm_deadline(now, this->p2_ms_);
  } else {
    this->own_deadline_ms_ = now + this->p2_ms_;
  }
  this->wake_after_callback_();
}

void UdsHub::wake_after_callback_() {
  // The ISO-TP callback may run after this hub's loop in the current pass.
  if (this->enabled_)
    wake_loop_threadsafe();
}

void UdsHub::finish_in_flight_() {
  this->in_flight_ = InFlight::IN_FLIGHT_NONE;
  this->response_waiting_ = false;
  this->req_len_ = 0;
  this->pending_streak_ = 0;
  this->rx_error_latched_ = false;
}

const char *UdsHub::timeout_reason_(const char *plain) const {
  if (!this->rx_error_latched_)
    return plain;
  // Static texts only: UdsError carries the pointer across delayed automations.
  switch (this->rx_error_) {
    case isotp::IsoTpError::TIMEOUT_CF:
      return "response timeout after transport error (N_Cr timeout)";
    case isotp::IsoTpError::WRONG_SEQUENCE:
      return "response timeout after transport error (wrong sequence)";
    case isotp::IsoTpError::OVERFLOW_LOCAL:
      return "response timeout after transport error (response exceeds max_message_size)";
    default:
      return "response timeout after transport error";
  }
}

// -------------------------------------------------------------------------------------------
// on_message() — inside can_gateway's drain: validate, decode into slots, publish nothing
// -------------------------------------------------------------------------------------------

void UdsHub::on_message(const isotp::MessageView &msg) {
  if (this->in_flight_ == InFlight::IN_FLIGHT_NONE || this->req_len_ == 0 ||
      (!this->response_waiting_ && !this->isotp_->tx_started())) {
    this->foreign_responses_++;
    return;
  }
  this->wake_();
  const uint32_t now = millis();
  const ResponseCheck rc = classify_response(this->req_, this->req_len_, msg.data, msg.size, this->in_flight_resp_min_);
  // ISO-TP owns the bytes until this consumer returns. Actions only queue requests.
  const bool raw = this->in_flight_ == InFlight::IN_FLIGHT_RAW;
  switch (rc.verdict) {
    case RespVerdict::RESP_VERDICT_NOT_OURS:
      // A stale answer to the previous request, or another tester's. Counted and ignored — it must
      // never complete the request we are actually waiting for.
      this->foreign_responses_++;
      return;
    case RespVerdict::RESP_VERDICT_TOO_SHORT:
      // Too short to check the SID echo against, so it cannot complete the request either. The
      // deadline still runs, and a real answer may yet arrive.
      this->short_responses_++;
      return;
    case RespVerdict::RESP_VERDICT_NEGATIVE:
      this->negative_responses_++;
      this->last_nrc_ = rc.nrc;
      this->handle_negative_(rc, now);
      if (raw && rc.nrc_class != NrcClass::NRC_CLASS_PENDING)
        this->raw_response_callback_.call(msg);
      this->wake_after_callback_();
      return;
    case RespVerdict::RESP_VERDICT_PARTIAL:
    case RespVerdict::RESP_VERDICT_ACCEPT:
      break;
  }

#ifdef ESPCARS_UDS_LATENCY_ACTIVE
  const uint32_t key = this->latency_key_(this->requests_sent_);
  loop_metrics::latency_end(RTT_LATENCY_ENDPOINT, key);
#ifndef ESPCARS_UDS_LATENCY_PUB
  loop_metrics::latency_start(FOLLOWUP_LATENCY_ENDPOINT, key);
  this->latency_gap_pending_ = true;
#endif
#endif

  // RESP_VERDICT_PARTIAL is a success. An ECU answering with fewer array elements than its database declares is
  // ordinary — a real factory database can model more elements than a particular unit has wired —
  // so the covered fields decode, the uncovered ones are skipped and counted, and the group's
  // failure streak resets exactly as it would for a full response.
  const bool partial = rc.verdict == RespVerdict::RESP_VERDICT_PARTIAL;
  this->responses_accepted_++;
  this->status_clear_warning();
  if (partial)
    this->partial_responses_++;
  if (raw) {
    ESP_LOGD(TAG, "%s: raw response accepted for request #%" PRIu32 ", %u bytes", this->log_name_,
             this->raw_in_flight_sequence_, msg.size);
  } else {
    this->decode_group_(this->in_flight_group_, msg.data, msg.size, partial);
  }
  if (this->in_flight_ == InFlight::IN_FLIGHT_POLLED) {
    this->sched_.on_success(this->in_flight_slot_, now);
  } else if (this->in_flight_ == InFlight::IN_FLIGHT_ONDEMAND) {
    this->sched_.on_ondemand_success(this->in_flight_group_);
  }
  this->finish_in_flight_();
  if (raw)
    this->raw_response_callback_.call(msg);
  this->wake_after_callback_();
}

void UdsHub::handle_negative_(const ResponseCheck &rc, uint32_t now) {
  switch (rc.nrc_class) {
    case NrcClass::NRC_CLASS_PENDING:
      // 0x78: correctly received, response pending. Extend and keep waiting — but bounded, or an
      // ECU that answers nothing else holds the single in-flight slot and stops every group.
      if (++this->pending_streak_ > UDS_MAX_PENDING) {
        this->fail_in_flight_(now, "too many 'response pending' answers", rc.nrc);
        return;
      }
      this->response_waiting_ = true;
      if (this->in_flight_ == InFlight::IN_FLIGHT_POLLED) {
        this->sched_.extend_deadline(now, this->p2_ext_ms_);
      } else {
        this->own_deadline_ms_ = now + this->p2_ext_ms_;
      }
      return;
    case NrcClass::NRC_CLASS_UNSUPPORTED:
    case NrcClass::NRC_CLASS_DENIED:
      // Permanent. Polling a DID this ECU does not implement forever is how a diagnostic client
      // makes itself a nuisance on a bus (UDS-SCHED-6).
      this->suspend_in_flight_(rc.nrc);
      return;
    default:  // NRC_CLASS_BUSY, NRC_CLASS_OTHER
      this->fail_in_flight_(now, "negative response", rc.nrc);
      return;
  }
}

void UdsHub::fail_in_flight_(uint32_t now, const char *what, uint8_t nrc) {
  const uint16_t gi = this->in_flight_group_;
  if (this->in_flight_ == InFlight::IN_FLIGHT_POLLED) {
    if (this->sched_.on_failure(this->in_flight_slot_, now))
      this->publish_group_unavailable_(gi);
  }
  this->finish_in_flight_();
  this->report_group_error_(gi, what, nrc);
}

void UdsHub::suspend_in_flight_(uint8_t nrc) {
  if (this->in_flight_ == InFlight::IN_FLIGHT_RAW) {
    ESP_LOGW(TAG, "%s: raw request answered NRC 0x%02X", this->log_name_, nrc);
    this->finish_in_flight_();
    this->status_set_warning();
    this->error_callback_.call(UdsError{"raw request: negative response", nrc});
    return;
  }
  const uint16_t gi = this->in_flight_group_;
  GroupView g;
  const char *name = this->catalog_.group(gi, &g) ? g.name : "?";
  if (this->in_flight_ == InFlight::IN_FLIGHT_POLLED) {
    this->sched_.suspend(this->in_flight_slot_);
    this->groups_suspended_++;
    ESP_LOGW(TAG, "%s: group '%s' answered NRC 0x%02X — permanently unsupported, no longer polled", this->log_name_,
             name, nrc);
  } else {
    ESP_LOGW(TAG, "%s: group '%s' answered NRC 0x%02X", this->log_name_, name, nrc);
  }
  this->publish_group_unavailable_(gi);
  this->finish_in_flight_();
  this->report_group_error_(gi, "group unsupported", nrc);
}

bool UdsHub::abort_port_down_() {
  this->stop_wake_timer_();
  if (this->in_flight_ == InFlight::IN_FLIGHT_NONE)
    return false;
  if (this->in_flight_ == InFlight::IN_FLIGHT_POLLED)
    this->sched_.cancel_in_flight();
  this->finish_in_flight_();
  this->status_set_warning();
  const auto health = this->isotp_->port_health();
  ESP_LOGD(TAG, "%s: CAN port %s; in-flight request aborted", this->log_name_,
           health == can_gateway::PortHealth::UP ? LOG_STR_LITERAL("down") : can_gateway::port_health_str(health));
  this->error_callback_.call(UdsError{"CAN port down", 0});
  return true;
}

bool UdsHub::check_port_() {
  const auto health = this->isotp_->port_health();
  if (health == can_gateway::PortHealth::UP) {
    if (this->isotp_->can_transmit())
      return true;
    ESP_LOGD(TAG, "%s: CAN port listen-only; request refused, no transmission", this->log_name_);
    this->defer_action_refusal_(ACTION_REFUSAL_LISTEN_ONLY);
    return false;
  }
  ESP_LOGD(TAG, "%s: CAN port %s; request refused, no transmission", this->log_name_,
           can_gateway::port_health_str(health));
  this->pending_refusals_++;
  this->wake_();
  return false;
}

void UdsHub::on_error(isotp::IsoTpError error) {
  // The interrupted message may be unrelated, and its replacement may be our response.
  if (error == isotp::IsoTpError::RX_SUPERSEDED)
    return;
  this->wake_();
  if (error == isotp::IsoTpError::PORT_DOWN) {
    if (this->abort_port_down_())
      this->wake_after_callback_();
    return;
  }
  if (this->in_flight_ == InFlight::IN_FLIGHT_NONE)
    return;  // a transport failure on someone else's transfer; isotp already logged it
  // Only a failure of OUR transfer may fail the request. A send-side error belongs to us only while
  // our request is still being sent (after on_sent() it is another sender's, e.g. an isotp.send).
  // A receive-side error (N_Cr, sequence, overflow, an aborted reception) cannot be attributed:
  // isotp has one rx_id, and the reassembly it ends may be another tester's reply. isotp logged it;
  // P2 decides — the deadline was sliding while isotp received, so our own broken answer still
  // fails as a timeout one P2 after its last frame.
  const bool send_side = error == isotp::IsoTpError::TIMEOUT_FC || error == isotp::IsoTpError::OVERFLOW_REMOTE ||
                         error == isotp::IsoTpError::TX_STALLED;
  if (!send_side || this->response_waiting_) {
    if (!send_side && this->response_waiting_) {
      // Latched for this request only: if it then times out, the timeout names the error, so an ECU
      // whose answer always overflows or breaks its sequence does not read as a silent one.
      this->rx_error_latched_ = true;
      this->rx_error_ = error;
    }
    ESP_LOGD(TAG, "%s: transport error %u not attributed to the request in flight; waiting for P2", this->log_name_,
             static_cast<unsigned>(error));
    return;
  }
  this->fail_in_flight_(millis(), "transport error", 0);
  this->wake_after_callback_();
}

// -------------------------------------------------------------------------------------------
// Decode (in the callback) and publish (from loop) — the §4.1 split
// -------------------------------------------------------------------------------------------

void UdsHub::decode_group_(uint16_t group_index, const uint8_t *resp, size_t resp_len, bool partial) {
#if defined(ESPCARS_UDS_LATENCY_ACTIVE) && defined(ESPCARS_UDS_LATENCY_PUB)
  bool publish_sample_started = false;
#endif
  const auto [first, end] = this->binding_range_(group_index);
  for (auto *binding = first; binding != end; ++binding) {
    auto &b = *binding;
    FieldView f;
    if (!this->catalog_.field(b.field_index, &f))
      continue;
    // `resp_min_len` is the fast-path hint: at or above it every field of the group is covered, so
    // only a short response needs the per-field coverage question asked at all (format §4).
    const bool uncovered = partial && !field_covered(f, resp_len, b.element);
#if defined(ESPCARS_UDS_LATENCY_ACTIVE) && defined(ESPCARS_UDS_LATENCY_PUB)
    if (!uncovered || !b.uncovered) {
      this->abandon_publish_latency_(b);
      b.latency_publish_key = this->latency_key_(this->requests_sent_);
      b.latency_publish_pending = true;
      if (!publish_sample_started) {
        loop_metrics::latency_start(FOLLOWUP_LATENCY_ENDPOINT, b.latency_publish_key);
        publish_sample_started = true;
      }
    }
#endif
    if (uncovered) {
      this->note_uncovered_(b);
      continue;
    }
    if (b.text != nullptr) {
      this->decode_text_(b, f, resp, resp_len);
    } else {
      const Decoded d = decode_numeric(this->catalog_, f, resp, resp_len, b.element);
      b.value = d.value;
      b.valid = d.valid;
      if (!d.valid)
        this->decode_unmatched_++;
    }
    b.uncovered = false;
    this->mark_dirty_(b);
  }
}

void UdsHub::note_uncovered_(UdsBinding &b) {
  if (b.uncovered)
    return;  // already reported and already published unavailable — do not flap
  b.uncovered = true;
  b.valid = false;
  this->mark_dirty_(b);
  this->fields_uncovered_++;
  if (!b.uncovered_logged) {
    b.uncovered_logged = true;
    ESP_LOGW(TAG, "%s: field '%s'%s is past the end of what this ECU answers for group '%s' — unavailable",
             this->log_name_, b.field_name, b.element != 0 ? LOG_STR_LITERAL(" (an array element)") : "", b.group_name);
  }
}

void UdsHub::decode_text_(UdsBinding &b, const FieldView &f, const uint8_t *resp, size_t resp_len) {
  b.text[0] = '\0';
  b.valid = false;
  if ((f.flags & FIELD_FLAG_ASCII) != 0) {
    b.valid = extract_ascii(resp, resp_len, f, b.element, b.text, UDS_TEXT_SLOT_CAP);
  } else if ((f.flags & FIELD_FLAG_HEXDUMP) != 0) {
    b.valid = extract_hexdump(resp, resp_len, f, b.element, b.text, UDS_TEXT_SLOT_CAP) != 0;
  } else {
    const Decoded d = decode_numeric(this->catalog_, f, resp, resp_len, b.element);
    if (d.text != nullptr)
      copy_bounded(b.text, UDS_TEXT_SLOT_CAP, d.text);
    // A matched INVALID row still carries its text ("Signal not available"), and for a text entity
    // that text *is* the honest state — so it publishes as valid, and like any row with text it
    // does not count toward decode_unmatched; only a decode with no text at all does.
    b.valid = d.text != nullptr;
  }
  if (!b.valid)
    this->decode_unmatched_++;
}

#if defined(ESPCARS_UDS_LATENCY_ACTIVE) && defined(ESPCARS_UDS_LATENCY_PUB)
void UdsHub::abandon_publish_latency_(const UdsBinding &binding) {
  if (!binding.latency_publish_pending)
    return;
  const auto [first, end] = this->binding_range_(binding.group_index);
  for (auto *b = first; b != end; ++b) {
    if (b->latency_publish_pending && b->latency_publish_key == binding.latency_publish_key)
      b->latency_publish_pending = false;
  }
}

bool UdsHub::has_pending_publish_(const UdsBinding &binding) {
  const auto [first, end] = this->binding_range_(binding.group_index);
  for (const auto *b = first; b != end; ++b) {
    if (b->latency_publish_pending && b->latency_publish_key == binding.latency_publish_key)
      return true;
  }
  return false;
}
#endif

void UdsHub::mark_dirty_(UdsBinding &b) {
  if (b.dirty)
    return;
  const auto index = static_cast<uint16_t>(&b - this->bindings_);
  b.dirty = true;
  b.next_dirty = NO_BINDING;
  if (this->dirty_tail_ == NO_BINDING) {
    this->dirty_head_ = index;
  } else {
    this->bindings_[this->dirty_tail_].next_dirty = index;
  }
  this->dirty_tail_ = index;
}

void UdsHub::publish_dirty_() {
  for (uint8_t published = 0; published < UDS_PUBLISH_PER_LOOP && this->dirty_head_ != NO_BINDING; published++) {
    UdsBinding &b = this->bindings_[this->dirty_head_];
    this->dirty_head_ = b.next_dirty;
    if (this->dirty_head_ == NO_BINDING)
      this->dirty_tail_ = NO_BINDING;
    b.dirty = false;
    FieldView f{};
    const bool have_field = b.resolved && this->catalog_.field(b.field_index, &f);
#ifdef USE_TEXT_SENSOR
    if (b.text != nullptr && b.text_sensor != nullptr) {
      // A text entity has no NaN. An unavailable one publishes the empty string, which Home
      // Assistant shows as blank rather than as a stale reading.
      b.text_sensor->publish_state(b.valid ? b.text : "");
    }
#endif
#ifdef USE_SENSOR
    if (b.text == nullptr && b.sensor != nullptr)
      b.sensor->publish_state(b.valid ? b.value : NAN);
#endif
#if defined(ESPCARS_UDS_LATENCY_ACTIVE) && defined(ESPCARS_UDS_LATENCY_PUB)
    if (b.latency_publish_pending) {
      b.latency_publish_pending = false;
      if (!this->has_pending_publish_(b))
        loop_metrics::latency_end(FOLLOWUP_LATENCY_ENDPOINT, b.latency_publish_key);
    }
#endif
    if (this->value_callback_.empty())
      continue;
    const UdsValue v{b.field_name, have_field ? f.unit : "", b.text != nullptr ? b.text : "", b.valid ? b.value : NAN,
                     b.valid};
    this->value_callback_.call(v);
  }
  if (this->dirty_head_ != NO_BINDING)
    wake_loop_threadsafe();
}

void UdsHub::publish_group_unavailable_(uint16_t group_index, bool polled_only) {
  const auto [first, end] = this->binding_range_(group_index);
  for (auto *binding = first; binding != end; ++binding) {
    auto &b = *binding;
    if (polled_only && b.interval_ms == UDS_INTERVAL_NEVER)
      continue;
#if defined(ESPCARS_UDS_LATENCY_ACTIVE) && defined(ESPCARS_UDS_LATENCY_PUB)
    this->abandon_publish_latency_(b);
#endif
    b.valid = false;
    this->mark_dirty_(b);
  }
}

void UdsHub::mark_all_unavailable_() {
  for (uint16_t i = 0; i < this->binding_count_; i++) {
    this->bindings_[i].valid = false;
    this->mark_dirty_(this->bindings_[i]);
  }
}

void UdsHub::report_error_(const char *what, uint8_t nrc) {
  this->status_set_warning();
  if (nrc != 0) {
    ESP_LOGW(TAG, "%s: %s (NRC 0x%02X)", this->log_name_, what, nrc);
  } else {
    ESP_LOGW(TAG, "%s: %s", this->log_name_, what);
  }
  this->error_callback_.call(UdsError{what, nrc});
}

void UdsHub::report_group_error_(uint16_t group_index, const char *what, uint8_t nrc) {
  this->status_set_warning();
  GroupView g;
  if (group_index == 0xFFFF || !this->catalog_.group(group_index, &g)) {
    // uds.raw, or a group the catalog cannot resolve any more: nothing truthful to name.
    this->report_error_(what, nrc);
    return;
  }
  // Delayed automations copy UdsError by value: keep its reason static, even across later errors.
  if (nrc != 0) {
    ESP_LOGW(TAG, "%s: group '%s': %s (NRC 0x%02X)", this->log_name_, g.name, what, nrc);
  } else {
    ESP_LOGW(TAG, "%s: group '%s': %s", this->log_name_, g.name, what);
  }
  this->error_callback_.call(UdsError{what, nrc});
}

void UdsHub::copy_bounded(char *dst, size_t cap, const char *src) {
  size_t i = 0;
  for (; i + 1 < cap && src[i] != '\0'; i++)
    dst[i] = src[i];
  dst[i] = '\0';
}

// -------------------------------------------------------------------------------------------
// Actions
// -------------------------------------------------------------------------------------------

bool UdsHub::enqueue_(uint16_t group_index, bool allow_active) {
  if (this->ondemand_count_ >= UDS_ONDEMAND_QUEUE) {
    ESP_LOGW(TAG, "%s: on-demand queue full (%u); request dropped", this->log_name_, UDS_ONDEMAND_QUEUE);
    this->defer_action_refusal_(ACTION_REFUSAL_QUEUE_FULL);
    return false;
  }
  const uint8_t tail = static_cast<uint8_t>((this->ondemand_head_ + this->ondemand_count_) % UDS_ONDEMAND_QUEUE);
  this->ondemand_[tail] = group_index;
  this->ondemand_active_[tail] = allow_active;
  this->ondemand_count_++;
  this->wake_();
  return true;
}

bool UdsHub::request_read(const char *group_name) {
  if (!this->check_port_())
    return false;
  if (!this->check_ready_()) {
    return false;
  }
  uint16_t gi = 0;
  GroupView g;
  if (!this->find_group_(group_name, &gi) || !this->catalog_.group(gi, &g)) {
    ESP_LOGW(TAG, "%s: uds.read: group '%s' is not in this catalog", this->log_name_, group_name);
    this->defer_action_refusal_(ACTION_REFUSAL_UNKNOWN_GROUP);
    return false;
  }
  if (!this->check_group_access_(gi))
    return false;
  // UDS-U10, the floor: uds.read accepts SAFE_READ groups only, whatever allow_active_services
  // says. The flag covers only service identifiers that cannot change ECU state.
  if ((g.flags & GROUP_FLAG_SAFE_READ) == 0) {
    ESP_LOGW(TAG, "%s: uds.read refused: group '%s' is not a safe read — use uds.execute", this->log_name_, g.name);
    return false;
  }
  return this->enqueue_(gi);
}

bool UdsHub::request_execute(const char *group_name) {
  if (!this->check_port_())
    return false;
  if (!this->check_ready_())
    return false;
  if (!this->allow_active_services_) {
    ESP_LOGW(TAG, "%s: uds.execute refused: this hub sets allow_active_services: false", this->log_name_);
    return false;
  }
  uint16_t gi = 0;
  if (!this->find_group_(group_name, &gi)) {
    ESP_LOGW(TAG, "%s: uds.execute: group '%s' is not in this catalog", this->log_name_, group_name);
    this->defer_action_refusal_(ACTION_REFUSAL_UNKNOWN_GROUP);
    return false;
  }
  if (!this->check_group_access_(gi))
    return false;
  return this->enqueue_(gi, true);
}

bool UdsHub::send_raw(const uint8_t *data, size_t len) {
  if (!this->check_port_())
    return false;
  if (!this->check_ready_())
    return false;
  if (!this->allow_active_services_) {
    ESP_LOGW(TAG, "%s: uds.raw refused: this hub sets allow_active_services: false", this->log_name_);
    return false;
  }
  if (data == nullptr || len == 0 || len > UDS_MAX_REQUEST) {
    ESP_LOGW(TAG, "%s: uds.raw refused: %u bytes is outside 1..%u", this->log_name_, static_cast<unsigned>(len),
             static_cast<unsigned>(UDS_MAX_REQUEST));
    this->defer_action_refusal_(ACTION_REFUSAL_RAW_SIZE);
    return false;
  }
  if (len > this->isotp_->get_max_message_size()) {
    this->status_set_warning();
    ESP_LOGW(TAG, "%s: raw request exceeds isotp max_message_size; request refused, no transmission", this->log_name_);
    this->defer_action_refusal_(ACTION_REFUSAL_RAW_CAPACITY);
    return false;
  }
  if (this->raw_pending_len_ != 0) {
    ESP_LOGW(TAG, "%s: uds.raw refused: a raw request is already queued", this->log_name_);
    this->defer_action_refusal_(ACTION_REFUSAL_RAW_QUEUED);
    return false;
  }
  std::memcpy(this->raw_pending_, data, len);
  this->raw_pending_len_ = static_cast<uint8_t>(len);
  this->raw_sequence_++;
  this->wake_();
  ESP_LOGD_HEX(TAG, data, len, UDS_MAX_REQUEST, "%s: raw request #%" PRIu32 " queued: %s", this->log_name_,
               this->raw_sequence_);
  return true;
}

void UdsHub::set_polling(bool enabled) {
  if (this->sched_.polling() == enabled)
    return;
  const uint32_t now = millis();
  if (enabled) {
    this->sched_.resume(now);
  } else {
    this->sched_.pause(now);
    this->poll_turn_ = false;
    if (this->in_flight_ == InFlight::IN_FLIGHT_NONE)
      this->stop_wake_timer_();
  }
  this->wake_();
}

void UdsHub::set_enabled(bool enabled) {
  if (this->enabled_ == enabled)
    return;
  this->enabled_ = enabled;
  this->wake_();
  if (!enabled) {
    this->stop_wake_timer_();
    // Dropped actions raise no on_error (UDS-TX-10); the WARN is the only trace.
    const unsigned dropped = this->ondemand_count_ + (this->raw_pending_len_ != 0 ? 1u : 0u);
    this->ondemand_count_ = 0;
    this->ondemand_head_ = 0;
    this->raw_pending_len_ = 0;
    if (dropped != 0) {
      ESP_LOGW(TAG, "%s: polling disabled; %u queued action(s) dropped, no transmission", this->log_name_, dropped);
    }
  }
  ESP_LOGI(TAG, "%s: polling %s", this->log_name_, enabled ? LOG_STR_LITERAL("enabled") : LOG_STR_LITERAL("disabled"));
}

// -------------------------------------------------------------------------------------------
// dump_config — §3.2: state what was FOUND, not what was configured
// -------------------------------------------------------------------------------------------

void UdsHub::dump_config() {
  ESP_LOGCONFIG(TAG, "UDS client '%s':", this->log_name_);
  if (!this->catalog_ready()) {
    ESP_LOGE(TAG, "  Catalog UNAVAILABLE: %s",
             this->catalog_error_ != nullptr ? this->catalog_error_ : LOG_STR_LITERAL("unknown"));
    ESP_LOGE(TAG, "  This hub sends nothing and every entity stays unavailable.");
    return;
  }
  if (this->embedded_ != nullptr) {
    ESP_LOGCONFIG(TAG, "  Catalog: embedded, %u bytes", static_cast<unsigned>(this->embedded_len_));
  } else {
    ESP_LOGCONFIG(TAG, "  Catalog: partition '%s', %u bytes mapped", this->partition_name_,
                  static_cast<unsigned>(this->mapped_size_));
  }
  ESP_LOGCONFIG(TAG, "  Catalog size: %" PRIu32 " bytes, format version %u", this->catalog_.total_size(),
                CATALOG_FORMAT_VERSION);
  if (this->expected_crc_ == 0) {
    ESP_LOGCONFIG(TAG, "  CRC: 0x%08" PRIX32 " (no config-time value to compare)", this->catalog_.crc32());
  } else if (this->expected_crc_ == this->catalog_.crc32()) {
    ESP_LOGCONFIG(TAG, "  CRC: 0x%08" PRIX32 " (matches the config-time catalog)", this->catalog_.crc32());
  } else {
    ESP_LOGW(TAG,
             "  CRC: 0x%08" PRIX32 " DIFFERS from the config-time 0x%08" PRIX32 " — the flashed catalog is not "
             "the one this YAML validated against",
             this->catalog_.crc32(), this->expected_crc_);
  }
  ESP_LOGCONFIG(TAG, "  ECU: '%s', request 0x%03" PRIX32 ", response 0x%03" PRIX32 "%s", this->ecu_.name,
                this->ecu_.request_id, this->ecu_.response_id,
                (this->ecu_.flags & ECU_FLAG_EXTENDED_ID) != 0 ? LOG_STR_LITERAL(" (29-bit)") : "");
  ESP_LOGCONFIG(TAG, "  Timing: P2 %u ms, P2* %u ms; catalog suggests block size %u, STmin raw 0x%02X", this->p2_ms_,
                this->p2_ext_ms_, this->ecu_.block_size, this->ecu_.st_min_raw);
  ESP_LOGCONFIG(TAG, "  Catalog holds %u groups and %u fields", this->catalog_.group_count(),
                this->catalog_.field_count());
  ESP_LOGCONFIG(TAG, "  Bindings: %u of %u reserved", this->binding_count_, this->binding_capacity_);
  ESP_LOGCONFIG(TAG, "  Polled groups: %u of %u slots", this->sched_.size(), this->sched_.capacity());
  for (uint8_t i = 0; i < this->sched_.size(); i++) {
    const PollEntry &e = this->sched_.entry(i);
    GroupView g;
    if (this->catalog_.group(e.group_index, &g)) {
      ESP_LOGCONFIG(TAG, "    '%s' (DID 0x%04X, response >= %u B) every %" PRIu32 " ms", g.name, g.did, g.resp_min_len,
                    e.interval_ms);
    }
  }
  uint16_t uncovered = 0;
  for (uint16_t i = 0; i < this->binding_count_; i++) {
    const UdsBinding &b = this->bindings_[i];
    if (!b.resolved) {
      ESP_LOGE(TAG, "  UNRESOLVED: field '%s' in group '%s' — this entity stays unavailable", b.field_name,
               b.group_name);
    }
    if (b.uncovered)
      uncovered = static_cast<uint16_t>(uncovered + 1);
  }
  // Reported even though it is not an error: a config that reads array elements the ECU does not
  // send should say so on every boot, or "unavailable" looks like a wiring fault.
  if (this->partial_responses_ != 0 || uncovered != 0) {
    ESP_LOGCONFIG(TAG, "  Partial responses: %" PRIu32 " (%u binding(s) never covered)", this->partial_responses_,
                  uncovered);
  }
  // A stale answer to an earlier request (or another tester's) and a runt response are dropped and
  // the request then ends as a timeout; without these, "timeouts" reads as a silent ECU.
  if (this->foreign_responses_ != 0 || this->short_responses_ != 0) {
    ESP_LOGCONFIG(TAG, "  Dropped responses: foreign=%" PRIu32 ", short=%" PRIu32, this->foreign_responses_,
                  this->short_responses_);
  }
  ESP_LOGCONFIG(TAG, "  Max consecutive failures: %u", this->max_failures_);
  ESP_LOGCONFIG(TAG, "  Active services: %s",
                this->allow_active_services_ ? LOG_STR_LITERAL("ALLOWED") : LOG_STR_LITERAL("refused"));
}

#ifdef USE_SENSOR
void UdsDiagnostics::publish_changed(sensor::Sensor *s, uint32_t value, uint32_t &last) {
  if (s == nullptr || value == last)
    return;
  last = value;
  s->publish_state(static_cast<float>(value));
}

void UdsDiagnostics::update() {
  UdsHub *p = this->parent_;
  publish_changed(this->requests_sent_sensor_, p->requests_sent(), this->last_requests_sent_);
  publish_changed(this->responses_accepted_sensor_, p->responses_accepted(), this->last_responses_accepted_);
  publish_changed(this->timeouts_sensor_, p->timeouts(), this->last_timeouts_);
  publish_changed(this->negative_responses_sensor_, p->negative_responses(), this->last_negative_responses_);
  publish_changed(this->decode_unmatched_sensor_, p->decode_unmatched(), this->last_decode_unmatched_);
  publish_changed(this->groups_suspended_sensor_, p->groups_suspended(), this->last_groups_suspended_);
  publish_changed(this->partial_responses_sensor_, p->partial_responses(), this->last_partial_responses_);
  publish_changed(this->fields_uncovered_sensor_, p->fields_uncovered(), this->last_fields_uncovered_);
  publish_changed(this->foreign_responses_sensor_, p->foreign_responses(), this->last_foreign_responses_);
  publish_changed(this->short_responses_sensor_, p->short_responses(), this->last_short_responses_);
  publish_changed(this->last_nrc_sensor_, p->last_nrc(), this->last_last_nrc_);
}

void UdsDiagnostics::dump_config() {
  ESP_LOGCONFIG(TAG, "UDS diagnostics for '%s':", this->parent_->log_name());
  LOG_UPDATE_INTERVAL(this);
  LOG_SENSOR("  ", "Requests sent", this->requests_sent_sensor_);
  LOG_SENSOR("  ", "Responses accepted", this->responses_accepted_sensor_);
  LOG_SENSOR("  ", "Timeouts", this->timeouts_sensor_);
  LOG_SENSOR("  ", "Negative responses", this->negative_responses_sensor_);
  LOG_SENSOR("  ", "Decode unmatched", this->decode_unmatched_sensor_);
  LOG_SENSOR("  ", "Groups suspended", this->groups_suspended_sensor_);
  LOG_SENSOR("  ", "Partial responses", this->partial_responses_sensor_);
  LOG_SENSOR("  ", "Fields uncovered", this->fields_uncovered_sensor_);
  LOG_SENSOR("  ", "Foreign responses", this->foreign_responses_sensor_);
  LOG_SENSOR("  ", "Short responses", this->short_responses_sensor_);
  LOG_SENSOR("  ", "Last NRC", this->last_nrc_sensor_);
}
#endif

}  // namespace esphome::uds

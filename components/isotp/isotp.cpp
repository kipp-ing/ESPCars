#include "isotp.h"

#if defined(ESPCARS_ISOTP_LATENCY_ACTIVE) || defined(ESPT_MEMORY_GAUGE)
#include "esphome/components/loop_metrics/loop_metrics.h"
#endif

#include <cinttypes>

#ifdef USE_ISOTP_PSRAM
#include <esp_heap_caps.h>
#include <esp_memory_utils.h>
#endif

#include "esphome/core/application.h"
#include "esphome/core/hal.h"
#include "esphome/core/log.h"
#include "esphome/core/wake.h"

namespace esphome::isotp {

ESPHOME_LOG_TAG(TAG, "isotp");

#ifdef ESPCARS_ISOTP_LATENCY_ACTIVE
// Endpoint names are selected by the esp_timing configuration. All calls are loop-only.
static constexpr uint8_t BLOCK_LATENCY_ENDPOINT = 2;    // RX itp_fc / TX itp_cf
static constexpr uint8_t MESSAGE_LATENCY_ENDPOINT = 3;  // RX itp_msg / TX itp_xfer
#endif

static const char *error_to_string(IsoTpError error) {
  switch (error) {
    case IsoTpError::NONE:
      return "none";
    case IsoTpError::TIMEOUT_FC:
      return "flow control timeout (N_Bs)";
    case IsoTpError::TIMEOUT_CF:
      return "consecutive frame timeout (N_Cr)";
    case IsoTpError::WRONG_SEQUENCE:
      return "wrong sequence number";
    case IsoTpError::OVERFLOW_LOCAL:
      return "message larger than our buffer";
    case IsoTpError::OVERFLOW_REMOTE:
      return "peer reported overflow";
    case IsoTpError::TX_STALLED:
      return "transmit stalled";
    case IsoTpError::PORT_DOWN:
      return "CAN port down";
    case IsoTpError::RX_SUPERSEDED:
      return "reassembly interrupted by a new message";
    case IsoTpError::ABORTED:
      return "aborted";
  }
  return "unknown";
}

#ifdef USE_ISOTP_PSRAM
void IsoTpProtocol::PsramDeleter::operator()(uint8_t *buffer) const { heap_caps_free(buffer); }
#endif

void IsoTpProtocol::setup() {
#ifdef ESPT_MEMORY_GAUGE
  loop_metrics::memory_mark("itp_setup_begin");
#endif
#ifdef ESPCARS_ISOTP_LATENCY_ACTIVE
  static uint32_t next_instance = 0;
  this->latency_key_ = next_instance++ << 16;
#endif
  // One allocation each, here and never again, so a long diagnostic session cannot fragment the heap.
  this->cfg_.cf_wire_us = frame_wire_us(this->extended_, 8, this->port_->bit_rate());  // a full CF (ITP-TX-6)
#ifdef USE_ISOTP_PSRAM
  const auto allocate = [size = this->cfg_.max_message_size]() {
    return PsramBuffer{static_cast<uint8_t *>(heap_caps_calloc(size, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT))};
  };
  const bool needs_delivery = !this->message_callback_.empty();
  auto tx = allocate();
  auto rx = allocate();
  auto delivery = needs_delivery ? allocate() : PsramBuffer{};
  if (!tx || !rx || (needs_delivery && !delivery)) {
    ESP_LOGE(TAG, "%s: PSRAM allocation failed for the transport buffers", this->log_name_);
    this->mark_failed(LOG_STR("ISO-TP PSRAM allocation failed"));
    return;
  }
  this->tx_buffer_ = std::move(tx);
  this->rx_buffer_ = std::move(rx);
  this->delivery_buffer_ = std::move(delivery);
#else
  this->tx_buffer_ = std::make_unique<uint8_t[]>(this->cfg_.max_message_size);
  this->rx_buffer_ = std::make_unique<uint8_t[]>(this->cfg_.max_message_size);
  if (!this->message_callback_.empty())
    this->delivery_buffer_ = std::make_unique<uint8_t[]>(this->cfg_.max_message_size);
#endif
  this->tx_.init(this->tx_buffer_.get(), this->cfg_.max_message_size);
  this->rx_.init(this->rx_buffer_.get(), this->cfg_.max_message_size);
  this->port_->add_health_listener(this);
  const esp_timer_create_args_t timer_args{
      .callback = [](void *) { wake_loop_threadsafe(); },
      .arg = nullptr,
      .dispatch_method = ESP_TIMER_TASK,
      .name = "isotp_stmin",
      .skip_unhandled_events = false,
  };
  if (esp_timer_create(&timer_args, &this->pacing_timer_) != ESP_OK) {
    this->pacing_timer_ = nullptr;
    ESP_LOGW(TAG, "%s: could not create STmin wake timer; using normal loop polling", this->log_name_);
  }
#ifdef ESPT_MEMORY_GAUGE
  loop_metrics::memory_mark("itp_buffers_ready");
#endif
}

void IsoTpProtocol::on_frame(const can_gateway::FrameView &view) {
  this->handle_frame_(view);
  if (this->has_work_())
    this->wake_();
}

void IsoTpProtocol::on_port_health_edge() {
  this->wake_();
  if (this->edge_listener_ != nullptr)
    this->edge_listener_->on_port_health_edge();
}

bool IsoTpProtocol::has_work_() const {
  // The last term: a port edge this instance has not seen, or one it saw that the gateway has not
  // reported yet (the switch is any-task) and therefore would not wake it for.
  return this->tx_.is_busy() || this->rx_.is_busy() || this->has_pending_fc_ || this->delivery_size_ != 0 ||
         this->error_count_ != 0 || this->pending_refusals_ != 0 ||
         this->health_watch_.is_up() != this->port_->reported_up();
}

void IsoTpProtocol::handle_frame_(const can_gateway::FrameView &view) {
#ifdef USE_ISOTP_PSRAM
  if (!this->tx_buffer_)
    return;
#endif
  // An RTR carries no payload, whatever its DLC (ITP-RX-9); ring frames cannot restart work during an outage.
  const auto state = this->port_->tx_state();
  if (view.rtr || (state != can_gateway::PortHealth::UP && state != can_gateway::PortHealth::TX_OFF))
    return;
  // view.data dies the moment this returns, so every path below either consumes the bytes now or
  // copies them into our own buffer. Nothing retains the pointer.
  const PciInfo info = decode_pci(this->cfg_, view.data, view.dlc);
  // Transmit switched off: reception continues, but only a Single Frame completes without our
  // flow control. First, Consecutive and Flow Control frames would start or feed TX work.
  if (state == can_gateway::PortHealth::TX_OFF && info.type != PciType::PCI_TYPE_SINGLE)
    return;

  if (info.type == PciType::PCI_TYPE_FLOW_CONTROL) {
    // Belongs to the send machine. Its failure (peer overflow or too many WAITs) is parked and
    // reported from the next loop(), which is why on_flow_control() returns nothing.
    const bool accepted_cts = this->tx_.waiting_for_flow_control() && info.status == FlowStatus::FLOW_STATUS_CONTINUE;
    this->tx_.on_flow_control(info, millis());
    if (accepted_cts) {
#if defined(ESPCARS_ISOTP_LATENCY_ACTIVE) && defined(ESPCARS_ISOTP_LATENCY_TX)
      this->latency_first_block_frame_ = true;
      loop_metrics::latency_start(BLOCK_LATENCY_ENDPOINT, this->latency_key_);
#endif
      wake_loop_threadsafe();
    }
    return;
  }

  // Accepted SF/FF replaces the old receive transfer, including its refused FC.
  if (info.type == PciType::PCI_TYPE_SINGLE || info.type == PciType::PCI_TYPE_FIRST) {
    this->has_pending_fc_ = false;
#if defined(ESPCARS_ISOTP_LATENCY_ACTIVE) && defined(ESPCARS_ISOTP_LATENCY_RX)
    this->latency_first_block_frame_ = false;
#endif
    if (this->rx_.abort(IsoTpError::RX_SUPERSEDED))
      this->report_error_(IsoTpError::RX_SUPERSEDED, true);
  }

  Frame out{};
  const RxAction action = this->rx_.on_frame(this->cfg_, view.data, info, millis(), &out);
  switch (action) {
    case RxAction::RX_ACTION_SEND_FLOW_CONTROL_FAILED:
    case RxAction::RX_ACTION_SEND_FLOW_CONTROL:
      // Sent inline rather than deferred to the next loop tick: a deferred flow control frame
      // adds a whole loop period to every block, which on a long response is the difference
      // between a brisk transfer and a visibly slow one. inject() is loop context and short, and
      // the drain we are inside is already loop context, so this is legal.
      this->has_pending_fc_ = false;
#if defined(ESPCARS_ISOTP_LATENCY_ACTIVE) && defined(ESPCARS_ISOTP_LATENCY_RX)
      this->latency_first_block_frame_ =
          info.type == PciType::PCI_TYPE_FIRST && action == RxAction::RX_ACTION_SEND_FLOW_CONTROL;
      if (this->latency_first_block_frame_) {
        this->advance_latency_key_();
        loop_metrics::latency_start(BLOCK_LATENCY_ENDPOINT, this->latency_key_);
      }
#endif
      if (!this->inject_frame_(out)) {
        this->pending_fc_ = out;
        this->has_pending_fc_ = true;
        this->pending_fc_started_ = millis();
#if defined(ESPCARS_ISOTP_LATENCY_ACTIVE) && defined(ESPCARS_ISOTP_LATENCY_RX)
      } else {
        if (this->latency_first_block_frame_) {
          loop_metrics::latency_end(BLOCK_LATENCY_ENDPOINT, this->latency_key_);
          this->latency_first_block_frame_ = false;
        }
#endif
      }
      if (action == RxAction::RX_ACTION_SEND_FLOW_CONTROL_FAILED)
        this->report_error_(this->rx_.error(), true);
      break;
    case RxAction::RX_ACTION_MESSAGE_COMPLETE:
      this->has_pending_fc_ = false;
#if defined(ESPCARS_ISOTP_LATENCY_ACTIVE) && defined(ESPCARS_ISOTP_LATENCY_RX)
      this->latency_first_block_frame_ = false;
      if (info.type == PciType::PCI_TYPE_SINGLE)
        this->advance_latency_key_();
      loop_metrics::latency_start(MESSAGE_LATENCY_ENDPOINT, this->latency_key_);
#endif
      this->deliver_message_();
      break;
    case RxAction::RX_ACTION_FAILED:
#if defined(ESPCARS_ISOTP_LATENCY_ACTIVE) && defined(ESPCARS_ISOTP_LATENCY_RX)
      this->latency_first_block_frame_ = false;
#endif
      this->has_pending_fc_ = false;
      this->report_error_(this->rx_.error(), true);
      break;
    case RxAction::RX_ACTION_NOTHING:
      break;
  }
}

void IsoTpProtocol::loop() {
#ifdef USE_ISOTP_PSRAM
  // A failed instance stays failed: disable_loop() would replace that state.
  if (!this->tx_buffer_)
    return;
#endif
  this->process_();
  // Evaluated after every callback, so a send() made from one of them keeps the loop running.
  if (!this->has_work_())
    this->disable_loop();
}

void IsoTpProtocol::process_() {
  // Snapshot before any callbacks: re-entrant refusals belong to the next pass.
  const uint32_t refusals = this->pending_refusals_;
  this->pending_refusals_ = 0;
  while (this->delivery_size_ != 0 || this->error_count_ != 0)
    this->dispatch_next_(false);
  const auto health = this->port_->tx_state();
  const auto edge = this->health_watch_.update(health);
  if (edge == can_gateway::HealthWatch::WENT_DOWN) {
    ESP_LOGW(TAG, "%s: CAN port %s", this->log_name_, can_gateway::port_health_str(health));
    this->has_pending_fc_ = false;
#ifdef ESPCARS_ISOTP_LATENCY_ACTIVE
    this->latency_first_block_frame_ = false;
#endif
    this->stop_pacing_timer_();
    // Park both machines before callbacks, which may re-enter send().
    const bool tx_aborted = this->tx_.abort(IsoTpError::PORT_DOWN);
    const bool rx_aborted = this->rx_.abort(IsoTpError::PORT_DOWN);
    if (tx_aborted)
      this->report_error_(IsoTpError::PORT_DOWN);
    if (rx_aborted)
      this->report_error_(IsoTpError::PORT_DOWN);
  } else if (edge == can_gateway::HealthWatch::CAME_UP) {
    ESP_LOGI(TAG, "%s: CAN port recovered", this->log_name_);
  }
  for (uint32_t i = 0; i < refusals; i++) {
    if (this->consumer_ != nullptr)
      this->consumer_->on_error(IsoTpError::PORT_DOWN);
    this->error_callback_.call(IsoTpError::PORT_DOWN);
  }
  if (health != can_gateway::PortHealth::UP)
    return;
  const uint32_t now = App.get_loop_component_start_time();

  // Expire the transfer before retrying permission to send any more of it.
  if (this->rx_.poll(this->cfg_, now) == RxAction::RX_ACTION_FAILED) {
#if defined(ESPCARS_ISOTP_LATENCY_ACTIVE) && defined(ESPCARS_ISOTP_LATENCY_RX)
    this->latency_first_block_frame_ = false;
#endif
    this->has_pending_fc_ = false;
    this->report_error_(this->rx_.error());
  } else if (this->has_pending_fc_) {
    // Overflow notifications have no live receive state to time them out. Bound those
    // retries too, without reporting the already-delivered overflow error a second time.
    // After a timeout callback, wait until the next loop: it may have started a new
    // transfer whose timestamp is later than this iteration's time snapshot.
    if (elapsed_ms(now, this->pending_fc_started_) >= this->cfg_.n_cr_timeout_ms) {
      this->has_pending_fc_ = false;
#if defined(ESPCARS_ISOTP_LATENCY_ACTIVE) && defined(ESPCARS_ISOTP_LATENCY_RX)
      this->latency_first_block_frame_ = false;
#endif
      ESP_LOGW(TAG, "%s: dropping expired flow control", this->log_name_);
    } else if (this->inject_frame_(this->pending_fc_)) {
#if defined(ESPCARS_ISOTP_LATENCY_ACTIVE) && defined(ESPCARS_ISOTP_LATENCY_RX)
      if (this->latency_first_block_frame_) {
        loop_metrics::latency_end(BLOCK_LATENCY_ENDPOINT, this->latency_key_);
        this->latency_first_block_frame_ = false;
      }
#endif
      this->has_pending_fc_ = false;
    }
  }

  // Completion consumes no frame budget. Only DONE may be polled after frame 8:
  // polling a send state would arm a stall timer before the frame was offered.
  for (uint8_t i = 0; i < TX_FRAMES_PER_LOOP || this->tx_.is_complete(); i++) {
    Frame frame{};
    const uint32_t now_us = micros();
    const TxAction action = this->tx_.poll(this->cfg_, now, now_us, &frame);
    if (action != TxAction::TX_ACTION_NOTHING)
      this->stop_pacing_timer_();
    if (action == TxAction::TX_ACTION_SEND_FRAME) {
      // A refused frame is backpressure, not an error: without confirm_sent() the machine
      // re-offers the identical frame next time, sequence number and all.
      if (!this->inject_frame_(frame))
        break;
#if defined(ESPCARS_ISOTP_LATENCY_ACTIVE) && defined(ESPCARS_ISOTP_LATENCY_TX)
      if (this->latency_first_block_frame_) {
        loop_metrics::latency_end(BLOCK_LATENCY_ENDPOINT, this->latency_key_);
        this->latency_first_block_frame_ = false;
      }
#endif
      const uint32_t accepted_us = micros();
      this->tx_.confirm_sent(this->cfg_, now, accepted_us);  // STmin runs from after the accept (ITP-TX-6)
      if (i + 1 == TX_FRAMES_PER_LOOP && this->tx_.cf_due(this->cfg_, accepted_us))
        wake_loop_threadsafe();
      continue;
    }
    if (action == TxAction::TX_ACTION_NOTHING) {
      const uint32_t remaining_us = this->tx_.pacing_remaining_us(this->cfg_, now_us);
      if (remaining_us != 0 && this->pacing_timer_ != nullptr && !this->pacing_wake_scheduled_) {
        this->pacing_wake_scheduled_ = esp_timer_start_once(this->pacing_timer_, remaining_us) == ESP_OK;
        if (!this->pacing_wake_scheduled_ && !this->pacing_arm_warned_) {
          this->pacing_arm_warned_ = true;
          ESP_LOGW(TAG, "%s: could not arm STmin wake timer; using normal loop polling", this->log_name_);
        }
      }
    } else if (action == TxAction::TX_ACTION_COMPLETE) {
#if defined(ESPCARS_ISOTP_LATENCY_ACTIVE) && defined(ESPCARS_ISOTP_LATENCY_TX)
      loop_metrics::latency_end(MESSAGE_LATENCY_ENDPOINT, this->latency_key_);
#endif
      this->messages_sent_++;
      if (this->consumer_ != nullptr)
        this->consumer_->on_sent();
    } else if (action == TxAction::TX_ACTION_FAILED) {
      this->report_error_(this->tx_.error(), false, this->tx_.wait_limit_exceeded());
    }
    break;  // TX_ACTION_NOTHING, TX_ACTION_COMPLETE and TX_ACTION_FAILED all end this loop's transmit work.
  }
}

void IsoTpProtocol::stop_pacing_timer_() {
  if (this->pacing_wake_scheduled_) {
    // An expired one-shot returns ESP_ERR_INVALID_STATE. Its callback can only request a wake.
    esp_timer_stop(this->pacing_timer_);
    this->pacing_wake_scheduled_ = false;
  }
}

bool IsoTpProtocol::send(const uint8_t *data, size_t size) {
#ifdef USE_ISOTP_PSRAM
  if (!this->tx_buffer_) {
    this->sends_refused_++;
    // Once: nothing changes until reboot, and a cyclic sender must not flood the log.
    if (!this->alloc_refusal_warned_) {
      this->alloc_refusal_warned_ = true;
      ESP_LOGW(TAG, "%s: send refused: PSRAM buffers not allocated; no transmission", this->log_name_);
    }
    return false;
  }
#endif
  const auto state = this->port_->tx_state();
  const bool listen_only = this->port_->is_listen_only();
  if (state != can_gateway::PortHealth::UP || listen_only) {
    if (listen_only && !this->listen_only_warned_) {
      this->listen_only_warned_ = true;
      ESP_LOGW(TAG, "%s: send refused: CAN port listen-only; no transmission", this->log_name_);
    } else {
      ESP_LOGD(TAG, "%s: send refused: CAN port %s; no transmission", this->log_name_,
               listen_only ? LOG_STR_LITERAL("listen-only") : can_gateway::port_health_str(state));
    }
    this->sends_refused_++;
    this->pending_refusals_++;
    this->wake_();
    return false;
  }
  if (data == nullptr || size == 0 || size > this->cfg_.max_message_size) {
    this->sends_refused_++;
    ESP_LOGW(TAG, "%s: send rejected: message must contain 1-%u bytes (max_message_size)", this->log_name_,
             this->cfg_.max_message_size);
    return false;
  }
  if (!this->tx_.begin(data, static_cast<uint16_t>(size), millis())) {
    this->sends_refused_++;
    ESP_LOGW(TAG, "%s: send rejected: %s", this->log_name_,
             this->tx_.is_busy() ? LOG_STR_LITERAL("a transfer is already in flight")
                                 : LOG_STR_LITERAL("message exceeds max_message_size"));
    return false;
  }
#if defined(ESPCARS_ISOTP_LATENCY_ACTIVE) && defined(ESPCARS_ISOTP_LATENCY_TX)
  this->latency_first_block_frame_ = false;
  this->advance_latency_key_();
  loop_metrics::latency_start(MESSAGE_LATENCY_ENDPOINT, this->latency_key_);
#endif
  this->wake_();
  wake_loop_threadsafe();
  return true;
}

bool IsoTpProtocol::inject_frame_(const Frame &frame) {
  return this->port_->tx_ready() && this->port_->inject(this->tx_id_, this->extended_, false, frame.data, frame.dlc);
}

void IsoTpProtocol::deliver_message_() {
  this->messages_received_++;
  const MessageView msg{this->rx_.data(), this->rx_.size()};
  ESP_LOGV(TAG, "%s: received %u bytes", this->log_name_, msg.size);
#if defined(ESPCARS_ISOTP_LATENCY_ACTIVE) && defined(ESPCARS_ISOTP_LATENCY_RX)
  if (!this->delivery_buffer_)
    loop_metrics::latency_end(MESSAGE_LATENCY_ENDPOINT, this->latency_key_);
#endif
  if (this->consumer_ != nullptr)
    this->consumer_->on_message(msg);
  if (!this->delivery_buffer_) {
    // Preserve direct delivery for C++ hooks registered after setup without a parked buffer.
    if (!this->message_callback_.empty()) {
      if (!this->late_message_hook_warned_) {
        this->late_message_hook_warned_ = true;
        ESP_LOGW(TAG, "%s: on_message registered after setup without a delivery buffer; delivering inline",
                 this->log_name_);
      }
      while (this->error_count_ != 0)
        this->dispatch_next_(false);
      this->message_callback_.call(msg);
    }
    return;
  }
  while (this->delivery_size_ != 0)
    this->dispatch_next_(true);
  this->errors_before_message_ = this->error_count_;
  this->rx_buffer_.swap(this->delivery_buffer_);
  this->rx_.init(this->rx_buffer_.get(), this->cfg_.max_message_size);
  this->delivery_size_ = msg.size;
#if defined(ESPCARS_ISOTP_LATENCY_ACTIVE) && defined(ESPCARS_ISOTP_LATENCY_RX)
  this->delivery_latency_key_ = this->latency_key_;
#endif
  wake_loop_threadsafe();
}

void IsoTpProtocol::dispatch_next_(bool inline_fallback) {
  if (this->delivery_size_ != 0 && this->errors_before_message_ == 0) {
    if (inline_fallback && ++this->deliveries_inline_ == 1) {
      ESP_LOGD(TAG, "%s: first inline on_message delivery (YAML delivery storage full)", this->log_name_);
    }
    this->dispatch_message_();
    return;
  }
  if (inline_fallback && ++this->errors_inline_ == 1) {
    ESP_LOGD(TAG, "%s: first inline on_error delivery (YAML delivery storage full)", this->log_name_);
  }
  this->dispatch_error_();
}

void IsoTpProtocol::dispatch_message_() {
  const MessageView msg{this->delivery_buffer_.get(), this->delivery_size_};
  this->delivery_size_ = 0;
#if defined(ESPCARS_ISOTP_LATENCY_ACTIVE) && defined(ESPCARS_ISOTP_LATENCY_RX)
  loop_metrics::latency_end(MESSAGE_LATENCY_ENDPOINT, this->delivery_latency_key_);
#endif
  this->message_callback_.call(msg);
}

void IsoTpProtocol::report_error_(IsoTpError error, bool from_drain, bool wait_limit_exceeded) {
  this->transfers_failed_++;
  // Both can repeat for benign reasons (an outage, a peer repeating its FF or two responders), so DEBUG.
  if (error == IsoTpError::PORT_DOWN || error == IsoTpError::RX_SUPERSEDED) {
    ESP_LOGD(TAG, "%s: transfer failed: %s", this->log_name_, error_to_string(error));
  } else if (wait_limit_exceeded) {
    ESP_LOGW(TAG, "%s: transfer failed: WAIT limit (%u) exceeded", this->log_name_, this->tx_.max_wait_frames());
  } else {
    ESP_LOGW(TAG, "%s: transfer failed: %s", this->log_name_, error_to_string(error));
  }
  if (this->consumer_ != nullptr)
    this->consumer_->on_error(error);
  if (!from_drain) {
    this->error_callback_.call(error);
    return;
  }
  if (this->error_callback_.empty())
    return;
  while (this->error_count_ == this->pending_errors_.size())
    this->dispatch_next_(true);
  const auto tail = (this->error_head_ + this->error_count_) % this->pending_errors_.size();
  this->pending_errors_[tail] = error;
  this->error_count_++;
  wake_loop_threadsafe();
}

void IsoTpProtocol::dispatch_error_() {
  const auto error = this->pending_errors_[this->error_head_];
  this->error_head_ = (this->error_head_ + 1) % this->pending_errors_.size();
  this->error_count_--;
  if (this->errors_before_message_ != 0)
    this->errors_before_message_--;
  this->error_callback_.call(error);
}

void IsoTpProtocol::dump_config() {
  ESP_LOGCONFIG(TAG, "ISO-TP '%s': request 0x%03" PRIX32 ", response 0x%03" PRIX32 " (%s)", this->log_name_,
                this->tx_id_, this->rx_id_, this->extended_ ? LOG_STR_LITERAL("29-bit") : LOG_STR_LITERAL("11-bit"));
#ifdef USE_ISOTP_PSRAM
  if (!this->tx_buffer_) {
    ESP_LOGCONFIG(TAG, "  Transport buffers: unavailable (PSRAM allocation failed)");
  } else {
    ESP_LOGCONFIG(TAG, "  Transport buffers: %s (%u B)",
                  esp_ptr_external_ram(this->tx_buffer_.get()) ? LOG_STR_LITERAL("PSRAM") : LOG_STR_LITERAL("internal"),
                  this->cfg_.max_message_size * (this->delivery_buffer_ ? 3U : 2U));
  }
#else
  ESP_LOGCONFIG(TAG, "  Transport buffers: internal (%u B)",
                this->cfg_.max_message_size * (this->delivery_buffer_ ? 3U : 2U));
#endif
  if (this->cfg_.address_extension_len != 0) {
    ESP_LOGCONFIG(TAG, "  Extended addressing, target 0x%02X", this->cfg_.target_address);
  }
  ESP_LOGCONFIG(
      TAG, "  Max message size: %u bytes, block size granted: %u, STmin requested: %" PRIu32 " us (raw 0x%02X)",
      this->cfg_.max_message_size, this->cfg_.block_size, st_min_to_us(this->cfg_.st_min_raw), this->cfg_.st_min_raw);
  if (this->cfg_.padding_enabled) {
    ESP_LOGCONFIG(TAG, "  Padding: 0x%02X", this->cfg_.padding_byte);
  } else {
    ESP_LOGCONFIG(TAG, "  Padding: disabled");
  }
  ESP_LOGCONFIG(TAG, "  Max consecutive peer WAIT frames: %u", this->tx_.max_wait_frames());
  ESP_LOGCONFIG(TAG, "  Timeouts: N_Bs %" PRIu32 " ms, N_Cr %" PRIu32 " ms, tx stall %" PRIu32 " ms",
                this->cfg_.n_bs_timeout_ms, this->cfg_.n_cr_timeout_ms, this->cfg_.tx_stall_timeout_ms);
}

#ifdef USE_SENSOR
void IsoTpDiagnostics::publish_changed(sensor::Sensor *s, uint32_t value, uint32_t &last) {
  if (s == nullptr || value == last)
    return;
  last = value;
  s->publish_state(static_cast<float>(value));
}

void IsoTpDiagnostics::update() {
  IsoTpProtocol *p = this->parent_;
  publish_changed(this->messages_sent_sensor_, p->messages_sent(), this->last_messages_sent_);
  publish_changed(this->messages_received_sensor_, p->messages_received(), this->last_messages_received_);
  publish_changed(this->transfers_failed_sensor_, p->transfers_failed(), this->last_transfers_failed_);
  publish_changed(this->sends_refused_sensor_, p->sends_refused(), this->last_sends_refused_);
  publish_changed(this->deliveries_inline_sensor_, p->deliveries_inline(), this->last_deliveries_inline_);
  publish_changed(this->errors_inline_sensor_, p->errors_inline(), this->last_errors_inline_);
  publish_changed(this->frames_ignored_sensor_, p->frames_ignored(), this->last_frames_ignored_);
}

void IsoTpDiagnostics::dump_config() {
  ESP_LOGCONFIG(TAG, "ISO-TP diagnostics for '%s':", this->parent_->log_name());
  LOG_UPDATE_INTERVAL(this);
  LOG_SENSOR("  ", "Messages sent", this->messages_sent_sensor_);
  LOG_SENSOR("  ", "Messages received", this->messages_received_sensor_);
  LOG_SENSOR("  ", "Transfers failed", this->transfers_failed_sensor_);
  LOG_SENSOR("  ", "Sends refused", this->sends_refused_sensor_);
  LOG_SENSOR("  ", "Inline message deliveries", this->deliveries_inline_sensor_);
  LOG_SENSOR("  ", "Inline error deliveries", this->errors_inline_sensor_);
  LOG_SENSOR("  ", "Frames ignored", this->frames_ignored_sensor_);
}
#endif

}  // namespace esphome::isotp

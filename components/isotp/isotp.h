#pragma once

#include "esphome/core/automation.h"
#include "esphome/core/component.h"
#include "esphome/core/helpers.h"
#include "esphome/components/can_gateway/can_gateway.h"
#include "esphome/core/defines.h"
#ifdef USE_SENSOR
#include "esphome/components/sensor/sensor.h"
#endif

#include "esp_timer.h"
#include "isotp_core.h"

#include <array>
#include <functional>
#include <memory>
#include <utility>
#include <vector>

namespace esphome::isotp {

#if defined(ESPT_LATENCY) && defined(ESPCARS_ISOTP_LATENCY_RX) && defined(ESPCARS_ISOTP_LATENCY_TX)
#error "Select just one ISO-TP latency pair"
#endif
#if defined(ESPT_LATENCY) && (defined(ESPCARS_ISOTP_LATENCY_RX) || defined(ESPCARS_ISOTP_LATENCY_TX))
#define ESPCARS_ISOTP_LATENCY_ACTIVE
#endif

/// Non-owning view of one reassembled message.
///
/// Small and trivially copyable on purpose: it is passed by value into YAML automation lambdas,
/// where a std::vector would cost a heap allocation per message. It must stay this small: at
/// 8 bytes on the 32-bit targets it fits any std::function small-buffer optimisation.
struct MessageView {
  const uint8_t *data;
  uint16_t size;
};

/// Base for a C++ consumer of complete messages, typically the diagnostic layer above.
///
/// Deliberately a virtual base rather than a templatized callback, mirroring can_gateway's
/// CanGatewayFrameConsumer: registration must not be able to express an allocating callable, so
/// the no-allocation rule stays a property of the type system rather than a convention.
class IsoTpConsumer {
 public:
  virtual ~IsoTpConsumer() = default;
  /// Called in loop context with a view valid ONLY for this call (see the lifetime rule below).
  virtual void on_message(const MessageView &msg) = 0;
  virtual void on_error(IsoTpError error) {}
  /// Called once in loop context after the final request frame is accepted by the CAN layer.
  /// ISO-TP owns segmentation/backpressure timing; diagnostic P2 starts here.
  virtual void on_sent() {}
};

/// One ISO-TP address pair on one can_gateway port.
///
/// Protocol state stays in loop context. Frames arrive through the observation drain and go out
/// through GatewayPort::inject(). The ESP Timer task only requests a main-loop wake.
///
/// **Lifetime rule (normative).** The MessageView handed to a consumer or an automation points
/// into this instance's reassembly buffer and is valid only for the duration of that call. The
/// next transfer overwrites it. Copy out inside the callback if the bytes are needed later.
class IsoTpProtocol : public Component,
                      public can_gateway::CanGatewayFrameConsumer,
                      public can_gateway::PortHealthListener {
 public:
  /// Port and identifiers are required and never change, so they are constructor parameters
  /// rather than setters (project convention: no partially-initialised object).
  IsoTpProtocol(can_gateway::GatewayPort *port, uint32_t tx_id, uint32_t rx_id, bool extended)
      : port_(port), tx_id_(tx_id), rx_id_(rx_id), extended_(extended) {}

  void setup() override;
  void loop() override;
  void dump_config() override;

  /// can_gateway subscriber entry point. Loop context, inside the bounded ring drain.
  void on_frame(const can_gateway::FrameView &view) override;

  /// can_gateway loop: the port went up or not-up. Wakes this instance and the layer above.
  void on_port_health_edge() override;

  // -- configuration, all set by codegen before setup() ------------------------------------
  void set_max_message_size(uint16_t size) { this->cfg_.max_message_size = size; }
  void set_block_size(uint8_t block_size) { this->cfg_.block_size = block_size; }
  void set_st_min_raw(uint8_t st_min_raw) { this->cfg_.st_min_raw = st_min_raw; }
  void set_padding(uint8_t byte) {
    this->cfg_.padding_enabled = true;
    this->cfg_.padding_byte = byte;
  }
  void set_address_extension(uint8_t target_address) {
    this->cfg_.address_extension_len = 1;
    this->cfg_.target_address = target_address;
  }
  void set_receive_address(uint8_t address) { this->cfg_.receive_address = address; }
  void set_max_wait_frames(uint8_t count) { this->tx_.set_max_wait_frames(count); }
  void set_n_bs_timeout(uint32_t ms) { this->cfg_.n_bs_timeout_ms = ms; }
  void set_n_cr_timeout(uint32_t ms) { this->cfg_.n_cr_timeout_ms = ms; }
  void set_tx_stall_timeout(uint32_t ms) { this->cfg_.tx_stall_timeout_ms = ms; }
  /// The instance's YAML id, so every line this instance logs names which instance said it.
  void set_log_name(const char *name) { this->log_name_ = name; }

  // -- C++ API for the layer above ---------------------------------------------------------
  void set_consumer(IsoTpConsumer *consumer) { this->consumer_ = consumer; }
  /// The layer above, which sleeps too and so needs the port edges forwarded.
  void set_port_edge_listener(can_gateway::PortHealthListener *listener) { this->edge_listener_ = listener; }
  /// The up/not-up state of port_health() that the gateway last reported.
  bool reported_port_up() const {
#ifdef USE_ISOTP_PSRAM
    if (!this->tx_buffer_)
      return false;
#endif
    return this->port_->reported_up();
  }

  /// Queue a message for transmission from the main-loop task. Returns false if transport storage
  /// is unavailable, the port cannot transmit, another send is in flight, or the payload is invalid.
  /// Each false return increments sends_refused().
  bool send(const uint8_t *data, size_t size);
  uint16_t get_max_message_size() const { return this->cfg_.max_message_size; }

  /// Outage state for clients such as UDS, including the transmit switch on active ports.
  can_gateway::PortHealth port_health() const {
#ifdef USE_ISOTP_PSRAM
    if (!this->tx_buffer_)
      return can_gateway::PortHealth::NOT_RUNNING;
#endif
    return this->port_->tx_state();
  }
  /// Whether this port is configured for transmission. Check port_health() for outages.
  bool can_transmit() const { return !this->port_->is_listen_only(); }
  bool is_busy() const { return this->tx_.is_busy(); }
  /// Loop task only. True once the port accepts the first frame of the last queued send.
  bool tx_started() const { return this->tx_.started(); }

  /// True while a multi-frame message is mid-reassembly on our rx_id. The layer above needs
  /// this to time P2 correctly: P2 bounds the START of a response (ISO 14229), and a long
  /// answer paced at STmin legitimately runs far past it. A client must not expire its P2
  /// deadline while this is true, or it kills every response longer than one flow-control
  /// block. A stalled transfer cannot hide behind this: N_Cr bounds every inter-frame gap and
  /// reports on_error.
  bool receiving() const { return this->rx_.is_busy(); }

  // -- YAML automation hooks ---------------------------------------------------------------
  // Register before setup(), which reserves RX storage for the message callbacks.
  // Templatized so both std::function and pointer-sized forwarder structs bind without forcing
  // a heap allocation.
  template<typename F> void add_on_message_callback(F &&callback) {
    this->message_callback_.add(std::forward<F>(callback));
  }
  template<typename F> void add_on_error_callback(F &&callback) {
    this->error_callback_.add(std::forward<F>(callback));
  }

  // -- diagnostics -------------------------------------------------------------------------
  uint32_t messages_sent() const { return this->messages_sent_; }
  uint32_t messages_received() const { return this->messages_received_; }
  uint32_t transfers_failed() const { return this->transfers_failed_; }
  uint32_t sends_refused() const { return this->sends_refused_; }
  uint32_t deliveries_inline() const { return this->deliveries_inline_; }
  uint32_t errors_inline() const { return this->errors_inline_; }
  uint32_t frames_ignored() const { return this->rx_.ignored(); }
  /// So a diagnostics block can name the instance it reports on, for the same reason the
  /// instance names itself.
  const char *log_name() const { return this->log_name_; }

 protected:
  /// At most this many frames leave per loop iteration, bounding the work one instance can do
  /// (N3). Any STmin longer than one offer stops us sooner; in practice this bites at STmin 0.
  static constexpr uint8_t TX_FRAMES_PER_LOOP = 8;

  /// loop() has something to do. While false the loop is disabled.
  bool has_work_() const;
  /// Every path that creates work outside loop() ends here. Loop task only.
  void wake_() { this->enable_loop(); }
  void process_();
  void handle_frame_(const can_gateway::FrameView &view);
  bool inject_frame_(const Frame &frame);
  void stop_pacing_timer_();
  void deliver_message_();
  void dispatch_next_(bool inline_fallback);
  void dispatch_message_();
  void report_error_(IsoTpError error, bool from_drain = false, bool wait_limit_exceeded = false);
  void dispatch_error_();

  can_gateway::GatewayPort *port_;
  uint32_t tx_id_;
  uint32_t rx_id_;
  bool extended_;
  can_gateway::HealthWatch health_watch_;
  uint32_t pending_refusals_{0};

  /// Defaults to the component name so an instance whose codegen predates set_log_name() still
  /// logs something sensible rather than an empty prefix.
  const char *log_name_{"isotp"};

  IsoTpConfig cfg_;
  TxTransfer tx_;
  RxTransfer rx_;

  esp_timer_handle_t pacing_timer_{nullptr};  ///< setup-owned, firmware lifetime

#ifdef USE_ISOTP_PSRAM
  struct PsramDeleter {
    void operator()(uint8_t *buffer) const;
  };
  using PsramBuffer = std::unique_ptr<uint8_t[], PsramDeleter>;
  PsramBuffer tx_buffer_;
  PsramBuffer rx_buffer_;
  PsramBuffer delivery_buffer_;
#else
  std::unique_ptr<uint8_t[]> tx_buffer_;
  std::unique_ptr<uint8_t[]> rx_buffer_;
  std::unique_ptr<uint8_t[]> delivery_buffer_;
#endif
  uint16_t delivery_size_{0};  ///< Zero means the delivery buffer is free.
  std::array<IsoTpError, 4> pending_errors_{};
  uint8_t error_head_{0};
  uint8_t error_count_{0};
  uint8_t errors_before_message_{0};  ///< FIFO entries older than the parked message.
  bool late_message_hook_warned_{false};
  bool listen_only_warned_{false};
#ifdef USE_ISOTP_PSRAM
  bool alloc_refusal_warned_{false};
#endif
  bool pacing_wake_scheduled_{false};  ///< loop-only, one arm per CF hold
  bool pacing_arm_warned_{false};
#ifdef ESPCARS_ISOTP_LATENCY_ACTIVE
  bool latency_first_block_frame_{false};  // RX: initial FC pending; TX: first CF after CTS pending
#endif

  IsoTpConsumer *consumer_{nullptr};
  can_gateway::PortHealthListener *edge_listener_{nullptr};
  LazyCallbackManager<void(MessageView)> message_callback_;
  LazyCallbackManager<void(IsoTpError)> error_callback_;

  /// A flow control frame the CAN layer refused. Retried from loop() rather than dropped: losing
  /// it stalls the peer until N_Cr expires, which turns a busy microsecond into a lost second.
  Frame pending_fc_{};
  bool has_pending_fc_{false};
  uint32_t pending_fc_started_{0};

  uint32_t messages_sent_{0};
  uint32_t messages_received_{0};
  uint32_t transfers_failed_{0};
  uint32_t sends_refused_{0};
  uint32_t deliveries_inline_{0};
  uint32_t errors_inline_{0};

#ifdef ESPCARS_ISOTP_LATENCY_ACTIVE
  // Upper 16 bits identify the instance (setup order); lower 16 count accepted transfers
  // modulo 65536. A TX transfer reuses its key for sequential CTS blocks.
  uint32_t latency_key_{0};
  void advance_latency_key_() {
    this->latency_key_ = (this->latency_key_ & 0xFFFF0000u) | ((this->latency_key_ + 1u) & 0xFFFFu);
  }
#ifdef ESPCARS_ISOTP_LATENCY_RX
  uint32_t delivery_latency_key_{0};
#endif
#endif
};

#ifdef USE_SENSOR
/// Optional diagnostic counters for one instance (B14).
///
/// One polling component serves every counter rather than one per sensor: the counters are read
/// together, and six PollingComponents per ECU adds up quickly once a config talks to several.
class IsoTpDiagnostics final : public PollingComponent, public Parented<IsoTpProtocol> {
 public:
  void update() override;
  void dump_config() override;

  void set_messages_sent_sensor(sensor::Sensor *s) { this->messages_sent_sensor_ = s; }
  void set_messages_received_sensor(sensor::Sensor *s) { this->messages_received_sensor_ = s; }
  void set_transfers_failed_sensor(sensor::Sensor *s) { this->transfers_failed_sensor_ = s; }
  void set_sends_refused_sensor(sensor::Sensor *s) { this->sends_refused_sensor_ = s; }
  void set_deliveries_inline_sensor(sensor::Sensor *s) { this->deliveries_inline_sensor_ = s; }
  void set_errors_inline_sensor(sensor::Sensor *s) { this->errors_inline_sensor_ = s; }
  void set_frames_ignored_sensor(sensor::Sensor *s) { this->frames_ignored_sensor_ = s; }

 protected:
  /// Publish only on change: these counters are mostly idle, and a diagnostic session should not
  /// generate API traffic in proportion to its poll rate.
  static void publish_changed(sensor::Sensor *s, uint32_t value, uint32_t &last);

  sensor::Sensor *messages_sent_sensor_{nullptr};
  sensor::Sensor *messages_received_sensor_{nullptr};
  sensor::Sensor *transfers_failed_sensor_{nullptr};
  sensor::Sensor *sends_refused_sensor_{nullptr};
  sensor::Sensor *deliveries_inline_sensor_{nullptr};
  sensor::Sensor *errors_inline_sensor_{nullptr};
  sensor::Sensor *frames_ignored_sensor_{nullptr};

  uint32_t last_messages_sent_{UINT32_MAX};
  uint32_t last_messages_received_{UINT32_MAX};
  uint32_t last_transfers_failed_{UINT32_MAX};
  uint32_t last_sends_refused_{UINT32_MAX};
  uint32_t last_deliveries_inline_{UINT32_MAX};
  uint32_t last_errors_inline_{UINT32_MAX};
  uint32_t last_frames_ignored_{UINT32_MAX};
};
#endif

/// `isotp.send` action.
///
/// Tier 1, loop context: this is the control plane, not a per-frame path, so the allocation a
/// templatable payload costs (the lambda returns a vector by value) is paid only when an
/// automation actually fires. A static payload is built once at setup and never reallocated.
template<typename... Ts> class SendAction : public Action<Ts...>, public Parented<IsoTpProtocol> {
 public:
  void set_data_template(std::function<std::vector<uint8_t>(Ts...)> func) {
    this->data_func_ = std::move(func);
    this->is_static_ = false;
  }
  void set_data_static(std::vector<uint8_t> data) {
    this->data_static_ = std::move(data);
    this->is_static_ = true;
  }

  void play(const Ts &...x) override {
    if (this->is_static_) {
      this->parent_->send(this->data_static_.data(), this->data_static_.size());
      return;
    }
    const std::vector<uint8_t> data = this->data_func_(x...);
    this->parent_->send(data.data(), data.size());
  }

 protected:
  bool is_static_{true};
  std::function<std::vector<uint8_t>(Ts...)> data_func_{};
  std::vector<uint8_t> data_static_{};
};

}  // namespace esphome::isotp

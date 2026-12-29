#pragma once

/// Freestanding ISO 15765-2 (ISO-TP) transport logic: frame codec plus the send and receive
/// state machines. Deliberately has no ESPHome, ESP-IDF or can_gateway dependency so the whole
/// protocol can be exercised on the host (see the isotp host test suite).
///
/// Role is **tester / client** only: this segments requests and reassembles responses. It never
/// emulates an ECU.
///
/// Everything here runs in **loop context**. ISO-TP deadlines (N_Bs and N_Cr around 1000 ms) are
/// two orders of magnitude above a typical ~16 ms ESPHome loop, and as the receiver we author the
/// flow control frame, so we set the pace ourselves and cannot be outrun. Nothing in this header
/// needs to be interrupt-safe or IRAM-resident.
///
/// The state machines never transmit and never allocate. They are driven by two calls:
///   - `on_frame()` when a CAN frame arrives, and
///   - `poll()` once per loop iteration,
/// each of which returns an action telling the caller what to do. Buffers are supplied by the
/// caller through `init()`, which keeps allocation in the component's `setup()` and keeps this
/// header pure.

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace esphome::isotp {

/// Classic CAN carries 8 data bytes. ISO-TP over CAN FD is out of scope.
static constexpr uint8_t FRAME_LEN = 8;

/// Largest message expressible without the ISO 15765-2:2016 escape sequence (12-bit length field).
static constexpr uint16_t MAX_CLASSIC_MESSAGE_SIZE = 4095;

/// Protocol Control Information nibble, the high nibble of the first PCI byte.
enum class PciType : uint8_t {
  PCI_TYPE_SINGLE = 0x0,
  PCI_TYPE_FIRST = 0x1,
  PCI_TYPE_CONSECUTIVE = 0x2,
  PCI_TYPE_FLOW_CONTROL = 0x3,
  PCI_TYPE_INVALID = 0xFF,
};

/// FlowStatus, the low nibble of a flow control frame's first PCI byte.
///
/// The standard calls the third value "Overflow"; the prefix avoids SDK macro collisions.
enum class FlowStatus : uint8_t {
  FLOW_STATUS_CONTINUE = 0x0,         ///< clear to send
  FLOW_STATUS_WAIT = 0x1,             ///< pause, restart the N_Bs timer
  FLOW_STATUS_BUFFER_OVERFLOW = 0x2,  ///< receiver cannot hold the declared message
};

/// Unsigned modular subtraction, so a millisecond counter wrapping at 2^32 (about 49 days) needs
/// no special case.
inline uint32_t elapsed_ms(uint32_t now, uint32_t start) { return now - start; }

enum class IsoTpError : uint8_t {
  NONE = 0,
  TIMEOUT_FC,       ///< N_Bs expired or the consecutive FC WAIT limit was exceeded
  TIMEOUT_CF,       ///< N_Cr: no next consecutive frame
  WRONG_SEQUENCE,   ///< a consecutive frame arrived out of order
  OVERFLOW_LOCAL,   ///< their message is larger than our reassembly buffer
  OVERFLOW_REMOTE,  ///< their flow control reported overflow
  TX_STALLED,       ///< the CAN layer refused our frame for too long
  ABORTED,          ///< never reported: IsoTpProtocol offers no cancel, so nothing ends a transfer this way
  PORT_DOWN,        ///< controller stopped, bus-off, transmit switch off, or send on a listen-only port
  RX_SUPERSEDED,    ///< a new single or first frame interrupted an incomplete reception
};

/// One CAN frame's payload, as produced by the codec. The caller supplies the identifier.
struct Frame {
  uint8_t data[FRAME_LEN];
  uint8_t dlc;
};

/// Everything the codec and the state machines need to know about one address pair.
/// `address_extension_len` is 1 for extended addressing (the first payload byte carries the
/// target address, costing one data byte in every frame) and 0 otherwise, which lets the offset
/// be applied once rather than branched on throughout.
struct IsoTpConfig {
  uint16_t max_message_size{256};
  uint8_t address_extension_len{0};
  uint8_t target_address{0};
  uint8_t receive_address{0};  ///< local destination byte accepted on received frames
  uint8_t block_size{8};       ///< frames per block we grant as receiver; never 0 (see below)
  uint8_t st_min_raw{0};       ///< STmin we request, in the raw ISO encoding
  uint8_t padding_byte{0xCC};
  bool padding_enabled{false};
  uint32_t n_bs_timeout_ms{1000};
  uint32_t n_cr_timeout_ms{1000};
  uint32_t tx_stall_timeout_ms{1000};
  uint32_t cf_wire_us{0};  ///< worst-case wire time of a full CF on the port (frame_wire_us); 0 = not modeled
};

/// Decoded first-PCI-byte information. Which members are meaningful depends on `type`.
struct PciInfo {
  PciType type{PciType::PCI_TYPE_INVALID};
  uint16_t length{0};                                   ///< PCI_TYPE_SINGLE, PCI_TYPE_FIRST: message length
  uint8_t sequence{0};                                  ///< PCI_TYPE_CONSECUTIVE: sequence number 0-15
  FlowStatus status{FlowStatus::FLOW_STATUS_CONTINUE};  ///< PCI_TYPE_FLOW_CONTROL
  uint8_t block_size{0};                                ///< PCI_TYPE_FLOW_CONTROL
  uint8_t st_min_raw{0};                                ///< PCI_TYPE_FLOW_CONTROL
  uint8_t payload_offset{0};                            ///< index of the first data byte within the frame
  uint8_t payload_len{0};                               ///< data bytes carried by this frame
};

// -------------------------------------------------------------------------------------------
// STmin
// -------------------------------------------------------------------------------------------

/// Convert the raw ISO STmin encoding to microseconds, the unit the sender paces CFs in (ITP-TX-6).
///
/// 0x00-0x7F are milliseconds, 0xF1-0xF9 are 100-900 microseconds, kept exact: rounding them to a
/// millisecond tick would let a CF leave early whenever the tick elapses in less than STmin.
/// Every other value is reserved; the standard says to treat a reserved value as
/// the maximum, so it becomes 127 ms rather than being rejected.
inline uint32_t st_min_to_us(uint8_t raw) {
  if (raw <= 0x7F)
    return raw * 1000u;
  if (raw >= 0xF1 && raw <= 0xF9)
    return (raw - 0xF0u) * 100u;
  return 127000u;
}

/// Worst-case wire time of one classic CAN data frame, start of frame to end of frame, rounded up
/// to whole microseconds: 34 stuffed bits of header and CRC (54 extended) plus 8 per data byte, at
/// most one stuff bit per 4 of them, and 10 unstuffed bits of delimiters, ACK and EOF; 132 bits for
/// a standard 8-byte frame, 157 extended (https://en.wikipedia.org/wiki/CAN_bus#Bit_stuffing).
/// CF n ends by its accept plus this if it starts at once; STmin is held from there (ITP-TX-6). 0 = no rate.
inline uint32_t frame_wire_us(bool extended, uint8_t dlc, uint32_t bit_rate) {
  if (bit_rate == 0)
    return 0;
  const uint32_t stuffed = (extended ? 54u : 34u) + 8u * dlc;
  const uint32_t bits = stuffed + (stuffed - 1u) / 4u + 10u;
  return (bits * 1000000u + bit_rate - 1u) / bit_rate;
}

/// True when `raw` is a value this component is willing to *request* (config validation mirrors
/// this). Reserved encodings are accepted on receive but never emitted.
inline bool st_min_is_valid(uint8_t raw) { return raw <= 0x7F || (raw >= 0xF1 && raw <= 0xF9); }

// -------------------------------------------------------------------------------------------
// Frame codec
// -------------------------------------------------------------------------------------------

/// Number of data bytes a frame of the given type can carry under this configuration.
inline uint8_t single_frame_capacity(const IsoTpConfig &cfg) {
  return static_cast<uint8_t>(FRAME_LEN - 1 - cfg.address_extension_len);
}
inline uint8_t first_frame_capacity(const IsoTpConfig &cfg) {
  return static_cast<uint8_t>(FRAME_LEN - 2 - cfg.address_extension_len);
}
inline uint8_t consecutive_frame_capacity(const IsoTpConfig &cfg) {
  return static_cast<uint8_t>(FRAME_LEN - 1 - cfg.address_extension_len);
}

/// Apply the addressing prefix and, if configured, pad the frame out to 8 bytes.
/// Padding matters: many ECUs reject short frames outright.
inline void finish_frame(const IsoTpConfig &cfg, Frame *out, uint8_t used) {
  if (cfg.address_extension_len != 0)
    out->data[0] = cfg.target_address;
  if (cfg.padding_enabled) {
    for (uint8_t i = used; i < FRAME_LEN; i++)
      out->data[i] = cfg.padding_byte;
    out->dlc = FRAME_LEN;
  } else {
    out->dlc = used;
  }
}

/// Encode a complete message that fits in one frame. Returns false when it does not fit.
inline bool encode_single_frame(const IsoTpConfig &cfg, const uint8_t *data, uint16_t size, Frame *out) {
  if (size == 0 || size > single_frame_capacity(cfg))
    return false;
  const uint8_t pci = cfg.address_extension_len;
  out->data[pci] = static_cast<uint8_t>(static_cast<uint8_t>(PciType::PCI_TYPE_SINGLE) << 4 | size);
  std::memcpy(&out->data[pci + 1], data, size);
  finish_frame(cfg, out, static_cast<uint8_t>(pci + 1 + size));
  return true;
}

/// Encode the first frame of a multi-frame message. Returns the number of data bytes consumed.
inline uint8_t encode_first_frame(const IsoTpConfig &cfg, const uint8_t *data, uint16_t total_size, Frame *out) {
  const uint8_t pci = cfg.address_extension_len;
  out->data[pci] =
      static_cast<uint8_t>(static_cast<uint8_t>(PciType::PCI_TYPE_FIRST) << 4 | ((total_size >> 8) & 0x0F));
  out->data[pci + 1] = static_cast<uint8_t>(total_size & 0xFF);
  const uint8_t take = first_frame_capacity(cfg);
  std::memcpy(&out->data[pci + 2], data, take);
  // A first frame is always full: the message is by definition longer than one frame holds.
  finish_frame(cfg, out, static_cast<uint8_t>(pci + 2 + take));
  return take;
}

/// Encode one consecutive frame. `remaining` is how many message bytes are still unsent.
/// Returns the number of data bytes consumed, which is short only on the final frame.
inline uint8_t encode_consecutive_frame(const IsoTpConfig &cfg, const uint8_t *data, uint16_t remaining,
                                        uint8_t sequence, Frame *out) {
  const uint8_t pci = cfg.address_extension_len;
  out->data[pci] = static_cast<uint8_t>(static_cast<uint8_t>(PciType::PCI_TYPE_CONSECUTIVE) << 4 | (sequence & 0x0F));
  const uint8_t cap = consecutive_frame_capacity(cfg);
  const uint8_t take = remaining < cap ? static_cast<uint8_t>(remaining) : cap;
  std::memcpy(&out->data[pci + 1], data, take);
  finish_frame(cfg, out, static_cast<uint8_t>(pci + 1 + take));
  return take;
}

inline void encode_flow_control(const IsoTpConfig &cfg, FlowStatus status, uint8_t block_size, uint8_t st_min_raw,
                                Frame *out) {
  const uint8_t pci = cfg.address_extension_len;
  out->data[pci] =
      static_cast<uint8_t>(static_cast<uint8_t>(PciType::PCI_TYPE_FLOW_CONTROL) << 4 | static_cast<uint8_t>(status));
  out->data[pci + 1] = block_size;
  out->data[pci + 2] = st_min_raw;
  finish_frame(cfg, out, static_cast<uint8_t>(pci + 3));
}

/// Decode the PCI of a received frame. Returns `type == PCI_TYPE_INVALID` for anything malformed: a frame
/// too short for its own PCI, an unknown type nibble, or a single frame whose declared length does
/// not fit. Received frames are accepted at any DLC, so padding is never assumed on input.
inline PciInfo decode_pci(const IsoTpConfig &cfg, const uint8_t *data, uint8_t dlc) {
  PciInfo info;
  const uint8_t pci = cfg.address_extension_len;
  if (dlc < static_cast<uint8_t>(pci + 1))
    return info;
  // Applies to SF/FF/CF and FC alike, before either state machine can act.
  if (pci != 0 && data[0] != cfg.receive_address)
    return info;
  const uint8_t first = data[pci];
  switch (first >> 4) {
    case static_cast<uint8_t>(PciType::PCI_TYPE_SINGLE): {
      const uint8_t len = first & 0x0F;
      if (len == 0 || len > single_frame_capacity(cfg) || dlc < static_cast<uint8_t>(pci + 1 + len))
        return info;
      info.type = PciType::PCI_TYPE_SINGLE;
      info.length = len;
      info.payload_offset = static_cast<uint8_t>(pci + 1);
      info.payload_len = len;
      break;
    }
    case static_cast<uint8_t>(PciType::PCI_TYPE_FIRST): {
      if (dlc < static_cast<uint8_t>(pci + 2))
        return info;
      const uint16_t len = static_cast<uint16_t>((first & 0x0F) << 8 | data[pci + 1]);
      // A first frame must declare more than a single frame could have carried; anything less is
      // malformed, and treating it as valid would let a sender open a reassembly it never closes.
      if (len <= single_frame_capacity(cfg))
        return info;
      info.type = PciType::PCI_TYPE_FIRST;
      info.length = len;
      info.payload_offset = static_cast<uint8_t>(pci + 2);
      info.payload_len = first_frame_capacity(cfg);
      if (dlc < static_cast<uint8_t>(info.payload_offset + info.payload_len))
        return PciInfo{};
      break;
    }
    case static_cast<uint8_t>(PciType::PCI_TYPE_CONSECUTIVE): {
      // ISO 15765-2:2016 10.4.3: ignore undersized N_PDUs without further action.
      // A PCI-only CF carries none of the remaining data, even for an optimized last CF.
      if (dlc <= static_cast<uint8_t>(pci + 1))
        return info;
      info.type = PciType::PCI_TYPE_CONSECUTIVE;
      info.sequence = first & 0x0F;
      info.payload_offset = static_cast<uint8_t>(pci + 1);
      info.payload_len = static_cast<uint8_t>(dlc - info.payload_offset);
      break;
    }
    case static_cast<uint8_t>(PciType::PCI_TYPE_FLOW_CONTROL): {
      if (dlc < static_cast<uint8_t>(pci + 3))
        return info;
      const uint8_t status = first & 0x0F;
      if (status > static_cast<uint8_t>(FlowStatus::FLOW_STATUS_BUFFER_OVERFLOW))
        return info;
      info.type = PciType::PCI_TYPE_FLOW_CONTROL;
      info.status = static_cast<FlowStatus>(status);
      info.block_size = data[pci + 1];
      info.st_min_raw = data[pci + 2];
      break;
    }
    default:
      return info;
  }
  return info;
}

// -------------------------------------------------------------------------------------------
// Send state machine
// -------------------------------------------------------------------------------------------

enum class TxAction : uint8_t {
  TX_ACTION_NOTHING,     ///< idle, or waiting on a timer or the peer
  TX_ACTION_SEND_FRAME,  ///< `out` holds a frame to transmit; call confirm_sent() once it is accepted
  TX_ACTION_COMPLETE,    ///< the message has been fully transmitted
  TX_ACTION_FAILED,      ///< see error()
};

/// Segments one outgoing message. Holds a copy of it: a transfer outlives the caller's stack
/// frame by many loop iterations, so borrowing the caller's pointer would be a lifetime trap.
/// The copy is one memcpy per *message*, not per frame, so it does not scale with frame count.
class TxTransfer {
 public:
  /// Supply the send buffer. Called once, from the component's setup().
  void init(uint8_t *buffer, uint16_t capacity) {
    this->buffer_ = buffer;
    this->capacity_ = capacity;
  }

  bool is_busy() const { return this->state_ != State::STATE_IDLE; }
  bool is_complete() const { return this->state_ == State::STATE_DONE; }
  bool started() const { return this->sent_ != 0; }
  IsoTpError error() const { return this->error_; }

  /// Start sending. Returns false when a transfer is already in flight (ISO-TP has no
  /// multiplexing, so the layer above serialises requests) or the message does not fit.
  bool begin(const uint8_t *data, uint16_t size, uint32_t now_ms) {
    if (this->state_ != State::STATE_IDLE || size == 0 || size > this->capacity_)
      return false;
    std::memcpy(this->buffer_, data, size);
    this->size_ = size;
    this->sent_ = 0;
    this->sequence_ = 0;
    this->block_remaining_ = 0;
    this->wait_frames_ = 0;
    this->wait_limit_exceeded_ = false;
    this->pending_ = Pending::PENDING_NONE;
    this->error_ = IsoTpError::NONE;
    this->state_ = State::STATE_SEND_FIRST;
    this->timer_start_ = now_ms;
    this->stall_start_ = now_ms;
    return true;
  }

  bool abort(IsoTpError error) {
    this->pending_ = Pending::PENDING_NONE;
    // A down edge supersedes even an outcome that poll() has not delivered yet.
    if (this->state_ == State::STATE_IDLE)
      return false;
    this->error_ = error;
    this->state_ = State::STATE_IDLE;
    return true;
  }

  void abort() {  // no caller: IsoTpProtocol offers no cancel, so ABORTED is never reported (ITP-TX-11)
    if (this->state_ != State::STATE_IDLE) {
      this->error_ = IsoTpError::ABORTED;
      this->state_ = State::STATE_IDLE;
    }
    this->pending_ = Pending::PENDING_NONE;
  }

  bool cf_due(const IsoTpConfig &cfg, uint32_t now_us) const {
    return this->state_ == State::STATE_SEND_CF && this->pacing_remaining_us(cfg, now_us) == 0;
  }

  /// Microseconds until the next CF may be offered, or zero when TX is not pacing.
  uint32_t pacing_remaining_us(const IsoTpConfig &cfg, uint32_t now_us) const {
    if (this->state_ != State::STATE_SEND_CF || !this->cf_paced_ || this->st_min_us_ == 0)
      return 0;
    const uint32_t elapsed = now_us - this->last_cf_us_;
    const uint32_t hold = this->st_min_us_ + cfg.cf_wire_us;
    return elapsed < hold ? hold - elapsed : 0;
  }

  /// Produces at most one frame per call; `now_us` is a fresh micros() taken just before the frame
  /// would be offered, so STmin is measured to the offer itself (ITP-TX-6), not to the loop start.
  TxAction poll(const IsoTpConfig &cfg, uint32_t now_ms, uint32_t now_us, Frame *out) {
    switch (this->state_) {
      case State::STATE_IDLE:
        return TxAction::TX_ACTION_NOTHING;

      case State::STATE_SEND_FIRST:
        if (this->size_ <= single_frame_capacity(cfg)) {
          encode_single_frame(cfg, this->buffer_, this->size_, out);
          return this->offer_(cfg, now_ms, Pending::PENDING_SINGLE);
        }
        encode_first_frame(cfg, this->buffer_, this->size_, out);
        return this->offer_(cfg, now_ms, Pending::PENDING_FIRST);

      case State::STATE_WAIT_FC:
        if (elapsed_ms(now_ms, this->timer_start_) >= cfg.n_bs_timeout_ms) {
          this->fail_(IsoTpError::TIMEOUT_FC);
          return this->take_failure_();
        }
        return TxAction::TX_ACTION_NOTHING;

      case State::STATE_SEND_CF: {
        // STmin runs from CF n's end: its accept plus its worst-case wire time, unless it queued. At
        // STmin 0 the controller's FIFO alone keeps CF n+1 behind CF n, so nothing is held.
        if (this->pacing_remaining_us(cfg, now_us) != 0)
          return TxAction::TX_ACTION_NOTHING;
        // Work out this frame's sequence number WITHOUT committing it. The CAN layer may refuse
        // the frame, and B12 requires the next poll to re-offer exactly the same one; because
        // sequence_ has not moved, re-encoding here is idempotent. Committing before the CAN
        // layer accepts the frame would let one refused inject() open a sequence gap, which the
        // ECU aborts with WRONG_SEQUENCE.
        this->pending_sequence_ = static_cast<uint8_t>((this->sequence_ + 1) & 0x0F);
        this->pending_take_ =
            encode_consecutive_frame(cfg, this->buffer_ + this->sent_, static_cast<uint16_t>(this->size_ - this->sent_),
                                     this->pending_sequence_, out);
        return this->offer_(cfg, now_ms, Pending::PENDING_CONSECUTIVE);
      }

      case State::STATE_DONE:
        this->state_ = State::STATE_IDLE;
        return TxAction::TX_ACTION_COMPLETE;

      case State::STATE_FAILED:
        return this->take_failure_();
    }
    return TxAction::TX_ACTION_NOTHING;
  }

  /// Confirm that the frame handed out by the last TX_ACTION_SEND_FRAME was accepted by the CAN layer;
  /// `now_us` is a fresh micros() taken after inject() accepted it, and the next CF is timed from it.
  /// Deliberately separate from poll(): can_gateway's inject() returns false when its queue is
  /// full or the port is bus-off, and that is a "try again next loop", not an error. Until this
  /// is called the sequence number does not advance and the same frame is re-offered, so a busy
  /// bus costs throughput rather than correctness.
  void confirm_sent(const IsoTpConfig &cfg, uint32_t now_ms, uint32_t now_us) {
    switch (this->pending_) {
      case Pending::PENDING_NONE:
        return;
      case Pending::PENDING_SINGLE:
        this->sent_ = this->size_;
        this->state_ = State::STATE_DONE;
        break;
      case Pending::PENDING_FIRST:
        this->sent_ = first_frame_capacity(cfg);
        this->state_ = State::STATE_WAIT_FC;
        this->timer_start_ = now_ms;
        break;
      case Pending::PENDING_CONSECUTIVE:
        this->sequence_ = this->pending_sequence_;  // commit only now that it is really on the bus
        this->sent_ = static_cast<uint16_t>(this->sent_ + this->pending_take_);
        this->last_cf_us_ = now_us;
        this->cf_paced_ = true;
        if (this->sent_ >= this->size_) {
          this->state_ = State::STATE_DONE;
        } else if (this->block_remaining_ != 0) {
          this->block_remaining_--;
          if (this->block_remaining_ == 0) {
            // Block exhausted: the peer owes us another flow control frame before we may continue.
            this->state_ = State::STATE_WAIT_FC;
            this->timer_start_ = now_ms;
          }
        }
        break;
    }
    this->pending_ = Pending::PENDING_NONE;
  }

  void set_max_wait_frames(uint8_t count) { this->max_wait_frames_ = count; }
  uint8_t max_wait_frames() const { return this->max_wait_frames_; }
  bool wait_limit_exceeded() const { return this->wait_limit_exceeded_; }

  bool waiting_for_flow_control() const { return this->state_ == State::STATE_WAIT_FC; }

  /// Feed a received flow control frame. Frames of other types are not this machine's business.
  void on_flow_control(const PciInfo &info, uint32_t now_ms) {
    if (this->state_ != State::STATE_WAIT_FC)
      return;
    switch (info.status) {
      case FlowStatus::FLOW_STATUS_CONTINUE:
        // block_size 0 from the peer means "send everything without further flow control", which
        // is legal for us as sender: we pace every CF at STmin, at most TX_FRAMES_PER_LOOP a pass.
        this->block_remaining_ = info.block_size;
        this->wait_frames_ = 0;
        this->st_min_us_ = st_min_to_us(info.st_min_raw);
        this->cf_paced_ = false;  // first frame of a block need not wait
        this->state_ = State::STATE_SEND_CF;
        break;
      case FlowStatus::FLOW_STATUS_WAIT:
        if (this->wait_frames_ >= this->max_wait_frames_) {
          this->wait_limit_exceeded_ = true;
          this->fail_(IsoTpError::TIMEOUT_FC);
          break;
        }
        ++this->wait_frames_;
        this->timer_start_ = now_ms;  // restart N_Bs, keep waiting
        break;
      case FlowStatus::FLOW_STATUS_BUFFER_OVERFLOW:
        this->fail_(IsoTpError::OVERFLOW_REMOTE);
        break;
    }
  }

 protected:
  enum class State : uint8_t { STATE_IDLE, STATE_SEND_FIRST, STATE_WAIT_FC, STATE_SEND_CF, STATE_DONE, STATE_FAILED };
  enum class Pending : uint8_t { PENDING_NONE, PENDING_SINGLE, PENDING_FIRST, PENDING_CONSECUTIVE };

  /// Record a failure. Deliberately returns nothing: a failure detected while handling an
  /// incoming frame (a peer OVERFLOW flow control, say) has no caller to return an action to, so
  /// it parks in State::STATE_FAILED and the next poll() delivers it. Returning an action here
  /// instead would let on_flow_control() discard it, and a remote overflow would abort the
  /// transfer without telling anyone.
  void fail_(IsoTpError error) {
    this->error_ = error;
    this->state_ = State::STATE_FAILED;
    this->pending_ = Pending::PENDING_NONE;
  }

  /// The single exit for a recorded failure.
  TxAction take_failure_() {
    this->state_ = State::STATE_IDLE;
    return TxAction::TX_ACTION_FAILED;
  }

  /// Hand a frame to the caller, and police B12.
  ///
  /// The stall timer starts when a frame is FIRST offered and restarts whenever a different frame
  /// is offered, so it measures how long the CAN layer has been refusing *this* frame. It must not
  /// time from the last successful send: a legal exchange where the ECU sends FC WAIT and then
  /// CONTINUE later than tx_stall_timeout_ms would then fail with TX_STALLED even though nothing
  /// was ever refused.
  TxAction offer_(const IsoTpConfig &cfg, uint32_t now_ms, Pending kind) {
    if (this->pending_ != kind) {
      this->pending_ = kind;
      this->stall_start_ = now_ms;
      return TxAction::TX_ACTION_SEND_FRAME;
    }
    if (elapsed_ms(now_ms, this->stall_start_) >= cfg.tx_stall_timeout_ms) {
      this->fail_(IsoTpError::TX_STALLED);
      return this->take_failure_();
    }
    return TxAction::TX_ACTION_SEND_FRAME;
  }

  uint8_t *buffer_{nullptr};
  uint16_t capacity_{0};
  uint16_t size_{0};
  uint16_t sent_{0};
  uint32_t timer_start_{0};
  uint32_t stall_start_{0};
  uint32_t last_cf_us_{0};  ///< micros() wraps every ~71.6 min, which can only delay a CF, never hasten it
  uint32_t st_min_us_{0};
  bool cf_paced_{false};  ///< a CF of the current block went out, so the next one waits for STmin
  State state_{State::STATE_IDLE};
  Pending pending_{Pending::PENDING_NONE};
  IsoTpError error_{IsoTpError::NONE};
  uint8_t sequence_{0};
  uint8_t pending_sequence_{0};  ///< sequence of the frame currently offered, not yet committed
  uint8_t block_remaining_{0};
  uint8_t max_wait_frames_{3};  ///< consecutive peer FC WAIT frames accepted
  uint8_t wait_frames_{0};
  uint8_t pending_take_{0};
  bool wait_limit_exceeded_{false};
};

// -------------------------------------------------------------------------------------------
// Receive state machine
// -------------------------------------------------------------------------------------------

enum class RxAction : uint8_t {
  RX_ACTION_NOTHING,                   ///< nothing to do, or the frame was ignored
  RX_ACTION_SEND_FLOW_CONTROL,         ///< `out` holds a flow control frame to transmit
  RX_ACTION_SEND_FLOW_CONTROL_FAILED,  ///< `out` holds overflow flow control; also report error()
  RX_ACTION_MESSAGE_COMPLETE,          ///< a full message is available via data()/size()
  RX_ACTION_FAILED,                    ///< see error()
};

/// Reassembles one incoming message into a caller-supplied buffer.
class RxTransfer {
 public:
  void init(uint8_t *buffer, uint16_t capacity) {
    this->buffer_ = buffer;
    this->capacity_ = capacity;
  }

  const uint8_t *data() const { return this->buffer_; }
  uint16_t size() const { return this->size_; }
  IsoTpError error() const { return this->error_; }
  bool is_busy() const { return this->state_ == State::STATE_RECEIVING; }
  /// Frames counted but deliberately not acted on (B9): a stray consecutive frame, a malformed
  /// PCI. Surfaced as a diagnostic rather than an error because a shared bus carries traffic that
  /// is simply not ours.
  uint32_t ignored() const { return this->ignored_; }

  bool abort(IsoTpError error) {
    if (!this->is_busy())
      return false;
    this->error_ = error;
    this->state_ = State::STATE_IDLE;
    return true;
  }

  void reset() {  // no caller (ITP-TX-11)
    this->state_ = State::STATE_IDLE;
    this->size_ = 0;
  }

  /// Feed one received frame. Returns what the caller should do about it.
  RxAction on_frame(const IsoTpConfig &cfg, const uint8_t *data, uint8_t dlc, uint32_t now_ms, Frame *out) {
    return this->on_frame(cfg, data, decode_pci(cfg, data, dlc), now_ms, out);
  }

  /// Feed a frame whose PCI was already decoded from the same config and payload.
  RxAction on_frame(const IsoTpConfig &cfg, const uint8_t *data, const PciInfo &info, uint32_t now_ms, Frame *out) {
    switch (info.type) {
      case PciType::PCI_TYPE_SINGLE:
        // A single frame is self-contained, so it is delivered whatever else was in progress.
        std::memcpy(this->buffer_, &data[info.payload_offset], info.payload_len);
        this->size_ = info.payload_len;
        this->state_ = State::STATE_IDLE;
        this->error_ = IsoTpError::NONE;
        return RxAction::RX_ACTION_MESSAGE_COMPLETE;

      case PciType::PCI_TYPE_FIRST: {
        // A repeated first frame restarts reassembly: it most likely means the peer retried
        // because our flow control was lost, and refusing it would deadlock the session (B9).
        if (info.length > this->capacity_) {
          // Answer overflow without touching the buffer; the peer must not start sending.
          encode_flow_control(cfg, FlowStatus::FLOW_STATUS_BUFFER_OVERFLOW, 0, 0, out);
          this->state_ = State::STATE_IDLE;
          this->error_ = IsoTpError::OVERFLOW_LOCAL;
          return RxAction::RX_ACTION_SEND_FLOW_CONTROL_FAILED;
        }
        std::memcpy(this->buffer_, &data[info.payload_offset], info.payload_len);
        this->size_ = info.payload_len;
        this->expected_ = info.length;
        this->sequence_ = 0;
        this->state_ = State::STATE_RECEIVING;
        this->error_ = IsoTpError::NONE;
        this->block_remaining_ = cfg.block_size;
        this->timer_start_ = now_ms;
        encode_flow_control(cfg, FlowStatus::FLOW_STATUS_CONTINUE, cfg.block_size, cfg.st_min_raw, out);
        return RxAction::RX_ACTION_SEND_FLOW_CONTROL;
      }

      case PciType::PCI_TYPE_CONSECUTIVE: {
        if (this->state_ != State::STATE_RECEIVING) {
          this->ignored_++;
          return RxAction::RX_ACTION_NOTHING;
        }
        const uint8_t want = static_cast<uint8_t>((this->sequence_ + 1) & 0x0F);
        if (info.sequence != want) {
          // Never resynchronise silently: for a tester, a corrupt response must be visible.
          this->state_ = State::STATE_IDLE;
          this->error_ = IsoTpError::WRONG_SEQUENCE;
          return RxAction::RX_ACTION_FAILED;
        }
        this->sequence_ = want;
        const uint16_t missing = static_cast<uint16_t>(this->expected_ - this->size_);
        const uint16_t take = info.payload_len < missing ? info.payload_len : missing;
        std::memcpy(this->buffer_ + this->size_, &data[info.payload_offset], take);
        this->size_ = static_cast<uint16_t>(this->size_ + take);
        this->timer_start_ = now_ms;
        if (this->size_ >= this->expected_) {
          this->state_ = State::STATE_IDLE;
          return RxAction::RX_ACTION_MESSAGE_COMPLETE;
        }
        // block_size 0 would mean "no further flow control", which we never grant (B7), so a
        // zero here can only come from a block we already exhausted.
        if (this->block_remaining_ != 0) {
          this->block_remaining_--;
          if (this->block_remaining_ == 0) {
            this->block_remaining_ = cfg.block_size;
            encode_flow_control(cfg, FlowStatus::FLOW_STATUS_CONTINUE, cfg.block_size, cfg.st_min_raw, out);
            return RxAction::RX_ACTION_SEND_FLOW_CONTROL;
          }
        }
        return RxAction::RX_ACTION_NOTHING;
      }

      case PciType::PCI_TYPE_FLOW_CONTROL:
        // Belongs to the send machine; the component routes it there.
        return RxAction::RX_ACTION_NOTHING;

      case PciType::PCI_TYPE_INVALID:
      default:
        this->ignored_++;
        return RxAction::RX_ACTION_NOTHING;
    }
  }

  /// Called once per loop iteration; only ever produces a timeout.
  RxAction poll(const IsoTpConfig &cfg, uint32_t now_ms) {
    if (this->state_ != State::STATE_RECEIVING)
      return RxAction::RX_ACTION_NOTHING;
    if (elapsed_ms(now_ms, this->timer_start_) >= cfg.n_cr_timeout_ms) {
      this->state_ = State::STATE_IDLE;
      this->error_ = IsoTpError::TIMEOUT_CF;
      return RxAction::RX_ACTION_FAILED;
    }
    return RxAction::RX_ACTION_NOTHING;
  }

 protected:
  enum class State : uint8_t { STATE_IDLE, STATE_RECEIVING };

  uint8_t *buffer_{nullptr};
  uint16_t capacity_{0};
  uint16_t size_{0};
  uint16_t expected_{0};
  uint32_t timer_start_{0};
  uint32_t ignored_{0};
  State state_{State::STATE_IDLE};
  IsoTpError error_{IsoTpError::NONE};
  uint8_t sequence_{0};
  uint8_t block_remaining_{0};
};

}  // namespace esphome::isotp

// CCP 2.1 master implementation: one outstanding CRO, DTO response/DAQ routing, and memory helpers.
#include "ccp.h"
#include "esp_heap_caps.h"

#include <algorithm>
#include <cinttypes>

#include "esphome/core/application.h"
#include "esphome/core/hal.h"
#include "esphome/core/log.h"

namespace esphome::ccp {

ESPHOME_LOG_TAG(TAG, "ccp");

void CcpHub::register_receive_id(uint32_t id) {
  if (std::find(this->receive_ids_.begin(), this->receive_ids_.end(), id) != this->receive_ids_.end())
    return;
  this->receive_ids_.push_back(id);
  this->port_->subscribe_consumer(id, false, this);
}

void CcpHub::loop() {
  // Free the fixed queue before callbacks; re-entrant refusals wait for the next pass.
  const auto refusals = this->pending_refusals_;
  const uint8_t refusal_count = this->pending_refusal_count_;
  this->pending_refusal_count_ = 0;
  const uint32_t dropped = this->dropped_refusals_;
  this->dropped_refusals_ = 0;
  if (dropped != 0) {
    ESP_LOGD(TAG, "CCP dropped %" PRIu32 " port-down refusal notifications (queue full)", dropped);
  }
  const auto health = this->port_->tx_state();
  const auto edge = this->health_watch_.update(health);
  if (edge == can_gateway::HealthWatch::WENT_DOWN) {
    ESP_LOGW(TAG, "CCP CRO 0x%03X: CAN port %s", static_cast<unsigned>(this->command_id_),
             can_gateway::port_health_str(health));
    this->status_set_warning();
    this->connected_ = false;  // A CCP session does not survive the port going down.
    if (this->in_flight_)
      this->finish_(false, CCP_PORT_DOWN, nullptr, 0);
    if (this->daq_collecting_)
      this->complete_daq_read_("port_down");
  } else if (edge == can_gateway::HealthWatch::CAME_UP) {
    ESP_LOGI(TAG, "CCP CRO 0x%03X: CAN port recovered", static_cast<unsigned>(this->command_id_));
  }
  for (uint8_t i = 0; i < refusal_count; i++)
    this->error_callback_.call(refusals[i], CCP_PORT_DOWN);
  if (health != can_gateway::PortHealth::UP)
    return;
  const uint32_t now = App.get_loop_component_start_time();
  if (this->in_flight_ && static_cast<int32_t>(now - this->deadline_) >= 0) {
    ESP_LOGW(TAG, "CCP 0x%03X response timeout for command 0x%02X", static_cast<unsigned>(this->response_id_),
             this->in_flight_command_);
    this->connected_ = false;  // An unanswered command, CONNECT included, ends the assumed session.
    this->finish_(false, CCP_TIMEOUT, nullptr, 0);
  }
  if (this->daq_collecting_ && static_cast<int32_t>(now - this->daq_collect_deadline_) >= 0)
    this->complete_daq_read_("collect_timeout");
  this->teardown_daq_read_();
}

void CcpHub::dump_config() {
  ESP_LOGCONFIG(TAG, "CCP master:");
  ESP_LOGCONFIG(TAG, "  CRO: 0x%03X, DTO: 0x%03X, station: 0x%04X", static_cast<unsigned>(this->command_id_),
                static_cast<unsigned>(this->response_id_), this->station_address_);
  ESP_LOGCONFIG(TAG, "  Byte order: %s, response timeout: %u ms, writes: %s",
                this->byte_order_ == ByteOrder::LITTLE ? LOG_STR_LITERAL("little") : LOG_STR_LITERAL("big"),
                static_cast<unsigned>(this->response_timeout_),
                this->allow_write_ ? LOG_STR_LITERAL("enabled") : LOG_STR_LITERAL("disabled"));
}

bool CcpHub::write_allowed_(uint8_t command) const {
  if (!is_write_command(command))
    return true;
#ifdef USE_CCP_WRITE
  if (this->allow_write_)
    return true;
#endif
  ESP_LOGW(TAG, "CCP write command 0x%02X refused: allow_write is false (or this binary was built without CCP writes)",
           command);
  return false;
}

// Early request refusals: nothing is sent and no on_error fires; the warning stays until the next positive CRM.
bool CcpHub::refuse_(const char *request, const char *reason) {
  ESP_LOGW(TAG, "CCP %s refused: %s; nothing sent", request, reason);
  this->status_set_warning();
  return false;
}
bool CcpHub::refuse_range_(const char *request, const char *argument, uint32_t value, uint32_t min, uint32_t max) {
  ESP_LOGW(TAG, "CCP %s refused: %s %" PRIu32 " outside %" PRIu32 "-%" PRIu32 "; nothing sent", request, argument,
           value, min, max);
  this->status_set_warning();
  return false;
}

bool CcpHub::send_(Cro cro, CommandCallback callback, bool user_visible, uint8_t *refusal_code) {
  if (refusal_code != nullptr)
    *refusal_code = CCP_SEND_REFUSED;
  const auto state = this->port_->tx_state();
  if (state != can_gateway::PortHealth::UP) {
    if (refusal_code != nullptr)
      *refusal_code = CCP_PORT_DOWN;
    ESP_LOGD(TAG, "CCP command 0x%02X refused: CAN port %s; no transmission", cro.data[0],
             can_gateway::port_health_str(state));
    if (user_visible) {
      if (this->pending_refusal_count_ < this->pending_refusals_.size()) {
        this->pending_refusals_[this->pending_refusal_count_++] = cro.data[0];
      } else {
        this->dropped_refusals_++;
      }
    }
    return false;
  }
  if (!this->enabled_) {
    ESP_LOGW(TAG, "CCP command 0x%02X refused: component disabled", cro.data[0]);
    return false;
  }
  if (!this->write_allowed_(cro.data[0]))
    return false;
  if (this->in_flight_) {
    ESP_LOGW(TAG, "CCP command 0x%02X refused: command 0x%02X is still in flight", cro.data[0],
             this->in_flight_command_);
    return false;
  }
  const uint8_t ctr = this->ctr_++;
  cro.data[1] = ctr;
  if (!this->port_->inject(this->command_id_, false, false, cro.data, CCP_FRAME_LEN)) {
    ESP_LOGW(TAG, "CCP command 0x%02X refused: CAN port cannot transmit", cro.data[0]);
    return false;
  }
  this->in_flight_ = true;
  this->in_flight_ctr_ = ctr;
  this->in_flight_command_ = cro.data[0];
  this->deadline_ = millis() + this->response_timeout_;
  this->command_callback_ = std::move(callback);
  return true;
}

void CcpHub::finish_(bool success, uint8_t code, const uint8_t *data, uint8_t len) {
  const uint8_t command = this->in_flight_command_;
  CommandCallback callback = std::move(this->command_callback_);
  this->command_callback_ = {};
  this->in_flight_ = false;
  if (success) {
    this->status_clear_warning();
    if (!this->response_callback_.empty())
      this->response_callback_.call(command, code, std::vector<uint8_t>(data, data + len));
    if (command == CONNECT) {
      this->connected_ = true;
      this->connected_callback_.call();
    }
    if (command == DISCONNECT)
      this->connected_ = false;
  } else {
    if (command == CONNECT)
      this->connected_ = false;
    if (code == CCP_PORT_DOWN) {
      ESP_LOGD(TAG, "CCP command 0x%02X failed with return code 0x%02X", command, code);
    } else {
      ESP_LOGW(TAG, "CCP command 0x%02X failed with return code 0x%02X", command, code);
    }
    this->status_set_warning();
    this->error_callback_.call(command, code);
  }
  if (callback)
    callback(success, code, data, len);
}

void CcpHub::on_frame(const can_gateway::FrameView &frame) {
  if (frame.extended || frame.rtr)
    return;
  const bool response_id = frame.can_id == this->response_id_;
  if (!response_id &&
      std::find(this->receive_ids_.begin(), this->receive_ids_.end(), frame.can_id) == this->receive_ids_.end())
    return;
  const Dto dto = decode_dto(frame.data, frame.dlc);
  if (dto.kind == DtoKind::DTO_KIND_EVENT) {
    ESP_LOGW(TAG, "CCP Event Message: ECU error 0x%02X", dto.data[0]);
    this->status_set_warning();
    this->error_callback_.call(CCP_EVENT_MARKER, dto.data[0]);
    return;
  }
  if (dto.kind == DtoKind::DTO_KIND_DAQ) {
    if (!this->daq_callback_.empty())
      this->daq_callback_.call(dto.pid, std::vector<uint8_t>(dto.data, dto.data + dto.data_len));
    if (frame.can_id == this->daq_dto_id_)
      this->handle_daq_frame_(frame.data, frame.dlc);
    return;
  }
  if (!response_id || dto.kind != DtoKind::DTO_KIND_RESPONSE || !this->in_flight_ ||
      !matches_response(dto, this->in_flight_ctr_))
    return;
  this->finish_(dto.return_code == 0, dto.return_code, dto.data, dto.data_len);
}

bool CcpHub::connect(uint16_t station) {
  return this->send_(ccp::connect(0, station == 0 ? this->station_address_ : station, this->byte_order_));
}
bool CcpHub::disconnect(bool end) {
  return this->send_(ccp::disconnect(0, end, this->station_address_, this->byte_order_));
}
bool CcpHub::get_ccp_version(uint8_t main, uint8_t release) {
  Cro c = command(GET_CCP_VERSION, 0);
  c.data[2] = main;
  c.data[3] = release;
  return this->send_(c);
}
bool CcpHub::exchange_id() { return this->send_(command(EXCHANGE_ID, 0)); }
bool CcpHub::get_seed(uint8_t resource) {
  Cro c = command(GET_SEED, 0);
  c.data[2] = resource;
  return this->send_(c);
}
bool CcpHub::unlock(const uint8_t *key, size_t len) {
  if (len > 6)
    return this->refuse_range_("unlock", "key length", len, 0, 6);
  Cro c = command(UNLOCK, 0);
  if (key != nullptr)
    std::memcpy(c.data + 2, key, len);
  return this->send_(c);
}
bool CcpHub::set_mta(uint8_t mta, uint8_t ext, uint32_t address) {
  return this->send_(ccp::set_mta(0, mta, ext, address, this->byte_order_));
}
bool CcpHub::dnload(const uint8_t *data, size_t len) {
  if (data == nullptr || len == 0 || len > CCP_MAX_TRANSFER) {
    ESP_LOGW(TAG, "CCP download refused: data must contain 1-%u bytes", CCP_MAX_TRANSFER);
    return false;
  }
  return this->send_(ccp::dnload(0, data, static_cast<uint8_t>(len)));
}
bool CcpHub::dnload6(const uint8_t *data) {
  return data != nullptr ? this->send_(ccp::dnload6(0, data)) : this->refuse_("dnload6", "no data");
}
// Range-check the full value before narrowing, so a templated 261 is refused, not sent as 5.
bool CcpHub::upload(uint32_t size) {
  if (size == 0 || size > CCP_MAX_TRANSFER)
    return this->refuse_range_("upload", "size", size, 1, CCP_MAX_TRANSFER);
  return this->send_(ccp::upload(0, static_cast<uint8_t>(size)));
}
bool CcpHub::short_up(uint32_t size, uint8_t ext, uint32_t address) {
  if (size == 0 || size > CCP_MAX_TRANSFER)
    return this->refuse_range_("short_up", "size", size, 1, CCP_MAX_TRANSFER);
  return this->send_(ccp::short_up(0, static_cast<uint8_t>(size), ext, address, this->byte_order_));
}
bool CcpHub::select_cal_page() { return this->send_(command(SELECT_CAL_PAGE, 0)); }
bool CcpHub::get_active_cal_page() { return this->send_(command(GET_ACTIVE_CAL_PAGE, 0)); }
bool CcpHub::get_daq_size(uint8_t list, uint32_t dto_id) {
  return this->send_(ccp::get_daq_size(0, list, dto_id, this->byte_order_));
}
bool CcpHub::set_daq_ptr(uint8_t list, uint8_t odt, uint8_t element) {
  return this->send_(ccp::set_daq_ptr(0, list, odt, element));
}
bool CcpHub::write_daq(uint8_t size, uint8_t ext, uint32_t address) {
  return this->send_(ccp::write_daq(0, size, ext, address, this->byte_order_));
}
bool CcpHub::start_stop(uint8_t mode, uint8_t list, uint8_t last_odt, uint8_t event, uint16_t rate) {
  return this->send_(ccp::start_stop(0, mode, list, last_odt, event, rate, this->byte_order_));
}
bool CcpHub::start_stop_all(uint8_t mode) { return this->send_(ccp::start_stop_all(0, mode)); }
bool CcpHub::set_s_status(uint8_t status) { return this->send_(ccp::set_s_status(0, status)); }
bool CcpHub::get_s_status() { return this->send_(command(GET_S_STATUS, 0)); }
bool CcpHub::build_checksum(uint32_t size) { return this->send_(sized_u32(BUILD_CHKSUM, 0, size, this->byte_order_)); }
bool CcpHub::move(uint32_t size) { return this->send_(sized_u32(MOVE, 0, size, this->byte_order_)); }
bool CcpHub::test(uint16_t station) {
  Cro c = command(TEST, 0);
  put_u16(c.data + 2, station == 0 ? this->station_address_ : station, this->byte_order_);
  return this->send_(c);
}
bool CcpHub::clear_memory() { return this->send_(command(CLEAR_MEMORY, 0)); }
bool CcpHub::program() { return this->send_(command(PROGRAM, 0)); }
bool CcpHub::program6(const uint8_t *data) {
  Cro c = command(PROGRAM_6, 0);
  if (data == nullptr)
    return this->refuse_("program6", "no data");
  std::memcpy(c.data + 2, data, 6);
  return this->send_(c);
}
bool CcpHub::diag_service(const uint8_t *data, size_t len) {
  if (len > 6)
    return this->refuse_range_("diag_service", "data length", len, 0, 6);
  Cro c = command(DIAG_SERVICE, 0);
  if (data != nullptr)
    std::memcpy(c.data + 2, data, len);
  return this->send_(c);
}
bool CcpHub::action_service(const uint8_t *data, size_t len) {
  if (len > 6)
    return this->refuse_range_("action_service", "data length", len, 0, 6);
  Cro c = command(ACTION_SERVICE, 0);
  if (data != nullptr)
    std::memcpy(c.data + 2, data, len);
  return this->send_(c);
}
bool CcpHub::raw(const uint8_t *cro, size_t len) {
  if (cro == nullptr || len < 1 || len > CCP_FRAME_LEN) {
    ESP_LOGW(TAG, "CCP raw refused: data must contain 1-%u bytes", CCP_FRAME_LEN);
    return false;
  }
  Cro c{};
  std::memcpy(c.data, cro, len);
  return this->send_(c);
}

bool CcpHub::connect_and(std::function<void(bool)> callback) {
  if (this->connected_) {
    if (callback)
      callback(true);
    return true;
  }
  // send_ takes ownership only after acceptance; a refused caller cannot replace it.
  return this->send_(ccp::connect(0, this->station_address_, this->byte_order_),
                     [callback = std::move(callback)](bool ok, uint8_t, const uint8_t *, uint8_t) {
                       if (callback)
                         callback(ok);
                     });
}

bool CcpHub::read_memory(uint8_t ext, uint32_t address, uint32_t len,
                         std::function<void(bool, std::vector<uint8_t>)> callback) {
  const auto reject = [this, &callback]() {
    // An overlapping request must leave the active read's storage intact.
    if (this->read_remaining_ == 0)
      std::vector<uint8_t>().swap(this->read_data_);
    if (callback)
      callback(false, {});
    return false;
  };
  if (len == 0 || len > 0xFFFF) {
    this->refuse_range_("read_memory", "length", len, 1, 0xFFFF);
    return reject();
  }
  if (this->in_flight_ || this->read_remaining_ != 0) {
    this->refuse_("read_memory", "a command or memory read is still in progress");
    return reject();
  }
  if (!this->write_data_.empty()) {
    this->refuse_("read_memory", "a memory sequence is still in progress");
    return reject();
  }
  if (len > this->read_data_.capacity() && len > heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT)) {
    this->refuse_("read_memory", "insufficient contiguous heap");
    this->error_callback_.call(SET_MTA, CCP_SEND_REFUSED);
    return reject();
  }
  this->read_callback_ = std::move(callback);
  this->read_data_.clear();
  this->read_data_.reserve(len);
  this->read_remaining_ = static_cast<uint16_t>(len);
  return this->send_sequence_(ccp::set_mta(0, 0, ext, address, this->byte_order_), [this](bool ok, uint8_t,
                                                                                          const uint8_t *, uint8_t) {
    if (!ok) {
      this->fail_sequence_();
      return;
    }
    const uint8_t n = read_chunk(this->read_remaining_);
    this->send_sequence_(
        ccp::upload(0, n),
        [this](bool success, uint8_t, const uint8_t *data, uint8_t len) { this->continue_read_(success, data, len); },
        false);
  });
}
void CcpHub::continue_read_(bool success, const uint8_t *data, uint8_t len) {
  if (success && len < read_chunk(this->read_remaining_)) {
    ESP_LOGW(TAG, "Short UPLOAD reply: got %u bytes, expected %u", len, read_chunk(this->read_remaining_));
    this->status_set_warning();
    this->error_callback_.call(UPLOAD, CCP_SHORT_UPLOAD);
    success = false;
  }
  if (!success) {
    this->fail_sequence_();
    return;
  }
  const uint8_t n = read_chunk(this->read_remaining_);
  this->read_data_.insert(this->read_data_.end(), data, data + n);
  this->read_remaining_ -= n;
  if (this->read_remaining_ == 0) {
    auto callback = std::move(this->read_callback_);
    this->read_callback_ = {};
    if (callback) {
      callback(true, std::move(this->read_data_));
    } else {
      std::vector<uint8_t>().swap(this->read_data_);
    }
    return;
  }
  const uint8_t next = read_chunk(this->read_remaining_);
  this->send_sequence_(
      ccp::upload(0, next),
      [this](bool ok, uint8_t, const uint8_t *response, uint8_t response_len) {
        this->continue_read_(ok, response, response_len);
      },
      false);
}
bool CcpHub::write_memory(uint8_t ext, uint32_t address, const std::vector<uint8_t> &data,
                          std::function<void(bool)> callback) {
  if (data.empty())
    return this->refuse_("write_memory", "data is empty");
  if (this->in_flight_)
    return this->refuse_("write_memory", "a command is still in flight");
  if (this->read_remaining_ != 0 || !this->write_data_.empty())
    return this->refuse_("write_memory", "a memory sequence is still in progress");
  if (!this->write_allowed_(DNLOAD)) {
    this->status_set_warning();
    return false;
  }
  this->write_data_ = data;
  this->write_offset_ = 0;
  this->write_callback_ = std::move(callback);
  return this->send_sequence_(ccp::set_mta(0, 0, ext, address, this->byte_order_),
                              [this](bool ok, uint8_t, const uint8_t *, uint8_t) { this->continue_write_(ok); });
}
void CcpHub::continue_write_(bool success) {
  if (!success) {
    this->fail_sequence_();
    return;
  }
  if (this->write_offset_ == this->write_data_.size()) {
    auto callback = std::move(this->write_callback_);
    this->write_callback_ = {};
    this->write_data_.clear();
    if (callback)
      callback(true);
    return;
  }
  const size_t remaining = this->write_data_.size() - this->write_offset_;
  const uint8_t n = remaining >= 6 ? 6 : static_cast<uint8_t>(remaining);
  Cro c = n == 6 ? ccp::dnload6(0, this->write_data_.data() + this->write_offset_)
                 : ccp::dnload(0, this->write_data_.data() + this->write_offset_, n);
  this->write_offset_ += n;
  this->send_sequence_(c, [this](bool ok, uint8_t, const uint8_t *, uint8_t) { this->continue_write_(ok); }, false);
}

bool CcpHub::send_sequence_(Cro cro, CommandCallback callback, bool user_visible) {
  uint8_t code;
  if (this->send_(cro, std::move(callback), user_visible, &code))
    return true;
  // Rejected submissions have no timeout. Release ownership before notifying callers,
  // which may immediately start another operation from their callback.
  this->status_set_warning();
  this->fail_sequence_();
  // Only user-issued port-down refusals were queued by send_(); follow-ups stay silent.
  if (code != CCP_PORT_DOWN)
    this->error_callback_.call(cro.data[0], code);
  return false;
}

bool CcpHub::daq_read(const DaqReadRequest &req, std::function<void(const DaqReadResult &)> callback) {
  if (req.samples == 0)
    return this->refuse_range_("DAQ read", "samples", req.samples, 1, 0xFFFF);
  if (req.collect_timeout == 0 || req.collect_timeout > 0x7FFFFFFFU) {
    ESP_LOGW(TAG, "CCP DAQ read refused: collect_timeout must be 1-2147483647 ms");
    this->status_set_warning();
    return false;
  }
  if (req.dto_id != this->response_id_ &&
      std::find(this->receive_ids_.begin(), this->receive_ids_.end(), req.dto_id) == this->receive_ids_.end()) {
    ESP_LOGW(TAG, "CCP DAQ read refused: DTO ID 0x%03X was not registered before setup",
             static_cast<unsigned>(req.dto_id));
    this->status_set_warning();
    return false;
  }
  if (req.fields.empty()) {
    ESP_LOGW(TAG, "CCP DAQ read refused: no fields configured");
    this->status_set_warning();
    return false;
  }
  for (const auto &field : req.fields) {
    if (field.size == 0) {
      ESP_LOGW(TAG, "CCP DAQ read refused: field size must be greater than zero");
      this->status_set_warning();
      return false;
    }
  }
  if (req.require_anchor && !this->has_daq_anchor_()) {
    ESP_LOGW(TAG, "CCP DAQ read refused: require_anchor is true but no daq_anchor is configured");
    this->status_set_warning();
    return false;
  }
  if (!this->write_allowed_(WRITE_DAQ)) {
    this->status_set_warning();
    return false;
  }
  if (this->in_flight_ || this->daq_read_active_) {
    ESP_LOGW(TAG, "CCP DAQ read refused: a CCP read is already in flight");
    this->status_set_warning();
    return false;
  }

  const bool anchored = req.require_anchor && this->has_daq_anchor_();
  size_t total = anchored ? this->daq_anchor_.size : 0;
  for (const auto &field : req.fields)
    total += field.size;
  if (total > CCP_ODT_PAYLOAD || req.fields.size() + anchored > this->daq_layout_.size()) {
    ESP_LOGW(TAG, "CCP DAQ read refused: layout uses %zu bytes but one ODT carries %u", total, CCP_ODT_PAYLOAD);
    this->status_set_warning();
    return false;
  }

  this->daq_read_active_ = true;
  this->daq_cleanup_failed_ = false;
  this->daq_collecting_ = false;
  this->daq_anchor_required_ = anchored;
  this->daq_requested_offset_ = anchored ? 1 : 0;
  this->daq_first_pid_ = 0;
  this->daq_target_samples_ = req.samples;
  this->daq_dto_id_ = req.dto_id;
  this->daq_collect_timeout_ = req.collect_timeout;
  this->daq_prescaler_ = req.prescaler;
  this->daq_list_ = req.list;
  this->daq_event_ = req.event;
  if (anchored)
    this->daq_layout_[0] = this->daq_anchor_;
  std::copy(req.fields.begin(), req.fields.end(), this->daq_layout_.begin() + this->daq_requested_offset_);
  this->daq_layout_size_ = req.fields.size() + this->daq_requested_offset_;
  this->daq_values_valid_ = false;
  this->daq_read_result_ = DaqReadResult{};
  auto &values = this->daq_read_result_.values;
  values.resize(req.fields.size());
  for (size_t i = 0; i < values.size(); ++i)
    values[i].reserve(req.fields[i].size);
  this->daq_read_done_ = std::move(callback);

  if (!this->send_(ccp::get_daq_size(0, req.list, req.dto_id, this->byte_order_),
                   [this](bool ok, uint8_t, const uint8_t *data, uint8_t len) {
                     if (!ok || len < 2) {
                       if (ok) {
                         ESP_LOGW(TAG, "CCP DAQ read failed: GET_DAQ_SIZE reply carries no first PID");
                         this->status_set_warning();
                       }
                       this->complete_daq_read_("GET_DAQ_SIZE");
                       return;
                     }
                     // 0xFE is the Event Message, 0xFF the CRM: not DAQ PIDs (CCP 2.1 section 7.2.2, #217).
                     if (data[1] > CCP_MAX_DAQ_PID) {
                       ESP_LOGW(TAG, "CCP DAQ read failed: GET_DAQ_SIZE first PID 0x%02X is not a DAQ PID (0x00-0xFD)",
                                data[1]);
                       this->status_set_warning();
                       this->complete_daq_read_("GET_DAQ_SIZE");
                       return;
                     }
                     // CRM byte 4: the list's first PID, which ODT 0's DTOs carry (ASAM CCP 2.1 GET_DAQ_SIZE).
                     this->daq_first_pid_ = data[1];
                     this->send_daq_step_(ccp::set_daq_ptr(0, this->daq_list_, 0, 0), "SET_DAQ_PTR",
                                          [this](bool ptr_ok, uint8_t, const uint8_t *, uint8_t) {
                                            if (!ptr_ok) {
                                              this->complete_daq_read_("SET_DAQ_PTR");
                                              return;
                                            }
                                            this->continue_daq_write_(0);
                                          });
                   })) {
    this->status_set_warning();  // Disabled, inject failure or port down (queued 0xFC): send_ logged why.
    this->daq_read_active_ = false;
    this->daq_read_done_ = {};
    return false;
  }
  return true;
}

bool CcpHub::send_daq_step_(Cro cro, const char *step, CommandCallback callback) {
  if (this->send_(cro, std::move(callback), false))
    return true;
  this->complete_daq_read_(step);
  return false;
}

void CcpHub::continue_daq_write_(size_t index) {
  if (index >= this->daq_layout_size_) {
    this->send_daq_step_(
        ccp::set_s_status(0, 0x82), "SET_S_STATUS", [this](bool ok, uint8_t, const uint8_t *, uint8_t) {
          if (!ok) {
            this->complete_daq_read_("SET_S_STATUS");
            return;
          }
          this->send_daq_step_(
              ccp::start_stop(0, 1, this->daq_list_, 0, this->daq_event_, this->daq_prescaler_, this->byte_order_),
              "START_STOP", [this](bool start_ok, uint8_t, const uint8_t *, uint8_t) {
                if (!start_ok) {
                  this->complete_daq_read_("START_STOP");
                  return;
                }
                this->begin_daq_collect_();
              });
        });
    return;
  }
  const DaqField &field = this->daq_layout_[index];
  this->send_daq_step_(ccp::write_daq(0, field.size, field.ext, field.address, this->byte_order_), "WRITE_DAQ",
                       [this, index](bool ok, uint8_t, const uint8_t *, uint8_t) {
                         if (!ok) {
                           this->complete_daq_read_("WRITE_DAQ");
                           return;
                         }
                         this->continue_daq_write_(index + 1);
                       });
}

void CcpHub::begin_daq_collect_() {
  this->daq_collecting_ = true;
  this->daq_collect_deadline_ = millis() + this->daq_collect_timeout_;
}

void CcpHub::handle_daq_frame_(const uint8_t *frame, uint8_t len) {
  if (!this->daq_collecting_ || frame == nullptr || len == 0 || frame[0] != this->daq_first_pid_)
    return;
  this->daq_read_result_.frames_seen++;
  bool valid = true;
  if (this->daq_anchor_required_) {
    valid = daq_anchor_matches(frame, len, daq_field_offset(this->daq_layout_.data(), this->daq_layout_size_, 0),
                               this->daq_anchor_expect_.data(), this->daq_anchor_expect_.size());
    if (valid)
      this->daq_read_result_.anchor_ok++;
  }
  // Check the entire sample before overwriting any part of the last good one.
  if (valid && len > daq_total_size(this->daq_layout_.data(), this->daq_layout_size_)) {
    auto &values = this->daq_read_result_.values;
    size_t offset = 1 + (this->daq_anchor_required_ ? this->daq_layout_[0].size : 0);
    for (size_t i = 0; i < values.size(); ++i) {
      const auto size = this->daq_layout_[this->daq_requested_offset_ + i].size;
      values[i].assign(frame + offset, frame + offset + size);
      offset += size;
    }
    this->daq_values_valid_ = true;
  }
  if (this->daq_read_result_.frames_seen >= this->daq_target_samples_)
    this->complete_daq_read_(nullptr);
}

void CcpHub::complete_daq_read_(const char *failed_step) {
  if (!this->daq_read_active_)
    return;
  this->daq_collecting_ = false;
  if (failed_step == nullptr && this->daq_anchor_required_ && this->daq_read_result_.anchor_ok == 0)
    failed_step = "anchor";
  if (failed_step == nullptr && !this->daq_values_valid_)
    failed_step = "sample";
  if (this->daq_read_result_.failed_step == nullptr)
    this->daq_read_result_.failed_step = failed_step;
  this->daq_read_result_.ok = this->daq_read_result_.failed_step == nullptr;
  this->daq_teardown_pending_ = START_STOP_ALL;
  this->daq_teardown_deferred_ = false;
  this->teardown_daq_read_();
}

void CcpHub::teardown_daq_read_() {
  const uint8_t step = this->daq_teardown_pending_;
  if (step == 0)
    return;
  const char *name = step == START_STOP_ALL ? "teardown START_STOP_ALL" : "teardown SET_S_STATUS";
  const Cro cro = step == START_STOP_ALL ? ccp::start_stop_all(0, 0) : ccp::set_s_status(0, 0);
  // allow_write turned off mid-read is not transient: record the unsent step once and move on.
  if (!this->write_allowed_(cro.data[0])) {
    this->daq_teardown_pending_ = 0;
    this->fail_daq_teardown_(name);
    this->advance_daq_teardown_(step);
    return;
  }
  // A busy slot, a disabled hub or a port that cannot transmit only defers the step; it is resent from
  // loop(). Only a negative reply or a timeout to a sent step records a failure (#181 D2).
  if (this->in_flight_) {
    this->defer_daq_teardown_(name, "command slot busy");
    return;
  }
  if (!this->enabled_) {
    this->defer_daq_teardown_(name, "component disabled");
    return;
  }
  const auto health = this->port_->tx_state();
  if (health != can_gateway::PortHealth::UP) {
    this->defer_daq_teardown_(name, can_gateway::port_health_str(health));
    return;
  }
  // Clear before send_: a reply delivered inside send_ already queues the next step.
  this->daq_teardown_pending_ = 0;
  if (!this->send_(
          cro,
          [this, step, name](bool ok, uint8_t code, const uint8_t *, uint8_t) {
            if (!ok && step == START_STOP_ALL && code == CCP_PORT_DOWN) {
              // The stop may never have left the queue, and STOP is idempotent: keep it pending. A timeout
              // or a negative reply means it was transmitted, and is not replayed.
              this->daq_teardown_pending_ = START_STOP_ALL;
              this->daq_teardown_deferred_ = false;
              this->teardown_daq_read_();
              return;
            }
            if (!ok)
              this->fail_daq_teardown_(name);
            this->advance_daq_teardown_(step);
          },
          false)) {
    this->daq_teardown_pending_ = step;
    this->defer_daq_teardown_(name, "send refused");
  }
}

void CcpHub::advance_daq_teardown_(uint8_t step) {
  if (step == START_STOP_ALL) {
    this->daq_teardown_pending_ = SET_S_STATUS;
    this->daq_teardown_deferred_ = false;
    this->teardown_daq_read_();
  } else {
    this->fire_daq_read_();
  }
}

void CcpHub::defer_daq_teardown_(const char *step, const char *reason) {
  if (this->daq_teardown_deferred_)
    return;
  this->daq_teardown_deferred_ = true;
  ESP_LOGW(TAG, "CCP DAQ %s deferred: %s; resent once the port and the command slot allow it", step, reason);
}

void CcpHub::fail_daq_teardown_(const char *step) {
  this->daq_cleanup_failed_ = true;
  ESP_LOGW(TAG, "CCP DAQ cleanup failed at %s; ECU streaming may still be active", step);
  this->status_set_warning();
  this->daq_read_result_.ok = false;
  if (this->daq_read_result_.failed_step == nullptr)
    this->daq_read_result_.failed_step = step;
}

void CcpHub::fire_daq_read_() {
  if (!this->daq_read_active_)
    return;
  if (this->daq_cleanup_failed_)
    this->status_set_warning();
  DaqReadResult result = std::move(this->daq_read_result_);
  auto callback = std::move(this->daq_read_done_);
  this->daq_read_done_ = {};
  this->daq_read_active_ = false;
  this->daq_collecting_ = false;
  if (callback)
    callback(result);
  if (!this->daq_read_callback_.empty())
    this->daq_read_callback_.call(result.ok, result.anchor_ok, result.frames_seen, result.values);
}

void CcpHub::fail_sequence_() {
  if (this->read_remaining_ != 0) {
    this->read_remaining_ = 0;
    std::vector<uint8_t>().swap(this->read_data_);
    auto callback = std::move(this->read_callback_);
    this->read_callback_ = {};
    if (callback)
      callback(false, {});
    return;
  }
  if (!this->write_data_.empty()) {
    this->write_data_.clear();
    this->write_offset_ = 0;
    auto callback = std::move(this->write_callback_);
    this->write_callback_ = {};
    if (callback)
      callback(false);
  }
}

}  // namespace esphome::ccp

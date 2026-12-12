#pragma once

#include "esphome/core/component.h"
#include "esphome/core/helpers.h"
#include "esphome/components/binary_sensor/binary_sensor.h"
#include "esphome/components/uart/uart.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace esphome {
namespace econet {

// MSG_HEADER_SIZE (14) + max uint8_t payload len (255) + MSG_CRC_SIZE (2) = 271 bytes.
// 300 provides a safe margin for protocol overhead.
static const size_t MAX_MESSAGE_SIZE = 300;
// The request packet payload is limited to 255 bytes. The payload consists of
// 2 bytes of overhead (class + property) and 10 bytes per object (2-byte prefix + 8-byte name).
// (255 - 2) / 10 = 25.3, so 25 is the safe maximum number of objects per request.
static const uint8_t MAX_OBJECTS_PER_REQUEST = 25;
static const uint8_t MAX_REQUEST_MODS = 16;
static const uint8_t OBJ_NAME_SIZE = 8;
static const uint32_t DEFAULT_UPDATE_INTERVAL_MILLIS = 30000;
static const uint32_t MIN_REQUEST_DELAY_MILLIS = 100;

// Wire object names are fixed 8-byte ASCII identifiers. Storing them inline avoids heap
// allocations across listener tables, datapoint caches, and per-packet read tracking.
struct DatapointName {
  char str[OBJ_NAME_SIZE + 1]{};

  constexpr DatapointName() = default;
  DatapointName(const char *s, size_t len) {
    if (s == nullptr) {
      return;
    }
    size_t n = std::min(len, static_cast<size_t>(OBJ_NAME_SIZE));
    size_t out = 0;
    for (size_t i = 0; i < n; i++) {
      if (s[i] != '\0') {
        this->str[out++] = s[i];
      }
    }
  }
  DatapointName(const char *s) : DatapointName(s, s != nullptr ? strlen(s) : 0) {}
  DatapointName(const std::string &s) : DatapointName(s.data(), s.size()) {}

  const char *c_str() const { return this->str; }
  bool empty() const { return this->str[0] == '\0'; }
  size_t size() const { return strlen(this->str); }
  size_t length() const { return strlen(this->str); }
  char operator[](size_t i) const { return this->str[i]; }

  friend bool operator==(const DatapointName &lhs, const DatapointName &rhs) {
    return memcmp(lhs.str, rhs.str, OBJ_NAME_SIZE) == 0;
  }
  friend bool operator!=(const DatapointName &lhs, const DatapointName &rhs) { return !(lhs == rhs); }
};

struct ReadRequest {
  StaticVector<DatapointName, MAX_OBJECTS_PER_REQUEST> obj_names;
  uint32_t dst_adr{0};
  uint32_t src_adr{0};
  uint32_t timestamp{0};
  uint8_t type{0};
  int8_t request_mod{-1};
  bool request_mod_continuation{false};
  bool awaiting_res{false};
  bool from_us{false};

  void clear() {
    this->awaiting_res = false;
    this->from_us = false;
    this->request_mod = -1;
    this->request_mod_continuation = false;
  }
};

struct EconetDatapointID {
  DatapointName name;
  uint32_t address{0};
};
inline bool operator==(const EconetDatapointID &lhs, const EconetDatapointID &rhs) {
  return lhs.name == rhs.name && lhs.address == rhs.address;
}

enum class EconetDatapointType : uint8_t {
  FLOAT = 0,
  TEXT = 1,
  ENUM_TEXT = 2,
  ENUM_NUM = 3,
  RAW = 4,
  UNSUPPORTED = 21,
};

struct EconetDatapoint {
  std::vector<uint8_t> value_raw;
  std::string value_string;
  union {
    float value_float;
    uint8_t value_enum;
  };
  EconetDatapointType type{EconetDatapointType::FLOAT};
  // False on locally synthesized ENUM_TEXT writes, where only the numeric enum id is known.
  bool has_enum_text{true};
};
inline bool operator==(const EconetDatapoint &lhs, const EconetDatapoint &rhs) {
  if (lhs.type != rhs.type) {
    return false;
  }
  switch (lhs.type) {
    case EconetDatapointType::FLOAT:
    case EconetDatapointType::ENUM_NUM:
      return lhs.value_float == rhs.value_float || (std::isnan(lhs.value_float) && std::isnan(rhs.value_float));
    case EconetDatapointType::TEXT:
      return lhs.value_string == rhs.value_string;
    case EconetDatapointType::ENUM_TEXT:
      return lhs.value_enum == rhs.value_enum;
    case EconetDatapointType::RAW:
      return lhs.value_raw == rhs.value_raw;
    case EconetDatapointType::UNSUPPORTED:
      return true;
  }
  return false;
}

using DatapointCallback = Callback<void(const EconetDatapoint &)>;

struct EconetDatapointListener {
  EconetDatapointID datapoint_id;
  DatapointCallback on_datapoint;
  // Notify on every response rather than only when the value differs from the previous one.
  bool publish_unchanged{false};
  // Also notify when an ENUM_TEXT datapoint's text label arrives or changes for the same enum id.
  bool notify_enum_text{false};
};

struct DatapointEntry {
  EconetDatapointID id;
  EconetDatapoint data;
  bool from_mcu{false};
};

// Identification datapoints (HRHEEMID, HWELL_ID) carry two fixed-width 24-character fields --
// model and serial number, or the two software versions. Splits `payload` into those two fields,
// with the padding trimmed. The pair is not always at the same offset: some hardware prefixes it
// with extra header bytes, so rather than hardcoding an offset we look for the first long run of
// printable characters. Returns false and leaves the outputs untouched when there is no such pair.
bool extract_id_fields(const std::vector<uint8_t> &payload, std::string *first, std::string *second);

class Econet : public Component, public uart::UARTDevice {
 public:
  Econet() { this->request_mod_update_interval_millis_.fill(DEFAULT_UPDATE_INTERVAL_MILLIS); }

  void setup() override;
  void loop() override;
  void dump_config() override;

  void set_src_address(uint32_t address) { this->src_adr_ = address; }
  void set_dst_address(uint32_t address) {
    this->dst_adr_ = address;
    this->dst_adr_answered_ = false;
    this->dst_adr_read_requested_ = false;
    this->rx_valid_from_dst_ = false;
  }
  void add_request_mod_address(uint8_t mod, uint32_t address) {
    if (mod < MAX_REQUEST_MODS) {
      this->request_mod_addresses_[mod] = address;
    }
  }
  void add_request_mod_update_interval(uint8_t mod, uint32_t interval) {
    if (mod >= MAX_REQUEST_MODS) {
      return;
    }
    this->request_mod_interval_override_mask_ |= static_cast<uint16_t>(1U << mod);
    this->request_mod_update_interval_millis_[mod] = interval;
    this->update_intervals_();
  }
  void set_update_interval(uint32_t interval_millis) {
    this->update_interval_millis_ = interval_millis;
    this->update_intervals_();
  }
  void set_mcu_connected_timeout(uint32_t timeout) { this->mcu_connected_timeout_ = timeout; }
  void set_mcu_connected_binary_sensor(binary_sensor::BinarySensor *sensor) {
    this->mcu_connected_binary_sensor_ = sensor;
  }
  void set_flow_control_pin(GPIOPin *flow_control_pin) { this->flow_control_pin_ = flow_control_pin; }

  void set_float_datapoint_value(const DatapointName &datapoint_id, float value, uint32_t address = 0);
  void set_enum_datapoint_value(const DatapointName &datapoint_id, uint8_t value, uint32_t address = 0);

  template<typename F>
  void register_listener(const DatapointName &datapoint_id, int8_t request_mod, bool request_once, F &&func,
                         bool is_raw_datapoint = false, uint32_t src_adr = 0, bool run_existing = true,
                         bool publish_unchanged = false, bool notify_enum_text = false) {
    this->register_listener_(datapoint_id, request_mod, request_once, DatapointCallback::create(std::forward<F>(func)),
                             is_raw_datapoint, src_adr, run_existing, publish_unchanged, notify_enum_text);
  }

  template<typename F> void add_on_batch_complete_callback(F &&cb) {
    this->batch_complete_callbacks_.add(std::forward<F>(cb));
  }
  bool is_in_batch_response() const { return this->batch_response_depth_ > 0; }

  std::map<std::string, std::string> homeassistant_read(const std::string &datapoint_id, uint32_t address = 0);
  void homeassistant_write(const std::string &datapoint_id, uint8_t value, uint32_t address = 0);
  void homeassistant_write(const std::string &datapoint_id, float value, uint32_t address = 0);

 protected:
  struct ServiceReadRequest {
    EconetDatapointID id;
    bool force_raw{false};
  };

  struct PendingWrite {
    EconetDatapointID id;
    float value{0};
    EconetDatapointType type{EconetDatapointType::FLOAT};
  };

  void register_listener_(const DatapointName &datapoint_id, int8_t request_mod, bool request_once,
                          DatapointCallback callback, bool is_raw_datapoint, uint32_t src_adr, bool run_existing,
                          bool publish_unchanged, bool notify_enum_text);

  void set_datapoint_(const EconetDatapointID &datapoint_id, const EconetDatapoint &value);
  void send_datapoint_(const EconetDatapointID &datapoint_id, const EconetDatapoint &value, bool from_mcu = true);

  void make_request_();
  void read_buffer_(int bytes_available);
  void advance_to_next_sync_();
  void drain_rx_frames_(bool timeout_flush);
  void parse_message_(const uint8_t *b, bool is_tx);
  bool parse_rx_frame_(size_t frame_len);
  void handle_response_(const EconetDatapointID &datapoint_id, const uint8_t *p, uint8_t len, bool is_class1 = false);
  // Warns about a read request issued while the previous one is still unanswered, rate limited,
  // and adds an RX-aware hint about the usual causes while no read has ever been answered.
  void log_unanswered_read_();
  void log_rx_crc_error_();
  void log_rx_partial_timeout_(size_t bytes);
  void mark_mcu_connected_();
  void mark_our_read_answered_(uint32_t src_adr, int8_t answered_mod, bool answered_continuation);

  void transmit_message_(uint8_t command, const uint8_t *data, size_t len, uint32_t dst_adr = 0, uint32_t src_adr = 0,
                         int8_t request_mod = -1, bool request_mod_continuation = false);
  void request_strings_();
  bool is_request_once_(const DatapointName &name, uint32_t address) const;
  bool is_raw_datapoint_(const DatapointName &name, uint32_t address) const;
  bool is_cached_from_mcu_(const DatapointName &name, uint32_t address) const;
  bool is_cached_unsupported_(const DatapointName &name, uint32_t address) const;
  void clear_unsupported_datapoints_();
  void write_value_(const DatapointName &object, EconetDatapointType type, float value, uint32_t address = 0);

  void update_min_read_delay_() {
    if (this->request_mods_.empty()) {
      this->min_update_interval_millis_ = this->update_interval_millis_;
      return;
    }
    uint32_t min_interval = this->request_mod_update_interval_millis_[this->request_mods_[0]];
    for (size_t i = 1; i < this->request_mods_.size(); i++) {
      min_interval = std::min(min_interval, this->request_mod_update_interval_millis_[this->request_mods_[i]]);
    }
    this->min_update_interval_millis_ = min_interval;
    this->min_delay_between_read_requests_ =
        std::max(this->min_update_interval_millis_ / static_cast<uint32_t>(this->request_mods_.size()),
                 MIN_REQUEST_DELAY_MILLIS);
  }

  void update_intervals_() {
    for (uint8_t i = 0; i < MAX_REQUEST_MODS; i++) {
      if ((this->request_mod_interval_override_mask_ & (1U << i)) == 0) {
        this->request_mod_update_interval_millis_[i] = this->update_interval_millis_;
      }
    }
    this->update_min_read_delay_();
  }

  // Member variables - ordered for packing
  ReadRequest read_req_{};
  std::vector<EconetDatapointListener> listeners_;
  CallbackManager<void()> batch_complete_callbacks_;
  std::array<uint32_t, MAX_REQUEST_MODS> request_mod_addresses_{};
  std::array<uint32_t, MAX_REQUEST_MODS> request_mod_update_interval_millis_{};
  std::array<std::vector<DatapointName>, MAX_REQUEST_MODS> request_datapoint_ids_;
  std::array<uint32_t, MAX_REQUEST_MODS> request_mod_last_requested_{};
  std::array<size_t, MAX_REQUEST_MODS> request_mod_offset_{};
  std::array<bool, MAX_REQUEST_MODS> request_mod_requested_{};
  std::vector<uint8_t> request_mods_;
  std::vector<EconetDatapointID> raw_datapoint_ids_;
  std::vector<EconetDatapointID> request_once_datapoint_ids_;
  std::vector<EconetDatapointID> periodic_datapoint_ids_;
  std::vector<DatapointEntry> datapoints_;
  std::vector<PendingWrite> pending_writes_;
  std::vector<ServiceReadRequest> datapoint_ids_for_read_service_;
  StaticVector<uint8_t, MAX_MESSAGE_SIZE> rx_message_;

  // State for a synchronous homeassistant_read() call in progress.
  EconetDatapointID pending_read_id_{};
  EconetDatapoint pending_read_result_{};

  // Read requests issued while the previous one was still unanswered, reset on every answer.
  uint32_t unanswered_reads_{0};
  uint32_t last_unanswered_read_log_{0};

  // Pre-first-answer RX diagnostics used by log_unanswered_read_() to narrow down wiring/config faults.
  uint32_t rx_bytes_{0};
  uint32_t rx_echo_bytes_{0};
  uint32_t rx_self_echoes_{0};
  uint32_t rx_valid_frames_{0};
  uint32_t last_rx_src_adr_{0};
  uint32_t rx_crc_errors_{0};
  uint32_t rx_crc_errors_since_log_{0};
  uint32_t last_crc_error_log_{0};
  uint32_t rx_timeout_errors_{0};
  uint32_t rx_timeout_errors_since_log_{0};
  uint32_t last_timeout_error_log_{0};

  // Pointers
  binary_sensor::BinarySensor *mcu_connected_binary_sensor_{nullptr};
  GPIOPin *flow_control_pin_{nullptr};

  // 4-byte types
  uint32_t update_interval_millis_{DEFAULT_UPDATE_INTERVAL_MILLIS};
  uint32_t mcu_connected_timeout_{DEFAULT_UPDATE_INTERVAL_MILLIS * 4};
  uint32_t min_update_interval_millis_{DEFAULT_UPDATE_INTERVAL_MILLIS};
  uint32_t min_delay_between_read_requests_{DEFAULT_UPDATE_INTERVAL_MILLIS};
  uint32_t loop_now_{0};
  uint32_t last_request_{0};
  uint32_t last_read_request_{0};
  uint32_t last_read_data_{0};
  uint32_t last_valid_read_{0};
  uint32_t dst_adr_last_read_request_{0};
  uint32_t src_adr_{0};
  uint32_t dst_adr_{0};
  uint32_t read_req_seq_{0};
  size_t next_request_mod_index_{0};

  // 2-byte types
  uint16_t request_mod_interval_override_mask_{0};
  uint16_t last_tx_crc_{0};
  uint16_t last_tx_len_{0};

  // 1-byte types
  bool mcu_connected_{false};
  // Whether the MCU has answered at least one read request since boot. Distinguishes a busy MCU
  // from a setup that has never worked, which need very different advice.
  bool mcu_answers_reads_{false};
  bool dst_adr_answered_{false};
  bool dst_adr_read_requested_{false};
  bool rx_valid_from_dst_{false};
  bool our_read_awaiting_res_{false};
  bool awaiting_tx_echo_{false};
  bool has_read_requested_{false};
  bool first_boot_retry_done_{false};
  bool pending_read_active_{false};
  bool pending_read_received_{false};
  uint8_t batch_response_depth_{0};
};

class EconetClient {
 public:
  void set_econet_parent(Econet *parent) { this->parent_ = parent; }
  void set_request_mod(int8_t request_mod) { this->request_mod_ = request_mod; }
  void set_request_once(bool request_once) { this->request_once_ = request_once; }
  void set_src_adr(uint32_t src_adr) { this->src_adr_ = src_adr; }

 protected:
  void dump_client_config_(const char *tag) const;

  Econet *parent_{nullptr};
  uint32_t src_adr_{0};
  int8_t request_mod_{0};
  bool request_once_{false};
};

}  // namespace econet
}  // namespace esphome

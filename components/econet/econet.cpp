#include "econet.h"
#include "esphome/core/alloc_helpers.h"
#include "esphome/core/application.h"
#include "esphome/core/log.h"

#include <cinttypes>
#include <algorithm>
#include <cstring>

namespace esphome {
namespace econet {

ESPHOME_LOG_TAG(TAG, "econet");

static const uint32_t RECEIVE_TIMEOUT = 100;
// Self-echo arrives immediately over half-duplex RS-485 while TX is flushing, but a brief
// main-loop stall (e.g. Wi-Fi/API) can delay draining the UART RX FIFO past RECEIVE_TIMEOUT.
// Keep the echo window wide enough that a queued self-echo is not misparsed as a third-party
// frame (which would clobber read_req_.from_us before the real ACK is drained). Matching still
// requires exact src_adr, frame length, and CRC-16, and any valid RX frame clears awaiting_tx_echo_.
static const uint32_t TX_ECHO_TIMEOUT = 500;
static const uint32_t REQUEST_DELAY = MIN_REQUEST_DELAY_MILLIS;
// Maximum time to hold pending writes or subsequent reads while awaiting an ACK to an in-flight read.
static const uint32_t READ_RESPONSE_TIMEOUT = 250;
// Minimum elapsed time after an unanswered read to dst_address before a ClssType=9 announcement
// from another device may replace dst_address. Must exceed READ_RESPONSE_TIMEOUT so a slow-responding
// appliance is not hijacked before its ACK arrives.
static const uint32_t CLSS9_UNANSWERED_READ_TIMEOUT = READ_RESPONSE_TIMEOUT * 2;
// Allow a single fast retry of the initial boot read (commonly dropped during ESP8266 WiFi startup)
// before falling back to min_delay_between_read_requests_. Must exceed CLSS9_UNANSWERED_READ_TIMEOUT.
static const uint32_t FIRST_BOOT_RETRY_DELAY = 1000;

// A silent bus produces one unanswered read per update interval, forever. Log the first few at
// full rate so a transient stall is still visible, then back off to one message per interval so
// the warning cannot drown out the rest of the log. Wait for at least two consecutive unanswered
// reads before printing the wiring hint so a single dropped boot packet does not trigger a false alarm.
static const uint32_t UNANSWERED_READS_BEFORE_WIRING_HINT = 2;
static const uint32_t UNANSWERED_READS_BEFORE_BACKOFF = 3;
static const uint32_t UNANSWERED_READ_LOG_INTERVAL = 60000;

// Backoff for repeated CRC errors and partial-frame timeouts (e.g. swapped A/B or floating bus)
// so wiring faults stay visible without flooding the log.
static const uint32_t RX_ERROR_LOGS_BEFORE_BACKOFF = 3;
static const uint32_t RX_ERROR_LOG_INTERVAL = 60000;

static void add_saturating(uint32_t &counter, uint32_t delta) {
  counter = (UINT32_MAX - counter < delta) ? UINT32_MAX : (counter + delta);
}

static const uint8_t DST_ADR_POS = 0;
static const uint8_t SRC_ADR_POS = 5;
static const uint8_t LEN_POS = 10;
static const uint8_t LEN_HI_POS = 11;
static const uint8_t COMMAND_POS = 13;

static const uint8_t OBJ_NAME_POS = 6;
static const uint8_t WRITE_DATA_POS = OBJ_NAME_POS + OBJ_NAME_SIZE;
static const uint8_t FLOAT_SIZE = sizeof(float);
static const uint8_t ENUM_NUM_STEP_SIZE = sizeof(uint16_t);
// Class 2 responses strip the 8-byte min/max float range from Class 1 PropType=1 responses.
static const uint8_t CLASS2_HEADER_SIZE = 3;
static const uint8_t CLASS1_HEADER_SIZE = 11;

static const uint8_t MSG_HEADER_SIZE = 14;
static const uint8_t MSG_CRC_SIZE = 2;
static const size_t MAX_FRAME_SIZE = MSG_HEADER_SIZE + UINT8_MAX + MSG_CRC_SIZE;

// Keep hex formatting buffers out of parse_message_(), handle_response_(), and dump_config()
// stack frames so normal execution and nested callbacks do not carry ~800 B scratch buffers.
[[gnu::noinline]] static void log_raw_config(const char *name, uint32_t address, const std::vector<uint8_t> &raw) {
  char hex_buf[format_hex_pretty_size(UINT8_MAX)];
  ESP_LOGCONFIG(TAG, "  Datapoint %s (0x%lx): raw value (value: %s)", name, (unsigned long) address,
                format_hex_pretty_to(hex_buf, raw, '.'));
  (void) name;
  (void) address;
  (void) raw;
  (void) hex_buf;
}

[[gnu::noinline]] static void log_unsupported_text_write(const char *item_name, const uint8_t *pdata,
                                                         uint8_t data_len) {
  char hex_buf[format_hex_pretty_size(UINT8_MAX)];
  ESP_LOGW(TAG, "(Please file an issue with the following line to add support for TEXT)");
  ESP_LOGW(TAG, "  %s: %s", item_name, format_hex_pretty_to(hex_buf, pdata, data_len, '.'));
  (void) item_name;
  (void) pdata;
  (void) data_len;
  (void) hex_buf;
}

#if ESPHOME_LOG_LEVEL >= ESPHOME_LOG_LEVEL_VERBOSE
[[gnu::noinline]] static void log_verbose_frame(bool is_tx, const uint8_t *b, uint32_t dst_adr, uint32_t src_adr,
                                                uint8_t command, const uint8_t *pdata, uint8_t data_len) {
  char hex_buf[format_hex_pretty_size(MAX_FRAME_SIZE)];
  ESP_LOGV(TAG, "%s %s", is_tx ? ">>>" : "<<<",
           format_hex_pretty_to(hex_buf, b, MSG_HEADER_SIZE + data_len + MSG_CRC_SIZE, '.'));
  ESP_LOGV(TAG, "  Dst Adr : 0x%lx", (unsigned long) dst_adr);
  ESP_LOGV(TAG, "  Src Adr : 0x%lx", (unsigned long) src_adr);
  ESP_LOGV(TAG, "  Command : %d", command);
  if (data_len > 0) {
    ESP_LOGV(TAG, "  Data    : %s", format_hex_pretty_to(hex_buf, pdata, data_len, '.'));
  }
}

[[gnu::noinline]] static void log_verbose_named_hex(const char *name, const char *sep, const uint8_t *data,
                                                    size_t len) {
  char hex_buf[format_hex_pretty_size(UINT8_MAX)];
  ESP_LOGV(TAG, "  %s%s%s", name, sep, format_hex_pretty_to(hex_buf, data, len, '.'));
}
#endif

static const uint8_t ACK = 6;
static const uint8_t NAK = 21;            // 0x15
static const uint8_t READ_COMMAND = 30;   // 0x1E
static const uint8_t WRITE_COMMAND = 31;  // 0x1F

static const int MAX_READ_SIZE = 256;

// Converts 4 bytes (FLOAT_SIZE) in big-endian to float
float bytes_to_float(const uint8_t *b) {
  uint32_t val = (static_cast<uint32_t>(b[0]) << 24) | (static_cast<uint32_t>(b[1]) << 16) |
                 (static_cast<uint32_t>(b[2]) << 8) | static_cast<uint32_t>(b[3]);
  float result;
  memcpy(&result, &val, sizeof(result));
  return result;
}

uint32_t float_to_uint32(float f) {
  uint32_t fbits = 0;
  memcpy(&fbits, &f, sizeof fbits);
  return fbits;
}

// Converts 4 bytes to an address
uint32_t bytes_to_address(const uint8_t *b) { return ((b[0] & 0x7f) << 24) + (b[1] << 16) + (b[2] << 8) + b[3]; }

// Reverse of bytes_to_address
template<size_t N> void address_to_bytes(uint32_t adr, StaticVector<uint8_t, N> *data) {
  data->push_back(0x80);
  data->push_back(adr >> 16);
  data->push_back(adr >> 8);
  data->push_back(adr);
  data->push_back(0);
}

// Extracts fixed-width OBJ_NAME_SIZE names in pdata separated by 0x00, 0x00
void extract_obj_names(const uint8_t *pdata, uint8_t data_len,
                       StaticVector<DatapointName, MAX_OBJECTS_PER_REQUEST> *obj_names) {
  size_t pos = 4;
  while (pos < data_len && obj_names->size() < MAX_OBJECTS_PER_REQUEST) {
    const size_t name_len = std::min(static_cast<size_t>(OBJ_NAME_SIZE), static_cast<size_t>(data_len) - pos);
    obj_names->push_back(DatapointName(reinterpret_cast<const char *>(pdata + pos), name_len));
    pos += name_len + 2;
  }
}

// Reverse of extract_obj_names
void join_obj_names(const StaticVector<const DatapointName *, MAX_OBJECTS_PER_REQUEST> &objects,
                    StaticVector<uint8_t, MAX_MESSAGE_SIZE> *data) {
  for (const auto *name_ptr : objects) {
    const DatapointName &name = *name_ptr;
    data->push_back(0);
    data->push_back(0);
    for (size_t j = 0; j < OBJ_NAME_SIZE; j++) {
      data->push_back(static_cast<uint8_t>(name[j]));
    }
  }
}

std::string trim_trailing_whitespace(const char *p, uint8_t len) {
  const char *endp = p + len;
  while (endp > p && (endp[-1] == ' ' || endp[-1] == '\0')) {
    --endp;
  }
  return std::string(p, endp);
}

// See extract_id_fields() in econet.h.
static const size_t ID_FIELD_SIZE = 24;
// The two fields have never been seen to start before this offset, so don't look earlier.
static const size_t MIN_ID_FIELD_OFFSET = 4;
// A run of printable characters at least this long is taken to be the start of the first field
// rather than part of the header in front of it.
static const size_t MIN_ID_FIELD_RUN = 8;

bool extract_id_fields(const std::vector<uint8_t> &payload, std::string *first, std::string *second) {
  size_t start = 0;
  size_t run = 0;
  for (size_t i = MIN_ID_FIELD_OFFSET; i < payload.size() && run < MIN_ID_FIELD_RUN; i++) {
    const uint8_t c = payload[i];
    if (c > ' ' && c < 0x7F) {
      if (run == 0) {
        start = i;
      }
      run++;
    } else {
      run = 0;
    }
  }
  if (run < MIN_ID_FIELD_RUN || payload.size() < start + 2 * ID_FIELD_SIZE) {
    return false;
  }
  const char *p = (const char *) payload.data() + start;
  *first = trim_trailing_whitespace(p, ID_FIELD_SIZE);
  *second = trim_trailing_whitespace(p + ID_FIELD_SIZE, ID_FIELD_SIZE);
  return true;
}

void Econet::setup() {
  if (this->flow_control_pin_ != nullptr) {
    this->flow_control_pin_->setup();
  }
  if (this->mcu_connected_binary_sensor_ != nullptr) {
    // Publish the initial disconnected state so the entity doesn't stay unknown until the
    // first message arrives -- which never happens if the MCU is not wired up correctly.
    this->mcu_connected_binary_sensor_->publish_initial_state(this->mcu_connected_);
  }
}

void Econet::dump_config() {
  ESP_LOGCONFIG(TAG, "Econet:");
  ESP_LOGCONFIG(TAG, "  Src Address: 0x%lx", (unsigned long) this->src_adr_);
  if (this->dst_adr_ != 0) {
    ESP_LOGCONFIG(TAG, "  Dst Address: 0x%lx", (unsigned long) this->dst_adr_);
  }
  ESP_LOGCONFIG(TAG, "  Update Interval: %" PRIu32 " ms", this->update_interval_millis_);
  ESP_LOGCONFIG(TAG, "  MCU Connected Timeout: %" PRIu32 " ms", this->mcu_connected_timeout_);
  LOG_PIN("  Flow Control Pin: ", this->flow_control_pin_);
  LOG_BINARY_SENSOR("  ", "MCU Connected", this->mcu_connected_binary_sensor_);
  for (uint8_t mod = 0; mod < MAX_REQUEST_MODS; mod++) {
    if ((this->request_mod_interval_override_mask_ & (1U << mod)) != 0 || this->request_mod_addresses_[mod] != 0) {
      ESP_LOGCONFIG(TAG, "  Request Mod %u: interval=%" PRIu32 " ms, dst_address=0x%lx", mod,
                    this->request_mod_update_interval_millis_[mod],
                    (unsigned long) (this->request_mod_addresses_[mod] != 0 ? this->request_mod_addresses_[mod]
                                                                            : this->dst_adr_));
    }
  }
  for (const auto &entry : this->datapoints_) {
    switch (entry.data.type) {
      case EconetDatapointType::FLOAT:
        ESP_LOGCONFIG(TAG, "  Datapoint %s (0x%lx): float value (value: %f)", entry.id.name.c_str(),
                      (unsigned long) entry.id.address, entry.data.value_float);
        break;
      case EconetDatapointType::TEXT:
        ESP_LOGCONFIG(TAG, "  Datapoint %s (0x%lx): text value (value: %s)", entry.id.name.c_str(),
                      (unsigned long) entry.id.address, entry.data.value_string.c_str());
        break;
      case EconetDatapointType::ENUM_TEXT:
        ESP_LOGCONFIG(TAG, "  Datapoint %s (0x%lx): enum value (value: %u : %s)", entry.id.name.c_str(),
                      (unsigned long) entry.id.address, entry.data.value_enum, entry.data.value_string.c_str());
        break;
      case EconetDatapointType::ENUM_NUM:
        ESP_LOGCONFIG(TAG, "  Datapoint %s (0x%lx): enum_num value (value: %f)", entry.id.name.c_str(),
                      (unsigned long) entry.id.address, entry.data.value_float);
        break;
      case EconetDatapointType::RAW:
        log_raw_config(entry.id.name.c_str(), entry.id.address, entry.data.value_raw);
        break;
      case EconetDatapointType::UNSUPPORTED:
        ESP_LOGCONFIG(TAG, "  Datapoint %s (0x%lx): UNSUPPORTED", entry.id.name.c_str(),
                      (unsigned long) entry.id.address);
        break;
    }
  }
}

void EconetClient::dump_client_config_(const char *tag) const {
  if (this->request_mod_ < 0) {
    ESP_LOGCONFIG(tag, "  Request Mod: none");
  } else {
    ESP_LOGCONFIG(tag, "  Request Mod: %d", this->request_mod_);
  }
  if (this->request_once_) {
    ESP_LOGCONFIG(tag, "  Request Once: YES");
  }
  if (this->src_adr_ != 0) {
    ESP_LOGCONFIG(tag, "  Src Address: 0x%lx", (unsigned long) this->src_adr_);
  }
}

// Makes one request: either the first pending write request or a new read request.
void Econet::make_request_() {
  // Avoid colliding on the half-duplex RS-485 bus while an MCU is still preparing an ACK.
  if (this->read_req_.awaiting_res && (this->loop_now_ - this->read_req_.timestamp < READ_RESPONSE_TIMEOUT)) {
    return;
  }

  if (!this->pending_writes_.empty()) {
    const PendingWrite entry = this->pending_writes_.front();
    this->pending_writes_.erase(this->pending_writes_.begin());
    this->write_value_(entry.id.name, entry.type, entry.value, entry.id.address);
    return;
  }

  this->request_strings_();
}

void Econet::mark_mcu_connected_() {
  if (!this->mcu_connected_) {
    ESP_LOGI(TAG, "Data received from MCU. Marking connected.");
    this->mcu_connected_ = true;
    if (this->mcu_connected_binary_sensor_ != nullptr) {
      this->mcu_connected_binary_sensor_->publish_state(this->mcu_connected_);
    }
  }
  this->last_valid_read_ = this->loop_now_;
}

void Econet::log_rx_crc_error_() {
  add_saturating(this->rx_crc_errors_, 1);
  add_saturating(this->rx_crc_errors_since_log_, 1);
  if (this->rx_crc_errors_ > RX_ERROR_LOGS_BEFORE_BACKOFF &&
      this->loop_now_ - this->last_crc_error_log_ < RX_ERROR_LOG_INTERVAL) {
    return;
  }
  this->last_crc_error_log_ = this->loop_now_;
  if (this->rx_crc_errors_since_log_ > 1) {
    ESP_LOGW(TAG, "Ignoring message with incorrect crc (%" PRIu32 " since last log)", this->rx_crc_errors_since_log_);
  } else {
    ESP_LOGW(TAG, "Ignoring message with incorrect crc");
  }
  this->rx_crc_errors_since_log_ = 0;
}

void Econet::log_rx_partial_timeout_(size_t bytes) {
  add_saturating(this->rx_timeout_errors_, 1);
  add_saturating(this->rx_timeout_errors_since_log_, 1);
  if (this->rx_timeout_errors_ > RX_ERROR_LOGS_BEFORE_BACKOFF &&
      this->loop_now_ - this->last_timeout_error_log_ < RX_ERROR_LOG_INTERVAL) {
    return;
  }
  this->last_timeout_error_log_ = this->loop_now_;
  if (this->rx_timeout_errors_since_log_ > 1) {
    ESP_LOGW(TAG, "Ignoring partially received message (%zu bytes) due to timeout (%" PRIu32 " since last log)", bytes,
             this->rx_timeout_errors_since_log_);
  } else {
    ESP_LOGW(TAG, "Ignoring partially received message (%zu bytes) due to timeout", bytes);
  }
  this->rx_timeout_errors_since_log_ = 0;
  (void) bytes;
}

void Econet::log_unanswered_read_() {
  if (this->unanswered_reads_ > UNANSWERED_READS_BEFORE_BACKOFF &&
      this->loop_now_ - this->last_unanswered_read_log_ < UNANSWERED_READ_LOG_INTERVAL) {
    return;
  }
  this->last_unanswered_read_log_ = this->loop_now_;
  ESP_LOGW(TAG, "New read request while waiting for response to previous read request (%" PRIu32 " in a row)",
           this->unanswered_reads_);
  if (!this->mcu_answers_reads_ && this->unanswered_reads_ >= UNANSWERED_READS_BEFORE_WIRING_HINT) {
    // Nothing has ever answered a read, so tailor the setup hint to what UART RX actually observed.
    const uint32_t non_echo_rx_bytes =
        this->rx_bytes_ > this->rx_echo_bytes_ ? this->rx_bytes_ - this->rx_echo_bytes_ : 0;
    // Auto-direction RS-485 transceivers can emit 1-2 stray turnaround bytes right around each
    // TX self-echo; allow that margin before blaming swapped A/B lines.
    const uint32_t turnaround_tolerance =
        this->rx_self_echoes_ > (UINT32_MAX / 2) ? UINT32_MAX : this->rx_self_echoes_ * 2;
    if (this->rx_valid_frames_ > 0) {
      if (this->rx_valid_from_dst_) {
        ESP_LOGW(TAG,
                 "No read request to 0x%lx has ever been answered, but valid EcoNet frames ARE arriving from 0x%lx "
                 "(so RX and A/B polarity look OK). Check that a 120-ohm termination resistor is installed across A "
                 "and B, that flow_control_pin is set if your RS485 module has a DE/RE/EN pin, that tx_pin matches "
                 "your board, and that src_address (0x%lx) matches your appliance.",
                 (unsigned long) this->dst_adr_, (unsigned long) this->dst_adr_, (unsigned long) this->src_adr_);
      } else {
        ESP_LOGW(TAG,
                 "No read request to 0x%lx has ever been answered, but valid EcoNet frames ARE arriving from 0x%lx "
                 "(so RX and A/B polarity look OK). Check that dst_address (0x%lx) matches your appliance (wrong "
                 "package?), that a 120-ohm termination resistor is installed across A and B, that flow_control_pin "
                 "is set if your RS485 module has a DE/RE/EN pin, and that tx_pin matches your board.",
                 (unsigned long) this->dst_adr_, (unsigned long) this->last_rx_src_adr_,
                 (unsigned long) this->dst_adr_);
      }
    } else if (non_echo_rx_bytes > turnaround_tolerance || this->rx_crc_errors_ > 0) {
      if (this->rx_self_echoes_ > 0) {
        ESP_LOGW(TAG,
                 "No read request has ever been answered. Saw own TX echo (UART pins and RS485 transceiver look OK) "
                 "plus %" PRIu32 " other RX bytes (%" PRIu32 " CRC errors) with no valid EcoNet frames. Most likely "
                 "RS485 A and B are swapped, GND (pin 5) is missing, or a 120-ohm termination resistor is needed "
                 "across A and B.",
                 non_echo_rx_bytes, this->rx_crc_errors_);
      } else {
        ESP_LOGW(TAG,
                 "No read request has ever been answered. Received %" PRIu32 " RX bytes (%" PRIu32 " CRC errors) "
                 "but no valid EcoNet frames. Most likely RS485 A and B are swapped, GND (pin 5) is missing, a "
                 "120-ohm termination resistor is needed across A and B, or tx_pin/rx_pin do not match your board.",
                 non_echo_rx_bytes, this->rx_crc_errors_);
      }
    } else if (this->rx_self_echoes_ > 0) {
      ESP_LOGW(TAG,
               "No read request has ever been answered. Saw own TX echo (UART pins and RS485 transceiver look OK), "
               "but nothing received from the appliance. Check RJ11/RJ12 pin numbers (ignore wire colors), RS485 A "
               "and B polarity, GND (pin 5), a 120-ohm termination resistor across A and B, and dst_address (0x%lx).",
               (unsigned long) this->dst_adr_);
    } else {
      ESP_LOGW(TAG,
               "No read request has ever been answered and no bytes have been received on UART RX. Check that tx_pin "
               "and rx_pin match your board, that your RS485 module is powered and wired properly, that "
               "flow_control_pin is set if your module has a DE/RE/EN pin, and that the RJ11/RJ12 cable is connected.");
    }
    (void) non_echo_rx_bytes;
    (void) turnaround_tolerance;
  }
}

void Econet::mark_our_read_answered_(uint32_t src_adr, int8_t answered_mod, bool answered_continuation) {
  const bool first_answer = !this->mcu_answers_reads_;
  const bool had_unanswered = this->unanswered_reads_ > 0;
  this->our_read_awaiting_res_ = false;
  this->unanswered_reads_ = 0;
  this->mcu_answers_reads_ = true;
  this->mark_mcu_connected_();
  if (src_adr == this->dst_adr_) {
    this->dst_adr_answered_ = true;
  }
  if (first_answer && had_unanswered) {
    // If an earlier request_mod (or an earlier slice of a multi-part request_mod) went unanswered
    // on boot, clear its requested state once on the first answered read and restart from index 0
    // so mod 0 retries on the very next poll instead of waiting behind later mods or a full interval.
    bool any_reset = false;
    for (uint8_t mod : this->request_mods_) {
      const bool is_answered = static_cast<int8_t>(mod) == answered_mod;
      if ((!is_answered || answered_continuation) &&
          (this->request_mod_requested_[mod] || this->request_mod_offset_[mod] > 0)) {
        this->request_mod_requested_[mod] = false;
        this->request_mod_offset_[mod] = 0;
        any_reset = true;
      }
    }
    if (any_reset) {
      this->next_request_mod_index_ = 0;
    }
  }
}

bool Econet::parse_rx_frame_(size_t frame_len) {
  const uint8_t *b = this->rx_message_.data();
  const uint32_t dst_adr = bytes_to_address(b + DST_ADR_POS);
  const uint32_t src_adr = bytes_to_address(b + SRC_ADR_POS);
  const uint8_t data_len = b[LEN_POS];
  const uint8_t command = b[COMMAND_POS];
  if (this->awaiting_tx_echo_ && (this->loop_now_ - this->last_request_ > TX_ECHO_TIMEOUT)) {
    this->awaiting_tx_echo_ = false;
  }
  const bool in_echo_window = this->awaiting_tx_echo_ && this->src_adr_ != 0 && src_adr == this->src_adr_;

  const uint16_t crc = static_cast<uint16_t>(b[MSG_HEADER_SIZE + data_len]) |
                       (static_cast<uint16_t>(b[MSG_HEADER_SIZE + data_len + 1]) << 8);
  const uint16_t crc_check = crc16(b, MSG_HEADER_SIZE + data_len, 0);
  if (crc != crc_check) {
    // Only clear awaiting_res if the corrupted frame looks like the expected ACK rather than a
    // corrupted TX self-echo or unrelated bus glitch. Keep awaiting_tx_echo_ intact so a stray
    // prefix byte before our real self-echo does not cause the echo to be parsed as MCU traffic.
    if (!in_echo_window && this->read_req_.awaiting_res && src_adr != this->src_adr_ &&
        src_adr == this->read_req_.dst_adr && dst_adr == this->read_req_.src_adr && command == ACK) {
      this->read_req_.clear();
    }
    this->log_rx_crc_error_();
    return false;
  }

  this->awaiting_tx_echo_ = false;
  const bool is_self_echo = in_echo_window && frame_len == this->last_tx_len_ && crc == this->last_tx_crc_;
  // Copy the validated frame and remove it from rx_message_ before invoking parse_message_() so
  // reentrant callbacks (e.g. calling homeassistant_read()) cannot re-parse it or underflow rx_message_.
  uint8_t frame[MAX_FRAME_SIZE];
  if (!is_self_echo) {
    memcpy(frame, b, frame_len);
  }
  const size_t tail = this->rx_message_.size() - frame_len;
  if (tail > 0) {
    memmove(this->rx_message_.data(), this->rx_message_.data() + frame_len, tail);
  }
  this->rx_message_.resize(tail);

  if (is_self_echo) {
    if (!this->mcu_answers_reads_) {
      add_saturating(this->rx_self_echoes_, 1);
      add_saturating(this->rx_echo_bytes_, static_cast<uint32_t>(frame_len));
    }
    ESP_LOGV(TAG, "Ignoring self-echoed TX frame from 0x%lx", (unsigned long) src_adr);
    return true;
  }
  this->parse_message_(frame, false);
  return true;
}

void Econet::parse_message_(const uint8_t *b, bool is_tx) {
  uint32_t dst_adr = bytes_to_address(b + DST_ADR_POS);
  uint32_t src_adr = bytes_to_address(b + SRC_ADR_POS);
  uint8_t data_len = b[LEN_POS];
  uint8_t command = b[COMMAND_POS];
  const uint8_t *pdata = b + MSG_HEADER_SIZE;

#if ESPHOME_LOG_LEVEL >= ESPHOME_LOG_LEVEL_VERBOSE
  log_verbose_frame(is_tx, b, dst_adr, src_adr, command, pdata, data_len);
#endif

  if (!is_tx) {
    if (!this->mcu_answers_reads_) {
      add_saturating(this->rx_valid_frames_, 1);
      if (src_adr != 0) {
        this->last_rx_src_adr_ = src_adr;
      }
      if (this->dst_adr_ != 0 && src_adr == this->dst_adr_) {
        this->rx_valid_from_dst_ = true;
      }
    }
    // When active periodic polling is configured, require an actual answer to our reads (handled
    // in mark_our_read_answered_()) so one-way RX broadcasts or third-party bus traffic cannot
    // mask a broken TX path. Fall back to passive RX only for pure passive listeners or once
    // request_once-only polling has succeeded and stopped polling.
    const bool passive_rx_counts =
        this->periodic_datapoint_ids_.empty() && (this->request_mods_.empty() || this->mcu_answers_reads_);
    if (passive_rx_counts) {
      this->mark_mcu_connected_();
    }
  }

  // Track Read Requests
  if (command == READ_COMMAND) {
    if (data_len < 2) {
      this->read_req_.clear();
      ESP_LOGD(TAG, "  READ_COMMAND payload too short (data_len=%d)", data_len);
      return;
    }
    uint8_t type = pdata[0] & 0x7F;
    uint8_t prop_type = pdata[1];

    ESP_LOGV(TAG, "  Type    : %hhu", type);
    ESP_LOGV(TAG, "  PropType: %hhu", prop_type);

    if (type != 1 && type != 2) {
      this->read_req_.clear();
      ESP_LOGD(TAG, "  Don't Currently Support This Class Type %hhu", type);
      return;
    }
    if (prop_type != 1) {
      this->read_req_.clear();
      ESP_LOGD(TAG, "  Don't Currently Support This Property Type %hhu", prop_type);
      return;
    }

    if (is_tx && this->our_read_awaiting_res_) {
      this->unanswered_reads_++;
      this->log_unanswered_read_();
    }
    StaticVector<DatapointName, MAX_OBJECTS_PER_REQUEST> obj_names;
    extract_obj_names(pdata, data_len, &obj_names);
    for (const auto &obj_name : obj_names) {
      ESP_LOGV(TAG, "  %s", obj_name.c_str());
    }
    if (!obj_names.empty() && (type == 2 || obj_names.size() == 1)) {
      this->read_req_.dst_adr = dst_adr;
      this->read_req_.src_adr = src_adr;
      this->read_req_.timestamp = this->loop_now_;
      this->read_req_.type = type;
      this->read_req_.request_mod = -1;
      this->read_req_.request_mod_continuation = false;
      this->read_req_.obj_names = obj_names;
      this->read_req_.awaiting_res = true;
      this->read_req_.from_us = is_tx;
      this->read_req_seq_++;
      if (is_tx) {
        this->our_read_awaiting_res_ = true;
        if (dst_adr == this->dst_adr_) {
          this->dst_adr_read_requested_ = true;
          this->dst_adr_last_read_request_ = this->loop_now_;
        }
      }
    } else {
      this->read_req_.clear();
    }

  } else if (command == ACK) {
    if (this->read_req_.dst_adr == src_adr && this->read_req_.src_adr == dst_adr && this->read_req_.awaiting_res) {
      const bool was_our_read = this->read_req_.from_us;
      const uint8_t req_type = this->read_req_.type;
      const int8_t answered_mod = this->read_req_.request_mod;
      const bool answered_continuation = this->read_req_.request_mod_continuation;

      if (req_type == 1 && this->read_req_.obj_names.size() == 1) {
        const DatapointName obj_name = this->read_req_.obj_names[0];
        this->read_req_.clear();
        if (data_len < 1) {
          ESP_LOGD(TAG, "  ACK payload too short for single-object read (data_len=%d)", data_len);
        } else {
          if (was_our_read) {
            this->mark_our_read_answered_(src_adr, answered_mod, answered_continuation);
          }
          this->handle_response_(EconetDatapointID{.name = obj_name, .address = src_adr}, pdata, data_len, true);
        }
      } else if (req_type == 2) {
        // 1st pass to validate response and avoid any buffer over-read
        // We expect: this->read_req_.obj_names.size() sections where each section has 1 byte representing the item_len
        // followed by item_len bytes (see handle_response_).
        int tpos = 0;
        uint8_t item_num = 0;
        while (tpos < data_len) {
          uint8_t item_len = pdata[tpos];
          if (item_len == 0 || tpos + item_len >= data_len) {
            ESP_LOGE(TAG, "Unexpected item length of %d at position %d", item_len, tpos);
            break;
          }
          tpos += item_len + 1;
          item_num++;
        }
        if (item_num != this->read_req_.obj_names.size()) {
          ESP_LOGE(TAG, "We requested %zu objects but we received %d. Ignoring response.",
                   this->read_req_.obj_names.size(), item_num);
          this->read_req_.clear();
        } else {
          // Copy obj_names and clear in-flight read state before invoking callbacks so reentrant calls
          // (e.g. homeassistant_read()) observe a completed read transaction instead of stale state.
          const auto obj_names = this->read_req_.obj_names;
          this->read_req_.clear();
          if (was_our_read) {
            this->mark_our_read_answered_(src_adr, answered_mod, answered_continuation);
          }

          // 2nd pass to handle response
          this->batch_response_depth_++;
          tpos = 0;
          for (size_t i = 0; i < obj_names.size(); i++) {
            if (tpos >= data_len) {
              ESP_LOGE(TAG, "Internal inconsistency between validation pass and response pass, aborting");
              break;
            }
            uint8_t item_len = pdata[tpos];
            this->handle_response_(EconetDatapointID{.name = obj_names[i], .address = src_adr}, pdata + tpos + 1,
                                   item_len);
            tpos += item_len + 1;
          }
          this->batch_response_depth_--;
          if (this->batch_response_depth_ == 0) {
            this->batch_complete_callbacks_.call();
          }
        }
      } else {
        this->read_req_.clear();
      }
    }
  } else if (command == WRITE_COMMAND) {
    this->read_req_.clear();
    if (data_len < 1) {
      ESP_LOGD(TAG, "  WRITE_COMMAND payload too short (data_len=%d)", data_len);
      return;
    }
    uint8_t type = pdata[0] & 0x7F;
    ESP_LOGV(TAG, "  ClssType: %d", type);
    if (type == 1 && data_len >= WRITE_DATA_POS && pdata[1] == 1) {
      char item_name[OBJ_NAME_SIZE + 1];
      memcpy(item_name, pdata + OBJ_NAME_POS, OBJ_NAME_SIZE);
      item_name[OBJ_NAME_SIZE] = '\0';
      switch (EconetDatapointType(pdata[2] & 0x7F)) {
        case EconetDatapointType::FLOAT:
        case EconetDatapointType::ENUM_TEXT:
        case EconetDatapointType::ENUM_NUM:
          if (data_len == WRITE_DATA_POS + FLOAT_SIZE) {
            float item_value = bytes_to_float(pdata + WRITE_DATA_POS);
            ESP_LOGV(TAG, "  %s: %f", item_name, item_value);
          } else {
            ESP_LOGW(TAG, "  %s: Unexpected Write Data Length", item_name);
          }
          break;
        case EconetDatapointType::RAW:
#if ESPHOME_LOG_LEVEL >= ESPHOME_LOG_LEVEL_VERBOSE
          log_verbose_named_hex(item_name, ": ", pdata + WRITE_DATA_POS, data_len - WRITE_DATA_POS);
#endif
          break;
        case EconetDatapointType::TEXT:
          log_unsupported_text_write(item_name, pdata, data_len);
          break;
        case EconetDatapointType::UNSUPPORTED:
          ESP_LOGW(TAG, "  %s: UNSUPPORTED", item_name);
          break;
      }
    } else if (type == 7) {
      if (data_len >= 10) {
        ESP_LOGV(TAG, "  DateTime: %04d/%02d/%02d %02d:%02d:%02d (wday=%u)", pdata[9] | (pdata[8] << 8), pdata[7],
                 pdata[6], pdata[5], pdata[4], pdata[3], pdata[2]);
      }
    } else if (type == 9) {
      const bool dst_adr_unanswered =
          this->dst_adr_ == 0 || (!this->dst_adr_answered_ && this->dst_adr_read_requested_ &&
                                  (this->loop_now_ - this->dst_adr_last_read_request_ > CLSS9_UNANSWERED_READ_TIMEOUT));
      if (src_adr != 0 && this->dst_adr_ != src_adr && dst_adr_unanswered) {
        if (this->dst_adr_ == 0) {
          ESP_LOGW(TAG,
                   "Discovered dst_address 0x%lx from appliance broadcast. File an issue if you see this more than "
                   "once.",
                   (unsigned long) src_adr);
        } else {
          ESP_LOGW(TAG,
                   "Switching dst_address from 0x%lx to 0x%lx (heard appliance broadcast). File an issue if you see "
                   "this more than once.",
                   (unsigned long) this->dst_adr_, (unsigned long) src_adr);
        }
        this->dst_adr_ = src_adr;
        this->rx_valid_from_dst_ = true;
        this->dst_adr_read_requested_ = false;
        for (uint8_t mod : this->request_mods_) {
          if (this->request_mod_addresses_[mod] == 0) {
            this->request_mod_offset_[mod] = 0;
            this->request_mod_requested_[mod] = false;
          }
        }
        this->next_request_mod_index_ = 0;
        this->has_read_requested_ = false;
        this->first_boot_retry_done_ = false;
        this->our_read_awaiting_res_ = false;
        this->unanswered_reads_ = 0;
      }
    }
  } else if (command == NAK) {
    if (data_len >= 1) {
      ESP_LOGD(TAG, "  NAK error code: %u", pdata[0]);
    }
    if (this->read_req_.awaiting_res && this->read_req_.dst_adr == src_adr && this->read_req_.src_adr == dst_adr) {
      const bool was_our_read = this->read_req_.from_us;
      const int8_t answered_mod = this->read_req_.request_mod;
      const bool answered_continuation = this->read_req_.request_mod_continuation;
      const bool matches_pending_read =
          was_our_read && this->pending_read_active_ && this->read_req_.obj_names.size() == 1 &&
          this->read_req_.obj_names[0] == this->pending_read_id_.name && src_adr == this->pending_read_id_.address;
      this->read_req_.clear();
      if (was_our_read) {
        this->mark_our_read_answered_(src_adr, answered_mod, answered_continuation);
      }
      if (matches_pending_read) {
        this->pending_read_result_ = EconetDatapoint{
            .value_raw = {}, .value_string = "", .value_float = 0, .type = EconetDatapointType::UNSUPPORTED};
        this->pending_read_received_ = true;
      }
    } else {
      this->read_req_.clear();
    }
  } else {
    // Any unrecognized command ends the previous read transaction.
    this->read_req_.clear();
  }
}

// len comes from p[-1] (Class 2) or data_len (Class 1). The caller ensures there won't be any buffer over-read.
// type is at p[0]. Supported non-RAW types start with a 3-byte header [type, prio<<4, status] in Class 2 responses,
// or an 11-byte header [type, prio<<4, status, min(4), max(4)] in Class 1 PropType=1 responses.
// For FLOAT it's 4 bytes (big-endian IEEE-754).
// For TEXT it's some predefined number of bytes depending on the requested object padded with trailing whitespace.
// For ENUM_TEXT it's 1 byte for the enum value, followed by one byte for the length of the enum text, and finally
// followed by the bytes of the enum text padded with trailing whitespace.
// For RAW the full payload (including header bytes) is passed through unchanged for existing listener compatibility.
void Econet::handle_response_(const EconetDatapointID &datapoint_id, const uint8_t *p, uint8_t len, bool is_class1) {
  if (datapoint_id.name.empty()) {
    return;
  }
  if (len < 1) {
    ESP_LOGE(TAG, "Response too short for %s", datapoint_id.name.c_str());
    return;
  }
  const uint8_t header_len = is_class1 ? CLASS1_HEADER_SIZE : CLASS2_HEADER_SIZE;
  EconetDatapointType item_type = EconetDatapointType(p[0] & 0x7F);
  switch (item_type) {
    case EconetDatapointType::FLOAT: {
      if (len < header_len + FLOAT_SIZE) {
        ESP_LOGE(TAG, "Expected len of at least %u but was %u for %s", header_len + FLOAT_SIZE, len,
                 datapoint_id.name.c_str());
        return;
      }
      p += header_len;
      len -= header_len;
      if (len != FLOAT_SIZE) {
        ESP_LOGE(TAG, "Expected len of %u but was %u for %s", FLOAT_SIZE, len, datapoint_id.name.c_str());
        return;
      }
      float item_value = bytes_to_float(p);
      ESP_LOGV(TAG, "  %s : %f", datapoint_id.name.c_str(), item_value);
      this->send_datapoint_(
          datapoint_id,
          EconetDatapoint{.value_raw = {}, .value_string = "", .value_float = item_value, .type = item_type});
      return;
    }
    case EconetDatapointType::TEXT: {
      if (len < header_len) {
        ESP_LOGE(TAG, "Expected len of at least %u but was %u for %s", header_len, len, datapoint_id.name.c_str());
        return;
      }
      p += header_len;
      len -= header_len;
      std::string s = trim_trailing_whitespace((const char *) p, len);
      ESP_LOGV(TAG, "  %s : (%s)", datapoint_id.name.c_str(), s.c_str());
      this->send_datapoint_(
          datapoint_id,
          EconetDatapoint{.value_raw = {}, .value_string = std::move(s), .value_float = 0, .type = item_type});
      return;
    }
    case EconetDatapointType::ENUM_TEXT: {
      if (len < header_len + 2) {
        ESP_LOGE(TAG, "Expected len of at least %u but was %u for %s", header_len + 2, len, datapoint_id.name.c_str());
        return;
      }
      p += header_len;
      len -= header_len;
      uint8_t item_value = p[0];
      uint8_t item_text_len = p[1];
      if (item_text_len != len - 2) {
        ESP_LOGE(TAG, "Expected text len of %d but was %d for %s", len - 2, item_text_len, datapoint_id.name.c_str());
        return;
      }
      std::string s = trim_trailing_whitespace((const char *) p + 2, item_text_len);
      ESP_LOGV(TAG, "  %s : %d (%s)", datapoint_id.name.c_str(), item_value, s.c_str());
      this->send_datapoint_(datapoint_id, EconetDatapoint{.value_raw = {},
                                                          .value_string = std::move(s),
                                                          .value_enum = item_value,
                                                          .type = item_type,
                                                          .has_enum_text = true});
      return;
    }
    case EconetDatapointType::ENUM_NUM: {
      if (len < header_len + FLOAT_SIZE + ENUM_NUM_STEP_SIZE) {
        ESP_LOGE(TAG, "Expected len of at least %u but was %u for %s", header_len + FLOAT_SIZE + ENUM_NUM_STEP_SIZE,
                 len, datapoint_id.name.c_str());
        return;
      }
      p += header_len;
      len -= header_len;
      if (len != FLOAT_SIZE + ENUM_NUM_STEP_SIZE) {
        ESP_LOGE(TAG, "Expected len of %u but was %u for %s", FLOAT_SIZE + ENUM_NUM_STEP_SIZE, len,
                 datapoint_id.name.c_str());
        return;
      }
      float item_value = bytes_to_float(p);
      uint16_t step = (static_cast<uint16_t>(p[FLOAT_SIZE]) << 8) | p[FLOAT_SIZE + 1];
      ESP_LOGV(TAG, "  %s : %f (step %u)", datapoint_id.name.c_str(), item_value, step);
      (void) step;
      this->send_datapoint_(
          datapoint_id,
          EconetDatapoint{.value_raw = {}, .value_string = "", .value_float = item_value, .type = item_type});
      return;
    }
    case EconetDatapointType::RAW: {
      std::vector<uint8_t> raw(p, p + len);
#if ESPHOME_LOG_LEVEL >= ESPHOME_LOG_LEVEL_VERBOSE
      if (!raw.empty()) {
        log_verbose_named_hex(datapoint_id.name.c_str(), " : ", raw.data(), raw.size());
      }
#endif
      this->send_datapoint_(
          datapoint_id,
          EconetDatapoint{.value_raw = std::move(raw), .value_string = "", .value_float = 0, .type = item_type});
      return;
    }
    case EconetDatapointType::UNSUPPORTED:
      if (this->is_cached_unsupported_(datapoint_id.name, datapoint_id.address)) {
        ESP_LOGV(TAG, "  %s : UNSUPPORTED", datapoint_id.name.c_str());
      } else {
        ESP_LOGW(TAG, "  %s (0x%lx): UNSUPPORTED (skipping future periodic reads)", datapoint_id.name.c_str(),
                 (unsigned long) datapoint_id.address);
      }
      this->send_datapoint_(datapoint_id,
                            EconetDatapoint{.value_raw = {}, .value_string = "", .value_float = 0, .type = item_type});
      return;
  }
  ESP_LOGW(TAG, "  %s : Unknown datapoint type %u", datapoint_id.name.c_str(), static_cast<uint8_t>(item_type));
}

void Econet::advance_to_next_sync_() {
  size_t next_start = 1;
  while (next_start < this->rx_message_.size()) {
    if (this->rx_message_[next_start] == 0x80 &&
        (next_start + SRC_ADR_POS >= this->rx_message_.size() || this->rx_message_[next_start + SRC_ADR_POS] == 0x80) &&
        (next_start + LEN_HI_POS >= this->rx_message_.size() || this->rx_message_[next_start + LEN_HI_POS] == 0)) {
      break;
    }
    next_start++;
  }
  if (next_start < this->rx_message_.size()) {
    size_t remaining = this->rx_message_.size() - next_start;
    memmove(this->rx_message_.data(), this->rx_message_.data() + next_start, remaining);
    this->rx_message_.resize(remaining);
  } else {
    this->rx_message_.clear();
  }
}

void Econet::drain_rx_frames_(bool timeout_flush) {
  while (!this->rx_message_.empty()) {
    if (this->rx_message_[DST_ADR_POS] != 0x80 ||
        (this->rx_message_.size() > SRC_ADR_POS && this->rx_message_[SRC_ADR_POS] != 0x80) ||
        (this->rx_message_.size() > LEN_HI_POS && this->rx_message_[LEN_HI_POS] != 0)) {
      this->advance_to_next_sync_();
      continue;
    }
    if (this->rx_message_.size() <= LEN_HI_POS) {
      if (timeout_flush) {
        this->rx_message_.clear();
      }
      return;
    }
    const size_t frame_len = MSG_HEADER_SIZE + static_cast<size_t>(this->rx_message_[LEN_POS]) + MSG_CRC_SIZE;
    if (this->rx_message_.size() < frame_len) {
      if (timeout_flush) {
        this->advance_to_next_sync_();
        continue;
      }
      return;
    }
    if (!this->parse_rx_frame_(frame_len)) {
      this->advance_to_next_sync_();
    }
  }
}

void Econet::read_buffer_(int bytes_available) {
  int remaining = std::min(bytes_available, MAX_READ_SIZE);

  while (remaining > 0) {
    // Read directly into rx_message_ (0 B stack buffer) and re-check available() each pass so
    // reentrant callbacks (e.g. homeassistant_read()) keep already-read UART bytes in exact wire
    // FIFO order and cannot cause read_array() to block waiting for drained bytes.
    const int avail = this->available();
    if (avail <= 0) {
      return;
    }
    if (this->rx_message_.size() == MAX_MESSAGE_SIZE) {
      this->advance_to_next_sync_();
    }
    const int space = static_cast<int>(MAX_MESSAGE_SIZE - this->rx_message_.size());
    const int to_read = std::min(remaining, std::min(avail, space));
    if (to_read <= 0) {
      return;
    }
    const size_t old_size = this->rx_message_.size();
    if (!this->read_array(this->rx_message_.data() + old_size, to_read)) {
      return;
    }
    if (!this->mcu_answers_reads_) {
      add_saturating(this->rx_bytes_, static_cast<uint32_t>(to_read));
    }
    this->rx_message_.resize(old_size + static_cast<size_t>(to_read));
    remaining -= to_read;
    this->drain_rx_frames_(false);
  }
}

void Econet::loop() {
  const uint32_t now = millis();
  this->loop_now_ = now;

  if (this->mcu_connected_ && (now - this->last_valid_read_ > this->mcu_connected_timeout_)) {
    ESP_LOGW(TAG, "No data received from MCU within %" PRIu32 "ms. Marking disconnected.",
             this->mcu_connected_timeout_);
    this->mcu_connected_ = false;
    if (this->mcu_connected_binary_sensor_ != nullptr) {
      this->mcu_connected_binary_sensor_->publish_state(this->mcu_connected_);
    }
    // Re-probe previously UNSUPPORTED datapoints once after an MCU disconnect/reconnect
    // (e.g. MCU reboot or firmware update while the ESP remains running).
    this->clear_unsupported_datapoints_();
  }

  if ((now - this->last_read_data_ > RECEIVE_TIMEOUT) && !this->rx_message_.empty()) {
    this->log_rx_partial_timeout_(this->rx_message_.size());
    const uint32_t prev_req_seq = this->read_req_seq_;
    this->drain_rx_frames_(true);
    this->awaiting_tx_echo_ = false;
    if (this->read_req_.awaiting_res && this->read_req_seq_ == prev_req_seq) {
      this->read_req_.clear();
    }
  }

  // Read Everything that is in the buffer
  int bytes_available = this->available();
  if (bytes_available > 0) {
    this->last_read_data_ = now;
    ESP_LOGV(TAG, "Read %d. ms=%" PRIu32, bytes_available, now);
    this->read_buffer_(bytes_available);
    return;
  }

  if (!this->rx_message_.empty()) {
    // Drain any complete frame already buffered in rx_message_ (e.g. when reentered from a
    // listener callback while trailing frames remain queued in rx_message_) before waiting.
    this->drain_rx_frames_(false);
  }
  if (!this->rx_message_.empty()) {
    ESP_LOGV(TAG, "Waiting to fully receive a partially received message");
    return;
  }

  if (now - this->last_request_ <= REQUEST_DELAY || now - this->last_read_data_ <= REQUEST_DELAY) {
    return;
  }

  this->make_request_();
}

void Econet::write_value_(const DatapointName &object, EconetDatapointType type, float value, uint32_t address) {
  if (address == 0) {
    address = this->dst_adr_;
  }
  uint8_t data[WRITE_DATA_POS + FLOAT_SIZE];
  data[0] = 1;
  data[1] = 1;
  data[2] = static_cast<uint8_t>(type);
  data[3] = 1;
  data[4] = 0;
  data[5] = 0;

  for (size_t j = 0; j < OBJ_NAME_SIZE; j++) {
    data[OBJ_NAME_POS + j] = static_cast<uint8_t>(object[j]);
  }

  uint32_t f_to_32 = float_to_uint32(value);
  data[WRITE_DATA_POS + 0] = static_cast<uint8_t>(f_to_32 >> 24);
  data[WRITE_DATA_POS + 1] = static_cast<uint8_t>(f_to_32 >> 16);
  data[WRITE_DATA_POS + 2] = static_cast<uint8_t>(f_to_32 >> 8);
  data[WRITE_DATA_POS + 3] = static_cast<uint8_t>(f_to_32);

  this->transmit_message_(WRITE_COMMAND, data, sizeof(data), address);
}

// A datapoint registered without an explicit src_address (address 0) applies to every device,
// mirroring how send_datapoint_() matches listeners. Lookups pass a resolved destination
// address, so a stored address of 0 is treated as a wildcard.
static bool matches_datapoint_id(const std::vector<EconetDatapointID> &ids, const DatapointName &name,
                                 uint32_t address) {
  for (const auto &id : ids) {
    if (id.name == name && (id.address == 0 || id.address == address)) {
      return true;
    }
  }
  return false;
}

bool Econet::is_request_once_(const DatapointName &name, uint32_t address) const {
  if (address == 0) {
    return false;
  }
  // Resolve stored address 0 to dst_adr_ (rather than wildcarding across all devices) so a
  // mod-0 periodic/request_once listener with src_adr=0 does not bleed into another device's mod.
  auto matches_resolved = [&](const std::vector<EconetDatapointID> &ids) {
    for (const auto &id : ids) {
      const uint32_t resolved = id.address != 0 ? id.address : this->dst_adr_;
      if (id.name == name && resolved == address) {
        return true;
      }
    }
    return false;
  };
  if (matches_resolved(this->periodic_datapoint_ids_)) {
    return false;
  }
  return matches_resolved(this->request_once_datapoint_ids_);
}

bool Econet::is_raw_datapoint_(const DatapointName &name, uint32_t address) const {
  return matches_datapoint_id(this->raw_datapoint_ids_, name, address);
}

bool Econet::is_cached_from_mcu_(const DatapointName &name, uint32_t address) const {
  return std::find_if(this->datapoints_.begin(), this->datapoints_.end(), [&](const DatapointEntry &e) {
           return e.from_mcu && e.id.name == name && e.id.address == address;
         }) != this->datapoints_.end();
}

bool Econet::is_cached_unsupported_(const DatapointName &name, uint32_t address) const {
  return std::find_if(this->datapoints_.begin(), this->datapoints_.end(), [&](const DatapointEntry &e) {
           return e.from_mcu && e.data.type == EconetDatapointType::UNSUPPORTED && e.id.name == name &&
                  e.id.address == address;
         }) != this->datapoints_.end();
}

void Econet::clear_unsupported_datapoints_() {
  this->datapoints_.erase(std::remove_if(this->datapoints_.begin(), this->datapoints_.end(),
                                         [](const DatapointEntry &e) {
                                           return e.from_mcu && e.data.type == EconetDatapointType::UNSUPPORTED;
                                         }),
                          this->datapoints_.end());
}

void Econet::request_strings_() {
  StaticVector<const DatapointName *, MAX_OBJECTS_PER_REQUEST> temp_objects;
  uint32_t dst_adr = this->dst_adr_;

  bool is_service_call = false;
  bool service_force_raw = false;
  int8_t selected_mod = -1;
  bool selected_mod_continuation = false;

  if (!this->datapoint_ids_for_read_service_.empty()) {
    is_service_call = true;
    const auto &entry = this->datapoint_ids_for_read_service_.front();
    dst_adr = entry.id.address;
    service_force_raw = entry.force_raw;

    // Check if we should request this service item
    EconetDatapointID entry_id{.name = entry.id.name, .address = dst_adr};
    bool request_once = !service_force_raw && this->is_request_once_(entry.id.name, dst_adr);
    auto cached_it = std::find_if(this->datapoints_.begin(), this->datapoints_.end(),
                                  [&](const DatapointEntry &e) { return e.from_mcu && e.id == entry_id; });
    bool exists = cached_it != this->datapoints_.end();

    if (!(request_once && exists)) {
      temp_objects.push_back(&entry.id.name);
    } else {
      // Copy before publishing: send_datapoint_() can push_back into datapoints_, which would
      // reallocate and leave a reference into that vector dangling for the rest of the call.
      EconetDatapoint cached = cached_it->data;
      this->send_datapoint_(entry_id, cached);
    }
  } else {
    if (this->request_mods_.empty()) {
      return;
    }

    // Allow immediate initial boot reads and continuation slices of multi-part request_mods
    // while no previous read is still awaiting a response; otherwise enforce the pacing delay.
    bool urgent_periodic_read = !this->has_read_requested_;
    if (!urgent_periodic_read && !this->our_read_awaiting_res_ && !this->read_req_.awaiting_res) {
      for (uint8_t mod : this->request_mods_) {
        if (!this->request_mod_requested_[mod] || this->request_mod_offset_[mod] > 0) {
          urgent_periodic_read = true;
          break;
        }
      }
    }
    const bool allow_first_boot_retry = !this->mcu_answers_reads_ && this->has_read_requested_ &&
                                        this->our_read_awaiting_res_ && this->unanswered_reads_ == 0 &&
                                        !this->first_boot_retry_done_;
    const uint32_t read_delay = allow_first_boot_retry
                                    ? std::min(this->min_delay_between_read_requests_, FIRST_BOOT_RETRY_DELAY)
                                    : this->min_delay_between_read_requests_;
    if (!urgent_periodic_read && this->loop_now_ - this->last_read_request_ < read_delay) {
      return;
    }
    if (allow_first_boot_retry) {
      // The very first boot read went unanswered (commonly dropped during ESP8266 WiFi startup).
      // Reset attempted boot mods once so mod 0 retries at ~1s instead of stalling for 10-30s;
      // subsequent unanswered reads fall back to normal min_delay_between_read_requests_ pacing.
      this->first_boot_retry_done_ = true;
      for (uint8_t mod : this->request_mods_) {
        this->request_mod_requested_[mod] = false;
        this->request_mod_offset_[mod] = 0;
      }
      this->next_request_mod_index_ = 0;
    }

    const size_t mod_count = this->request_mods_.size();
    const size_t start_mod_idx = this->next_request_mod_index_;
    for (size_t step = 0; step < mod_count; step++) {
      const size_t mod_idx = (start_mod_idx + step) % mod_count;
      const uint8_t request_mod = this->request_mods_[mod_idx];
      bool due = !this->request_mod_requested_[request_mod] || this->request_mod_offset_[request_mod] > 0 ||
                 (this->loop_now_ - this->request_mod_last_requested_[request_mod]) >=
                     this->request_mod_update_interval_millis_[request_mod];
      if (!due) {
        continue;
      }

      const auto &datapoint_ids = this->request_datapoint_ids_[request_mod];

      // Resolve the destination for this request_mod up front. An unset (0) request_mod
      // address means "use the component's dst_address", which is the same fallback
      // transmit_message_() applies. Resolving it here keeps the request_once and cache
      // lookups below keyed on the address the response will actually come from.
      dst_adr = this->request_mod_addresses_[request_mod];
      if (dst_adr == 0) {
        dst_adr = this->dst_adr_;
      }
      if (dst_adr == 0) {
        // Wait for ClssType=9 auto-discovery before polling mods without a destination address.
        continue;
      }

      const size_t start_idx = this->request_mod_offset_[request_mod];
      size_t idx = start_idx;
      while (idx < datapoint_ids.size() && temp_objects.size() < MAX_OBJECTS_PER_REQUEST) {
        const auto &id = datapoint_ids[idx];
        if ((this->is_request_once_(id, dst_adr) && this->is_cached_from_mcu_(id, dst_adr)) ||
            this->is_cached_unsupported_(id, dst_adr)) {
          idx++;
          continue;
        }
        if (this->is_raw_datapoint_(id, dst_adr)) {
          if (temp_objects.empty()) {
            temp_objects.push_back(&id);
            idx++;
          }
          // Raw datapoints must be requested individually (Class 1), so stop before or after this item.
          break;
        }
        temp_objects.push_back(&id);
        idx++;
      }

      if (idx < datapoint_ids.size()) {
        this->request_mod_offset_[request_mod] = idx;
        this->next_request_mod_index_ = mod_idx;
      } else {
        this->request_mod_offset_[request_mod] = 0;
        this->request_mod_last_requested_[request_mod] = this->loop_now_;
        this->request_mod_requested_[request_mod] = true;
        this->next_request_mod_index_ = (mod_idx + 1) % mod_count;
      }

      if (temp_objects.empty()) {
        // Every remaining item in this request_mod was already cached as request_once or
        // UNSUPPORTED; check the next due request_mod rather than wasting this loop iteration.
        continue;
      }
      selected_mod = static_cast<int8_t>(request_mod);
      selected_mod_continuation = start_idx > 0;
      break;
    }
  }

  if (temp_objects.empty()) {
    // If it was a service call that we skipped because it already exists, remove it from queue now
    if (is_service_call && !this->datapoint_ids_for_read_service_.empty()) {
      this->datapoint_ids_for_read_service_.erase(this->datapoint_ids_for_read_service_.begin());
    }
    return;
  }

  StaticVector<uint8_t, MAX_MESSAGE_SIZE> data;

  // Read Class
  bool is_raw = (is_service_call && service_force_raw) || this->is_raw_datapoint_(*temp_objects[0], dst_adr);
  if (temp_objects.size() == 1 && is_raw) {
    data.push_back(1);
  } else {
    data.push_back(2);
  }

  // Read Property
  data.push_back(1);

  join_obj_names(temp_objects, &data);

  // If it was a service call, remove it from queue now that we've copied the object name
  if (is_service_call && !this->datapoint_ids_for_read_service_.empty()) {
    this->datapoint_ids_for_read_service_.erase(this->datapoint_ids_for_read_service_.begin());
  }

  this->transmit_message_(READ_COMMAND, data.data(), data.size(), dst_adr, 0, is_service_call ? -1 : selected_mod,
                          !is_service_call && selected_mod_continuation);
  if (!is_service_call) {
    this->has_read_requested_ = true;
  }
  this->last_read_request_ = this->loop_now_;
}

void Econet::transmit_message_(uint8_t command, const uint8_t *data, size_t len, uint32_t dst_adr, uint32_t src_adr,
                               int8_t request_mod, bool request_mod_continuation) {
  if (len > UINT8_MAX) {
    ESP_LOGE(TAG, "Refusing to transmit payload of %zu bytes (max %u)", len, UINT8_MAX);
    return;
  }
  if (dst_adr == 0) {
    dst_adr = this->dst_adr_;
  }
  if (dst_adr == 0) {
    ESP_LOGW(TAG, "Skipping transmit of command %u: dst_address is unknown", command);
    return;
  }
  if (src_adr == 0) {
    src_adr = this->src_adr_;
  }

  StaticVector<uint8_t, MAX_MESSAGE_SIZE> tx_message;

  address_to_bytes(dst_adr, &tx_message);
  address_to_bytes(src_adr, &tx_message);

  tx_message.push_back(len);
  tx_message.push_back(0);
  tx_message.push_back(0);
  tx_message.push_back(command);
  for (size_t i = 0; i < len; i++) {
    tx_message.push_back(data[i]);
  }

  uint16_t crc = crc16(tx_message.data(), tx_message.size(), 0);
  tx_message.push_back(crc);
  tx_message.push_back(crc >> 8);

  this->last_tx_crc_ = crc;
  this->last_tx_len_ = tx_message.size();
  this->awaiting_tx_echo_ = true;

  // Parse and log the outgoing frame before write_array() while the RS-485 bus is still idle so
  // VERBOSE/unanswered-read TCP/serial log output cannot delay RX servicing while the appliance replies.
  this->parse_message_(tx_message.data(), true);
  if (this->read_req_.awaiting_res && this->read_req_.from_us) {
    this->read_req_.request_mod = request_mod;
    this->read_req_.request_mod_continuation = request_mod_continuation;
  }

  if (this->flow_control_pin_ != nullptr) {
    this->flow_control_pin_->digital_write(true);
  }

  this->write_array(tx_message.data(), tx_message.size());
  this->flush();

  if (this->flow_control_pin_ != nullptr) {
    this->flow_control_pin_->digital_write(false);
  }

  // Refresh loop_now_ after blocking TX/flush (up to ~70ms at 38400 baud) so echo, request-delay,
  // and response-timeout windows are measured from transmission completion rather than loop entry.
  this->loop_now_ = millis();
  this->last_request_ = this->loop_now_;
  if (this->read_req_.awaiting_res && this->read_req_.from_us) {
    this->read_req_.timestamp = this->loop_now_;
    if (this->read_req_.dst_adr == this->dst_adr_) {
      this->dst_adr_last_read_request_ = this->loop_now_;
    }
  }
}

void Econet::set_float_datapoint_value(const DatapointName &datapoint_id, float value, uint32_t address) {
  if (!std::isfinite(value)) {
    ESP_LOGW(TAG, "Refusing to set non-finite float value for datapoint %s", datapoint_id.c_str());
    return;
  }
  ESP_LOGD(TAG, "Setting datapoint %s to %f", datapoint_id.c_str(), value);
  this->set_datapoint_(
      EconetDatapointID{.name = datapoint_id, .address = address},
      EconetDatapoint{.value_raw = {}, .value_string = "", .value_float = value, .type = EconetDatapointType::FLOAT});
}

void Econet::set_enum_datapoint_value(const DatapointName &datapoint_id, uint8_t value, uint32_t address) {
  ESP_LOGD(TAG, "Setting datapoint %s to %u", datapoint_id.c_str(), value);
  this->set_datapoint_(EconetDatapointID{.name = datapoint_id, .address = address},
                       EconetDatapoint{.value_raw = {},
                                       .value_string = "",
                                       .value_enum = value,
                                       .type = EconetDatapointType::ENUM_TEXT,
                                       .has_enum_text = false});
}

void Econet::set_datapoint_(const EconetDatapointID &datapoint_id, const EconetDatapoint &value) {
  if (value.type != EconetDatapointType::FLOAT && value.type != EconetDatapointType::ENUM_TEXT &&
      value.type != EconetDatapointType::ENUM_NUM) {
    ESP_LOGW(TAG, "Unexpected write type %u for datapoint %s", static_cast<uint8_t>(value.type),
             datapoint_id.name.c_str());
    return;
  }
  if ((value.type == EconetDatapointType::FLOAT || value.type == EconetDatapointType::ENUM_NUM) &&
      !std::isfinite(value.value_float)) {
    ESP_LOGW(TAG, "Refusing to queue non-finite float write for datapoint %s", datapoint_id.name.c_str());
    return;
  }
  EconetDatapointID specific = datapoint_id;
  if (specific.address == 0) {
    specific.address = this->dst_adr_;
  }
  if (specific.address == 0) {
    ESP_LOGW(TAG, "Cannot write datapoint %s: dst_address is unknown", datapoint_id.name.c_str());
    return;
  }
  EconetDatapoint resolved_value = value;

  auto specific_it = std::find_if(this->datapoints_.begin(), this->datapoints_.end(),
                                  [&](const DatapointEntry &e) { return e.id == specific; });
  auto pw_it = std::find_if(this->pending_writes_.begin(), this->pending_writes_.end(),
                            [&](const PendingWrite &e) { return e.id == specific; });

  if (specific_it == this->datapoints_.end()) {
    bool is_polled = false;
    for (uint8_t mod : this->request_mods_) {
      uint32_t mod_adr = this->request_mod_addresses_[mod];
      if (mod_adr == 0) {
        mod_adr = this->dst_adr_;
      }
      if (mod_adr == specific.address) {
        const auto &ids = this->request_datapoint_ids_[mod];
        if (std::find(ids.begin(), ids.end(), specific.name) != ids.end()) {
          is_polled = true;
          break;
        }
      }
    }
    if (is_polled) {
      ESP_LOGW(TAG, "Writing datapoint %s before any value for it has been read from the MCU",
               datapoint_id.name.c_str());
    }
  } else {
    const EconetDatapoint &old_value = specific_it->data;
    if (old_value.type == EconetDatapointType::UNSUPPORTED) {
      ESP_LOGW(TAG, "Not writing unsupported datapoint %s", datapoint_id.name.c_str());
      return;
    }
    if (old_value.type != resolved_value.type) {
      // Allow writing ENUM_NUM datapoints through the float write API (matching firmware, which
      // accepts FLOAT or ENUM_NUM wire types with a 4-byte IEEE-754 float payload).
      if (old_value.type == EconetDatapointType::ENUM_NUM && resolved_value.type == EconetDatapointType::FLOAT) {
        resolved_value.type = EconetDatapointType::ENUM_NUM;
      } else {
        ESP_LOGE(TAG, "Attempt to set datapoint %s with incorrect type", datapoint_id.name.c_str());
        return;
      }
    }
    if (specific_it->from_mcu && old_value == resolved_value && pw_it == this->pending_writes_.end()) {
      ESP_LOGV(TAG, "Not setting unchanged value for datapoint %s", datapoint_id.name.c_str());
      return;
    }
    // Preserve the MCU's known text label when re-writing the same enum value.
    if (resolved_value.type == EconetDatapointType::ENUM_TEXT && !resolved_value.has_enum_text &&
        old_value.has_enum_text && old_value.value_enum == resolved_value.value_enum) {
      resolved_value.value_string = old_value.value_string;
      resolved_value.has_enum_text = true;
    }
  }

  const float write_value = resolved_value.type == EconetDatapointType::ENUM_TEXT
                                ? static_cast<float>(resolved_value.value_enum)
                                : resolved_value.value_float;
  if (pw_it != this->pending_writes_.end()) {
    pw_it->value = write_value;
    pw_it->type = resolved_value.type;
  } else {
    this->pending_writes_.push_back(PendingWrite{.id = specific, .value = write_value, .type = resolved_value.type});
  }
  this->send_datapoint_(specific, resolved_value, false);
}

void Econet::send_datapoint_(const EconetDatapointID &datapoint_id, const EconetDatapoint &value, bool from_mcu) {
  bool value_changed = false;
  bool enum_text_changed = false;

  auto specific_it = std::find_if(this->datapoints_.begin(), this->datapoints_.end(),
                                  [&](const DatapointEntry &e) { return e.id == datapoint_id; });
  if (specific_it == this->datapoints_.end()) {
    this->datapoints_.push_back({datapoint_id, value, from_mcu});
    value_changed = true;
    enum_text_changed = (value.type == EconetDatapointType::ENUM_TEXT && value.has_enum_text);
  } else {
    specific_it->from_mcu = from_mcu;
    value_changed = !(specific_it->data == value);
    enum_text_changed = value.type == EconetDatapointType::ENUM_TEXT && value.has_enum_text &&
                        (!specific_it->data.has_enum_text || specific_it->data.value_string != value.value_string);
    if (value_changed || enum_text_changed) {
      specific_it->data = value;
    }
  }

  if (!value_changed && !enum_text_changed) {
    ESP_LOGV(TAG, "Datapoint %s unchanged", datapoint_id.name.c_str());
  }

  if (from_mcu && this->pending_read_active_ && this->pending_read_id_.name == datapoint_id.name &&
      (this->pending_read_id_.address == 0 || this->pending_read_id_.address == datapoint_id.address)) {
    this->pending_read_result_ = value;
    this->pending_read_received_ = true;
  }

  const size_t listener_count = this->listeners_.size();
  for (size_t i = 0; i < listener_count; i++) {
    // Copy the trivially-copyable listener entry so callbacks that register new listeners
    // (reallocating this->listeners_) cannot invalidate it.
    const EconetDatapointListener listener = this->listeners_[i];
    if (listener.datapoint_id.name == datapoint_id.name &&
        (listener.datapoint_id.address == 0 || listener.datapoint_id.address == datapoint_id.address) &&
        (value_changed || listener.publish_unchanged || (enum_text_changed && listener.notify_enum_text))) {
      listener.on_datapoint.call(value);
    }
  }
}

void Econet::register_listener_(const DatapointName &datapoint_id, int8_t request_mod, bool request_once,
                                DatapointCallback callback, bool is_raw_datapoint, uint32_t src_adr, bool run_existing,
                                bool publish_unchanged, bool notify_enum_text) {
  EconetDatapointID dp_id{.name = datapoint_id, .address = src_adr};

  if (request_mod >= 0 && static_cast<size_t>(request_mod) < this->request_datapoint_ids_.size()) {
    auto &vec = this->request_datapoint_ids_[request_mod];
    if (std::find(vec.begin(), vec.end(), datapoint_id) == vec.end()) {
      vec.push_back(datapoint_id);
    }
    const uint8_t mod = static_cast<uint8_t>(request_mod);
    if (std::find(this->request_mods_.begin(), this->request_mods_.end(), mod) == this->request_mods_.end()) {
      // Keep request_mods_ sorted ascending so mod 0 (primary climate/water-heater entities)
      // always polls first on boot regardless of YAML package declaration order.
      this->request_mods_.insert(std::upper_bound(this->request_mods_.begin(), this->request_mods_.end(), mod), mod);
      this->update_min_read_delay_();
    }
    const EconetDatapointID req_id{.name = datapoint_id,
                                   .address = src_adr != 0 ? src_adr : this->request_mod_addresses_[request_mod]};
    auto &target = request_once ? this->request_once_datapoint_ids_ : this->periodic_datapoint_ids_;
    if (std::find(target.begin(), target.end(), req_id) == target.end()) {
      target.push_back(req_id);
    }
  }
  if (is_raw_datapoint) {
    if (std::find(this->raw_datapoint_ids_.begin(), this->raw_datapoint_ids_.end(), dp_id) ==
        this->raw_datapoint_ids_.end()) {
      this->raw_datapoint_ids_.push_back(dp_id);
    }
  }

  this->listeners_.push_back(EconetDatapointListener{
      .datapoint_id = dp_id,
      .on_datapoint = callback,
      .publish_unchanged = publish_unchanged,
      .notify_enum_text = notify_enum_text,
  });

  if (run_existing) {
    // Snapshot matching values before invoking callback, in case callback itself mutates
    // this->datapoints_ (e.g. via a synchronous write) while we're iterating it.
    std::vector<EconetDatapoint> matching;
    for (const auto &entry : this->datapoints_) {
      if (entry.id.name == datapoint_id && (src_adr == 0 || entry.id.address == src_adr)) {
        matching.push_back(entry.data);
      }
    }
    for (const auto &data : matching) {
      callback.call(data);
    }
  }
}

// Called from a Home Assistant exposed service to read a datapoint.
std::map<std::string, std::string> Econet::homeassistant_read(const std::string &datapoint_id, uint32_t address) {
  static const uint32_t TIMEOUT_MS = 2000;

  DatapointName dp_name(datapoint_id);
  if (dp_name.empty() || datapoint_id.size() > OBJ_NAME_SIZE) {
    ESP_LOGW(TAG, "Invalid datapoint_id '%s' (must be 1..%u characters)", datapoint_id.c_str(), OBJ_NAME_SIZE);
    return {};
  }

  if (address == 0) {
    address = this->dst_adr_;
  }
  if (address == 0) {
    ESP_LOGW(TAG, "Cannot read datapoint %s: dst_address is unknown", dp_name.c_str());
    return {};
  }

  // homeassistant_read() blocks (see the loop below), so under normal operation two
  // concurrent calls can't happen -- the API service handler runs on the single main
  // loop task. Refuse rather than clobber pending_read_* if it ever does.
  if (this->pending_read_active_) {
    ESP_LOGE(TAG, "homeassistant_read(%s) called while another read is pending; refusing", dp_name.c_str());
    return {};
  }

  this->pending_read_active_ = true;
  this->pending_read_id_ = EconetDatapointID{.name = dp_name, .address = address};
  this->pending_read_result_ = {};
  this->pending_read_received_ = false;

  auto remove_from_queue = [&](bool force_raw) {
    auto queue_it =
        std::find_if(this->datapoint_ids_for_read_service_.begin(), this->datapoint_ids_for_read_service_.end(),
                     [&](const ServiceReadRequest &req) {
                       return req.id.name == dp_name && req.id.address == address && req.force_raw == force_raw;
                     });
    if (queue_it != this->datapoint_ids_for_read_service_.end()) {
      this->datapoint_ids_for_read_service_.erase(queue_it);
    }
  };

  auto wait_for_read = [&](bool force_raw) -> bool {
    const uint32_t start_time = millis();
    this->pending_read_received_ = false;
    this->datapoint_ids_for_read_service_.push_back(
        ServiceReadRequest{.id = EconetDatapointID{.name = dp_name, .address = address}, .force_raw = force_raw});
    while (!this->pending_read_received_) {
      if (millis() - start_time > TIMEOUT_MS) {
        ESP_LOGW(TAG, "Timeout waiting for datapoint %s response", dp_name.c_str());
        remove_from_queue(force_raw);
        if (this->read_req_.from_us && this->read_req_.dst_adr == address && this->read_req_.obj_names.size() == 1 &&
            this->read_req_.obj_names[0] == dp_name) {
          this->read_req_.clear();
          this->our_read_awaiting_res_ = false;
        }
        return false;
      }
      this->loop();
      App.feed_wdt();
      delay(1);
    }
    // Passive bus traffic may have satisfied the read before make_request_() popped the entry.
    remove_from_queue(force_raw);
    return true;
  };

  bool known_raw = this->is_raw_datapoint_(dp_name, address);
  bool ok = wait_for_read(false);
  if (ok && !known_raw && this->pending_read_result_.type == EconetDatapointType::UNSUPPORTED) {
    // RAW datapoints return UNSUPPORTED when queried via Class 2; retry once as a Class 1
    // single-object read, preserving the initial UNSUPPORTED result if the retry times out.
    (void) wait_for_read(true);
  }

  std::map<std::string, std::string> data;
  if (ok) {
    const EconetDatapoint &dp = this->pending_read_result_;
    data["datapoint_id"] = dp_name.c_str();
    switch (dp.type) {
      case EconetDatapointType::FLOAT:
      case EconetDatapointType::ENUM_NUM: {
        data["type"] = dp.type == EconetDatapointType::ENUM_NUM ? "ENUM_NUM" : "FLOAT";
        char buf[32];
        snprintf(buf, sizeof(buf), "%.7g", dp.value_float);
        data["value"] = buf;
        break;
      }
      case EconetDatapointType::ENUM_TEXT:
        data["type"] = "ENUM_TEXT";
        data["value"] = std::to_string(dp.value_enum);
        data["value_string"] = dp.value_string;
        break;
      case EconetDatapointType::TEXT:
        data["type"] = "TEXT";
        data["value_string"] = dp.value_string;
        break;
      case EconetDatapointType::RAW:
        data["type"] = "RAW";
        data["value_raw"] = format_hex_pretty(dp.value_raw);
        break;
      case EconetDatapointType::UNSUPPORTED:
        data["type"] = "UNSUPPORTED";
        break;
    }
  }

  this->pending_read_active_ = false;
  this->pending_read_id_ = {};
  this->pending_read_result_ = {};
  this->pending_read_received_ = false;
  return data;
}

void Econet::homeassistant_write(const std::string &datapoint_id, uint8_t value, uint32_t address) {
  DatapointName dp_name(datapoint_id);
  if (dp_name.empty() || datapoint_id.size() > OBJ_NAME_SIZE) {
    ESP_LOGW(TAG, "Invalid datapoint_id '%s' (must be 1..%u characters)", datapoint_id.c_str(), OBJ_NAME_SIZE);
    return;
  }
  this->set_enum_datapoint_value(dp_name, value, address);
}

void Econet::homeassistant_write(const std::string &datapoint_id, float value, uint32_t address) {
  DatapointName dp_name(datapoint_id);
  if (dp_name.empty() || datapoint_id.size() > OBJ_NAME_SIZE) {
    ESP_LOGW(TAG, "Invalid datapoint_id '%s' (must be 1..%u characters)", datapoint_id.c_str(), OBJ_NAME_SIZE);
    return;
  }
  this->set_float_datapoint_value(dp_name, value, address);
}

}  // namespace econet
}  // namespace esphome

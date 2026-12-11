#include "esphome/core/log.h"
#include "econet_sensor.h"

namespace esphome {
namespace econet {

ESPHOME_LOG_TAG(TAG, "econet.sensor");

void EconetSensor::setup() {
  this->parent_->register_listener(
      this->sensor_id_, this->request_mod_, this->request_once_,
      [this](const EconetDatapoint &datapoint) {
        if (datapoint.type == EconetDatapointType::FLOAT || datapoint.type == EconetDatapointType::ENUM_NUM) {
          ESP_LOGV(TAG, "MCU reported sensor %s is: %f", this->sensor_id_, datapoint.value_float);
          this->publish_state(datapoint.value_float);
        } else if (datapoint.type == EconetDatapointType::ENUM_TEXT) {
          ESP_LOGV(TAG, "MCU reported sensor %s is: %u", this->sensor_id_, datapoint.value_enum);
          this->publish_state(datapoint.value_enum);
        } else if (datapoint.type != EconetDatapointType::UNSUPPORTED) {
          ESP_LOGW(TAG, "Unexpected datapoint type %u for sensor %s", static_cast<uint8_t>(datapoint.type),
                   this->sensor_id_);
        }
      },
      false, this->src_adr_, /*run_existing=*/true, /*publish_unchanged=*/this->get_force_update());
}

void EconetSensor::dump_config() {
  LOG_SENSOR("", "Econet Sensor", this);
  ESP_LOGCONFIG(TAG, "  Sensor has datapoint ID %s", this->sensor_id_);
  this->dump_client_config_(TAG);
}

}  // namespace econet
}  // namespace esphome

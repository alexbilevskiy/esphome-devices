#pragma once

#include "esphome/components/sensor/sensor.h"
#include "esphome/core/component.h"

#include "lds02rr_driver.h"

#ifdef USE_ESP_IDF
#include "web.h"
#endif

namespace esphome {
namespace lidar {

// Facade Component: wires the LDS02RR driver (UART + motor PID) and, on
// ESP-IDF, the radar web server. Publishes a few derived sensors at 1 Hz;
// raw scan data goes over HTTP only, never through the native API.
class Lidar : public Component {
 public:
  void setup() override;
  void loop() override;
  void dump_config() override;

  void set_uart(uart::UARTComponent *uart) { driver_.set_uart(uart); }
  void set_motor_output(output::FloatOutput *output) { driver_.set_motor_output(output); }
  void set_target_hz(float hz) { driver_.set_target_hz(hz); }
  void set_pid_gains(float kp, float ki, float kd) { driver_.set_pid_gains(kp, ki, kd); }
  void set_initial_duty(float duty) { driver_.set_initial_duty(duty); }
  void set_pid_enabled(bool on) { driver_.set_pid_enabled(on); }
  void set_manual_duty(float duty) { driver_.set_manual_duty(duty); }
  void set_web_port(uint16_t port) { web_port_ = port; }

  void set_scan_rate_sensor(sensor::Sensor *sensor) { scan_rate_sensor_ = sensor; }
  void set_points_sensor(sensor::Sensor *sensor) { points_sensor_ = sensor; }
  void set_nearest_sensor(sensor::Sensor *sensor) { nearest_sensor_ = sensor; }
  void set_nearest_angle_sensor(sensor::Sensor *sensor) { nearest_angle_sensor_ = sensor; }

 protected:
  void publish_();

  Lds02rrDriver driver_{};
  uint16_t web_port_{0};
  uint32_t last_publish_ms_{0};

  sensor::Sensor *scan_rate_sensor_{nullptr};
  sensor::Sensor *points_sensor_{nullptr};
  sensor::Sensor *nearest_sensor_{nullptr};
  sensor::Sensor *nearest_angle_sensor_{nullptr};

#ifdef USE_ESP_IDF
  LidarWeb web_{};
  bool web_started_{false};
#endif
};

}  // namespace lidar
}  // namespace esphome

#include "lidar.h"

#include "esphome/core/hal.h"
#include "esphome/core/log.h"

namespace esphome {
namespace lidar {

static const char *const TAG = "lidar";

// Derived entities are throttled to 1 Hz: enough for automations/logging,
// without pushing per-rotation churn through the native API.
static constexpr uint32_t PUBLISH_INTERVAL_MS = 1000;

void Lidar::setup() {
  driver_.start();
}

void Lidar::loop() {
  driver_.loop();

#ifdef USE_ESP_IDF
  // Start the web server on the first loop tick, NOT in setup(): httpd_start()
  // opens a socket, which takes lwIP's tcpip core mutex - and that mutex only
  // exists once the WiFi component has run its own (later) setup. Starting
  // here guarantees every component has finished setup; no network connection
  // is required for bind/listen.
  if (web_port_ != 0 && !web_started_) {
    web_started_ = true;
    web_.start(web_port_, &driver_.scan_store());
  }
#endif

  uint32_t now = millis();
  if (now - last_publish_ms_ < PUBLISH_INTERVAL_MS)
    return;
  last_publish_ms_ = now;

  // 1 Hz driver stats - the tuning view for the motor PID: duty vs measured
  // scan rate. If the rate rises while duty falls, the motor driver is
  // inverted (set inverted: true on the LEDC pin).
  ESP_LOGD(TAG,
           "scan %.2f Hz (target %.2f), duty %.0f%%, %u packets, %u CRC errors",
           (double) driver_.get_scan_freq_hz(), (double) driver_.get_target_hz(),
           (double) (driver_.duty() * 100.0f), (unsigned) driver_.packets(),
           (unsigned) driver_.crc_errors());

  this->publish_();
}

void Lidar::publish_() {
  ScanSnapshot snap;
  driver_.scan_store().copy_current(snap);
  if (snap.valid_count == 0)
    return;  // no complete scan yet

  if (scan_rate_sensor_ != nullptr)
    scan_rate_sensor_->publish_state(snap.freq_hz);
  if (points_sensor_ != nullptr)
    points_sensor_->publish_state(snap.valid_count);

  if (nearest_sensor_ != nullptr || nearest_angle_sensor_ != nullptr) {
    uint16_t best = 0xFFFF;
    int best_angle = -1;
    for (size_t angle = 0; angle < LIDAR_NUM_BINS; angle++) {
      uint16_t dist = snap.dist[angle];
      if (dist != 0 && dist < best) {
        best = dist;
        best_angle = angle;
      }
    }
    if (best_angle >= 0) {
      if (nearest_sensor_ != nullptr)
        nearest_sensor_->publish_state(best);
      if (nearest_angle_sensor_ != nullptr)
        nearest_angle_sensor_->publish_state(best_angle);
    }
  }
}

void Lidar::dump_config() {
  ESP_LOGCONFIG(TAG, "LiDAR LDS02RR");
  ESP_LOGCONFIG(TAG, "  Target scan rate: %.2f Hz", (double) driver_.get_target_hz());
  ESP_LOGCONFIG(TAG, "  Motor: %s (%s)", driver_.motor_enabled() ? "running" : "stopped",
                driver_.pid_enabled() ? "PID" : "manual duty");
  if (web_port_ != 0) {
#ifdef USE_ESP_IDF
    ESP_LOGCONFIG(TAG, "  Web server: port %u", (unsigned) web_port_);
#else
    ESP_LOGCONFIG(TAG, "  Web server: disabled (requires ESP-IDF)");
#endif
  } else {
    ESP_LOGCONFIG(TAG, "  Web server: disabled");
  }
  ESP_LOGCONFIG(TAG, "  CRC errors: %u", (unsigned) driver_.crc_errors());
}

}  // namespace lidar
}  // namespace esphome

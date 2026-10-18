#include "lds02rr_driver.h"

#include <algorithm>

#include "esphome/core/hal.h"
#include "esphome/core/log.h"

namespace esphome {
namespace lidar {

static const char *const TAG = "lds02rr";

void Lds02rrDriver::start() {
  if (motor_ == nullptr || started_)
    return;
  // Bumpless transfer: seed the integral with the initial duty so the first
  // PID output continues from there instead of jumping.
  i_term_ = initial_duty_;
  last_input_ = 0.0f;
  duty_ = initial_duty_;
  motor_->set_level(duty_);
  last_pid_ms_ = millis();
  motor_enabled_ = true;
  started_ = true;
  ESP_LOGD(TAG, "Motor started at %.0f%% duty, target %.1f Hz", duty_ * 100.0f, target_rpm_ / 60.0f);
}

void Lds02rrDriver::stop() {
  motor_enabled_ = false;
  started_ = false;
  if (motor_ != nullptr)
    motor_->set_level(0.0f);
}

void Lds02rrDriver::set_pid_enabled(bool on) {
  if (on == pid_enabled_)
    return;
  pid_enabled_ = on;
  if (on) {
    // Bumpless handover from manual duty: seed the integral with the current
    // output and restart the RPM filter and derivative from the fresh state.
    i_term_ = duty_;
    last_input_ = pid_rpm_;
    pid_rpm_valid_ = false;
    last_pid_ms_ = millis() - PID_SAMPLE_MS;
    ESP_LOGD(TAG, "PID enabled from %.0f%% duty", duty_ * 100.0f);
  } else {
    ESP_LOGD(TAG, "PID disabled, holding %.0f%% duty", duty_ * 100.0f);
  }
}

void Lds02rrDriver::set_manual_duty(float duty) {
  duty_ = std::clamp(duty, 0.0f, 1.0f);
  pid_enabled_ = false;  // touching the duty knob takes over from the PID
  if (motor_ != nullptr && motor_enabled_)
    motor_->set_level(duty_);
  ESP_LOGD(TAG, "Manual duty %.0f%%", duty_ * 100.0f);
}

void Lds02rrDriver::loop() {
  // Drain everything the UART has; the parser is a byte-at-a-time state
  // machine, so packets may straddle read boundaries.
  if (uart_ != nullptr) {
    while (uart_->available()) {
      uint8_t b = 0;
      if (!uart_->read_byte(&b))
        break;
      this->process_byte(b);
    }
  }

  // Motor PID tick, every PID_SAMPLE_MS. Only in PID mode; in manual mode the
  // duty stays wherever the last set_manual_duty() (or start()) put it.
  if (motor_enabled_ && pid_enabled_) {
    uint32_t now = millis();
    if (now - last_pid_ms_ < PID_SAMPLE_MS)
      return;
    last_pid_ms_ = now;

    // EMA-filter the measured RPM before it reaches the controller: the raw
    // speed field moves tens of RPM between packets, and an unfiltered
    // derivative term turns that into full-scale duty swings.
    if (!pid_rpm_valid_) {
      pid_rpm_ = scan_rpm_;
      pid_rpm_valid_ = true;
    } else {
      pid_rpm_ += RPM_EMA_ALPHA * (scan_rpm_ - pid_rpm_);
    }

    float error = target_rpm_ - pid_rpm_;
    i_term_ += ki_ * error;
    i_term_ = std::clamp(i_term_, 0.0f, 1.0f);
    float d_input = pid_rpm_ - last_input_;
    float out = kp_ * error + i_term_ - kd_ * d_input;
    out = std::clamp(out, 0.0f, 1.0f);
    last_input_ = pid_rpm_;

    if (out != duty_) {
      duty_ = out;
      if (motor_ != nullptr)
        motor_->set_level(duty_);
    }
  }
}

bool Lds02rrDriver::process_byte(uint8_t b) {
  if (state_ == ST_FIND_COMMAND) {
    // Flush input until the COMMAND byte; also recovers from garbage.
    if (b != COMMAND)
      return false;
    state_ = ST_BUILD_PACKET;
    pkt_len_ = 0;
  }
  pkt_[pkt_len_++] = b;
  if (pkt_len_ < PACKET_LEN)
    return false;

  // Complete packet: validate, then reset the machine either way (a corrupted
  // packet is dropped whole rather than re-syncing byte-by-byte; the next
  // 0xFA restarts framing).
  state_ = ST_FIND_COMMAND;
  pkt_len_ = 0;

  if (!crc_valid(pkt_)) {
    crc_errors_++;
    return false;
  }
  this->handle_packet();
  return true;
}

bool Lds02rrDriver::crc_valid(const uint8_t *pkt) {
  uint32_t chk = 0;
  for (size_t i = 0; i < PACKET_LEN - 2; i += 2)
    chk = (chk << 1) + (pkt[i] | (pkt[i + 1] << 8));
  uint16_t calc = ((chk & 0x7FFF) + (chk >> 15)) & 0x7FFF;
  uint16_t given = pkt[20] | (pkt[21] << 8);
  return calc == given;
}

void Lds02rrDriver::handle_packet() {
  packets_++;
  uint8_t index = pkt_[1];
  if (index < INDEX_LO || index > INDEX_HI)
    return;  // out-of-range index: drop the packet, keep the stats honest

  uint16_t rpm_raw = pkt_[2] | (pkt_[3] << 8);
  scan_rpm_ = rpm_raw / 64.0f;

  uint16_t base_angle = (index - INDEX_LO) * 4;
  // Rotation completed when the packet index wraps to a lower angle than the
  // previous packet (robust even if the 0xA0 packet itself was lost).
  bool wrapped = last_base_angle_ != 0xFFFF && base_angle < last_base_angle_;
  last_base_angle_ = base_angle;

  for (size_t q = 0; q < 4; q++) {
    const uint8_t *quad = pkt_ + 4 + q * 4;
    uint16_t dist = 0;
    uint16_t quality = 0;
    if ((quad[1] & BAD_DATA_MASK) == 0) {
      dist = quad[0] | ((quad[1] & 0x3F) << 8);
      quality = quad[2] | (quad[3] << 8);
    }
    store_.add_point(base_angle + q, dist, quality);
  }

  if (wrapped)
    store_.finish_rotation(scan_rpm_ / 60.0f, millis());
}

}  // namespace lidar
}  // namespace esphome

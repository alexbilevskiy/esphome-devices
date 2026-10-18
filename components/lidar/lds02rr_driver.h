#pragma once

#include <cstdint>

#include "esphome/components/output/float_output.h"
#include "esphome/components/uart/uart.h"
#include "scan.h"

namespace esphome {
namespace lidar {

// Xiaomi LDS02RR (Neato XV11 family) driver: 22-byte packets @ 115200 baud,
// host-driven motor. The sensor has no onboard motor controller: it only
// streams while the host spins it, so the PID here trims the LEDC duty on the
// motor PWM output to hold the target scan rate (300 RPM / 5 Hz).
//
// Wire format (verified on hardware; reference: kaiaai/LDS LDS_NEATO_XV11):
//   0xFA | index(0xA0..0xF9) | speed u16 LE (RPM*64) | 4 x quad | CRC u16 LE
//   quad = { dist_lo, dist_hi(flags: bit7 invalid, bit6 strength-warning,
//          bits13:8 distance), signal_lo, signal_hi }
//   CRC: ten 16-bit LE words of bytes 0..19, chk = (chk << 1) + word,
//        folded to 15 bits ((chk & 0x7FFF) + (chk >> 15)) & 0x7FFF.
// The first angle of a packet is (index - 0xA0) * 4, the four samples +0..+3
// (1 deg resolution). Spin direction is clockwise: angles are used as-is.
class Lds02rrDriver {
 public:
  void set_uart(uart::UARTComponent *uart) { uart_ = uart; }
  void set_motor_output(output::FloatOutput *output) { motor_ = output; }
  void set_target_hz(float hz) { target_rpm_ = hz * 60.0f; }
  float get_target_hz() const { return target_rpm_ / 60.0f; }
  // Live-tunable PID gains (from YAML): the stock kaiaai gains limit-cycle
  // this motor full-on/full-off, so they are detuned by default - see below.
  void set_pid_gains(float kp, float ki, float kd) {
    kp_ = kp;
    ki_ = ki;
    kd_ = kd;
  }
  void set_initial_duty(float duty) { initial_duty_ = duty; }
  // Manual mode: the PID is opt-in (default off). set_manual_duty() writes the
  // PWM duty directly and switches the driver to manual; set_pid_enabled(true)
  // hands control back to the PID (bumpless re-seed from the current duty).
  void set_pid_enabled(bool on);
  void set_manual_duty(float duty);
  bool pid_enabled() const { return pid_enabled_; }

  // Enable the motor (initial 50% duty, PID takes over from there).
  void start();
  // Stop the motor and the data stream.
  void stop();

  // Drain the UART and run the PID tick; call from Component::loop().
  void loop();

  ScanStore &scan_store() { return store_; }
  float get_scan_freq_hz() const { return scan_rpm_ / 60.0f; }
  bool motor_enabled() const { return motor_enabled_; }
  float duty() const { return duty_; }
  uint32_t packets() const { return packets_; }
  uint32_t crc_errors() const { return crc_errors_; }

 protected:
  static constexpr uint8_t COMMAND = 0xFA;
  static constexpr uint8_t INDEX_LO = 0xA0;
  static constexpr uint8_t INDEX_HI = 0xF9;
  static constexpr size_t PACKET_LEN = 22;
  // distance-MSB byte: bit7 invalid data, bit6 strength warning
  static constexpr uint8_t BAD_DATA_MASK = 0xC0;
  static constexpr uint32_t PID_SAMPLE_MS = 20;
  // PID-side EMA filter on the measured RPM (alpha per 20 ms tick, ~250 ms
  // time constant). The raw per-packet speed field jitters tens of RPM;
  // unfiltered it reaches the derivative term amplified by kd and slams the
  // duty full-on/full-off while the head's inertia keeps the scan rate flat.
  static constexpr float RPM_EMA_ALPHA = 0.1f;

  bool process_byte(uint8_t b);
  void handle_packet();
  static bool crc_valid(const uint8_t *pkt);

  uart::UARTComponent *uart_{nullptr};
  output::FloatOutput *motor_{nullptr};
  ScanStore store_{};

  // parser state machine
  enum ParserState : uint8_t { ST_FIND_COMMAND, ST_BUILD_PACKET };
  ParserState state_{ST_FIND_COMMAND};
  uint8_t pkt_[PACKET_LEN]{};
  size_t pkt_len_{0};
  uint16_t last_base_angle_{0xFFFF};  // 0xFFFF = no packet seen yet
  uint32_t crc_errors_{0};
  uint32_t packets_{0};

  // motor PID (in RPM, Brett Beauregard style: derivative on measurement,
  // integral clamped; semantics match the host-verified lds2d/pid.py).
  // Gains are NOT the stock kaiaai ones (3e-3 / 1e-3 / 0): with them the
  // integral outruns the mechanical response and the motor limit-cycles
  // full-on/full-off (~1 s period). The derivative is also kept small: even
  // filtered, the measured RPM moves a few RPM per tick, and a hot kd turns
  // that into full-scale duty swings. Tune live via YAML (kp/ki/kd) while
  // watching the 1 Hz debug log.
  float target_rpm_{300.0f};
  float kp_{1.0e-3f};
  float ki_{1.0e-4f};
  float kd_{1.0e-2f};
  float initial_duty_{0.5f};
  float pid_rpm_{0.0f};      // EMA-filtered RPM, PID input only (raw scan_rpm_ still reported)
  bool pid_rpm_valid_{false};
  bool pid_enabled_{false};  // manual duty by default; PID is opt-in
  float i_term_{0.5f};      // seeded for a bumpless 50% duty start
  float last_input_{0.0f};
  uint32_t last_pid_ms_{0};
  float scan_rpm_{0.0f};
  float duty_{0.0f};
  bool motor_enabled_{false};
  bool started_{false};
};

}  // namespace lidar
}  // namespace esphome

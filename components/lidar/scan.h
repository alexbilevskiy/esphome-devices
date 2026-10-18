#pragma once

#include <cstdint>
#include <cstring>
#include <mutex>

namespace esphome {
namespace lidar {

static constexpr size_t LIDAR_NUM_BINS = 360;

// One complete rotation in the robot frame: 0 deg = sensor zero direction,
// clockwise positive (the LDS02RR scan direction, no mirroring), mm.
// Fixed-size so memory is deterministic: ~1.5 KB per snapshot.
struct ScanSnapshot {
  float freq_hz{0.0f};
  uint32_t timestamp_ms{0};
  uint16_t dist[LIDAR_NUM_BINS]{};    // mm, 0 = no return at this angle
  uint16_t quality[LIDAR_NUM_BINS]{};  // signal strength, 0 when no return
  uint16_t valid_count{0};             // angles with dist > 0

  void clear() {
    freq_hz = 0.0f;
    timestamp_ms = 0;
    valid_count = 0;
    memset(dist, 0, sizeof(dist));
    memset(quality, 0, sizeof(quality));
  }
};

// Double-buffered holder for the latest complete rotation.
//
// The parser (main loop task) fills the back buffer via add_point() and
// publishes it with finish_rotation(); the web server (httpd task) reads via
// copy_current(). A mutex keeps the two tasks from tearing a snapshot; the
// copy is ~1.5 KB, so the critical section is microseconds.
class ScanStore {
 public:
  // One measurement; angle 0..359 deg. dist_mm == 0 marks "no return" and is
  // still stored (the bin must not hold a stale value from the last rotation).
  void add_point(uint16_t angle_deg, uint16_t dist_mm, uint16_t quality);

  // The rotation wrapped (a lower packet index arrived): publish the buffer
  // that was just filled. Returns false when no points arrived since the last
  // publish (duplicate wrap, e.g. a resync right after start-up).
  bool finish_rotation(float freq_hz, uint32_t timestamp_ms);

  // Thread-safe: copies the latest complete scan into out.
  void copy_current(ScanSnapshot &out) const;

 protected:
  ScanSnapshot back_{};
  ScanSnapshot front_{};
  bool has_scan_{false};
  uint32_t pending_{0};  // points added to back_ since the last publish
  mutable std::mutex lock_{};
};

}  // namespace lidar
}  // namespace esphome

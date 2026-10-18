#include "scan.h"

namespace esphome {
namespace lidar {

void ScanStore::add_point(uint16_t angle_deg, uint16_t dist_mm, uint16_t quality) {
  uint16_t bin = angle_deg % LIDAR_NUM_BINS;
  back_.dist[bin] = dist_mm;
  back_.quality[bin] = quality;
  if (dist_mm != 0)
    back_.valid_count++;
  pending_++;
}

bool ScanStore::finish_rotation(float freq_hz, uint32_t timestamp_ms) {
  if (pending_ == 0)
    return false;
  pending_ = 0;

  {
    std::lock_guard<std::mutex> guard(lock_);
    front_ = back_;
    front_.freq_hz = freq_hz;
    front_.timestamp_ms = timestamp_ms;
    has_scan_ = true;
  }

  // Stale bins must not survive into the next rotation if a packet is lost.
  back_.clear();
  return true;
}

void ScanStore::copy_current(ScanSnapshot &out) const {
  std::lock_guard<std::mutex> guard(lock_);
  out = front_;
}

}  // namespace lidar
}  // namespace esphome

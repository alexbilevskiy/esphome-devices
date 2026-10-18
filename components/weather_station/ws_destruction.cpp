#include "ws_destruction.h"
#include <cmath>
#include <cstring>

namespace esphome::weather_station {

// Breakout mode: hole lifetime is configurable (Screensaver Heal Time, 0 =
// permanent); birth ticks are millis()/100 and the list is capped — the
// oldest holes force-heal on overflow when healing is enabled
static const size_t DESTROYED_CAP = 512;

void DestructionTracker::setup(int w, int h, Panel *panel) {
  this->panel_ = panel;
  const size_t total_cells = (size_t) w * (size_t) h;
  this->destroyed_bits_ = std::unique_ptr<uint8_t[]>((uint8_t *) alloc_big((total_cells + 7) / 8));
  std::memset(this->destroyed_bits_.get(), 0, (total_cells + 7) / 8);
}

void DestructionTracker::set_heal_time(float v) {
  // 0 disables healing: holes stay until the mode is switched (which clears
  // the destruction state). Slider range is 0-600 s.
  if (v <= 0.0f) {
    this->heal_ticks_ = 0;
    return;
  }
  float ticks = v * 10.0f;  // heal ticks are 100 ms
  if (ticks > 65535.0f)
    ticks = 65535.0f;
  uint16_t t = (uint16_t) roundf(ticks);
  this->heal_ticks_ = (t < 1) ? 1 : t;
}

void DestructionTracker::destroy_area(int x1, int y1, int x2, int y2) {
  if (this->panel_ == nullptr || !this->panel_->has_snapshot() || !this->panel_->bg_valid() ||
      this->destroyed_bits_ == nullptr)
    return;
  if (x1 < 0)
    x1 = 0;
  if (y1 < 0)
    y1 = 0;
  if (x2 > this->panel_->width() - 1)
    x2 = this->panel_->width() - 1;
  if (y2 > this->panel_->height() - 1)
    y2 = this->panel_->height() - 1;
  for (int y = y1; y <= y2; y++) {
    for (int x = x1; x <= x2; x++) {
      size_t idx = (size_t) y * this->panel_->width() + x;
      if (this->panel_->bg_word(idx) == 0)
        continue;  // background or already destroyed — nothing to destroy
      if (test_bit(this->destroyed_bits_.get(), (int) idx))
        continue;  // already destroyed
      set_bit(this->destroyed_bits_.get(), (int) idx, true);
      this->panel_->set_bg_word(idx, 0);
      // Turn the panel pixel off immediately (the flush only carries the hole
      // on the next LVGL render, up to ~1 s later)
      this->panel_->draw_pixel_raw(x, y, 0);
      // Heal records are only useful when healing is enabled; a full list
      // with healing on force-heals the oldest hole to make room
      if (this->heal_ticks_ != 0 || this->destroyed_list_.size() < DESTROYED_CAP) {
        if (this->destroyed_list_.size() >= DESTROYED_CAP)
          this->destroyed_list_.erase(this->destroyed_list_.begin());  // force-heal oldest
        HealRecord r{(uint16_t) idx, (uint16_t) (millis() / 100)};
        this->destroyed_list_.push_back(r);
      }
    }
  }
}

void DestructionTracker::heal_destroyed(uint32_t now) {
  if (this->heal_ticks_ == 0 || this->destroyed_list_.empty())
    return;
  uint16_t now_ticks = (uint16_t) (now / 100);
  size_t out = 0;
  for (size_t i = 0; i < this->destroyed_list_.size(); i++) {
    HealRecord &r = this->destroyed_list_[i];
    if ((uint16_t) (now_ticks - r.born) >= this->heal_ticks_) {
      set_bit(this->destroyed_bits_.get(), r.pos, false);
    } else {
      this->destroyed_list_[out++] = r;
    }
  }
  this->destroyed_list_.resize(out);
}

void DestructionTracker::apply_destroyed(uint16_t *buf_data, size_t stride_px) {
  if (this->panel_ == nullptr || !this->panel_->has_snapshot() || this->destroyed_bits_ == nullptr)
    return;
  const int total = this->panel_->width() * this->panel_->height();
  for (int idx = 0; idx < total; idx++) {
    if (!test_bit(this->destroyed_bits_.get(), idx))
      continue;
    this->panel_->set_bg_word((size_t) idx, 0);
    if (buf_data != nullptr)
      buf_data[(idx / this->panel_->width()) * stride_px + (idx % this->panel_->width())] = 0;
  }
}

void DestructionTracker::clear_destroyed() {
  this->destroyed_list_.clear();
  if (this->destroyed_bits_ != nullptr)
    std::memset(this->destroyed_bits_.get(), 0,
                ((size_t) this->panel_->width() * this->panel_->height() + 7) / 8);
}

}  // namespace esphome::weather_station

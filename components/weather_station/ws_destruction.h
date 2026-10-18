#pragma once

#include "ws_core.h"
#include <cstdint>
#include <memory>
#include <vector>

namespace esphome::weather_station {

// Breakout mode destruction state, shared by the ball modes (breakout
// bounces) and the snake (glyph gnawing strikes): 1 bit per panel pixel marks
// destroyed (holed) widget pixels — holes survive LVGL flushes via re-apply
// in on_flush_start — and heal records track their age for self-healing
// (configurable Screensaver Heal Time, 0 = permanent).
class DestructionTracker {
 public:
  void setup(int w, int h, Panel *panel);

  // Heal time in seconds; 0 disables healing entirely: holes stay until the
  // mode is switched (which clears the destruction state). Slider range is
  // 0-600 s.
  void set_heal_time(float v);

  // Arcanoid-style destruction: a bounce destroys the live (non-black) widget
  // pixels in the hit area. The hole is written into bg_ so every erase/restore
  // path (balls, rain) reproduces it for free, and the pixel becomes passable —
  // the ball bounces off glyphs and gnaws through them hit by hit.
  void destroy_area(int x1, int y1, int x2, int y2);

  // Expire holes older than heal_ticks_ (0 disables healing entirely). The bit
  // is cleared here; the bg_ word and the panel pixel are restored by the next
  // LVGL snapshot + flush (the clock label invalidates once a second, which
  // guarantees the cadence).
  void heal_destroyed(uint32_t now);

  // Re-apply the destruction bitmap to a freshly copied snapshot (the flush
  // path rewrites the intact frame over the holes) and, when buf_data is given,
  // zero the same positions in the LVGL draw buffer so the flush carries the
  // holes to the panel. Called from on_flush_start.
  void apply_destroyed(uint16_t *buf_data, size_t stride_px);

  void clear_destroyed();

 protected:
  Panel *panel_{nullptr};
  std::unique_ptr<uint8_t[]> destroyed_bits_{};
  std::vector<HealRecord> destroyed_list_{};
  uint16_t heal_ticks_{100};  // heal time in 100 ms ticks; 0 = never heal
};

}  // namespace esphome::weather_station

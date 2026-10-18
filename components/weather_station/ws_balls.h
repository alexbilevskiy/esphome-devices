#pragma once

#include "ws_core.h"
#include <cstdint>
#include <vector>

namespace esphome::weather_station {

class DestructionTracker;

// Screensaver ball overlay ("bouncing balls" / "breakout" / "pixel bounce").
// Square balls bounce inside the free screen space; in rect-based mode the
// free space is defined by the exclusion rects pushed by the YAML layer (the
// widget bounding boxes), in the pixel-collision modes balls bounce off live
// background pixels (glyph strokes and icons) instead — in breakout those
// hits also destroy the pixels (via the shared DestructionTracker).
class BallLayer {
 public:
  void setup(int w, int h, Panel *panel, DestructionTracker *destruct);

  // Mode flags from the Screensaver Mode select (parsed by the facade):
  // active = "bouncing balls" | "breakout" | "pixel bounce"; breakout
  // additionally destroys the pixels it hits; pixel_collisions = "breakout" |
  // "pixel bounce" (bounce off live glyph pixels instead of bounding boxes)
  void set_mode(bool active, bool breakout, bool pixel_collisions);
  // Mode enable/disable tail: syncs the motion timer on enable, clears the
  // ball list on disable (the next erase pass restores the last frame's ball
  // pixels)
  void note_enabled(bool active);

  void set_ball_count(int v);
  void set_speed(float v);  // px/s, renormalizes live ball velocities
  void set_size_min(int v);
  void set_size_max(int v);
  void set_collisions(bool v) { this->collisions_ = v; }

  bool active() const { return this->active_; }
  bool breakout_mode() const { return this->breakout_; }
  bool pixel_collisions() const { return this->pixel_collisions_; }

  // Exclusion rects: YAML layer reads LVGL widget bounding boxes and pushes
  // them here once per second (clear -> add... -> commit). commit also
  // relocates balls that ended up inside a (grown) rect.
  void clear_exclusion_rects() { this->rects_.clear(); }
  void add_exclusion_rect(int x1, int y1, int x2, int y2);
  void commit_exclusion_rects();

  // One 20ms tick: heal expired holes, move the balls (substepped, per-axis
  // bounces), push the sprite pixels into `pixels`
  void update(std::vector<Pixel> &pixels);

 protected:
  void spawn_ball_(Ball &b);
  void ball_size_range_(int &smin, int &smax) const;
  // Ball movement bounds: in breakout mode balls fly over widgets, so only
  // the screen border stops them
  bool ball_area_blocked_(int x1, int y1, int x2, int y2) const;
  bool area_blocked_(int x1, int y1, int x2, int y2) const;
  void reroll_ball_sizes_();
  void jitter_ball_angle_(Ball &b);
  // Wall bounce for one axis: reflect that axis' velocity, apply a random
  // ±10° angle jitter (prevents periodic looping trajectories), clamp the
  // reflected component to point away from the wall and renormalize to the
  // configured speed. Recomputes the remaining substep deltas.
  void bounce_ball_(Ball &b, bool horizontal, float inward, float dt, int steps, float &sx, float &sy);
  // Equal-mass elastic collisions between balls (optional, switch-controlled)
  void resolve_ball_collisions_();

  Panel *panel_{nullptr};
  DestructionTracker *destruct_{nullptr};
  int panel_w_{128};
  int panel_h_{64};

  std::vector<Ball> balls_{};
  std::vector<ExclusionRect> rects_{};
  int ball_count_{10};
  float ball_speed_{30.0f};  // px/s
  int ball_size_min_{1};
  int ball_size_max_{1};
  bool active_{false};
  bool collisions_{false};
  bool breakout_{false};
  bool pixel_collisions_{false};
  // Balls are not drawn until the YAML layer committed the first rect set,
  // so they never overlap widgets after boot.
  bool rects_committed_{false};
  uint32_t last_balls_ms_{0};
};

}  // namespace esphome::weather_station

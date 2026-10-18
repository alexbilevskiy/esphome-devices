#include "ws_balls.h"
#include "ws_destruction.h"
#include <cmath>

namespace esphome::weather_station {

// Vivid colors for screensaver balls
static const uint8_t BALL_PALETTE[][3] = {
    {255, 64, 64},   {64, 255, 64},   {64, 128, 255}, {255, 224, 64},
    {255, 96, 224},  {64, 255, 224},  {255, 160, 64}, {224, 224, 255},
};
static const int BALL_PALETTE_SIZE = (int) (sizeof(BALL_PALETTE) / sizeof(BALL_PALETTE[0]));

void BallLayer::setup(int w, int h, Panel *panel, DestructionTracker *destruct) {
  this->panel_ = panel;
  this->destruct_ = destruct;
  this->panel_w_ = w;
  this->panel_h_ = h;
}

void BallLayer::set_mode(bool active, bool breakout, bool pixel_collisions) {
  this->active_ = active;
  this->breakout_ = breakout;
  this->pixel_collisions_ = pixel_collisions;
}

void BallLayer::note_enabled(bool active) {
  if (active) {
    this->last_balls_ms_ = millis();
  } else {
    // The next erase pass restores the last frame's ball pixels
    this->balls_.clear();
  }
}

void BallLayer::set_ball_count(int v) {
  // Slider range is 1-20; clamp defensively — the spawn loop below trusts it
  this->ball_count_ = std::min(std::max(v, 0), 20);
}

void BallLayer::set_speed(float v) {
  if (v < 1.0f)
    v = 1.0f;
  this->ball_speed_ = v;
  // Renormalize live balls to the new speed, keeping their direction
  for (auto &b : this->balls_) {
    float mag = std::sqrt(b.vx * b.vx + b.vy * b.vy);
    if (mag < 0.001f) {
      float angle = rand_float() * 2.0f * (float) M_PI;
      b.vx = std::cos(angle) * v;
      b.vy = std::sin(angle) * v;
    } else {
      b.vx = b.vx / mag * v;
      b.vy = b.vy / mag * v;
    }
  }
}

void BallLayer::set_size_min(int v) {
  this->ball_size_min_ = std::min(std::max(v, 1), 5);
  this->reroll_ball_sizes_();
}

void BallLayer::set_size_max(int v) {
  this->ball_size_max_ = std::min(std::max(v, 1), 5);
  this->reroll_ball_sizes_();
}

void BallLayer::ball_size_range_(int &smin, int &smax) const {
  // Sliders may be crossed; treat the bounds symmetrically
  smin = std::min(this->ball_size_min_, this->ball_size_max_);
  smax = std::max(this->ball_size_min_, this->ball_size_max_);
}

void BallLayer::add_exclusion_rect(int x1, int y1, int x2, int y2) {
  // 1px margin so balls do not hug glyph edges; clamp to the panel
  x1 -= 1;
  y1 -= 1;
  x2 += 1;
  y2 += 1;
  if (x1 < 0)
    x1 = 0;
  if (y1 < 0)
    y1 = 0;
  if (x2 > this->panel_w_ - 1)
    x2 = this->panel_w_ - 1;
  if (y2 > this->panel_h_ - 1)
    y2 = this->panel_h_ - 1;
  if (x1 > x2 || y1 > y2)
    return;  // collapsed (e.g. emptied label) — blocks nothing
  this->rects_.push_back({x1, y1, x2, y2});
}

void BallLayer::commit_exclusion_rects() {
  this->rects_committed_ = true;
  // Relocate balls trapped by a (grown) rect after a layout change
  for (auto &b : this->balls_) {
    int ix = (int) std::roundf(b.x);
    int iy = (int) std::roundf(b.y);
    if (this->ball_area_blocked_(ix, iy, ix + b.size - 1, iy + b.size - 1))
      this->spawn_ball_(b);
  }
}

bool BallLayer::area_blocked_(int x1, int y1, int x2, int y2) const {
  if (x1 < 0 || y1 < 0 || x2 >= this->panel_w_ || y2 >= this->panel_h_)
    return true;  // screen border is a wall
  for (const auto &r : this->rects_) {
    if (x1 <= r.x2 && x2 >= r.x1 && y1 <= r.y2 && y2 >= r.y1)
      return true;
  }
  return false;
}

bool BallLayer::ball_area_blocked_(int x1, int y1, int x2, int y2) const {
  if (x1 < 0 || y1 < 0 || x2 >= this->panel_w_ || y2 >= this->panel_h_)
    return true;  // screen border is a wall
  if (!this->pixel_collisions_)
    return this->area_blocked_(x1, y1, x2, y2);
  // Pixel collision modes (breakout, pixel bounce): widget pixels are solid —
  // any live (non-black) background pixel under the sprite stops the ball;
  // destroyed (zeroed) pixels are free
  if (!this->panel_->bg_valid())
    return false;
  for (int y = y1; y <= y2; y++) {
    for (int x = x1; x <= x2; x++) {
      if (this->panel_->bg_word((size_t) y * this->panel_w_ + x) != 0)
        return true;
    }
  }
  return false;
}

void BallLayer::spawn_ball_(Ball &b) {
  int smin, smax;
  this->ball_size_range_(smin, smax);

  // Random direction; avoid near-axis angles (purely horizontal or vertical
  // bouncing looks broken)
  float dirx = 0.0f;
  float diry = 0.0f;
  for (int tries = 0; tries < 10; tries++) {
    float angle = rand_float() * 2.0f * (float) M_PI;
    dirx = std::cos(angle);
    diry = std::sin(angle);
    if (std::fabs(dirx) >= 0.25f && std::fabs(diry) >= 0.25f)
      break;
  }
  b.vx = dirx * this->ball_speed_;
  b.vy = diry * this->ball_speed_;

  const uint8_t *c = BALL_PALETTE[rand_int(0, BALL_PALETTE_SIZE - 1)];
  b.r = c[0];
  b.g = c[1];
  b.b = c[2];

  // Find a free spot for the full sprite; fall back to smaller sizes — a 1px
  // ball fits in any corridor between widgets
  for (int size = smax; size >= 1; size--) {
    for (int tries = 0; tries < 50; tries++) {
      int x = rand_int(0, this->panel_w_ - size);
      int y = rand_int(0, this->panel_h_ - size);
      if (!this->ball_area_blocked_(x, y, x + size - 1, y + size - 1)) {
        b.x = (float) x;
        b.y = (float) y;
        b.size = (uint8_t) size;
        return;
      }
    }
  }
  // Degenerate (panel fully covered): park a 1px ball at the center
  b.x = (float) (this->panel_w_ / 2);
  b.y = (float) (this->panel_h_ / 2);
  b.size = 1;
}

void BallLayer::reroll_ball_sizes_() {
  int smin, smax;
  this->ball_size_range_(smin, smax);
  for (auto &b : this->balls_) {
    int size = rand_int(smin, smax);
    int ix = (int) std::roundf(b.x);
    int iy = (int) std::roundf(b.y);
    if (this->ball_area_blocked_(ix, iy, ix + size - 1, iy + size - 1)) {
      this->spawn_ball_(b);  // new size AND new position
    } else {
      b.size = (uint8_t) size;
    }
  }
}

void BallLayer::update(std::vector<Pixel> &pixels) {
  if (!this->active_ || !this->rects_committed_) {
    this->balls_.clear();
    return;
  }

  // Lazy count sync with the slider
  while ((int) this->balls_.size() < this->ball_count_) {
    Ball b{};
    this->spawn_ball_(b);
    this->balls_.push_back(b);
  }
  if ((int) this->balls_.size() > this->ball_count_)
    this->balls_.resize(this->ball_count_);
  if (this->balls_.empty())
    return;

  uint32_t now = millis();
  this->destruct_->heal_destroyed(now);
  float dt = (float) (now - this->last_balls_ms_) / 1000.0f;
  if (dt <= 0.0f || dt > 0.1f)
    dt = 0.02f;  // nominal 20ms tick; also covers the first tick after enable
  this->last_balls_ms_ = now;

  for (auto &b : this->balls_) {
    float dx = b.vx * dt;
    float dy = b.vy * dt;
    // Substep so a single move never exceeds 1px: no tunneling through the
    // 1-2px corridors between widget rows
    int steps = (int) std::ceil(std::max(std::fabs(dx), std::fabs(dy)));
    if (steps < 1)
      steps = 1;
    if (steps > 8)
      steps = 8;
    float sx = dx / (float) steps;
    float sy = dy / (float) steps;

    for (int s = 0; s < steps; s++) {
      // Axes are resolved independently: hitting a wall reflects only that
      // axis' velocity, so the ball slides along widget edges. In breakout
      // mode the hit also destroys the pixels the ball bounced off.
      int ix = (int) std::roundf(b.x);
      int iy = (int) std::roundf(b.y);
      int nx = (int) std::roundf(b.x + sx);
      if (!this->ball_area_blocked_(nx, iy, nx + b.size - 1, iy + b.size - 1)) {
        b.x += sx;
      } else {
        if (this->breakout_)
          this->destruct_->destroy_area(nx, iy, nx + b.size - 1, iy + b.size - 1);
        this->bounce_ball_(b, true, sx, dt, steps, sx, sy);
      }
      ix = (int) std::roundf(b.x);
      int ny = (int) std::roundf(b.y + sy);
      if (!this->ball_area_blocked_(ix, ny, ix + b.size - 1, ny + b.size - 1)) {
        b.y += sy;
      } else {
        if (this->breakout_)
          this->destruct_->destroy_area(ix, ny, ix + b.size - 1, ny + b.size - 1);
        this->bounce_ball_(b, false, sy, dt, steps, sx, sy);
      }
    }

    int ix = (int) std::roundf(b.x);
    int iy = (int) std::roundf(b.y);
    for (int py = 0; py < b.size; py++) {
      for (int px = 0; px < b.size; px++) {
        pixels.push_back({(int16_t) (ix + px), (int16_t) (iy + py), b.r, b.g, b.b});
      }
    }
  }

  if (this->collisions_)
    this->resolve_ball_collisions_();
}

void BallLayer::jitter_ball_angle_(Ball &b) {
  const float max_jitter = 10.0f * (float) M_PI / 180.0f;
  float angle = (rand_float() * 2.0f - 1.0f) * max_jitter;
  float ca = std::cos(angle);
  float sa = std::sin(angle);
  float vx = b.vx * ca - b.vy * sa;
  float vy = b.vx * sa + b.vy * ca;
  b.vx = vx;
  b.vy = vy;
}

void BallLayer::bounce_ball_(Ball &b, bool horizontal, float inward, float dt, int steps, float &sx, float &sy) {
  b.vx = horizontal ? -b.vx : b.vx;
  b.vy = horizontal ? b.vy : -b.vy;
  this->jitter_ball_angle_(b);
  // The jitter can turn an almost-tangent bounce back into the wall; clamp
  // the reflected component to point away from it
  if (horizontal ? (b.vx * inward > 0.0f) : (b.vy * inward > 0.0f)) {
    if (horizontal)
      b.vx = -b.vx;
    else
      b.vy = -b.vy;
  }
  // The clamp changes the magnitude slightly — renormalize
  float mag = std::sqrt(b.vx * b.vx + b.vy * b.vy);
  if (mag > 0.001f) {
    float k = this->ball_speed_ / mag;
    b.vx *= k;
    b.vy *= k;
  }
  // Recompute the remaining substep deltas for this tick
  sx = (b.vx * dt) / (float) steps;
  sy = (b.vy * dt) / (float) steps;
}

void BallLayer::resolve_ball_collisions_() {
  int n = (int) this->balls_.size();
  for (int i = 0; i < n; i++) {
    Ball &a = this->balls_[i];
    for (int j = i + 1; j < n; j++) {
      Ball &b = this->balls_[j];
      // Circle approximation of the square sprites
      float ra = a.size * 0.5f;
      float rb = b.size * 0.5f;
      float dx = (b.x + rb) - (a.x + ra);
      float dy = (b.y + rb) - (a.y + ra);
      float min_dist = ra + rb;
      float dist2 = dx * dx + dy * dy;
      if (dist2 >= min_dist * min_dist || dist2 < 0.0001f)
        continue;
      float dist = std::sqrt(dist2);
      float nx = dx / dist;
      float ny = dy / dist;
      // Equal-mass elastic collision: swap the velocity components along the
      // collision normal (magnitudes are preserved), unless already separating
      float dvn = (a.vx - b.vx) * nx + (a.vy - b.vy) * ny;
      if (dvn <= 0.0f)
        continue;
      a.vx -= dvn * nx;
      a.vy -= dvn * ny;
      b.vx += dvn * nx;
      b.vy += dvn * ny;
      // Push the circles apart; skip the push if the target spot is blocked
      // (avoid shoving a ball into a widget or off-panel)
      float push = (min_dist - dist) * 0.5f + 0.05f;
      float nax = a.x - nx * push;
      float nay = a.y - ny * push;
      float nbx = b.x + nx * push;
      float nby = b.y + ny * push;
      int ax = (int) std::roundf(nax);
      int ay = (int) std::roundf(nay);
      if (!this->ball_area_blocked_(ax, ay, ax + a.size - 1, ay + a.size - 1)) {
        a.x = nax;
        a.y = nay;
      }
      int bx = (int) std::roundf(nbx);
      int by = (int) std::roundf(nby);
      if (!this->ball_area_blocked_(bx, by, bx + b.size - 1, by + b.size - 1)) {
        b.x = nbx;
        b.y = nby;
      }
    }
  }
}

}  // namespace esphome::weather_station

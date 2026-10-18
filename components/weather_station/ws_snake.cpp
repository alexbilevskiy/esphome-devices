#include "ws_snake.h"
#include "ws_destruction.h"
#include "esphome/core/log.h"
#include <cmath>
#include <cstdio>
#include <cstring>

namespace esphome::weather_station {

static const char *const TAG = "weather_station";

// Death hold: after dying the body stays frozen (drawn dark red, no
// stepping) for this long, then respawns. The YAML layer shows the score
// and the death reason on the bottom widget for the same duration.
static const uint32_t SNAKE_DEATH_HOLD_MS = 15000;
// Dark red body color while dead (hsv: hue 0, sat 1, value 0.25)
static const float SNAKE_DEAD_V = 0.25f;

// Snake Color = "gray": body brightness at the neck (hsv value; s = 0 makes
// hsv_to_rgb a pure grayscale). Brighter than the bottom widgets (80) and
// dimmer than the clock (255); the gradient falls to 60% toward the tail
// (~108), the head stays white (1.0) in both color modes.
static const float SNAKE_GRAY_V = 180.0f / 255.0f;

// HSV -> RGB888 (h in degrees [0, 360), s/v in [0, 1]); the s = 0 case
// (snake head) falls out naturally: c = 0 -> r = g = b = v
static void hsv_to_rgb(float h, float s, float v, uint8_t &r, uint8_t &g, uint8_t &b) {
  float c = v * s;
  float hp = h / 60.0f;
  if (hp >= 6.0f)
    hp -= 6.0f;
  float x = c * (1.0f - std::fabs(std::fmod(hp, 2.0f) - 1.0f));
  float r1 = 0, g1 = 0, b1 = 0;
  if (hp < 1.0f) {
    r1 = c;
    g1 = x;
  } else if (hp < 2.0f) {
    r1 = x;
    g1 = c;
  } else if (hp < 3.0f) {
    g1 = c;
    b1 = x;
  } else if (hp < 4.0f) {
    g1 = x;
    b1 = c;
  } else if (hp < 5.0f) {
    r1 = x;
    b1 = c;
  } else {
    r1 = c;
    b1 = x;
  }
  float m = v - c;
  r = (uint8_t) std::round((r1 + m) * 255.0f);
  g = (uint8_t) std::round((g1 + m) * 255.0f);
  b = (uint8_t) std::round((b1 + m) * 255.0f);
}

void SnakeLayer::bind(Panel *panel, DestructionTracker *destruct, StatusSink *sink) {
  this->panel_ = panel;
  this->destruct_ = destruct;
  this->sink_ = sink;
}

void SnakeLayer::setup(int w, int h, Panel *panel, DestructionTracker *destruct, StatusSink *sink) {
  this->bind(panel, destruct, sink);
  this->panel_w_ = w;
  this->panel_h_ = h;
  // Snake search scratch: 1-bit occupancy bitmap, 1-bit per-search visited
  // bitmap, an 8192-entry BFS ring queue and the 0-1 BFS distance maps
  // (glyph count, 1 byte + path length, 2 bytes per cell — gnaw mode only).
  // Only when the packed cell position fits uint16_t and never collides with
  // the SNAKE_NO_FOOD sentinel (y * panel_w + x < 0xFFFF)
  const size_t total_cells = (size_t) w * (size_t) h;
  if (total_cells < 0xFFFF) {
    this->occ_ = std::unique_ptr<uint8_t[]>((uint8_t *) alloc_big((total_cells + 7) / 8));
    this->visited_ = std::unique_ptr<uint8_t[]>((uint8_t *) alloc_big((total_cells + 7) / 8));
    this->queue_ = std::unique_ptr<uint16_t[]>((uint16_t *) alloc_big(SNAKE_QUEUE_CAP * sizeof(uint16_t)));
    this->dist_ = std::unique_ptr<uint8_t[]>((uint8_t *) alloc_big(total_cells));
    this->dist_len_ = std::unique_ptr<uint16_t[]>((uint16_t *) alloc_big(total_cells * sizeof(uint16_t)));
    std::memset(this->occ_.get(), 0, (total_cells + 7) / 8);
  }
}

void SnakeLayer::set_active(bool v) {
  if (v == this->active_)
    return;
  this->active_ = v;
  this->gnaw_ = false;
  this->gnaw_target_ = 0xFFFF;
  // Entering: the snake spawns on the first render tick with a valid
  // background snapshot (the widget map must exist before pathfinding
  // can run). Leaving: the next erase pass restores the last frame's
  // snake pixels. Score/best/deaths survive the switch in RAM.
  this->body_.clear();
  this->food_ = SNAKE_NO_FOOD;
  this->dead_until_ms_ = 0;  // cancel a running death hold
  // sink_ is wired in setup() — the restored Screensaver Mode select fires
  // on_value during its own setup (DATA priority), which runs BEFORE the
  // facade's setup (AFTER_CONNECTION). Nothing to clear then: the message
  // slot is empty until the first render tick anyway.
  if (this->sink_ != nullptr)
    this->sink_->clear_status_message();  // ... and its overlay text
}

void SnakeLayer::set_speed(float px_per_s) {
  // Slider range is 5-200 px/s. Above 50 px/s several steps run per 20ms
  // render tick (interval clamped to >= 5 ms).
  if (px_per_s < 5.0f)
    px_per_s = 5.0f;
  if (px_per_s > 200.0f)
    px_per_s = 200.0f;
  int interval = (int) std::round(1000.0f / px_per_s);
  if (interval < 5)
    interval = 5;
  this->interval_ms_ = (uint16_t) interval;
}

void SnakeLayer::set_color(const std::string &v) {
  // "gray": monochrome body gradient (SNAKE_GRAY_V at the neck -> 60% at the
  // tail, head stays white). Anything else ("rainbow" and unknown values)
  // keeps the fhlcd hue-drifting gradient.
  this->gray_ = (v == "gray");
}

void SnakeLayer::set_growth(int v) {
  // Slider range is 1-20; clamp defensively
  if (v < 1)
    v = 1;
  if (v > 20)
    v = 20;
  this->growth_ = v;
}

// Blocked cell for movement / spawn / food: panel border, snake body or a
// live widget pixel (the background snapshot IS the obstacle map — it is
// rewritten from the LVGL buffer on every flush, so it is always current).
bool SnakeLayer::cell_blocked_(int x, int y) const {
  if (x < 0 || x >= this->panel_w_ || y < 0 || y >= this->panel_h_)
    return true;  // panel border is a wall
  size_t idx = (size_t) y * this->panel_w_ + x;
  if (this->occ_ != nullptr && test_bit(this->occ_.get(), (int) idx))
    return true;  // snake body
  return this->panel_->bg_valid() && this->panel_->bg_word(idx) != 0;  // live widget pixel
}

// Free for pathfinding: same predicate, with one exempt cell (the BFS target
// or the vacating tail — both are reachable/occupied-but-leaving cells).
bool SnakeLayer::cell_free_(uint16_t idx, uint16_t exempt) const {
  if (idx == exempt)
    return true;
  if (this->occ_ != nullptr && test_bit(this->occ_.get(), (int) idx))
    return false;
  if (this->panel_->bg_valid() && this->panel_->bg_word(idx) != 0)
    return false;
  return true;
}

void SnakeLayer::update(std::vector<Pixel> &pixels) {
  if (!this->active_ || this->occ_ == nullptr)
    return;
  // The obstacle map must exist before the first spawn: without a snapshot
  // every cell would look free and the snake would spawn inside a glyph
  if (!this->panel_->bg_valid()) {
    this->body_.clear();
    this->food_ = SNAKE_NO_FOOD;
    return;
  }
  if (this->body_.empty()) {
    this->reset_();
    if (this->body_.empty())
      return;  // no free cell on the whole panel — retry on later ticks
    this->last_step_ms_ = millis();
  }

  // Death hold: the body is frozen dark red (drawn below), no stepping.
  // The respawn happens once the hold expires. Gnaw holes still heal.
  if (this->dead_until_ms_ != 0) {
    if ((int32_t) (millis() - this->dead_until_ms_) < 0) {
      this->destruct_->heal_destroyed(millis());
      const int w = this->panel_w_;
      const size_t n = this->body_.size();
      for (size_t i = 0; i < n; i++) {
        uint16_t pos = this->body_[i];
        pixels.push_back({(int16_t) (pos % w), (int16_t) (pos / w),
                          (uint8_t) (255 * SNAKE_DEAD_V), 0, 0});
      }
      return;
    }
    this->dead_until_ms_ = 0;
    this->reset_();
    this->sink_->clear_status_message();  // death overlay done — back to custom text
    if (this->body_.empty())
      return;  // no free cell — retry on later ticks
    this->last_step_ms_ = millis();
  }

  // Step pacing: accumulate steps due (interval can be shorter than the
  // 20ms render tick), capped so a pause never spawns a catch-up burst
  uint32_t now = millis();
  uint32_t interval = this->interval_ms_;
  if (interval < 1)
    interval = 1;
  int due = (int) ((now - this->last_step_ms_) / interval);
  if (due > 8)
    due = 8;
  bool died = false;
  for (int s = 0; s < due && !died; s++) {
    this->last_step_ms_ += interval;
    died = !this->step_once_();
  }
  if (died) {
    // Fresh snake gets a full interval before its first step
    this->last_step_ms_ = now;
  }

  // Gnaw holes heal on the shared Screensaver Heal Time (same destruction
  // machinery as breakout)
  this->destruct_->heal_destroyed(millis());

  // Draw the current state every render tick (pixels is rebuilt each tick
  // by the facade). Food first — the body wins shared pixels. (The dead body
  // is drawn early in the death-hold branch above.)
  const int w = this->panel_w_;
  if (this->food_ != SNAKE_NO_FOOD)
    pixels.push_back({(int16_t) (this->food_ % w), (int16_t) (this->food_ / w), 255, 0, 0});
  const size_t n = this->body_.size();
  // Running glow wave while ramming: a ~3-segment brightening lump sweeps
  // from the tail to the head within each strike cycle
  // (SNAKE_GNAW_INTERVAL_MS); segments inside the wave brighten with a
  // smooth profile (no position shifts — the body stays gap-free). The
  // strike lands when the wave reaches the head: the head keeps its cell
  // and additionally lunges into the glyph cell it is destroying (drawn on
  // top of the wall), and steer_ destroys 1 px on the synchronized timer.
  float wave = -100.0f;
  bool head_lunge = false;
  if (this->gnaw_ && n > 0) {
    uint32_t elapsed = millis() - this->gnaw_last_ms_;
    if (elapsed > SNAKE_GNAW_INTERVAL_MS)
      elapsed = SNAKE_GNAW_INTERVAL_MS;
    float p = (float) elapsed / (float) SNAKE_GNAW_INTERVAL_MS;
    wave = (1.0f - p) * (float) (n - 1);  // tail index (n-1) at p=0, head (0) at p=1
    head_lunge = wave <= SNAKE_GNAW_WAVE_HALF;
  }
  for (size_t i = 0; i < n; i++) {
    // Gradient body (port of the fhlcd snake render): hue drifts +7 deg per
    // step, segments fan out +60 deg head to tail, saturation and value fall
    // off toward the tail; the head is plain white. Gray mode ("Snake Color"
    // select): s = 0 makes hsv_to_rgb a pure grayscale with the same value
    // falloff — SNAKE_GRAY_V (180) at the neck down to ~108 at the tail;
    // the hue drift keeps running but has no visible effect at s = 0.
    float t = (float) i / (float) n;
    float hue = std::fmod(this->hue_ + t * 60.0f, 360.0f);
    float sat = 1.0f - t * 0.4f;
    float val = 1.0f - t * 0.4f;
    if (this->gray_) {
      sat = 0.0f;
      val = SNAKE_GRAY_V * (1.0f - t * 0.4f);
    }
    if (i == 0) {
      sat = 0.0f;
      val = 1.0f;
    }
    // Glow wave: brighten segments under the lump (peak at the wave center)
    float d = std::fabs((float) i - wave);
    if (d <= (float) SNAKE_GNAW_WAVE_HALF + 1.0f)
      val = std::min(1.0f, val + SNAKE_GNAW_GLOW * (1.0f - d / (SNAKE_GNAW_WAVE_HALF + 1.0f)));
    uint8_t r, g, b;
    hsv_to_rgb(hue, sat, val, r, g, b);
    uint16_t pos = this->body_[i];
    pixels.push_back({(int16_t) (pos % w), (int16_t) (pos / w), r, g, b});
    // Head lunge: keep the head cell occupied and additionally press into
    // the wall — the head "grows into" the glyph without leaving its cell
    if (i == 0 && head_lunge)
      pixels.push_back({(int16_t) (this->gnaw_target_ % w),
                        (int16_t) (this->gnaw_target_ / w), r, g, b});
  }
}

// One AI step. Returns false if the snake died (already reset by die_).
bool SnakeLayer::step_once_() {
  this->steer_();
  // Battering a wall: no movement this step (steer_ kept the direction —
  // stepping into the glyph would be death). The strikes happen inside
  // steer_ on the gnaw timer.
  if (this->gnaw_)
    return true;

  const int w = this->panel_w_;
  uint16_t head = this->body_[0];
  int hx = head % w;
  int hy = head / w;
  int nx = hx + this->dir_x_;
  int ny = hy + this->dir_y_;

  if (this->cell_blocked_(nx, ny)) {
    // Classify the death cause: own body vs glyph/border wall
    bool self = false;
    if (nx >= 0 && nx < w && ny >= 0 && ny < this->panel_h_) {
      size_t idx = (size_t) ny * w + nx;
      self = this->occ_ != nullptr && test_bit(this->occ_.get(), (int) idx);
    }
    this->die_(self ? "self" : "wall");
    return false;
  }

  uint16_t nh = (uint16_t) (ny * w + nx);
  this->body_.insert(this->body_.begin(), nh);
  set_bit(this->occ_.get(), (int) nh, true);
  if (nh == this->food_) {
    this->score_++;
    this->growth_pending_ += this->growth_ - 1;
    this->spawn_food_();
  } else if (this->growth_pending_ > 0) {
    // Growth in progress: the tail stays — the body gains one segment per
    // step until the pending growth is used up
    this->growth_pending_--;
  } else {
    uint16_t tail = this->body_.back();
    this->body_.pop_back();
    set_bit(this->occ_.get(), (int) tail, false);
  }
  this->hue_ = std::fmod(this->hue_ + 7.0f, 360.0f);
  return true;
}

void SnakeLayer::die_(const char *reason) {
  this->deaths_++;
  if (this->score_ > this->best_)
    this->best_ = this->score_;
  std::snprintf(this->death_reason_, sizeof(this->death_reason_), "%s", reason);
  ESP_LOGI(TAG, "snake died (%s): score=%d, best=%d, deaths=%d", reason, this->score_,
           this->best_, this->deaths_);
  // Freeze the body dark red for the death hold; the respawn (reset_)
  // happens in update() once the hold expires
  this->dead_until_ms_ = millis() + SNAKE_DEATH_HOLD_MS;
  this->gnaw_ = false;
  this->growth_pending_ = 0;
  // Publish the death overlay text via the status message slot (the YAML
  // layer renders it on the bottom widget); cleared on respawn
  this->sink_->set_status_message("snake died: score %d, reason: %s", this->score_, reason);
}

void SnakeLayer::reset_() {
  const int w = this->panel_w_;
  const int total = w * this->panel_h_;
  this->score_ = 0;
  this->dir_x_ = 1;
  this->dir_y_ = 0;
  this->gnaw_ = false;
  this->gnaw_target_ = 0xFFFF;
  this->food_ = SNAKE_NO_FOOD;
  this->growth_pending_ = 0;
  this->follow_tail_steps_ = 0;
  this->body_.clear();
  if (this->occ_ == nullptr)
    return;
  std::memset(this->occ_.get(), 0, ((size_t) total + 7) / 8);

  // Spawn the head at a free cell: rejection sampling first, then a linear
  // scan as the fallback (board nearly full)
  uint16_t head = SNAKE_NO_FOOD;
  for (int i = 0; i < 200; i++) {
    uint16_t idx = (uint16_t) (rand_int(0, this->panel_h_ - 1) * w + rand_int(0, w - 1));
    if (this->cell_free_(idx, SNAKE_NO_FOOD)) {
      head = idx;
      break;
    }
  }
  if (head == SNAKE_NO_FOOD) {
    for (uint16_t idx = 0; idx < (uint16_t) total; idx++) {
      if (this->cell_free_(idx, SNAKE_NO_FOOD)) {
        head = idx;
        break;
      }
    }
  }
  if (head == SNAKE_NO_FOOD)
    return;  // panel fully covered — retry on later ticks
  this->body_.push_back(head);
  set_bit(this->occ_.get(), (int) head, true);
  this->spawn_food_();
}

void SnakeLayer::spawn_food_() {
  const int w = this->panel_w_;
  // Any free cell goes — pocket apples are welcome, they make death traps
  for (int i = 0; i < 1000; i++) {
    uint16_t idx = (uint16_t) (rand_int(0, this->panel_h_ - 1) * w + rand_int(0, w - 1));
    if (this->cell_free_(idx, SNAKE_NO_FOOD)) {
      this->food_ = idx;
      // New food — new BFS tie-break rotation (see bfs_next_)
      this->bfs_rot_ = (uint8_t) rand_int(0, 3);
      return;
    }
  }
  this->food_ = SNAKE_NO_FOOD;  // board full — steer in survival mode
}

}  // namespace esphome::weather_station

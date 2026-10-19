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

// Ram (gnaw strain): before stepping onto a glyph the snake stands still for
// this long, then the pixel is destroyed and the stored step commits. Fixed
// duration — the strain is a spectacle, not a pace change, so it does not
// scale with Snake Speed.
static const uint32_t SNAKE_GNAW_MS = 1000;
// Strain wave: bright spots (a 50%-toward-white blend of the segment color)
// roll from the head toward the tail — segment i lights up while
// ((i - phase) mod SNAKE_WAVE_SPACING) < SNAKE_WAVE_WIDTH, phase advances
// one cell per SNAKE_WAVE_STEP_MS. Over the 1 s strain a ~30-segment body
// sees about four waves roll through. Not rendered in sim color mode (flat
// classification colors, the host parser matches exact RGB565 words).
static const uint32_t SNAKE_WAVE_STEP_MS = 40;
static const int SNAKE_WAVE_SPACING = 6;
static const int SNAKE_WAVE_WIDTH = 2;

// Snake Color = "gray": body brightness at the neck (hsv value; s = 0 makes
// hsv_to_rgb a pure grayscale). Brighter than the bottom widgets (80) and
// dimmer than the clock (255); the gradient falls to 60% toward the tail
// (~108), the head stays white (1.0) in both color modes.
static const float SNAKE_GRAY_V = 180.0f / 255.0f;

// Snake Color = "sim": flat magenta body, brighter magenta head. The host-side
// simulator (sim/) parses device screenshots by exact RGB565 word match —
// rgb565(255,0,255) and rgb565(180,0,180) do not occur anywhere else on the
// panel (glyph palette, icons, sky overlay), unlike the rainbow/white head
// colors which collide with the clock and icon pixels.
static const uint8_t SNAKE_SIM_BODY_V = 180;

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

void SnakeLayer::bind(Panel *panel, StatusSink *sink) {
  this->panel_ = panel;
  this->sink_ = sink;
}

void SnakeLayer::setup(int w, int h, Panel *panel, StatusSink *sink, DestructionTracker *destruct) {
  this->bind(panel, sink);
  this->destruct_ = destruct;
  this->panel_w_ = w;
  this->panel_h_ = h;
  // AI scratch: 1-bit occupancy bitmap, 1-bit per-search visited map, the
  // BFS ring queue and the tier-planner glyph seed list (~8 KB at 128x64).
  // Only when the packed cell position fits uint16_t and never collides with
  // the SNAKE_NO_FOOD sentinel (y * panel_w + x < 0xFFFF)
  const size_t total_cells = (size_t) w * (size_t) h;
  if (total_cells < 0xFFFF) {
    this->occ_ = std::unique_ptr<uint8_t[]>((uint8_t *) alloc_big((total_cells + 7) / 8));
    this->visited_ = std::unique_ptr<uint8_t[]>((uint8_t *) alloc_big((total_cells + 7) / 8));
    this->queue_ = std::unique_ptr<uint16_t[]>((uint16_t *) alloc_big(SNAKE_QUEUE_CAP * sizeof(uint16_t)));
    this->seeds_ = std::unique_ptr<uint16_t[]>((uint16_t *) alloc_big(SNAKE_SEEDS_CAP * sizeof(uint16_t)));
    std::memset(this->occ_.get(), 0, (total_cells + 7) / 8);
  }
}

void SnakeLayer::set_active(bool v) {
  if (v == this->active_)
    return;
  this->active_ = v;
  // Entering: the snake spawns on the first render tick. Leaving: the next
  // erase pass restores the last frame's snake pixels.
  // Score/best/deaths survive the switch in RAM.
  this->body_.clear();
  this->food_ = SNAKE_NO_FOOD;
  this->dead_until_ms_ = 0;  // cancel a running death hold
  this->gnaw_until_ms_ = 0;  // ... and a running gnaw strain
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
  // tail, head stays white). "sim": flat magenta classification colors for the
  // host-side simulator. Anything else ("rainbow" and unknown values) keeps
  // the hue-drifting gradient.
  this->gray_ = (v == "gray");
  this->sim_ = (v == "sim");
}

void SnakeLayer::set_growth(int v) {
  // Slider range is 1-20; clamp defensively
  if (v < 1)
    v = 1;
  if (v > 20)
    v = 20;
  this->growth_ = v;
}

bool SnakeLayer::body_at_(uint16_t idx) const {
  return this->occ_ != nullptr && test_bit(this->occ_.get(), (int) idx);
}

void SnakeLayer::update(std::vector<Pixel> &pixels) {
  if (!this->active_ || this->occ_ == nullptr)
    return;
  // Expire healed gnaw holes (same cadence as BallLayer's breakout holes)
  if (this->destruct_ != nullptr)
    this->destruct_->heal_destroyed(millis());
  if (this->body_.empty()) {
    this->reset_();
    if (this->body_.empty())
      return;  // no free cell on the whole panel — retry on later ticks
    this->last_step_ms_ = millis();
  }

  // Death hold: the body is frozen dark red (drawn below), no stepping.
  // The respawn happens once the hold expires.
  if (this->dead_until_ms_ != 0) {
    if ((int32_t) (millis() - this->dead_until_ms_) < 0) {
      const int w = this->panel_w_;
      for (uint16_t pos : this->body_) {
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

  // Ram (gnaw strain): the snake stands in front of the glyph it is about to
  // breach — no stepping while the timer runs (the waves are drawn below).
  // When the timer expires the stored step commits in this tick: commit_step_
  // re-checks glyph_at_ (a redraw may have cleared the cell meanwhile — then
  // it just steps without destroying) and moves the body. Pacing restarts
  // fresh, so the pause never spawns a catch-up burst.
  if (this->gnaw_until_ms_ != 0) {
    if ((int32_t) (millis() - this->gnaw_until_ms_) >= 0) {
      uint16_t target = this->gnaw_target_;
      this->gnaw_until_ms_ = 0;
      this->commit_step_(target);
      this->last_step_ms_ = millis();
    }
  } else {
    // Step pacing: accumulate steps due (interval can be shorter than the
    // 20ms render tick), capped so a pause never spawns a catch-up burst. A
    // ram strain started mid-series stops the rest of the series.
    uint32_t now = millis();
    uint32_t interval = this->interval_ms_;
    if (interval < 1)
      interval = 1;
    int due = (int) ((now - this->last_step_ms_) / interval);
    if (due > 8)
      due = 8;
    bool died = false;
    for (int s = 0; s < due && !died && this->gnaw_until_ms_ == 0; s++) {
      this->last_step_ms_ += interval;
      died = !this->step_once_();
    }
    if (died) {
      // Fresh snake gets a full interval before its first step
      this->last_step_ms_ = now;
    }
  }

  // Draw the current state every render tick (pixels is rebuilt each tick
  // by the facade). Food first — the body wins shared pixels. (The dead body
  // is drawn early in the death-hold branch above.)
  const int w = this->panel_w_;
  if (this->food_ != SNAKE_NO_FOOD)
    pixels.push_back({(int16_t) (this->food_ % w), (int16_t) (this->food_ / w), 255, 0, 0});
  const size_t n = this->body_.size();
  for (size_t i = 0; i < n; i++) {
    // Gradient body: hue drifts +7 deg per step, segments fan out +60 deg
    // head to tail, saturation and value fall off toward the tail; the head
    // is plain white. Gray mode ("Snake Color" select): s = 0 makes
    // hsv_to_rgb a pure grayscale with the same value falloff. Sim mode:
    // flat magenta body, brighter magenta head (classification colors).
    uint8_t r, g, b;
    if (this->sim_) {
      r = (i == 0) ? 255 : SNAKE_SIM_BODY_V;
      g = 0;
      b = r;
    } else {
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
      hsv_to_rgb(hue, sat, val, r, g, b);
    }
    // Ram strain: bright spots roll from the head toward the tail (segment
    // i lights up while ((i - phase) mod spacing) < width). Sim mode keeps
    // its flat classification colors — the host parser matches exact words.
    if (this->gnaw_until_ms_ != 0 && !this->sim_) {
      int phase = (int) ((millis() - this->gnaw_start_ms_) / SNAKE_WAVE_STEP_MS);
      int k = ((int) i - phase) % SNAKE_WAVE_SPACING;
      if (k < 0)
        k += SNAKE_WAVE_SPACING;
      if (k < SNAKE_WAVE_WIDTH) {
        r = (uint8_t) ((r + 255) / 2);
        g = (uint8_t) ((g + 255) / 2);
        b = (uint8_t) ((b + 255) / 2);
      }
    }
    uint16_t pos = this->body_[i];
    pixels.push_back({(int16_t) (pos % w), (int16_t) (pos / w), r, g, b});
  }
}

// One step: the AI picks the next cell (tier planner + safety gate, or the
// unwind fallback); a free cell is stepped onto immediately, a glyph starts
// the ram strain instead. Returns false if the snake died (already reset by
// die_).
bool SnakeLayer::step_once_() {
  const int w = this->panel_w_;
  uint16_t head = this->body_[0];
  uint16_t next;
  Plan plan =
      (this->food_ == SNAKE_NO_FOOD) ? Plan::None : this->plan_step_(head, this->food_, next);
  if (plan == Plan::None) {
    // No legal step: the head is sealed by its own body and the panel
    // border. Classify the death cause: own body vs border-only.
    bool self = false;
    static const int8_t DX[4] = {1, -1, 0, 0};
    static const int8_t DY[4] = {0, 0, 1, -1};
    int hx = head % w;
    int hy = head / w;
    for (int i = 0; i < 4; i++) {
      int nx = hx + DX[i];
      int ny = hy + DY[i];
      if (nx < 0 || nx >= w || ny < 0 || ny >= this->panel_h_)
        continue;
      if (this->body_at_((uint16_t) (ny * w + nx))) {
        self = true;
        break;
      }
    }
    this->die_(self ? "self" : "wall");
    return false;
  }

  // Ram: the chosen cell is terrain — do not step yet. The snake strains in
  // front of it for SNAKE_GNAW_MS (bright waves along the body, drawn in
  // update()), then the stored step commits when the strain timer expires.
  // The move was planned and tail-safety-checked; the body does not move
  // while straining, so the decision stays valid. Without a destruction
  // tracker the ram cannot produce a hole — step straight through like the
  // old behavior (unreachable in practice: setup() always wires it).
  if (this->destruct_ != nullptr && this->glyph_at_(next)) {
    this->gnaw_target_ = next;
    this->gnaw_start_ms_ = millis();
    this->gnaw_until_ms_ = this->gnaw_start_ms_ + SNAKE_GNAW_MS;
    return true;
  }

  this->commit_step_(next);
  return true;
}

// Execute the already-chosen step into `next`: stepping onto terrain
// destroys that glyph pixel first through the shared destruction tracker
// (bg word zeroed before the head moves in, so every erase/restore path and
// the AI itself see the hole from now on; healed after Screensaver Heal Time
// like breakout holes), then the body moves and eat/growth/hue apply. Split
// out of step_once_ so the ram-strain completion in update() commits the
// stored step the same way — with the re-check built in: a cell that stopped
// being terrain while the snake strained is just stepped onto.
void SnakeLayer::commit_step_(uint16_t next) {
  const int w = this->panel_w_;
  if (this->destruct_ != nullptr && this->glyph_at_(next))
    this->destruct_->destroy_area(next % w, next / w, next % w, next / w);

  this->body_.insert(this->body_.begin(), next);
  set_bit(this->occ_.get(), (int) next, true);
  if (next == this->food_) {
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
  this->growth_pending_ = 0;
  this->gnaw_until_ms_ = 0;  // unreachable while straining, cleared for symmetry
  // Publish the death overlay text via the status message slot (the YAML
  // layer renders it on the bottom widget); cleared on respawn
  this->sink_->set_status_message("score %d, reason: %s", this->score_, reason);
}

void SnakeLayer::reset_() {
  const int w = this->panel_w_;
  const int total = w * this->panel_h_;
  this->score_ = 0;
  this->food_ = SNAKE_NO_FOOD;
  this->growth_pending_ = 0;
  this->gnaw_until_ms_ = 0;
  this->body_.clear();
  if (this->occ_ == nullptr)
    return;
  std::memset(this->occ_.get(), 0, ((size_t) total + 7) / 8);

  // The body is empty at this point, so any cell goes — prefer a black one
  // (a glyph under the freshly spawned head would look dirty); before the
  // first background snapshot every cell reads as black anyway
  uint16_t head = (uint16_t) (rand_int(0, this->panel_h_ - 1) * w + rand_int(0, w - 1));
  for (int i = 0; i < 1000; i++) {
    uint16_t idx = (uint16_t) (rand_int(0, this->panel_h_ - 1) * w + rand_int(0, w - 1));
    if (!this->glyph_at_(idx)) {
      head = idx;
      break;
    }
  }
  this->body_.push_back(head);
  set_bit(this->occ_.get(), (int) head, true);
  this->spawn_food_();
}

void SnakeLayer::spawn_food_() {
  const int w = this->panel_w_;
  // Black cells only (bg word == 0): never on glyphs — inside letter cavities
  // is fine (those cells are black). Fallback to any non-body cell when the
  // body covers every black cell (degenerate); the AI can still gnaw its way
  // to glyph-placed food
  for (int i = 0; i < 1000; i++) {
    uint16_t idx = (uint16_t) (rand_int(0, this->panel_h_ - 1) * w + rand_int(0, w - 1));
    if (!this->body_at_(idx) && !this->glyph_at_(idx)) {
      this->food_ = idx;
      return;
    }
  }
  for (int i = 0; i < 1000; i++) {
    uint16_t idx = (uint16_t) (rand_int(0, this->panel_h_ - 1) * w + rand_int(0, w - 1));
    if (!this->body_at_(idx)) {
      this->food_ = idx;
      return;
    }
  }
  this->food_ = SNAKE_NO_FOOD;  // board full of body — die on the next step
}

}  // namespace esphome::weather_station

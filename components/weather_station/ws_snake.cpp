#include "ws_snake.h"
#include "ws_destruction.h"
#include "esphome/core/log.h"
#include <cmath>
#include <cstdio>
#include <cstring>
#include <utility>

namespace esphome::weather_station {

static const char *const TAG = "weather_station";

// Death hold: after dying the body stays frozen (drawn dark red, no
// stepping) for this long, then respawns. The YAML layer shows the score
// and the death reason on the bottom widget for the same duration.
static const uint32_t SNAKE_DEATH_HOLD_MS = 15000;
// Dark red body color while dead (hsv: hue 0, sat 1, value 0.25)
static const float SNAKE_DEAD_V = 0.25f;

// Serpentarium corpse lifetime: a dead snake's body stays dark red and
// remains a wall for this long, then despawns and the slot respawns a fresh
// snake (endless mode). The expiry is also the anti-deadlock guard: a corpse
// curling around a food pocket would seal it permanently — the planner
// treats corpses as absolute walls (gnawable terrain only), so the survivors
// unwound forever (observed on hardware, 2026-10). Same duration as the
// single death hold for uniformity.
static const uint32_t SNAKE_CORPSE_MS = 15000;

// Single-mode catch-up cap: steps due per render tick (speeds above 50 px/s
// need several steps per 20ms tick). The serpentarium has its own cap —
// SNAKE_SERP_STEP_CATCHUP_MAX below.
static constexpr int SNAKE_STEP_CATCHUP_MAX = 8;

// Serpentarium catch-up cap: steps due per render tick per snake. Two (not
// one) lets the debt-based pacing in step_unit_ spend the second step only
// when a tick runs long, so real-time speed holds at moderate FPS drops — a
// hard 1 step/snake/tick bound made every FPS drop scale the whole game down
// smoothly (one cell per tick regardless of elapsed time). The worst case
// stays at 2n AI steps per tick (20 at 10 snakes) — half the
// 40-steps-per-tick equilibrium that cratered the render loop to ~5 fps
// (2026-10). The cap ignores the accrued debt, so slow ticks cannot rebuild
// the catch-up burst feedback loop.
static constexpr int SNAKE_SERP_STEP_CATCHUP_MAX = 2;

// Serpentarium per-tick AI budget: total steps across ALL snakes per render
// tick (snake_count_ + this). Bounds the slow-tick equilibrium at n+2 AI
// steps instead of 2n — the per-snake catch-up cap alone still lets a slow
// tick double the AI work, and a slower tick accrues more debt (a feedback
// loop). The budget is distributed in the rotated order: every snake is
// guaranteed one step, the +2 go to the most-debt snakes first. At a healthy
// 50 FPS nobody needs more than 1 step/tick and the budget never binds.
static constexpr int SNAKE_SERP_STEP_BUDGET_EXTRA = 2;

// Food top-up backoff: when a placement sweep finds no free cell (long
// snakes covering the black cells), retrying every render tick burned 2000
// rand draws per missing item forever. After a failed sweep the top-up is
// silenced for this long.
static constexpr uint32_t SNAKE_FOOD_RETRY_MS = 1000;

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

// Snake Color = "random": solid vivid base hues (drawn at s = 1, brightness
// falling to 60% toward the tail — the gray falloff) picked per snake by
// shuffling this pool each round — distinct hues, two snakes never look
// alike. One entry per SNAKE_MAX_UNITS. Red (~0 deg) is excluded: a
// full-brightness red head is exactly the food color. Blue (~240 deg) is
// excluded too: noticeably dimmer than the rest on HUB75 panels — the
// "invisible shade" case.
static const float SNAKE_RANDOM_HUES[SNAKE_MAX_UNITS] = {30.0f,  55.0f,  90.0f, 120.0f, 155.0f,
                                                         180.0f, 200.0f, 280.0f, 310.0f, 335.0f};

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
  // AI scratch: 1-bit layer-wide occupancy bitmap (all snakes — this is what
  // the AI treats as walls), 1-bit per-search visited map, the BFS ring
  // queue + parallel per-entry y array (division-free cell decode, see
  // ws_snake_ai.cpp) and the tier-planner glyph seed list (~11 KB at 128x64).
  // The per-unit occupancy bitmaps (1 KB each) are allocated lazily in
  // build_units_(). Only when the packed cell position fits uint16_t and
  // never collides with the 0xFFFF reserved value (y * panel_w + x < 0xFFFF)
  const size_t total_cells = (size_t) w * (size_t) h;
  if (total_cells < 0xFFFF) {
    this->occ_any_ = std::unique_ptr<uint8_t[]>((uint8_t *) alloc_big((total_cells + 7) / 8));
    this->visited_ = std::unique_ptr<uint8_t[]>((uint8_t *) alloc_big((total_cells + 7) / 8));
    this->queue_ = std::unique_ptr<uint16_t[]>((uint16_t *) alloc_big(SNAKE_QUEUE_CAP * sizeof(uint16_t)));
    this->queue_y_ = std::unique_ptr<uint8_t[]>((uint8_t *) alloc_big(SNAKE_QUEUE_CAP));
    this->seeds_ = std::unique_ptr<uint16_t[]>((uint16_t *) alloc_big(SNAKE_SEEDS_CAP * sizeof(uint16_t)));
    std::memset(this->occ_any_.get(), 0, (total_cells + 7) / 8);
  }
}

void SnakeLayer::set_mode(bool active, bool serpentarium) {
  if (active == this->active_ && serpentarium == this->serpentarium_)
    return;
  this->active_ = active;
  this->serpentarium_ = serpentarium;
  // Entering: the units spawn on the first render tick (update() rebuilds
  // them whenever the unit count drifted from the expected one). Leaving:
  // the next erase pass restores the last frame's snake pixels.
  // best/deaths survive the switch in RAM.
  this->units_.clear();
  this->foods_.clear();
  // sink_ is wired in setup() — the restored Screensaver Mode select fires
  // on_value during its own setup (DATA priority), which runs BEFORE the
  // facade's setup (AFTER_CONNECTION). Nothing to clear then: the message
  // slot is empty until the first render tick anyway.
  if (this->sink_ != nullptr)
    this->sink_->clear_status_message();  // ... and its overlay text
}

void SnakeLayer::set_count(int v) {
  // Slider range is 2-10; clamp defensively. A change while the serpentarium
  // is active rebuilds the units (full respawn) on the next render tick.
  // Single mode ignores it until the mode is entered.
  if (v < 2)
    v = 2;
  if (v > (int) SNAKE_MAX_UNITS)
    v = (int) SNAKE_MAX_UNITS;
  this->snake_count_ = v;
  if (this->serpentarium_)
    this->units_.clear();
}

void SnakeLayer::set_food_count(int v) {
  // Slider range is 1-5; clamp defensively. The food list is topped up to
  // this target once per render tick; lowering it lets the excess be eaten
  // away without replacement. Single mode ignores it (target is always 1).
  if (v < 1)
    v = 1;
  if (v > 5)
    v = 5;
  this->food_count_ = v;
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
  // host-side simulator. "random": a solid vivid hue per snake from the
  // shuffled pool (SNAKE_RANDOM_HUES). Anything else ("rainbow" and unknown
  // values) keeps the hue-drifting gradient.
  this->gray_ = (v == "gray");
  this->sim_ = (v == "sim");
  this->random_ = (v == "random");
}

void SnakeLayer::set_growth(int v) {
  // Slider range is 1-20; clamp defensively
  if (v < 1)
    v = 1;
  if (v > 20)
    v = 20;
  this->growth_ = v;
}

void SnakeLayer::update(std::vector<Pixel> &pixels) {
  if (!this->active_ || this->occ_any_ == nullptr)
    return;
  // Expire healed gnaw holes (same cadence as BallLayer's breakout holes)
  if (this->destruct_ != nullptr)
    this->destruct_->heal_destroyed(millis());

  // (Re)build the units whenever the count drifted from the expected one —
  // after a mode switch, a Serpentarium Snakes change, or the first tick
  // after setup() (the restored select/number fire before the facade's
  // setup(), so the spawn happens here)
  const size_t expected = this->serpentarium_ ? (size_t) this->snake_count_ : 1;
  if (this->units_.size() != expected) {
    this->build_units_(expected);
    this->reset_round_();
    if (this->units_.empty())
      return;
  }

  if (this->serpentarium_)
    this->update_serpentarium_(pixels);
  else
    this->update_single_(pixels);
}

void SnakeLayer::update_single_(std::vector<Pixel> &pixels) {
  SnakeUnit &s = this->units_[0];
  if (s.body_.empty()) {
    this->reset_round_();
    if (s.body_.empty())
      return;  // no free cell on the whole panel — retry on later ticks
  }

  // Death hold: the body is frozen dark red (drawn by draw_), no stepping.
  // The respawn happens once the hold expires.
  if (s.dead_until_ms_ != 0) {
    if ((int32_t) (millis() - s.dead_until_ms_) < 0) {
      this->draw_(pixels);
      return;
    }
    s.dead_until_ms_ = 0;
    this->reset_round_();
    this->sink_->clear_status_message();  // death overlay done — back to custom text
    if (s.body_.empty())
      return;  // no free cell — retry on later ticks
  }

  this->step_unit_(s, SNAKE_STEP_CATCHUP_MAX);
  this->draw_(pixels);
}

void SnakeLayer::update_serpentarium_(std::vector<Pixel> &pixels) {
  // Corpse expiry sweep: dead bodies stay walls for SNAKE_CORPSE_MS, then
  // free their cells and the slot respawns a fresh snake (endless mode —
  // no rounds, no winners; the population dips for the corpse window and
  // recovers). The expiry is also the anti-deadlock guard: a corpse curling
  // around a food pocket would seal it permanently (the planner treats
  // corpses as absolute walls, so the survivors would unwind forever).
  const uint32_t now_ms = millis();
  for (SnakeUnit &s : this->units_) {
    if (!s.alive_ && !s.body_.empty() && s.corpse_until_ms_ != 0 &&
        (int32_t) (now_ms - s.corpse_until_ms_) >= 0) {
      ESP_LOGI(TAG, "serpentarium: snake %d corpse despawned", this->unit_index_(&s) + 1);
      this->despawn_corpse_(s);
      this->respawn_unit_(s);
      ESP_LOGI(TAG, "serpentarium: snake %d respawned (alive=%d)",
               this->unit_index_(&s) + 1, this->alive_count_());
    }
  }

  // Per-tick AI budget: snake_count_ + SNAKE_SERP_STEP_BUDGET_EXTRA steps
  // across ALL snakes, spent in the rotated order (every snake is guaranteed
  // one step; the extras go to the most-debt ones first). Bounds the
  // slow-tick equilibrium: the per-snake catch-up cap alone let a slow tick
  // double the AI work (debt → 2 steps each → slower tick → more debt).
  const size_t n = this->units_.size();
  int budget = (int) n + SNAKE_SERP_STEP_BUDGET_EXTRA;
  const size_t start = this->rotate_++ % n;
  for (size_t k = 0; k < n; k++) {
    SnakeUnit &s = this->units_[(start + k) % n];
    if (!s.alive_ || s.body_.empty())
      continue;  // corpse or inert (scratch allocation failed)
    int due_cap = SNAKE_SERP_STEP_CATCHUP_MAX;
    if (due_cap > budget)
      due_cap = budget;
    if (due_cap <= 0)
      break;  // budget spent — the debt carries the rest to the next tick
    budget -= this->step_unit_(s, due_cap);
  }

  // Keep the food list at the target count (eaten items were replaced inside
  // commit_step_; this catches a lowered/raised Serpentarium Food slider and
  // the degenerate no-free-cell case)
  this->top_up_foods_();
  this->draw_(pixels);
}

int SnakeLayer::step_unit_(SnakeUnit &s, int max_due) {
  // Ram (gnaw strain): the snake stands in front of the glyph it is about to
  // breach — no stepping while the timer runs (the waves are drawn in
  // draw_()). When the timer expires the stored step commits in this tick:
  // finish_gnaw_ re-validates it (another serpentarium snake may have taken
  // the target cell meanwhile) and commit_step_ re-checks glyph_at_ (a
  // redraw may have cleared the cell meanwhile — then it just steps without
  // destroying). Pacing restarts fresh, so the pause never spawns a
  // catch-up burst.
  if (s.gnaw_until_ms_ != 0) {
    if ((int32_t) (millis() - s.gnaw_until_ms_) >= 0) {
      this->finish_gnaw_(s);
      return 1;  // the strain completion commits one step
    }
    return 0;
  }
  // Step pacing: accumulate steps due (interval can be shorter than the
  // 20ms render tick), capped at `max_due` so a pause never spawns a
  // catch-up burst. The cap is also the render-loop's survival bound: when
  // ticks run slow, the accrued debt would otherwise pin every snake at the
  // cap and keep the tick slow forever (5 snakes × 8 burst steps cratered
  // the device to ~5 fps). The serpentarium slices a per-tick budget
  // (snake_count_ + 2) across the units instead of a flat per-snake cap —
  // see update_serpentarium_. A ram strain started mid-series stops the
  // rest of the series.
  uint32_t now = millis();
  uint32_t interval = this->interval_ms_;
  if (interval < 1)
    interval = 1;
  int due = (int) ((now - s.last_step_ms_) / interval);
  if (due > max_due)
    due = max_due;
  bool died = false;
  int taken = 0;
  for (int k = 0; k < due && !died && s.gnaw_until_ms_ == 0; k++) {
    s.last_step_ms_ += interval;
    died = !this->step_once_(s);
    taken++;
  }
  if (died) {
    // Fresh snake gets a full interval before its first step
    s.last_step_ms_ = now;
  }
  return taken;
}

void SnakeLayer::finish_gnaw_(SnakeUnit &s) {
  uint16_t target = s.gnaw_target_;
  s.gnaw_until_ms_ = 0;
  // The 1s strain is a vulnerable window: re-validate the stored step
  // against the world as it is NOW. Another serpentarium snake may have
  // occupied the target cell (the head would slam into it) or boxed the
  // head in (the stored step would seal it) — either way the gnawing snake
  // dies instead of committing. In single mode there are no other snakes
  // and the body did not move while straining, so the re-check trivially
  // reproduces the plan-time verdict.
  if (this->any_body_at_(target) || !this->step_safe_(s, target)) {
    this->die_(s, "snake");
    return;
  }
  this->commit_step_(s, target);
  s.last_step_ms_ = millis();
}

// One step: the AI picks the next cell (tier planner + safety gate, or the
// unwind fallback); a free cell is stepped onto immediately, a glyph starts
// the ram strain instead. Returns false if the snake died (already handled
// by die_).
bool SnakeLayer::step_once_(SnakeUnit &s) {
  uint16_t head = s.body_[0];
  uint16_t next;
  Plan plan = this->foods_.empty() ? Plan::None : this->plan_step_(s, head, next);
  if (plan == Plan::None) {
    this->die_sealed_(s, head);
    return false;
  }

  // Ram: the chosen cell is terrain — do not step yet. The snake strains in
  // front of it for SNAKE_GNAW_MS (bright waves along the body, drawn in
  // draw_()), then the stored step commits when the strain timer expires.
  // The move was planned and tail-safety-checked; the body does not move
  // while straining, so the decision stays valid (and is re-validated in
  // finish_gnaw_ when the strain ends). Without a destruction tracker the
  // ram cannot produce a hole — step straight through like the old behavior
  // (unreachable in practice: setup() always wires it).
  if (this->destruct_ != nullptr && this->glyph_at_(next)) {
    s.gnaw_target_ = next;
    s.gnaw_start_ms_ = millis();
    s.gnaw_until_ms_ = s.gnaw_start_ms_ + SNAKE_GNAW_MS;
    return true;
  }

  this->commit_step_(s, next);
  return true;
}

// No legal step anywhere: classify the death cause by the head's neighbors —
// another snake or a corpse adjacent = "snake" (serpentarium), own body =
// "self", border-only = "wall" — then die.
void SnakeLayer::die_sealed_(SnakeUnit &s, uint16_t head) {
  bool self = false, other = false;
  static const int8_t DX[4] = {1, -1, 0, 0};
  static const int8_t DY[4] = {0, 0, 1, -1};
  const int w = this->panel_w_;
  int hx = head % w;
  int hy = head / w;
  for (int i = 0; i < 4; i++) {
    int nx = hx + DX[i];
    int ny = hy + DY[i];
    if (nx < 0 || nx >= w || ny < 0 || ny >= this->panel_h_)
      continue;
    uint16_t nb = (uint16_t) (ny * w + nx);
    if (this->own_body_at_(s, nb))
      self = true;
    else if (this->any_body_at_(nb))
      other = true;
  }
  this->die_(s, other ? "snake" : (self ? "self" : "wall"));
}

// Execute the already-chosen step into `next`: stepping onto terrain
// destroys that glyph pixel first through the shared destruction tracker
// (bg word zeroed before the head moves in, so every erase/restore path and
// the AI itself see the hole from now on; healed after Screensaver Heal Time
// like breakout holes), then the body moves and eat/growth/hue apply. Split
// out of step_once_ so the ram-strain completion in update() commits the
// stored step the same way — with the re-check built in: a cell that stopped
// being terrain while the snake strained is just stepped onto.
void SnakeLayer::commit_step_(SnakeUnit &s, uint16_t next) {
  const int w = this->panel_w_;
  if (this->destruct_ != nullptr && this->glyph_at_(next))
    this->destruct_->destroy_area(next % w, next / w, next % w, next / w);

  s.body_.insert(s.body_.begin(), next);
  set_bit(s.occ_.get(), (int) next, true);
  set_bit(this->occ_any_.get(), (int) next, true);
  if (this->is_food_(next)) {
    // Eat: remove that item and let the next top-up (or the immediate one
    // below) replace it, so the count stays at the target
    for (size_t fi = 0; fi < this->foods_.size(); fi++) {
      if (this->foods_[fi] == next) {
        this->foods_.erase(this->foods_.begin() + fi);
        break;
      }
    }
    s.score_++;
    s.growth_pending_ += this->growth_ - 1;
    this->top_up_foods_();
  } else if (s.growth_pending_ > 0) {
    // Growth in progress: the tail stays — the body gains one segment per
    // step until the pending growth is used up
    s.growth_pending_--;
  } else {
    uint16_t tail = s.body_.back();
    s.body_.pop_back();
    set_bit(s.occ_.get(), (int) tail, false);
    set_bit(this->occ_any_.get(), (int) tail, false);
  }
  // Hue drift: +7 deg per step, the rainbow "living gradient". Random mode
  // skips it — the solid per-snake hue stays constant for the snake's life.
  if (!this->random_)
    s.hue_ = std::fmod(s.hue_ + 7.0f, 360.0f);
}

void SnakeLayer::die_(SnakeUnit &s, const char *reason) {
  this->deaths_++;
  if (s.score_ > this->best_)
    this->best_ = s.score_;
  std::snprintf(this->death_reason_, sizeof(this->death_reason_), "%s", reason);
  s.growth_pending_ = 0;
  s.gnaw_until_ms_ = 0;  // a corpse must not keep straining
  if (this->serpentarium_) {
    // Instant elimination: the body stays dark red and remains a wall
    // (occupancy bits stay set in occ_any_) until it despawns after
    // SNAKE_CORPSE_MS — the sweep then respawns a fresh snake in the slot
    // (endless mode). No hold, no overlay text — the battle continues
    // without this snake.
    s.alive_ = false;
    s.corpse_until_ms_ = millis() + SNAKE_CORPSE_MS;
    ESP_LOGI(TAG, "serpentarium: snake %d died (%s), score=%d, alive=%d",
             this->unit_index_(&s) + 1, reason, s.score_, this->alive_count_());
    return;
  }
  ESP_LOGI(TAG, "snake died (%s): score=%d, best=%d, deaths=%d", reason, s.score_,
           this->best_, this->deaths_);
  // Freeze the body dark red for the death hold; the respawn (reset_round_)
  // happens in update() once the hold expires
  s.dead_until_ms_ = millis() + SNAKE_DEATH_HOLD_MS;
  // Publish the death overlay text via the status message slot (the YAML
  // layer renders it on the bottom widget); cleared on respawn
  this->sink_->set_status_message("score %d, reason: %s", s.score_, reason);
}

void SnakeLayer::despawn_corpse_(SnakeUnit &s) {
  for (uint16_t pos : s.body_) {
    int idx = (int) pos;
    set_bit(s.occ_.get(), idx, false);
    set_bit(this->occ_any_.get(), idx, false);
  }
  s.body_.clear();
  s.corpse_until_ms_ = 0;
}

int SnakeLayer::alive_count_() const {
  int n = 0;
  for (const SnakeUnit &s : this->units_) {
    if (s.alive_ && !s.body_.empty())
      n++;
  }
  return n;
}

void SnakeLayer::build_units_(size_t n) {
  const size_t total = (size_t) this->panel_w_ * (size_t) this->panel_h_;
  this->units_.clear();
  this->units_.resize(n);
  // Packed cell positions must fit uint16_t (same guard as the layer
  // scratch in setup())
  if (total >= 0xFFFF)
    return;
  for (SnakeUnit &s : this->units_) {
    s.occ_ = std::unique_ptr<uint8_t[]>((uint8_t *) alloc_big((total + 7) / 8));
    if (s.occ_ != nullptr)
      std::memset(s.occ_.get(), 0, (total + 7) / 8);
  }
}

void SnakeLayer::respawn_unit_(SnakeUnit &s) {
  const int w = this->panel_w_;
  const int total = w * this->panel_h_;
  s.score_ = 0;
  s.growth_pending_ = 0;
  s.gnaw_until_ms_ = 0;
  s.gnaw_start_ms_ = 0;
  s.dead_until_ms_ = 0;
  s.corpse_until_ms_ = 0;
  s.target_food_ = 0xFFFF;
  s.target_age_ = 0;
  s.alive_ = true;
  s.body_.clear();
  if (s.occ_ == nullptr)
    return;  // scratch allocation failed — this unit stays inert
  std::memset(s.occ_.get(), 0, ((size_t) total + 7) / 8);
  // Base hue: random mode picks a vivid pool entry no other unit currently
  // wears (distinct hues by construction while the pool holds out; every
  // respawn re-rolls) — falls back to a random entry when all 10 are taken.
  // Single mode keeps the classic green start; the serpentarium spreads the
  // snakes across the color wheel (by slot, so the palette stays stable
  // across respawns)
  if (this->random_) {
    int free_idx[SNAKE_MAX_UNITS];
    int n_free = 0;
    for (int p = 0; p < (int) SNAKE_MAX_UNITS; p++) {
      bool taken = false;
      for (const SnakeUnit &u : this->units_) {
        // Only units actually on the field wear their hue (an empty body is
        // not drawn; corpses render dark red regardless of hue)
        if (&u != &s && u.alive_ && !u.body_.empty() && u.hue_ == SNAKE_RANDOM_HUES[p])
          taken = true;
      }
      if (!taken)
        free_idx[n_free++] = p;
    }
    s.hue_ = (n_free > 0) ? SNAKE_RANDOM_HUES[free_idx[rand_int(0, n_free - 1)]]
                          : SNAKE_RANDOM_HUES[rand_int(0, (int) SNAKE_MAX_UNITS - 1)];
  } else {
    s.hue_ = this->serpentarium_
                 ? (float) this->unit_index_(&s) * 360.0f / (float) this->units_.size()
                 : 120.0f;
  }
  // The body is empty at this point, so any cell goes — prefer a black one
  // (a glyph under the freshly spawned head would look dirty) that no other
  // unit or corpse occupies; before the first background snapshot every cell
  // reads as black anyway
  uint16_t head = (uint16_t) (rand_int(0, this->panel_h_ - 1) * w + rand_int(0, w - 1));
  for (int t = 0; t < 1000; t++) {
    uint16_t idx = (uint16_t) (rand_int(0, this->panel_h_ - 1) * w + rand_int(0, w - 1));
    if (!this->any_body_at_(idx) && !this->glyph_at_(idx)) {
      head = idx;
      break;
    }
  }
  s.body_.push_back(head);
  set_bit(s.occ_.get(), (int) head, true);
  set_bit(this->occ_any_.get(), (int) head, true);
  s.last_step_ms_ = millis();
}

void SnakeLayer::reset_round_() {
  const int total = this->panel_w_ * this->panel_h_;
  this->foods_.clear();
  if (this->occ_any_ == nullptr)
    return;
  std::memset(this->occ_any_.get(), 0, ((size_t) total + 7) / 8);
  for (SnakeUnit &s : this->units_)
    this->respawn_unit_(s);
  this->top_up_foods_();
}

void SnakeLayer::top_up_foods_() {
  const int w = this->panel_w_;
  // Target: the serpentarium slider, always 1 in single mode
  const size_t target = this->serpentarium_ ? (size_t) this->food_count_ : 1;
  if (this->foods_.size() >= target) {
    this->foods_retry_ms_ = 0;
    return;
  }
  // Backoff: when a full sweep finds no placeable cell (long snakes covering
  // the black cells), a fresh 2000-draw sweep every render tick burned CPU
  // forever — silence the retries for SNAKE_FOOD_RETRY_MS instead.
  uint32_t now = millis();
  if (this->foods_retry_ms_ != 0 && (int32_t) (now - this->foods_retry_ms_) < 0)
    return;
  // Black cells only (bg word == 0): never on glyphs — inside letter cavities
  // is fine (those cells are black). Never on a snake body — any snake's or a
  // corpse's (occ_any_) — and never on another food. Fallback to any non-body
  // cell when the bodies cover every black cell (degenerate); the AI can
  // still gnaw its way to glyph-placed food. When nothing fits, the list
  // stays short and the sweep is retried after the backoff.
  while (this->foods_.size() < target) {
    uint16_t placed = 0xFFFF;
    for (int i = 0; i < 1000 && placed == 0xFFFF; i++) {
      uint16_t idx = (uint16_t) (rand_int(0, this->panel_h_ - 1) * w + rand_int(0, w - 1));
      if (!this->any_body_at_(idx) && !this->glyph_at_(idx) && !this->is_food_(idx))
        placed = idx;
    }
    for (int i = 0; i < 1000 && placed == 0xFFFF; i++) {
      uint16_t idx = (uint16_t) (rand_int(0, this->panel_h_ - 1) * w + rand_int(0, w - 1));
      if (!this->any_body_at_(idx) && !this->is_food_(idx))
        placed = idx;
    }
    if (placed == 0xFFFF) {
      this->foods_retry_ms_ = now + SNAKE_FOOD_RETRY_MS;  // board full of bodies
      break;
    }
    this->foods_retry_ms_ = 0;
    this->foods_.push_back(placed);
  }
}

void SnakeLayer::draw_(std::vector<Pixel> &pixels) {
  const int w = this->panel_w_;
  // Foods first — the body wins shared pixels. Not drawn during the
  // single-mode death hold (the game is over for that snake; the old
  // death-hold branch returned before the food for the same reason).
  // (The dead body is drawn below in dark red.)
  const bool hold = !this->serpentarium_ && !this->units_.empty() &&
                    this->units_[0].dead_until_ms_ != 0;
  if (!hold) {
    for (uint16_t f : this->foods_)
      pixels.push_back({(int16_t) (f % w), (int16_t) (f / w), 255, 0, 0});
  }
  for (SnakeUnit &s : this->units_) {
    // Single mode: dark red while the death hold runs. Serpentarium: dark
    // red while the corpse lingers (despawns after SNAKE_CORPSE_MS).
    const bool dead = this->serpentarium_ ? !s.alive_ : (s.dead_until_ms_ != 0);
    const size_t n = s.body_.size();
    for (size_t i = 0; i < n; i++) {
      // Gradient body: hue drifts +7 deg per step, segments fan out +60 deg
      // head to tail, saturation and value fall off toward the tail. The
      // head is plain white in single mode; in the serpentarium it is the
      // snake's own bright color (its hue at full saturation/value) so the
      // snakes are tellable apart. Gray mode ("Snake Color" select): s = 0
      // makes hsv_to_rgb a pure grayscale with the same value falloff, heads
      // stay white. Random mode: solid hue per snake — no fan, no drift,
      // saturation stays 1 and only the brightness falls toward the tail.
      // Sim mode: flat magenta body, brighter magenta head
      // (classification colors).
      uint8_t r, g, b;
      if (dead) {
        r = (uint8_t) (255 * SNAKE_DEAD_V);
        g = 0;
        b = 0;
      } else if (this->sim_) {
        r = (i == 0) ? 255 : SNAKE_SIM_BODY_V;
        g = 0;
        b = r;
      } else {
        float t = (float) i / (float) n;
        float hue = std::fmod(s.hue_ + t * 60.0f, 360.0f);
        float sat = 1.0f - t * 0.4f;
        float val = 1.0f - t * 0.4f;
        if (this->gray_) {
          sat = 0.0f;
          val = SNAKE_GRAY_V * (1.0f - t * 0.4f);
        } else if (this->random_) {
          hue = s.hue_;
          sat = 1.0f;
          val = 1.0f - t * 0.4f;
        }
        if (i == 0) {
          sat = (!this->gray_ && this->serpentarium_) ? 1.0f : 0.0f;
          val = 1.0f;
        }
        hsv_to_rgb(hue, sat, val, r, g, b);
      }
      // Ram strain: bright spots roll from the head toward the tail (segment
      // i lights up while ((i - phase) mod spacing) < width). Sim mode keeps
      // its flat classification colors — the host parser matches exact words.
      if (!dead && s.gnaw_until_ms_ != 0 && !this->sim_) {
        int phase = (int) ((millis() - s.gnaw_start_ms_) / SNAKE_WAVE_STEP_MS);
        int k = ((int) i - phase) % SNAKE_WAVE_SPACING;
        if (k < 0)
          k += SNAKE_WAVE_SPACING;
        if (k < SNAKE_WAVE_WIDTH) {
          r = (uint8_t) ((r + 255) / 2);
          g = (uint8_t) ((g + 255) / 2);
          b = (uint8_t) ((b + 255) / 2);
        }
      }
      uint16_t pos = s.body_[i];
      pixels.push_back({(int16_t) (pos % w), (int16_t) (pos / w), r, g, b});
    }
  }
}

}  // namespace esphome::weather_station

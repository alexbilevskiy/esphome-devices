#include "ws_precip.h"
#include <cmath>
#include <cstring>

namespace esphome::weather_station {

static const char *TYPE_RAIN = "rain";
static const char *TYPE_WET_SNOW = "wet_snow";
static const char *TYPE_SNOW = "snow";

// Rain accumulation (water CA). Cell depth is 0-255: a landing drop deposits
// DEPOSIT units, cells resting on a glyph overflow sideways above
// SPREAD_THRESHOLD, cells below DRAW_MIN are an invisible film that only
// evaporates. All tunables live here.
static const uint8_t WATER_DEPOSIT_MIN = 64;
static const uint8_t WATER_DEPOSIT_MAX = 96;
static const uint8_t WATER_SPREAD_THRESHOLD = 96;
static const uint8_t WATER_SPREAD_MAX = 64;
static const uint8_t WATER_SURFACE_TENSION = 8;
static const uint8_t WATER_DRAW_MIN = 32;
static const int WATER_EVAP_DIV = 16;  // evaporation: -1 per tick with p = 1/16

void PrecipLayer::setup(int w, int h, Panel *panel) {
  this->panel_ = panel;
  this->panel_w_ = w;
  this->panel_h_ = h;
  this->spawn_timer_ = (float) millis();
  this->particles_.reserve(64);
  const size_t total_cells = (size_t) w * (size_t) h;
  this->water_ = std::unique_ptr<uint8_t[]>((uint8_t *) alloc_big(total_cells));
  this->water_next_ = std::unique_ptr<uint8_t[]>((uint8_t *) alloc_big(total_cells));
}

void PrecipLayer::set_rain_accumulation(bool v) {
  if (v == this->rain_accumulation_)
    return;
  this->rain_accumulation_ = v;
  // Switching off drains the CA so no stale water pops up on re-enable
  if (!v && this->water_ != nullptr) {
    std::memset(this->water_.get(), 0, (size_t) this->panel_w_ * (size_t) this->panel_h_);
    std::memset(this->water_next_.get(), 0, (size_t) this->panel_w_ * (size_t) this->panel_h_);
  }
}

float PrecipLayer::wind_horizontal_ratio() const {
  // Quadratic wind drift: ratio peaks at 1.0 px/px (45 deg) at wind_max,
  // clamped above it. Panel-wide horizontal travel: (wind/9)^2 * 64 px.
  int wind = this->wind_speed_;
  if (!this->simulate_precip_.empty() && this->simulate_wind_speed_ > 0)
    wind = (int) this->simulate_wind_speed_;
  if (wind <= 0)
    return 0.0f;
  float w = std::min((float) wind / 9.0f, 1.0f);
  return w * w;
}

void PrecipLayer::get_color_for_precip_(const char *type, uint8_t &r, uint8_t &g, uint8_t &b) {
  if (type == TYPE_RAIN) {
    r = 0;
    g = rand_int(100, 150);
    b = rand_int(200, 255);
  } else if (type == TYPE_WET_SNOW) {
    r = rand_int(100, 150);
    g = rand_int(100, 150);
    b = rand_int(100, 150);
  } else if (type == TYPE_SNOW) {
    uint8_t c = rand_int(50, 255);
    r = c;
    g = c;
    b = c;
  } else {
    r = 0;
    g = 0;
    b = 0;
  }
}

void PrecipLayer::effective_(int &type, float &strength) const {
  type = this->prec_type_;
  strength = this->prec_strength_;
  if (!this->simulate_precip_.empty()) {
    if (this->simulate_precip_ == "rain") {
      type = 1;
    } else if (this->simulate_precip_ == "wet_snow") {
      type = 2;
    } else if (this->simulate_precip_ == "snow") {
      type = 3;
    }
    strength = this->simulate_precip_strength_;
  }
}

void PrecipLayer::update(std::vector<Pixel> &pixels) {
  int prec_type;
  float prec_strength;
  this->effective_(prec_type, prec_strength);

  if (prec_type == 0 || prec_strength <= 0) {
    this->particles_.clear();
    this->precip_active_ = false;
    return;
  }

  if (!this->precip_active_) {
    this->spawn_timer_ = (float) millis();
    this->precip_active_ = true;
  }

  int max_drops = (int) (this->panel_h_ * prec_strength * 0.5f);
  if (max_drops < 1)
    max_drops = 1;

  const float speed_rain = 100.0f;
  const float speed_snow = 15.0f;
  const float speed_wet_snow = 25.0f;

  float spawn_speed;
  if (prec_type == 1) {
    spawn_speed = speed_rain;
  } else if (prec_type == 2) {
    spawn_speed = speed_wet_snow;
  } else {
    spawn_speed = speed_snow;
  }
  float interval_ms = (this->panel_h_ / (max_drops * spawn_speed)) * 1000.0f;

  // Quadratic wind drift (shared with the water CA)
  float horizontal_ratio = this->wind_horizontal_ratio();

  uint32_t now = millis();

  float elapsed = (float) (now - this->spawn_timer_);
  int to_spawn = (int) (elapsed / interval_ms);
  if (to_spawn > max_drops)
    to_spawn = max_drops;

  for (int s = 0; s < to_spawn && (int) this->particles_.size() < max_drops; s++) {
    const char *drop_type;
    float speed;

    if (prec_type == 1) {
      drop_type = TYPE_RAIN;
      speed = speed_rain;
    } else if (prec_type == 2) {
      if (rand_int(0, 1) == 1) {
        drop_type = TYPE_RAIN;
        speed = speed_rain;
      } else {
        drop_type = TYPE_WET_SNOW;
        speed = speed_wet_snow;
      }
    } else {
      drop_type = TYPE_SNOW;
      speed = speed_snow;
    }

    Particle p;
    p.x = (float) rand_int(0, this->panel_w_ - 1);
    p.y = -1.0f;
    p.timer = now;
    p.type = drop_type;
    p.delay = 1.0f / speed;
    p.h_accum = 0.0f;
    this->get_color_for_precip_(drop_type, p.r, p.g, p.b);
    this->particles_.push_back(p);
  }

  this->spawn_timer_ += (float) to_spawn * interval_ms;

  for (int i = (int) this->particles_.size() - 1; i >= 0; i--) {
    auto &f = this->particles_[i];

    int ix = (int) f.x;
    int iy = (int) f.y;
    if (ix >= 0 && ix < this->panel_w_ && iy >= 0 && iy < this->panel_h_) {
      pixels.push_back({(int16_t) ix, (int16_t) iy, f.r, f.g, f.b});
    }

    uint32_t delta = now - f.timer;
    float drop_delay_ms = f.delay * 1000.0f;
    if (delta < drop_delay_ms)
      continue;

    int distance = (int) std::round((float) delta / drop_delay_ms);
    f.timer += (uint32_t) (distance * drop_delay_ms);

    this->get_color_for_precip_(f.type, f.r, f.g, f.b);

    if (f.type == TYPE_RAIN) {
      // Apply the wind drift first so the landing scan runs in the drop's
      // actual column
      if (horizontal_ratio > 0.0f) {
        f.h_accum += (float) distance * horizontal_ratio;
        int dx = (int) f.h_accum;
        f.x += dx;
        f.h_accum -= dx;
      }
      // Rain accumulation: the drop dies on the first glyph (or water) pixel
      // in its path and feeds the water CA instead of flying over the UI.
      // Only rain drops land; snow and wet-snow flakes pass over as before.
      if (this->rain_accumulation_ && this->panel_->bg_valid() && this->water_ != nullptr) {
        int land_y = -1;
        bool merge = false;
        for (int d = 1; d <= distance; d++) {
          int yy = (int) f.y + d;
          if (yy >= this->panel_h_)
            break;
          if (yy < 0 || f.x < 0 || f.x >= this->panel_w_)
            continue;
          size_t idx = (size_t) yy * this->panel_w_ + (int) f.x;
          if (this->panel_->bg_word(idx) != 0) {
            land_y = yy;
            merge = false;
            break;
          }
          if (this->water_[idx] > 0) {
            land_y = yy;
            merge = true;
            break;
          }
        }
        if (land_y >= 0) {
          uint8_t amount = (uint8_t) rand_int(WATER_DEPOSIT_MIN, WATER_DEPOSIT_MAX);
          if (merge)
            this->deposit_water_((int) f.x, land_y, amount);
          else
            this->deposit_water_((int) f.x, land_y - 1, amount);
          this->particles_.erase(this->particles_.begin() + i);
          continue;
        }
      }
      f.y += distance;
    } else {
      f.y += distance;
      f.x += rand_int(-1, 1);
    }

    if (f.y > this->panel_h_ - 1) {
      this->particles_.erase(this->particles_.begin() + i);
      continue;
    }

    if (f.x < 0)
      f.x += this->panel_w_;
    if (f.x >= this->panel_w_)
      f.x -= this->panel_w_;
  }
}

void PrecipLayer::deposit_water_(int x, int y, uint8_t amount) {
  if (this->water_ == nullptr)
    return;
  if (x < 0 || x >= this->panel_w_)
    return;
  while (y >= 0 && this->panel_->bg_valid() && this->panel_->bg_word((size_t) y * this->panel_w_ + x) != 0)
    y--;
  if (y < 0)
    return;
  size_t idx = (size_t) y * this->panel_w_ + x;
  int v = this->water_[idx] + amount;
  if (v > 255)
    v = 255;
  this->water_[idx] = (uint8_t) v;
}

// One CA tick (20ms) for the deposited rain water. Double buffered: rules
// read the previous state (water_) and write the new one (water_next_), so
// every unit of water moves at most one cell per tick and overflow waves
// crawl along a glyph's top row instead of teleporting to its edge.
//
// Rules per cell, top to bottom:
// - bottom row is a drain (everything reaching it disappears)
// - free cell below: fall 1 cell/tick (~50 px/s, slower than the airborne
//   rain so drips read as drips); falling water is pushed downwind with
//   probability horizontal_ratio
// - solid (or full) cell below: rest on the glyph; above SPREAD_THRESHOLD
//   overflow sideways to the neighbor with less water (windward side first),
//   until the wave reaches an edge cell whose below is free — there it
//   becomes falling water and drips off the glyph, cascading onto whatever
//   is underneath
// - evaporation dries puddles over tens of seconds after the rain stops
void PrecipLayer::update_water(float wind_ratio, std::vector<Pixel> &pixels) {
  if (!this->rain_accumulation_ || this->water_ == nullptr || this->water_next_ == nullptr)
    return;
  const int w = this->panel_w_;
  const int h = this->panel_h_;
  const size_t total = (size_t) w * (size_t) h;
  std::memcpy(this->water_next_.get(), this->water_.get(), total);

  const bool solids = this->panel_->bg_valid();
  auto is_solid = [&](int x, int y) -> bool {
    return solids && this->panel_->bg_word((size_t) y * w + x) != 0;
  };

  for (int y = 0; y < h; y++) {
    for (int x = 0; x < w; x++) {
      int cur = this->water_[(size_t) y * w + x];
      if (cur == 0)
        continue;
      // Water this cell received from other cells earlier in this tick
      // (fall from above, sideways overflow) — must survive our own move
      int on_top = (int) this->water_next_[(size_t) y * w + x] - cur;
      if (y == h - 1) {
        this->water_next_[(size_t) y * w + x] = 0;
        continue;
      }

      bool below_solid = is_solid(x, y + 1);
      int below_w = this->water_[(size_t) (y + 1) * w + x];

      if (!below_solid && below_w < 255) {
        // Fall; wind can push the falling water one cell sideways. Subtract
        // the transfer (not assign) — this cell may have already received
        // water from above or the side in this tick.
        int tx = x;
        if (wind_ratio > 0.0f && rand_float() < wind_ratio && x + 1 < w &&
            !is_solid(x + 1, y + 1))
          tx = x + 1;
        uint8_t &dst = this->water_next_[(size_t) (y + 1) * w + tx];
        int move = std::min(cur, 255 - (int) dst);
        dst = (uint8_t) (dst + move);
        this->water_next_[(size_t) y * w + x] = (uint8_t) (cur + on_top - move);
      } else if (cur > WATER_SPREAD_THRESHOLD) {
        // Resting on a glyph: overflow sideways above the threshold. Only
        // the previous state's water (cur) is redistributed — water received
        // from other cells this tick stays put and moves on their next tick.
        int rest = cur;
        int order[2] = {1, -1};
        if (wind_ratio <= 0.0f && rand_int(0, 1) == 1) {
          order[0] = -1;
          order[1] = 1;
        }
        for (int oi = 0; oi < 2 && rest > WATER_SPREAD_THRESHOLD; oi++) {
          int nx = x + order[oi];
          if (nx < 0 || nx >= w || is_solid(nx, y))
            continue;
          uint8_t &nb = this->water_next_[(size_t) y * w + nx];
          if (rest - (int) nb <= WATER_SURFACE_TENSION)
            continue;
          int t = (rest - (int) nb) / 2;
          if (t > WATER_SPREAD_MAX)
            t = WATER_SPREAD_MAX;
          nb = (uint8_t) (nb + t);
          rest -= t;
        }
        this->water_next_[(size_t) y * w + x] = (uint8_t) (cur + on_top - (cur - rest));
      }
      // Otherwise: thin film below the spread threshold just sits until
      // evaporation eats it
    }
  }

  for (size_t i = 0; i < total; i++) {
    uint8_t &v = this->water_next_[i];
    if (v > 0 && (std::rand() % WATER_EVAP_DIV) == 0)
      v--;
  }

  this->water_.swap(this->water_next_);

  // Draw: depth-mapped rain-blue, dim film -> bright drop. Pushed before the
  // airborne drops and balls so those win on shared pixels.
  for (int y = 0; y < h; y++) {
    for (int x = 0; x < w; x++) {
      uint8_t v = this->water_[(size_t) y * w + x];
      if (v < WATER_DRAW_MIN)
        continue;
      uint8_t g = (uint8_t) (80 + (int) v * 70 / 255);
      uint8_t b = (uint8_t) (180 + (int) v * 75 / 255);
      pixels.push_back({(int16_t) x, (int16_t) y, 0, g, b});
    }
  }
}

bool PrecipLayer::visible() const {
  int type;
  float strength;
  this->effective_(type, strength);
  if (type != 0 && strength > 0)
    return true;
  // No airborne precipitation: still visible while deposited water is on
  // screen (puddles drying after the rain stopped are precipitation too —
  // and the drying window doubles as hysteresis for screensaver suppression)
  if (this->water_ == nullptr || !this->rain_accumulation_)
    return false;
  const size_t total = (size_t) this->panel_w_ * (size_t) this->panel_h_;
  for (size_t i = 0; i < total; i++) {
    if (this->water_[i] >= WATER_DRAW_MIN)
      return true;
  }
  return false;
}

}  // namespace esphome::weather_station

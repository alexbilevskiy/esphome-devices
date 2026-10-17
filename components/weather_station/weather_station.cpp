#include "weather_station.h"
#include "esphome/core/log.h"
#include <cstring>
#include <cstdlib>
#include <cmath>
#include <ctime>

#ifdef USE_ESP32
#include <esp_heap_caps.h>
#endif

namespace esphome::weather_station {

// Large scratch buffers (background snapshot, water CA, snake search, the
// frame-liveness bitmap) prefer PSRAM when it is available: the internal heap
// on this device is nearly exhausted by the LVGL draw buffer + HUB75 DMA
// framebuffer + WiFi stacks, and every new internal allocation tips it over
// (operator new threw std::bad_alloc three times while adding the
// frame-liveness bitmap — which aborts under -fno-exceptions). These buffers
// are touched at most a few thousand times per second; PSRAM bandwidth is
// plenty. Falls back to the default heap (internal) when there is no PSRAM.
static void *alloc_big_(size_t bytes) {
#ifdef USE_ESP32
  void *p = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (p != nullptr)
    return p;
#endif
  return malloc(bytes);
}

static const char *const TAG = "weather_station";

static const char *TYPE_RAIN = "rain";
static const char *TYPE_WET_SNOW = "wet_snow";
static const char *TYPE_SNOW = "snow";

// Breakout mode: hole lifetime is configurable (Screensaver Heal Time, 0 =
// permanent); birth ticks are millis()/100 and the list is capped — the
// oldest holes force-heal on overflow when healing is enabled
static const size_t DESTROYED_CAP = 512;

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

// Snake food sentinel: no free cell for food on the whole panel (spawn
// failed) — the AI then steers in survival mode only
static const uint16_t SNAKE_NO_FOOD = 0xFFFF;

// Snake food: if no path to the food exists for this many consecutive steps
// (it can be fully walled in by glyphs and the snake body), it is relocated
static const int SNAKE_STALE_LIMIT = 25;

// Snake food: after this many rejected eat moves on the same food (the
// safety check refuses it every time), it is relocated — with mistakes
// disabled a fully fatal pocket would otherwise livelock forever
static const int SNAKE_EAT_REJECT_LIMIT = 5;

// Snake food: steps where the food is unreachable with the body as walls but
// reachable without it. The body is not a wall — it moves every step (the
// tail vacates its cell), so rings around the food and body-blocked
// corridors open up on their own and this state never relocates the food on
// its own timescale. The limit is only a safety net against the snake
// endlessly circling its own ring around the food (the survival steering
// keeps following the perimeter in a closed loop).
static const int SNAKE_BODY_STALE_LIMIT = 200;

// Snake BFS ring queue capacity (power of two — indexed with & mask). The
// queue only holds the live BFS waves: a wave on a 128x64 grid is at most
// 2 x 64 = 128 cells (two x solutions per row), two live waves <= 256, so
// 512 leaves a 2x margin. Overflow fails the search -> survival steer.
static const size_t SNAKE_QUEUE_CAP = 512;

// Snake Color = "gray": body brightness at the neck (hsv value; s = 0 makes
// hsv_to_rgb a pure grayscale). Brighter than the bottom widgets (80) and
// dimmer than the clock (255); the gradient falls to 60% toward the tail
// (~108), the head stays white (1.0) in both color modes.
static const float SNAKE_GRAY_V = 180.0f / 255.0f;

// Vivid colors for screensaver balls
static const uint8_t BALL_PALETTE[][3] = {
    {255, 64, 64},   {64, 255, 64},   {64, 128, 255}, {255, 224, 64},
    {255, 96, 224},  {64, 255, 224},  {255, 160, 64}, {224, 224, 255},
};
static const int BALL_PALETTE_SIZE = (int) (sizeof(BALL_PALETTE) / sizeof(BALL_PALETTE[0]));

// LVGL RGB565 (no byte swap) word from 8-bit channels, matching lv_color_make.
static inline uint16_t rgb888_to_rgb565(uint8_t r, uint8_t g, uint8_t b) {
  return (uint16_t) (((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

// Extra-dim overlay dimming: every overlay pixel channel is scaled by
// OVERLAY_DIM_SCALE/255 so the overlay stays visible but does not glare at
// night (brightness == 1) — the overlay equivalent of the clock label's
// color_clock_dim switch. Factor derivation: the strict clock-anchored scale
// (40/255, brightest overlay pixel = dim clock) crushes mid colors (snow
// 50 -> 8) below what the panel/eye can separate at brightness 1/255.
// Instead the overlay's perceived brightness drops by the same 40/255 factor
// the clock's value drops by: (40/255)^(1/2.2) ~= 0.431 -> 110/255
// (gamma 2.2). Applied at BOTH overlay output paths (the render_() draw loop
// and the on_flush_start bake) so the panel and the LVGL buffer always carry
// the same colors.
static const uint8_t OVERLAY_DIM_SCALE = 110;  // out of 255

// RGB565 word for an overlay pixel, scaled down in extra-dim mode
static inline uint16_t overlay_rgb565(bool extra_dim, uint8_t r, uint8_t g, uint8_t b) {
  if (extra_dim) {
    r = (uint8_t) ((r * OVERLAY_DIM_SCALE + 127) / 255);
    g = (uint8_t) ((g * OVERLAY_DIM_SCALE + 127) / 255);
    b = (uint8_t) ((b * OVERLAY_DIM_SCALE + 127) / 255);
  }
  return rgb888_to_rgb565(r, g, b);
}

static int rand_int(int min_val, int max_val) {
  if (min_val >= max_val)
    return min_val;
  return min_val + (std::rand() % (max_val - min_val + 1));
}

static float rand_float() {
  return (float) std::rand() / ((float) RAND_MAX + 1.0f);
}

static bool test_bit(const uint8_t *bits, int idx) {
  return (bits[idx >> 3] >> (idx & 7)) & 1;
}

static void set_bit(uint8_t *bits, int idx, bool value) {
  if (value)
    bits[idx >> 3] |= (uint8_t) (1u << (idx & 7));
  else
    bits[idx >> 3] &= (uint8_t) ~(1u << (idx & 7));
}

int64_t WeatherStation::parse_iso_datetime_(const std::string &iso) {
  // Expected format: 2024-04-10T08:58:40+03:00
  if (iso.length() < 19)
    return 0;

  struct tm tm{};
  tm.tm_year = std::atoi(iso.substr(0, 4).c_str()) - 1900;
  tm.tm_mon = std::atoi(iso.substr(5, 2).c_str()) - 1;
  tm.tm_mday = std::atoi(iso.substr(8, 2).c_str());
  tm.tm_hour = std::atoi(iso.substr(11, 2).c_str());
  tm.tm_min = std::atoi(iso.substr(14, 2).c_str());
  tm.tm_sec = std::atoi(iso.substr(17, 2).c_str());

  // Parse timezone offset: +03:00 or +0300
  int tz_offset_minutes = 0;
  if (iso.length() >= 25 && (iso[19] == '+' || iso[19] == '-')) {
    int sign = (iso[19] == '-') ? -1 : 1;
    int tz_h = std::atoi(iso.substr(20, 2).c_str());
    int tz_m = 0;
    if (iso.length() >= 25 && iso[22] == ':')
      tz_m = std::atoi(iso.substr(23, 2).c_str());
    else if (iso.length() >= 24)
      tz_m = std::atoi(iso.substr(22, 2).c_str());
    tz_offset_minutes = sign * (tz_h * 60 + tz_m);
  }

  // Manual UTC epoch computation (days since 1970-01-01)
  // Using Howard Hinnant's algorithm — avoids mktime/timegm portability issues
  int y = tm.tm_year + 1900;
  int m = tm.tm_mon + 1;
  int d = tm.tm_mday;
  y -= (m <= 2);
  const int era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = (unsigned) (y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  int64_t days = (int64_t) era * 146097 + (int64_t) doe - 719468;

  int64_t epoch = days * 86400 + tm.tm_hour * 3600 + tm.tm_min * 60 + tm.tm_sec;
  epoch -= tz_offset_minutes * 60;
  return epoch;
}

void WeatherStation::sky_position_(int64_t rise, int64_t set, int64_t now, int &x, int &y, bool &visible) {
  // rise and set are "next" events from HA (may be on different days)
  // Normalize to find the current up/down cycle
  int64_t up_len;
  if (set > rise) {
    up_len = set - rise;
  } else {
    up_len = set - rise + 86400;
  }
  int64_t down_len = 86400 - up_len;
  if (down_len < 0)
    down_len = 0;

  // Normalize rise to most recent occurrence at or before now
  int64_t recent_rise = (rise <= now) ? rise : rise - 86400;
  int64_t recent_set = recent_rise + up_len;

  int horizon = this->panel_h_ / 2;
  int w = this->panel_w_;
  int h = this->panel_h_;

  float progress = 0.0f;

  if (recent_rise <= now && now <= recent_set) {
    // Above horizon: upper half perimeter, left to right
    progress = (up_len > 0) ? (float) (now - recent_rise) / (float) up_len : 0.0f;
    visible = true;
  } else {
    // Below horizon: lower half perimeter, right to left
    int64_t night_start;
    if (now > recent_set) {
      night_start = recent_set;
    } else {
      night_start = recent_set - 86400;
    }
    int64_t elapsed = now - night_start;
    if (elapsed < 0)
      elapsed = 0;
    progress = (down_len > 0) ? (float) elapsed / (float) down_len : 0.0f;
    visible = false;
  }

  if (progress < 0.0f) progress = 0.0f;
  if (progress > 1.0f) progress = 1.0f;

  // Map progress to a position on the upper or lower half of the screen perimeter
  // Upper half path: (0,horizon) → (0,0) → (w-1,0) → (w-1,horizon)
  // Lower half path: (w-1,horizon) → (w-1,h-1) → (0,h-1) → (0,horizon)
  int seg1_len = horizon;         // vertical edge
  int seg2_len = w - 1;           // horizontal edge
  int seg3_len = horizon;         // vertical edge
  int total = seg1_len + seg2_len + seg3_len;
  float pos = progress * (float) total;

  if (visible) {
    // Upper half: left-up → top-right → right-down
    if (pos <= seg1_len) {
      float t = pos / (float) seg1_len;
      x = 0;
      y = (int) std::round((float) horizon - t * (float) horizon);
    } else if (pos <= seg1_len + seg2_len) {
      float t = (pos - seg1_len) / (float) seg2_len;
      x = (int) std::round(t * (float) (w - 1));
      y = 0;
    } else {
      float t = (pos - seg1_len - seg2_len) / (float) seg3_len;
      x = w - 1;
      y = (int) std::round(t * (float) horizon);
    }
  } else {
    // Lower half: right-down → bottom-left → left-up
    if (pos <= seg1_len) {
      float t = pos / (float) seg1_len;
      x = w - 1;
      y = (int) std::round((float) horizon + t * (float) (h - 1 - horizon));
    } else if (pos <= seg1_len + seg2_len) {
      float t = (pos - seg1_len) / (float) seg2_len;
      x = (int) std::round((float) (w - 1) - t * (float) (w - 1));
      y = h - 1;
    } else {
      float t = (pos - seg1_len - seg2_len) / (float) seg3_len;
      x = 0;
      y = (int) std::round((float) (h - 1) - t * (float) (h - 1 - horizon));
    }
  }

  if (x < 0) x = 0;
  if (x >= w) x = w - 1;
  if (y < 0) y = 0;
  if (y >= h) y = h - 1;
}

void WeatherStation::sky_neighbors_(int x, int y, int out[][2], int &count) {
  // Prefer neighbors that are also on the screen perimeter (edge pixels),
  // so the body forms a line along the edge rather than a diagonal.
  count = 0;
  int candidates[4][2] = {{x - 1, y}, {x + 1, y}, {x, y - 1}, {x, y + 1}};
  // First pass: neighbors that are on the perimeter
  for (int i = 0; i < 4; i++) {
    int nx = candidates[i][0];
    int ny = candidates[i][1];
    if (nx < 0 || nx >= this->panel_w_ || ny < 0 || ny >= this->panel_h_)
      continue;
    if (nx == 0 || nx == this->panel_w_ - 1 || ny == 0 || ny == this->panel_h_ - 1) {
      if (count < 2) {
        out[count][0] = nx;
        out[count][1] = ny;
        count++;
      }
    }
  }
  // Second pass: fill remaining slots with any in-bounds neighbor (for corner cases)
  if (count < 2) {
    for (int i = 0; i < 4; i++) {
      int nx = candidates[i][0];
      int ny = candidates[i][1];
      if (nx < 0 || nx >= this->panel_w_ || ny < 0 || ny >= this->panel_h_)
        continue;
      bool already = false;
      for (int j = 0; j < count; j++) {
        if (out[j][0] == nx && out[j][1] == ny) {
          already = true;
          break;
        }
      }
      if (!already && count < 2) {
        out[count][0] = nx;
        out[count][1] = ny;
        count++;
      }
    }
  }
}

void WeatherStation::refresh_sky_cache_() {
  this->sky_pixels_.clear();
  int horizon = this->panel_h_ / 2;

  // Horizon indicators: one pixel at each end of the horizon line. 80 = the
  // date/custom text label level, so the uniform extra-dim overlay scaling
  // (overlay_rgb565) needs no color exceptions.
  this->sky_pixels_.push_back({0, (int16_t) horizon, 80, 80, 80});
  this->sky_pixels_.push_back({(int16_t) (this->panel_w_ - 1), (int16_t) horizon, 80, 80, 80});

  // Sun
  if (!this->sun_rising_.empty() && !this->sun_setting_.empty()) {
    int64_t sr = this->parse_iso_datetime_(this->sun_rising_);
    int64_t ss = this->parse_iso_datetime_(this->sun_setting_);
    int64_t now = (int64_t) ::time(nullptr);

    if (sr > 0 && ss > 0 && now > 0) {
      int sx, sy;
      bool visible;
      this->sky_position_(sr, ss, now, sx, sy, visible);

      if (sx >= 0 && sx < this->panel_w_ && sy >= 0 && sy < this->panel_h_) {
        this->sky_pixels_.push_back({(int16_t) sx, (int16_t) sy, 255, 220, 0});
        int neighbors[2][2];
        int ncount;
        this->sky_neighbors_(sx, sy, neighbors, ncount);
        for (int i = 0; i < ncount; i++) {
          this->sky_pixels_.push_back({(int16_t) neighbors[i][0], (int16_t) neighbors[i][1], 255, 220, 0});
        }
      }
    }
  }

  // Moon
  if (!this->moon_rising_.empty() && !this->moon_setting_.empty()) {
    int64_t mr = this->parse_iso_datetime_(this->moon_rising_);
    int64_t ms = this->parse_iso_datetime_(this->moon_setting_);
    int64_t now = (int64_t) ::time(nullptr);

    if (mr > 0 && ms > 0 && now > 0) {
      int mx, my;
      bool visible;
      this->sky_position_(mr, ms, now, mx, my, visible);

      if (mx >= 0 && mx < this->panel_w_ && my >= 0 && my < this->panel_h_) {
        this->sky_pixels_.push_back({(int16_t) mx, (int16_t) my, 180, 200, 255});
        int neighbors[2][2];
        int ncount;
        this->sky_neighbors_(mx, my, neighbors, ncount);
        for (int i = 0; i < ncount; i++) {
          this->sky_pixels_.push_back({(int16_t) neighbors[i][0], (int16_t) neighbors[i][1], 180, 200, 255});
        }
      }
    }
  }
}

void WeatherStation::setup() {
  ESP_LOGCONFIG(TAG, "WeatherStation setup: %dx%d", this->panel_w_, this->panel_h_);
  this->spawn_timer_ = millis();
  this->particles_.reserve(64);
  this->pixels_.reserve(256);
  this->prev_pixels_.reserve(256);
  this->sky_pixels_.reserve(16);
  const size_t total_cells = (size_t) this->panel_w_ * (size_t) this->panel_h_;
  this->bg_ = std::unique_ptr<uint16_t[]>((uint16_t *) alloc_big_(total_cells * sizeof(uint16_t)));
  // Overlay per-frame liveness: packed 1 bit per panel cell (~1 KB). The
  // erase pass only needs "alive in the current frame", not a generation.
  // (Unpacked variants cost 8-16 KB and tipped the internal heap over at
  // setup: operator new threw std::bad_alloc, which aborts under
  // -fno-exceptions.)
  this->frame_seen_ = std::unique_ptr<uint8_t[]>((uint8_t *) alloc_big_((total_cells + 7) / 8));
  std::memset(this->frame_seen_.get(), 0, (total_cells + 7) / 8);
  this->destroyed_bits_ = std::unique_ptr<uint8_t[]>((uint8_t *) alloc_big_((total_cells + 7) / 8));
  std::memset(this->destroyed_bits_.get(), 0, (total_cells + 7) / 8);
  this->water_ = std::unique_ptr<uint8_t[]>((uint8_t *) alloc_big_(total_cells));
  this->water_next_ = std::unique_ptr<uint8_t[]>((uint8_t *) alloc_big_(total_cells));
  // Snake search scratch (3 KB at 128x64): 1-bit occupancy bitmap, 1-bit
  // per-search visited bitmap and a 512-entry BFS ring queue. Only when the
  // packed cell position fits uint16_t and never collides with the
  // SNAKE_NO_FOOD sentinel (y * panel_w + x < 0xFFFF)
  if (total_cells < 0xFFFF) {
    this->snake_occ_ = std::unique_ptr<uint8_t[]>((uint8_t *) alloc_big_((total_cells + 7) / 8));
    this->snake_visited_ = std::unique_ptr<uint8_t[]>((uint8_t *) alloc_big_((total_cells + 7) / 8));
    this->snake_queue_ = std::unique_ptr<uint16_t[]>((uint16_t *) alloc_big_(SNAKE_QUEUE_CAP * sizeof(uint16_t)));
    std::memset(this->snake_occ_.get(), 0, (total_cells + 7) / 8);
  }
  this->last_render_ms_ = millis() - 20;  // first render tick fires immediately
}

void WeatherStation::draw_pixel_raw_(int x, int y, uint16_t color565) {
  if (this->display_ == nullptr)
    return;
  if (x < 0 || x >= this->panel_w_ || y < 0 || y >= this->panel_h_)
    return;
  this->display_->draw_pixels_at(x, y, 1, 1, reinterpret_cast<const uint8_t *>(&color565),
                                 display::COLOR_ORDER_RGB, display::COLOR_BITNESS_565, false);
}

void WeatherStation::on_flush_start(uint8_t *data, uint32_t stride_bytes, uint32_t buf_w, uint32_t buf_h) {
  if (this->bg_ == nullptr || data == nullptr)
    return;
  if (buf_w != (uint32_t) this->panel_w_ || buf_h != (uint32_t) this->panel_h_) {
    // Not a full-screen frame (partial render) — a snapshot copy would be
    // garbage. Invalidate instead of corrupting.
    this->bg_valid_ = false;
    this->overlay_buf_dirty_ = false;
    return;
  }
  const size_t row_bytes = (size_t) this->panel_w_ * 2;
  for (int y = 0; y < this->panel_h_; y++) {
    std::memcpy(this->bg_.get() + (size_t) y * this->panel_w_, data + (size_t) y * stride_bytes, row_bytes);
  }
  this->bg_valid_ = true;
  uint16_t *words = reinterpret_cast<uint16_t *>(data);
  const size_t stride_px = stride_bytes / 2;
  // Breakout destruction survives LVGL flushes: re-apply the holes to the
  // fresh snapshot AND to the buffer, so the flush carries them to the panel
  if (this->balls_breakout_)
    this->apply_destroyed_(words, stride_px);
  // Draw the overlay into the buffer before it is flushed: the panel receives
  // the complete frame (UI + overlay) in one pass — no blink. The buffer is
  // only re-rendered in dirty areas by LVGL, so the overlay must be erased
  // again in on_flush_finish or it would be baked into future snapshots.
  for (const auto &p : this->prev_pixels_) {
    if (p.x < 0 || p.x >= this->panel_w_ || p.y < 0 || p.y >= this->panel_h_)
      continue;
    words[(size_t) p.y * stride_px + p.x] = overlay_rgb565(this->extra_dim_, p.r, p.g, p.b);
  }
  this->overlay_buf_dirty_ = true;
}

void WeatherStation::on_flush_finish(uint8_t *data, uint32_t stride_bytes, uint32_t buf_w, uint32_t buf_h) {
  if (!this->overlay_buf_dirty_ || data == nullptr || this->bg_ == nullptr || !this->bg_valid_)
    return;
  if (buf_w != (uint32_t) this->panel_w_ || buf_h != (uint32_t) this->panel_h_)
    return;
  uint16_t *words = reinterpret_cast<uint16_t *>(data);
  const size_t stride_px = stride_bytes / 2;
  for (const auto &p : this->prev_pixels_) {
    if (p.x < 0 || p.x >= this->panel_w_ || p.y < 0 || p.y >= this->panel_h_)
      continue;
    words[(size_t) p.y * stride_px + p.x] = this->bg_[(size_t) p.y * this->panel_w_ + p.x];
  }
  this->overlay_buf_dirty_ = false;
}

void WeatherStation::render_() {
  uint32_t now = millis();
  if (this->sky_pixels_.empty() || (uint32_t) (now - this->last_sky_ms_) >= 1000) {
    this->last_sky_ms_ = now;
    this->refresh_sky_cache_();
  }

  // Compute the new frame first
  this->pixels_.clear();
  this->pixels_.insert(this->pixels_.end(), this->sky_pixels_.begin(), this->sky_pixels_.end());
  this->update_water_(this->wind_horizontal_ratio_());
  this->update_particles_();
  this->update_balls_();
  this->update_snake_();

  // Draw-before-erase with same-tick liveness skip. The HUB75 framebuffer is
  // scanned by DMA continuously; the previous erase-then-draw order left a
  // 0-1 scan-frame window where a pixel was off (it is erased, and only
  // redrawn moments later in the same tick) — the scanning DMA picks that up
  // as per-frame flicker of the whole overlay at the 20ms cadence. Now:
  //  - a pixel present in both frames is never erased, only overwritten in
  //    place (off window: zero);
  //  - only pixels that truly vanished are erased (restored from the
  //    background snapshot).
  // Liveness is a packed bit per cell (same storage as the breakout
  // destruction bitmap): set for every cell of the new frame, checked for
  // every cell of the previous frame, cleared again afterwards — the same
  // cell list marks and clears, so the bitmap is all-zero at every tick start.
  if (this->bg_valid_ && this->frame_seen_ != nullptr) {
    uint8_t *seen = this->frame_seen_.get();
    for (const auto &p : this->pixels_) {
      if (p.x < 0 || p.x >= this->panel_w_ || p.y < 0 || p.y >= this->panel_h_)
        continue;
      set_bit(seen, (int) ((size_t) p.y * (size_t) this->panel_w_ + p.x), true);
    }
    for (const auto &p : this->prev_pixels_) {
      if (p.x < 0 || p.x >= this->panel_w_ || p.y < 0 || p.y >= this->panel_h_)
        continue;
      size_t idx = (size_t) p.y * (size_t) this->panel_w_ + p.x;
      if (test_bit(seen, (int) idx))
        continue;  // still alive this frame — overwritten in place below
      // Truly gone: restore the background snapshot word
      this->draw_pixel_raw_(p.x, p.y, this->bg_[idx]);
    }
    for (const auto &p : this->pixels_) {
      if (p.x < 0 || p.x >= this->panel_w_ || p.y < 0 || p.y >= this->panel_h_)
        continue;
      set_bit(seen, (int) ((size_t) p.y * (size_t) this->panel_w_ + p.x), false);
    }
  }

  // Draw the new frame: every current pixel is written unconditionally. For
  // pixels present in both frames this is an in-place overwrite, for fresh
  // pixels a plain draw. Drawn AFTER the erase pass so a vanished pixel's
  // restore never races a fresh pixel landing on the same cell in one tick
  // (the fresh color wins).
  for (const auto &p : this->pixels_) {
    this->draw_pixel_raw_(p.x, p.y, overlay_rgb565(this->extra_dim_, p.r, p.g, p.b));
  }

  std::swap(this->prev_pixels_, this->pixels_);
  this->pixels_.clear();
}

void WeatherStation::loop() {
  if (this->display_ == nullptr)
    return;
  uint32_t now = millis();
  uint32_t delta = now - this->last_render_ms_;
  if (delta < 20)
    return;
  this->last_render_ms_ = now;
  // EMA of the actual render tick rate (target 50 at the 20ms cadence)
  if (delta > 0 && delta <= 1000) {
    float instant_fps = 1000.0f / (float) delta;
    if (this->render_fps_ema_ < 0.1f)
      this->render_fps_ema_ = instant_fps;
    else
      this->render_fps_ema_ = this->render_fps_ema_ * 0.9f + instant_fps * 0.1f;
  }
  this->render_();
}

float WeatherStation::wind_horizontal_ratio_() const {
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

void WeatherStation::get_color_for_precip_(const char *type, uint8_t &r, uint8_t &g, uint8_t &b) {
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

void WeatherStation::update_particles_() {
  int prec_type = this->prec_type_;
  float prec_strength = this->prec_strength_;

  if (!this->simulate_precip_.empty()) {
    if (this->simulate_precip_ == "rain") {
      prec_type = 1;
    } else if (this->simulate_precip_ == "wet_snow") {
      prec_type = 2;
    } else if (this->simulate_precip_ == "snow") {
      prec_type = 3;
    }
    prec_strength = this->simulate_precip_strength_;
  }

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
  float horizontal_ratio = this->wind_horizontal_ratio_();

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
      this->pixels_.push_back({(int16_t) ix, (int16_t) iy, f.r, f.g, f.b});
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
      if (this->rain_accumulation_ && this->bg_valid_ && this->water_ != nullptr) {
        int land_y = -1;
        bool merge = false;
        for (int d = 1; d <= distance; d++) {
          int yy = (int) f.y + d;
          if (yy >= this->panel_h_)
            break;
          if (yy < 0 || f.x < 0 || f.x >= this->panel_w_)
            continue;
          size_t idx = (size_t) yy * this->panel_w_ + (int) f.x;
          if (this->bg_[idx] != 0) {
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

// ---------------------------------------------------------------- rain water

void WeatherStation::set_rain_accumulation(bool v) {
  if (v == this->rain_accumulation_)
    return;
  this->rain_accumulation_ = v;
  // Switching off drains the CA so no stale water pops up on re-enable
  if (!v && this->water_ != nullptr) {
    std::memset(this->water_.get(), 0, (size_t) this->panel_w_ * (size_t) this->panel_h_);
    std::memset(this->water_next_.get(), 0, (size_t) this->panel_w_ * (size_t) this->panel_h_);
  }
}

// Deposit water into the CA at (x, y). Water only ever sits in air cells
// (bg_ word == 0), so if the target is inside a glyph (a drop drifted into
// its side) climb up to the first free cell above it.
void WeatherStation::deposit_water_(int x, int y, uint8_t amount) {
  if (this->water_ == nullptr)
    return;
  if (x < 0 || x >= this->panel_w_)
    return;
  while (y >= 0 && this->bg_valid_ && this->bg_[(size_t) y * this->panel_w_ + x] != 0)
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
void WeatherStation::update_water_(float wind_ratio) {
  if (!this->rain_accumulation_ || this->water_ == nullptr || this->water_next_ == nullptr)
    return;
  const int w = this->panel_w_;
  const int h = this->panel_h_;
  const size_t total = (size_t) w * (size_t) h;
  std::memcpy(this->water_next_.get(), this->water_.get(), total);

  const bool solids = this->bg_valid_;
  auto is_solid = [&](int x, int y) -> bool {
    return solids && this->bg_[(size_t) y * w + x] != 0;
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
      this->pixels_.push_back({(int16_t) x, (int16_t) y, 0, g, b});
    }
  }
}

// ---------------------------------------------------------------- screensaver

void WeatherStation::set_screensaver_mode(const std::string &v) {
  bool active = (v == "bouncing balls" || v == "breakout" || v == "pixel bounce");
  bool breakout = (v == "breakout");
  bool pixel_collisions = (v == "breakout" || v == "pixel bounce");
  bool snake = (v == "snake");
  // Any mode switch starts with a clean screen: holes heal on the next
  // LVGL snapshot (bg_ is rewritten from it in full)
  if (active != this->screensaver_active_ || breakout != this->balls_breakout_ ||
      pixel_collisions != this->balls_pixel_collisions_)
    this->clear_destroyed_();
  this->screensaver_active_ = active;
  this->balls_breakout_ = breakout;
  this->balls_pixel_collisions_ = pixel_collisions;
  if (snake != this->snake_active_) {
    this->snake_active_ = snake;
    // Entering: the snake spawns on the first render tick with a valid
    // background snapshot (the widget map must exist before pathfinding
    // can run). Leaving: the next erase pass restores the last frame's
    // snake pixels. Score/best/deaths survive the switch in RAM.
    this->snake_body_.clear();
    this->snake_food_ = SNAKE_NO_FOOD;
  }
  if (active) {
    this->last_balls_ms_ = millis();
  } else {
    // The next erase pass restores the last frame's ball pixels
    this->balls_.clear();
  }
}

void WeatherStation::set_screensaver_ball_count(int v) {
  // Slider range is 1-20; clamp defensively — the spawn loop below trusts it
  this->ball_count_ = std::min(std::max(v, 0), 20);
}

void WeatherStation::set_screensaver_speed(float v) {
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

void WeatherStation::set_screensaver_size_min(int v) {
  this->ball_size_min_ = std::min(std::max(v, 1), 5);
  this->reroll_ball_sizes_();
}

void WeatherStation::set_screensaver_size_max(int v) {
  this->ball_size_max_ = std::min(std::max(v, 1), 5);
  this->reroll_ball_sizes_();
}

void WeatherStation::set_screensaver_heal_time(float v) {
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

void WeatherStation::ball_size_range_(int &smin, int &smax) const {
  // Sliders may be crossed; treat the bounds symmetrically
  smin = std::min(this->ball_size_min_, this->ball_size_max_);
  smax = std::max(this->ball_size_min_, this->ball_size_max_);
}

void WeatherStation::add_exclusion_rect(int x1, int y1, int x2, int y2) {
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

void WeatherStation::commit_exclusion_rects() {
  this->rects_committed_ = true;
  // Relocate balls trapped by a (grown) rect after a layout change
  for (auto &b : this->balls_) {
    int ix = (int) std::roundf(b.x);
    int iy = (int) std::roundf(b.y);
    if (this->ball_area_blocked_(ix, iy, ix + b.size - 1, iy + b.size - 1))
      this->spawn_ball_(b);
  }
}

bool WeatherStation::area_blocked_(int x1, int y1, int x2, int y2) const {
  if (x1 < 0 || y1 < 0 || x2 >= this->panel_w_ || y2 >= this->panel_h_)
    return true;  // screen border is a wall
  for (const auto &r : this->rects_) {
    if (x1 <= r.x2 && x2 >= r.x1 && y1 <= r.y2 && y2 >= r.y1)
      return true;
  }
  return false;
}

bool WeatherStation::ball_area_blocked_(int x1, int y1, int x2, int y2) const {
  if (x1 < 0 || y1 < 0 || x2 >= this->panel_w_ || y2 >= this->panel_h_)
    return true;  // screen border is a wall
  if (!this->balls_pixel_collisions_)
    return this->area_blocked_(x1, y1, x2, y2);
  // Pixel collision modes (breakout, pixel bounce): widget pixels are solid —
  // any live (non-black) background pixel under the sprite stops the ball;
  // destroyed (zeroed) pixels are free
  if (!this->bg_valid_)
    return false;
  for (int y = y1; y <= y2; y++) {
    for (int x = x1; x <= x2; x++) {
      if (this->bg_[(size_t) y * this->panel_w_ + x] != 0)
        return true;
    }
  }
  return false;
}

void WeatherStation::spawn_ball_(Ball &b) {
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

void WeatherStation::reroll_ball_sizes_() {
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

void WeatherStation::update_balls_() {
  if (!this->screensaver_active_ || !this->rects_committed_) {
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
  this->heal_destroyed_(now);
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
        if (this->balls_breakout_)
          this->destroy_area_(nx, iy, nx + b.size - 1, iy + b.size - 1);
        this->bounce_ball_(b, true, sx, dt, steps, sx, sy);
      }
      ix = (int) std::roundf(b.x);
      int ny = (int) std::roundf(b.y + sy);
      if (!this->ball_area_blocked_(ix, ny, ix + b.size - 1, ny + b.size - 1)) {
        b.y += sy;
      } else {
        if (this->balls_breakout_)
          this->destroy_area_(ix, ny, ix + b.size - 1, ny + b.size - 1);
        this->bounce_ball_(b, false, sy, dt, steps, sx, sy);
      }
    }

    int ix = (int) std::roundf(b.x);
    int iy = (int) std::roundf(b.y);
    for (int py = 0; py < b.size; py++) {
      for (int px = 0; px < b.size; px++) {
        this->pixels_.push_back({(int16_t) (ix + px), (int16_t) (iy + py), b.r, b.g, b.b});
      }
    }
  }

  if (this->screensaver_collisions_)
    this->resolve_ball_collisions_();
}

void WeatherStation::jitter_ball_angle_(Ball &b) {
  const float max_jitter = 10.0f * (float) M_PI / 180.0f;
  float angle = (rand_float() * 2.0f - 1.0f) * max_jitter;
  float ca = std::cos(angle);
  float sa = std::sin(angle);
  float vx = b.vx * ca - b.vy * sa;
  float vy = b.vx * sa + b.vy * ca;
  b.vx = vx;
  b.vy = vy;
}

void WeatherStation::bounce_ball_(Ball &b, bool horizontal, float inward, float dt, int steps, float &sx, float &sy) {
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

void WeatherStation::resolve_ball_collisions_() {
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

// ------------------------------------------------------------------ breakout

// Arcanoid-style destruction: a bounce destroys the live (non-black) widget
// pixels in the hit area. The hole is written into bg_ so every erase/restore
// path (balls, rain) reproduces it for free, and the pixel becomes passable —
// the ball bounces off glyphs and gnaws through them hit by hit.
void WeatherStation::destroy_area_(int x1, int y1, int x2, int y2) {
  if (!this->bg_valid_ || this->bg_ == nullptr || this->destroyed_bits_ == nullptr)
    return;
  if (x1 < 0)
    x1 = 0;
  if (y1 < 0)
    y1 = 0;
  if (x2 > this->panel_w_ - 1)
    x2 = this->panel_w_ - 1;
  if (y2 > this->panel_h_ - 1)
    y2 = this->panel_h_ - 1;
  for (int y = y1; y <= y2; y++) {
    for (int x = x1; x <= x2; x++) {
      size_t idx = (size_t) y * this->panel_w_ + x;
      if (this->bg_[idx] == 0)
        continue;  // background or already destroyed — nothing to destroy
      if (test_bit(this->destroyed_bits_.get(), (int) idx))
        continue;  // already destroyed
      set_bit(this->destroyed_bits_.get(), (int) idx, true);
      this->bg_[idx] = 0;
      // Turn the panel pixel off immediately (the flush only carries the hole
      // on the next LVGL render, up to ~1 s later)
      this->draw_pixel_raw_(x, y, 0);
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

// Expire holes older than heal_ticks_ (0 disables healing entirely). The bit
// is cleared here; the bg_ word and the panel pixel are restored by the next
// LVGL snapshot + flush (the clock label invalidates once a second, which
// guarantees the cadence).
void WeatherStation::heal_destroyed_(uint32_t now) {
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

// Re-apply the destruction bitmap to a freshly copied snapshot (the flush
// path rewrites the intact frame over the holes) and, when buf_data is given,
// zero the same positions in the LVGL draw buffer so the flush carries the
// holes to the panel. Called from on_flush_start.
void WeatherStation::apply_destroyed_(uint16_t *buf_data, size_t stride_px) {
  if (this->bg_ == nullptr || this->destroyed_bits_ == nullptr)
    return;
  const int total = this->panel_w_ * this->panel_h_;
  for (int idx = 0; idx < total; idx++) {
    if (!test_bit(this->destroyed_bits_.get(), idx))
      continue;
    this->bg_[(size_t) idx] = 0;
    if (buf_data != nullptr)
      buf_data[(idx / this->panel_w_) * stride_px + (idx % this->panel_w_)] = 0;
  }
}

void WeatherStation::clear_destroyed_() {
  this->destroyed_list_.clear();
  if (this->destroyed_bits_ != nullptr)
    std::memset(this->destroyed_bits_.get(), 0, ((size_t) this->panel_w_ * this->panel_h_ + 7) / 8);
}

// ---------------------------------------------------------------------- snake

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

void WeatherStation::set_snake_speed(float px_per_s) {
  // Slider range is 5-200 px/s. Above 50 px/s several steps run per 20ms
  // render tick (interval clamped to >= 5 ms).
  if (px_per_s < 5.0f)
    px_per_s = 5.0f;
  if (px_per_s > 200.0f)
    px_per_s = 200.0f;
  int interval = (int) std::round(1000.0f / px_per_s);
  if (interval < 5)
    interval = 5;
  this->snake_interval_ms_ = (uint16_t) interval;
}

void WeatherStation::set_snake_skill(const std::string &v) {
  // "careful": never skip the check; "normal": 5% mistakes per step;
  // "reckless": 20%. Unknown values fall back to normal.
  if (v == "careful")
    this->snake_mistake_p_ = 0.0f;
  else if (v == "reckless")
    this->snake_mistake_p_ = 0.2f;
  else
    this->snake_mistake_p_ = 0.05f;
}

void WeatherStation::set_snake_color(const std::string &v) {
  // "gray": monochrome body gradient (SNAKE_GRAY_V at the neck -> 60% at the
  // tail, head stays white). Anything else ("rainbow" and unknown values)
  // keeps the fhlcd hue-drifting gradient.
  this->snake_gray_ = (v == "gray");
}

// Blocked cell for movement / spawn / food: panel border, snake body or a
// live widget pixel (the background snapshot IS the obstacle map — it is
// rewritten from the LVGL buffer on every flush, so it is always current).
bool WeatherStation::snake_cell_blocked_(int x, int y) const {
  if (x < 0 || x >= this->panel_w_ || y < 0 || y >= this->panel_h_)
    return true;  // panel border is a wall
  size_t idx = (size_t) y * this->panel_w_ + x;
  if (this->snake_occ_ != nullptr && test_bit(this->snake_occ_.get(), (int) idx))
    return true;  // snake body
  return this->bg_valid_ && this->bg_[idx] != 0;  // live widget pixel
}

// Free for pathfinding: same predicate, with one exempt cell (the BFS target
// or the vacating tail — both are reachable/occupied-but-leaving cells).
// ignore_body skips the body-occupancy check (glyphs and the border still
// block) — the snake body is not a permanent wall: it moves every step and
// the tail vacates its cell, so body enclosures are temporary.
bool WeatherStation::snake_cell_free_(uint16_t idx, uint16_t exempt, bool ignore_body) const {
  if (idx == exempt)
    return true;
  if (!ignore_body && this->snake_occ_ != nullptr && test_bit(this->snake_occ_.get(), (int) idx))
    return false;
  return !(this->bg_valid_ && this->bg_[idx] != 0);
}

void WeatherStation::update_snake_() {
  if (!this->snake_active_ || this->snake_occ_ == nullptr)
    return;
  // The obstacle map must exist before the first spawn: without a snapshot
  // every cell would look free and the snake would spawn inside a glyph
  if (!this->bg_valid_) {
    this->snake_body_.clear();
    this->snake_food_ = SNAKE_NO_FOOD;
    return;
  }
  if (this->snake_body_.empty()) {
    this->snake_reset_();
    if (this->snake_body_.empty())
      return;  // no free cell on the whole panel — retry on later ticks
    this->snake_last_step_ms_ = millis();
  }

  // Step pacing: accumulate steps due (interval can be shorter than the
  // 20ms render tick), capped so a pause never spawns a catch-up burst
  uint32_t now = millis();
  uint32_t interval = this->snake_interval_ms_;
  if (interval < 1)
    interval = 1;
  int due = (int) ((now - this->snake_last_step_ms_) / interval);
  if (due > 8)
    due = 8;
  bool died = false;
  for (int s = 0; s < due && !died; s++) {
    this->snake_last_step_ms_ += interval;
    died = !this->snake_step_once_();
  }
  if (died) {
    // Fresh snake gets a full interval before its first step
    this->snake_last_step_ms_ = now;
  }

  // Draw the current state every render tick (pixels_ is rebuilt each tick
  // by render_()). Food first — the body wins shared pixels.
  const int w = this->panel_w_;
  if (this->snake_food_ != SNAKE_NO_FOOD)
    this->pixels_.push_back({(int16_t) (this->snake_food_ % w),
                             (int16_t) (this->snake_food_ / w), 255, 0, 0});
  const size_t n = this->snake_body_.size();
  for (size_t i = 0; i < n; i++) {
    // Gradient body (port of the fhlcd snake render): hue drifts +7 deg per
    // step, segments fan out +60 deg head to tail, saturation and value fall
    // off toward the tail; the head is plain white. Gray mode ("Snake Color"
    // select): s = 0 makes hsv_to_rgb a pure grayscale with the same value
    // falloff — SNAKE_GRAY_V (180) at the neck down to ~108 at the tail;
    // the hue drift keeps running but has no visible effect at s = 0.
    float t = (float) i / (float) n;
    float hue = std::fmod(this->snake_hue_ + t * 60.0f, 360.0f);
    float sat = 1.0f - t * 0.4f;
    float val = 1.0f - t * 0.4f;
    if (this->snake_gray_) {
      sat = 0.0f;
      val = SNAKE_GRAY_V * (1.0f - t * 0.4f);
    }
    if (i == 0) {
      sat = 0.0f;
      val = 1.0f;
    }
    uint8_t r, g, b;
    hsv_to_rgb(hue, sat, val, r, g, b);
    uint16_t pos = this->snake_body_[i];
    this->pixels_.push_back({(int16_t) (pos % w), (int16_t) (pos / w), r, g, b});
  }
}

// One AI step. Returns false if the snake died (already reset by snake_die_).
bool WeatherStation::snake_step_once_() {
  this->snake_steer_();

  const int w = this->panel_w_;
  uint16_t head = this->snake_body_[0];
  int hx = head % w;
  int hy = head / w;
  int nx = hx + this->snake_dir_x_;
  int ny = hy + this->snake_dir_y_;

  if (this->snake_cell_blocked_(nx, ny)) {
    this->snake_die_();
    return false;
  }

  uint16_t nh = (uint16_t) (ny * w + nx);
  this->snake_body_.insert(this->snake_body_.begin(), nh);
  set_bit(this->snake_occ_.get(), (int) nh, true);
  if (nh == this->snake_food_) {
    this->snake_score_++;
    this->snake_spawn_food_();
  } else {
    uint16_t tail = this->snake_body_.back();
    this->snake_body_.pop_back();
    set_bit(this->snake_occ_.get(), (int) tail, false);
  }
  this->snake_hue_ = std::fmod(this->snake_hue_ + 7.0f, 360.0f);
  return true;
}

void WeatherStation::snake_die_() {
  this->snake_deaths_++;
  if (this->snake_score_ > this->snake_best_)
    this->snake_best_ = this->snake_score_;
  ESP_LOGI(TAG, "snake died: score=%d, best=%d, deaths=%d", this->snake_score_,
           this->snake_best_, this->snake_deaths_);
  this->snake_reset_();
}

void WeatherStation::snake_reset_() {
  const int w = this->panel_w_;
  const int total = w * this->panel_h_;
  this->snake_score_ = 0;
  this->snake_dir_x_ = 1;
  this->snake_dir_y_ = 0;
  this->snake_food_ = SNAKE_NO_FOOD;
  this->snake_body_.clear();
  if (this->snake_occ_ == nullptr)
    return;
  std::memset(this->snake_occ_.get(), 0, ((size_t) total + 7) / 8);

  // Spawn the head at a free cell: rejection sampling first, then a linear
  // scan as the fallback (board nearly full)
  uint16_t head = SNAKE_NO_FOOD;
  for (int i = 0; i < 200; i++) {
    uint16_t idx = (uint16_t) (rand_int(0, this->panel_h_ - 1) * w + rand_int(0, w - 1));
    if (this->snake_cell_free_(idx, SNAKE_NO_FOOD)) {
      head = idx;
      break;
    }
  }
  if (head == SNAKE_NO_FOOD) {
    for (uint16_t idx = 0; idx < (uint16_t) total; idx++) {
      if (this->snake_cell_free_(idx, SNAKE_NO_FOOD)) {
        head = idx;
        break;
      }
    }
  }
  if (head == SNAKE_NO_FOOD)
    return;  // panel fully covered — retry on later ticks
  this->snake_body_.push_back(head);
  set_bit(this->snake_occ_.get(), (int) head, true);
  this->snake_spawn_food_();
}

void WeatherStation::snake_spawn_food_() {
  const int w = this->panel_w_;
  // Any free cell goes — pocket apples are welcome, they make death traps
  for (int i = 0; i < 1000; i++) {
    uint16_t idx = (uint16_t) (rand_int(0, this->panel_h_ - 1) * w + rand_int(0, w - 1));
    if (this->snake_cell_free_(idx, SNAKE_NO_FOOD)) {
      this->snake_food_ = idx;
      this->snake_food_stale_ = 0;
      this->snake_food_body_stale_ = 0;
      this->snake_food_rejects_ = 0;
      // New food — new BFS tie-break rotation (see snake_bfs_next_)
      this->snake_bfs_rot_ = (uint8_t) rand_int(0, 3);
      return;
    }
  }
  this->snake_food_ = SNAKE_NO_FOOD;  // board full — steer in survival mode
}

// Port of the fhlcd snake "smart" AI level plus a mistake probability
// (Snake Skill): follow the BFS path to the food, but normally only if the
// move keeps the tail reachable (the snake cannot wall itself off). With
// probability snake_mistake_p_ the check is skipped for one step — mistakes
// are free in the open and lethal near glyph pockets, which is exactly where
// deaths should come from. Refused moves fall back to flood-fill survival.
void WeatherStation::snake_steer_() {
  const int w = this->panel_w_;
  uint16_t head = this->snake_body_[0];
  int hx = head % w;
  int hy = head / w;

  uint16_t next;
  if (this->snake_food_ != SNAKE_NO_FOOD &&
      this->snake_bfs_next_(head, this->snake_food_, next)) {
    int dx = (int) (next % w) - hx;
    int dy = (int) (next / w) - hy;
    if (this->snake_can_move_(dx, dy)) {
      // Mistake roll: skip the safety check with probability p. Intermediate
      // approach steps pass the check anyway — mistakes only ever matter at
      // the eat step, so they accumulate exactly where they are lethal
      bool mistake = (rand_float() < this->snake_mistake_p_);
      if (mistake || this->snake_is_safe_move_(next % w, next / w)) {
        this->snake_dir_x_ = (int8_t) dx;
        this->snake_dir_y_ = (int8_t) dy;
        this->snake_food_stale_ = 0;
        this->snake_food_body_stale_ = 0;
        return;
      }
      // The check refused the move. If it was the eat move itself, this food
      // may be unreachable-by-construction: count refusals and relocate after
      // several of them (with mistakes off, a fully fatal pocket would
      // livelock the approach-refuse-retreat cycle forever)
      if (next == this->snake_food_) {
        this->snake_food_rejects_++;
        if (this->snake_food_rejects_ >= SNAKE_EAT_REJECT_LIMIT) {
          ESP_LOGI(TAG, "snake food unreachable, relocating (score=%d)", this->snake_score_);
          this->snake_spawn_food_();  // resets both counters
          return;
        }
      }
      this->snake_survival_steer_();
      return;
    }
  }
  // No path to the food with the body as walls. The body is not a wall: it
  // moves every step (the tail vacates its cell), so a body enclosure — the
  // food inside a ring of the snake, or a corridor the snake's own body
  // blocks while approaching — is temporary. Re-check reachability ignoring
  // the body: a body-blocked food never counts toward the stale limit (it
  // only feeds the much looser safety net below), while a food walled in by
  // glyphs alone (pockets inside "0"/"8" glyphs) still relocates.
  if (this->snake_can_reach_(this->snake_food_, head, true)) {
    this->snake_food_body_stale_++;
    if (this->snake_food_body_stale_ >= SNAKE_BODY_STALE_LIMIT) {
      // Safety net: the snake keeps circling its own ring around the food
      ESP_LOGI(TAG, "snake food body-locked, relocating (score=%d)", this->snake_score_);
      this->snake_spawn_food_();  // resets both counters
      return;
    }
    this->snake_survival_steer_();
    return;
  }
  // Unreachable even without the body — a glyph pocket: survive, and
  // relocate the food if this drags on
  this->snake_food_stale_++;
  if (this->snake_food_stale_ >= SNAKE_STALE_LIMIT) {
    ESP_LOGI(TAG, "snake food unreachable, relocating (score=%d)", this->snake_score_);
    this->snake_spawn_food_();  // also resets the stale counter
    return;
  }
  this->snake_survival_steer_();
}

// Port of canMove: no reversing into the neck (a 1-length snake may reverse),
// no leaving the panel, no moving into a blocked cell.
bool WeatherStation::snake_can_move_(int dx, int dy) const {
  if (this->snake_body_.size() > 1 && dx == -this->snake_dir_x_ && dy == -this->snake_dir_y_)
    return false;
  const int w = this->panel_w_;
  uint16_t head = this->snake_body_[0];
  int nx = (int) (head % w) + dx;
  int ny = (int) (head / w) + dy;
  return !this->snake_cell_blocked_(nx, ny);
}

// Port of isSafeMove/simulateMove/canReach: simulate one move (head to
// (nx, ny); the tail vacates its cell unless the move eats food) and check
// that the simulated head can still reach the simulated tail — the move must
// not wall the snake in. The occ array is juggled in place: the simulated
// body differs from the real one by +newHead (not marked yet — the caller
// verified it via canMove) and -old tail (cleared here and restored after).
bool WeatherStation::snake_is_safe_move_(int nx, int ny) {
  const int w = this->panel_w_;
  uint16_t nh = (uint16_t) (ny * w + nx);
  size_t n = this->snake_body_.size();
  uint16_t tail = this->snake_body_.back();

  bool eating = (nh == this->snake_food_);
  // The old tail cell is vacated by the simulated move — treat it as free
  set_bit(this->snake_occ_.get(), (int) tail, false);
  uint16_t target;
  if (eating) {
    // Food eaten: the tail stays, the simulated tail is the old tail
    target = tail;
  } else if (n >= 2) {
    // Tail moved up one segment: the simulated tail is body[n-2]
    target = this->snake_body_[n - 2];
  } else {
    // A 1-length snake cannot trap itself
    set_bit(this->snake_occ_.get(), (int) tail, true);
    return true;
  }
  bool ok = this->snake_can_reach_(nh, target);
  set_bit(this->snake_occ_.get(), (int) tail, true);  // restore
  return ok;
}

// Port of canReach: BFS from `from` to `to` over free cells; `to` is exempt
// from the blocked check (it is occupied in occ but is the destination).
// With ignore_body the snake body is treated as passable (glyphs and the
// border still block) — used to distinguish a permanent glyph pocket from a
// temporary body enclosure in the stale logic.
bool WeatherStation::snake_can_reach_(uint16_t from, uint16_t to, bool ignore_body) {
  if (from == to)
    return true;
  if (this->snake_visited_ == nullptr || this->snake_queue_ == nullptr)
    return false;
  const int w = this->panel_w_;
  const int total = w * this->panel_h_;
  uint8_t *visited = this->snake_visited_.get();
  uint16_t *queue = this->snake_queue_.get();
  std::memset(visited, 0, ((size_t) total + 7) / 8);

  // Ring queue: only the live BFS waves are held (two waves are <= 2 x
  // 2 x min(w, h) cells at most); on overflow fail the search — the caller
  // treats it as unreachable and falls back to survival steering
  size_t qh = 0, qt = 0;
  set_bit(visited, (int) from, true);
  queue[qt & (SNAKE_QUEUE_CAP - 1)] = from;
  qt++;
  while (qh != qt) {
    uint16_t cur = queue[qh & (SNAKE_QUEUE_CAP - 1)];
    qh++;
    if (cur == to)
      return true;
    int cx = cur % w;
    int cy = cur / w;
    for (int i = 0; i < 4; i++) {
      static const int8_t DX[4] = {1, -1, 0, 0};
      static const int8_t DY[4] = {0, 0, 1, -1};
      int nx = cx + DX[i];
      int ny = cy + DY[i];
      if (nx < 0 || nx >= w || ny < 0 || ny >= this->panel_h_)
        continue;
      uint16_t nb = (uint16_t) (ny * w + nx);
      if (test_bit(visited, (int) nb))
        continue;
      if (!this->snake_cell_free_(nb, to, ignore_body))
        continue;
      set_bit(visited, (int) nb, true);
      if (qt - qh >= SNAKE_QUEUE_CAP)
        return false;  // ring full — treat as unreachable
      queue[qt & (SNAKE_QUEUE_CAP - 1)] = nb;
      qt++;
    }
  }
  return false;
}

// Port of bfs (reversed): BFS runs FROM the food and the first cell that
// discovers the head is a head-neighbor on a shortest path — returned as the
// first step of the path. No parent array needed. The head is occupied, so
// it is passed as the exempt cell (the Go original exempted the target; the
// direction of traversal is an implementation detail of the same shortest
// path search). The neighbor expansion order is rotated by snake_bfs_rot_,
// rolled once per food spawn: constant for the food's lifetime, so the
// recomputed path keeps the same L-shape and the snake approaches one
// straight angle (the Go original's fixed order does the same), while
// different foods resolve equal-length routes (e.g. the two rows of a glyph
// "С" mouth) differently.
bool WeatherStation::snake_bfs_next_(uint16_t start, uint16_t target, uint16_t &next) {
  if (start == target)
    return false;
  if (this->snake_visited_ == nullptr || this->snake_queue_ == nullptr)
    return false;
  const int w = this->panel_w_;
  const int total = w * this->panel_h_;
  uint8_t *visited = this->snake_visited_.get();
  uint16_t *queue = this->snake_queue_.get();
  std::memset(visited, 0, ((size_t) total + 7) / 8);

  static const int8_t DX[4] = {1, -1, 0, 0};
  static const int8_t DY[4] = {0, 0, 1, -1};
  int8_t dx[4], dy[4];
  const int rot = this->snake_bfs_rot_;
  for (int i = 0; i < 4; i++) {
    dx[i] = DX[(i + rot) & 3];
    dy[i] = DY[(i + rot) & 3];
  }

  // Ring queue as in snake_can_reach_: live waves only, overflow = no path
  // (the stale counter then relocates the food / survival steering kicks in)
  size_t qh = 0, qt = 0;
  set_bit(visited, (int) target, true);
  queue[qt & (SNAKE_QUEUE_CAP - 1)] = target;
  qt++;
  while (qh != qt) {
    uint16_t cur = queue[qh & (SNAKE_QUEUE_CAP - 1)];
    qh++;
    int cx = cur % w;
    int cy = cur / w;
    for (int i = 0; i < 4; i++) {
      int nx = cx + dx[i];
      int ny = cy + dy[i];
      if (nx < 0 || nx >= w || ny < 0 || ny >= this->panel_h_)
        continue;
      uint16_t nb = (uint16_t) (ny * w + nx);
      if (nb == start) {
        // `cur` is adjacent to the head and on a shortest path — it IS the
        // first step (steer computes the direction from start to `next`)
        next = cur;
        return true;
      }
      if (test_bit(visited, (int) nb))
        continue;
      if (!this->snake_cell_free_(nb, start))
        continue;
      set_bit(visited, (int) nb, true);
      if (qt - qh >= SNAKE_QUEUE_CAP)
        return false;  // ring full — treat as unreachable
      queue[qt & (SNAKE_QUEUE_CAP - 1)] = nb;
      qt++;
    }
  }
  return false;
}

// Port of floodFillWithTail: count free cells reachable from (sx, sy). The
// snake tail is exempt (it will have moved by the time the head could get
// anywhere). survivalSteer calls this up to 4 times per step.
int WeatherStation::snake_flood_fill_(int sx, int sy) {
  if (this->snake_visited_ == nullptr || this->snake_queue_ == nullptr)
    return 0;
  const int w = this->panel_w_;
  const int h = this->panel_h_;
  if (sx < 0 || sx >= w || sy < 0 || sy >= h)
    return 0;
  const int total = w * h;
  uint8_t *visited = this->snake_visited_.get();
  uint16_t *queue = this->snake_queue_.get();
  std::memset(visited, 0, ((size_t) total + 7) / 8);

  uint16_t tail = this->snake_body_.empty() ? SNAKE_NO_FOOD : this->snake_body_.back();
  // Ring queue as in snake_can_reach_: live waves only; on overflow stop
  // enqueuing — the count comes out lower (conservative for steering)
  size_t qh = 0, qt = 0;
  uint16_t start = (uint16_t) (sy * w + sx);
  set_bit(visited, (int) start, true);
  queue[qt & (SNAKE_QUEUE_CAP - 1)] = start;
  qt++;
  int count = 0;
  while (qh != qt) {
    uint16_t cur = queue[qh & (SNAKE_QUEUE_CAP - 1)];
    qh++;
    count++;
    int cx = cur % w;
    int cy = cur / w;
    for (int i = 0; i < 4; i++) {
      static const int8_t DX[4] = {1, -1, 0, 0};
      static const int8_t DY[4] = {0, 0, 1, -1};
      int nx = cx + DX[i];
      int ny = cy + DY[i];
      if (nx < 0 || nx >= w || ny < 0 || ny >= h)
        continue;
      uint16_t nb = (uint16_t) (ny * w + nx);
      if (test_bit(visited, (int) nb))
        continue;
      if (!this->snake_cell_free_(nb, tail))
        continue;
      set_bit(visited, (int) nb, true);
      if (qt - qh >= SNAKE_QUEUE_CAP)
        break;  // ring full — stop enqueuing this wave, count stays conservative
      queue[qt & (SNAKE_QUEUE_CAP - 1)] = nb;
      qt++;
    }
  }
  return count;
}

// Port of survivalSteer: of the movable directions pick the one with the
// largest reachable free space; ties break toward the food. If nothing is
// movable, keep the current direction — the step will die and reset.
void WeatherStation::snake_survival_steer_() {
  static const int8_t DIRS[4][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}};
  const int w = this->panel_w_;
  uint16_t head = this->snake_body_[0];
  int hx = head % w;
  int hy = head / w;

  int best_dx = this->snake_dir_x_;
  int best_dy = this->snake_dir_y_;
  int best_space = -1;
  int best_dist = 0x7FFFFFFF;
  for (int i = 0; i < 4; i++) {
    int dx = DIRS[i][0];
    int dy = DIRS[i][1];
    if (!this->snake_can_move_(dx, dy))
      continue;
    int nx = hx + dx;
    int ny = hy + dy;
    int space = this->snake_flood_fill_(nx, ny);
    int dist = 0;
    if (this->snake_food_ != SNAKE_NO_FOOD) {
      int fx = this->snake_food_ % w;
      int fy = this->snake_food_ / w;
      dist = std::abs(nx - fx) + std::abs(ny - fy);
    }
    if (space > best_space || (space == best_space && dist < best_dist)) {
      best_space = space;
      best_dist = dist;
      best_dx = dx;
      best_dy = dy;
    }
  }
  this->snake_dir_x_ = (int8_t) best_dx;
  this->snake_dir_y_ = (int8_t) best_dy;
}

}  // namespace esphome::weather_station

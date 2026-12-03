#include "weather_station.h"
#include "esphome/core/log.h"
#include <cstdio>
#include <cstring>

namespace esphome::weather_station {

static const char *const TAG = "weather_station";

void WeatherStation::set_panel_size(int w, int h) { this->panel_.set_size(w, h); }

void WeatherStation::set_display(display::Display *display) { this->panel_.set_display(display); }

void WeatherStation::setup() {
  ESP_LOGCONFIG(TAG, "WeatherStation setup: %dx%d", this->panel_.width(), this->panel_.height());
  this->panel_.init();
  const size_t total_cells = (size_t) this->panel_.width() * (size_t) this->panel_.height();
  // Overlay per-frame liveness: packed 1 bit per panel cell (~1 KB). The
  // erase pass only needs "alive in the current frame", not a generation.
  // (Unpacked variants cost 8-16 KB and tipped the internal heap over at
  // setup: operator new threw std::bad_alloc, which aborts under
  // -fno-exceptions.)
  this->frame_seen_ = std::unique_ptr<uint8_t[]>((uint8_t *) alloc_big((total_cells + 7) / 8));
  std::memset(this->frame_seen_.get(), 0, (total_cells + 7) / 8);
  this->sky_.setup(this->panel_.width(), this->panel_.height());
  this->precip_.setup(this->panel_.width(), this->panel_.height(), &this->panel_);
  this->destruct_.setup(this->panel_.width(), this->panel_.height(), &this->panel_);
  this->balls_.setup(this->panel_.width(), this->panel_.height(), &this->panel_, &this->destruct_);
  this->snake_.setup(this->panel_.width(), this->panel_.height(), &this->panel_, this,
                     &this->destruct_);
  this->line_buf_ = std::unique_ptr<uint16_t[]>(
      (uint16_t *) alloc_big(this->panel_.width() * sizeof(uint16_t)));
  this->pixels_.reserve(256);
  this->prev_pixels_.reserve(256);
  this->last_render_ms_ = millis() - 20;  // first render tick fires immediately
  if (this->screenshot_port_ != 0)
    this->screenshot_.begin(this->screenshot_port_, &this->panel_, &this->prev_pixels_);
}

void WeatherStation::on_flush_start(uint8_t *data, uint32_t stride_bytes, uint32_t buf_w, uint32_t buf_h) {
  if (this->screenshot_.paused())
    return;  // capture reads bg_ — a flush inside the window sends a UI-only frame (≤20 ms overlay blink)
  if (data == nullptr || !this->panel_.has_snapshot())
    return;
  if (!this->panel_.copy_snapshot(data, stride_bytes, buf_w, buf_h)) {
    // Not a full-screen frame (partial render) — a snapshot copy would be
    // garbage. Invalidate instead of corrupting.
    this->overlay_buf_dirty_ = false;
    return;
  }
  uint16_t *words = reinterpret_cast<uint16_t *>(data);
  const size_t stride_px = stride_bytes / 2;
  // Destruction holes survive LVGL flushes (breakout bounces and snake
  // gnaws): re-apply them to the fresh snapshot AND to the buffer, so the
  // flush carries them to the panel
  if (this->balls_.breakout_mode() || this->snake_.active())
    this->destruct_.apply_destroyed(words, stride_px);
  // Draw the overlay into the buffer before it is flushed: the panel receives
  // the complete frame (UI + overlay) in one pass — no blink. The buffer is
  // only re-rendered in dirty areas by LVGL, so the overlay must be erased
  // again in on_flush_finish or it would be baked into future snapshots.
  for (const auto &p : this->prev_pixels_) {
    if (p.x < 0 || p.x >= this->panel_.width() || p.y < 0 || p.y >= this->panel_.height())
      continue;
    words[(size_t) p.y * stride_px + p.x] = this->panel_.overlay_word(p.r, p.g, p.b);
  }
  this->overlay_buf_dirty_ = true;
}

void WeatherStation::on_flush_finish(uint8_t *data, uint32_t stride_bytes, uint32_t buf_w, uint32_t buf_h) {
  if (this->screenshot_.paused())
    return;  // same pause contract as on_flush_start (the pair is skipped consistently)
  if (!this->overlay_buf_dirty_ || data == nullptr || !this->panel_.has_snapshot() || !this->panel_.bg_valid())
    return;
  if (buf_w != (uint32_t) this->panel_.width() || buf_h != (uint32_t) this->panel_.height())
    return;
  uint16_t *words = reinterpret_cast<uint16_t *>(data);
  const size_t stride_px = stride_bytes / 2;
  for (const auto &p : this->prev_pixels_) {
    if (p.x < 0 || p.x >= this->panel_.width() || p.y < 0 || p.y >= this->panel_.height())
      continue;
    words[(size_t) p.y * stride_px + p.x] = this->panel_.bg_word((size_t) p.y * this->panel_.width() + p.x);
  }
  this->overlay_buf_dirty_ = false;
}

void WeatherStation::render_() {
  const uint32_t tick_start_us = micros();
  uint32_t now = millis();
  if (this->sky_.pixels().empty() || (uint32_t) (now - this->last_sky_ms_) >= 1000) {
    this->last_sky_ms_ = now;
    this->sky_.refresh();
  }

  // Compute the new frame first. Push order is fixed: sky → water →
  // airborne drops → balls → snake, so on shared pixels the later write
  // wins.
  const int w = this->panel_.width();
  const int h = this->panel_.height();
  this->pixels_.clear();
  const std::vector<Pixel> &sky_pixels = this->sky_.pixels();
  this->pixels_.insert(this->pixels_.end(), sky_pixels.begin(), sky_pixels.end());
  this->precip_.update_water(this->precip_.wind_horizontal_ratio(), this->pixels_);
  this->precip_.update(this->pixels_);
  this->balls_.update(this->pixels_);
  this->snake_.update(this->pixels_);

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
  if (this->panel_.bg_valid() && this->frame_seen_ != nullptr) {
    uint8_t *seen = this->frame_seen_.get();
    for (const auto &p : this->pixels_) {
      if (p.x < 0 || p.x >= this->panel_.width() || p.y < 0 || p.y >= this->panel_.height())
        continue;
      set_bit(seen, (int) ((size_t) p.y * (size_t) this->panel_.width() + p.x), true);
    }
    // Collect the truly-vanished pixels for the run-batched restore below
    this->erase_scratch_.clear();
    for (const auto &p : this->prev_pixels_) {
      if (p.x < 0 || p.x >= this->panel_.width() || p.y < 0 || p.y >= this->panel_.height())
        continue;
      size_t idx = (size_t) p.y * (size_t) this->panel_.width() + p.x;
      if (test_bit(seen, (int) idx))
        continue;  // still alive this frame — overwritten in place below
      this->erase_scratch_.push_back(p);
    }
    for (const auto &p : this->pixels_) {
      if (p.x < 0 || p.x >= this->panel_.width() || p.y < 0 || p.y >= this->panel_.height())
        continue;
      set_bit(seen, (int) ((size_t) p.y * (size_t) this->panel_.width() + p.x), false);
    }
    // Run-batched restore of the vanished pixels: background snapshot words,
    // one draw_pixels_at per run of consecutive same-row cells (the per-pixel
    // driver-call overhead dominated the erase pass at ~1000 overlay pixels).
    // The order matches the old per-pixel loop.
    if (this->line_buf_ != nullptr) {
      const std::vector<Pixel> &erased = this->erase_scratch_;
      const size_t n = erased.size();
      size_t i = 0;
      while (i < n) {
        const int y = erased[i].y;
        const int x0 = erased[i].x;
        const size_t start = i;
        size_t len = 1;
        i++;
        while (i < n && erased[i].y == y && erased[i].x == x0 + (int) len)
          len++, i++;
        for (size_t k = 0; k < len; k++)
          this->line_buf_[k] =
              this->panel_.bg_word((size_t) erased[start + k].y * (size_t) w + erased[start + k].x);
        this->panel_.draw_pixels_raw(x0, y, this->line_buf_.get(), (int) len);
      }
    } else {
      for (const auto &p : this->erase_scratch_)
        this->panel_.draw_pixel_raw(p.x, p.y,
                                    this->panel_.bg_word((size_t) p.y * (size_t) w + p.x));
    }
  }

  // Draw the new frame: every current pixel is written unconditionally. For
  // pixels present in both frames this is an in-place overwrite, for fresh
  // pixels a plain draw. Drawn AFTER the erase pass so a vanished pixel's
  // restore never races a fresh pixel landing on the same cell in one tick
  // (the fresh color wins). Run-batched: consecutive same-row pixels go out
  // in one draw_pixels_at call. The iteration order is unchanged, so
  // duplicate cells (food under a body, water under a drop) still resolve
  // last-write-wins exactly like the per-pixel loop did.
  if (this->line_buf_ != nullptr) {
    const std::vector<Pixel> &list = this->pixels_;
    const size_t n = list.size();
    size_t i = 0;
    while (i < n) {
      if (list[i].x < 0 || list[i].x >= w || list[i].y < 0 || list[i].y >= h) {
        i++;
        continue;
      }
      const int y = list[i].y;
      const int x0 = list[i].x;
      const size_t start = i;
      size_t len = 1;
      i++;
      while (i < n && list[i].y == y && list[i].x == x0 + (int) len && list[i].x < w)
        len++, i++;
      for (size_t k = 0; k < len; k++)
        this->line_buf_[k] =
            this->panel_.overlay_word(list[start + k].r, list[start + k].g, list[start + k].b);
      this->panel_.draw_pixels_raw(x0, y, this->line_buf_.get(), (int) len);
    }
  } else {
    for (const auto &p : this->pixels_)
      this->panel_.draw_pixel_raw(p.x, p.y, this->panel_.overlay_word(p.r, p.g, p.b));
  }

  std::swap(this->prev_pixels_, this->pixels_);
  this->pixels_.clear();
  // Tick cost EMA (see get_tick_us)
  uint32_t tick_dt = micros() - tick_start_us;
  this->tick_us_ema_ = (this->tick_us_ema_ * 9u + tick_dt) / 10u;
}

void WeatherStation::loop() {
  if (!this->panel_.has_display())
    return;
  if (this->screenshot_.tick())
    return;  // capture in progress: prev_pixels_ must stay frozen for the HTTP handler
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

void WeatherStation::set_screensaver_mode(const std::string &v) {
  bool active = (v == "bouncing balls" || v == "breakout" || v == "pixel bounce");
  bool breakout = (v == "breakout");
  bool pixel_collisions = (v == "breakout" || v == "pixel bounce");
  bool snake = (v == "snake" || v == "serpentarium");
  bool serpentarium = (v == "serpentarium");
  // Any mode switch starts with a clean screen: holes heal on the next
  // LVGL snapshot (bg_ is rewritten from it in full)
  if (active != this->balls_.active() || breakout != this->balls_.breakout_mode() ||
      pixel_collisions != this->balls_.pixel_collisions() || snake != this->snake_.active() ||
      serpentarium != this->snake_.serpentarium())
    this->destruct_.clear_destroyed();
  this->balls_.set_mode(active, breakout, pixel_collisions);
  this->snake_.set_mode(snake, serpentarium);
  this->balls_.note_enabled(active);
}

void WeatherStation::set_status_message_text(const char *text) {
  std::snprintf(this->status_message_, sizeof(this->status_message_), "%s", text);
}

}  // namespace esphome::weather_station

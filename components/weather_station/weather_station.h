#pragma once

#include "esphome/core/component.h"
#include "esphome/core/hal.h"
#include "esphome/components/display/display.h"
#include "ws_balls.h"
#include "ws_core.h"
#include "ws_destruction.h"
#include "ws_precip.h"
#include "ws_screenshot.h"
#include "ws_sky.h"
#include "ws_snake.h"
#include <cstdint>
#include <string>
#include <vector>

namespace esphome::weather_station {

// Component facade: owns the 20ms overlay render tick and the LVGL flush
// hooks, and forwards the public API (called from YAML lambdas / codegen) to
// the subsystem layers. The layers never talk to LVGL — they only see the
// Panel (display + background snapshot) and push Pixel lists.
//
// Layer composition (render order matters, see render_):
//   Panel               — display, bg_ snapshot, draw_pixel_raw, extra-dim
//   SkyLayer            — sun/moon arc + horizon markers
//   PrecipLayer         — precipitation particles + rain-accumulation water CA
//   BallLayer           — bouncing balls / breakout / pixel bounce screensaver
//   DestructionTracker  — breakout holes and snake gnaws (shared)
//   SnakeLayer          — snake screensaver (terrain-aware AI: glyph
//                         avoidance, gnawing, coil unwind)
class WeatherStation : public Component, public StatusSink {
 public:
  WeatherStation() {
    // Wire the snake's collaborators right away: restored template selects
    // fire on_value during their own setup (DATA priority), BEFORE this
    // facade's setup() (AFTER_CONNECTION) gets a chance to run — so panel /
    // status sink must be valid from construction. Both are members (or
    // this), nothing to allocate here.
    this->snake_.bind(&this->panel_, this);
  }

  void setup() override;
  void loop() override;

  void set_panel_size(int w, int h);
  void set_display(display::Display *display);

  // Extra-dim mode flag (from the brightness output write_action): overlay
  // pixels are drawn dimmed (OVERLAY_DIM_SCALE in ws_core.h) instead of full
  // brightness — the overlay equivalent of the clock label's color_clock_dim
  // switch. Nothing is hidden, only colors change.
  void set_extra_dim(bool v) { this->panel_.set_extra_dim(v); }

  void set_simulate_precip(const std::string &v) { this->precip_.set_simulate_precip(v); }
  void set_simulate_precip_strength(float v) { this->precip_.set_simulate_precip_strength(v); }
  void set_simulate_wind_speed(float v) { this->precip_.set_simulate_wind_speed(v); }

  void set_precip_type(int v) { this->precip_.set_precip_type(v); }
  void set_precip_strength(float v) { this->precip_.set_precip_strength(v); }
  void set_wind_speed_real(int v) { this->precip_.set_wind_speed_real(v); }

  // True while precipitation is on screen (airborne drops or visible drying
  // water). The YAML layer reads it once per second to suppress the
  // screensaver: the Screensaver Mode select goes to "none" for the duration
  // (the user's choice is remembered and restored when this clears)
  bool precip_visible() const { return this->precip_.visible(); }

  // Rain accumulation: rain drops land on glyphs, pool on top and drip off
  // the edges (water CA instead of flying over the UI). Off = pass-through.
  void set_rain_accumulation(bool v) { this->precip_.set_rain_accumulation(v); }

  void set_sun_rising(const std::string &v) { this->sky_.set_sun_rising(v); }
  void set_sun_setting(const std::string &v) { this->sky_.set_sun_setting(v); }
  void set_moon_rising(const std::string &v) { this->sky_.set_moon_rising(v); }
  void set_moon_setting(const std::string &v) { this->sky_.set_moon_setting(v); }

  // Screensaver mode string comes from a HA select; the facade parses it and
  // distributes the flags across the ball and snake layers (and clears the
  // destruction state on any mode switch)
  void set_screensaver_mode(const std::string &v);
  void set_screensaver_ball_count(int v) { this->balls_.set_ball_count(v); }
  void set_screensaver_speed(float v) { this->balls_.set_speed(v); }  // px/s
  void set_screensaver_size_min(int v) { this->balls_.set_size_min(v); }
  void set_screensaver_size_max(int v) { this->balls_.set_size_max(v); }
  void set_screensaver_collisions(bool v) { this->balls_.set_collisions(v); }
  void set_screensaver_heal_time(float v) { this->destruct_.set_heal_time(v); }  // seconds, 0 = holes are permanent

  void set_snake_speed(float px_per_s) { this->snake_.set_speed(px_per_s); }
  void set_snake_color(const std::string &v) { this->snake_.set_color(v); }
  void set_snake_growth(int v) { this->snake_.set_growth(v); }
  // Serpentarium food item count (1-5): the food list is topped up to the
  // target each render tick (ignored in single mode, target 1)
  void set_snake_food_count(int v) { this->snake_.set_food_count(v); }
  // Serpentarium snake count (2-10): a change while the serpentarium is
  // active rebuilds the units (full respawn) on the next render tick
  void set_snake_count(int v) { this->snake_.set_count(v); }

  // Screenshot HTTP server port (0 = disabled, the default). Serves the exact
  // panel state (background snapshot + overlay) as a PNG at
  // http://<device-ip>:<port>/screenshot — see ws_screenshot.h
  void set_screenshot_port(uint16_t port) { this->screenshot_port_ = port; }

  // --- Status message slot (StatusSink) ------------------------------------
  // A generic "show this text on the bottom widget" channel: any subsystem
  // can publish a short message. The YAML layer reads it once per second and
  // renders it on the custom text widget (word-wrapped over the two lines)
  // instead of the Custom text input. An empty message (the default) means
  // "nothing to show". The publisher owns the lifetime: it must clear the
  // message when done (e.g. the snake death overlay is cleared on respawn).
  // The component stays LVGL-agnostic — it never touches widgets, it only
  // offers text.
  //
  // The printf-style publisher is the inherited non-virtual
  // StatusSink::set_status_message(fmt, ...) wrapper: it formats and calls
  // the virtual set_status_message_text() below. The virtual method takes an
  // already-formatted string because the Xtensa backend cannot generate
  // thunk code for a variadic virtual method (multiple inheritance).
  void set_status_message_text(const char *text) override;
  void clear_status_message() override { this->status_message_[0] = '\0'; }
  // Current message ("" = none); valid until the next set/clear call
  const char *get_status_message() const { return this->status_message_; }

  // Snake death info for the HA text sensor: the reason of the last death,
  // "none" before the first one — kept until the next death
  const char *get_snake_death_reason() const { return this->snake_.death_reason(); }

  // Exclusion rects: YAML layer reads LVGL widget bounding boxes and pushes
  // them here once per second (clear -> add... -> commit). commit also
  // relocates balls that ended up inside a (grown) rect.
  void clear_exclusion_rects() { this->balls_.clear_exclusion_rects(); }
  void add_exclusion_rect(int x1, int y1, int x2, int y2) { this->balls_.add_exclusion_rect(x1, y1, x2, y2); }
  void commit_exclusion_rects() { this->balls_.commit_exclusion_rects(); }

  // Called from the LVGL on_flush_start trigger (before flush_cb copies the
  // buffer to the panel): copy the buffer as the background snapshot, then
  // draw the overlay pixels INTO the buffer so the flush carries the complete
  // frame — the panel never shows a frame without the overlay (no blink).
  // With full_refresh: true the buffer is always the full screen; a mismatched
  // w/h invalidates the snapshot instead of corrupting it.
  void on_flush_start(uint8_t *data, uint32_t stride_bytes, uint32_t buf_w, uint32_t buf_h);

  // Called from the LVGL on_flush_finish trigger (after flush_cb returned):
  // erase the overlay pixels from the buffer (restore background snapshot
  // words) so the buffer is a clean UI frame again for the next snapshot
  // copy. LVGL only re-renders dirty areas, leftover overlay pixels would
  // otherwise be baked into the buffer forever.
  void on_flush_finish(uint8_t *data, uint32_t stride_bytes, uint32_t buf_w, uint32_t buf_h);

  // Paced render tick rate (EMA), ~50 when running at the 20ms cadence.
  float get_render_fps() const { return this->render_fps_ema_; }

  // Cost of one overlay render tick (AI + pixel passes), µs EMA. The tick is
  // paced start-to-start every 20ms (the 1ms main loop polls the gate), so
  // the work runs INSIDE the 20ms window: measured on hardware (2026-10),
  // ~5000µs average does not drop the tick rate; sagging begins above
  // ~10000µs.
  uint32_t get_tick_us() const { return this->tick_us_ema_; }

  float get_setup_priority() const override { return setup_priority::AFTER_CONNECTION; }

 protected:
  void render_();

  Panel panel_{};
  SkyLayer sky_{};
  PrecipLayer precip_{};
  DestructionTracker destruct_{};
  BallLayer balls_{};
  SnakeLayer snake_{};

  std::vector<Pixel> pixels_{};
  std::vector<Pixel> prev_pixels_{};
  // Erase-pass scratch: pixels of prev_pixels_ that truly vanished this tick,
  // collected for run-batched restore (one draw_pixels_at per run of
  // consecutive same-row cells instead of one call per pixel)
  std::vector<Pixel> erase_scratch_{};
  // Run-batch line buffer (panel-width RGB565 words), allocated in setup()
  std::unique_ptr<uint16_t[]> line_buf_{};
  // Draw-before-erase scratch: packed 1 bit per panel cell (~1 KB) marking
  // which cells hold an overlay pixel in the CURRENT frame, so a pixel
  // present in both frames is overwritten in place instead of being erased
  // and redrawn — the erase/draw gap is what the continuously-scanning DMA
  // picks up as per-frame flicker. Bits are set before the erase pass and
  // cleared after it (same cell list), so the bitmap is all-zero at every
  // tick start. Allocated via alloc_big() (PSRAM-first) together with the
  // other big scratch buffers — the internal heap is too tight.
  std::unique_ptr<uint8_t[]> frame_seen_{};
  // Overlay pixels were drawn into the LVGL draw buffer and must be erased
  // again in on_flush_finish (otherwise they get baked into the snapshot)
  bool overlay_buf_dirty_{false};
  uint32_t last_render_ms_{0};
  uint32_t last_sky_ms_{0};
  float render_fps_ema_{0.0f};
  // Overlay tick cost (µs EMA), see get_tick_us()
  uint32_t tick_us_ema_{0};
  // Status message slot (see set_status_message): the text the YAML layer
  // renders on the bottom widget instead of the Custom text input
  char status_message_[96]{""};

  // Screenshot HTTP server (ws_screenshot.h); disabled unless a port is set
  uint16_t screenshot_port_{0};
  WsScreenshot screenshot_{};
};

}  // namespace esphome::weather_station

#pragma once

#include "esphome/components/display/display.h"
#include "esphome/core/component.h"
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <vector>

namespace esphome::weather_station {

struct Particle {
  float x;
  float y;
  uint32_t timer;
  uint8_t r, g, b;
  const char *type;
  float delay;
  float h_accum;
};

struct Pixel {
  int16_t x;
  int16_t y;
  uint8_t r;
  uint8_t g;
  uint8_t b;
};

// Screensaver ball: square sprite of side `size`, position is the top-left
// corner in float panel coordinates (drawn at rounded coordinates).
struct Ball {
  float x;
  float y;
  float vx, vy;  // px/s
  uint8_t size;
  uint8_t r, g, b;
};

// Widget bounding box in inclusive panel coordinates (1px margin already
// applied by add_exclusion_rect). Balls bounce off these; the component never
// talks to LVGL itself — the YAML layer pushes fresh rects.
struct ExclusionRect {
  int x1, y1, x2, y2;
};

// Breakout mode destruction record: pixel position packed as y * panel_w + x
// and birth tick (millis() / 100; wrap-safe unsigned delta comparison).
struct HealRecord {
  uint16_t pos;
  uint16_t born;
};

// Generic "show this text on the bottom widget" channel: any subsystem can
// publish a short message through this interface, the YAML layer reads it
// once per second and renders it on the custom text widget (word-wrapped over
// the two lines) instead of the Custom text input. Implemented by the
// component facade (which owns the message slot and the publisher-lifetime
// contract); subsystems (the snake death overlay) hold a StatusSink* — this
// keeps them decoupled from the facade header.
//
// The virtual method takes an already-formatted string on purpose: the
// Xtensa backend cannot generate thunk code for a variadic virtual method
// (multiple inheritance), so the printf-style formatting lives in the
// non-virtual set_status_message() wrapper below.
class StatusSink {
 public:
  virtual ~StatusSink() = default;
  virtual void set_status_message_text(const char *text) = 0;
  virtual void clear_status_message() = 0;
  // printf-style convenience wrapper (non-virtual): formats into a scratch
  // buffer (same 96-byte budget as the facade's message slot) and forwards
  // to the virtual setter
  void set_status_message(const char *fmt, ...);
};

// --- shared helpers -------------------------------------------------------

// LVGL RGB565 (no byte swap) word from 8-bit channels, matching lv_color_make.
inline uint16_t rgb888_to_rgb565(uint8_t r, uint8_t g, uint8_t b) {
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
inline uint16_t overlay_rgb565(bool extra_dim, uint8_t r, uint8_t g, uint8_t b) {
  if (extra_dim) {
    r = (uint8_t) ((r * OVERLAY_DIM_SCALE + 127) / 255);
    g = (uint8_t) ((g * OVERLAY_DIM_SCALE + 127) / 255);
    b = (uint8_t) ((b * OVERLAY_DIM_SCALE + 127) / 255);
  }
  return rgb888_to_rgb565(r, g, b);
}

inline int rand_int(int min_val, int max_val) {
  if (min_val >= max_val)
    return min_val;
  return min_val + (std::rand() % (max_val - min_val + 1));
}

inline float rand_float() {
  return (float) std::rand() / ((float) RAND_MAX + 1.0f);
}

inline bool test_bit(const uint8_t *bits, int idx) {
  return (bits[idx >> 3] >> (idx & 7)) & 1;
}

inline void set_bit(uint8_t *bits, int idx, bool value) {
  if (value)
    bits[idx >> 3] |= (uint8_t) (1u << (idx & 7));
  else
    bits[idx >> 3] &= (uint8_t) ~(1u << (idx & 7));
}

// Large scratch buffers (background snapshot, water CA, snake AI scratch,
// the frame-liveness bitmap) prefer PSRAM when it is available: the internal heap
// on this device is nearly exhausted by the LVGL draw buffer + HUB75 DMA
// framebuffer + WiFi stacks, and every new internal allocation tips it over
// (operator new threw std::bad_alloc three times while adding the
// frame-liveness bitmap — which aborts under -fno-exceptions). These buffers
// are touched at most a few thousand times per second; PSRAM bandwidth is
// plenty. Falls back to the default heap (internal) when there is no PSRAM.
// Implemented in ws_core.cpp.
void *alloc_big(size_t bytes);

// The drawing surface shared by all overlay layers: the HUB75 display for
// direct-to-framebuffer writes, the background snapshot copied from the LVGL
// draw buffer on every flush (the obstacle map for ball pixel collisions /
// rain landing, and the erase source that restores the
// exact composited color under each overlay pixel), the panel dimensions and
// the extra-dim color scaling.
class Panel {
 public:
  void set_size(int w, int h) {
    this->panel_w_ = w;
    this->panel_h_ = h;
  }
  void set_display(display::Display *display) { this->display_ = display; }

  int width() const { return this->panel_w_; }
  int height() const { return this->panel_h_; }
  bool has_display() const { return this->display_ != nullptr; }

  // Extra-dim mode flag (from the brightness output write_action): overlay
  // pixels are drawn dimmed (OVERLAY_DIM_SCALE) instead of full brightness —
  // the overlay equivalent of the clock label's color_clock_dim switch.
  // Nothing is hidden, only colors change.
  void set_extra_dim(bool v) { this->extra_dim_ = v; }
  bool extra_dim() const { return this->extra_dim_; }

  // Allocate the background snapshot (setup-time, PSRAM-first via alloc_big)
  void init();
  bool has_snapshot() const { return this->bg_ != nullptr; }
  bool bg_valid() const { return this->bg_valid_; }

  // Background snapshot word access (RGB565, same layout as the LVGL draw
  // buffer, packed positions y * panel_w + x). Erase = write the snapshot
  // word back, which restores the exact composited color under the overlay
  // pixel (including glyphs).
  uint16_t bg_word(size_t idx) const { return this->bg_[idx]; }
  void set_bg_word(size_t idx, uint16_t word) { this->bg_[idx] = word; }

  // Copy the LVGL draw buffer (RGB565, row stride in bytes) as the background
  // snapshot. Returns false (and invalidates the snapshot) when the buffer is
  // not a full-screen frame (partial render) — copying it would be garbage.
  // With full_refresh: true the buffer is always the full screen.
  bool copy_snapshot(uint8_t *data, uint32_t stride_bytes, uint32_t buf_w, uint32_t buf_h);

  // Direct-to-framebuffer write, bypassing LVGL (1x1 RGB565 word)
  void draw_pixel_raw(int x, int y, uint16_t color565);

  // Direct-to-framebuffer write of `count` consecutive RGB565 words of one
  // row starting at x — one driver call instead of `count` (each
  // draw_pixels_at call carries clip-check overhead; the overlay passes are
  // batched by runs of consecutive cells, see render_() in the facade).
  // Clipped to the panel.
  void draw_pixels_raw(int x, int y, const uint16_t *words, int count);

  // RGB565 word for an overlay pixel, scaled down in extra-dim mode
  uint16_t overlay_word(uint8_t r, uint8_t g, uint8_t b) const {
    return overlay_rgb565(this->extra_dim_, r, g, b);
  }

 protected:
  int panel_w_{128};
  int panel_h_{64};
  display::Display *display_{nullptr};
  bool extra_dim_{false};
  std::unique_ptr<uint16_t[]> bg_{};
  bool bg_valid_{false};
};

}  // namespace esphome::weather_station

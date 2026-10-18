#pragma once

// Host-simulation stand-in for esphome/components/display/display.h. Only the
// surface used by ws_core.h/cpp is mocked: the ColorOrder/ColorBitness enums
// (values match esphome-dev display_color_utils.h) and Display with
// draw_pixels_at. The sim implementation decodes RGB565 little-endian words
// into a host framebuffer so Panel::draw_pixel_raw works exactly as on
// device.

#include <cstdint>
#include <cstring>

namespace esphome::display {

enum ColorOrder : uint8_t { COLOR_ORDER_RGB = 0, COLOR_ORDER_BGR = 1, COLOR_ORDER_GRB = 2 };
enum ColorBitness : uint8_t { COLOR_BITNESS_888 = 0, COLOR_BITNESS_565 = 1, COLOR_BITNESS_332 = 2 };

class Display {
 public:
  virtual ~Display() = default;

  virtual void draw_pixels_at(int x_start, int y_start, int w, int h, const uint8_t *ptr, ColorOrder order,
                              ColorBitness bitness, bool big_endian, int x_offset, int y_offset, int x_pad) {
    (void) order;
    if (bitness != COLOR_BITNESS_565 || big_endian || x_offset != 0 || y_offset != 0 || x_pad != 0)
      return;  // sim panels only use the packed little-endian RGB565 path
    if (!this->fb_ || w < 1 || h < 1)
      return;
    for (int dy = 0; dy < h; dy++) {
      for (int dx = 0; dx < w; dx++) {
        int x = x_start + dx;
        int y = y_start + dy;
        if (x < 0 || x >= this->w_ || y < 0 || y >= this->h_)
          continue;
        uint16_t word;
        std::memcpy(&word, ptr + (size_t) (dy * w + dx) * 2, 2);
        this->fb_[(size_t) y * this->w_ + x] = word;
      }
    }
  }

  void draw_pixels_at(int x_start, int y_start, int w, int h, const uint8_t *ptr, ColorOrder order,
                      ColorBitness bitness, bool big_endian) {
    this->draw_pixels_at(x_start, y_start, w, h, ptr, order, bitness, big_endian, 0, 0, 0);
  }

  // Wire the host framebuffer the sim reads back for dumps
  void attach_framebuffer(uint16_t *fb, int w, int h) {
    this->fb_ = fb;
    this->w_ = w;
    this->h_ = h;
  }

 protected:
  uint16_t *fb_{nullptr};
  int w_{0};
  int h_{0};
};

}  // namespace esphome::display

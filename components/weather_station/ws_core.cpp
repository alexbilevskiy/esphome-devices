#include "ws_core.h"
#include <cstdarg>
#include <cstdio>
#include <cstring>

#ifdef USE_ESP32
#include <esp_heap_caps.h>
#endif

namespace esphome::weather_station {

// Same 96-byte budget as the facade's status_message_ slot — messages are
// truncated identically on the way through
void StatusSink::set_status_message(const char *fmt, ...) {
  char buf[96];
  va_list args;
  va_start(args, fmt);
  std::vsnprintf(buf, sizeof(buf), fmt, args);
  va_end(args);
  this->set_status_message_text(buf);
}

void *alloc_big(size_t bytes) {
#ifdef USE_ESP32
  void *p = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (p != nullptr)
    return p;
#endif
  return malloc(bytes);
}

void Panel::init() {
  const size_t total_cells = (size_t) this->panel_w_ * (size_t) this->panel_h_;
  this->bg_ = std::unique_ptr<uint16_t[]>((uint16_t *) alloc_big(total_cells * sizeof(uint16_t)));
}

bool Panel::copy_snapshot(uint8_t *data, uint32_t stride_bytes, uint32_t buf_w, uint32_t buf_h) {
  if (this->bg_ == nullptr || data == nullptr)
    return false;
  if (buf_w != (uint32_t) this->panel_w_ || buf_h != (uint32_t) this->panel_h_) {
    // Not a full-screen frame (partial render) — a snapshot copy would be
    // garbage. Invalidate instead of corrupting.
    this->bg_valid_ = false;
    return false;
  }
  const size_t row_bytes = (size_t) this->panel_w_ * 2;
  for (int y = 0; y < this->panel_h_; y++) {
    std::memcpy(this->bg_.get() + (size_t) y * this->panel_w_, data + (size_t) y * stride_bytes, row_bytes);
  }
  this->bg_valid_ = true;
  return true;
}

void Panel::draw_pixel_raw(int x, int y, uint16_t color565) {
  if (this->display_ == nullptr)
    return;
  if (x < 0 || x >= this->panel_w_ || y < 0 || y >= this->panel_h_)
    return;
  this->display_->draw_pixels_at(x, y, 1, 1, reinterpret_cast<const uint8_t *>(&color565),
                                 display::COLOR_ORDER_RGB, display::COLOR_BITNESS_565, false);
}

void Panel::draw_pixels_raw(int x, int y, const uint16_t *words, int count) {
  if (this->display_ == nullptr || count <= 0)
    return;
  if (x < 0 || x >= this->panel_w_ || y < 0 || y >= this->panel_h_)
    return;
  int max_len = this->panel_w_ - x;
  if (count > max_len)
    count = max_len;
  this->display_->draw_pixels_at(x, y, count, 1, reinterpret_cast<const uint8_t *>(words),
                                 display::COLOR_ORDER_RGB, display::COLOR_BITNESS_565, false);
}

}  // namespace esphome::weather_station

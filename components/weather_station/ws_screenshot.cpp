#include "ws_screenshot.h"

#ifdef USE_ESP_IDF

#include "esphome/core/log.h"

#include <cstddef>
#include <cstring>

namespace esphome::weather_station {

static const char *const TAG = "ws_screenshot";

namespace {

// Stack scratch bound for the HTTP handler: panel widths above this return
// an error instead of overflowing the httpd task stack (this panel is 128 px)
constexpr size_t kMaxWidth = 128;

// CRC-32 (reflected, poly 0xEDB88320) with zlib/PNG external semantics:
// crc32_update(0, ...) == zlib crc32(0, ...), chaining via the return value.
// Self-contained on purpose: the whole encoder is byte-for-byte verifiable
// offline against binascii.crc32 / any PNG decoder, no ROM function involved.
uint32_t crc32_update(uint32_t crc, const uint8_t *data, size_t len) {
  crc = ~crc;
  for (size_t i = 0; i < len; i++) {
    crc ^= data[i];
    for (int k = 0; k < 8; k++)
      crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
  }
  return ~crc;
}

// RGB565 word (lv_color_make layout, the same layout as the bg_ snapshot and
// the overlay words) -> RGB888 with MSB replication
inline void expand565(uint16_t word, uint8_t *out) {
  const uint8_t r5 = (word >> 11) & 0x1F;
  const uint8_t g6 = (word >> 5) & 0x3F;
  const uint8_t b5 = word & 0x1F;
  out[0] = (uint8_t) ((r5 << 3) | (r5 >> 2));
  out[1] = (uint8_t) ((g6 << 2) | (g6 >> 4));
  out[2] = (uint8_t) ((b5 << 3) | (b5 >> 2));
}

inline void put_be32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t) (v >> 24);
  p[1] = (uint8_t) (v >> 16);
  p[2] = (uint8_t) (v >> 8);
  p[3] = (uint8_t) v;
}

inline void put_le16(uint8_t *p, uint16_t v) {
  p[0] = (uint8_t) v;
  p[1] = (uint8_t) (v >> 8);
}

// Append one PNG chunk (length, type, data, CRC-32) at dst[*off], advance
// *off. CRC is the zlib-compatible CRC-32 computed over the chunk type and
// data.
//
// The CRC is computed BEFORE the data is copied: the row payload lives in
// the same buffer as the chunk framing (payload = chunk + 12, i.e.
// data == dst + 12), so the copy below overwrites the source region —
// hashing the data afterwards would read the shifted bytes (every IDAT CRC
// mismatched exactly this way, while IHDR/adler chunks written from separate
// arrays were correct). The copy itself uses memmove: the dst/src regions
// overlap (dst = data - 12).
void png_chunk(uint8_t *dst, size_t *off, const uint8_t type[4], const uint8_t *data, size_t len) {
  uint32_t crc = crc32_update(0, type, 4);
  if (len != 0)
    crc = crc32_update(crc, data, len);
  put_be32(dst + *off, (uint32_t) len);
  *off += 4;
  std::memcpy(dst + *off, type, 4);
  *off += 4;
  if (len != 0)
    std::memmove(dst + *off, data, len);
  *off += len;
  put_be32(dst + *off, crc);
  *off += 4;
}

// Adler-32 over the raw (inflated) zlib stream data — the PNG image rows
// including their filter bytes, not the framing
class Adler32 {
 public:
  void update(const uint8_t *data, size_t len) {
    for (size_t i = 0; i < len; i++) {
      this->a_ += data[i];
      if (this->a_ >= 65521)
        this->a_ -= 65521;
      this->b_ += this->a_;
      if (this->b_ >= 65521)
        this->b_ -= 65521;
    }
  }
  uint32_t value() const { return ((uint32_t) this->b_ << 16) | this->a_; }

 protected:
  uint32_t a_{1};
  uint32_t b_{0};
};

}  // namespace

void WsScreenshot::begin(uint16_t port, const Panel *panel, const std::vector<Pixel> *prev_pixels) {
  this->port_ = port;
  this->panel_ = panel;
  this->prev_pixels_ = prev_pixels;
  this->pause_ack_ = xSemaphoreCreateBinary();
  if (this->pause_ack_ == nullptr) {
    ESP_LOGE(TAG, "Failed to create pause ack semaphore");
    return;
  }
  this->start_server_();
}

void WsScreenshot::start_server_() {
  httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
  cfg.server_port = this->port_;
  // IDF default: the internal heap on this device is nearly exhausted, every
  // extra KB of task stack pushes per-connection allocations (session, lwIP
  // pbufs) over the edge — the server then accepts and instantly closes
  // every connection. The handler's locals are ~1 KB.
  cfg.stack_size = 4096;
  // Unique ctrl_port so it does not clash with any other httpd instance
  cfg.ctrl_port = (uint16_t) (this->port_ + 1u);

  if (httpd_start(&this->server_, &cfg) != ESP_OK) {
    ESP_LOGE(TAG, "Failed to start HTTP server on port %u", (unsigned) this->port_);
    this->server_ = nullptr;
    return;
  }

  httpd_uri_t uri = {};
  uri.uri = "/screenshot";
  uri.method = HTTP_GET;
  uri.handler = WsScreenshot::handle_screenshot_;
  uri.user_ctx = this;
  httpd_register_uri_handler(this->server_, &uri);
  ESP_LOGI(TAG, "Screenshot server started - http://<device-ip>:%u/screenshot", (unsigned) this->port_);
}

bool WsScreenshot::tick() {
  if (this->pause_requested_ && !this->paused_) {
    // Freeze panel state for the HTTP handler: paused_ first (flush hooks
    // early-return), then acknowledge
    this->paused_ = true;
    xSemaphoreGive(this->pause_ack_);
  } else if (!this->pause_requested_ && this->paused_) {
    this->paused_ = false;
  }
  return this->paused_;
}

esp_err_t WsScreenshot::handle_screenshot_(httpd_req_t *req) {
  auto *self = (WsScreenshot *) req->user_ctx;
  if (self == nullptr || self->panel_ == nullptr) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Component not ready");
    return ESP_FAIL;
  }
  if (self->in_progress_) {
    httpd_resp_set_status(req, "503 Service Unavailable");
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_sendstr(req, "Capture in progress, try again");
    return ESP_OK;
  }
  self->in_progress_ = true;

  // Drain a stale ack token (a previous request may have timed out after the
  // main loop had already acknowledged), then request the pause
  xSemaphoreTake(self->pause_ack_, 0);
  self->pause_requested_ = true;
  if (xSemaphoreTake(self->pause_ack_, pdMS_TO_TICKS(1000)) != pdTRUE) {
    self->pause_requested_ = false;
    self->in_progress_ = false;
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Main loop did not pause");
    return ESP_FAIL;
  }

  esp_err_t ret = self->encode_and_send_(req);
  // All panel state reads are done — let the main loop resume
  self->pause_requested_ = false;
  self->in_progress_ = false;
  return ret;
}

esp_err_t WsScreenshot::encode_and_send_(httpd_req_t *req) {
  const int w = this->panel_->width();
  const int h = this->panel_->height();
  if (w < 1 || h < 1 || (size_t) w > kMaxWidth) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Unsupported panel size");
    return ESP_FAIL;
  }

  httpd_resp_set_type(req, "image/png");
  httpd_resp_set_hdr(req, "Content-Disposition", "inline; filename=\"screenshot.png\"");
  httpd_resp_set_hdr(req, "Cache-Control", "no-cache, no-store");

  // Stack scratch: one PNG chunk carrying a stored-deflate block with one
  // image row (framing + zlib header on the first row + block header + row),
  // the per-row overlay colors and their presence bits
  uint8_t chunk[12 + 2 + 5 + 1 + kMaxWidth * 3];
  uint8_t colors[kMaxWidth * 3];
  uint8_t has_over[(kMaxWidth + 7) / 8];
  const size_t row_len = 1 + (size_t) w * 3;  // filter byte + RGB row

  esp_err_t ret;
  auto send = [&](const uint8_t *data, size_t len) -> esp_err_t {
    return httpd_resp_send_chunk(req, (const char *) data, (ssize_t) len);
  };

  // PNG signature + IHDR
  uint8_t head[8 + 25];
  std::memcpy(head, "\x89PNG\r\n\x1a\n", 8);
  uint8_t ihdr[13];
  put_be32(ihdr, (uint32_t) w);
  put_be32(ihdr + 4, (uint32_t) h);
  ihdr[8] = 8;   // bit depth
  ihdr[9] = 2;   // color type: truecolor RGB
  ihdr[10] = 0;  // compression: deflate
  ihdr[11] = 0;  // filter method: adaptive (per-row filter bytes)
  ihdr[12] = 0;  // interlace: none
  size_t off = 8;
  png_chunk(head, &off, reinterpret_cast<const uint8_t *>("IHDR"), ihdr, sizeof(ihdr));
  if ((ret = send(head, off)) != ESP_OK)
    return ret;

  Adler32 adler;

  for (int y = 0; y < h; y++) {
    // Composite row: overlay pixels on top of the background snapshot.
    // Overlay colors go through Panel::overlay_word — the exact quantized
    // word drawn to the panel (extra-dim scaling included). Iterating
    // prev_pixels_ in order and overwriting unconditionally reproduces the
    // draw loop's last-write-wins behavior on shared cells.
    std::memset(colors, 0, (size_t) w * 3);
    std::memset(has_over, 0, sizeof(has_over));
    for (const Pixel &p : *this->prev_pixels_) {
      if (p.y != y || p.x < 0 || p.x >= w)
        continue;
      expand565(this->panel_->overlay_word(p.r, p.g, p.b), colors + (size_t) p.x * 3);
      has_over[p.x >> 3] |= (uint8_t) (1u << (p.x & 7));
    }

    // Payload: zlib stream header (first row only) + stored deflate block
    // header + the image row (filter type 0 = None + RGB pixels)
    uint8_t *payload = chunk + 12;
    size_t plen = 0;
    if (y == 0) {
      payload[plen++] = 0x78;  // CM=8 (deflate), CINFO=7
      payload[plen++] = 0x01;  // FLEVEL=0, FDICT=0, FCHECK valid
    }
    payload[plen++] = (y == h - 1) ? 1 : 0;  // BFINAL, BTYPE=00 (stored)
    put_le16(payload + plen, (uint16_t) row_len);
    plen += 2;
    put_le16(payload + plen, (uint16_t) ~row_len);
    plen += 2;
    payload[plen++] = 0;  // filter type: None
    for (int x = 0; x < w; x++) {
      if (has_over[x >> 3] & (1u << (x & 7))) {
        std::memcpy(payload + plen, colors + (size_t) x * 3, 3);
      } else if (this->panel_->bg_valid()) {
        expand565(this->panel_->bg_word((size_t) y * w + x), payload + plen);
      } else {
        // No snapshot yet: the panel is black at boot, same here
        payload[plen] = payload[plen + 1] = payload[plen + 2] = 0;
      }
      plen += 3;
    }
    // Adler-32 covers the inflated data: the image rows including filter
    // bytes, not the zlib header or the stored block framing
    adler.update(payload + (y == 0 ? 2u : 0u) + 5u, row_len);

    off = 0;
    png_chunk(chunk, &off, reinterpret_cast<const uint8_t *>("IDAT"), payload, plen);
    if ((ret = send(chunk, off)) != ESP_OK)
      return ret;
  }

  // zlib trailer: Adler-32 of all inflated data, then IEND
  uint8_t adler_be[4];
  put_be32(adler_be, adler.value());
  uint8_t tail[16 + 12];
  off = 0;
  png_chunk(tail, &off, reinterpret_cast<const uint8_t *>("IDAT"), adler_be, 4);
  png_chunk(tail, &off, reinterpret_cast<const uint8_t *>("IEND"), nullptr, 0);
  if ((ret = send(tail, off)) != ESP_OK)
    return ret;

  // Terminate the chunked response
  httpd_resp_send_chunk(req, nullptr, 0);
  ESP_LOGD(TAG, "Captured %dx%d PNG", w, h);
  return ESP_OK;
}

}  // namespace esphome::weather_station

#endif  // USE_ESP_IDF

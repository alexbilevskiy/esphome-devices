#pragma once

#include "ws_core.h"

#ifdef USE_ESP_IDF

#include "esp_http_server.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include <cstdint>
#include <vector>

namespace esphome::weather_station {

// HTTP screenshot server: serves the exact panel state as a PNG image at
// http://<device-ip>:<port>/screenshot.
//
// The image is composed from the same state the 20ms overlay render tick
// draws to the panel: the background snapshot (Panel::bg_word, the last
// LVGL-flushed UI frame, with breakout holes already zeroed) plus the
// current overlay pixel list (prev_pixels_) on top. Pixel-exact with the
// HUB75 output: precipitation, water CA, balls/snake, sky arc and extra-dim
// colors are all included. The LVGL draw buffer is not read at all — the
// overlay only exists there for milliseconds between the flush hooks.
//
// Concurrency: every panel state mutation happens in the main task (the
// render tick and the flush hooks, both main-loop driven). The HTTP handler
// runs in the httpd task, so before reading bg_/prev_pixels_ it requests a
// pause via a flag handshake: the handler sets pause_requested_, the main
// loop's tick() sets paused_ (flush hooks early-return too) and gives the
// ack semaphore, the handler encodes and clears the flag. The pause lasts a
// few milliseconds; the only visible side effect is a possible one-frame
// overlay blink if an LVGL flush lands inside the window.
//
// PNG encoder: streaming, stored (uncompressed) deflate blocks — one image
// row per IDAT chunk, written straight into the chunked HTTP response. Zero
// heap allocations: all scratch lives on the handler stack (bounded by
// kMaxWidth). A 128x64 truecolor screenshot is ~25 KB — a debug endpoint
// over LAN does not care about compression.
class WsScreenshot {
 public:
  // Start the HTTP server (called from the facade setup() when a port is
  // configured). Pointers must outlive this object (both are facade members).
  void begin(uint16_t port, const Panel *panel, const std::vector<Pixel> *prev_pixels);

  // Called from the facade loop(): performs the pause handshake. Returns
  // true while a capture is in progress — the facade must skip its render
  // tick so prev_pixels_ stays frozen for the handler.
  bool tick();

  // True while the handler reads panel state: the flush hooks must not
  // mutate bg_ or the LVGL draw buffer.
  bool paused() const { return this->paused_; }

 protected:
  void start_server_();
  esp_err_t encode_and_send_(httpd_req_t *req);

  static esp_err_t handle_screenshot_(httpd_req_t *req);

  uint16_t port_{0};
  httpd_handle_t server_{nullptr};
  const Panel *panel_{nullptr};
  const std::vector<Pixel> *prev_pixels_{nullptr};

  // Pause handshake. Each flag has a single writer task (pause_requested_:
  // handler, paused_: main loop); the semaphore handshakes order memory
  // accesses across tasks.
  volatile bool pause_requested_{false};
  volatile bool paused_{false};
  SemaphoreHandle_t pause_ack_{nullptr};
  // Guards against concurrent HTTP requests
  volatile bool in_progress_{false};
};

}  // namespace esphome::weather_station

#else

namespace esphome::weather_station {

// Screenshot server needs ESP-IDF (esp_http_server + FreeRTOS): inert stub so
// the facade compiles unchanged on other frameworks.
class WsScreenshot {
 public:
  void begin(uint16_t, const Panel *, const std::vector<Pixel> *) {}
  bool tick() { return false; }
  bool paused() const { return false; }
};

}  // namespace esphome::weather_station

#endif  // USE_ESP_IDF

#include "web.h"

#ifdef USE_ESP_IDF

#include <cstring>

#include "esphome/core/log.h"
#include "web_page.h"

namespace esphome {
namespace lidar {

static const char *const TAG = "lidar_web";

// Stack scratch for the JSON handler: a small chunk buffer plus a snapshot
// copy (~1.5 KB). The httpd task stack is sized for it in start().
static constexpr size_t JSON_CHUNK_SIZE = 384;

void LidarWeb::start(uint16_t port, ScanStore *store) {
  store_ = store;

  httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
  cfg.server_port = port;
  // Unique ctrl port so it cannot clash with any other httpd instance.
  cfg.ctrl_port = (uint16_t) (port + 1u);
  // Default is 4 KB; the JSON handler keeps a ~2 KB snapshot + chunk buffer.
  cfg.stack_size = 6144;

  if (httpd_start(&server_, &cfg) != ESP_OK) {
    ESP_LOGE(TAG, "Failed to start HTTP server on port %u", (unsigned) port);
    server_ = nullptr;
    return;
  }

  httpd_uri_t index_uri = {};
  index_uri.uri = "/";
  index_uri.method = HTTP_GET;
  index_uri.handler = LidarWeb::handle_index;
  index_uri.user_ctx = this;
  httpd_register_uri_handler(server_, &index_uri);

  httpd_uri_t json_uri = {};
  json_uri.uri = "/scan.json";
  json_uri.method = HTTP_GET;
  json_uri.handler = LidarWeb::handle_scan_json;
  json_uri.user_ctx = this;
  httpd_register_uri_handler(server_, &json_uri);

  ESP_LOGI(TAG, "Radar page at http://<device-ip>:%u/", (unsigned) port);
}

LidarWeb::~LidarWeb() {
  if (server_ != nullptr)
    httpd_stop(server_);
}

esp_err_t LidarWeb::handle_index(httpd_req_t *req) {
  httpd_resp_set_type(req, "text/html");
  httpd_resp_set_hdr(req, "Cache-Control", "no-cache, no-store");
  return httpd_resp_send(req, PAGE_HTML, strlen(PAGE_HTML));
}

// Streams the frozen lds2d-viz scan format
//   {"freq_hz": 4.93, "n": 357, "points": [{"angle": 12, "dist": 179,
//     "quality": 15000}, ...]}
// point by point via chunked transfer, so no 16 KB JSON buffer is ever
// allocated: a ~1.5 KB snapshot copy plus a small chunk buffer is all it takes.
esp_err_t LidarWeb::handle_scan_json(httpd_req_t *req) {
  auto *self = (LidarWeb *) req->user_ctx;
  if (self == nullptr || self->store_ == nullptr) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Component not ready");
    return ESP_FAIL;
  }

  // Snapshot under the store's mutex, serialize outside of it.
  ScanSnapshot snap;
  self->store_->copy_current(snap);

  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");

  char buf[JSON_CHUNK_SIZE];
  size_t n = 0;
  char tmp[80];

  auto flush = [&]() -> esp_err_t {
    if (n == 0)
      return ESP_OK;
    esp_err_t err = httpd_resp_send_chunk(req, buf, n);
    n = 0;
    return err;
  };
  auto put = [&](const char *s, size_t len) -> esp_err_t {
    if (n + len > sizeof(buf)) {
      if (flush() != ESP_OK)
        return ESP_FAIL;
    }
    memcpy(buf + n, s, len);
    n += len;
    return ESP_OK;
  };

  int len = snprintf(tmp, sizeof(tmp), "{\"freq_hz\": %.2f, \"n\": %u, \"points\": [",
                     (double) snap.freq_hz, (unsigned) snap.valid_count);
  if (put(tmp, len) != ESP_OK)
    return ESP_FAIL;

  bool first = true;
  for (size_t angle = 0; angle < LIDAR_NUM_BINS; angle++) {
    uint16_t dist = snap.dist[angle];
    if (dist == 0)
      continue;  // only valid returns, matching the lds2d viz format
    len = snprintf(tmp, sizeof(tmp), "%s{\"angle\": %u, \"dist\": %u, \"quality\": %u}",
                   first ? "" : ", ", (unsigned) angle, (unsigned) dist,
                   (unsigned) snap.quality[angle]);
    first = false;
    if (put(tmp, len) != ESP_OK)
      return ESP_FAIL;
  }

  if (put("]}", 2) != ESP_OK)
    return ESP_FAIL;
  if (flush() != ESP_OK)
    return ESP_FAIL;
  return httpd_resp_send_chunk(req, NULL, 0);  // terminate the chunked response
}

}  // namespace lidar
}  // namespace esphome

#endif  // USE_ESP_IDF

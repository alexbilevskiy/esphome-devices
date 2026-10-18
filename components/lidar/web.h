#pragma once

#ifdef USE_ESP_IDF

#include <cstdint>

#include <esp_http_server.h>

#include "scan.h"

namespace esphome {
namespace lidar {

// Standalone ESP-IDF HTTP server for the LiDAR: the embedded radar page at "/"
// and the live scan JSON at "/scan.json". Same pattern as weather_station's
// screenshot server: its own httpd task on its own port, no dependency on the
// ESPHome web_server component.
//
// Scan data crosses the task boundary through ScanStore::copy_current(), which
// takes a snapshot under a short mutex - the handler never reads the live
// back buffer, so no pause handshake is needed.
class LidarWeb {
 public:
  void start(uint16_t port, ScanStore *store);
  ~LidarWeb();

 protected:
  static esp_err_t handle_index(httpd_req_t *req);
  static esp_err_t handle_scan_json(httpd_req_t *req);

  httpd_handle_t server_{nullptr};
  ScanStore *store_{nullptr};
};

}  // namespace lidar
}  // namespace esphome

#endif  // USE_ESP_IDF

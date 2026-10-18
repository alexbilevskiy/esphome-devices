#pragma once

#include "ws_core.h"
#include <string>
#include <vector>

namespace esphome::weather_station {

// Sun/moon arc overlay: the sky body positions travel along the screen
// perimeter — the projection of their circular sky path onto the rectangle
// edges (upper half when above the horizon, lower half when below). The
// middle of the screen is the horizon. Self-contained: only consumes the
// HA ISO datetime strings pushed by the YAML layer.
class SkyLayer {
 public:
  void setup(int w, int h);

  void set_sun_rising(const std::string &v) { this->sun_rising_ = v; }
  void set_sun_setting(const std::string &v) { this->sun_setting_ = v; }
  void set_moon_rising(const std::string &v) { this->moon_rising_ = v; }
  void set_moon_setting(const std::string &v) { this->moon_setting_ = v; }

  // Rebuild the cached sky pixel list from the current HA strings (paced by
  // the facade at most once per second)
  void refresh();

  // The current sky pixels (horizon markers + sun + moon with neighbors);
  // copied as-is to the front of each overlay frame
  const std::vector<Pixel> &pixels() const { return this->sky_pixels_; }

 protected:
  int64_t parse_iso_datetime_(const std::string &iso);
  void sky_position_(int64_t rise, int64_t set, int64_t now, int &x, int &y, bool &visible);
  void sky_neighbors_(int x, int y, int out[][2], int &count);

  int panel_w_{128};
  int panel_h_{64};
  std::string sun_rising_{};
  std::string sun_setting_{};
  std::string moon_rising_{};
  std::string moon_setting_{};
  std::vector<Pixel> sky_pixels_{};
};

}  // namespace esphome::weather_station

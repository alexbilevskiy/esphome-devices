#pragma once

#include "ws_core.h"
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace esphome::weather_station {

// Precipitation overlay: airborne particles (rain / snow / wet snow) plus the
// optional rain-accumulation water CA. The two halves are coupled: rain drops
// run a landing scan against the background snapshot and the water grid, and
// deposit their water into the CA instead of flying over the UI.
class PrecipLayer {
 public:
  void setup(int w, int h, Panel *panel);

  // Real weather data setters (from HA sensors)
  void set_precip_type(int v) { this->prec_type_ = v; }
  void set_precip_strength(float v) { this->prec_strength_ = v; }
  void set_wind_speed_real(int v) { this->wind_speed_ = v; }

  // Simulation overrides (template entities): testing without real weather
  void set_simulate_precip(const std::string &v) { this->simulate_precip_ = v; }
  void set_simulate_precip_strength(float v) { this->simulate_precip_strength_ = v; }
  void set_simulate_wind_speed(float v) { this->simulate_wind_speed_ = v; }

  // Rain accumulation: rain drops land on glyphs, pool on top and drip off
  // the edges (water CA instead of flying over the UI). Off = pass-through.
  void set_rain_accumulation(bool v);

  // Quadratic wind drift ratio (0..1 px sideways per px fallen), shared by
  // the particle landing scan and the water CA
  float wind_horizontal_ratio() const;

  // One particle tick: spawn, advance (wind drift + landing scan for rain),
  // push the current particle pixels into `pixels`
  void update(std::vector<Pixel> &pixels);

  // One water CA tick (20ms): rules + draw the deposited water into `pixels`
  void update_water(float wind_ratio, std::vector<Pixel> &pixels);

  // True while precipitation is on screen: airborne drops are active, or
  // deposited water is still visible (drying after the rain stopped — the
  // drying window doubles as hysteresis). The YAML layer uses it to suppress
  // the screensaver while set.
  bool visible() const;

 protected:
  void get_color_for_precip_(const char *type, uint8_t &r, uint8_t &g, uint8_t &b);
  // Resolve the effective precipitation type/strength: the simulation
  // overrides (template select/number) take precedence over real weather data
  void effective_(int &type, float &strength) const;
  // Deposit water into the CA at (x, y). Water only ever sits in air cells
  // (bg_ word == 0), so if the target is inside a glyph (a drop drifted into
  // its side) climb up to the first free cell above it.
  void deposit_water_(int x, int y, uint8_t amount);

  Panel *panel_{nullptr};
  int panel_w_{128};
  int panel_h_{64};

  std::vector<Particle> particles_{};
  float spawn_timer_{0};
  bool precip_active_{false};

  std::string simulate_precip_{""};
  float simulate_precip_strength_{0};
  float simulate_wind_speed_{0};

  int prec_type_{0};
  float prec_strength_{0};
  int wind_speed_{0};

  // Rain accumulation CA: water depth per panel cell (0-255), double
  // buffered so every unit of water moves at most one cell per tick.
  // 16 KB internal RAM total (2 x 8 KB at 128x64).
  std::unique_ptr<uint8_t[]> water_{};
  std::unique_ptr<uint8_t[]> water_next_{};
  bool rain_accumulation_{true};
};

}  // namespace esphome::weather_station

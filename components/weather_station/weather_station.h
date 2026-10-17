#pragma once

#include "esphome/core/component.h"
#include "esphome/core/hal.h"
#include "esphome/components/display/display.h"
#include <memory>
#include <vector>
#include <string>
#include <cstdint>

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

class WeatherStation : public Component {
 public:
  void setup() override;
  void loop() override;

  void set_panel_size(int w, int h) {
    this->panel_w_ = w;
    this->panel_h_ = h;
  }

  void set_display(display::Display *display) { this->display_ = display; }

  // Extra-dim mode flag (from the brightness output write_action): overlay
  // pixels are drawn dimmed (OVERLAY_DIM_SCALE in weather_station.cpp)
  // instead of full brightness — the overlay equivalent of the clock label's
  // color_clock_dim switch. Nothing is hidden, only colors change.
  void set_extra_dim(bool v) { this->extra_dim_ = v; }

  void set_simulate_precip(const std::string &v) { this->simulate_precip_ = v; }
  void set_simulate_precip_strength(float v) { this->simulate_precip_strength_ = v; }
  void set_simulate_wind_speed(float v) { this->simulate_wind_speed_ = v; }

  void set_precip_type(int v) { this->prec_type_ = v; }
  void set_precip_strength(float v) { this->prec_strength_ = v; }
  void set_wind_speed_real(int v) { this->wind_speed_ = v; }

  // Rain accumulation: rain drops land on glyphs, pool on top and drip off
  // the edges (water CA instead of flying over the UI). Off = pass-through.
  void set_rain_accumulation(bool v);

  void set_sun_rising(const std::string &v) { this->sun_rising_ = v; }
  void set_sun_setting(const std::string &v) { this->sun_setting_ = v; }
  void set_moon_rising(const std::string &v) { this->moon_rising_ = v; }
  void set_moon_setting(const std::string &v) { this->moon_setting_ = v; }

  // Screensaver (bouncing balls). Mode string comes from a HA select; active
  // only when it equals "bouncing balls".
  void set_screensaver_mode(const std::string &v);
  void set_screensaver_ball_count(int v);
  void set_screensaver_speed(float v);  // px/s, renormalizes live ball velocities
  void set_screensaver_size_min(int v);
  void set_screensaver_size_max(int v);
  void set_screensaver_collisions(bool v) { this->screensaver_collisions_ = v; }
  void set_screensaver_heal_time(float v);  // seconds, 0 = holes are permanent

  // Snake screensaver (Screensaver Mode = "snake"): self-playing snake on the
  // 1px panel grid. Live widget pixels (bg_ != 0) and the panel border are
  // walls — the snake dies on contact and respawns at a free cell. Speed in
  // px/s (step interval = 1000 / speed).
  void set_snake_speed(float px_per_s);

  // Snake Skill select: per-step probability of skipping the safety check
  // ("careful" = 0, "normal" = 0.05, "reckless" = 0.2) — the source of
  // mortality for an otherwise near-perfect AI
  void set_snake_skill(const std::string &v);

  // Snake Color select: "rainbow" (fhlcd-style hue-drifting gradient,
  // default) or "gray" (monochrome gradient, SNAKE_GRAY_V at the neck
  // falling to 60% toward the tail; the head stays white in both modes)
  void set_snake_color(const std::string &v);

  // Exclusion rects: YAML layer reads LVGL widget bounding boxes and pushes
  // them here once per second (clear -> add... -> commit). commit also
  // relocates balls that ended up inside a (grown) rect.
  void clear_exclusion_rects() { this->rects_.clear(); }
  void add_exclusion_rect(int x1, int y1, int x2, int y2);
  void commit_exclusion_rects();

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

  float get_setup_priority() const override { return setup_priority::AFTER_CONNECTION; }

 protected:
  void render_();
  void refresh_sky_cache_();
  void draw_pixel_raw_(int x, int y, uint16_t color565);
  void update_particles_();
  void update_water_(float wind_ratio);
  void deposit_water_(int x, int y, uint8_t amount);
  // Quadratic wind drift ratio (0..1 px sideways per px fallen), shared by
  // the particle landing scan and the water CA
  float wind_horizontal_ratio_() const;
  void sky_position_(int64_t rise, int64_t set, int64_t now, int &x, int &y, bool &visible);
  void sky_neighbors_(int x, int y, int out[][2], int &count);
  void get_color_for_precip_(const char *type, uint8_t &r, uint8_t &g, uint8_t &b);
  int64_t parse_iso_datetime_(const std::string &iso);

  void update_balls_();
  void spawn_ball_(Ball &b);
  void ball_size_range_(int &smin, int &smax) const;
  // Ball movement bounds: in breakout mode balls fly over widgets, so only
  // the screen border stops them
  bool ball_area_blocked_(int x1, int y1, int x2, int y2) const;
  bool area_blocked_(int x1, int y1, int x2, int y2) const;
  void reroll_ball_sizes_();
  void jitter_ball_angle_(Ball &b);
  // Wall bounce for one axis: reflect that axis' velocity, apply a random
  // ±10° angle jitter (prevents periodic looping trajectories), clamp the
  // reflected component to point away from the wall and renormalize to the
  // configured speed. Recomputes the remaining substep deltas.
  void bounce_ball_(Ball &b, bool horizontal, float inward, float dt, int steps, float &sx, float &sy);
  // Equal-mass elastic collisions between balls (optional, switch-controlled)
  void resolve_ball_collisions_();
  // Breakout mode: a bounce destroys the widget pixels the ball hits
  // (arcanoid-style), holes self-heal
  void destroy_area_(int x1, int y1, int x2, int y2);
  void heal_destroyed_(uint32_t now);
  // Zero the bg_ words of destroyed pixels (after a fresh snapshot copy) and,
  // when buf_data is given, the same positions in the LVGL draw buffer so the
  // flush carries the holes to the panel
  void apply_destroyed_(uint16_t *buf_data, size_t stride_px);
  void clear_destroyed_();

  // Snake screensaver: BFS to food with a tail-reachability safety check plus
  // a flood-fill survival fallback — the fhlcd snake "smart" AI level, with a
  // per-step mistake probability (Snake Skill): occasionally the check is
  // skipped and the greedy route is taken blindly, which inside a glyph
  // pocket is a death trap. The obstacle map is the live background snapshot:
  // widget pixels are walls.
  void update_snake_();
  bool snake_step_once_();
  void snake_reset_();
  void snake_die_();
  void snake_spawn_food_();
  void snake_steer_();
  void snake_survival_steer_();
  bool snake_can_move_(int dx, int dy) const;
  // Port of isSafeMove/simulateMove/canReach: simulate one move (the tail
  // vacates its cell unless the move eats food) and check that the simulated
  // head can still reach the simulated tail — the move must not wall the
  // snake in
  bool snake_is_safe_move_(int nx, int ny);
  // ignore_body: treat the snake body as passable — used by the stale logic
  // in snake_steer_ to tell a permanent glyph pocket (unreachable even
  // without the body) from a temporary body enclosure (rings around the
  // food, body-blocked corridors), which opens up as the tail vacates cells
  bool snake_can_reach_(uint16_t from, uint16_t to, bool ignore_body = false);
  // BFS start -> target; on success returns the first path step in `next`.
  // Implemented as a BFS from the food: the first cell that discovers the
  // head is a head-neighbor on a shortest path. Neighbor expansion order is
  // rotated by snake_bfs_rot_ (rolled once per food spawn) so equal-length
  // routes (e.g. the two rows of a glyph mouth) vary between foods while the
  // approach path keeps one straight angle.
  bool snake_bfs_next_(uint16_t start, uint16_t target, uint16_t &next);
  int snake_flood_fill_(int sx, int sy);
  bool snake_cell_blocked_(int x, int y) const;
  // ignore_body: skip the body-occupancy check (glyphs and the border still
  // block) — see snake_can_reach_
  bool snake_cell_free_(uint16_t idx, uint16_t exempt, bool ignore_body = false) const;

  int panel_w_{128};
  int panel_h_{64};

  display::Display *display_{nullptr};

  // Extra-dim mode (panel brightness == 1): overlay pixels are drawn dimmed
  // (overlay_rgb565 in weather_station.cpp) instead of full brightness —
  // same treatment as the clock label's dim color switch
  bool extra_dim_{false};

  // Background snapshot (RGB565 words, same layout as the LVGL draw buffer).
  // Erase = write the snapshot word back, which restores the exact composited
  // color under the particle (including glyphs).
  std::unique_ptr<uint16_t[]> bg_{};
  bool bg_valid_{false};

  // Rain accumulation CA: water depth per panel cell (0-255), double
  // buffered so every unit of water moves at most one cell per tick.
  // 2 KB internal RAM total.
  std::unique_ptr<uint8_t[]> water_{};
  std::unique_ptr<uint8_t[]> water_next_{};
  bool rain_accumulation_{true};

  std::vector<Particle> particles_{};
  std::vector<Pixel> pixels_{};
  std::vector<Pixel> prev_pixels_{};
  std::vector<Pixel> sky_pixels_{};
  // Draw-before-erase scratch: packed 1 bit per panel cell (~1 KB) marking
  // which cells hold an overlay pixel in the CURRENT frame, so a pixel
  // present in both frames is overwritten in place instead of being erased
  // and redrawn — the erase/draw gap is what the continuously-scanning DMA
  // picks up as per-frame flicker. Bits are set before the erase pass and
  // cleared after it (same cell list), so the bitmap is all-zero at every
  // tick start. Allocated via alloc_big_() (PSRAM-first) together with the
  // other big scratch buffers — the internal heap is too tight.
  std::unique_ptr<uint8_t[]> frame_seen_{};
  uint32_t last_render_ms_{0};
  uint32_t last_sky_ms_{0};
  float render_fps_ema_{0.0f};
  float spawn_timer_{0};
  bool precip_active_{false};

  std::string simulate_precip_{""};
  float simulate_precip_strength_{0};
  float simulate_wind_speed_{0};

  int prec_type_{0};
  float prec_strength_{0};
  int wind_speed_{0};

  std::string sun_rising_{};
  std::string sun_setting_{};
  std::string moon_rising_{};
  std::string moon_setting_{};

  // Screensaver state
  std::vector<Ball> balls_{};
  std::vector<ExclusionRect> rects_{};
  int ball_count_{10};
  float ball_speed_{30.0f};  // px/s
  int ball_size_min_{1};
  int ball_size_max_{1};
  bool screensaver_active_{false};
  bool screensaver_collisions_{false};
  bool balls_breakout_{false};
  // Pixel collision modes (breakout + pixel bounce): balls bounce off live
  // background pixels instead of widget bounding boxes; breakout additionally
  // destroys the pixels it hits
  bool balls_pixel_collisions_{false};

  // Breakout destruction state: 1 bit per pixel (holes survive LVGL flushes
  // via re-apply in on_flush_start) + heal records capped at 512 entries
  std::unique_ptr<uint8_t[]> destroyed_bits_{};
  std::vector<HealRecord> destroyed_list_{};
  uint16_t heal_ticks_{100};  // heal time in 100 ms ticks; 0 = never heal
  // Overlay pixels were drawn into the LVGL draw buffer and must be erased
  // again in on_flush_finish (otherwise they get baked into the snapshot)
  bool overlay_buf_dirty_{false};
  // Balls are not drawn until the YAML layer committed the first rect set,
  // so they never overlap widgets after boot.
  bool rects_committed_{false};
  uint32_t last_balls_ms_{0};

  // Snake screensaver state. Score/best/deaths live in RAM only (no
  // persistence). Body cells are packed positions y * panel_w + x.
  bool snake_active_{false};
  std::vector<uint16_t> snake_body_{};  // head at [0], tail at the back
  uint16_t snake_food_{0xFFFF};         // 0xFFFF = no free cell for food
  int8_t snake_dir_x_{1};
  int8_t snake_dir_y_{0};
  uint16_t snake_interval_ms_{20};  // step interval = 1000 / speed px/s
  uint32_t snake_last_step_ms_{0};
  int snake_score_{0};
  int snake_best_{0};
  int snake_deaths_{0};
  float snake_hue_{120.0f};
  // Search scratch shared by BFS / flood fill (3 KB at 128x64): 1-bit body
  // occupancy bitmap, 1-bit per-search visited bitmap and a 512-entry ring
  // queue (a BFS wave on a 128x64 grid is <= 128 cells, two live waves fit
  // with a 2x margin; overflow fails the search into survival steering). No
  // BFS parents: the food->head BFS returns the first step directly.
  // Allocated once in setup() and reused in place — no per-step allocations.
  std::unique_ptr<uint8_t[]> snake_occ_{};
  std::unique_ptr<uint8_t[]> snake_visited_{};
  std::unique_ptr<uint16_t[]> snake_queue_{};
  // Consecutive steps with no path to the food; at SNAKE_STALE_LIMIT the
  // food is relocated (it can be fully walled in by glyphs and the body)
  int snake_food_stale_{0};
  // Consecutive steps where the food is unreachable with the body as walls
  // but reachable without it (temporary body enclosure: rings around the
  // food, body-blocked corridors — the body moves and the path reopens).
  // Does NOT relocate at SNAKE_STALE_LIMIT; at the much looser
  // SNAKE_BODY_STALE_LIMIT it is a safety net against the snake endlessly
  // circling its own ring around the food
  int snake_food_body_stale_{0};
  // Rejected eat moves on the current food; at SNAKE_EAT_REJECT_LIMIT the
  // food is relocated (with mistakes disabled a fully fatal pocket would
  // livelock the approach-refuse-retreat cycle forever)
  int snake_food_rejects_{0};
  // Probability of skipping the safety check per step (Snake Skill select)
  float snake_mistake_p_{0.05f};
  // Snake Color select: "gray" = monochrome body gradient (SNAKE_GRAY_V at
  // the neck, falling to 60% toward the tail, head stays white); anything
  // else = the fhlcd rainbow gradient
  bool snake_gray_{false};
  // BFS neighbor expansion order rotation (0-3), rolled once per food spawn:
  // constant for the food's lifetime so the recomputed path keeps the same
  // L-shape (one straight angle approach), varied across foods so equal-length
  // ties (glyph pockets) resolve differently
  uint8_t snake_bfs_rot_{0};
};

}  // namespace esphome::weather_station

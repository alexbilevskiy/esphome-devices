#pragma once

#include "ws_core.h"
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace esphome::weather_station {

// Snake food sentinel: no free cell for food on the whole panel (spawn
// failed) — the snake dies on the next step and respawns
static constexpr uint16_t SNAKE_NO_FOOD = 0xFFFF;

// Snake BFS ring queue capacity (power of two — indexed with & mask). The
// queue only holds the live BFS wave layers: on an open 128x64 grid a layer
// is at most ~min(w, h) cells and the 1-px snake body only splits waves
// around itself, so 1024 leaves a wide margin. Overflow fails the search
// into "no step" (a safety net — not reachable in practice).
static constexpr size_t SNAKE_QUEUE_CAP = 1024;

// Snake screensaver (Screensaver Mode = "snake"): placeholder snake on the
// 1px panel grid. Each step runs a plain classic BFS from the food — the
// snake's own body is the ONLY obstacle; UI glyphs are ignored and the snake
// crawls straight over them. No gnawing, no widget collisions. A step with
// no legal neighbor (the head sealed by its own body and the panel border)
// kills the snake: the death hold overlay, then an instant respawn. Speed in
// px/s (step interval = 1000 / speed).
//
// Implementation is split across two TUs of this one class:
//   ws_snake.cpp     — state, lifecycle (bind/setup/set_active/setters),
//                      step pacing, death/respawn, rendering
//   ws_snake_ai.cpp  — AI steering: the plain BFS search bfs_step_
class SnakeLayer {
 public:
  // Wire the collaborators (panel, status sink). Called from the facade
  // constructor: the restored Screensaver Mode select fires on_value during
  // its own setup (DATA priority), i.e. BEFORE the facade's setup()
  // (AFTER_CONNECTION), so the sink must be valid from construction.
  void bind(Panel *panel, StatusSink *sink);
  // Allocate the BFS scratch (setup-time, PSRAM-first); sizes come from
  // set_panel_size on the facade, so this runs in the facade's setup()
  void setup(int w, int h, Panel *panel, StatusSink *sink);

  // Mode switch (from the facade): entering clears the body (the snake
  // spawns on the first render tick), leaving clears it too (the next erase
  // pass restores the last frame's snake pixels).
  // Score/best/deaths survive the switch in RAM.
  void set_active(bool v);

  void set_speed(float px_per_s);
  // Snake Color select: "rainbow" (hue-drifting gradient, default) or "gray"
  // (monochrome gradient, SNAKE_GRAY_V at the neck falling to 60% toward the
  // tail; the head stays white in both modes)
  void set_color(const std::string &v);
  // How many segments one food adds to the body (1-20, default 1). The
  // growth is applied over the following steps: each step after the eat the
  // tail stays in place until the pending growth is used up
  void set_growth(int v);

  // One render tick: step pacing, BFS steps, death hold, and pushing the
  // current state (food + body) into `pixels`
  void update(std::vector<Pixel> &pixels);

  bool active() const { return this->active_; }
  // Reason of the last snake death: "none" (never died yet), "wall" (sealed
  // by the panel border), "self" (sealed by its own body). Persisted until
  // the next death — the HA text sensor reads it as-is
  const char *death_reason() const { return this->death_reason_; }

 protected:
  // One step: BFS picks the next cell, the body moves. Returns false if the
  // snake died (already reset by die_).
  bool step_once_();
  // Death: freeze the body in place (drawn dark red, no stepping) for
  // SNAKE_DEATH_HOLD_MS, remember the reason and the score; the actual
  // respawn (reset_) happens in update() once the hold expires
  void die_(const char *reason);
  void reset_();
  void spawn_food_();
  // Plain BFS from the food over the panel (4-neighborhood): the snake's own
  // body is the only obstacle (the tail included), the panel border is not
  // generated. No distance map: the search runs over a 1-bit visited map and
  // records the BFS level of the first discovery of each head-neighbor —
  // the first discovery level IS the shortest step count from the food, so
  // the minimal level picks the same step a dist-map flood would; the first
  // step is the head-neighbor with the minimal level (ties: first in the
  // fixed neighbor order). Returns false when no head-neighbor is reached —
  // the head is sealed by its own body and the border.
  bool bfs_step_(uint16_t head, uint16_t food, uint16_t &next);
  // Occupied by the snake body (O(1) via the occupancy bitmap)
  bool body_at_(uint16_t idx) const;

  Panel *panel_{nullptr};
  StatusSink *sink_{nullptr};
  int panel_w_{128};
  int panel_h_{64};

  bool active_{false};
  std::vector<uint16_t> body_{};  // head at [0], tail at the back
  uint16_t food_{SNAKE_NO_FOOD};
  uint16_t interval_ms_{20};  // step interval = 1000 / speed px/s
  uint32_t last_step_ms_{0};
  int score_{0};
  int best_{0};
  int deaths_{0};
  float hue_{120.0f};
  int growth_{1};
  int growth_pending_{0};
  // Death hold (overlay): the body is frozen dark red for this long before
  // the respawn; the death reason/score are published via the status message
  // slot for the same duration
  uint32_t dead_until_ms_{0};
  char death_reason_[12]{"none"};
  // BFS scratch: 1-bit body occupancy bitmap, 1-bit per-search visited map
  // and the BFS ring queue (~4 KB at 128x64 total). Allocated once in
  // setup() and reused in place — no per-step allocations. No distance map:
  // the BFS records the first discovery level of each head-neighbor
  // candidate instead (see bfs_step_ in ws_snake_ai.cpp).
  std::unique_ptr<uint8_t[]> occ_{};
  std::unique_ptr<uint8_t[]> visited_{};  // cleared at the start of each BFS
  std::unique_ptr<uint16_t[]> queue_{};
   // Snake Color = "gray" = monochrome body gradient (SNAKE_GRAY_V at the
   // neck, falling to 60% toward the tail, head stays white); anything
   // else = the rainbow gradient
   bool gray_{false};
   // Snake Color = "sim" = flat magenta body + brighter magenta head
   // (SNAKE_SIM_BODY_V / 255): RGB565 words unique on the whole panel, the
   // host-side simulator (sim/) classifies screenshots by exact word match
   bool sim_{false};
};

}  // namespace esphome::weather_station

#pragma once

#include "ws_core.h"
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace esphome::weather_station {

class DestructionTracker;

// Snake food sentinel: no spawnable cell for food on the whole panel (spawn
// failed) — the snake dies on the next step and respawns
static constexpr uint16_t SNAKE_NO_FOOD = 0xFFFF;

// Snake BFS ring queue capacity (power of two — indexed with & mask). The
// queue holds the live wave layers of every AI search: the tier planner's
// per-tier floods (a tier starts by enqueuing its glyph seeds — up to several
// hundred cells on glyph-dense panels), the tail-safety flood and the unwind
// area flood. 2048 leaves a wide margin; overflow fails a search into the
// safe fallback (unwind / no step — a safety net, not reachable in practice).
static constexpr size_t SNAKE_QUEUE_CAP = 2048;

// Tier-planner glyph seed list capacity: the glyph frontier collected by one
// tier flood becomes the next tier's seed set. Overflow fails the planner
// into the unwind fallback (safe — the snake survives on panels denser than
// this, it just stops terrain-pathing until holes/detours open a path).
static constexpr size_t SNAKE_SEEDS_CAP = 1024;

// Snake screensaver (Screensaver Mode = "snake"): terrain-aware snake on the
// 1px panel grid. UI glyphs (non-zero background words) are gnawable walls:
// the snake walks around them and only gnaws through terrain when it blocks
// the way to the food — walking normally to the blocking wall first, then
// breaching it with the minimal number of gnawed cells (never "straight
// through" while a detour exists). Gnawing is the "ram": before stepping
// onto a glyph the snake stops in front of it and strains for one second —
// bright waves roll along its body — then the pixel is destroyed through the
// shared DestructionTracker (bg word zeroed, healed after Screensaver Heal
// Time, re-applied across LVGL flushes — the same holes as breakout) and the
// head moves in. The snake's own body is always impassable. Food and the
// spawned head only land
// on black cells (bg word == 0 — inside letter cavities is fine). A coiled
// snake unwinds: with no path to the food at all (its own body ring, no
// terrain way through) it takes the largest reachable FREE area and drifts
// outward from its own centroid, expanding the coil radius every revolution
// — and it never gnaws while unwinding: chewing the UI while waiting for its
// own body to untangle would be cheating; when the free pocket runs out of
// moves it dies an honest death. A step with no legal move (the head sealed
// by its own body, terrain and the panel border) kills the snake: the death
// hold overlay, then an instant respawn. Speed in px/s (step interval =
// 1000 / speed).
//
// Implementation is split across two TUs of this one class:
//   ws_snake.cpp     — state, lifecycle (bind/setup/set_active/setters),
//                      step pacing, death/respawn, spawn rules, rendering
//   ws_snake_ai.cpp  — AI steering: glyph test, tier planner (glyph
//                      avoidance / minimal gnaw), tail-safety gate, unwind
class SnakeLayer {
 public:
  // Wire the collaborators (panel, status sink, destruction tracker). Called
  // from the facade constructor: the restored Screensaver Mode select fires
  // on_value during its own setup (DATA priority), i.e. BEFORE the facade's
  // setup() (AFTER_CONNECTION), so the sink must be valid from construction.
  void bind(Panel *panel, StatusSink *sink);
  // Allocate the AI scratch (setup-time, PSRAM-first); sizes come from
  // set_panel_size on the facade, so this runs in the facade's setup()
  void setup(int w, int h, Panel *panel, StatusSink *sink, DestructionTracker *destruct);

  // Mode switch (from the facade): entering clears the body (the snake
  // spawns on the first render tick), leaving clears it too (the next erase
  // pass restores the last frame's snake pixels). Destruction holes are
  // cleared by the facade on any mode switch. Score/best/deaths survive the
  // switch in RAM.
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

  // One render tick: step pacing, AI steps, death hold, and pushing the
  // current state (food + body) into `pixels`
  void update(std::vector<Pixel> &pixels);

  bool active() const { return this->active_; }
  // Reason of the last snake death: "none" (never died yet), "wall" (sealed
  // by the panel border), "self" (sealed by its own body). Persisted until
  // the next death — the HA text sensor reads it as-is
  const char *death_reason() const { return this->death_reason_; }

 protected:
  // One step: the AI picks the next cell; a free cell is stepped onto
  // immediately (commit_step_), a glyph starts the ram strain instead — the
  // stored step commits when the strain timer expires in update(). Returns
  // false if the snake died (already reset by die_)
  bool step_once_();
  // Execute the already-chosen step into `next`: if the cell is terrain, its
  // glyph pixel is destroyed first (bg word zeroed before the head moves in),
  // then the body moves and eat/growth/hue apply. Split out of step_once_ so
  // the ram-strain completion in update() commits the stored step the same
  // way. Never dies (the move was planned and tail-safety-checked before).
  void commit_step_(uint16_t next);
  // Death: freeze the body in place (drawn dark red, no stepping) for
  // SNAKE_DEATH_HOLD_MS, remember the reason and the score; the actual
  // respawn (reset_) happens in update() once the hold expires
  void die_(const char *reason);
  void reset_();
  void spawn_food_();
  // Step decision for one snake step (ws_snake_ai.cpp). Plan::Step: `next`
  // holds a safe step toward the food — the tier planner ranks the head
  // neighbors by the lexicographic (gnawed cells, steps) path cost (walk
  // around glyphs, gnaw the minimal breach when the terrain blocks the way)
  // and the tail-safety gate rejects moves that would seal the head. The
  // planner may always propose gnaw steps along a minimal-breach path to the
  // food. Plan::Unwind: no path to the food at all (the snake coiled itself
  // in, no terrain way through) — `next` holds a ring-unwinding move.
  // Plan::None: no legal move at all — the caller dies.
  enum class Plan { Step, Unwind, None };
  Plan plan_step_(uint16_t head, uint16_t food, uint16_t &next);
  // True when the background snapshot carries a glyph (terrain) word at the
  // cell: a gnawable wall for the AI, never a food/head spawn position.
  // Destroyed pixels (holes) and pre-snapshot panels read as free.
  bool glyph_at_(uint16_t idx) const;
  // Tail-safety gate: simulate the move to `next` (the tail vacates unless
  // the move eats or growth is pending) and flood over the remaining body —
  // the body and the border are not passable, glyphs are (the snake can gnaw
  // its way out of a pocket it walked into). Safe when the new head position
  // can still reach the tail region (the vacated tail cell, or any cell
  // adjacent to it when the tail stays this step). Uses visited_/queue_ —
  // must not run while another search holds them.
  bool step_safe_(uint16_t next) const;
  // Ring-unwind move (coil breakout): among the legal FREE head neighbors
  // (body and glyphs are walls — the snake never gnaws while unwinding) pick
  // the one with the largest reachable free area, tie-broken by the largest
  // distance from the body centroid — the coil expands its radius every
  // revolution. Returns false when there is no legal free move (sealed): an
  // honest loss instead of chewing the UI while waiting. Uses visited_/
  // queue_.
  bool unwind_step_(uint16_t head, uint16_t &next) const;
  // Occupied by the snake body (O(1) via the occupancy bitmap)
  bool body_at_(uint16_t idx) const;

  Panel *panel_{nullptr};
  StatusSink *sink_{nullptr};
  // Shared destruction tracker (the facade's, same instance BallLayer uses
  // in breakout): gnawed glyph pixels are destroyed through it — bg word
  // zeroed, heal per Screensaver Heal Time, flush re-apply. Modes are
  // mutually exclusive, so the two layers never fight over it.
  DestructionTracker *destruct_{nullptr};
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
  // Ram (gnaw strain) state: while gnaw_until_ms_ is non-zero the snake
  // stands before the glyph cell gnaw_target_ and strains (bright waves
  // along the body, phase anchored at gnaw_start_ms_); the stored step
  // commits when the timer expires. Cleared on mode switch, death and reset.
  uint32_t gnaw_until_ms_{0};
  uint16_t gnaw_target_{0};
  uint32_t gnaw_start_ms_{0};
  // AI scratch: 1-bit body occupancy bitmap, 1-bit per-search visited map,
  // the BFS ring queue and the tier-planner glyph seed list (~8 KB at
  // 128x64 total). Allocated once in setup() and reused in place — no
  // per-step allocations. No distance map anywhere: the searches record the
  // first-discovery level of the few cells they actually rank (the head
  // neighbors), see ws_snake_ai.cpp. Seed/queue overflow fails a search
  // into the safe fallback.
  std::unique_ptr<uint8_t[]> occ_{};
  std::unique_ptr<uint8_t[]> visited_{};  // cleared at the start of each search
  std::unique_ptr<uint16_t[]> queue_{};
  std::unique_ptr<uint16_t[]> seeds_{};   // tier planner: glyph seeds per tier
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

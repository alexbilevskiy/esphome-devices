#pragma once

#include "ws_core.h"
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace esphome::weather_station {

class DestructionTracker;

// Snake food sentinel: no free cell for food on the whole panel (spawn
// failed) — the AI then steers in survival mode only
static constexpr uint16_t SNAKE_NO_FOOD = 0xFFFF;

// Snake gnaw mode: the snake stands still and battering-rams the blocking
// glyph cell, destroying 1 px per strike (breakout destruction machinery).
// The price of eating through a glyph is pure time: a tunnel through an
// "e"-like glyph (~5-10 px of wall) takes seconds — a glyph pocket is never
// a dead end. Gnawing only happens when a 0-1 BFS path exists (a glyph wall
// between the snake and the food); when the food is sealed off by the
// snake's OWN body, gnawing cannot help and the survival follow-tail
// untangles the body ring instead. While ramming, a running glow wave (a
// ~3-segment brightening lump) sweeps from the tail to the head within each
// strike cycle: segments in the wave brighten with a smooth profile, the
// strike lands the moment the wave reaches the head (the head then lunges
// into the wall).
// Shared between the state/render TU (ws_snake.cpp: the glow wave animation)
// and the AI TU (ws_snake_ai.cpp: the strike timer).
static constexpr uint32_t SNAKE_GNAW_INTERVAL_MS = 1000;
static constexpr int SNAKE_GNAW_WAVE_HALF = 1;  // glow lump half-width in segments
static constexpr float SNAKE_GNAW_GLOW = 0.35f;  // peak value boost at the wave center

// Snake BFS ring queue capacity (power of two — indexed with & mask). The
// queue only holds the live BFS waves: a wave on a 128x64 grid is at most
// 2 x 64 = 128 cells (two x solutions per row), two live waves <= 256. The
// 0-1 BFS of the gnaw mode (gnaw_next_) keeps adjacent wave layers of
// different costs in the queue at once (push-front for free cells, push-back
// for glyph cells) with up to ~2 inserts per cell; its early exit (stop at
// the head's glyph-count level) keeps the fronts small on the glyph-dense
// panel, and 8192 leaves a wide margin over the worst case. Overflow fails
// the search -> survival steer.
// Shared between ws_snake.cpp (allocation in setup()) and ws_snake_ai.cpp
// (wave push/pop).
static constexpr size_t SNAKE_QUEUE_CAP = 8192;

// Snake screensaver (Screensaver Mode = "snake"): self-playing snake on the
// 1px panel grid, ported from the fhlcd snake "smart" AI level. Live widget
// pixels (bg_ != 0) and the panel border are walls — the snake pathfinds
// around the UI and, where it cannot pathfind around (glyph pockets), eats
// through the glyphs (gnaw mode, shared breakout destruction machinery).
// Speed in px/s (step interval = 1000 / speed).
//
// Implementation is split across two TUs of this one class:
//   ws_snake.cpp     — state, lifecycle (bind/setup/set_active/setters),
//                      step pacing, death/respawn, rendering, obstacle
//                      predicates (cell_blocked_/cell_free_)
//   ws_snake_ai.cpp  — AI steering/pathfinding: steer_, survival_steer_,
//                      can_move_, bfs_next_, gnaw_next_, flood_fill_
class SnakeLayer {
 public:
  // Wire the collaborators (panel, destruction tracker, status sink). Called
  // from the facade constructor: the restored Screensaver Mode select fires
  // on_value during its own setup (DATA priority), i.e. BEFORE the facade's
  // setup() (AFTER_CONNECTION), so the sink must be valid from construction.
  void bind(Panel *panel, DestructionTracker *destruct, StatusSink *sink);
  // Allocate the search scratch (setup-time, PSRAM-first); sizes come from
  // set_panel_size on the facade, so this runs in the facade's setup()
  void setup(int w, int h, Panel *panel, DestructionTracker *destruct, StatusSink *sink);

  // Mode switch (from the facade): entering clears the body (the snake
  // spawns on the first render tick with a valid background snapshot — the
  // widget map must exist before pathfinding can run), leaving clears it too
  // (the next erase pass restores the last frame's snake pixels).
  // Score/best/deaths survive the switch in RAM.
  void set_active(bool v);

  void set_speed(float px_per_s);
  // Snake Color select: "rainbow" (fhlcd-style hue-drifting gradient,
  // default) or "gray" (monochrome gradient, SNAKE_GRAY_V at the neck
  // falling to 60% toward the tail; the head stays white in both modes)
  void set_color(const std::string &v);
  // How many segments one food adds to the body (1-20, default 1). The
  // growth is applied over the following steps: each step after the eat the
  // tail stays in place until the pending growth is used up
  void set_growth(int v);

  // One render tick: step pacing, AI steps, death hold, heal, and pushing
  // the current state (food + body) into `pixels`
  void update(std::vector<Pixel> &pixels);

  bool active() const { return this->active_; }
  // Reason of the last snake death: "none" (alive / never died), "wall"
  // (step into a glyph or the panel border), "self" (step into its own
  // body). For the HA text sensor; the on-panel overlay text goes through
  // the status message slot instead
  const char *death_reason() const { return this->death_reason_; }
  // millis() timestamp when the death hold ends (0 = no death hold active);
  // gates the HA text sensor
  uint32_t dead_until_ms() const { return this->dead_until_ms_; }

 protected:
  // One AI step. Returns false if the snake died (already reset by die_).
  bool step_once_();
  // Death: freeze the body in place (drawn dark red, no stepping) for
  // SNAKE_DEATH_HOLD_MS, remember the reason and the score; the actual
  // respawn (reset_) happens in update() once the hold expires
  void die_(const char *reason);
  void reset_();
  void spawn_food_();
  void steer_();
  // Survival steering: follow-tail first (BFS head->tail stretches the body
  // into a line, untangling any loop the snake tied itself into — including
  // the food sealed inside), then the flood-fill fallback (largest reachable
  // space, ties toward the food), then keep the direction (the step dies)
  void survival_steer_();
  bool can_move_(int dx, int dy) const;
  // BFS start -> target; on success returns the first path step in `next`.
  // Implemented as a BFS from the food: the first cell that discovers the
  // head is a head-neighbor on a shortest path. Neighbor expansion order is
  // rotated by bfs_rot_ (rolled once per food spawn) so equal-length
  // routes (e.g. the two rows of a glyph mouth) vary between foods while the
  // approach path keeps one straight angle.
  bool bfs_next_(uint16_t start, uint16_t target, uint16_t &next);
  // 0-1 BFS from the food for the gnaw mode: stepping into a free cell costs
  // 0, stepping into a glyph pixel costs 1 (the border is a wall; the snake's
  // own body is TRANSPARENT — a temporary wall that moves every step, so a
  // body bend blocking the corridor must not fail the search; body cells are
  // only filtered from the first-step selection, not a legal move). The
  // minimized metric is the pair (glyph pixels eaten, path length), compared
  // lexicographically — glyphs that can be walked around are not touched,
  // and among equal-gnawing routes the snake takes the shortest one (a
  // deterministic gradient toward the food).
  // Two passes, both early-exited at the head's level (without it the 0-1
  // wave sweeps the whole glyph-dense panel and overflows the ring queue
  // into a silent "no path"):
  //   1) classic 0-1 BFS -> the minimal glyph count (a push-front deque
  //      gives a correct count but a stack-order length);
  //   2) plain FIFO BFS over the edges compatible with that count -> the
  //      exact shortest length. Exited once every GLYPH head-neighbor (the
  //      ram targets) carries its length: those get their dlen THROUGH the
  //      head cell (the compatible edge into them comes from the head), so
  //      the wave must live until the head is expanded — an exit on the
  //      head itself or on the free neighbors (which receive their lengths
  //      earlier) leaves the ram target without a length, the first-step
  //      selection skips it, and the snake circles the pocket forever
  //      without ever biting.
  // Returns the first path step: the head-neighbor with the minimal pair
  // (rotation-ordered like bfs_next_).
  bool gnaw_next_(uint16_t head, uint16_t food, uint16_t &next);
  int flood_fill_(int sx, int sy);
  // Blocked cell for movement / spawn / food: panel border, snake body or a
  // live widget pixel (the background snapshot IS the obstacle map — it is
  // rewritten from the LVGL buffer on every flush, so it is always current).
  bool cell_blocked_(int x, int y) const;
  // Free for pathfinding: same predicate, with one exempt cell (the BFS target
  // or the vacating tail — both are reachable/occupied-but-leaving cells).
  bool cell_free_(uint16_t idx, uint16_t exempt) const;

  Panel *panel_{nullptr};
  DestructionTracker *destruct_{nullptr};
  StatusSink *sink_{nullptr};
  int panel_w_{128};
  int panel_h_{64};

  bool active_{false};
  std::vector<uint16_t> body_{};  // head at [0], tail at the back
  uint16_t food_{SNAKE_NO_FOOD};
  int8_t dir_x_{1};
  int8_t dir_y_{0};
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
  // Search scratch shared by BFS / flood fill: 1-bit body occupancy bitmap,
  // 1-bit per-search visited bitmap and a 8192-entry ring queue (a plain BFS
  // wave on a 128x64 grid is <= 128 cells; the gnaw 0-1 BFS also keeps
  // adjacent wave layers of different costs in the queue at once, hence the
  // wider margin; overflow fails the search into survival steering). No BFS
  // parents: the food->head BFS returns the first step directly. Allocated
  // once in setup() and reused in place — no per-step allocations.
  std::unique_ptr<uint8_t[]> occ_{};
  std::unique_ptr<uint8_t[]> visited_{};
  std::unique_ptr<uint16_t[]> queue_{};
  // 0-1 BFS distance maps for the gnaw mode (~24 KB at 128x64, allocated via
  // alloc_big (PSRAM-first) together with the other big scratch buffers;
  // only used while ramming — a cold path). The search minimizes the pair
  // (glyph pixels eaten, path length) LEXICOGRAPHICALLY: dist_ holds the
  // minimal glyph count, dist_len_ the minimal path length among paths with
  // that glyph count. The second key is what gives the snake a deterministic
  // gradient toward the food: with the glyph count alone every cell outside
  // a sealing wall has the SAME distance (it costs one crossing anywhere),
  // so the snake wandered around the wall at random and battered it in
  // arbitrary places, ignoring its own freshly made holes.
  std::unique_ptr<uint8_t[]> dist_{};             // glyph pixels on the path
  std::unique_ptr<uint16_t[]> dist_len_{};        // path length tie-break
  // Gnaw mode (ram): a safe step toward the food is impossible, the snake is
  // battering the glyph cell `gnaw_target_` — it stands still, a
  // running glow wave sweeps through the body each strike cycle, and the
  // head lunges into the wall at the strike, destroying 1 px per
  // SNAKE_GNAW_INTERVAL_MS (breakout destruction machinery). Cleared on any
  // normal navigation step.
  bool gnaw_{false};
  uint32_t gnaw_last_ms_{0};  // millis() of the last strike
  uint16_t gnaw_target_{0xFFFF};  // panel cell under attack
  // Consecutive follow-tail steps in survival steering. Follow-tail is a
  // means (walk the head to the tail to stretch loops apart), not a state:
  // past SNAKE_FOLLOW_TAIL_MAX steps without the path to the food reopening
  // the flood-fill fallback takes over (it moves the body off the blocking
  // configuration instead of walking the same loop forever). Reset on any
  // non-survival step.
  int follow_tail_steps_{0};
  // Snake Color = "gray" = monochrome body gradient (SNAKE_GRAY_V at
  // the neck, falling to 60% toward the tail, head stays white); anything
  // else = the fhlcd rainbow gradient
  bool gray_{false};
  // BFS neighbor expansion order rotation (0-3), rolled once per food spawn:
  // constant for the food's lifetime so the recomputed path keeps the same
  // L-shape (one straight angle approach), varied across foods so equal-length
  // ties (glyph pockets) resolve differently
  uint8_t bfs_rot_{0};
};

}  // namespace esphome::weather_station

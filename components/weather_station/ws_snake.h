#pragma once

#include "ws_core.h"
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace esphome::weather_station {

class DestructionTracker;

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

// Phase-1 target cache age (ws_snake_ai.cpp plan_step_): the nearest-food
// choice is re-probed after this many steps even when the cached food is
// still valid (a closer food may have spawned meanwhile). Between probes the
// cached target is used as-is — the probe BFS used to run every step.
static constexpr uint8_t SNAKE_TARGET_REPLAN_STEPS = 8;

// Maximum snakes in the serpentarium (Serpentarium Snakes slider cap)
static constexpr size_t SNAKE_MAX_UNITS = 10;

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
// Serpentarium (Screensaver Mode = "serpentarium"): the same layer runs N
// snakes (Serpentarium Snakes, 2-10, default 5) sharing Serpentarium Food
// items (1-5, default 2) — an ENDLESS battle royale: there are no rounds and
// no winners. Every snake runs the same terrain-aware AI with all OTHER
// snakes' bodies (and corpses) as impassable walls; the processing order
// rotates each render tick so no snake systematically wins food races, and
// each snake heads for the food nearest to it — nearest by pure step
// distance, any price (a glyph cell costs one step in the target search),
// while the path to that chosen target stays minimal-breach (a free path to
// it always beats a gnawing one). A snake that has no legal step left — sealed by the border,
// its own body, or another snake/corpse (death reason "snake" for the
// latter) — dies: its body stays dark red and remains a WALL until it
// despawns after SNAKE_CORPSE_MS (15 s); without the expiry a corpse sealing
// a food pocket deadlocked the game (the planner treats corpses as absolute
// walls, the survivors unwound forever). The corpse expiry sweep respawns a
// fresh snake in the same slot, so the population dips for the corpse
// window and recovers — an all-snakes-dead board refills within 15 s. The
// 1s gnaw strain is a vulnerable window: at its completion the target cell
// is re-checked, and if another snake occupied it meanwhile (or the stored
// step would now seal the head) the gnawing snake dies instead of
// committing. Serpentarium snakes get distinct base hues spread across the
// color wheel; the head is the snake's own bright color instead of white.
//
// Implementation is split across two TUs of this one class:
//   ws_snake.cpp     — state, lifecycle (bind/setup/set_mode/setters),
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

  // Mode switch (from the facade): active = snake or serpentarium layer is
  // on; serpentarium = multi-snake battle royale. Entering clears everything
  // (the units spawn on the first render tick), leaving clears it too (the
  // next erase pass restores the last frame's snake pixels). Destruction
  // holes are cleared by the facade on any mode switch. best/deaths survive
  // the switch in RAM.
  void set_mode(bool active, bool serpentarium);
  // Single-mode compatibility shim (the host simulator uses it): plain snake
  void set_active(bool v) { this->set_mode(v, false); }

  // Serpentarium snake count (2-10, clamped). Stored; a change while the
  // serpentarium is active rebuilds the units (full respawn) on the next
  // render tick. Ignored in single mode (expected unit count is 1).
  void set_count(int v);

  // Serpentarium food item count (1-5, clamped). Stored; the food list is
  // topped up to this target once per render tick (eating one item spawns a
  // replacement). Lowering the target lets the excess be eaten away without
  // replacement. Ignored in single mode (target is always 1).
  void set_food_count(int v);

  void set_speed(float px_per_s);
  // Snake Color select: "rainbow" (hue-drifting gradient, default), "gray"
  // (monochrome gradient, SNAKE_GRAY_V at the neck falling to 60% toward the
  // tail; the head stays white in both modes), "sim" (flat magenta
  // classification colors for the host simulator) or "random" (a solid vivid
  // hue per snake from the pool SNAKE_RANDOM_HUES, shuffled on every
  // (re)spawn — single mode re-rolls on every respawn; only the brightness
  // falls along the body)
  void set_color(const std::string &v);
  // How many segments one food adds to the body (1-20, default 1). The
  // growth is applied over the following steps: each step after the eat the
  // tail stays in place until the pending growth is used up
  void set_growth(int v);

  // One render tick: step pacing, AI steps, death hold, and pushing the
  // current state (foods + bodies) into `pixels`
  void update(std::vector<Pixel> &pixels);

  bool active() const { return this->active_; }
  bool serpentarium() const { return this->serpentarium_; }
  // Reason of the last snake death: "none" (never died yet), "wall" (sealed
  // by the panel border), "self" (sealed by its own body), "snake" (sealed
  // by another snake or a corpse — serpentarium only). Persisted until the
  // next death — the HA text sensor reads it as-is
  const char *death_reason() const { return this->death_reason_; }

 protected:
  // Per-snake mutable state. In single mode the layer holds exactly one
  // unit; the serpentarium holds Serpentarium Snakes units. Occupancy is
  // tracked twice: per-unit `occ_` (own body only — used to classify death
  // causes) and the layer-wide `occ_any_` (OR of all units, live and dead —
  // what the AI and food spawn treat as walls).
  struct SnakeUnit {
    std::vector<uint16_t> body_{};  // head at [0], tail at the back
    std::unique_ptr<uint8_t[]> occ_{};
    int score_{0};
    float hue_{120.0f};
    int growth_pending_{0};
    uint32_t last_step_ms_{0};
    // Death hold (single mode overlay): the body is frozen dark red for this
    // long before the respawn; the death reason/score are published via the
    // status message slot for the same duration. Unused in the serpentarium
    // (deaths are instant eliminations).
    uint32_t dead_until_ms_{0};
    // Ram (gnaw strain) state: while gnaw_until_ms_ is non-zero the snake
    // stands before the glyph cell gnaw_target_ and strains (bright waves
    // along the body, phase anchored at gnaw_start_ms_); the stored step
    // commits when the timer expires. Cleared on mode switch, death and
    // reset.
    uint32_t gnaw_until_ms_{0};
    uint16_t gnaw_target_{0};
    uint32_t gnaw_start_ms_{0};
    bool alive_{true};  // serpentarium: false = corpse (body stays a wall)
    // Serpentarium corpse expiry: the dead body remains a wall until this
    // millis() timestamp, then despawns (cells freed, occupancy cleared —
    // a corpse sealing a food can no longer deadlock the game) and the
    // sweep respawns a fresh snake in the same slot.
    // 0 = no pending expiry (fresh unit or already despawned).
    uint32_t corpse_until_ms_{0};
    // Phase-1 target cache (plan_step_): the food this snake currently heads
    // for, and the step count since it was (re)chosen. 0xFFFF = no cache
    // (choose on the next step). Re-chosen when the food is gone, every
    // SNAKE_TARGET_REPLAN_STEPS steps, or when the tier flood ranks nothing
    // toward it (immediate re-probe — prevents a false unwind while another
    // food is reachable).
    uint16_t target_food_{0xFFFF};
    uint8_t target_age_{0};
  };

  // One step: the AI picks the next cell; a free cell is stepped onto
  // immediately (commit_step_), a glyph starts the ram strain instead — the
  // stored step commits when the strain timer expires in update(). Returns
  // false if the snake died (already handled by die_).
  bool step_once_(SnakeUnit &s);
  // Step pacing for one unit (accumulate steps due, capped at `max_due` per
  // render tick) plus the gnaw-strain completion — the old inline update()
  // block, threaded per unit. May die (elimination in the serpentarium).
  // Returns the number of AI steps executed this call (the serpentarium's
  // per-tick budget accounting). Single mode passes 8 (speeds above 50 px/s
  // need several steps per 20ms tick); the serpentarium passes a slice of
  // the per-tick budget (snake_count_ + SNAKE_SERP_STEP_BUDGET_EXTRA) — five
  // snakes each burning an 8-step catch-up burst per tick cratered the
  // render loop (40 AI steps/tick equilibrium ≈ 5 fps), but a hard
  // 1 step/snake/tick bound made every FPS drop scale the whole game down
  // smoothly (one cell per tick regardless of elapsed time). Cap 2 holds
  // real-time speed down to ~25 FPS while the worst case stays at 2n AI
  // steps/tick (half the cratering 40), and since the cap ignores the
  // accrued debt, slow ticks cannot rebuild the burst feedback loop.
  int step_unit_(SnakeUnit &s, int max_due);
  // Strain completion: re-validate the stored step — the 1s strain is a
  // vulnerable window, another serpentarium snake may have occupied the
  // target cell or boxed the head in meanwhile. Dies ("snake") instead of
  // committing in that case; otherwise commits exactly like a planned step.
  void finish_gnaw_(SnakeUnit &s);
  // Execute the already-chosen step into `next`: if the cell is terrain, its
  // glyph pixel is destroyed first (bg word zeroed before the head moves in),
  // then the body moves and eat/growth/hue apply. Split out of step_once_ so
  // the ram-strain completion in update() commits the stored step the same
  // way. Never dies (the move was planned and tail-safety-checked before).
  void commit_step_(SnakeUnit &s, uint16_t next);
  // Death: single mode — freeze the body in place (drawn dark red, no
  // stepping) for SNAKE_DEATH_HOLD_MS with the score overlay, respawn when
  // the hold expires. Serpentarium — instant elimination: alive_ = false,
  // the body stays dark red and remains a wall until it despawns (the sweep
  // respawns a fresh snake in the slot). Both update best_/deaths_ and the
  // HA death-reason sensor.
  void die_(SnakeUnit &s, const char *reason);
  // Serpentarium corpse expiry: free the dead body's cells (occupancy bits
  // in occ_any_/occ_, body list) — the next erase pass restores the panel,
  // the AI sees the cells as free again. The sweep respawns a fresh snake
  // in the same slot right after (endless mode, no rounds).
  void despawn_corpse_(SnakeUnit &s);
  // Fresh snake state in an existing slot (score/growth/gnaw/corpse timers
  // zeroed, alive_, hue per mode, head spawned on a black cell avoiding all
  // bodies, fresh step pacing). Used by reset_round_ for every unit and by
  // the corpse-expiry sweep for the respawn.
  void respawn_unit_(SnakeUnit &s);
  // (Re)build the unit vector for the current mode (single: 1 unit,
  // serpentarium: snake_count_) and allocate the per-unit occ bitmaps.
  void build_units_(size_t n);
  // Full respawn: clear every unit via respawn_unit_ (which reseeds the
  // base hues and spawns the heads on black cells avoiding all bodies) and
  // top the food list up to the target count.
  void reset_round_();
  // Place food items on free black cells until the list holds the target
  // count (serpentarium target = food_count_, single mode = 1). Never on a
  // body (incl. corpses), a glyph, or another food; the 1000-try loops give
  // up gracefully on a board full of bodies (empty list = degenerate, the
  // snakes die on their next steps and the endless mode self-heals).
  void top_up_foods_();
  // Serpentarium per-tick flow: corpse-expiry sweep + respawn, rotated-order
  // stepping, food top-up. Single-mode flow lives in update_single_.
  void update_serpentarium_(std::vector<Pixel> &pixels);
  // Single-snake per-tick flow (byte-for-byte the pre-serpentarium update()).
  void update_single_(std::vector<Pixel> &pixels);
  // Push the current state (food + all bodies: corpses dark red, live units
  // in their gradients with gnaw waves) into `pixels`
  void draw_(std::vector<Pixel> &pixels);
  int alive_count_() const;
  // Index of a unit in units_ (for logs) — the reference must point into the
  // units_ vector
  int unit_index_(const SnakeUnit *s) const { return (int) (s - this->units_.data()); }
  // Step decision for one snake step (ws_snake_ai.cpp), two phases.
  // Phase 1 — the target: nearest_food_ picks the food NEAREST to the head,
  // any price (plain BFS where a glyph cell costs one step — the gnaw cost
  // does not influence which food is chosen; a food behind a minimal breach
  // beats a farther free-reachable one). AMORTIZED: the choice is cached in
  // the unit and re-probed only when it goes stale (gone / every
  // SNAKE_TARGET_REPLAN_STEPS steps); a cache hit skips the BFS entirely.
  // Phase 2 — the path: Plan::Step holds a safe step toward that chosen
  // food, ranked by the lexicographic (gnawed cells, steps) path cost — the
  // minimal-breach walk (a free path to the chosen food always beats a
  // gnawing one). The tail-safety gate rejects moves that would seal the
  // head (with a reachable-area cap — see step_safe_). When the probe proved
  // no food reachable at all, the tier flood is skipped entirely (same
  // reachability, proven) and the plan goes straight to the unwind.
  // Plan::Unwind: no usable path to the food — `next` holds a
  // ring-unwinding move; the unit latches into unwind mode (cheap steps
  // until the exit probe finds a reachable food). Plan::None: no legal move
  // at all — the caller dies.
  enum class Plan { Step, Unwind, None };
  Plan plan_step_(SnakeUnit &s, uint16_t head, uint16_t &next);
  // Phase-1 target choice: the nearest food by pure step distance (glyphs
  // are passable at one step — see plan_step_). NoneReachable = the BFS
  // exhausted the reachable region without a food (proof of unreachability —
  // the tier flood would rank nothing); Overflow = the search ring filled
  // (degenerate — the caller falls back to multi-source seeding). Clobbers
  // visited_.
  enum class NearestResult { Found, NoneReachable, Overflow };
  NearestResult nearest_food_(uint16_t head, uint16_t &target);
  // Death by seal (no legal step): classifies the cause by the head's
  // neighbors — another snake or a corpse adjacent = "snake" (serpentarium),
  // own body = "self", border-only = "wall" — then dies. Shared by the
  // Plan::None branch and the latched-unwind dead end.
  void die_sealed_(SnakeUnit &s, uint16_t head);
  // True when the background snapshot carries a glyph (terrain) word at the
  // cell: a gnawable wall for the AI, never a food/head spawn position.
  // Destroyed pixels (holes) and pre-snapshot panels read as free.
  bool glyph_at_(uint16_t idx) const;
  // Tail-safety gate: simulate the move to `next` (the tail vacates unless
  // the move eats or growth is pending) and flood over the remaining body —
  // any snake body (own or other, live or corpse) and the border are not
  // passable, glyphs are (the snake can gnaw its way out of a pocket it
  // walked into). Safe when the new head position can still reach the tail
  // region (the vacated tail cell, or any cell adjacent to it when the tail
  // stays this step). Other snakes' tails are conservatively assumed to
  // stay. Uses visited_/queue_ — must not run while another search holds
  // them.
  bool step_safe_(SnakeUnit &s, uint16_t next) const;
  // Ring-unwind move (coil breakout): among the legal FREE head neighbors
  // (bodies and glyphs are walls — the snake never gnaws while unwinding)
  // pick the one with the largest reachable free area, tie-broken by the
  // largest distance from the body centroid — the coil expands its radius
  // every revolution. Returns false when there is no legal free move
  // (sealed): an honest loss instead of chewing the UI while waiting. Uses
  // visited_/queue_.
  bool unwind_step_(SnakeUnit &s, uint16_t head, uint16_t &next) const;
  // Own body segment (O(1) via the per-unit occupancy bitmap)
  bool own_body_at_(const SnakeUnit &s, uint16_t idx) const {
    return s.occ_ != nullptr && test_bit(s.occ_.get(), (int) idx);
  }
  // Any snake body cell — own, other live snakes and corpses (O(1) via the
  // layer-wide occupancy bitmap). This is what the AI treats as walls.
  bool any_body_at_(uint16_t idx) const {
    return this->occ_any_ != nullptr && test_bit(this->occ_any_.get(), (int) idx);
  }
  // True when idx is one of the active food cells (linear scan, ≤ 5 items)
  bool is_food_(uint16_t idx) const {
    for (uint16_t f : this->foods_) {
      if (f == idx)
        return true;
    }
    return false;
  }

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
  bool serpentarium_{false};
  int snake_count_{5};  // Serpentarium Snakes (2-10), stored for the next build
  std::vector<SnakeUnit> units_{};
  // Active food cells (black, free of bodies/glyphs/other foods). The list
  // is topped up to the target once per render tick: the serpentarium
  // target is food_count_ (Serpentarium Food, 1-5), single mode always 1.
  // An empty list (board full of bodies — degenerate) makes the snakes die
  // on their next steps; the endless mode self-heals on the corpse respawns.
  std::vector<uint16_t> foods_{};
  int food_count_{2};             // Serpentarium Food target (1-5)
  // Food top-up backoff (SNAKE_FOOD_RETRY_MS): a failed placement sweep
  // silences the retries until this millis() timestamp (0 = retry freely)
  uint32_t foods_retry_ms_{0};
  uint16_t interval_ms_{20};      // step interval = 1000 / speed px/s
  int growth_{1};                 // segments gained per eaten food (1-20)
  int best_{0};
  int deaths_{0};
  // rotate_ is the per-tick processing order offset (fairness — no snake
  // systematically wins food races)
  uint32_t rotate_{0};
  char death_reason_[12]{"none"};
  // AI scratch: 1-bit layer-wide body occupancy bitmap (OR of all units),
  // 1-bit per-search visited map, the BFS ring queue and the tier-planner
  // glyph seed list (~11 KB at 128x64 total). The queue carries a parallel
  // per-entry y array so the flood loops decode cells without divisions
  // (x = idx - y*w, one multiply — Xtensa has no hardware divider, and the
  // floods are the AI's hot path). Allocated once in setup() and reused in
  // place — no per-step allocations; searches run sequentially (a unit's
  // steps are processed one at a time), so the scratch is shared.
  // No distance map anywhere: the searches record the first-discovery level
  // of the few cells they actually rank (the head neighbors), see
  // ws_snake_ai.cpp. Seed/queue overflow fails a search into the safe
  // fallback.
  std::unique_ptr<uint8_t[]> occ_any_{};
  std::unique_ptr<uint8_t[]> visited_{};  // cleared at the start of each search
  std::unique_ptr<uint16_t[]> queue_{};
  std::unique_ptr<uint8_t[]> queue_y_{};  // parallel y per queue entry
  std::unique_ptr<uint16_t[]> seeds_{};   // tier planner: glyph seeds per tier
   // Snake Color = "gray" = monochrome body gradient (SNAKE_GRAY_V at the
   // neck, falling to 60% toward the tail, head stays white); anything
   // else = the rainbow gradient
   bool gray_{false};
   // Snake Color = "sim" = flat magenta body + brighter magenta head
   // (SNAKE_SIM_BODY_V / 255): RGB565 words unique on the whole panel, the
   // host-side simulator (sim/) classifies screenshots by exact word match
   bool sim_{false};
   // Snake Color = "random" = each snake takes the next slot of a vivid hue
   // pool shuffled on every (re)spawn round (single mode: pool[0], so every
   // respawn re-rolls the color). Rendering: solid hue — no 60 deg fan along
   // the body, no +7 deg/step drift; saturation stays 1, only the value
   // falls toward the tail (the same falloff shape as gray)
   bool random_{false};
};

}  // namespace esphome::weather_station

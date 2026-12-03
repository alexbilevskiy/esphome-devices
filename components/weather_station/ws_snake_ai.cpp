#include "ws_snake.h"
#include <cstring>

namespace esphome::weather_station {

// --- SnakeLayer AI: terrain-aware steering -----------------------------------
//
// The head steps toward the food across a panel where UI glyphs (non-zero
// background words) are gnawable walls and every snake body — the mover's
// own, other live snakes' and corpses — is an absolute wall. Three decision
// layers, in priority order:
//
// 1. Tier planner — path cost is the lexicographic pair (gnawed cells,
//    steps): entering a free (black) cell costs 1, entering a glyph costs
//    GNAW_COST (more than the longest possible pure walk, so any glyph-free
//    path beats any path with gnaws and a smaller gnaw count always beats a
//    larger one), the bodies and the border are impassable. The result: when
//    a clean path exists the snake walks around the glyphs; when the terrain
//    blocks it, it walks normally to the blocking wall and gnaws the minimal
//    breach — never straight through while a detour exists. Implemented
//    tier-by-tier (tier k = cells reachable with k gnawed cells): each tier
//    is a plain BFS over free cells seeded with the glyph frontier collected
//    by the previous tier; glyph neighbors of the flooded region become the
//    next tier's seeds (a glyph seed acts as a flood source too, so multi-
//    cell-thick walls cost one gnaw per cell). Each tier flood runs to
//    exhaustion while some candidate is still unranked — but the moment the
//    last candidate is ranked, the cascade stops mid-flood: the recorded
//    costs are final (first discovery in the earliest tier IS the minimal
//    cost) and the remaining frontier would serve tiers that are never
//    reached; the cumulative 1-bit visited map keeps the total work bounded
//    by about two grid passes. The four
//    head-neighbor candidates record their cost at first discovery (first
//    discovery in the earliest tier IS the minimal cost; within a tier the
//    step count carries the seed-level approximation — the seed's own walk
//    level from the food is dropped, so among equal-gnaw paths the breach
//    point can be a few steps off optimal; the gnaw count is exact). Gnaw
//    steps are always on the table: the planner only proposes them along a
//    minimal-breach path toward the food, which includes pocket food whose
//    entry is a dead end the tail-safety gate could never approve over free
//    cells alone — the gnaw-escape route is what makes such pockets
//    enterable at all. When NO path exists — the snake coiled into a body
//    ring with no terrain way through — nothing is ranked and the honest
//    unwind takes over (see layer 3). In the serpentarium the same flood
//    treats the other snakes' bodies (and corpses) as ordinary walls: the
//    paths route around the traffic, and a snake sealed by the crowd dies
//    instead of stepping into it.
//
// 2. Tail-safety gate — a candidate is stepped on only if, after the move
//    (the tail vacates unless the move eats or growth is pending), the new
//    head can still reach the tail region through non-body cells (glyphs
//    count as passable: they can be gnawed — this is also what makes
//    dead-end pocket entries with the food inside legal). Other snakes'
//    cells are conservatively assumed to stay occupied (their tails move
//    too, but predicting them is not worth the complexity — the gate errs
//    on the safe side). Rejected candidates fall through to the next-best,
//    then to unwinding. This gate is what keeps the greedy per-step
//    following from sealing the head inside its own coil.
//
// 3. Ring unwind — no path to the food at all means the snake coiled itself
//    in: its own body ring, with no terrain way through, separates it from
//    the food. It then takes the legal FREE move with the largest reachable
//    free area (bodies and glyphs are walls — no gnawing during unwind:
//    chewing the UI while waiting for its own body to untangle would be
//    cheating), tie-broken by the largest distance from the body centroid —
//    the coil expands its radius every revolution until a path to the food
//    opens up. When the free pocket runs out of moves the snake dies sealed:
//    an honest loss instead of chewing through the UI while waiting.
//
// All searches run on the shared scratch (visited_ 1-bit map + ring queue +
// seed list), sequentially (a unit's steps are processed one at a time), with
// no per-step allocation. Floods from the foods / the bodies / the candidates
// use the same first-discovery trick as the original plain-BFS implementation,
// so no parent map is needed anywhere. State/rendering live in ws_snake.cpp;
// this TU only decides where to step.

namespace {

// Entering a glyph cell costs more than any glyph-free walk could (a pure
// walk visits at most panel-cell-count - 1 = 8191 cells), which makes the
// tier index dominate the step count in the packed cost.
constexpr uint32_t GNAW_COST = 8192;
constexpr uint32_t DIST_INF = 0xFFFFFFFFu;

// Reachable-area bound for the gate and unwind floods (step_safe_ /
// unwind_step_): the floods prove tail reachability / measure the open area
// exactly in tight spaces — where sealing actually happens — but get capped
// in large open regions, whose full-panel sweeps for long stretched snakes
// dominated the AI budget. Scales with the body (64 + 4 per segment, max
// 4096 → effectively panel-size for giant snakes) so the "plenty of room"
// verdict only fires for regions that hold ~4x the snake's own footprint —
// a region barely bigger than the body IS a trap (the growth-20 bench
// sealed 900-segment giants at 2/segment). Small snakes keep exact gating:
// any pocket smaller than ~4x their length stays exact.
constexpr uint32_t AREA_CAP_BASE = 64;
constexpr uint32_t AREA_CAP_PER_SEG = 4;
constexpr uint32_t AREA_CAP_MAX = 4096;
inline uint32_t area_cap_for(int body_len) {
  uint32_t cap = AREA_CAP_BASE + AREA_CAP_PER_SEG * (uint32_t) body_len;
  return cap > AREA_CAP_MAX ? AREA_CAP_MAX : cap;
}

}  // namespace

bool SnakeLayer::glyph_at_(uint16_t idx) const {
  // A cell is terrain (gnawable wall) when the LVGL background snapshot is
  // valid and carries a non-zero word there. Destroyed pixels (gnawed or
  // breakout holes) hold 0 = free; before the first snapshot arrives the
  // whole panel is treated as free terrain (boot-time placeholder behavior).
  return this->panel_ != nullptr && this->panel_->bg_valid() && this->panel_->bg_word(idx) != 0;
}

// Phase 1 of the food choice: the NEAREST food, any price. A plain BFS from
// the head where free cells and glyphs both cost one step — the gnaw cost
// does not influence the target choice at all (pathing to the chosen target
// is phase 2's minimal-breach job). Bodies (own, other snakes, corpses) and
// the panel border are walls — the same reachability as the tier flood, so
// a food found here always has a rankable path there. Stops at the first
// food discovery (BFS level order = step distance; ties break by the fixed
// neighbor expansion order).
//   Found         — target holds the nearest reachable food;
//   NoneReachable — the BFS exhausted the reachable region: no food is
//                   reachable even with unlimited gnaws. The tier flood has
//                   the exact same reachability closure (bodies are walls,
//                   glyphs are passable in both), so seeding it would rank
//                   nothing — the caller skips straight to the unwind;
//   Overflow      — the search ring filled (degenerate; the live wave
//                   frontier would have to exceed 2048 entries, which does
//                   not happen on this panel) — the caller falls back to
//                   seeding all foods (multi-source).
// Clobbers visited_ (the caller re-initializes it for the tier flood anyway).
SnakeLayer::NearestResult SnakeLayer::nearest_food_(uint16_t head, uint16_t &target) {
  if (this->visited_ == nullptr || this->queue_ == nullptr || this->queue_y_ == nullptr)
    return NearestResult::Overflow;
  const int w = this->panel_w_;
  const int total = w * this->panel_h_;
  uint8_t *visited = this->visited_.get();
  uint16_t *queue = this->queue_.get();
  uint8_t *queue_y = this->queue_y_.get();
  const size_t qmask = SNAKE_QUEUE_CAP - 1;

  static const int8_t DX[4] = {1, -1, 0, 0};
  static const int8_t DY[4] = {0, 0, 1, -1};

  std::memset(visited, 0, ((size_t) total + 7) / 8);
  for (const SnakeUnit &u : this->units_) {
    for (uint16_t pos : u.body_)
      set_bit(visited, (int) pos, true);  // bodies are walls here too
  }
  const int sy0 = head / w;
  set_bit(visited, (int) head, true);
  queue[0 & qmask] = head;
  queue_y[0 & qmask] = (uint8_t) sy0;
  size_t qh = 0, qt = 1;
  while (qh != qt) {
    // Division-free decode (parallel y array), same as plan_step_
    uint16_t cur = queue[qh & qmask];
    int cy = queue_y[qh & qmask];
    qh++;
    int cx = cur - cy * w;
    for (int i = 0; i < 4; i++) {
      int nx = cx + DX[i];
      int ny = cy + DY[i];
      if (nx < 0 || nx >= w || ny < 0 || ny >= this->panel_h_)
        continue;
      uint16_t nb = (uint16_t) (ny * w + nx);
      if (test_bit(visited, (int) nb))
        continue;
      set_bit(visited, (int) nb, true);
      if (this->is_food_(nb)) {
        target = nb;
        return NearestResult::Found;  // first discovery = the nearest one
      }
      if (qt - qh >= SNAKE_QUEUE_CAP)
        return NearestResult::Overflow;  // ring full — degenerate, fall back
      queue[qt & qmask] = nb;
      queue_y[qt & qmask] = (uint8_t) ny;
      qt++;
    }
  }
  return NearestResult::NoneReachable;  // no food reachable at all
}

SnakeLayer::Plan SnakeLayer::plan_step_(SnakeUnit &s, uint16_t head, uint16_t &next) {
  if (this->visited_ == nullptr || this->queue_ == nullptr || this->queue_y_ == nullptr ||
      this->seeds_ == nullptr)
    return Plan::None;
  const int w = this->panel_w_;
  const int h = this->panel_h_;
  const int total = w * h;
  uint8_t *visited = this->visited_.get();
  uint16_t *queue = this->queue_.get();
  uint8_t *queue_y = this->queue_y_.get();
  uint16_t *seeds = this->seeds_.get();
  const size_t qmask = SNAKE_QUEUE_CAP - 1;
  // Terrain check hoisted out of the flood: glyph_at_() re-reads panel_/bg
  // validity per cell, here they are loop-invariant
  const bool bg_ok = this->panel_ != nullptr && this->panel_->bg_valid();

  static const int8_t DX[4] = {1, -1, 0, 0};
  static const int8_t DY[4] = {0, 0, 1, -1};

  // Head-neighbor candidates in the fixed neighbor order; any body (own,
  // other live snakes, corpses) and border neighbors are not steps — moving
  // into a body is death, so it is never ranked
  uint16_t cand[4];
  uint32_t cand_dist[4];
  int ncand = 0;
  const int hx = head % w;
  const int hy = head / w;
  for (int i = 0; i < 4; i++) {
    int nx = hx + DX[i];
    int ny = hy + DY[i];
    if (nx < 0 || nx >= w || ny < 0 || ny >= h)
      continue;
    uint16_t nb = (uint16_t) (ny * w + nx);
    if (this->any_body_at_(nb))
      continue;
    cand[ncand] = nb;
    cand_dist[ncand] = DIST_INF;
    ncand++;
  }
  if (ncand == 0)
    return Plan::None;  // sealed by the border and the bodies

  // Candidate cost recording at first discovery (a cell matches at most one
  // candidate — the candidates are distinct head neighbors). Returns true
  // when this call ranked a candidate: the recorded cost is FINAL (first
  // discovery in the earliest tier is the minimal one and nothing rewrites
  // it), so once every candidate is ranked the cascade can stop mid-flood —
  // no deeper tier is needed and no decision can change.
  int unranked = ncand;
  auto record = [&](uint16_t cell, uint32_t dist) {
    for (int c = 0; c < ncand; c++) {
      if (cand[c] == cell && cand_dist[c] == DIST_INF) {
        cand_dist[c] = dist;
        unranked--;
        return true;
      }
    }
    return false;
  };

  // --- Phase 1 (amortized): the target food --------------------------------
  // The nearest-food choice is cached in the unit (target_food_): a fresh
  // BFS probe runs only when the cache is stale — the food is gone, the
  // cache is older than SNAKE_TARGET_REPLAN_STEPS steps, or absent. A cache
  // hit skips the BFS entirely (the probe used to run every step). The tier
  // flood below walks toward the chosen target.
  uint16_t target_food = 0;
  bool have_target = false;
  bool fresh_probe = false;   // the target came from a probe in this step
  bool none_reachable = false;
  if (s.target_food_ != 0xFFFF && this->is_food_(s.target_food_)) {
    target_food = s.target_food_;
    have_target = true;
  }
  if (!have_target || ++s.target_age_ >= SNAKE_TARGET_REPLAN_STEPS) {
    NearestResult r = this->nearest_food_(head, target_food);
    fresh_probe = true;
    if (r == NearestResult::Found) {
      have_target = true;
      s.target_food_ = target_food;
      s.target_age_ = 0;
    } else if (r == NearestResult::NoneReachable) {
      // Proven unreachability: the tier flood has the exact same reachability
      // closure (bodies are walls, glyphs are passable in both), so seeding
      // it would rank nothing — skip it entirely and unwind.
      none_reachable = true;
      have_target = false;
      s.target_food_ = 0xFFFF;
      s.target_age_ = 0;
    } else {  // Overflow — degenerate; fall back to the multi-source seed
      have_target = false;
      s.target_food_ = 0xFFFF;
      s.target_age_ = 0;
    }
  }

  if (none_reachable) {
    // No food is reachable — honest unwind, without burning a tier cascade
    // on regions that are proven unreachable.
    if (this->unwind_step_(s, head, next))
      return Plan::Unwind;
    return Plan::None;
  }

  // --- Phase 2: the tier flood toward the target ---------------------------
  // Cumulative visited map — a cell flooded in an earlier (cheaper) tier is
  // never revisited. Each tier flood runs to exhaustion while some candidate
  // is still unranked (a truncated flood would leave the next tier's glyph
  // frontier incomplete and could miss the minimal breach point) — but the
  // moment the LAST candidate is ranked, the flood and the whole tier loop
  // stop immediately: the recorded costs are final and the remaining
  // frontier would serve tiers that are never reached.
  // One retry: when a CACHED (not freshly probed) target ranks nothing, its
  // path may have been sealed since the cache was made — re-probe once in
  // this step (another food might be reachable; a false unwind would be
  // wrong). A freshly probed target cannot rank nothing (probe Found ⟹
  // rankable), so no retry after a fresh probe.
  for (int attempt = 0; attempt < 2; attempt++) {
    if (attempt == 1) {
      NearestResult r = this->nearest_food_(head, target_food);
      if (r == NearestResult::Found) {
        have_target = true;
        fresh_probe = true;
        s.target_food_ = target_food;
        s.target_age_ = 0;
      } else {
        if (r == NearestResult::NoneReachable) {
          s.target_food_ = 0xFFFF;
          s.target_age_ = 0;
        }
        break;  // nothing more to try — unwind below
      }
    }
    std::memset(visited, 0, ((size_t) total + 7) / 8);
    // Pre-mark every snake body cell (all units — live snakes and corpses)
    // as visited: they are walls in this flood anyway, so the inner loop
    // drops the any_body_at_ test and the visited bit test skips them. The
    // food and the candidates are never body cells (spawn rules + candidate
    // filtering), so nothing reachable is lost.
    for (const SnakeUnit &u : this->units_) {
      for (uint16_t pos : u.body_)
        set_bit(visited, (int) pos, true);
    }
    size_t seeds_n = 0;
    if (have_target) {
      seeds[seeds_n++] = target_food;
      set_bit(visited, (int) target_food, true);
    } else {
      // Overflow fallback: seed ALL foods — the multi-source flood, which
      // prefers free-reachable food globally (the pre-two-phase behavior;
      // strictly not worse)
      for (uint16_t f : this->foods_) {
        if (seeds_n >= SNAKE_SEEDS_CAP)
          break;  // unreachable (≤ 5 foods) — safety net, fails into the unwind
        seeds[seeds_n++] = f;
        set_bit(visited, (int) f, true);
      }
    }
    uint32_t tier_base = 0;  // tier * GNAW_COST for the tier being flooded
    bool overflow = false;
    bool ranked_all = false;
    while (unranked > 0 && !overflow) {
      // Seed the tier flood: the chosen target food at tier 0 (or all foods
      // in the fallback), the glyph frontier collected by the previous tier
      // afterwards. Seeds flood at cost tier_base.
      size_t qh = 0, qt = 0;
      for (size_t i = 0; i < seeds_n && !ranked_all; i++) {
        if (qt - qh >= SNAKE_QUEUE_CAP) {
          overflow = true;
          break;
        }
        ranked_all = record(seeds[i], tier_base) && unranked == 0;
        const int sy = seeds[i] / w;  // once per seed, not per flood cell
        queue[qt & qmask] = seeds[i];
        queue_y[qt & qmask] = (uint8_t) sy;
        qt++;
      }
      seeds_n = 0;  // reused to collect the next tier's glyph seeds
      uint32_t level = 0;
      size_t level_end = qt;
      while (qh != qt && !ranked_all) {
        if (qh == level_end) {
          level++;
          level_end = qt;
        }
        // Division-free decode: y rides along in the parallel queue array,
        // x falls out with one multiply (Xtensa divides are software)
        uint16_t cur = queue[qh & qmask];
        int cy = queue_y[qh & qmask];
        qh++;
        int cx = cur - cy * w;
        for (int i = 0; i < 4; i++) {
          int nx = cx + DX[i];
          int ny = cy + DY[i];
          if (nx < 0 || nx >= w || ny < 0 || ny >= h)
            continue;  // panel border is not generated
          uint16_t nb = (uint16_t) (ny * w + nx);
          if (test_bit(visited, (int) nb))
            continue;  // visited (flooded in this or an earlier tier — includes
                       // the pre-marked snake bodies)
          set_bit(visited, (int) nb, true);
          if (!bg_ok || this->panel_->bg_word(nb) == 0) {
            // Free cell: the flood continues through it (food cells are free
            // too — they are tier-0 seeds, pre-marked visited, never
            // re-discovered here)
            ranked_all = record(nb, tier_base + level + 1) && unranked == 0;
            if (ranked_all)
              break;
            if (qt - qh >= SNAKE_QUEUE_CAP) {
              overflow = true;
              break;
            }
            queue[qt & qmask] = nb;
            queue_y[qt & qmask] = (uint8_t) ny;
            qt++;
          } else {
            // Glyph: the next tier's first gnaw step. Its own walk level is
            // dropped here — the seed-level approximation (see the header);
            // the gnaw count stays exact.
            ranked_all = record(nb, tier_base + GNAW_COST) && unranked == 0;
            if (ranked_all)
              break;
            if (seeds_n >= SNAKE_SEEDS_CAP) {
              overflow = true;
              break;
            }
            seeds[seeds_n++] = nb;
          }
        }
      }
      if (ranked_all)
        break;  // every candidate has its final cost — stop mid-flood
      if (seeds_n == 0)
        break;  // no deeper terrain to cross — unreached candidates stay INF
      tier_base += GNAW_COST;
    }
    if (ranked_all || unranked < ncand)
      break;  // some cost is final — a step can be picked below
    // Nothing ranked at all: retry once (fresh probe) if the target came
    // from the cache; otherwise give up into the unwind.
    if (attempt == 0 && have_target && !fresh_probe)
      continue;
    break;
  }

  // Try the candidates in cost order (ties: fixed neighbor order, matches
  // the original plain BFS); the first one that passes the tail-safety gate
  // wins. Gnaw steps are always on the table: the planner only proposes them
  // along a minimal-breach path toward the food, so the snake chews terrain
  // exactly where the walk to the food is blocked — including pocket food
  // whose entry the tail-safety gate could never approve over free cells
  // alone (a dead-end pocket entry would seal the head after the eat; the
  // gnaw-escape route is what makes it enterable at all). The honest
  // no-gnaw rule lives in the unwind: when NO path exists — the snake
  // coiled into a body ring with no terrain way through — it waits and dies
  // sealed rather than chewing the UI.
  int order[4] = {0, 1, 2, 3};
  for (int a = 0; a < ncand; a++) {
    for (int b = a + 1; b < ncand; b++) {
      if (cand_dist[order[b]] < cand_dist[order[a]]) {
        int t = order[a];
        order[a] = order[b];
        order[b] = t;
      }
    }
  }
  for (int i = 0; i < ncand; i++) {
    if (cand_dist[order[i]] == DIST_INF)
      break;  // the rest are unreachable from the food
    if (this->step_safe_(s, cand[order[i]])) {
      next = cand[order[i]];
      return Plan::Step;
    }
  }

  // No safe path to the food — the snake coiled itself in: unwind
  if (this->unwind_step_(s, head, next))
    return Plan::Unwind;
  return Plan::None;
}

bool SnakeLayer::step_safe_(SnakeUnit &s, uint16_t next) const {
  if (this->visited_ == nullptr || this->queue_ == nullptr || this->queue_y_ == nullptr ||
      s.body_.empty())
    return false;
  const int w = this->panel_w_;
  const int total = w * this->panel_h_;
  uint8_t *visited = this->visited_.get();
  uint16_t *queue = this->queue_.get();
  uint8_t *queue_y = this->queue_y_.get();
  const size_t qmask = SNAKE_QUEUE_CAP - 1;

  static const int8_t DX[4] = {1, -1, 0, 0};
  static const int8_t DY[4] = {0, 0, 1, -1};

  // Body after the move: `next` becomes body; the tail vacates unless this
  // move eats (the growth applies on the following steps) or growth is
  // pending. Glyphs count as passable escape routes — the snake can gnaw
  // its way out of a pocket it walked into (and into the pocket with the
  // food in the first place); any snake body (own or other, live or corpse)
  // and the border are not passable. Other snakes' tails are conservatively
  // assumed to stay — their moves are not predicted.
  const uint16_t tail = s.body_.back();
  const bool eat = this->is_food_(next);
  const bool tail_pops = !eat && s.growth_pending_ == 0;
  auto blocked = [&](uint16_t n) {
    if (n == next)
      return true;  // the new head position
    if (!this->any_body_at_(n))
      return false;
    return !(tail_pops && n == tail);  // the vacated tail cell is free
  };

  // Target: the vacated tail cell, or — when the tail stays this step — any
  // cell adjacent to the tail (the snake can trail it once growth runs out)
  uint16_t target = 0xFFFF;
  bool found_target = false;
  const int tx = tail % w;
  const int ty = tail / w;
  if (tail_pops) {
    target = tail;
    found_target = true;
  } else {
    for (int i = 0; i < 4 && !found_target; i++) {
      int nx = tx + DX[i];
      int ny = ty + DY[i];
      if (nx < 0 || nx >= w || ny < 0 || ny >= this->panel_h_)
        continue;
      uint16_t nb = (uint16_t) (ny * w + nx);
      if (!blocked(nb)) {
        target = nb;
        found_target = true;
      }
    }
  }
  if (!found_target)
    return false;  // the tail is entombed by its own body either way

  // Reachable-area cap (see area_cap_for): the flood proves tail
  // reachability exactly in tight spaces; in a large open region it stops
  // early — this many free cells reachable from the candidate means the move
  // cannot seal the head now, so the exact (potentially panel-wide) tail
  // search is skipped and the move is accepted.
  const uint32_t cap = area_cap_for((int) s.body_.size());
  uint32_t explored = 0;

  // Flood from the new head position over the post-move passable cells.
  // Pre-mark the bodies as visited (the tail too when it stays this step —
  // blocked() would reject it anyway); when it vacates, it stays unmarked
  // and traversable, exactly matching blocked().
  std::memset(visited, 0, ((size_t) total + 7) / 8);
  for (const SnakeUnit &u : this->units_) {
    for (uint16_t pos : u.body_) {
      if (tail_pops && pos == tail)
        continue;  // the vacated tail cell is free this step
      set_bit(visited, (int) pos, true);
    }
  }
  const int sy0 = next / w;
  set_bit(visited, (int) next, true);
  queue[0 & qmask] = next;
  queue_y[0 & qmask] = (uint8_t) sy0;
  size_t qh = 0, qt = 1;
  while (qh != qt) {
    // Division-free decode (parallel y array), same as plan_step_
    uint16_t cur = queue[qh & qmask];
    int cy = queue_y[qh & qmask];
    qh++;
    int cx = cur - cy * w;
    if (cur == target)
      return true;  // the tail region stays reachable
    if (++explored >= cap)
      return true;  // big reachable region — not a trap (see the cap note)
    for (int i = 0; i < 4; i++) {
      int nx = cx + DX[i];
      int ny = cy + DY[i];
      if (nx < 0 || nx >= w || ny < 0 || ny >= this->panel_h_)
        continue;
      uint16_t nb = (uint16_t) (ny * w + nx);
      if (test_bit(visited, (int) nb))
        continue;
      if (blocked(nb))
        continue;
      set_bit(visited, (int) nb, true);
      if (qt - qh >= SNAKE_QUEUE_CAP)
        return false;  // ring full — treat as unsafe (safety net)
      queue[qt & qmask] = nb;
      queue_y[qt & qmask] = (uint8_t) ny;
      qt++;
    }
  }
  return false;  // the move seals the head off from the tail region
}

bool SnakeLayer::unwind_step_(SnakeUnit &s, uint16_t head, uint16_t &next) const {
  if (this->visited_ == nullptr || this->queue_ == nullptr || this->queue_y_ == nullptr)
    return false;
  const int w = this->panel_w_;
  const int total = w * this->panel_h_;
  uint8_t *visited = this->visited_.get();
  uint16_t *queue = this->queue_.get();
  uint8_t *queue_y = this->queue_y_.get();
  const size_t qmask = SNAKE_QUEUE_CAP - 1;
  const bool bg_ok = this->panel_ != nullptr && this->panel_->bg_valid();

  static const int8_t DX[4] = {1, -1, 0, 0};
  static const int8_t DY[4] = {0, 0, 1, -1};

  // Legal head neighbors in the fixed order — FREE cells only. During
  // unwind the snake never gnaws: its own body (not the terrain) is what
  // blocks the way, and chewing the UI while waiting would be cheating. When
  // the free pocket runs out of moves the caller dies — an honest loss.
  uint16_t cand[4];
  int ncand = 0;
  const int hx = head % w;
  const int hy = head / w;
  for (int i = 0; i < 4; i++) {
    int nx = hx + DX[i];
    int ny = hy + DY[i];
    if (nx < 0 || nx >= w || ny < 0 || ny >= this->panel_h_)
      continue;
    uint16_t nb = (uint16_t) (ny * w + nx);
    if (this->any_body_at_(nb) || this->glyph_at_(nb))
      continue;
    cand[ncand++] = nb;
  }
  if (ncand == 0)
    return false;  // sealed — the caller dies

  // 1) Reachable free area per candidate (the coil-escape heuristic: head
  //    for the largest open space). Occupancy after the move; bodies AND
  //    glyphs are walls — the area measures how badly the candidate is
  //    enclosed, which is the only thing that can kill during unwind.
  const uint16_t tail = s.body_.back();
  const int bcx = (int) s.body_.size();  // centroid divisor (cell count)
  uint64_t sx = 0, sy = 0;
  for (uint16_t pos : s.body_) {
    sx += pos % w;
    sy += pos / w;
  }
  const int centroid_x = (int) (sx / bcx);
  const int centroid_y = (int) (sy / bcx);

  // Area cap (see area_cap_for): beyond it all candidates count as "plenty
  // of room" and the pick falls to the centroid drift — in a big open pocket
  // the exact areas are equal anyway (the whole pocket), so this only skips
  // the full-pocket flood work.
  const uint32_t cap = area_cap_for((int) s.body_.size());

  uint32_t cand_area[4] = {0, 0, 0, 0};
  for (int c = 0; c < ncand; c++) {
    const bool tail_pops =
        !this->is_food_(cand[c]) && s.growth_pending_ == 0;
    auto blocked = [&](uint16_t n) {
      if (n == cand[c] || (bg_ok && this->panel_->bg_word(n) != 0))
        return true;  // the candidate itself and the terrain are walls
      if (!this->any_body_at_(n))
        return false;
      return !(tail_pops && n == tail);
    };
    std::memset(visited, 0, ((size_t) total + 7) / 8);
    const int sy0 = cand[c] / w;
    set_bit(visited, (int) cand[c], true);
    queue[0 & qmask] = cand[c];
    queue_y[0 & qmask] = (uint8_t) sy0;
    size_t qh = 0, qt = 1;
    uint32_t area = 0;
    while (qh != qt) {
      // Division-free decode (parallel y array), same as plan_step_
      uint16_t cur = queue[qh & qmask];
      int cy = queue_y[qh & qmask];
      qh++;
      area++;
      if (area >= cap)
        break;  // plenty of room — stop counting (see the cap note)
      int cx = cur - cy * w;
      for (int i = 0; i < 4; i++) {
        int nx = cx + DX[i];
        int ny = cy + DY[i];
        if (nx < 0 || nx >= w || ny < 0 || ny >= this->panel_h_)
          continue;
        uint16_t nb = (uint16_t) (ny * w + nx);
        if (test_bit(visited, (int) nb))
          continue;
        if (blocked(nb))
          continue;
        set_bit(visited, (int) nb, true);
        if (qt - qh >= SNAKE_QUEUE_CAP)
          break;  // ring full — the count is truncated (still comparable)
        queue[qt & qmask] = nb;
        queue_y[qt & qmask] = (uint8_t) ny;
        qt++;
      }
    }
    cand_area[c] = area;
  }

  // 2) Distance from the body centroid per candidate (tie-break): the
  //    outward drift that expands the coil radius every revolution
  uint32_t cand_out[4];
  for (int c = 0; c < ncand; c++) {
    int dx = (int) (cand[c] % w) - centroid_x;
    int dy = (int) (cand[c] / w) - centroid_y;
    cand_out[c] = (uint32_t) (dx * dx + dy * dy);
  }

  // 3) Pick: max area, tie max outward distance, tie fixed neighbor order
  int best = 0;
  for (int c = 1; c < ncand; c++) {
    if (cand_area[c] > cand_area[best] ||
        (cand_area[c] == cand_area[best] && cand_out[c] > cand_out[best])) {
      best = c;
    }
  }
  next = cand[best];
  return true;
}

}  // namespace esphome::weather_station

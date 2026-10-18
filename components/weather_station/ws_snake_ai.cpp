#include "ws_snake.h"
#include "ws_destruction.h"
#include <cmath>
#include <cstring>

namespace esphome::weather_station {

// --- SnakeLayer AI: steering / pathfinding ---------------------------------
//
// The fhlcd snake "smart" AI level: greedy BFS to the food, gnaw mode (0-1
// BFS through glyphs) when no free path exists, plus a flood-fill /
// follow-tail survival fallback for self-sealing body loops. State
// (body/food/obstacle map) and rendering live in ws_snake.cpp; this TU only
// decides where to step and where to batter.

// Port of the fhlcd snake "smart" AI level, minus the tail-reachability
// safety check: the gnaw mode made it unnecessary — the snake eats its way
// out of any glyph pocket it locks itself into, so a greedy BFS step toward
// the food is never fatal by itself. Follow the BFS path to the food over
// free cells; when no free path exists, gnaw through the glyphs (below).
//
// When no free path toward the food exists (a glyph wall or a sealed pocket
// between the snake and the food), the snake switches to the gnaw mode: it
// tunnels toward the food with a 0-1 BFS (gnaw_next_) that minimizes
// the number of glyph pixels eaten — glyphs that can be walked around are
// not touched, the tunnel only goes where the food is otherwise unreachable.
// The snake stands still, a running glow wave passes from the tail to the
// head each strike cycle, and the head rams the wall when the wave arrives,
// destroying 1 px (the breakout destruction machinery: hole in bg_, heal
// record, panel pixel off). The gnaw walk is "fearless" by construction:
// glyph pockets are not deadly — whatever the snake locks itself into, it
// can eat its way out.
void SnakeLayer::steer_() {
  const int w = this->panel_w_;
  uint16_t head = this->body_[0];
  int hx = head % w;
  int hy = head / w;

  uint16_t next;
  if (this->food_ != SNAKE_NO_FOOD &&
      this->bfs_next_(head, this->food_, next)) {
    // A free (walkable right now) path exists — the food is reachable
    // without gnawing
    int dx = (int) (next % w) - hx;
    int dy = (int) (next / w) - hy;
    if (this->can_move_(dx, dy)) {
      this->dir_x_ = (int8_t) dx;
      this->dir_y_ = (int8_t) dy;
      this->gnaw_ = false;
      this->follow_tail_steps_ = 0;
      return;
    }
    // The move is not legal (reverse into the neck / blocked cell): fall
    // through to the gnaw mode / survival steering
  }

  // From here on there is NO free path to the food: walled in by glyphs (a
  // sealed pocket) or by the snake's own body. Glyph walls are gnawed
  // through (below, the body is transparent to that search — a body block
  // is temporary, it moves away within steps); body rings are untangled by
  // the survival steering (follow-tail: the head walks to its own tail,
  // stretching the loops apart until the path to the food reopens).

  // Gnaw navigation: 0-1 BFS toward the food — free cells cost 0, glyph
  // pixels cost 1, so the tunnel minimizes the number of eaten pixels and
  // only goes where the food is otherwise unreachable. The body and the
  // border are still walls. The path either starts with a free step (walk
  // it — fearless) or a glyph step (batter it).
  if (this->food_ != SNAKE_NO_FOOD &&
      this->gnaw_next_(head, this->food_, next)) {
    int nx = (int) (next % w);
    int ny = (int) (next / w);
    int dx = nx - hx;
    int dy = ny - hy;
    bool glyph_step = this->panel_->bg_valid() && this->panel_->bg_word(next) != 0;
    if (glyph_step) {
      // Battering ram: stand still, pulse the head into the wall, destroy
      // 1 px per strike. After a strike the cell becomes bg_ == 0, the next
      // BFS goes through and the step is free.
      if (!this->gnaw_) {
        // Fresh entry into the ram: arm the strike timer, so the first
        // strike lands a full interval later (and after a re-entry the
        // stale last-strike timestamp cannot grant a free instant strike)
        this->gnaw_last_ms_ = millis();
      }
      this->gnaw_ = true;
      this->gnaw_target_ = next;
      uint32_t now = millis();
      if (now - this->gnaw_last_ms_ >= SNAKE_GNAW_INTERVAL_MS) {
        this->gnaw_last_ms_ = now;
        this->destruct_->destroy_area(nx, ny, nx, ny);
      }
      return;
    }
    if (this->can_move_(dx, dy)) {
      // Fearless walk through the emerging tunnel — glyph pockets cannot
      // trap the snake: it eats its way out
      this->dir_x_ = (int8_t) dx;
      this->dir_y_ = (int8_t) dy;
      this->gnaw_ = false;
      this->follow_tail_steps_ = 0;
      return;
    }
    this->gnaw_ = false;
    this->survival_steer_();
    return;
  }

  // No gnaw path at all (rare with the transparent body: no food, or the
  // ring queue overflowed): the survival steering untangles the loops —
  // the head walks to its own tail, stretching the rings apart until a
  // path to the food reopens.
  this->gnaw_ = false;
  this->survival_steer_();
}

// Port of canMove: no reversing into the neck (a 1-length snake may reverse),
// no leaving the panel, no moving into a blocked cell.
bool SnakeLayer::can_move_(int dx, int dy) const {
  if (this->body_.size() > 1 && dx == -this->dir_x_ && dy == -this->dir_y_)
    return false;
  const int w = this->panel_w_;
  uint16_t head = this->body_[0];
  int nx = (int) (head % w) + dx;
  int ny = (int) (head / w) + dy;
  return !this->cell_blocked_(nx, ny);
}

// Port of bfs (reversed): BFS runs FROM the food and the first cell that
// discovers the head is a head-neighbor on a shortest path — returned as the
// first step of the path. No parent array needed. The head is occupied, so
// it is passed as the exempt cell (the Go original exempted the target; the
// direction of traversal is an implementation detail of the same shortest
// path search). The neighbor expansion order is rotated by bfs_rot_,
// rolled once per food spawn: constant for the food's lifetime, so the
// recomputed path keeps the same L-shape and the snake approaches one
// straight angle (the Go original's fixed order does the same), while
// different foods resolve equal-length routes (e.g. the two rows of a glyph
// "С" mouth) differently.
bool SnakeLayer::bfs_next_(uint16_t start, uint16_t target, uint16_t &next) {
  if (start == target)
    return false;
  if (this->visited_ == nullptr || this->queue_ == nullptr)
    return false;
  const int w = this->panel_w_;
  const int total = w * this->panel_h_;
  uint8_t *visited = this->visited_.get();
  uint16_t *queue = this->queue_.get();
  std::memset(visited, 0, ((size_t) total + 7) / 8);

  static const int8_t DX[4] = {1, -1, 0, 0};
  static const int8_t DY[4] = {0, 0, 1, -1};
  int8_t dx[4], dy[4];
  const int rot = this->bfs_rot_;
  for (int i = 0; i < 4; i++) {
    dx[i] = DX[(i + rot) & 3];
    dy[i] = DY[(i + rot) & 3];
  }

  // Ring queue: live waves only, overflow = no path (the caller falls
  // through to gnaw / survival steering)
  size_t qh = 0, qt = 0;
  set_bit(visited, (int) target, true);
  queue[qt & (SNAKE_QUEUE_CAP - 1)] = target;
  qt++;
  while (qh != qt) {
    uint16_t cur = queue[qh & (SNAKE_QUEUE_CAP - 1)];
    qh++;
    int cx = cur % w;
    int cy = cur / w;
    for (int i = 0; i < 4; i++) {
      int nx = cx + dx[i];
      int ny = cy + dy[i];
      if (nx < 0 || nx >= w || ny < 0 || ny >= this->panel_h_)
        continue;
      uint16_t nb = (uint16_t) (ny * w + nx);
      if (nb == start) {
        // `cur` is adjacent to the head and on a shortest path — it IS the
        // first step (steer computes the direction from start to `next`)
        next = cur;
        return true;
      }
      if (test_bit(visited, (int) nb))
        continue;
      if (!this->cell_free_(nb, start))
        continue;
      set_bit(visited, (int) nb, true);
      if (qt - qh >= SNAKE_QUEUE_CAP)
        return false;  // ring full — treat as unreachable
      queue[qt & (SNAKE_QUEUE_CAP - 1)] = nb;
      qt++;
    }
  }
  return false;
}

// 0-1 BFS from the food for the gnaw mode: free cells cost 0, glyph pixels
// cost 1 (body and border are walls, the head cell is exempt — the snake
// stands there). The minimized metric is the pair (glyphs, length), compared
// LEXICOGRAPHICALLY: dist[] holds the minimal glyph count on a path from the
// food, dist_len[] the minimal path length among paths with that glyph
// count. Both keys are needed: the glyph count alone is not a gradient (when
// a wall seals the food off, EVERY cell outside it costs the same one
// crossing), and the length must be EXACT — a single-pass 0-1 BFS push-front
// deque yields a correct glyph count but a stack-order (LIFO) length whose
// inconsistent values gave the snake no monotonic descent, so it oscillated
// along the wall instead of walking to the ram spot. Hence two passes:
//   1. classic 0-1 BFS -> dist[] (the correct minimum glyph count);
//   2. plain FIFO BFS over the "compatible" edges only — u -> v where
//      dist[v] == dist[u] + enter_cost(v), i.e. the edges that can appear on
//      a minimal-gnawing path (the glyph count is monotonically
//      non-decreasing along them, so the subgraph is acyclic) -> the exact
//      shortest length within that subgraph.
// The first path step is the head-neighbor with the minimal pair (rotation-
// ordered like bfs_next_): the tunnel eats only the glyphs it must and
// the walk toward the food is deterministic.
bool SnakeLayer::gnaw_next_(uint16_t head, uint16_t food, uint16_t &next) {
  if (this->visited_ == nullptr || this->queue_ == nullptr ||
      this->dist_ == nullptr || this->dist_len_ == nullptr)
    return false;
  const int w = this->panel_w_;
  const int total = w * this->panel_h_;
  uint16_t *queue = this->queue_.get();
  uint8_t *dist = this->dist_.get();
  uint16_t *dlen = this->dist_len_.get();
  std::memset(dist, 0xFF, total);      // 0xFF = unreached
  std::memset(dlen, 0xFF, total * 2);  // 0xFFFF = unreached

  // Step cost of entering a cell: 1 for a live glyph pixel, 0 otherwise.
  // The snake's own body is TRANSPARENT to this search (cost 0): it is a
  // temporary wall — it moves every step — and treating it as a hard wall
  // made a body bend blocking the corridor to the glyph wall look like
  // "food unreachable by gnawing", dropping the snake into an endless
  // follow-tail loop far away from the food. With a transparent body the
  // search always finds the wall to batter; the first path step is never a
  // body cell (filtered below — it is not a legal move), and by the time the
  // head walks there the body has vacated the cells (the search reruns
  // every step). The head cell itself is free too (it is the destination of
  // the reverse search).
  auto enter_cost = [this](uint16_t idx) -> uint8_t {
    return (this->panel_->bg_valid() && this->panel_->bg_word(idx) != 0) ? 1 : 0;
  };

  // ---- Pass 1: classic 0-1 BFS, minimal glyph count only. The body is
  // transparent (see enter_cost); the head cell is the destination of the
  // reverse search. Ring queue with both ends: push-front for 0-cost cells,
  // push-back for 1-cost cells (the standard 0-1 BFS deque, emulated on the
  // ring buffer).
  size_t qh = 0, qt = 0;
  dist[food] = 0;
  queue[qt & (SNAKE_QUEUE_CAP - 1)] = food;
  qt++;
  while (qh != qt) {
    uint16_t cur = queue[qh & (SNAKE_QUEUE_CAP - 1)];
    qh++;
    // Early exit: the popped glyph count is monotonically non-decreasing in
    // the 0-1 deque, so once the wave reaches the head's level its minimum
    // is final — sweeping the rest of the (glyph-dense) panel would only
    // bloat the queue and overflow it into a silent "no path"
    if (dist[head] != 0xFF && dist[cur] >= dist[head])
      break;
    int cx = cur % w;
    int cy = cur / w;
    for (int i = 0; i < 4; i++) {
      static const int8_t DX[4] = {1, -1, 0, 0};
      static const int8_t DY[4] = {0, 0, 1, -1};
      int nx = cx + DX[i];
      int ny = cy + DY[i];
      if (nx < 0 || nx >= w || ny < 0 || ny >= this->panel_h_)
        continue;
      uint16_t nb = (uint16_t) (ny * w + nx);
      // Guard against uint8 wraparound on paths crossing > 254 glyphs
      if (dist[cur] >= 0xFE)
        continue;
      uint8_t cost = enter_cost(nb);
      uint8_t nd = (uint8_t) (dist[cur] + cost);
      if (dist[nb] <= nd)
        continue;
      dist[nb] = nd;
      if (qt - qh >= SNAKE_QUEUE_CAP)
        return false;  // ring full — treat as unreachable
      if (cost == 0) {
        qh = (qh - 1) & (SNAKE_QUEUE_CAP - 1);
        queue[qh] = nb;  // push-front
      } else {
        queue[qt & (SNAKE_QUEUE_CAP - 1)] = nb;  // push-back
        qt++;
      }
    }
  }

  // ---- Pass 2: exact minimal path length among minimal-gnawing paths.
  // Plain FIFO BFS over the compatible edges only (dist[v] == dist[u] +
  // enter_cost(v)): dist[] is monotonically non-decreasing along them, so
  // the subgraph is acyclic and the first (FIFO) reach is the shortest.
  // The body is transparent (see enter_cost). Visited prevents re-inserts;
  // the head is not expanded from (it is the search destination, and paths
  // THROUGH it must not feed the length map).
  //
  // Exit condition: NOT "head reached" — and not even "every head-neighbor
  // has a length": the FIRST-STEP selection needs the dlen of the GLYPH
  // neighbors of the head (the ram targets), and those get their length
  // THROUGH the head (the compatible edge into them comes from the head
  // cell), i.e. only AFTER the head itself has been dequeued and expanded.
  // Free head-neighbors receive their dlen earlier on the wave and can trip
  // an "all neighbors done" exit before the head is expanded — leaving the
  // glyph target with dlen == 0xFFFF, the selection skips it, and the snake
  // circles the pocket forever without ever biting. So the wave is gated on
  // the GLYPH neighbors only: it runs until every in-panel glyph neighbor of
  // the head carries its length (or the queue empties — an unreachable one
  // never gets it, the full sweep is the price of that rare case).
  uint8_t *visited = this->visited_.get();
  std::memset(visited, 0, ((size_t) total + 7) / 8);
  int hx2 = head % w;
  int hy2 = head / w;
  auto is_head_neighbor = [&](uint16_t idx) -> bool {
    int ax = idx % w, ay = idx / w;
    return std::abs(ax - hx2) + std::abs(ay - hy2) == 1;
  };
  // Count the glyph head-neighbors (the ram targets) whose dlen is pending
  int head_nb_pending = 0;
  for (int i = 0; i < 4; i++) {
    static const int8_t NDX[4] = {1, -1, 0, 0};
    static const int8_t NDY[4] = {0, 0, 1, -1};
    int nx = hx2 + NDX[i];
    int ny = hy2 + NDY[i];
    if (nx < 0 || nx >= w || ny < 0 || ny >= this->panel_h_)
      continue;
    uint16_t nb = (uint16_t) (ny * w + nx);
    if (enter_cost(nb) != 0)
      head_nb_pending++;
  }
  qh = 0;
  qt = 0;
  dlen[food] = 0;
  set_bit(visited, (int) food, true);
  queue[qt & (SNAKE_QUEUE_CAP - 1)] = food;
  qt++;
  while (qh != qt) {
    if (head_nb_pending == 0)
      break;  // every glyph head-neighbor carries its length — the ram targets are selectable
    uint16_t cur = queue[qh & (SNAKE_QUEUE_CAP - 1)];
    qh++;
    int cx = cur % w;
    int cy = cur / w;
    for (int i = 0; i < 4; i++) {
      static const int8_t DX[4] = {1, -1, 0, 0};
      static const int8_t DY[4] = {0, 0, 1, -1};
      int nx = cx + DX[i];
      int ny = cy + DY[i];
      if (nx < 0 || nx >= w || ny < 0 || ny >= this->panel_h_)
        continue;
      uint16_t nb = (uint16_t) (ny * w + nx);
      if (dist[nb] == 0xFF || dist[nb] != (uint8_t) (dist[cur] + enter_cost(nb)))
        continue;  // unreachable or not on a minimal-gnawing path
      if (test_bit(visited, (int) nb))
        continue;
      set_bit(visited, (int) nb, true);
      dlen[nb] = (uint16_t) (dlen[cur] + 1);
      if (is_head_neighbor(nb) && enter_cost(nb) != 0)
        head_nb_pending--;
      if (qt - qh >= SNAKE_QUEUE_CAP)
        return false;  // ring full — treat as unreachable
      queue[qt & (SNAKE_QUEUE_CAP - 1)] = nb;
      qt++;
    }
  }

  // First path step: the head-neighbor with the minimal (glyphs, length)
  // pair (rotation-ordered like bfs_next_; unreached neighbors,
  // reverse steps and body cells are skipped — the body is transparent to
  // the search but not to the movement; a body neighbor on the path means
  // "walk around, the body will have moved by the time you get there")
  static const int8_t DX[4] = {1, -1, 0, 0};
  static const int8_t DY[4] = {0, 0, 1, -1};
  int8_t dx[4], dy[4];
  const int rot = this->bfs_rot_;
  for (int i = 0; i < 4; i++) {
    dx[i] = DX[(i + rot) & 3];
    dy[i] = DY[(i + rot) & 3];
  }
  int hx = head % w;
  int hy = head / w;
  uint8_t best_g = 0xFF;
  uint16_t best_l = 0xFFFF;
  bool found = false;
  for (int i = 0; i < 4; i++) {
    int nx = hx + dx[i];
    int ny = hy + dy[i];
    if (nx < 0 || nx >= w || ny < 0 || ny >= this->panel_h_)
      continue;
    uint16_t nb = (uint16_t) (ny * w + nx);
    if (dist[nb] == 0xFF)
      continue;
    // Lexicographic comparison: fewer glyphs first, then shorter path
    if (dist[nb] > best_g || (dist[nb] == best_g && dlen[nb] >= best_l))
      continue;
    if (this->occ_ != nullptr && test_bit(this->occ_.get(), (int) nb))
      continue;  // own body — not a legal first step
    // Only the no-reverse rule applies here: the border is already cut off
    // by the bounds check, and a glyph step is LEGAL in gnaw mode — it is
    // the ram target
    bool reverse = this->body_.size() > 1 && (nx - hx) == -this->dir_x_ &&
                   (ny - hy) == -this->dir_y_;
    if (reverse)
      continue;
    best_g = dist[nb];
    best_l = dlen[nb];
    next = nb;
    found = true;
  }
  return found;
}

// Port of floodFillWithTail: count free cells reachable from (sx, sy). The
// snake tail is exempt (it will have moved by the time the head could get
// anywhere). survivalSteer calls this up to 4 times per step.
int SnakeLayer::flood_fill_(int sx, int sy) {
  if (this->visited_ == nullptr || this->queue_ == nullptr)
    return 0;
  const int w = this->panel_w_;
  const int h = this->panel_h_;
  if (sx < 0 || sx >= w || sy < 0 || sy >= h)
    return 0;
  const int total = w * h;
  uint8_t *visited = this->visited_.get();
  uint16_t *queue = this->queue_.get();
  std::memset(visited, 0, ((size_t) total + 7) / 8);

  uint16_t tail = this->body_.empty() ? SNAKE_NO_FOOD : this->body_.back();
  // Ring queue: live waves only; on overflow stop enqueuing — the count
  // comes out lower (conservative for steering)
  size_t qh = 0, qt = 0;
  uint16_t start = (uint16_t) (sy * w + sx);
  set_bit(visited, (int) start, true);
  queue[qt & (SNAKE_QUEUE_CAP - 1)] = start;
  qt++;
  int count = 0;
  while (qh != qt) {
    uint16_t cur = queue[qh & (SNAKE_QUEUE_CAP - 1)];
    qh++;
    count++;
    int cx = cur % w;
    int cy = cur / w;
    for (int i = 0; i < 4; i++) {
      static const int8_t DX[4] = {1, -1, 0, 0};
      static const int8_t DY[4] = {0, 0, 1, -1};
      int nx = cx + DX[i];
      int ny = cy + DY[i];
      if (nx < 0 || nx >= w || ny < 0 || ny >= h)
        continue;
      uint16_t nb = (uint16_t) (ny * w + nx);
      if (test_bit(visited, (int) nb))
        continue;
      if (!this->cell_free_(nb, tail))
        continue;
      set_bit(visited, (int) nb, true);
      if (qt - qh >= SNAKE_QUEUE_CAP)
        break;  // ring full — stop enqueuing this wave, count stays conservative
      queue[qt & (SNAKE_QUEUE_CAP - 1)] = nb;
      qt++;
    }
  }
  return count;
}

// Survival steering, in order:
// 1. Follow-tail (budgeted): BFS from the head to the tail over free cells
//    (the tail cell is the destination, exempt from the blocked check — it
//    vacates as the head approaches). Walking toward the tail stretches the
//    body into a line: any loop the snake tied itself into (with or without
//    the food sealed inside) unwinds as the head chases the tail around it,
//    and the sealed-off region rejoins the free space. BUDGETED: at most
//    2 * body_len + 10 consecutive steps — past that the loop is not
//    unwinding (the head just walks its own trail) and the flood-fill
//    fallback takes over, which moves the body off the blocking
//    configuration instead of translating it forever.
// 2. Flood-fill fallback (port of survivalSteer): no free path to the tail
//    (e.g. the tail is sealed inside a glyph pocket the head cannot enter
//    without gnawing) or the follow-tail budget is used up: of the movable
//    directions pick the one with the largest reachable free space; ties
//    break toward the food.
// 3. Nothing movable: keep the current direction — the step will die and
//    reset.
void SnakeLayer::survival_steer_() {
  const int w = this->panel_w_;
  uint16_t head = this->body_[0];
  int hx = head % w;
  int hy = head / w;

  uint16_t tail = this->body_.back();
  if (tail != head &&
      this->follow_tail_steps_ < 2 * (int) this->body_.size() + 10) {
    uint16_t next;
    if (this->bfs_next_(head, tail, next)) {
      int dx = (int) (next % w) - hx;
      int dy = (int) (next / w) - hy;
      if (this->can_move_(dx, dy)) {
        this->dir_x_ = (int8_t) dx;
        this->dir_y_ = (int8_t) dy;
        this->follow_tail_steps_++;
        return;
      }
    }
  }

  static const int8_t DIRS[4][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}};
  int best_dx = this->dir_x_;
  int best_dy = this->dir_y_;
  int best_space = -1;
  int best_dist = 0x7FFFFFFF;
  for (int i = 0; i < 4; i++) {
    int dx = DIRS[i][0];
    int dy = DIRS[i][1];
    if (!this->can_move_(dx, dy))
      continue;
    int nx = hx + dx;
    int ny = hy + dy;
    int space = this->flood_fill_(nx, ny);
    int dist = 0;
    if (this->food_ != SNAKE_NO_FOOD) {
      int fx = this->food_ % w;
      int fy = this->food_ / w;
      dist = std::abs(nx - fx) + std::abs(ny - fy);
    }
    if (space > best_space || (space == best_space && dist < best_dist)) {
      best_space = space;
      best_dist = dist;
      best_dx = dx;
      best_dy = dy;
    }
  }
  this->dir_x_ = (int8_t) best_dx;
  this->dir_y_ = (int8_t) best_dy;
}

}  // namespace esphome::weather_station

#include "ws_snake.h"
#include <cstring>

namespace esphome::weather_station {

// --- SnakeLayer AI: the BFS search ------------------------------------------
//
// Plain classic BFS from the food (4-neighborhood): the snake's own body is
// the only obstacle (the tail included), the panel border is not generated.
// No distance map and no parents: the search runs over a 1-bit visited map
// (1 KB at 128x64) and records the BFS level of the first discovery of each
// head-neighbor candidate — a cell's first discovery level IS its shortest
// step count from the food, so the minimal recorded level picks the same
// step a dist-map flood would, including the fixed-order tie-break. Returns
// false when no head-neighbor is reached — the head is sealed by its own
// body and the border (the step dies).
//
// The ring queue holds only the live wave layers; overflow fails the search
// into "no step" (a safety net — not reachable in practice). No glyph costs,
// no transparent body, no early-exit tuning beyond stopping once every
// candidate is ranked: the snake is a placeholder, UI glyphs are ignored
// entirely. State/rendering live in ws_snake.cpp; this TU only decides
// where to step.
bool SnakeLayer::bfs_step_(uint16_t head, uint16_t food, uint16_t &next) {
  if (this->visited_ == nullptr || this->queue_ == nullptr)
    return false;
  const int w = this->panel_w_;
  const int total = w * this->panel_h_;
  uint8_t *visited = this->visited_.get();
  uint16_t *queue = this->queue_.get();
  std::memset(visited, 0, ((size_t) total + 7) / 8);

  static const int8_t DX[4] = {1, -1, 0, 0};
  static const int8_t DY[4] = {0, 0, 1, -1};

  // Head-neighbor candidates in the fixed neighbor order; body and border
  // neighbors are not steps
  uint16_t cand[4];
  uint16_t cand_level[4];
  int ncand = 0;
  const int hx = head % w;
  const int hy = head / w;
  for (int i = 0; i < 4; i++) {
    int nx = hx + DX[i];
    int ny = hy + DY[i];
    if (nx < 0 || nx >= w || ny < 0 || ny >= this->panel_h_)
      continue;
    uint16_t nb = (uint16_t) (ny * w + nx);
    if (this->body_at_(nb))
      continue;
    cand[ncand] = nb;
    cand_level[ncand] = 0xFFFF;  // unreached
    ncand++;
  }
  if (ncand == 0)
    return false;  // sealed by the border and the own body

  // The food can be a head-neighbor itself: level 0, never "discovered" by
  // the flood (it is the seed)
  int recorded = 0;
  for (int c = 0; c < ncand; c++) {
    if (cand[c] == food) {
      cand_level[c] = 0;
      recorded++;
    }
  }

  // Plain BFS from the food: each cell is pushed at most once. The first
  // discovery level of each candidate is its shortest step count from the
  // food; the flood stops as soon as every candidate is ranked.
  size_t qh = 0, qt = 0;
  set_bit(visited, (int) food, true);
  queue[qt & (SNAKE_QUEUE_CAP - 1)] = food;
  qt++;
  uint16_t level = 0;     // BFS level of the cell being expanded
  size_t level_end = qt;  // queue index up to which `level` extends
  while (qh != qt && recorded < ncand) {
    if (qh == level_end) {
      level++;
      level_end = qt;
    }
    uint16_t cur = queue[qh & (SNAKE_QUEUE_CAP - 1)];
    qh++;
    int cx = cur % w;
    int cy = cur / w;
    for (int i = 0; i < 4 && recorded < ncand; i++) {
      int nx = cx + DX[i];
      int ny = cy + DY[i];
      if (nx < 0 || nx >= w || ny < 0 || ny >= this->panel_h_)
        continue;  // panel border is not generated
      uint16_t nb = (uint16_t) (ny * w + nx);
      if (test_bit(visited, (int) nb))
        continue;  // visited
      if (this->body_at_(nb))
        continue;  // the snake's own body is a wall
      set_bit(visited, (int) nb, true);
      for (int c = 0; c < ncand; c++) {
        if (cand[c] == nb && cand_level[c] == 0xFFFF) {
          cand_level[c] = (uint16_t) (level + 1);
          recorded++;
        }
      }
      if (qt - qh >= SNAKE_QUEUE_CAP)
        return false;  // ring full — treat as no step (safety net)
      queue[qt & (SNAKE_QUEUE_CAP - 1)] = nb;
      qt++;
    }
  }

  // First step: the candidate with the minimal level (the earliest in the
  // fixed neighbor order wins ties, deterministic)
  uint16_t best = 0xFFFF;
  bool found = false;
  for (int c = 0; c < ncand; c++) {
    if (cand_level[c] == 0xFFFF)
      continue;  // not reached (sealed region)
    if (!found || cand_level[c] < best) {
      best = cand_level[c];
      next = cand[c];
      found = true;
    }
  }
  return found;
}

}  // namespace esphome::weather_station

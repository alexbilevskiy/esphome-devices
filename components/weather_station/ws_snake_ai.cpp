#include "ws_snake.h"
#include <cstring>

namespace esphome::weather_station {

// --- SnakeLayer AI: the BFS search ------------------------------------------
//
// Plain classic BFS from the food (4-neighborhood): the snake's own body is
// the only obstacle (the tail included), the panel border is not generated.
// dist[v] = the shortest step count from the food to v; the first step is
// the head-neighbor with the minimal dist (ties: first in the fixed neighbor
// order, deterministic). Returns false when no head-neighbor is reached —
// the head is sealed by its own body and the border (the step dies).
//
// No glyph costs, no transparent body, no early-exit tuning: the snake is a
// placeholder, UI glyphs are ignored entirely. State/rendering live in
// ws_snake.cpp; this TU only decides where to step.
bool SnakeLayer::bfs_step_(uint16_t head, uint16_t food, uint16_t &next) {
  if (this->dist_ == nullptr || this->queue_ == nullptr)
    return false;
  const int w = this->panel_w_;
  const int total = w * this->panel_h_;
  uint16_t *queue = this->queue_.get();
  uint16_t *dist = this->dist_.get();
  std::memset(dist, 0xFF, total * sizeof(uint16_t));  // 0xFFFF = unreached

  static const int8_t DX[4] = {1, -1, 0, 0};
  static const int8_t DY[4] = {0, 0, 1, -1};

  // Plain BFS from the food: each cell is pushed at most once
  size_t qh = 0, qt = 0;
  dist[food] = 0;
  queue[qt++] = food;
  while (qh != qt) {
    uint16_t cur = queue[qh++];
    int cx = cur % w;
    int cy = cur / w;
    for (int i = 0; i < 4; i++) {
      int nx = cx + DX[i];
      int ny = cy + DY[i];
      if (nx < 0 || nx >= w || ny < 0 || ny >= this->panel_h_)
        continue;  // panel border is not generated
      uint16_t nb = (uint16_t) (ny * w + nx);
      if (dist[nb] != 0xFFFF)
        continue;  // visited
      if (this->body_at_(nb))
        continue;  // the snake's own body is a wall
      dist[nb] = (uint16_t) (dist[cur] + 1);
      if (qt >= SNAKE_QUEUE_CAP)
        return false;  // ring full — treat as no step (safety net)
      queue[qt++] = nb;
    }
  }

  // First step: the head-neighbor with the minimal dist (the earliest in the
  // fixed neighbor order wins ties, deterministic)
  int hx = head % w;
  int hy = head / w;
  uint16_t best = 0xFFFF;
  bool found = false;
  for (int i = 0; i < 4; i++) {
    int nx = hx + DX[i];
    int ny = hy + DY[i];
    if (nx < 0 || nx >= w || ny < 0 || ny >= this->panel_h_)
      continue;
    uint16_t nb = (uint16_t) (ny * w + nx);
    if (dist[nb] == 0xFFFF)
      continue;  // not reached (own body or sealed region)
    if (!found || dist[nb] < best) {
      best = dist[nb];
      next = nb;
      found = true;
    }
  }
  return found;
}

}  // namespace esphome::weather_station

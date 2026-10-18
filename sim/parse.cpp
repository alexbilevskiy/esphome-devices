#include "parse.h"

#include <cstdlib>
#include <functional>
#include <set>

#include "ws_core.h"  // rgb888_to_rgb565, overlay_rgb565 (the real component helpers)

namespace ws_sim {

using esphome::weather_station::rgb888_to_rgb565;

uint16_t sim_head_word() {
  return rgb888_to_rgb565(255, 0, 255);
}
uint16_t sim_body_word() {
  return rgb888_to_rgb565(180, 0, 180);
}
uint16_t food_word() {
  return rgb888_to_rgb565(255, 0, 0);
}
uint16_t dead_word() {
  return rgb888_to_rgb565(64, 0, 0);
}

namespace {

uint16_t dim(uint16_t w) {
  // Overlay-dimmed variant of a word (OVERLAY_DIM_SCALE), via the real helper.
  // Raw field extraction (no MSB replication): re-quantization only uses the
  // masked high bits, so this reproduces the exact dimmed word.
  uint8_t r = (uint8_t) (((w >> 11) & 0x1F) << 3);
  uint8_t g = (uint8_t) (((w >> 5) & 0x3F) << 2);
  uint8_t b = (uint8_t) ((w & 0x1F) << 3);
  return esphome::weather_station::overlay_rgb565(true, r, g, b);
}

enum CellClass : uint8_t { C_FREE, C_HEAD, C_BODY, C_FOOD, C_DEAD, C_WALL };

CellClass classify(uint16_t w) {
  if (w == 0)
    return C_FREE;
  if (w == sim_head_word() || w == dim(sim_head_word()))
    return C_HEAD;
  if (w == sim_body_word() || w == dim(sim_body_word()))
    return C_BODY;
  if (w == food_word() || w == dim(food_word()))
    return C_FOOD;
  if (w == dead_word() || w == dim(dead_word()))
    return C_DEAD;
  return C_WALL;
}

// DFS from the head over the body-cell set, appending each cell on entry —
// consecutive output cells are DFS-tree parent/child, i.e. 4-adjacent along
// one branch. When the real path has no self-touches this is the exact
// device ordering; forks (self-touches) make the tail approximate — the
// caller validates adjacency and reports it.
void order_body(uint16_t head, const std::set<uint16_t> &cells, int w, int h, std::vector<uint16_t> &out) {
  static const int DX[4] = {1, -1, 0, 0};
  static const int DY[4] = {0, 0, 1, -1};
  std::set<uint16_t> visited;
  // recursion depth <= body length (<= panel cells), fine for the host
  std::function<void(uint16_t)> visit = [&](uint16_t cur) {
    visited.insert(cur);
    out.push_back(cur);
    int cx = cur % w, cy = cur / w;
    for (int i = 0; i < 4; i++) {
      int nx = cx + DX[i], ny = cy + DY[i];
      if (nx < 0 || nx >= w || ny < 0 || ny >= h)
        continue;
      uint16_t nb = (uint16_t) (ny * w + nx);
      if (cells.count(nb) && !visited.count(nb))
        visit(nb);
    }
  };
  visit(head);
}

bool path_adjacent(const std::vector<uint16_t> &body, int w) {
  for (size_t i = 1; i < body.size(); i++) {
    int dx = (body[i] % w) - (body[i - 1] % w);
    int dy = (body[i] / w) - (body[i - 1] / w);
    int manhattan = std::abs(dx) + std::abs(dy);
    if (manhattan != 1)
      return false;
  }
  return true;
}

}  // namespace

ParseResult parse_frames(const std::vector<Frame> &frames) {
  ParseResult res;
  if (frames.empty()) {
    res.error = "no frames";
    return res;
  }
  for (const Frame &f : frames) {
    if (f.w != frames[0].w || f.h != frames[0].h) {
      res.error = "frame dimensions differ";
      return res;
    }
  }
  const Frame &last = frames.back();
  const int w = last.w, h = last.h;

  int head_count = 0, food_count = 0, dead_count = 0;
  uint16_t head = 0;
  uint16_t food = 0xFFFF;
  std::set<uint16_t> body_cells;
  std::set<uint16_t> dead_cells;

  res.env.bg.assign((size_t) w * h, 0);
  for (const Frame &f : frames) {
    for (int y = 0; y < h; y++) {
      for (int x = 0; x < w; x++) {
        uint16_t word = f.words[(size_t) y * w + x];
        CellClass c = classify(word);
        bool is_last = (&f == &last);
        switch (c) {
          case C_HEAD:
            if (is_last) {
              head_count++;
              head = (uint16_t) (y * w + x);
            }
            break;
          case C_BODY:
            if (is_last)
              body_cells.insert((uint16_t) (y * w + x));
            break;
          case C_FOOD:
            if (is_last) {
              food_count++;
              food = (uint16_t) (y * w + x);
            }
            break;
          case C_DEAD:
            dead_count++;
            dead_cells.insert((uint16_t) (y * w + x));
            break;
          default:
            break;
        }
        // Walls: non-free, non-snake, non-overlay in any frame (union — a
        // glyph seen in an older frame stays a wall even if the snake covers
        // it in the newest one). Dead cells are the frozen body, not walls.
        // The 1px border is never a wall: the whole sky overlay (sun, moon,
        // horizon markers) lives on the perimeter and the snake never
        // interacts with it — border cells only carry snake/food, which are
        // classified above. Side effect (accepted): edge pixels of glyphs
        // touching the border (clock top, right-aligned widgets, custom text
        // bottom) are dropped from the wall map too.
        if (c == C_WALL && !(x == 0 || x == w - 1 || y == 0 || y == h - 1))
          res.env.bg[(size_t) y * w + x] = word;
      }
    }
  }

  res.env.w = w;
  res.env.h = h;
  res.head_found = head_count;
  res.food_found = food_count;
  res.body_cells = (int) body_cells.size();

  if (head_count > 1) {
    res.error = "found " + std::to_string(head_count) +
                " head pixels (255,0,255) — expected 1; is something else drawing magenta?";
    return res;
  }
  if (head_count == 1 && dead_count > 0) {
    res.error = "both a live head and a dead body found — unclear state";
    return res;
  }
  if (head_count == 0 && dead_count == 0) {
    // No snake and no death freeze: a valid walls-only environment (terrain
    // capture for scripted runs) — NOT an error anymore. The caller tells a
    // genuine "forgot to enable sim color" apart by the fact that snake mode
    // would always draw a magenta head somewhere.
    res.env.body.clear();
    res.env.food = 0xFFFF;
    res.walls = 0;
    for (uint16_t word : res.env.bg)
      if (word != 0)
        res.walls++;
    return res;
  }

  if (dead_count > 0) {
    // Death hold: body is the frozen dark-red set, head unknown — order it
    // from an arbitrary start for inspection
    res.env.dead = true;
    order_body(*dead_cells.begin(), dead_cells, w, h, res.env.body);
    res.ordering_exact = path_adjacent(res.env.body, w);
  } else {
    order_body(head, body_cells, w, h, res.env.body);
    if (res.env.body.size() != body_cells.size() + 1) {
      res.error = "body is disconnected: DFS from the head reached " +
                  std::to_string(res.env.body.size()) + " of " +
                  std::to_string(body_cells.size() + 1) + " cells";
      return res;
    }
    res.ordering_exact = path_adjacent(res.env.body, w);
  }

  if (food_count > 1) {
    res.error = "found " + std::to_string(food_count) + " red food pixels — expected 1";
    return res;
  }
  res.env.food = (food_count == 1) ? food : 0xFFFF;
  res.walls = 0;
  for (uint16_t word : res.env.bg)
    if (word != 0)
      res.walls++;
  return res;
}

}  // namespace ws_sim

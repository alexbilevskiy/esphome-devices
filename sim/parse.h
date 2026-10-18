#pragma once

// Screenshot classification (sim/ host tool): reconstruct the snake
// environment from device screenshots.
//
// Works with the device set to Screensaver Mode = snake and Snake Color =
// sim (SnakeLayer draws a flat magenta body + brighter magenta head; the
// food is red). Classification is exact RGB565 word matching against the
// overlay palette:
//   head  255,0,255   body 180,0,180   food 255,0,0   dead 64,0,0
//   everything else non-black = glyph (wall), EXCEPT the 1px border, which is
//   never a wall: the whole sky overlay (sun, moon, horizon markers) lives on
//   the perimeter and the snake never interacts with it — no word heuristics
//   for sky at all. Snake/food cells on the border are still classified.
//   Accepted side effect: edge pixels of glyphs touching the border (clock
//   top row, right-aligned widgets at x=127, custom text bottom row) are
//   dropped from the wall map too.
// Extra-dim variants (OVERLAY_DIM_SCALE) are matched too, but capturing in
// extra-dim is not the intended use.
//
// Body ordering: the screenshot shows an unordered cell set (the flat sim
// color carries no segment order, and the path can touch itself). The body
// vector is reconstructed with a DFS from the head over the cell set —
// always a valid path; when the real path has no self-touches the ordering
// is exact, otherwise the tail may differ from the device's true tail (the
// occupied SET is always exact).
//
// Walls: cells that are non-black, non-overlay and non-snake/food in the
// analyzed frame(s). With two frames the wall set is the union — glyphs
// revealed in the older frame under cells the snake now covers are kept.
// Cells under the snake in both frames stay unknowable and are stored free.
//
// Not supported during capture: precipitation/water overlays (their pixels
// would be classified as walls), breakout holes are fine (black = free).

#include <cstdint>
#include <string>
#include <vector>

#include "env.h"
#include "png.h"

namespace ws_sim {

// Overlay palette (RGB565 words, see ws_snake.cpp / weather_station.cpp)
uint16_t sim_head_word();   // SnakeLayer sim head   255,0,255
uint16_t sim_body_word();   // SnakeLayer sim body   180,0,180
uint16_t food_word();       // SnakeLayer food       255,0,0
uint16_t dead_word();       // death-hold body        64,0,0

struct ParseResult {
  SnakeEnv env;
  int head_found = 0;
  int food_found = 0;
  int body_cells = 0;
  int walls = 0;
  bool ordering_exact = true;  // false when the body path self-touches (tail approximate)
  std::string error;           // empty = ok
};

// frames[0] is the oldest; the last frame provides the parsed snake/food
// state, the wall set is the union over all frames.
ParseResult parse_frames(const std::vector<Frame> &frames);

}  // namespace ws_sim

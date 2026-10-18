#pragma once

// Snake environment snapshot (sim/ host tool): the reconstructed panel state
// a run starts from. `bg` is the glyph map — exactly what the device
// Panel::bg_ snapshot holds (RGB565 words, y*w+x, 0 = free cell). Cells under
// the snake body are unknowable from one screenshot and are stored as free.
//
// Text format (debuggable, diffable):
//   # comment lines start with '#'
//   w 128 / h 64
//   meta <key>=<value> ...        (free-form: source, captured, color, dead)
//   bg                            followed by h lines of w hex words
//   body <idx> <idx> ...          head first, packed y*w+x; absent when dead
//   food <idx> | food -           packed index or '-' (none)

#include <cstdint>
#include <string>
#include <vector>

namespace ws_sim {

struct SnakeEnv {
  int w = 128;
  int h = 64;
  std::vector<uint16_t> bg;   // glyph map, y*w+x, 0 = free
  std::vector<uint16_t> body; // head first, tail last; empty = no snake
  uint16_t food = 0xFFFF;     // packed y*w+x, 0xFFFF = none
  bool dead = false;          // dark-red (death hold) body in the screenshot
  std::string meta;           // free-form "k=v k=v" line from capture

  bool load(const std::string &path, std::string *err);
  bool save(const std::string &path, std::string *err) const;
};

}  // namespace ws_sim

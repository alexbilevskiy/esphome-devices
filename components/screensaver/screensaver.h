#pragma once

#include <cstdint>

#include "esphome/components/display/display_buffer.h"
#include "esphome/core/component.h"
#include "esphome/core/helpers.h"

namespace esphome::screensaver {

/// Screensaver modes; the values index the select option list (Off, Ant,
/// Pong, Bricks, Tetris - see MODE_NAMES in screensaver.cpp).
enum class Mode : uint8_t {
  MODE_OFF = 0,
  MODE_ANT = 1,
  MODE_PONG = 2,
  MODE_BRICKS = 3,
  MODE_TETRIS = 4,
};

class ScreensaverSelect;
class ScreensaverNumber;

/// Self-playing demos drawn through the standard display writer interface.
///
/// Attach to any display by calling draw() from the display's writer lambda:
/// it returns true when the mode took the frame (i.e. not OFF). The field
/// spans the whole display minus the configured offset and the games adapt
/// to its size. Steps advance on a millis() gate (the step interval), so a
/// step changes only a few dots and a dirty-tracking display keeps the wire
/// silent between steps.
class Screensaver : public Component {
 public:
  void set_offset(int x, int y) { this->offset_x_ = x; this->offset_y_ = y; }
  /// Step pace in milliseconds, floored at MIN_STEP_MS.
  void set_step_interval(uint32_t ms);
  uint32_t get_step_interval() const { return this->step_interval_ms_; }
  void set_select(ScreensaverSelect *select) { this->select_ = select; }
  void set_number(ScreensaverNumber *number) { this->number_ = number; }

  /// Switch the mode; the per-mode state is kept, so switching back resumes
  /// where the mode left off.
  void set_mode(Mode mode) { this->mode_ = mode; }
  Mode get_mode() const { return this->mode_; }

  void setup() override;
  void dump_config() override;

  /// Restore the persisted select/number states (no-op for the entities not
  /// configured). Called from setup().
  void setup_entities();
  /// Draw the current mode onto the display (call from the writer lambda).
  /// Returns true when the mode took the frame (i.e. not OFF).
  bool draw(display::Display &it);

 protected:
  void draw_ant_(display::Display &it, int w, int h, bool tick);
  void draw_pong_(display::Display &it, int w, int h, bool tick);
  void draw_bricks_(display::Display &it, int w, int h, bool tick);
  void draw_tetris_(display::Display &it, int w, int h, bool tick);
  /// Single-dot helper: field coords -> display coords (offset applied).
  void draw_dot_(display::Display &it, int x, int y) {
    it.draw_pixel_at(x + this->offset_x_, y + this->offset_y_, Color::WHITE);
  }
  /// (Re-)initialize the per-mode state for a new field size.
  void reset_states_(int w, int h);

  int offset_x_{0};
  int offset_y_{0};
  uint32_t step_interval_ms_{10000};
  uint32_t last_step_ms_{0};
  Mode mode_{Mode::MODE_PONG};
  ScreensaverSelect *select_{nullptr};
  ScreensaverNumber *number_{nullptr};

  /// Current field size (the per-mode state is reset whenever it changes).
  int field_w_{-1};
  int field_h_{-1};

  // Ant state: two Langton ants launched as a 180-rotated pair over a w*h
  // cell grid (one byte per cell).
  FixedVector<uint8_t> ant_grid_;
  int ant_ax_[2] = {0, 0};
  int ant_ay_[2] = {0, 0};
  uint8_t ant_ad_[2] = {1, 3};  // dirs E and W - the mirrored pair

  // Pong state: two 3 px paddles on the side edges, a 1 px ball, reaction
  // stalls in steps after every serve.
  int pong_bx_{0}, pong_by_{0};
  int pong_bvx_{0}, pong_bvy_{0};
  int pong_p1_{0}, pong_p2_{0};
  int pong_w1_{0}, pong_w2_{0};

  // Brick breaker state: a 3 px paddle on the left edge, a 4-wide brick wall
  // on the right (one 4-bit mask per row), the ball in the middle. The state
  // is canonical (paddle left, wall right); after every finished wall the
  // picture is re-rendered rotated by 180 deg (flip_), so the paddle and wall
  // columns wear out evenly across both halves of the field.
  int bricks_bx_{0}, bricks_by_{0};
  int bricks_bvx_{0}, bricks_bvy_{0};
  int bricks_pad_{0};
  int bricks_w_{0};
  FixedVector<uint8_t> bricks_wall_;  // one 4-bit mask per row, right 4 columns
  bool bricks_flip_{false};
  int bricks_stall_{0};  // brickless steps since the last chip/serve

  // Tetris state: the well bottom is the left edge, pieces enter from the
  // right and fall leftward (gravity along -x); a "line" is a full h-tall
  // column. The column bitmaps must hold h bits (h <= 64).
  FixedVector<uint64_t> tetris_board_;  // one h-bit column bitmap per column
  FixedVector<uint64_t> tetris_tmp_;    // AI scratch copy, same layout
  int tetris_px_{0}, tetris_py_{0};  // piece position
  uint8_t tetris_pt_{0}, tetris_pr_{0}, tetris_rt_{0};  // type / rotation / target rotation
  uint8_t tetris_bag_[7] = {0, 1, 2, 3, 4, 5, 6};
  uint8_t tetris_bag_n_{0};  // cards left in the bag, 0 = reshuffle
  bool tetris_live_{false};  // a piece is on the field
  uint8_t tetris_over_{0};   // game-over hold, in ticks
};

}  // namespace esphome::screensaver

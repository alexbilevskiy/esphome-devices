#include "screensaver.h"

#include <inttypes.h>

#include "esphome/core/hal.h"
#include "esphome/core/log.h"

#include "screensaver_number.h"
#include "screensaver_select.h"

namespace esphome::screensaver {

static const char *const TAG = "screensaver";

const char *const MODE_NAMES[5] = {"Off", "Ant", "Pong", "Bricks", "Tetris"};

/// Floor of the step pace: the games are built around a slow ambient
/// cadence, and a dirty-tracking display stays silent between steps.
static constexpr uint32_t MIN_STEP_MS = 1000;

namespace {
/// Tetromino masks: 4x4, bit r*4+c = cell (row r, col c); four rotations.
constexpr uint16_t TETRIS_SHAPES[7][4] = {
    {0x2222, 0x0F00, 0x2222, 0x0F00},  // I
    {0x0066, 0x0066, 0x0066, 0x0066},  // O
    {0x0027, 0x0464, 0x0270, 0x0262},  // T
    {0x0036, 0x0231, 0x0036, 0x0231},  // S
    {0x0063, 0x0132, 0x0063, 0x0132},  // Z
    {0x0071, 0x0113, 0x0047, 0x0322},  // J
    {0x0074, 0x0311, 0x0017, 0x0226},  // L
};
/// Langton's ant move/turn tables (E, S, W, N).
constexpr int8_t ANT_DX[4] = {0, 1, 0, -1};
constexpr int8_t ANT_DY[4] = {-1, 0, 1, 0};
}  // namespace

void Screensaver::set_step_interval(uint32_t ms) {
  this->step_interval_ms_ = ms < MIN_STEP_MS ? MIN_STEP_MS : ms;
}

void Screensaver::setup() { this->setup_entities(); }

void Screensaver::setup_entities() {
  if (this->select_ != nullptr)
    this->select_->restore();
  if (this->number_ != nullptr)
    this->number_->restore();
}

void Screensaver::dump_config() {
  ESP_LOGCONFIG(TAG, "Screensaver:");
  ESP_LOGCONFIG(TAG, "  Offset: %d, %d", this->offset_x_, this->offset_y_);
  ESP_LOGCONFIG(TAG, "  Step interval: %" PRIu32 " ms", this->step_interval_ms_);
  ESP_LOGCONFIG(TAG, "  Mode: %s", MODE_NAMES[(size_t) this->mode_]);
}

bool Screensaver::draw(display::Display &it) {
  if (this->mode_ == Mode::MODE_OFF)
    return false;
  const int w = it.get_width() - this->offset_x_;
  const int h = it.get_height() - this->offset_y_;
  if (w <= 0 || h <= 0)
    return false;
  if (w != this->field_w_ || h != this->field_h_)
    this->reset_states_(w, h);
  const uint32_t now = millis();
  const bool tick = now - this->last_step_ms_ >= this->step_interval_ms_;
  switch (this->mode_) {
    case Mode::MODE_ANT:
      this->draw_ant_(it, w, h, tick);
      break;
    case Mode::MODE_PONG:
      this->draw_pong_(it, w, h, tick);
      break;
    case Mode::MODE_BRICKS:
      this->draw_bricks_(it, w, h, tick);
      break;
    case Mode::MODE_TETRIS:
      this->draw_tetris_(it, w, h, tick);
      break;
    default:
      return false;
  }
  if (tick)
    this->last_step_ms_ = now;
  return true;
}

void Screensaver::reset_states_(int w, int h) {
  this->field_w_ = w;
  this->field_h_ = h;
  // Ant: a fresh grid, two ants as a 180-rotated pair in the middle.
  this->ant_grid_.init(w * h);
  for (int i = 0; i < w * h; i++)
    this->ant_grid_[i] = 0;
  this->ant_ax_[0] = w / 2 - 1;
  this->ant_ax_[1] = w / 2;
  this->ant_ay_[0] = h / 2;
  this->ant_ay_[1] = h / 2 - 1;
  this->ant_ad_[0] = 1;
  this->ant_ad_[1] = 3;
  // Pong: ball in the middle, paddles centered.
  this->pong_bx_ = w / 2 - 1;
  this->pong_by_ = h / 2;
  this->pong_bvx_ = 1;
  this->pong_bvy_ = 1;
  this->pong_p1_ = h / 2 - 2;
  this->pong_p2_ = h / 2 - 2;
  this->pong_w1_ = 0;
  this->pong_w2_ = 0;
  // Bricks: a full wall, the ball in the middle between paddle and wall.
  this->bricks_wall_.init(h);
  for (int y = 0; y < h; y++)
    this->bricks_wall_[y] = 15;
  this->bricks_bx_ = (w - 4) / 2;
  this->bricks_by_ = h / 2;
  this->bricks_bvx_ = 1;
  this->bricks_bvy_ = 1;
  this->bricks_pad_ = h / 2 - 2;
  this->bricks_w_ = 0;
  this->bricks_flip_ = false;
  this->bricks_stall_ = 0;
  // Tetris: an empty well, a fresh bag.
  this->tetris_board_.init(w);
  for (int x = 0; x < w; x++)
    this->tetris_board_[x] = 0;
  this->tetris_tmp_.init(w);
  this->tetris_bag_n_ = 0;
  this->tetris_live_ = false;
  this->tetris_over_ = 0;
  this->tetris_pt_ = 0;
  this->tetris_pr_ = 0;
  this->tetris_rt_ = 0;
  this->tetris_px_ = w - 4;
  this->tetris_py_ = h / 2 - 1;
}

void Screensaver::draw_ant_(display::Display &it, int w, int h, bool tick) {
  // Two Langton ants launched as a 180-rotated pair - the pattern stays
  // centrally symmetric forever (the flip/turn/move rules are
  // rotation-equivariant). An ant inverts the cell it stands on (white ->
  // turn right, black -> turn left) and steps forward, wrapping toroidally.
  // One step inverts exactly 2 dots, so a dirty-tracking display keeps the
  // wire silent between steps.
  if (tick) {
    for (uint8_t i = 0; i < 2; i++) {
      const int ax = this->ant_ax_[i], ay = this->ant_ay_[i];
      const uint8_t on = this->ant_grid_[ay * w + ax];
      this->ant_grid_[ay * w + ax] ^= 1;
      this->ant_ad_[i] = (this->ant_ad_[i] + (on ? 1 : 3)) & 3;
      this->ant_ax_[i] = (ax + ANT_DX[this->ant_ad_[i]] + w) % w;
      this->ant_ay_[i] = (ay + ANT_DY[this->ant_ad_[i]] + h) % h;
    }
  }
  for (int y = 0; y < h; y++)
    for (int x = 0; x < w; x++)
      if (this->ant_grid_[y * w + x])
        this->draw_dot_(it, x, y);
}

void Screensaver::draw_pong_(display::Display &it, int w, int h, bool tick) {
  // Self-playing pong: two 3 px paddles on the side edges, a 1 px ball. A
  // paddle tracks the ball while it approaches and drifts back to the
  // center otherwise; after every serve both paddles get a short random
  // reaction stall, so the rally occasionally ends in a miss and the ball
  // respawns from the middle (no score: a short row has no room for digits).
  if (w < 4 || h < 4)
    return;
  if (tick) {
    int bx = this->pong_bx_, by = this->pong_by_;
    int bvx = this->pong_bvx_, bvy = this->pong_bvy_;
    if (this->pong_w1_ > 0) {
      this->pong_w1_--;
    } else {
      int t = (bvx < 0) ? by : h / 2 - 2;
      if (t > h - 3)
        t = h - 3;
      if (this->pong_p1_ < t)
        this->pong_p1_++;
      else if (this->pong_p1_ > t)
        this->pong_p1_--;
    }
    if (this->pong_w2_ > 0) {
      this->pong_w2_--;
    } else {
      int t = (bvx > 0) ? by : h / 2 - 2;
      if (t > h - 3)
        t = h - 3;
      if (this->pong_p2_ < t)
        this->pong_p2_++;
      else if (this->pong_p2_ > t)
        this->pong_p2_--;
    }
    int nx = bx + bvx;
    int ny = by + bvy;
    if (ny < 0) {
      ny = 1;
      bvy = -bvy;
    }
    if (ny > h - 1) {
      ny = h - 2;
      bvy = -bvy;
    }
    if (nx <= 0) {
      if (ny >= this->pong_p1_ && ny <= this->pong_p1_ + 2) {
        bvx = 1;
        bvy = (ny - this->pong_p1_) - 1;  // the hit point sets the return angle
        if (bvy == 0)
          bvy = (random_uint32() & 1) ? 1 : -1;  // never a flat return
        nx = 1;
      } else {
        // miss: serve from the middle in a random direction
        nx = w / 2 - 1;
        ny = h / 2 - 2 + (random_uint32() % 4);
        bvx = (random_uint32() & 1) ? 1 : -1;
        bvy = (random_uint32() & 1) ? 1 : -1;
        this->pong_w1_ = 1 + (random_uint32() % 3);
        this->pong_w2_ = 1 + (random_uint32() % 3);
      }
    } else if (nx >= w - 1) {
      if (ny >= this->pong_p2_ && ny <= this->pong_p2_ + 2) {
        bvx = -1;
        bvy = (ny - this->pong_p2_) - 1;
        if (bvy == 0)
          bvy = (random_uint32() & 1) ? 1 : -1;  // never a flat return
        nx = w - 2;
      } else {
        nx = w / 2;
        ny = h / 2 - 2 + (random_uint32() % 4);
        bvx = (random_uint32() & 1) ? 1 : -1;
        bvy = (random_uint32() & 1) ? 1 : -1;
        this->pong_w1_ = 1 + (random_uint32() % 3);
        this->pong_w2_ = 1 + (random_uint32() % 3);
      }
    }
    this->pong_bx_ = nx;
    this->pong_by_ = ny;
    this->pong_bvx_ = bvx;
    this->pong_bvy_ = bvy;
  }
  for (int i = 0; i < 3; i++) {
    this->draw_dot_(it, 0, this->pong_p1_ + i);
    this->draw_dot_(it, w - 1, this->pong_p2_ + i);
  }
  this->draw_dot_(it, this->pong_bx_, this->pong_by_);
}

void Screensaver::draw_bricks_(display::Display &it, int w, int h, bool tick) {
  // Horizontal brick breaker: the paddle is a 3 px vertical bar on the left
  // edge, the wall is a 4-wide brick field on the right (bit c of wall row y
  // = column (w-4)+c), the ball flies in the middle. The state is kept in
  // canonical coordinates (paddle left, wall right); after every finished
  // wall the picture is re-rendered rotated by 180 deg, so the paddle and
  // wall columns wear out evenly across both halves of the field. Three
  // guards keep the sparse endgame moving: a paddle return is never purely
  // horizontal (a flat shuttle across the clamped paddle's middle row is the
  // classic lock), a stall watchdog kicks bvy after 25 brickless steps to
  // break any repeating orbit (25 exceeds any normal flight, so ordinary
  // returns are never kicked), and a finished wall starts the new round with
  // a fresh serve from the middle: the ball can legally sit inside the old
  // wall region when the last brick falls, and left as-is it would spawn
  // inside the fresh full wall and shred it from within.
  if (w < 8 || h < 4)
    return;
  const int wall_x = w - 4;  // the wall occupies the right 4 columns
  if (tick) {
    int bx = this->bricks_bx_, by = this->bricks_by_;
    int bvx = this->bricks_bvx_, bvy = this->bricks_bvy_;
    if (this->bricks_w_ > 0) {
      this->bricks_w_--;
    } else {
      int t = (bvx < 0) ? by : h / 2 - 2;
      if (t > h - 3)
        t = h - 3;
      if (this->bricks_pad_ < t)
        this->bricks_pad_++;
      else if (this->bricks_pad_ > t)
        this->bricks_pad_--;
    }
    int nx = bx + bvx;
    int ny = by + bvy;
    if (ny < 0) {
      ny = 1;
      bvy = -bvy;
    }
    if (ny > h - 1) {
      ny = h - 2;
      bvy = -bvy;
    }
    if (nx > w - 1) {
      nx = w - 2;  // the field edge behind the wall
      bvx = -1;
    }
    if (nx <= 0) {
      if (ny >= this->bricks_pad_ && ny <= this->bricks_pad_ + 2) {
        bvx = 1;
        bvy = (ny - this->bricks_pad_) - 1;
        if (bvy == 0)
          bvy = (random_uint32() & 1) ? 1 : -1;  // never a flat return
        nx = 1;
        this->bricks_stall_ = 0;
      } else {
        // miss: serve toward the wall again
        nx = (w - 4) / 2;
        ny = h / 2 - 2 + (random_uint32() % 4);
        bvx = 1;
        bvy = (random_uint32() & 1) ? 1 : -1;
        this->bricks_w_ = 1 + (random_uint32() % 3);
        this->bricks_stall_ = 0;
      }
    } else if (nx >= wall_x && ((this->bricks_wall_[ny] >> (nx - wall_x)) & 1)) {
      this->bricks_wall_[ny] &= ~(1 << (nx - wall_x));  // chip the brick, fly back
      bvx = -bvx;
      nx = bx;
      this->bricks_stall_ = 0;
    } else if (++this->bricks_stall_ >= 25) {
      // orbit breaker: a random vertical kick out of a repeating path
      this->bricks_stall_ = 0;
      bvy = (random_uint32() & 1) ? 1 : -1;
    }
    this->bricks_bx_ = nx;
    this->bricks_by_ = ny;
    this->bricks_bvx_ = bvx;
    this->bricks_bvy_ = bvy;
    uint8_t left = 0;
    for (int y = 0; y < h; y++)
      left |= this->bricks_wall_[y];
    if (left == 0) {
      // the wall is down: rotate the field 180 deg and build it again - the
      // paddle and wall columns alternate halves between games, so they wear
      // out evenly. The new round starts with a fresh serve from the middle
      // (same parameters as after a miss).
      this->bricks_flip_ = !this->bricks_flip_;
      for (int y = 0; y < h; y++)
        this->bricks_wall_[y] = 15;
      this->bricks_bx_ = (w - 4) / 2;
      this->bricks_by_ = h / 2 - 2 + (random_uint32() % 4);
      this->bricks_bvx_ = 1;
      this->bricks_bvy_ = (random_uint32() & 1) ? 1 : -1;
      this->bricks_w_ = 1 + (random_uint32() % 3);
      this->bricks_stall_ = 0;
    }
  }
  const auto dot = [&](int x, int y) {
    this->draw_dot_(it, this->bricks_flip_ ? w - 1 - x : x, this->bricks_flip_ ? h - 1 - y : y);
  };
  for (int i = 0; i < 3; i++)
    dot(0, this->bricks_pad_ + i);
  for (int y = 0; y < h; y++)
    for (int c = 0; c < 4; c++)
      if ((this->bricks_wall_[y] >> c) & 1)
        dot(wall_x + c, y);
  dot(this->bricks_bx_, this->bricks_by_);
}

void Screensaver::draw_tetris_(display::Display &it, int w, int h, bool tick) {
  // Self-playing tetris on its side: the well bottom is the left edge and
  // pieces enter from the right, falling leftward (gravity along -x); a
  // "line" is a full h-tall column, and the well is the full width of the
  // field. Pieces come from a 7-bag; at spawn a greedy AI scores every
  // rotation x target-row pair with the classic weights (cleared lines,
  // aggregate depth, holes, bumpiness), and the piece enters on its
  // AI-chosen row at the right edge in the spawn orientation (when it
  // fits) and visibly rotates to the AI-chosen orientation. One step per
  // tick: one rotation step, or one cell leftward until it lands; full
  // columns clear on lock, and a dirty-tracking display animates the
  // collapse. A spawn with no legal placement
  // holds the full board for two ticks, then wipes it and starts a new game.
  if (w < 5 || h < 5 || h > 64)
    return;
  const uint64_t full_column = h == 64 ? UINT64_MAX : (1ULL << h) - 1;
  // can the mask sit at (x, y): inside the well and not on the stack
  const auto fits = [&](int x, int y, uint16_t m) {
    for (uint8_t r = 0; r < 4; r++)
      for (uint8_t c = 0; c < 4; c++)
        if (m & (1 << (r * 4 + c))) {
          if (x + c < 0 || x + c > w - 1 || y + r > h - 1 ||
              (this->tetris_board_[x + c] & (1ULL << (y + r))))
            return false;
        }
    return true;
  };
  if (tick) {
    // no spawn while the game-over hold runs (a fresh spawn on the full
    // board would just re-arm the hold forever)
    bool spawn_needed = !this->tetris_live_ && this->tetris_over_ == 0;
    if (this->tetris_over_ > 0) {
      if (--this->tetris_over_ == 0) {
        for (int x = 0; x < w; x++)
          this->tetris_board_[x] = 0;
        this->tetris_bag_n_ = 0;  // a fresh shuffle for the new game
        spawn_needed = true;
      }
    } else if (this->tetris_live_) {
      if (this->tetris_pr_ != this->tetris_rt_) {
        // one rotation step per tick toward the AI-chosen orientation,
        // the shortest way around; a blocked intermediate orientation is
        // skipped: the target is AI-validated at this exact position
        const int8_t fwd = (int8_t) ((this->tetris_rt_ - this->tetris_pr_ + 4) & 3);
        const uint8_t next =
            fwd <= 2 ? (uint8_t) ((this->tetris_pr_ + 1) & 3) : (uint8_t) ((this->tetris_pr_ + 3) & 3);
        if (fits(this->tetris_px_, this->tetris_py_, TETRIS_SHAPES[this->tetris_pt_][next]))
          this->tetris_pr_ = next;
        else
          this->tetris_pr_ = this->tetris_rt_;
      } else if (fits(this->tetris_px_ - 1, this->tetris_py_,
                      TETRIS_SHAPES[this->tetris_pt_][this->tetris_pr_])) {
        this->tetris_px_--;
      } else {
        const uint16_t m = TETRIS_SHAPES[this->tetris_pt_][this->tetris_pr_];
        // landed: merge into the board, clear full columns (the rest slides
        // toward the bottom wall)
        for (uint8_t r = 0; r < 4; r++)
          for (uint8_t c = 0; c < 4; c++)
            if (m & (1 << (r * 4 + c)))
              this->tetris_board_[this->tetris_px_ + c] |= 1ULL << (this->tetris_py_ + r);
        int wr = 0;
        for (int x = 0; x < w; x++)
          if (this->tetris_board_[x] != full_column)
            this->tetris_board_[wr++] = this->tetris_board_[x];
        while (wr < w)
          this->tetris_board_[wr++] = 0;
        this->tetris_live_ = false;
        spawn_needed = true;
      }
    }
    if (spawn_needed) {
      if (this->tetris_bag_n_ == 0) {
        for (uint8_t i = 0; i < 7; i++)
          this->tetris_bag_[i] = i;
        for (uint8_t i = 6; i > 0; i--) {
          const uint8_t j = random_uint32() % (i + 1);
          const uint8_t t = this->tetris_bag_[i];
          this->tetris_bag_[i] = this->tetris_bag_[j];
          this->tetris_bag_[j] = t;
        }
        this->tetris_bag_n_ = 7;
      }
      this->tetris_pt_ = this->tetris_bag_[--this->tetris_bag_n_];
      // greedy placement AI (Lee weights): hard-drop every rotation x
      // target-row pair onto a board copy and score it -- cleared lines,
      // aggregate depth, holes under the surface, bumpiness
      float best = -1e9f;
      uint8_t best_r = 0;
      int best_y = h / 2 - 1;
      bool found = false;
      for (uint8_t rot = 0; rot < 4; rot++) {
        const uint16_t m = TETRIS_SHAPES[this->tetris_pt_][rot];
        for (int y = 0; y < h; y++) {
          if (!fits(w - 4, y, m))
            continue;
          int x = w - 4;
          while (fits(x - 1, y, m))
            x--;
          for (int i = 0; i < w; i++)
            this->tetris_tmp_[i] = this->tetris_board_[i];
          for (uint8_t r = 0; r < 4; r++)
            for (uint8_t c = 0; c < 4; c++)
              if (m & (1 << (r * 4 + c)))
                this->tetris_tmp_[x + c] |= 1ULL << (y + r);
          uint8_t lines = 0;
          int wr = 0;
          for (int x2 = 0; x2 < w; x2++) {
            if (this->tetris_tmp_[x2] == full_column)
              lines++;
            else
              this->tetris_tmp_[wr++] = this->tetris_tmp_[x2];
          }
          while (wr < w)
            this->tetris_tmp_[wr++] = 0;
          int agg = 0, holes = 0, bump = 0;
          // per row: depth = rightmost filled x + 1; holes = empty dots
          // behind the surface; plus the row-to-row bumpiness
          int depth[64];  // h <= 64 (guarded above)
          for (int y2 = 0; y2 < h; y2++) {
            const uint64_t bit = 1ULL << y2;
            int d = 0;
            for (int x2 = w - 1; x2 >= 0; x2--)
              if (this->tetris_tmp_[x2] & bit) {
                d = x2 + 1;
                break;
              }
            depth[y2] = d;
            agg += d;
            for (int x2 = 0; x2 < d; x2++)
              if (!(this->tetris_tmp_[x2] & bit))
                holes++;
          }
          for (int y2 = 0; y2 + 1 < h; y2++)
            bump += depth[y2] > depth[y2 + 1] ? depth[y2] - depth[y2 + 1]
                                              : depth[y2 + 1] - depth[y2];
          const float s = 0.76f * lines - 0.51f * agg - 0.36f * holes - 0.18f * bump;
          if (s > best) {
            best = s;
            best_r = rot;
            best_y = y;
            found = true;
          }
        }
      }
      if (!found) {
        this->tetris_over_ = 2;  // the board is full up to the spawn: hold and wipe
      } else {
        this->tetris_px_ = w - 4;
        this->tetris_py_ = best_y;
        this->tetris_rt_ = best_r;
        // enter in the spawn orientation (rotation 0) whenever it fits at
        // the AI-chosen position, so the AI-chosen rotation happens visibly
        // on the field before the piece starts falling
        if (fits(w - 4, best_y, TETRIS_SHAPES[this->tetris_pt_][0]))
          this->tetris_pr_ = 0;
        else
          this->tetris_pr_ = best_r;
        this->tetris_live_ = true;
      }
    }
  }
  for (int x = 0; x < w; x++)
    for (int y = 0; y < h; y++)
      if (this->tetris_board_[x] & (1ULL << y))
        this->draw_dot_(it, x, y);
  if (this->tetris_live_) {
    const uint16_t m = TETRIS_SHAPES[this->tetris_pt_][this->tetris_pr_];
    for (uint8_t r = 0; r < 4; r++)
      for (uint8_t c = 0; c < 4; c++)
        if (m & (1 << (r * 4 + c)))
          this->draw_dot_(it, this->tetris_px_ + c, this->tetris_py_ + r);
  }
}

}  // namespace esphome::screensaver

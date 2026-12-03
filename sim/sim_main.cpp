// snake_sim — host-side simulator for the weather_station SnakeLayer.
//
// Compiles the REAL component TUs (ws_snake.cpp, ws_snake_ai.cpp, ws_core.cpp)
// against the mock ESPHome headers in ./esphome/ and runs the snake in an
// environment reconstructed from device screenshots:
//
//   capture  fetch screenshot(s) from the device (or read PNG files),
//            classify pixels, save a SnakeEnv
//   run      load a SnakeEnv, inject the parsed state into the real
//            SnakeLayer, step it in virtual time, log/visualize
//   bench    run many random-spawn episodes on the env's glyph map, stats
//   selftest synthetic env -> run -> PNG round-trip -> parser comparison
//
// The snake never sees host-only code: it talks to the real Panel (loaded
// with the glyph map via the real copy_snapshot()), millis() is a virtual
// clock advanced 20 ms per render tick (the device's overlay cadence), and
// status messages land in a StatusSink collector.

#include "env.h"
#include "parse.h"
#include "png.h"

#include "ws_destruction.h"
#include "ws_snake.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

// --- virtual clock ----------------------------------------------------------

namespace esphome {
static uint32_t g_virtual_ms = 0;
uint32_t millis() {
  return g_virtual_ms;
}
uint32_t micros() {
  return g_virtual_ms * 1000;
}
}  // namespace esphome

using esphome::weather_station::Pixel;
using esphome::weather_station::rgb888_to_rgb565;
using esphome::weather_station::set_bit;
using esphome::weather_station::SnakeLayer;
using esphome::weather_station::StatusSink;
using ws_sim::Frame;
using ws_sim::SnakeEnv;

static const uint16_t NO_FOOD = 0xFFFF;  // SNAKE_NO_FOOD

// --- helpers ----------------------------------------------------------------

namespace {

struct SimStatus : StatusSink {
  std::string text;
  void set_status_message_text(const char *t) override {
    this->text = t;
  }
  void clear_status_message() override {
    this->text.clear();
  }
};

// State injection + read access: protected members of SnakeLayer are visible
// to the derived class. The component itself stays untouched. The layer now
// keeps per-snake state in SnakeUnit instances (single mode = units_[0]) plus
// a layer-wide occupancy bitmap (occ_any_) the AI treats as the wall map —
// inject() writes both.
class SimSnake : public SnakeLayer {
 public:
  void inject(const std::vector<uint16_t> &body, uint16_t food) {
    this->build_units_(1);  // single mode: exactly one unit, built on demand
    SnakeUnit &s = this->units_[0];
    const int total = this->panel_w_ * this->panel_h_;
    s.body_ = body;
    std::memset(s.occ_.get(), 0, ((size_t) total + 7) / 8);
    std::memset(this->occ_any_.get(), 0, ((size_t) total + 7) / 8);
    for (uint16_t idx : body) {
      set_bit(s.occ_.get(), (int) idx, true);
      set_bit(this->occ_any_.get(), (int) idx, true);
    }
    s.growth_pending_ = 0;
    s.dead_until_ms_ = 0;
    s.gnaw_until_ms_ = 0;
    s.alive_ = true;
    // Single mode: one food (or none when the env carries none)
    this->foods_.clear();
    if (food != NO_FOOD)
      this->foods_.push_back(food);
    std::snprintf(this->death_reason_, sizeof(this->death_reason_), "%s", "none");
    s.last_step_ms_ = esphome::millis();
  }
  void fresh() {
    this->set_active(false);
    this->set_active(true);  // units cleared; the next update() respawns randomly
  }
  const std::vector<uint16_t> &body() const {
    return this->units_[0].body_;
  }
  uint16_t food() const {
    return this->foods_.empty() ? NO_FOOD : this->foods_[0];
  }
  int score() const {
    return this->units_[0].score_;
  }
  int best() const {
    return this->best_;
  }
  int deaths() const {
    return this->deaths_;
  }
  const char *reason() const {
    return this->death_reason_;
  }
};

std::vector<uint8_t> words_to_bytes(const std::vector<uint16_t> &words) {
  std::vector<uint8_t> bytes(words.size() * 2);
  for (size_t i = 0; i < words.size(); i++) {
    bytes[i * 2] = (uint8_t) (words[i] & 0xFF);
    bytes[i * 2 + 1] = (uint8_t) (words[i] >> 8);
  }
  return bytes;
}

// Live panel background words (the glyph map with destroyed/gnawed holes
// zeroed) — sim frames must show the holes the same way the device does
std::vector<uint16_t> live_words(const esphome::weather_station::Panel &panel) {
  const size_t n = (size_t) panel.width() * (size_t) panel.height();
  std::vector<uint16_t> out(n);
  for (size_t i = 0; i < n; i++)
    out[i] = panel.bg_word(i);
  return out;
}

// Device-format composite: glyph map + overlay pixels (last write wins,
// same as the render loop / screenshot encoder)
std::vector<uint16_t> composite(const std::vector<uint16_t> &bg, const std::vector<Pixel> &pixels,
                                int w, int h) {
  std::vector<uint16_t> frame = bg;
  for (const Pixel &p : pixels) {
    if (p.x < 0 || p.x >= w || p.y < 0 || p.y >= h)
      continue;
    frame[(size_t) p.y * w + p.x] = rgb888_to_rgb565(p.r, p.g, p.b);
  }
  return frame;
}

// ASCII view: '.' free, '#' glyph, 'F' food, 'o' body, 'H' head, 'x' dead
std::string ascii(const std::vector<uint16_t> &bg, const std::vector<uint16_t> &body, uint16_t food,
                  int w, int h) {
  std::string out;
  out.reserve((size_t) (w + 1) * h);
  std::vector<char> grid((size_t) w * h, '.');
  for (size_t i = 0; i < grid.size(); i++)
    if (bg[i] != 0)
      grid[i] = '#';
  if (food != NO_FOOD)
    grid[food] = 'F';
  for (size_t i = 0; i < body.size(); i++)
    grid[body[i]] = (i == 0) ? 'H' : 'o';
  for (int y = 0; y < h; y++) {
    out.append(grid.begin() + (size_t) y * w, grid.begin() + (size_t) (y + 1) * w);
    out.push_back('\n');
  }
  return out;
}

[[noreturn]] void die(const std::string &what) {
  std::fprintf(stderr, "snake_sim: %s\n", what.c_str());
  std::exit(1);
}

// Fetch one screenshot via curl into `path`. Returns false on failure.
bool fetch_url(const std::string &url, const std::string &path) {
  std::string cmd = "curl -fsS --max-time 15 '" + url + "' -o '" + path + "'";
  return std::system(cmd.c_str()) == 0;
}

std::string xy(uint16_t idx, int w) {
  std::ostringstream ss;
  ss << "(" << idx % w << "," << idx / w << ")";
  return ss.str();
}

bool parse_xy(const std::string &s, int &x, int &y) {
  return std::sscanf(s.c_str(), "%d,%d", &x, &y) == 2;
}

// Self-avoiding random-walk body (head first) of up to `len` cells. Cells with
// a non-zero bg word (glyphs) are skipped; an empty bg means every cell is
// free. Returns fewer cells when the walk gets stuck (caller warns).
std::vector<uint16_t> random_body(uint16_t head, int len, int w, int h,
                                  const std::vector<uint16_t> &bg) {
  static const int DX[4] = {1, -1, 0, 0};
  static const int DY[4] = {0, 0, 1, -1};
  std::vector<uint16_t> body{head};
  if (len <= 1)
    return body;
  std::vector<bool> used((size_t) w * h, false);
  used[head] = true;
  uint16_t cur = head;
  int tries = len * 200;
  while ((int) body.size() < len && tries-- > 0) {
    int d = esphome::weather_station::rand_int(0, 3);
    int nx = cur % w + DX[d], ny = cur / w + DY[d];
    if (nx < 0 || nx >= w || ny < 0 || ny >= h)
      continue;
    uint16_t nb = (uint16_t) (ny * w + nx);
    if (used[nb] || (!bg.empty() && bg[nb] != 0))
      continue;
    body.push_back(nb);
    used[nb] = true;
    cur = nb;
  }
  return body;
}

uint16_t random_free_cell(int w, int h, const std::vector<uint16_t> &bg) {
  for (int i = 0; i < 1000; i++) {
    uint16_t idx = (uint16_t) (esphome::weather_station::rand_int(0, h - 1) * w +
                               esphome::weather_station::rand_int(0, w - 1));
    if (bg.empty() || bg[idx] == 0)
      return idx;
  }
  return 0;  // caller handles the degenerate panel
}

struct RunStats {
  int steps = 0;    // head moves
  int eats = 0;
  int deaths = 0;
  std::string last_reason = "none";
};

// One render tick: advance the virtual clock, call the real update(),
// composite the frame (glyph map from the LIVE panel — gnawed holes show).
// Returns the frame (and stats deltas via pointers).
std::vector<uint16_t> tick(SimSnake &snake, const SnakeEnv &env,
                           const esphome::weather_station::Panel &panel, RunStats &st,
                           uint16_t prev_head, uint16_t &head_out) {
  esphome::g_virtual_ms += 20;
  std::vector<Pixel> pixels;
  snake.update(pixels);
  RunStats before = st;
  st.steps += (snake.body().empty() || snake.body()[0] != prev_head) ? 1 : 0;
  st.eats = snake.score();
  st.deaths = snake.deaths();
  st.last_reason = snake.reason();
  head_out = snake.body().empty() ? prev_head : snake.body()[0];
  (void) before;
  return composite(live_words(panel), pixels, env.w, env.h);
}

int cmd_capture(const std::vector<std::string> &args) {
  std::string url, out = "env.txt";
  std::vector<std::string> files;
  int frames = 1;
  int delay_ms = 300;
  for (size_t i = 0; i < args.size(); i++) {
    if (args[i] == "--url" && i + 1 < args.size())
      url = args[++i];
    else if (args[i] == "--file" && i + 1 < args.size())
      files.push_back(args[++i]);
    else if (args[i] == "--out" && i + 1 < args.size())
      out = args[++i];
    else if (args[i] == "--frames" && i + 1 < args.size())
      frames = std::atoi(args[++i].c_str());
    else if (args[i] == "--delay-ms" && i + 1 < args.size())
      delay_ms = std::atoi(args[++i].c_str());
    else
      die("capture: unknown argument: " + args[i]);
  }
  if (url.empty() && files.empty())
    die("capture: need --url or --file");
  if (frames < 1 || frames > 5)
    die("capture: --frames must be 1..5");

  std::vector<Frame> parsed;
  if (!files.empty()) {
    for (const std::string &f : files)
      parsed.push_back(ws_sim::decode_png(f));
  } else {
    for (int i = 0; i < frames; i++) {
      if (i > 0)
        std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
      std::string tmp = "/tmp/snake_sim_frame" + std::to_string(i) + ".png";
      if (!fetch_url(url, tmp))
        die("capture: curl failed for " + url);
      parsed.push_back(ws_sim::decode_png(tmp));
    }
  }

  ws_sim::ParseResult pr = ws_sim::parse_frames(parsed);
  if (!pr.error.empty())
    die("capture: " + pr.error);

  pr.env.meta = "color=sim dead=" + std::string(pr.env.dead ? "yes" : "no");
  std::string err;
  if (!pr.env.save(out, &err))
    die("capture: " + err);

  std::printf("env: %s\n", out.c_str());
  std::printf("panel: %dx%d, walls: %d, dead: %s\n", pr.env.w, pr.env.h, pr.walls,
              pr.env.dead ? "yes" : "no");
  if (pr.env.body.empty() && !pr.env.dead)
    std::printf("no snake in the screenshot — walls-only terrain env (run with --head/--len/--food)\n");
  if (!pr.env.body.empty())
    std::printf("head: %s, body cells: %d, len: %zu\n", xy(pr.env.body[0], pr.env.w).c_str(),
                pr.body_cells, pr.env.body.size());
  if (pr.env.food != NO_FOOD)
    std::printf("food: %s\n", xy(pr.env.food, pr.env.w).c_str());
  else
    std::printf("food: none\n");
  if (!pr.ordering_exact)
    std::printf("warning: body path self-touches — segment ORDER is approximate (the occupied "
                "cell set is exact); tail may differ from the device\n");
  std::printf("%s", ascii(pr.env.bg, pr.env.body, pr.env.food, pr.env.w, pr.env.h).c_str());
  return 0;
}

int cmd_run(const std::vector<std::string> &args) {
  std::string env_path, dump_frame, head_spec, food_spec;
  int steps = 2000, speed = 50, growth = 1, ascii_every = 0, log_every = 0, len_arg = -1;
  bool fresh = false;
  for (size_t i = 0; i < args.size(); i++) {
    if (args[i] == "--env" && i + 1 < args.size())
      env_path = args[++i];
    else if (args[i] == "--steps" && i + 1 < args.size())
      steps = std::atoi(args[++i].c_str());
    else if (args[i] == "--speed" && i + 1 < args.size())
      speed = std::atoi(args[++i].c_str());
    else if (args[i] == "--growth" && i + 1 < args.size())
      growth = std::atoi(args[++i].c_str());
    else if (args[i] == "--ascii-every" && i + 1 < args.size())
      ascii_every = std::atoi(args[++i].c_str());
    else if (args[i] == "--log-every" && i + 1 < args.size())
      log_every = std::atoi(args[++i].c_str());
    else if (args[i] == "--dump-frame" && i + 1 < args.size())
      dump_frame = args[++i];
    else if (args[i] == "--head" && i + 1 < args.size())
      head_spec = args[++i];
    else if (args[i] == "--len" && i + 1 < args.size())
      len_arg = std::atoi(args[++i].c_str());
    else if (args[i] == "--food" && i + 1 < args.size())
      food_spec = args[++i];
    else if (args[i] == "--fresh")
      fresh = true;
    else
      die("run: unknown argument: " + args[i]);
  }
  if (env_path.empty())
    die("run: need --env");

  SnakeEnv env;
  std::string err;
  if (!env.load(env_path, &err))
    die("run: " + err);

  // Real Panel with the real snapshot machinery, loaded with the glyph map;
  // a real DestructionTracker so gnawed holes behave exactly like on the
  // device (heal per the default Screensaver Heal Time)
  esphome::weather_station::Panel panel;
  panel.set_size(env.w, env.h);
  panel.init();
  std::vector<uint8_t> bg_bytes = words_to_bytes(env.bg);
  if (!panel.copy_snapshot(bg_bytes.data(), (uint32_t) env.w * 2, (uint32_t) env.w, (uint32_t) env.h))
    die("run: copy_snapshot rejected the glyph map");
  esphome::weather_station::DestructionTracker destruct;
  destruct.setup(env.w, env.h, &panel);
  destruct.set_heal_time(10.0f);

  SimStatus sink;
  SimSnake snake;
  snake.setup(env.w, env.h, &panel, &sink, &destruct);
  snake.set_active(true);
  snake.set_speed((float) speed);
  snake.set_growth(growth);
  snake.set_color("sim");

  // Three spawn modes, in priority order:
  //   scripted (--len / --head / --food) — exact user-placed setup
  //   --fresh / empty env body — random device-style spawn
  //   otherwise — inject the state captured from the device
  bool len_set = len_arg >= 0;
  bool scripted = len_set || !head_spec.empty() || !food_spec.empty();
  if (scripted) {
    uint16_t head;
    if (!head_spec.empty()) {
      int hx, hy;
      if (!parse_xy(head_spec, hx, hy) || hx < 0 || hx >= env.w || hy < 0 || hy >= env.h)
        die("run: --head expects X,Y within the panel (0..127,0..63)");
      head = (uint16_t) (hy * env.w + hx);
      if (env.bg[head] != 0)
        std::printf("note: head %d,%d sits on a glyph — the plain BFS ignores glyphs, it crawls over\n",
                    hx, hy);
    } else {
      head = random_free_cell(env.w, env.h, env.bg);
    }
    int len = len_set ? len_arg : 1;
    if (len < 1)
      len = 1;
    if (len > env.w * env.h)
      die("run: --len exceeds the panel cell count");
    std::vector<uint16_t> body = random_body(head, len, env.w, env.h, env.bg);
    if ((int) body.size() < len)
      std::printf("warning: only %zu of %d body cells fit around %s (walls in the way)\n",
                  body.size(), len, xy(head, env.w).c_str());
    uint16_t food = NO_FOOD;
    if (!food_spec.empty()) {
      int fx, fy;
      if (!parse_xy(food_spec, fx, fy) || fx < 0 || fx >= env.w || fy < 0 || fy >= env.h)
        die("run: --food expects X,Y within the panel (0..127,0..63)");
      food = (uint16_t) (fy * env.w + fx);
      if (env.bg[food] != 0)
        std::printf("note: food %d,%d is on a glyph — fine for scripted runs (the snake will gnaw "
                    "through to it; device food spawns never land on glyphs)\n",
                    fx, fy);
      if (std::find(body.begin(), body.end(), food) != body.end())
        std::printf("note: food %d,%d is under the body — the BFS never steps onto body cells, "
                    "it will stay until the tail clears it\n",
                    fx, fy);
    } else {
      food = random_free_cell(env.w, env.h, env.bg);
      while (std::find(body.begin(), body.end(), food) != body.end())
        food = random_free_cell(env.w, env.h, env.bg);
    }
    snake.inject(body, food);
    std::printf("scripted spawn: head=%s len=%zu food=%s\n", xy(head, env.w).c_str(), body.size(),
                food != NO_FOOD ? xy(food, env.w).c_str() : "-");
  } else if (fresh || env.body.empty()) {
    if (!fresh && !env.dead)
      std::printf("no snake in env — spawning a fresh one\n");
    snake.fresh();
  } else {
    if (env.dead)
      std::printf("env is a death snapshot — injecting the frozen body, it will not step; "
                  "use --fresh to respawn\n");
    snake.inject(env.body, env.food);
  }

  std::printf("run: env=%s steps=%d speed=%d growth=%d seed=%s\n", env_path.c_str(), steps, speed,
              growth, std::getenv("SNAKE_SIM_SEED") == nullptr ? "time" : std::getenv("SNAKE_SIM_SEED"));

  RunStats st;
  uint16_t prev_head = snake.body().empty() ? 0 : snake.body()[0];
  int prev_score = 0;
  size_t prev_len = snake.body().size();
  std::printf("start: head=%s len=%zu food=%s\n", xy(prev_head, env.w).c_str(), prev_len,
              snake.food() != NO_FOOD ? xy(snake.food(), env.w).c_str() : "-");
  std::vector<uint16_t> frame;
    for (int t = 0; t < steps; t++) {
      uint16_t head_out;
      frame = tick(snake, env, panel, st, prev_head, head_out);
      bool moved = head_out != prev_head;
      prev_head = head_out;
      if (snake.deaths() > 0 && st.last_reason != "none" && !sink.text.empty()) {
        // first tick of a death hold: the status slot carries the overlay text
        std::printf("tick %d: DEATH (%s), score=%d, best=%d, steps=%d\n", t, st.last_reason.c_str(),
                    snake.score(), snake.best(), st.steps);
        std::printf("%s",
                    ascii(live_words(panel), snake.body(), snake.food(), env.w, env.h).c_str());
        break;
      }
    if (snake.score() != prev_score) {
      prev_score = snake.score();
      prev_len = snake.body().size();
      std::printf("tick %d: EAT score=%d len=%zu new_food=%s\n", t, prev_score, prev_len,
                  snake.food() != NO_FOOD ? xy(snake.food(), env.w).c_str() : "-");
    } else if (log_every > 0 && moved && t % log_every == 0) {
      std::printf("tick %d: head=%s len=%zu food=%s score=%d\n", t, xy(head_out, env.w).c_str(),
                  snake.body().size(),
                  snake.food() != NO_FOOD ? xy(snake.food(), env.w).c_str() : "-", snake.score());
    }
    if (ascii_every > 0 && (t + 1) % ascii_every == 0)
      std::printf("tick %d:\n%s", t,
                  ascii(live_words(panel), snake.body(), snake.food(), env.w, env.h).c_str());
  }

  std::printf("done: steps=%d eats=%d deaths=%d reason=%s score=%d best=%d\n", st.steps, st.eats,
              st.deaths, st.last_reason.c_str(), snake.score(), snake.best());
  if (!dump_frame.empty()) {
    ws_sim::encode_png(dump_frame, frame, env.w, env.h);
    std::printf("frame dumped: %s\n", dump_frame.c_str());
  }
  return 0;
}

int cmd_bench(const std::vector<std::string> &args) {
  std::string env_path;
  int episodes = 100, speed = 50, growth = 1, max_steps = 20000;
  for (size_t i = 0; i < args.size(); i++) {
    if (args[i] == "--env" && i + 1 < args.size())
      env_path = args[++i];
    else if (args[i] == "--episodes" && i + 1 < args.size())
      episodes = std::atoi(args[++i].c_str());
    else if (args[i] == "--speed" && i + 1 < args.size())
      speed = std::atoi(args[++i].c_str());
    else if (args[i] == "--growth" && i + 1 < args.size())
      growth = std::atoi(args[++i].c_str());
    else if (args[i] == "--max-steps" && i + 1 < args.size())
      max_steps = std::atoi(args[++i].c_str());
    else
      die("bench: unknown argument: " + args[i]);
  }
  if (env_path.empty())
    die("bench: need --env");

  SnakeEnv env;
  std::string err;
  if (!env.load(env_path, &err))
    die("bench: " + err);

  esphome::weather_station::Panel panel;
  panel.set_size(env.w, env.h);
  panel.init();
  std::vector<uint8_t> bg_bytes = words_to_bytes(env.bg);
  panel.copy_snapshot(bg_bytes.data(), (uint32_t) env.w * 2, (uint32_t) env.w, (uint32_t) env.h);
  esphome::weather_station::DestructionTracker destruct;
  destruct.setup(env.w, env.h, &panel);
  destruct.set_heal_time(10.0f);

  SimStatus sink;
  SimSnake snake;
  snake.setup(env.w, env.h, &panel, &sink, &destruct);
  snake.set_speed((float) speed);
  snake.set_growth(growth);
  snake.set_color("sim");

  int total_steps = 0, total_eats = 0, wall_deaths = 0, self_deaths = 0, alive = 0;
  int best_score = 0;
  std::vector<int> ep_scores;
  RunStats st;
  std::vector<Pixel> pixels;
  std::vector<uint16_t> frame;
  for (int ep = 0; ep < episodes; ep++) {
    snake.fresh();
    uint16_t prev_head = 0;
    int ep_steps = 0;
    int deaths_before = snake.deaths();
    for (int t = 0; t < max_steps; t++) {
      uint16_t head_out;
      frame = tick(snake, env, panel, st, prev_head, head_out);
      if (t == 0 || head_out != prev_head)
        ep_steps++;
      prev_head = head_out;
      if (snake.deaths() > deaths_before) {
        const auto &b = snake.body();
        uint16_t head = b.empty() ? 0 : b[0];
        std::printf("  ep %d: DEATH (%s) tick %d score=%d len=%zu head=%s food=%s\n", ep,
                    snake.reason(), t, snake.score(), b.size(), xy(head, env.w).c_str(),
                    snake.food() != NO_FOOD ? xy(snake.food(), env.w).c_str() : "-");
        break;  // died this tick (death hold skipped — virtual time is free)
      }
    }
    if (snake.deaths() == deaths_before) {
      alive++;
    } else {
      const char *r = snake.reason();
      if (std::strcmp(r, "wall") == 0)
        wall_deaths++;
      else if (std::strcmp(r, "self") == 0)
        self_deaths++;
    }
    total_steps += ep_steps;
    total_eats += snake.score();
    best_score = std::max(best_score, snake.score());
    ep_scores.push_back(snake.score());
  }
  std::sort(ep_scores.begin(), ep_scores.end());
  auto pct = [&](float p) {
    if (ep_scores.empty())
      return 0;
    size_t i = (size_t) (p * (float) (ep_scores.size() - 1) + 0.5f);
    return ep_scores[i];
  };
  std::printf("bench: %d episodes, env=%s speed=%d growth=%d\n", episodes, env_path.c_str(), speed,
              growth);
  std::printf("eats: total=%d avg=%.2f min=%d median=%d p90=%d max=%d\n", total_eats,
              (float) total_eats / episodes, ep_scores.empty() ? 0 : ep_scores.front(),
              pct(0.5f), pct(0.9f), best_score);
  std::printf("steps: total=%d avg=%.1f\n", total_steps, (float) total_steps / episodes);
  std::printf("deaths: wall=%d self=%d survived(capped)=%d\n", wall_deaths, self_deaths, alive);
  return 0;
}

// Synthetic env: seeded random walls + self-avoiding random-walk snake + food
SnakeEnv synth_env(int w, int h, unsigned seed, int wall_pct = 12) {
  std::srand(seed);
  SnakeEnv env;
  env.w = w;
  env.h = h;
  env.bg.assign((size_t) w * h, 0);
  for (int i = 0; i < w * h; i++)
    if (esphome::weather_station::rand_int(0, 99) < wall_pct)
      env.bg[i] = rgb888_to_rgb565((uint8_t) esphome::weather_station::rand_int(20, 255),
                                   (uint8_t) esphome::weather_station::rand_int(20, 255),
                                   (uint8_t) esphome::weather_station::rand_int(20, 255));
  uint16_t head = random_free_cell(w, h, env.bg);
  env.body = random_body(head, 40, w, h, env.bg);
  std::vector<bool> used((size_t) w * h, false);
  for (uint16_t idx : env.body)
    used[idx] = true;
  // food on a free cell not on the body
  for (int i = 0; i < 1000; i++) {
    uint16_t f = (uint16_t) (esphome::weather_station::rand_int(0, h - 1) * w +
                             esphome::weather_station::rand_int(0, w - 1));
    if (!used[f] && env.bg[f] == 0) {
      env.food = f;
      break;
    }
  }
  env.meta = "color=sim dead=no";
  return env;
}

int cmd_selftest(const std::vector<std::string> &args) {
  unsigned seed = 12345;
  int ticks = 300;
  for (size_t i = 0; i < args.size(); i++) {
    if (args[i] == "--seed" && i + 1 < args.size())
      seed = (unsigned) std::atoi(args[++i].c_str());
    else if (args[i] == "--ticks" && i + 1 < args.size())
      ticks = std::atoi(args[++i].c_str());
    else
      die("selftest: unknown argument: " + args[i]);
  }

  SnakeEnv env = synth_env(128, 64, seed);
  std::printf("selftest: synthetic env, walls=%d, len=%zu, food=%s\n",
              (int) std::count_if(env.bg.begin(), env.bg.end(), [](uint16_t w) { return w != 0; }),
              env.body.size(), env.food != NO_FOOD ? xy(env.food, env.w).c_str() : "-");

  esphome::weather_station::Panel panel;
  panel.set_size(env.w, env.h);
  panel.init();
  std::vector<uint8_t> bg_bytes = words_to_bytes(env.bg);
  panel.copy_snapshot(bg_bytes.data(), (uint32_t) env.w * 2, (uint32_t) env.w, (uint32_t) env.h);
  esphome::weather_station::DestructionTracker destruct;
  destruct.setup(env.w, env.h, &panel);
  destruct.set_heal_time(10.0f);

  SimStatus sink;
  SimSnake snake;
  snake.setup(env.w, env.h, &panel, &sink, &destruct);
  snake.set_active(true);
  snake.set_color("sim");
  snake.inject(env.body, env.food);

  std::vector<uint16_t> frame;
  RunStats st;
  uint16_t prev_head = env.body[0];
  for (int t = 0; t < ticks; t++) {
    uint16_t head_out;
    frame = tick(snake, env, panel, st, prev_head, head_out);
    prev_head = head_out;
    if (snake.deaths() > 0)
      break;
  }
  bool snake_died = snake.deaths() > 0;

  // PNG round-trip through the parser
  const std::string tmp = "/tmp/snake_sim_selftest.png";
  ws_sim::encode_png(tmp, frame, env.w, env.h);
  Frame decoded = ws_sim::decode_png(tmp);
  ws_sim::ParseResult pr = ws_sim::parse_frames({decoded});
  if (!pr.error.empty())
    die("selftest: parser rejected the sim frame: " + pr.error);

  int fails = 0;
  auto check = [&](bool ok, const std::string &what) {
    std::printf("  %-42s %s\n", what.c_str(), ok ? "PASS" : "FAIL");
    if (!ok)
      fails++;
  };

  std::set<uint16_t> want_body(snake.body().begin(), snake.body().end());
  std::set<uint16_t> got_body(pr.env.body.begin(), pr.env.body.end());
  check(pr.env.w == env.w && pr.env.h == env.h, "dimensions");
  check(pr.env.food == snake.food() || snake_died, "food position");
  check(!snake_died ? got_body == want_body : true, "body cell set");
  check(!snake_died ? pr.env.body[0] == snake.body()[0] : true, "head position");
  if (snake_died)
    check(got_body == want_body, "dead body cell set");
  // walls: equal everywhere except cells the snake covers in the frame
  // (glyphs under the body are unknowable from a single screenshot) and the
  // 1px border (the parser never emits walls there). The expected map starts
  // from the LIVE panel words — gnawed holes the snake made along the way
  // are real black cells now.
  std::vector<bool> covered((size_t) env.w * env.h, false);
  for (uint16_t idx : snake.body())
    covered[idx] = true;
  std::vector<uint16_t> expect_bg = live_words(panel);
  for (int y = 0; y < env.h; y++)
    for (int x = 0; x < env.w; x++)
      if (covered[(size_t) y * env.w + x] || x == 0 || x == env.w - 1 || y == 0 || y == env.h - 1)
        expect_bg[(size_t) y * env.w + x] = 0;
  check(pr.env.bg == expect_bg, "glyph map outside the snake");
  if (!pr.ordering_exact)
    std::printf("  note: body self-touches — ordering approximate (expected, set is exact)\n");

  if (fails == 0) {
    std::printf("selftest: ALL PASS (%d ticks, %s)\n", ticks, snake_died ? "snake died mid-run" : "alive");
    return 0;
  }
  std::printf("selftest: %d FAILURES\n", fails);
  return 1;
}

int cmd_synth(const std::vector<std::string> &args) {
  std::string out = "env.txt";
  unsigned seed = 12345;
  int walls = 12;
  for (size_t i = 0; i < args.size(); i++) {
    if (args[i] == "--out" && i + 1 < args.size())
      out = args[++i];
    else if (args[i] == "--seed" && i + 1 < args.size())
      seed = (unsigned) std::atoi(args[++i].c_str());
    else if (args[i] == "--walls" && i + 1 < args.size())
      walls = std::atoi(args[++i].c_str());
    else
      die("synth: unknown argument: " + args[i]);
  }
  SnakeEnv env = synth_env(128, 64, seed, walls);
  std::string err;
  if (!env.save(out, &err))
    die("synth: " + err);
  std::printf("synth env: %s (seed %u, %d%% walls, len %zu)\n", out.c_str(), seed, walls,
              env.body.size());
  return 0;
}

int cmd_help() {
  std::printf(
      "snake_sim — host simulator for the weather_station snake (real component code)\n\n"
      "usage:\n"
      "  snake_sim capture --url http://<device>:8080/screenshot [--out env.txt]\n"
      "                    [--frames 1|2] [--delay-ms 300]\n"
      "  snake_sim capture --file frame.png [--file frame2.png] [--out env.txt]\n"
      "  snake_sim run --env env.txt [--steps 2000] [--speed 50] [--growth 1]\n"
      "                [--ascii-every N] [--dump-frame out.png] [--fresh]\n"
      "                [--head X,Y] [--len N] [--food X,Y]\n"
      "  snake_sim bench --env env.txt [--episodes 100] [--speed 50] [--growth 1]\n"
      "                  [--max-steps 20000]\n"
      "  snake_sim synth [--out env.txt] [--seed 12345] [--walls 12]\n"
      "  snake_sim selftest [--seed 12345] [--ticks 300]\n\n"
      "device side: Screensaver Mode = snake, Snake Color = sim, no precipitation,\n"
      "normal brightness (not extra-dim). Seed runs with SNAKE_SIM_SEED=<n>.\n");
  return 0;
}

}  // namespace

int main(int argc, char **argv) {
  if (argc < 2)
    return cmd_help();
  std::string cmd = argv[1];
  std::vector<std::string> args(argv + 2, argv + argc);
  const char *seed_env = std::getenv("SNAKE_SIM_SEED");
  unsigned seed = (seed_env != nullptr) ? (unsigned) std::atoi(seed_env)
                                        : (unsigned) std::time(nullptr);
  std::srand(seed);
  if (cmd == "capture")
    return cmd_capture(args);
  if (cmd == "run")
    return cmd_run(args);
  if (cmd == "bench")
    return cmd_bench(args);
  if (cmd == "synth")
    return cmd_synth(args);
  if (cmd == "selftest")
    return cmd_selftest(args);
  return cmd_help();
}

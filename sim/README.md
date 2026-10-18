# snake_sim — host-side snake simulator

Runs the REAL weather_station snake code (`ws_snake.cpp`, `ws_snake_ai.cpp`,
`ws_core.cpp`, `ws_destruction.cpp` from `../components/weather_station/`) on
the host against mock ESPHome headers (`esphome/` in this dir — the only seam:
`ESP_LOG*` → stderr, `millis()` → virtual clock, `alloc_big` → malloc,
`display::Display` → host framebuffer). No component logic is duplicated. The
snake talks to the real `Panel` loaded with the glyph map via the real
`copy_snapshot()`, so the glyph-aware AI reads `panel_->bg_word()` identically
on device and in sim; gnawed holes behave identically too — a real
`DestructionTracker` heals them in virtual time, and run/bench frames plus
ASCII dumps composite the LIVE panel words so the holes show.

## Build

    cd sim && make          # g++ -std=c++17, zero deps

## Device setup (for capture)

- `Screensaver Mode` = `snake`
- `Snake Color` = `sim` (flat magenta body + bright magenta head — unique
  RGB565 words; rainbow/gray are NOT parseable, colors collide with glyphs)
- No precipitation/water overlays (their pixels would count as walls)
- Normal brightness (not extra-dim); breakout/snake-gnaw holes are fine
  (black = free)

Classification note: NO sky heuristics at all — the 1px panel border is never
a wall (the whole sky overlay — sun, moon, horizon markers — lives on the
perimeter and the snake never interacts with it); snake/food cells on the
border still classify. Accepted side effect: edge pixels of glyphs touching
the border (clock top, right-aligned widgets, custom text bottom) are dropped
from the wall map too.

## Typical workflow

    # 1. Freeze the environment: device -> env file (+ ASCII dump)
    ./snake_sim capture --url http://192.168.88.95:8080/screenshot --out env.txt
    #    --frames 2 --delay-ms 300 : wall set = union over frames (recovers
    #    glyphs the snake currently covers). Or local PNGs:
    ./snake_sim capture --file a.png [--file b.png] --out env.txt

    # 2. Continue the captured snake in virtual time (event log: EAT/DEATH)
    ./snake_sim run --env env.txt --steps 5000
    #    --fresh          ignore captured state, spawn a new random snake
    #    --log-every N    per-tick head trace (default: events only)
    #    --ascii-every N  ASCII frame every N ticks
    #    --dump-frame out.png  composite frame in the DEVICE png format
    #    --speed / --growth   entity overrides

    # 2b. Scripted runs "on words": terrain-only env (capture with the
    # screensaver off — no snake/food in the screenshot), then place the
    # snake and food explicitly
    ./snake_sim run --env terrain.txt --head 20,10 --len 25 --food 100,50 --steps 3000
    #    --head X,Y   head position (default: random free cell)
    #    --len N      body = self-avoiding random walk from the head, skipping
    #                 glyphs; shorter result => warning (walls in the way)
    #    --food X,Y   anywhere, glyphs allowed (a note is printed); default:
    #                 random cell off the body
    #    omit --head/--len/--food to keep the captured state

    # 3. Baseline metric: random-spawn episodes on the captured glyph map
    ./snake_sim bench --env env.txt --episodes 300
    #    reports eats avg/median/p90/max and deaths by reason (wall/self)
    #    — this is the number to beat when improving the AI

    # 4. Parser/codec regression (no device needed)
    ./snake_sim selftest --seed 7 --ticks 3000

Determinism: `SNAKE_SIM_SEED=<n>` fixes `std::rand` (default: time). Same seed
+ same env = identical run.

## Output interpretation

- `run`: `EAT` lines track score/length/new food; `DEATH (wall|self)` prints
  the frozen-board ASCII. Deaths by `self` = the AI got the snake sealed —
  with the terrain-aware AI (glyph avoidance, minimal-breach gnawing,
  tail-safety gate, honest ring unwind) this is rare and legitimate: a coiled
  snake never gnaws while unwinding, it fills its free pocket and dies if it
  runs out of space. On the historical plain-BFS placeholder self-seal was
  the main weakness (263/300 bench deaths).
- Gnawed glyphs: the snake destroys pixels it crawls through when terrain
  blocks the path (minimal breach — watch `walls:` counts drop between a
  `capture` of the pristine panel and the run's `--dump-frame`); holes heal
  in virtual time (10 s default, like the device).
- `capture` warnings: `body path self-touches` — the segment ORDER is a DFS
  guess (tail approximate), the occupied cell set is always exact.
- Virtual time: one render tick = 20 ms (the device's overlay cadence); the
  15 s death hold passes instantly; step pacing is the real component's.
- Bench cost: every tick does the full AI search + a frame composite, and
  episodes no longer die early — a 300-episode × 20000-step run takes
  minutes. Scale `--episodes`/`--max-steps` down (e.g. 100 × 5000) for quick
  iterations.

## Limitations (single-frame reconstruction)

- Cells under the snake body are unknowable -> stored free (`--frames 2`
  recovers most).
- The death overlay text (custom-text widgets) appears as glyph walls in a
  death snapshot.
- Captured food/head are exact; score/best are NOT (not on the panel).

# Weather Station (ESPHome)

LED panel clock and weather station running on ESP32-S3 with ESPHome, LVGL, and a 128x64 HUB75 LED panel. Data source is Home Assistant via the ESPHome native API.

Based on an earlier [Python/Raspberry Pi implementation](https://github.com/alexbilevskiy/weather-station), rebuilt from scratch for ESPHome with LVGL for UI rendering and a custom C++ component for particle/sky-arc graphics.

## Hardware

| Component | Details |
|-----------|---------|
| MCU | ESP32-S3 with octal PSRAM (80MHz) |
| Display | 128x64 HUB75 LED panel, 1/32 scan (5 address lines) |
| Framework | ESP-IDF |
| Onboard RGB LED | WS2812 (GPIO48) |
| TX indicator LED | GPIO43 (inverted) |
| Status LED | GPIO44 (inverted) |
| ALS sensor | None onboard — ambient lux received via UDP packet_transport from the `presence-bedroom` device (BH1750) |

### HUB75 pin mapping

| Signal | GPIO | Signal | GPIO |
|--------|------|--------|------|
| R1 | GPIO4 | R2 | GPIO6 |
| G1 | GPIO1 | G2 | GPIO2 |
| B1 | GPIO5 | B2 | GPIO7 |
| A | GPIO15 | B | GPIO41 |
| C | GPIO16 | D | GPIO40 |
| E | GPIO42 | LAT | GPIO39 |
| OE | GPIO18 | CLK | GPIO17 |

## Software Architecture

Two layers work together:

1. **LVGL widgets** (YAML-defined) — labels and images for all text and icon rendering. Positions are hardcoded, no runtime layout engine. LVGL re-renders only when widgets refresh (~2 full renders/s: 1s clock tick, 5s data ticks).
2. **C++ `weather_station` component** — holds stateful logic for precipitation particles and sun/moon arc positions. It draws overlay pixels **directly into the HUB75 framebuffer** (bypassing LVGL), paced at a 20ms tick inside its own `loop()`.

This split keeps the component LVGL-agnostic in the sense that it only talks to `display::Display` (never to the LVGL API). The overlay drawing path does not go through LVGL at all — LVGL never sees the particles, so they never trigger invalidations.

### Rendering pipeline

- LVGL renders the static UI when widgets are invalidated (~2 times/s). The ESPHome main loop interval is set to 1ms (`App.set_loop_interval(1)` on boot) to minimize sleep overhead.
- The `weather_station` component paces its own 20ms render tick inside `loop()`: compute the new frame, erase only the pixels that truly vanished, draw the new frame. All writes go to the HUB75 framebuffer via `draw_pixels_at()` (1x1 RGB565 words).
- **Background snapshot:** on every LVGL flush (`on_flush_start` → `LV_EVENT_FLUSH_START`, sent immediately before `flush_cb` is called — `lv_refr.c` sends it around the `flush_cb` call), the YAML lambda passes the LVGL draw buffer (`lv_display_get_buf_active()`) to `ws.on_flush_start()`. The component copies it row-by-row (stride-aware, RGB565) into a background snapshot. `full_refresh: true` (single full-size buffer, FULL render mode) makes the buffer a persistent full-screen composited frame: only dirty areas are re-rendered into it, but the buffer always holds the complete frame — exactly what the HUB75 framebuffer holds before overlay drawing. A size guard rejects any snapshot whose dimensions don't match the panel (would be a partial-area render — copying it would corrupt the snapshot).
- **Overlay baked into the flush (no blink):** the flush writes the UI frame into the panel, which would visibly blink for up to one 20ms tick until the overlay redrew itself. Fixed by drawing the overlay pixels **into the LVGL draw buffer** in `on_flush_start` (after the snapshot copy): the buffer already holds the rendered UI and is about to be copied to the panel, so the flush carries the complete frame (UI + overlay) in one pass. The panel never shows a frame without the overlay. Since LVGL only re-renders dirty areas, leftover overlay pixels would be baked into the buffer forever — `on_flush_finish` (`LV_EVENT_FLUSH_FINISH`, immediately after `flush_cb` returns) erases them by restoring the background snapshot words, so the buffer is a clean UI frame again for the next snapshot copy. This also works when a refresh cycle flushes multiple dirty areas (each flush pair is self-contained: copy → bake overlay → flush → erase). In breakout mode `on_flush_start` re-applies the destruction bitmap to both the fresh snapshot and the buffer, so the flush carries the holes too.
- **Erase:** each particle's previous position is restored by writing the background snapshot word back — byte-for-byte the same RGB565 word, through the same `draw_pixels_at()` conversion path, so it reproduces the exact pixel that LVGL composited there (including glyphs under the particle). This is what makes the overlay artifact-free.
- **Draw-before-erase, per-frame liveness (no per-frame flicker):** the HUB75 framebuffer is scanned by DMA continuously (single-buffer mode, no vsync). The original tick order — erase the whole previous frame, then draw the new one — left a 0-1 scan-frame window where every overlay pixel was off before being redrawn moments later in the same tick; the scanning DMA picked that up as a faint whole-overlay flicker at the 20ms cadence (the sky arc made it constant, the clock — drawn by LVGL — was unaffected). Fixed in `render_()`: the new frame is computed first, its cells are marked in a packed 1-bit-per-cell liveness bitmap (`frame_seen_`, ~1 KB, same storage style as the breakout destruction bitmap; marks set before the erase pass and cleared after it — the same cell list marks and clears, so the bitmap is all-zero at every tick start), and the erase pass only restores pixels that truly vanished; pixels present in both frames are overwritten in place by the draw pass (off window: zero). The fresh-pixel draw runs after the erase pass so a pixel reused by two different overlay layers in one tick always ends up with the fresh color. If whole-overlay flicker at the 20ms cadence ever resurfaces, the cause is in the code/implementation, not the driver or brightness path — the main suspect is the LVGL full-frame flush rewriting the DMA framebuffer mid-scan (~2x/s).

**Memory note:** the component's big scratch buffers (background snapshot `bg_` 16 KB, water CA `water_`/`water_next_` 2 × 8 KB, snake AI scratch ~11 KB, both destruction/liveness bitmaps 1 KB each — ~45 KB total at 128x64) are allocated via `alloc_big()` (ws_core.cpp), which prefers PSRAM (`heap_caps_malloc(MALLOC_CAP_SPIRAM)`) and falls back to the default heap. The snake BFS scratch went through three revisions: byte-per-cell arrays + parent map (48 KB), the packed optimization (1-bit occupancy + 1-bit visited + a 512-entry ring queue holding only the live BFS wave layers, ~3 KB), a regression to 49 KB when the snake AI was removed (uint16 dist map + a 16384-entry linear queue — the AI rewrite discarded the packing), and the current form which restores the packed/ring approach: 1-bit occupancy, 1-bit per-search visited map, a 1024-entry ring queue — the BFS level of the first discovery of each head-neighbor replaces the dist map (a cell's first discovery level IS its BFS distance, so the returned step and tie-breaks are identical), ~4 KB total. The terrain-aware AI rewrite (2026-10) kept the packing and grew the scratch to ~8 KB: the ring queue went 1024 → 2048 entries (tier floods enqueue their whole glyph seed set), and a 1024-entry glyph seed list was added for the tier planner — still no distance map (the planner ranks only the four head-neighbor candidates, recording their cost at first discovery). The serpentarium + perf round (2026-10) grew it to ~11 KB with a parallel per-entry `uint8` y array for the ring queue: the flood loops decode cells division-free (`x = idx − y·w`, one multiply — Xtensa has no hardware divider, and the floods are the AI hot path), and snake bodies are pre-marked into the visited map at each flood start so the inner loop drops the occupancy test. The `psram:` block in the YAML is currently commented out: with `runtime_stats:` disabled the device boots and runs with all scratch buffers in the internal heap via the malloc fallback (`Heap Min Free` watermark ~8 KB; with `runtime_stats:` enabled it was 468 B — `USE_RUNTIME_STATS` adds a ~48 B stats struct to every heap-allocated Component object, ~70 components ≈ 3.5 KB, plus per-interval logging churn). During bring-up of the liveness bitmap, three successive allocation sizes (16 KB stamps, 8 KB byte-per-cell, then even the 1 KB packed bitmap) aborted in `setup()` with `std::bad_alloc` (which aborts under `-fno-exceptions`) — that was real internal-heap pressure, and the packed 1-bit liveness bitmap is the largest form that fits without PSRAM; only the PSRAM-init crash was later attributed to a glitched build. These are cold-path buffers (touched a few thousand times per second at most — PSRAM at 80 MHz octal has bandwidth to spare); the hot paths are unaffected: the HUB75 DMA framebuffer stays in internal RAM (`HUB75_EXTERNAL_FRAMEBUFFERS` defaults to 0 on S3 in esphome builds) and the LVGL draw buffer allocation is unchanged, so panel scan timing and flicker behavior are not touched by this.
- Before the first snapshot arrives (`bg_valid_ == false`), only drawing happens (no erase) — the HUB75 buffer is zeroed (black) at boot, so this is visually identical.
- Labels are refreshed on two intervals: 1s for time-sensitive widgets (clock, date, temp outside blinking, FPS display), 5s for the rest.
- A 30s interval updates brightness based on time-of-day and sun position.

### Display configuration

The HUB75 display is configured with `update_interval: never` and `auto_clear_enabled: false` — LVGL manages all screen updates. `buffer_size: 100%` + `full_refresh: true` (single full-size buffer, FULL render mode) is required by the overlay architecture: the buffer is a persistent full-screen composited frame that `weather_station` copies as its background snapshot. Note: PARTIAL mode (without `full_refresh`) reshapes the buffer to each dirty area (`buf_area = inv_area`, stride per-area in lv_refr.c), so the buffer is NOT an accumulated frame there — this was the cause of a corrupted-snapshot bug (screen-wide garbage, particle erosion, "jumping" widgets) that `full_refresh: true` fixed.

## File Structure

```
/opt/src/esphome/
├── weather-station.yaml           # main ESPHome config
├── weather-station.md             # this document
├── fonts/
│   ├── win_crox5h.bdf             # clock font (18px, proportional)
│   ├── helvR08.bdf                # regular font (8px, proportional)
│   ├── b10.bdf                    # small font (10px, monospace)
│   └── (other unused fonts)
├── icons/
│   └── (27 PNG icons, 8x8, Yandex weather icon set)
├── components/
│   └── weather_station/
│       ├── __init__.py            # config schema + codegen
│       ├── weather_station.h      # facade WeatherStation (Component): public API, render orchestration
│       ├── weather_station.cpp    # facade: setup/loop/flush hooks, mode switch glue, status slot
│       ├── ws_core.h/.cpp         # shared types (Pixel, Particle, Ball, ...), helpers, Panel (bg snapshot + raw drawing)
│       ├── ws_screenshot.h/.cpp   # HTTP screenshot server: panel composite (bg snapshot + overlay) as PNG
│       ├── ws_sky.h/.cpp          # sun/moon arc (SkyLayer)
│       ├── ws_precip.h/.cpp       # precipitation particles + water CA (PrecipLayer)
│       ├── ws_balls.h/.cpp        # bouncing balls / breakout / pixel bounce (BallLayer)
│       ├── ws_destruction.h/.cpp  # breakout holes (DestructionTracker)
│       ├── ws_snake.h/.cpp         # snake screensaver + serpentarium (SnakeLayer): per-snake state (SnakeUnit), lifecycle, render, death/respawn (endless), spawn rules, gnawing
│       └── ws_snake_ai.cpp         # snake AI: tier planner (glyph avoidance / minimal gnaw), tail-safety gate, ring unwind; all snake bodies are walls (same class, second TU)
└── sim/                           # host-side snake simulator (NOT part of the firmware build)
    ├── Makefile                   # g++ -std=c++17; builds snake_sim from the real ws_* TUs
    ├── esphome/                   # mock ESPHome headers (log.h, component.h, display.h) — the only seam
    ├── png.h/.cpp                 # PNG codec for the device screenshot format (stored-deflate, filter None)
    ├── env.h/.cpp                 # SnakeEnv: glyph map + snake/food state, text save/load
    ├── parse.h/.cpp               # screenshot classification (exact RGB565 word matching)
    └── sim_main.cpp               # CLI: capture / run / bench / synth / selftest
```

### Host Simulator (sim/)

A host-side debugging environment for the snake AI. It compiles the REAL component TUs (`ws_snake.cpp`, `ws_snake_ai.cpp`, `ws_core.cpp`, `ws_destruction.cpp`) against mock ESPHome headers (`sim/esphome/` — the only seam: `ESP_LOG*` → stderr, `millis()` → virtual clock, `alloc_big` → malloc via the existing `USE_ESP32` guard, `display::Display` → a host framebuffer). No component logic is duplicated; the snake talks to the real `Panel`, loaded with the glyph map through the real `copy_snapshot()` — the glyph-aware AI reads `panel_->bg_word()` identically on device and in sim, and gnawed holes behave identically too (a real `DestructionTracker` heals them in virtual time; run/bench frames and ASCII dumps composite the LIVE panel words, so holes show).

Workflow:
1. **Device**: set `Screensaver Mode` = `snake`, `Snake Color` = `sim`, no precipitation, normal brightness (not extra-dim). Breakout holes are fine (black = free).
2. **`snake_sim capture --url http://<device>:8080/screenshot --out env.txt`** — fetches one screenshot (or `--frames 2` with a delay: the wall set becomes the union over frames, recovering glyphs the snake currently covers), classifies pixels by exact RGB565 word match (head 255,0,255 / body 180,0,180 / food 255,0,0 / dead 64,0,0; everything else non-black = glyph wall, EXCEPT the 1px border which is never a wall — the whole sky overlay lives on the perimeter and the snake never interacts with it, so no sky word heuristics at all; accepted side effect: border-touching glyph edge pixels are dropped), validates the body as a connected path from the head, saves the env, prints an ASCII dump. A death snapshot (dark-red body) is detected and reported.
3. **`snake_sim run --env env.txt [--steps N] [--speed S] [--growth G] [--fresh]`** — injects the parsed state into the real `SnakeLayer` (a `SimSnake : SnakeLayer` shim writing the protected `body_`/`occ_`/`food_`; the component itself is untouched), steps it in virtual time (one `update()` per 20 ms virtual tick, matching the device's overlay cadence; the 15 s death hold passes instantly), logs every head move plus EAT/DEATH events, prints ASCII frames (`--ascii-every`), can dump the composite frame as a device-format PNG (`--dump-frame` — re-parseable by `capture --file`, which makes it a parser round-trip test). `--fresh` ignores the injected state and spawns a new random snake (authentic: the device spawns anywhere, ignoring glyphs). With the ram (2026-10) a gnaw stands still for 50 virtual ticks (1 s) before the pixel breaks — visible as a gap in the tick log; `Snake Color = sim` renders no strain waves (flat classification colors).
4. **`snake_sim bench --env env.txt --episodes K`** — random-spawn episodes on the captured glyph map; reports steps/eats averages, death reasons (wall/self). This is the baseline metric for AI improvements (the historical plain-BFS placeholder died of `self`-seal in 263/300 episodes; the terrain-aware AI holds 0). Note: step budgets are tick budgets — with the ram, each gnaw burns 50 ticks standing, so glyph-heavy episodes advance fewer steps per budget than before.
5. **`snake_sim selftest`** — synthetic env (seeded random walls + self-avoiding walk) → run → PNG round-trip → parser comparison (dimensions, food, body set, head, glyph map outside the snake). Deterministic under `SNAKE_SIM_SEED`.

Known limitations (inherent to single-frame reconstruction): cells under the snake body are unknowable and stored as free (two-frame capture recovers most); the body's segment ORDER is a DFS guess — exact unless the path self-touches (the occupied cell set is always exact; a warning is printed); precipitation/water overlays would be classified as walls — capture without them; the death overlay text (rendered by the YAML layer into the custom-text widgets) shows up as glyph walls in a death snapshot; serpentarium scenes are not parseable at all (the parser validates exactly one live head and errors on a live-head + corpse mix) — analyze such screenshots manually.

## Display Layout (128x64)

```
 0 ┌─────────────────────────────────────────────────────────┐
   │ HH:MM                                    21.3°  [icon]°  │
   │                                          (inside) (outside)
   │                                                          │
   │ Sat 24 Aug                  [icon]e18°  [icon]m15°       │
   │                             (forecast1) (forecast2)      │
20 ├─────────────────────────────────────────────────────────┤
   │ 45%                       18°  [icon]d20°                │
   │ (humidity)                (forecast2)                    │
   │                                                          │
   │ 620ppm                            ne 5m/s                │
40 ├─────────────────────────────────────────────────────────┤
   │ (CO2)                           (wind)                   │
   │                                                          │
   │                                                          │
49 ├─────────────────────────────────────────────────────────┤
   │ custom text line 1 (font_small, monospace)               │
   │ custom text line 2                                       │
63 └─────────────────────────────────────────────────────────┘
```

Sun and moon indicators travel along the screen perimeter — upper half when above horizon, lower half when below. Two dim horizon pixels mark the left and right edges of the horizon line (y = 32).

### Widget positions

| Widget | Font | x | y | Align | Content |
|--------|------|---|---|-------|---------|
| clock_label | font_clock (18px) | 1 | -4 | TOP_LEFT | `HH:MM` |
| date_label | font_reg (8px) | 1 | 20 | TOP_LEFT | `Sat 24 Aug` |
| temp_inside_label | font_reg | -1 | 0 | TOP_RIGHT | `21.3°` |
| temp_outside_group | — | -1 | 10 | TOP_RIGHT | flex: [icon, label] |
| forecast_group_1 | — | -1 | 20 | TOP_RIGHT | flex: [icon, label] |
| forecast_group_2 | — | -1 | 30 | TOP_RIGHT | flex: [icon, label] |
| humidity_label | font_reg | 1 | 30 | TOP_LEFT | `45%` |
| co2_label | font_reg | 1 | 40 | TOP_LEFT | `620ppm` |
| wind_label | font_reg | -1 | 40 | TOP_RIGHT | `ne 5m/s` |
| custom_text_line1 | font_small (10px) | 1 | 49 | TOP_LEFT | word-wrapped text |
| custom_text_line2 | font_small | 1 | 54 | TOP_LEFT | word-wrapped text |
| fps_label | font_small (10px) | 1 | 49 | TOP_LEFT | `L:60 I:50` (replaces custom text when FPS mode on) |

Particle/sky overlay pixels are drawn by the `weather_station` component directly into the HUB75 framebuffer (no LVGL widget involved).

Right-aligned icon+label pairs use LVGL flex containers (`width: SIZE_CONTENT`, `flex_flow: row`, `pad_column: 1px`) that auto-pack the icon to the left of the label with a 1px gap. When label text changes width, the container auto-resizes and stays anchored to the right edge.

### Fonts

| Font ID | File | Size | Type | Glyph width | Usage |
|---------|------|------|------|-------------|-------|
| font_clock | win_crox5h.bdf | 18px | Proportional | digit=13, colon=6 | Clock display |
| font_reg | helvR08.bdf | 8px | Proportional | digit=6, colon=3, `1`=4 | All weather labels |
| font_small | b10.bdf | 10px | Monospace | 5px (all chars) | Custom text |

The clock font (`win_crox5h.bdf`) required a charset fix: the original `CHARSET_REGISTRY "RAWIN"` / `CHARSET_ENCODING "R"` was unrecognized by FreeType. Changed to `ISO10646` / `1` to match the other BDF fonts. Without this fix, FreeType returned `char_index=0` for all codepoints, causing an empty glyph set and a crash in `Font::find_glyph()`.

The small font (`b10.bdf`) includes Latin, Greek, and Cyrillic glyphsets for international text support in the custom text feature.

## Features

### Clock and Date

LVGL label widgets with built-in time formatting. Synchronized from Home Assistant time (`platform: homeassistant`). Clock shows `HH:MM`, date shows abbreviated weekday, day, and month (`Sat 24 Aug`).

Refreshed every 1 second.

### Temperature — Inside

Displays indoor temperature from an HA sensor, formatted as `21.3°` (one decimal place). Right-aligned at top.

### Temperature — Outside (blinking)

Alternates between two data sources every 5 seconds:
- **Seconds 5-9 of each 10-second cycle**: measured temperature from outdoor sensor (bright cyan `#146E6E`)
- **Seconds 0-4**: forecast-provided temperature from Yandex Weather (dim cyan `#0A3C3C`)

Shows a weather icon (current conditions) to the left of the temperature, packed in a flex container.

Refreshed every 1 second (needs second-precision for the blink timing).

### CO2

Indoor CO2 level in ppm, formatted as `620ppm`. Left-aligned.

### Humidity

Indoor humidity percentage, formatted as `45%`. Left-aligned.

### Wind

Wind direction and speed, formatted as `ne 5m/s`. Direction is derived from bearing degrees via a switch statement (0=calm, 45=ne, 90=e, 135=se, 180=s, 225=sw, 270=w, 315=nw, 360=n). Unknown bearings show `?`. Speed comes from `sensor.wind_speed` — the same source the particle wind drift uses, so the label and the rain always agree. Right-aligned.

### Forecast

Two forecast rows, each showing a period letter, temperature, and weather icon:
- Period: `m` (morning, 6-12h), `d` (day, 12-18h), `e` (evening, 18h+), `n` (night, 0-6h)
- Format: `e18°` with icon to the left

Forecast data is flattened into individual HA template sensors (`forecast_temp_1/2`, `forecast_icon_1/2`, `forecast_period_1/2`) because HA's ESPHome integration serializes array attributes as Python `repr()` strings (not valid JSON), making on-device parsing impractical.

### Custom Text

User-defined text displayed at the bottom of the panel in the monospace small font (5px/char, 25 chars/line). If text exceeds 25 characters, it splits at the last space before the cutoff and renders on two lines. UTF-8 aware character counting. If no space is found, hard-cuts at 25 characters.

Input via a template text entity (`Custom text`) exposed to Home Assistant. Text is cleared (not hidden) when empty or in extra-dim mode to avoid redraw artifacts.

### FPS Monitor

Real-time FPS display showing two metrics, toggled via a `Show FPS` switch entity exposed to Home Assistant:

| Metric | Label | Source | Measurement |
|--------|-------|--------|-------------|
| LVGL render rate | `L` | `on_render_ready` trigger (`LV_EVENT_RENDER_READY`) | Counts real render cycles per second (~2 when idle: 1s clock + 5s data ticks). Note: `on_draw_end` (`LV_EVENT_REFR_READY`) fires every 16ms refr-timer cycle even with nothing rendered, so it is NOT used for this metric. |
| Overlay render rate | `I` | `weather_station` 20ms render tick | EMA of `1000/delta_ms` between component render ticks (exposed via `get_render_fps()`) |

When FPS mode is on, the custom text widgets are hidden and replaced by the FPS label at the same position (y=49). FPS is also logged at INFO level every second. FPS label remains visible in extra-dim mode.

`L` shows how often LVGL actually re-renders the UI (it should sit at ~2; spikes when widgets change rapidly). `I` shows the real execution rate of the 20ms overlay render tick, revealing delays from WiFi, API traffic, or particle system load.

### Precipitation Particles

Animated particle system drawn by the component directly into the HUB75 framebuffer (overlay layer above LVGL's output). Supports three precipitation types:

| Type | Code | Speed | Color |
|------|------|-------|-------|
| Rain | 1 | 100 px/s | Blue range (g: 100-150, b: 200-255) |
| Wet snow | 2 | Mixed (rain=100, snow=25 px/s) | Gray range (100-150 per channel) |
| Snow | 3 | 15 px/s | White range (50-255, equal RGB) |

Wet snow spawns a random mix of rain and wet snow particles per drop.

**Particle physics:**
- Spawn rate: `max_drops = panel_height * strength * 0.5`, spawn interval = `panel_height / (max_drops * spawn_speed)`
- Wind drift: quadratic — `ratio = (min(wind, 9) / 9)^2` px sideways per px fallen (45° at 9 m/s, clamped above; e.g. 3 m/s → ~7 px over the full panel height). Applied to rain and wet-snow rain drops; snow uses a random ±1 px walk and is unaffected by wind
- Each particle has an independent timer that advances by `distance * delay_ms` (not snapped to current time) to prevent lockstep/waves from variable loop frequency
- Particles wrap horizontally around the panel
- Particles are removed when they pass the bottom edge

**Data sources:**
- Real weather: `sensor.precipitation_type`, `sensor.precipitation_strength`, `sensor.wind_speed` from HA
- Simulation overrides: template select/number entities allow testing without real weather data

The `precip_active_` flag resets the spawn timer when precipitation starts, preventing a stale timer from spawning all particles at once.

Overlay updates at 20ms (50 FPS), paced inside the component's own `loop()` (main loop runs at 1ms). Each tick: erase previous overlay pixels from the background snapshot, advance particle state, draw new pixels via `display->draw_pixels_at()`. Background snapshot is synced from the LVGL draw buffer on every real render (`on_render_ready`).

#### Rain accumulation (water CA)

Optional (`Rain Accumulation` switch, `RESTORE_DEFAULT_ON`, default on): rain drops no longer fly over the UI — they land on glyphs, pool on top and drip off the edges. Snow and wet-snow flakes always pass over as before; only `rain` drops (including the rain half of `wet_snow` mixing) interact with surfaces.

**Two layers:**
1. **Airborne drops** — the existing `Particle` system (speed, wind drift, timers unchanged). Added: a landing scan. After the wind drift is applied to `x`, the drop's vertical path (`y+1 .. y+distance` at the new column) is scanned: the first cell with a non-zero `bg_` word (glyph) or a non-zero water depth (existing puddle) ends the drop — it deposits 64–96 water units (random) into the water CA and is removed. Deposits climb up from the landing cell to the first air cell so water never sits inside a glyph (covers drops drifted into a glyph's side). With `bg_valid_ == false` or the switch off, drops pass through exactly as before.
2. **Deposited water** — a cellular automaton on the 128x64 grid, one `uint8_t` depth per cell (0–255), double buffered (`water_`/`water_next_`, 16 KB internal RAM total, 2 × 8 KB). One tick per 20ms render, rules read the previous buffer and write the new one, so every unit of water moves at most one cell per tick and overflow waves crawl along a glyph's top row instead of teleporting.

**CA rules (top to bottom scan):**
- **Bottom row is a drain** — water reaching it disappears (keeps the custom text area clean).
- **Fall** — free cell below: transfer 1 cell/tick (~50 px/s, slower than the 100 px/s airborne rain so drips read as drips). Falling water is pushed one cell downwind with probability `horizontal_ratio` (the same quadratic wind curve as the drops).
- **Spread** — solid or full cell below (resting on a glyph): cells above `WATER_SPREAD_THRESHOLD` (96) overflow sideways to the neighbor with the least water (windward side first, random order when calm), transferring up to half the excess capped at `WATER_SPREAD_MAX` (64), guarded by `WATER_SURFACE_TENSION` (8). The wave propagates ~1 cell/tick along the glyph's top row until it reaches an edge cell whose below is free — there it becomes falling water and drips off, cascading onto whatever is underneath (e.g. clock → date label → bottom).
- **Evaporate** — every cell loses 1 unit per tick with p = 1/16: puddles dry out over tens of seconds after the rain stops.

**Rendering:** cells with depth ≥ `WATER_DRAW_MIN` (32) are pushed into `pixels_` (before airborne drops and balls, so those win on shared pixels) with a depth-mapped rain-blue color: dim film at low depth → bright drop at 255 (g 80–150, b 180–255, matching the rain palette). The draw threshold also bounds the number of `draw_pixels_at` calls per tick.

**Tunables** (constants at the top of `ws_precip.cpp`): `WATER_DEPOSIT_MIN/MAX` 64/96, `WATER_SPREAD_THRESHOLD` 96, `WATER_SPREAD_MAX` 64, `WATER_SURFACE_TENSION` 8, `WATER_DRAW_MIN` 32, `WATER_EVAP_DIV` 16.

**Integration:** no changes to the flush path — water pixels are regular overlay pixels in `prev_pixels_`, so the bake/erase/restore machinery works unchanged. Breakout holes are already zeroed in `bg_`, so drops and water pass through holes and settle only on live glyphs. Widget text changes take effect within 1s (snapshot refresh); water stranded in mid-air simply falls. Switching the feature off drains the CA (no stale water on re-enable).

#### Performance profile and optimization history

**Original canvas approach (replaced).** Measured with `runtime_stats:` (per-component loop times): the canvas-driven render path cost ~35ms per LVGL frame during precipitation (~26-29 effective FPS). Every `lv_canvas_set_px`/`lv_canvas.fill` call invalidates the whole full-screen canvas (`lv_obj_invalidate` inside lv_canvas.c, per LVGL docs "this function invalidates the canvas object every time"), so each 20ms tick forced a full-frame LVGL software render (background + all labels + ARGB8888 canvas alpha blend) plus the HUB75 per-pixel bit-plane scatter. This was the single dominant cost of the whole device (~92% of main-loop active time).

**Current approach: direct-to-framebuffer overlay with LVGL-buffer background snapshot.** The key insight that unlocked it: with `full_refresh: true` (single full-size buffer, FULL render mode) the LVGL draw buffer is a persistent full-screen composited frame — dirty areas are re-rendered into it at screen coordinates, and the whole buffer is flushed each cycle. After a real render, `lv_display_get_buf_active()` holds the complete UI frame *without* overlay pixels (LVGL never saw them). Copying it (16 KiB RGB565) into the component's background snapshot provides the exact composited color under every particle — the piece both earlier attempts were missing. The snapshot is taken in `on_render_ready` (`LV_EVENT_RENDER_READY`, fired only when something was actually rendered — unlike `LV_EVENT_REFR_READY`, which fires every 16ms refr-timer cycle regardless), and the current overlay pixels are redrawn on top (the flush overwrote them).

**First attempt of this approach was corrupted (fixed):** without `full_refresh`, PARTIAL render mode reshapes the draw buffer to each dirty area (`buf_area = inv_area`, area-sized stride, lv_refr.c:868-872), so the buffer held the last rendered *strip*, not an accumulated frame. The snapshot copy was garbage across the whole panel: screen-wide glitch pixels, particle erosion restored wrong colors, "jumping" widgets (ghost pixels over labels). Fixed by switching to `full_refresh: true` and adding a w/h guard in the snapshot copy path (now `on_flush_start()`) that invalidates the snapshot on any non-full-screen frame.

Result: LVGL renders ~2 times/s (≈18ms full-frame render+flush each) instead of 50 times/s (≈34ms each); the `lvgl` runtime avg drops from ~34.6ms to fractions of a millisecond. Overlay rendering costs ~150 `draw_pixels_at` calls per 20ms tick (sub-millisecond) — and since the serpentarium perf round the erase and draw passes are run-batched: consecutive same-row pixels go out in one call each (`Panel::draw_pixels_raw`, ~1000-3000 per-pixel driver calls per tick at 5 snakes reduced to ~100-400; the iteration order is unchanged, so duplicate cells still resolve last-write-wins). Particle animation runs at a steady 50 FPS. Cost: +16 KiB internal RAM for the snapshot, −32 KiB ARGB8888 canvas buffer, full-frame flush only ~2 times/s.

**Status: verified on hardware (2026-09-18), accepted as the final architecture.** No screen-wide glitches, no particle erosion, no widget ghosting; particles render cleanly over labels and custom text. This closes the FPS investigation — earlier failed attempts and the corrupted first iteration are kept below for history only.

**Earlier failed attempts (kept for history):**

1. **Partial invalidation via direct canvas buffer writes** — wrote ARGB8888 pixels straight into the canvas draw buffer (`lv_canvas_get_draw_buf()`) bypassing the invalidating `lv_canvas_set_px`, then invalidated only dirty row bands via `lv_obj_invalidate_area()`. Result: no FPS gain with precipitation (rain spreads over most of the 64 rows within a second, so the ">50% rows dirty → full-screen fallback" branch fired nearly every tick) plus visual artifacts (stale vertical lines: the prev-pixel snapshot was taken at the component's 1kHz loop rate, not at the 20ms draw tick, so most drawn pixels were never erased). Clean 50 FPS without precipitation confirmed the mechanism itself works. Reverted.
2. **Direct-to-panel drawing without a snapshot** — drew/erased particles straight into the HUB75 framebuffer via `matrix.draw_pixel_at()`, redrawing after `on_draw_end`. Result: stable 50 FPS, but severe artifacts: erasing a moved particle blanks the pixel it crossed over a widget glyph, and widgets don't re-render until their 1s/5s tick — particles "erode" labels pixel-by-pixel. The current approach fixes exactly this by restoring erased pixels from the background snapshot. Superseded.

Also rejected by analysis (not tested): particles as individual LVGL widgets — LVGL's invalid-area buffer is 32 entries (`LV_INV_BUF_SIZE`); the 33rd area resets to a full-screen invalidation, and 40-74 particles × old+new positions overflow it every refresh. Strictly worse than the canvas.

Rejected by research (not tested): RGB565A8 canvas format (ESPHome canvas codegen only supports ARGB8888-transparent / RGB565-opaque, and it would still cost a full blend + scatter per tick); LVGL SW-draw asm optimizations (LVGL 9.5 has no Xtensa/ESP32-S3 asm paths — only NEON/Helium/RISC-V); an esp-hub75 framebuffer readback API (unnecessary — the LVGL buffer is readable via public API); PPA (LVGL 9.5 supports it on ESP32-P4 only). Note: `full_refresh: true` was initially marked as unnecessary based on a wrong assumption that a PARTIAL-mode full-size buffer accumulates the frame — it turned out to be required (see the corrupted-snapshot fix above).

Accepted micro-optimizations (kept): `byte_order: little_endian` on the `lvgl:` block (skips the per-frame RGB565 byte swap; colors verified correct, no measurable FPS gain) and the brightness write action hiding/showing widgets only on extra-dim transitions, plus the auto-brightness feedback call skipping publication when the computed brightness is unchanged.

`bit_depth: 6` on the hub75 display was also tested (slight FPS gain, under 2) but garbles colors on this panel and was reverted.

### Screensaver — Bouncing Balls

Screensaver overlay drawn in the same direct-to-framebuffer path as precipitation: square balls bouncing inside the free screen space (areas not covered by any widget). Enabled via the `Screensaver Mode` select (`none` / `bouncing balls` / `breakout` / `pixel bounce` / `snake` / `serpentarium`, restored after reboot).

**Free space computation:** the YAML layer (1s interval) reads every `main_page` widget's bounding box via `lv_obj_get_coords()` (all of them are non-compound LVGL types, so `id(x)` is a raw `lv_obj_t*`), skips widgets carrying `LV_OBJ_FLAG_HIDDEN`, and pushes the rects to the component: `clear_exclusion_rects()` → `add_exclusion_rect()` → `commit_exclusion_rects()`. The component stays LVGL-agnostic — it only sees rectangles. `add_exclusion_rect()` expands each rect by a 1px margin (balls don't hug glyph edges) and clamps it to the panel; collapsed rects (e.g. emptied custom-text labels) block nothing. Rects are pushed every second regardless of mode, so label resizes (blinking outside temp, forecast changes, custom text edits) are tracked within 1s. Hidden widgets are skipped, so in extra-dim mode almost the whole panel is free (only the clock area stays excluded); fps_label is included when visible.

**Motion:** each ball is an N×N sprite (N randomized per ball in [size min, size max], clamped to 1-5) with float position and velocity (px/s). The 20ms overlay tick advances positions in substeps capped at 1px (no tunneling through the 1-2px corridors between widget rows) and resolves axes independently: a blocked axis reflects its velocity component, so balls slide along widget edges. The screen border is a wall. Each wall bounce applies a random ±10° angle jitter to the whole velocity vector (prevents periodic looping trajectories — without it the bounce angle never changes); the reflected component is clamped to point away from the wall (an almost-tangent bounce would otherwise jitter back into it) and the vector is renormalized to the configured speed. Spawn direction avoids near-axis angles (`|vx|, |vy| ≥ 0.25 × speed`) to prevent pure horizontal/vertical ping-pong. Spawn position uses rejection sampling for a spot fitting the full sprite (50 tries per size), falling back to smaller sizes down to 1px (a 1px ball fits in any corridor). Colors are picked from a fixed 8-color vivid palette.

**Ball-ball collisions** (optional, `Screensaver Collisions` switch, `RESTORE_DEFAULT_OFF`): circle approximation of the square sprites, equal-mass elastic collision — velocity components along the collision normal are swapped (speed magnitudes are preserved automatically), pairs already separating are skipped. Overlapping circles are pushed apart symmetrically; the push is only applied if the target spot is free (no shoving into widgets). O(n²) pair loop, trivial at the max ball count. The switch state is re-applied from `on_boot` (late priority) since switch restore does not fire `turn_on_action`.

**Layout changes:** `commit_exclusion_rects()` revalidates live balls — any ball now inside a (grown) rect respawns at a random free spot. A speed change renormalizes live velocities (direction kept); size changes re-roll per-ball sizes (respawning balls that no longer fit). Balls are not drawn until the first rect commit arrives (≤1s after boot), so they never overlap widgets even with the mode restored at boot.

**Coexistence with precipitation (none — mutual exclusion):** precipitation and the screensaver never render together — the mix is visual mush. While `precip_visible()` (airborne drops active, or deposited water still visible while drying), the YAML layer (1s interval) parks the `Screensaver Mode` select value in the persisted `screensaver_saved` globals and switches the select to `none` via `make_call()` — the component tears the mode down through the normal path (ball list cleared, snake reset, destruction state cleared, the next erase pass removes the leftover pixels). When the panel is precipitation-free again, the parked value is restored via `make_call()`, so the mode restarts fresh through the regular `on_value` path. The drying-water window acts as hysteresis (the select does not flap on a rain's edge); `none` itself is never parked; a manual mode change during rain becomes the new parked choice; a reboot mid-rain restores the parked value (both globals are `restore_value: true`). Side effect: snake/ball state does not survive an episode — every rain ends with a fresh screensaver start (snake best/deaths counters live in RAM and do survive).

**Breakout mode** (`Screensaver Mode` = `breakout`): widget pixels become solid — arcanoid-style. Exclusion rects are ignored; instead the ball collides with **live background pixels**: any non-black pixel (`bg_` word != 0 — glyph or icon) under the sprite bbox stops the ball (axis-separated bounce with the same ±10° jitter), while destroyed (zeroed) pixels are passable. The bounce also **destroys the pixels it hits**: the contact zone (target-position bbox) is cleared at the moment of impact — the destroyed pixels are turned off on the panel immediately (`draw_pixel_raw_` black in the same 20ms tick), so the text visibly crumbles hit by hit; the ball bounces off a glyph stroke and breaks through the text hit by hit; a glyph "grows back" after healing and can be smashed again. Destruction state: a bitmap (1 bit/pixel, 1 KB internal RAM) + the hit pixels' `bg_` snapshot words are zeroed — from that moment every existing restore path (ball erase, rain erase) reproduces the holes for free, no extra drawing layer. This destruction machinery (`destroy_area_` / heal records / flush re-apply) lives in `DestructionTracker` (ws_destruction.h/.cpp). Spawn position is pixel-checked too (a ball never spawns on a glyph); if changed text grows a glyph under a ball, the ball frees itself by smashing the contact zone over a few ticks. Holes self-heal after the configurable `Screensaver Heal Time` (seconds, default 10, restored after reboot; **0 disables healing** — holes stay until the mode is switched, which clears the destruction state): the heal pass clears expired bitmap bits (born ticks are `millis()/100`, wrap-safe comparison), and the `bg_` word + panel pixel are restored by the next LVGL render of that area + flush (the clock label invalidates once a second, guaranteeing the cadence), so the effective heal time is the setting + up to ~1 s. The destruction list (`HealRecord`: packed position + birth tick, 4 bytes) is capped at 512 entries — with healing on, the oldest holes force-heal on overflow; with healing off, overflow holes get no records and are permanent. Because the LVGL flush rewrites the intact frame over the holes, `on_flush_start` re-applies the destruction bitmap to both the fresh snapshot and the draw buffer, so the flush carries the holes to the panel. Any mode switch (including `bouncing balls` ↔ `breakout` ↔ `pixel bounce`) clears the destruction state and the screen repairs itself within ~1 s. The destruction list grows lazily (≤2 KB in active use).

**Pixel bounce mode** (`Screensaver Mode` = `pixel bounce`): the hybrid of `bouncing balls` and `breakout` — balls bounce off **live background pixels** (glyph strokes and icons, not bounding boxes) exactly like in breakout, but nothing is destroyed: the environment stays intact. The pixel collision check (`ball_area_blocked_`) is shared between `breakout` and `pixel bounce` via the `balls_pixel_collisions_` flag; destruction and heal records exist only in breakout. Exclusion rects are ignored in this mode, so balls fly over empty zones inside widget rows and ricochet off the strokes themselves (no 1px margin — the bounce hugs glyphs). Spawn and the once-per-second revalidation are pixel-checked too: if changed text grows a glyph under a ball, it respawns to a free spot. All sliders (count, speed, sizes) and the collisions switch work the same as in `bouncing balls`.

Entities: `Screensaver Ball Count` (1-20, default 10), `Screensaver Speed` (2-60 px/s, default 30), `Screensaver Ball Size Min` (1-5, default 1), `Screensaver Ball Size Max` (1-5, default 1), `Screensaver Heal Time` (0-600 s, default 10, 0 = permanent holes), `Screensaver Collisions` (switch, default off). If min > max the component swaps the bounds internally.

### Screensaver — Snake

Terrain-aware snake (Screensaver Mode = `snake`; mutually exclusive with the ball modes, same select). UI glyphs (non-zero background words) are gnawable walls, the snake's own body is an absolute wall, the panel border is a hard wall. Three AI layers, re-decided fresh every step (`plan_step_` in ws_snake_ai.cpp):

1. **Tier planner** — path cost is the lexicographic pair `(gnawed cells, steps)`: entering a black cell costs 1, entering a glyph costs `GNAW_COST` (8192, more than any pure walk can spend), so a glyph-free path always beats a gnawing path and a smaller gnaw count always beats a larger one. Effect: the snake walks around glyphs whenever a clean path exists, and only when terrain fully blocks the way to the food does it walk normally to the blocking wall and gnaw the minimal breach — never straight through while a detour exists. Implemented tier-by-tier with no distance map: tier k = cells reachable with k gnawed cells; each tier is a plain BFS over free cells seeded with the glyph frontier collected by the previous tier (a glyph seed is a flood source too, so multi-cell-thick walls cost one gnaw per cell). Each tier flood runs to exhaustion while some head-neighbor candidate is still unranked — but the moment the last candidate is ranked the cascade stops mid-flood: the recorded costs are final (first discovery in the earliest tier is the minimal one and nothing rewrites them) and the remaining frontier would serve tiers that are never reached; the cumulative 1-bit visited map keeps the total work across tiers at about two grid passes. The four head-neighbor candidates record their cost at first discovery. Within a tier the step count carries a seed-level approximation (the seed's own walk level from the food is dropped — among equal-gnaw paths the breach point can be a few steps off optimal; the gnaw count is exact). Seed list (`SNAKE_SEEDS_CAP` 1024) or ring queue (`SNAKE_QUEUE_CAP` 2048) overflow fails the search into the unwind fallback. Gnaw steps toward the food are always on the table — this is what keeps pocket food (a snack inside a letter's glyph chamber) reachable: its entry is a dead end the tail-safety gate could never approve over free cells alone, and the gnaw-escape route is what makes it enterable at all. When NO path exists — the snake coiled into a body ring with no terrain way through — nothing is ranked and the honest unwind takes over.
2. **Tail-safety gate** — a candidate is stepped on only if, after the move (the tail vacates unless the move eats or growth is pending), the new head can still reach the tail region through non-body cells (glyphs count as passable: they can be gnawed — this is also what makes dead-end pocket entries with the food inside legal). Rejected candidates fall through to the next-best, then to unwinding. This gate is what removed the plain BFS's guaranteed self-seal (bench: 263/300 self-deaths → 0) and the "ate in a dead-end pocket and starved right after" death.
3. **Ring unwind** — no path to the food at all means the snake coiled itself in: its own body ring, with no terrain way through, separates it from the food. It then takes the legal FREE move with the largest reachable free area (body and glyphs are walls — the snake never gnaws while unwinding: chewing the UI while waiting for its own body to untangle would be cheating), tie-broken by the largest distance from the body centroid — the coil expands its radius every revolution until a path to the food opens up. When the free pocket runs out of moves the snake dies sealed — an honest loss.

**Gnawing (the ram):** stepping onto a glyph is not instant. When the planner's chosen cell is terrain, the snake stops in front of it and strains for 1 second (`SNAKE_GNAW_MS` in `ws_snake.cpp`, fixed regardless of Snake Speed): bright waves — 2-cell-wide spots of a 50%-toward-white blend of the segment color, repeating every 6 cells, advancing one cell along the body every 40 ms — roll from the head toward the tail (a ~30-segment body sees ~4 waves in the second), then the pixel is destroyed through the shared `DestructionTracker` (same holes as breakout: bg word zeroed + pixel off + healed after `Screensaver Heal Time`, re-applied across LVGL flushes by `on_flush_start` whenever the snake mode is active; cleared on any mode switch) and the head moves in. The stored step is committed even if the glyph vanished mid-strain (a redraw cleared the cell under the head) — it just isn't destroyed then; the step decision itself is never re-planned (the body does not move while straining, so the plan stays valid). Waves are not rendered in `Snake Color = sim` (flat classification colors, the host parser matches exact RGB565 words); the 1 s pause applies everywhere. Score is unaffected — only eating scores; the strain costs real time (~1 s per gnawed pixel).

**Spawns:** food only lands on black cells (bg word == 0 — never on glyphs; inside letter cavities is fine, those are black), falling back to any non-body cell only when the body covers every black cell (degenerate). The respawned head also prefers black cells. Before the first LVGL background snapshot arrives the panel reads as all-black (boot-time placeholder behavior).

A step with no legal move at all (the head sealed by its own body and the panel border — the unwind found nothing either) kills the snake: ESP_LOGI with score/best/deaths, a death hold (15 s, frozen dark-red body, death overlay text `score N, reason: <wall|self>` on the bottom widget via the status message slot), then an instant respawn.

**AI cost bounding (2026-10 perf round):** three bounds keep the planner cheap without changing decisions in tight spaces — (1) the nearest-food probe is amortized (cached target, re-probed when stale — see the Serpentarium Food section); (2) when the probe proves no food reachable, the tier flood is skipped entirely (identical reachability closure, so it would rank nothing) and the plan goes straight to the unwind; (3) the tail-safety gate and unwind area floods are bounded by a reachable-area cap of `64 + 4·body_len` (max 4096): beyond it a "plenty of room" verdict accepts the move / equalizes the unwind candidates (tie → centroid drift) without sweeping the whole panel — pockets smaller than ~4x the body stay exact, which is where sealing actually happens. The overlay tick cost is exposed as the `AI:%uus` figure in the fps log/label (µs EMA). The tick is paced start-to-start every 20 ms (the 1 ms main loop polls the gate), so the tick's work runs INSIDE the 20 ms window — measured on hardware (2026-10): ~5000 µs average with no FPS drop; sagging begins above ~10000 µs, when the tick work plus the rest of the main-loop load (LVGL refr, API) starts poking out of the window. Score resets on respawn; best/deaths accumulate in RAM.

Entities: `Snake Speed` (5-200 px/s, step 5, default 50, restored after reboot; above 50 px/s several steps run per 20ms render tick, capped at 8), `Snake Growth` (1-20, default 1, restored after reboot; one food adds N segments, applied one segment per step), `Snake Color` (`rainbow` / `gray` / `sim` / `random`, restored after reboot, default `rainbow`), `Snake Death Reason` (HA text sensor: the reason of the last death — `wall` (panel border) / `self` (own body) — kept until the next death, `none` before the first one).

`Snake Color = sim`: flat magenta body (180,0,180) with a brighter magenta head (255,0,255) — RGB565 words unique on the whole panel (nothing in the glyph palette, icons, or sky overlay matches them). Used by the host simulator (`sim/`) to classify screenshots by exact word match; the rainbow/white head colors collide with the clock and icon pixels, so they are not parseable this way. Food stays red (255,0,0), the death-hold body dark red (64,0,0).

`Snake Color = random`: each snake gets a random solid vivid hue from a fixed pool of 10 hues (`SNAKE_RANDOM_HUES` in `ws_snake.cpp`: 30°, 55°, 90°, 120°, 155°, 180°, 200°, 280°, 310°, 335°). The pool is Fisher-Yates shuffled every round and snake i takes slot i; in single mode the snake takes slot 0, so every death/respawn re-rolls the color. Distinct hues by construction — two snakes never look alike. Red (~0°) is excluded from the pool (a full-brightness red head is exactly the food color) and blue (~240°) too (noticeably dimmer than the rest on HUB75 panels — the "invisible shade" case). Rendering is solid: one hue per snake — no rainbow-style 60° hue fan along the body, no +7°/step drift — saturation stays 1 and only the brightness falls toward the tail (the same falloff shape as gray). Gnaw strain waves apply.

Food is a red pixel on a black cell not occupied by the body (see spawns above). Erase goes through the standard background-snapshot restore. The status message slot itself is generic (not snake-specific): priority status message > "no connection" notice > Custom text.

**Sim verification (real terrain captured from the device, 612 glyph cells):** a food-in-cavity scenario (inside the clock digit's "0") → the snake walks a free corridor around the glyphs, gnaws a minimal 2-cell breach through the 2-thick wall, eats, and gnaws out the same way; the mirrored scenario (snake locked inside the cavity) gnaws out symmetrically; head/food with a glyph between but a free detour available → 0 pixels destroyed. The deadlock regression: a device-captured state with 75-segment snake and pocket food (inside a letter's glyph chamber, the body draped across the entry) — the verdict-based honest policy starved the snake forever (0 eats in 4000 steps), the final policy eats 56 times in the same run. Bench (60 episodes × 4000 steps, growth 1): 0 deaths, all episodes survive to the cap (avg 62.8 eats); growth 20 (snakes up to ~900 cells): 6 honest losses in 40 episodes — fully-sealed coils die, the rest unwind.

### Screensaver — Serpentarium

Endless battle royale (Screensaver Mode = `serpentarium`; same select as the other modes). `Serpentarium Snakes` (2-10, default 5, restored after reboot) snakes share the panel and compete for `Serpentarium Food` items (1-5, default 2, restored after reboot). There are NO rounds and no winners: a dead snake's slot respawns after the corpse window, so the population is constant in the long run.

**Food:** the layer keeps a list of active food cells, topped up to the target count once per render tick (an eaten item is replaced immediately inside `commit_step_`; the per-tick top-up also catches slider changes and the degenerate no-free-cell case — a failed placement sweep backs off for 1 s instead of burning 2000 rand draws every tick). Spawn rules per item: a black cell (bg word == 0 — inside letter cavities is fine), not on any body (live snakes and corpses alike), not on a glyph, and not on another food. Target choice is two-phase and amortized: each snake heads for the food **nearest to it, any price** (a plain BFS where a glyph cell costs one step), and the choice is cached — re-probed only when it goes stale (the food is gone, every 8 steps, or the tier flood ranks nothing toward it, which re-probes immediately to avoid a false unwind). The path to that chosen target then follows the usual minimal-breach rule (a free path to it always beats a gnawing one — never straight through while a detour to it exists). Two snakes may still race for the same item if it is nearest to both. Lowering `Serpentarium Food` lets the excess be eaten away without replacement. With no food placeable at all (board full of bodies — degenerate) the snakes die on their next steps and the endless respawns self-heal.

**AI:** every snake runs the same terrain-aware AI as the single mode (tier planner with glyph avoidance / minimal-breach gnawing, tail-safety gate, ring unwind), with one change: all OTHER snakes' bodies — and corpses — are impassable walls in every flood. Other snakes' tails are conservatively assumed to stay (their moves are not predicted; the gate errs on the safe side). The shared AI scratch (visited map, ring queue, seed list) is safe without locking: a unit's steps are processed one at a time inside the render tick.

**Processing order:** snakes step one at a time per render tick; the starting index rotates every tick, so no snake systematically wins food races. Two heads reaching the same food in the same tick: the earlier in the rotated order eats (that item is replaced immediately), the second re-plans — possibly to another item of the remaining food.

**Pacing:** a per-tick AI budget of `snake_count_ + 2` steps is distributed across the snakes in the rotated order (every snake is guaranteed one step; the +2 go to the most-debt ones first), and each snake's debt-based catch-up is additionally capped at 2 steps per tick. The budget bounds the slow-tick equilibrium: per-snake caps alone let a slow tick double the AI work (debt → 2 steps each → slower tick → more debt — a feedback loop). At a healthy 50 FPS nobody needs more than 1 step/tick and the budget never binds; real-time speed holds down to ~25-30 FPS, below that the game slows down gracefully. History: the original shared 8-step catch-up cap let five snakes each burn a full burst per slow tick, reached a permanent 40-steps-per-tick equilibrium and cratered the render loop to ~5 fps (verified on hardware, 2026-10); a hard 1-step/snake/tick bound stopped the crater but made every FPS drop scale the whole game down smoothly — cap 2 + budget keeps the crater protection while holding real-time speed at moderate drops.

**Deaths (respawn after the corpse window):** a snake dies when it has no legal step — sealed by the panel border (`wall`), its own body (`self`), or another snake/corpse (`snake`, a death-reason value for the HA text sensor; corpses count as their killers' terrain). The planner never targets body cells, so a "killed by a snake" death is always a seal (boxed in by the crowd), never a step-into. The 1 s gnaw strain is a vulnerable window: when it completes, the stored step is re-validated against the current state — if another snake occupied the target cell meanwhile (e.g. both raced to gnaw the same glyph, the faster one breached and moved in) or the stored step would now seal the head, the gnawing snake dies (`snake`) instead of committing.

**Corpses + respawn:** a dead snake's body stays dark red and remains a WALL for `SNAKE_CORPSE_MS` (15 s, same as the single-mode death hold), then **despawns** and the same slot immediately **respawns a fresh snake**: occupancy bits are cleared (the next erase pass restores the panel — the AI sees the cells as free again), score/growth/gnaw state zeroed, a new head spawns on a black cell avoiding all bodies, hue re-rolls in `random` mode (per-slot wheel spread otherwise). The expiry is also the anti-deadlock guard: corpses are absolute walls in every AI flood (gnawable terrain only), so a corpse curling around a food pocket used to seal it permanently — the survivors unwound forever and the game stalled (observed on hardware, 2026-10). If every snake dies at once, the board empties for up to 15 s and then refills from the same sweep. Individual deaths are silent on the bottom widget — only the `Snake Death Reason` text sensor and the ESP log update; scores reset per respawn, best/deaths accumulate in RAM.

**Colors:** each snake gets its own base hue (spread across the color wheel: snake i starts at i·360/N) and drifts it per step as usual; the head is the snake's own bright color (its current hue at full saturation) instead of the single-mode white, so the snakes are tellable apart. `Snake Color = gray`: gray bodies, white heads (distinguishable only by position). `Snake Color = random`: the even wheel spread is replaced by a vivid pool draw (each snake a distinct random vivid hue — a respawn takes an entry no other on-panel snake currently wears; distinct by construction while the 10-entry pool holds out — see the Snake section). `Snake Speed`, `Snake Growth`, `Snake Color` and the heal time apply to all snakes; gnawing works exactly as in single mode (holes heal per `Screensaver Heal Time`, cleared on any mode switch).

**Changing the count:** `Serpentarium Snakes` changes while the mode is active rebuild the units (full respawn with the new count) on the next render tick. `Serpentarium Food` changes apply gradually: the list is topped up to the new target, an excess is eaten away without replacement. In single-snake mode both values are stored and applied when the serpentarium is entered (single mode always keeps exactly one food).

### Sun/Moon Arc

Sun and moon position indicators travel along the **screen perimeter** — the projection of their circular sky path onto the rectangle edges. The middle of the screen (y = panel_height/2) represents the horizon.

**Above horizon (day for sun, night for moon):**
- The body travels along the **upper half perimeter**, **left to right**
- Path: `(0, horizon) → (0, 0) → (panel_width-1, 0) → (panel_width-1, horizon)`
- Progress (0.0–1.0) = `(now - rise) / (set - rise)`, mapped linearly along the perimeter path

**Below horizon (night for sun, day for moon):**
- The body travels along the **lower half perimeter**, **right to left** (mirrored, visually continuing the arc)
- Path: `(panel_width-1, horizon) → (panel_width-1, panel_height-1) → (0, panel_height-1) → (0, horizon)`
- Progress = `(now - set) / (86400 - day_length)`, mapped linearly along the perimeter path

Transitions are smooth: sunrise/moonrise at `(0, horizon)`, sunset/moonset at `(panel_width-1, horizon)`.

**Horizon indicators:** Two gray (80, 80, 80) pixels at the left and right edges of the horizon line (y = panel_height/2), always visible. (80 = the date/custom text label level, so the uniform extra-dim overlay scaling needs no exceptions.)

**Body rendering:** Each body (sun/moon) is drawn as a main pixel plus up to 2 adjacent neighbors for a thicker indicator:
- Sun: yellow (255, 220, 0)
- Moon: light blue (180, 200, 255)

**Time handling:** ISO 8601 datetime strings from HA are parsed to UTC epoch seconds using a manual implementation (Howard Hinnant's days-from-civil algorithm). `time(nullptr)` also returns UTC epoch, so the difference is timezone-correct. No `mktime`/`timegm` used (portability issues on ESP-IDF).

### Auto-Brightness

Brightness is controlled via the `Brightness` light entity and the `Auto Brightness Mode` select (template, restored after reboot, default `als`) with three modes. The light entity is fully compliant and always reflects the panel's actual brightness: in `manual` mode it is the driver, in auto modes it displays the computed value.

**Mode `time`** — time of day and sun position:

| Time | Sun position | Brightness (0-100) | Extra dim |
|------|-------------|-------------------|-----------|
| 0:00-6:00 | Below horizon | 1 | Yes |
| 0:00-6:00 | Above horizon | 20 | No |
| 6:00-9:00 | Below horizon | 20 | No |
| 6:00-9:00 | Above horizon | 50 | No |
| 9:00-18:00 | — | 60 | No |
| 18:00-22:00 | — | 25 | No |
| 22:00-24:00 | — | 3 | No |

**Mode `als`** — ambient light level. Illuminance (lux) is received via UDP packet transport from the `presence-bedroom` device (BH1750 read at 1s, broadcast every 1s as `bh1750_lux`, consumed as internal `ambient_lux`; the HA-visible entity on the provider publishes on >= 1 lux change or a 60s heartbeat so HA is not flooded). Lux is mapped to brightness (1-100) via a step clamp (no interpolation, no smoothing): 5 thresholds define 6 bands, each band has its own brightness level. Note: the first threshold must be > 0, since `lux < 0` is unreachable (lux >= 0) and would leave band 1 dead:

| Band | Lux range (defaults) | Default brightness |
|------|----------------------|--------------------|
| 1 | < 1 | 1 |
| 2 | 1-24.99 | 3 |
| 3 | 25-39.99 | 25 |
| 4 | 40-99.99 | 40 |
| 5 | 100-199.99 | 50 |
| 6 | >= 200 | 70 |

All 11 values (5 lux thresholds + 6 brightness levels) are editable from Home Assistant via template number entities (`Curve Lux 1-5`, `Curve Brightness 1-6`) and are restored after reboot (`restore_value: true`). Lux thresholds are clamped to remain strictly increasing. No hysteresis — a lux value oscillating at a band boundary will toggle brightness between the adjacent bands.

**Extra dim mode** (effective brightness == 1): hides all non-essential widgets (date, temperatures, CO2, humidity, wind, forecast, custom text). Only the clock and particle canvas (sky arc + precipitation) remain visible. Clock color switches from white (255,255,255) to dim gray (40,40,40) to compensate for the HUB75 driver's brightness curve difference vs BCM-based drivers.

**Overlay dimming:** the whole overlay (sky arc, precipitation, water, screensavers) is not hidden in extra dim — it dims like the clock. Every overlay pixel channel is scaled by `OVERLAY_DIM_SCALE`/255 (110/255, constant in `ws_core.h`) at both overlay output paths (the `render_()` draw loop and the `on_flush_start` bake), so the panel and the LVGL buffer always carry the same colors; the mode flag arrives via `set_extra_dim()` from the brightness output's `write_action` transition block. Factor derivation: the strict clock-anchored scale (40/255 — brightest overlay pixel equal to the dim clock) crushes mid colors (snow 50 → 8) below what the panel/eye can separate at brightness 1/255; instead the overlay's perceived brightness drops by the same 40/255 factor the clock's value drops by: (40/255)^(1/2.2) ≈ 0.431 → 110/255 (gamma 2.2). Particle/ball/snake/water-CA mechanics are untouched — only colors change. Horizon markers are 80,80,80 (the date/custom text label level), so the uniform scaling needs no color exceptions.

**Fallback:** in `als` mode, before the first lux packet arrives (e.g. after boot), the time-of-day logic is used instead.

**Mode `manual`** — the `Brightness` light entity (monochromatic, `restore_mode: RESTORE_DEFAULT_ON`) directly drives the panel: its 0-100% slider maps to panel brightness via the output `write_action`. Turning the light OFF sets panel brightness to 0 (dark screen; widgets keep rendering). The last manual state and level survive reboot.

**Architecture:** the template output's `write_action` is the single actuation path — every light change (user action in `manual`, or the feedback call below in auto modes) flows through it: `brightness_255 = round(level * 255)`, `matrix.set_brightness()`, extra-dim flag, widget hide/show. In auto modes `update_brightness` computes the value and pushes it into the light via `make_call()` with `set_publish(true)`, `set_save(false)`, `set_transition_length(0)` — so the HA slider follows the auto brightness, flash is only written on real user actions, and there is no fade. A user slider change while in an auto mode applies momentarily and is overwritten by the next auto computation (~1s in `als`, up to 30s in `time`). The light has `gamma_correct: 1.0` — the panel applies its own brightness curve, and the default light gamma (2.8) would crush low brightness levels (e.g. 1% → ~0%).

Brightness conversion: HUB75 uses 0-255 scale. `brightness_255 = round(level * 255)`. Special case: brightness 1% maps to `1/255` to avoid excessive brightness at the lowest setting.

`update_brightness` runs on: boot (late priority, applies auto value over the restored light state), mode select change, each received lux packet (~1s), and a 30s interval.

### Weather Icons

27 Yandex weather icons (8x8 PNG) compiled into ESPHome at build time via `image: platform: file, type: RGB`. Dynamic icon selection uses the `mapping:` component to map HA text sensor values (e.g. `bkn_d`, `ovc_ra`, `skc_n`) to image IDs at runtime.

Image ID naming: `+` → `p`, `-` → `m` (e.g. `bkn_+ra_d` → `icon_bkn_pra_d`) for valid C++ identifiers.

Icons are rendered at full brightness (the original Python implementation dimmed icons to 70%; this was an artifact of the rendering pipeline and is intentionally not replicated).

## Home Assistant Integration

### Data sources

All data flows via ESPHome native API (no MQTT, no HTTP polling). HA entities are imported using `platform: homeassistant` sensors and text sensors. State updates are push-based (real-time). Exception: ambient lux arrives directly from the `presence-bedroom` device via UDP packet transport (bypasses HA).

| ESPHome ID | HA Entity | Type | Feeds |
|------------|-----------|------|-------|
| temp_inside | sensor.aqara_weather_02_temperature | sensor | temp_inside_label |
| temp_outside_measured | sensor.tuya_weather_02_temperature | sensor | temp_outside_label (measured) |
| temp_outside_provided | weather.yandex_weather (attr: temperature) | text_sensor | temp_outside_label (provided) |
| co2 | sensor.d1_co2_co2_scd30 | sensor | co2_label |
| humidity | sensor.aqara_weather_02_humidity | sensor | humidity_label |
| current_icon | sensor.fact_icon | text_sensor | weather_icon |
| wind_bearing | weather.yandex_weather (attr: wind_bearing) | text_sensor | wind_label |
| sun_state | sun.sun | text_sensor | brightness logic (`time` mode) |
| sun_rising | sun.sun (attr: next_rising) | text_sensor | sky arc (sun) |
| sun_setting | sun.sun (attr: next_setting) | text_sensor | sky arc (sun) |
| moon_rising | sensor.home_moon_rise | text_sensor | sky arc (moon) |
| moon_setting | sensor.home_moon_set | text_sensor | sky arc (moon) |
| precip_type | sensor.precipitation_type | sensor | particle system |
| precip_strength | sensor.precipitation_strength | sensor | particle system |
| wind_speed_real | sensor.wind_speed | sensor | wind_label, particle system (wind drift) |
| forecast_temp_1 | sensor.forecast_temp_1 (HA template) | sensor | forecast_label_1 |
| forecast_icon_1_state | sensor.forecast_icon_1 (HA template) | text_sensor | forecast_icon_1 |
| forecast_period_1 | sensor.forecast_period_1 (HA template) | text_sensor | forecast_label_1 |
| forecast_temp_2 | sensor.forecast_temp_2 (HA template) | sensor | forecast_label_2 |
| forecast_icon_2_state | sensor.forecast_icon_2 (HA template) | text_sensor | forecast_icon_2 |
| forecast_period_2 | sensor.forecast_period_2 (HA template) | text_sensor | forecast_label_2 |

### HA-side prerequisites

Six template sensors must exist in Home Assistant to flatten the Yandex Weather forecast array into individual entities:
- `sensor.forecast_temp_1` / `sensor.forecast_temp_2` — from `forecast[1/2].native_temperature`
- `sensor.forecast_icon_1` / `sensor.forecast_icon_2` — from `forecast_icons[0/1]`
- `sensor.forecast_period_1` / `sensor.forecast_period_2` — time-of-day letter (`m`/`d`/`e`/`n`) derived from forecast datetime hour

All template sensors should have availability templates guarding against missing or short forecast data.

### Controllable entities (exposed to HA)

| Entity | Type | Purpose |
|--------|------|---------|
| Brightness | light (monochromatic) | Panel brightness. Driver in `manual` mode; live display of auto value otherwise. OFF = dark screen (manual). |
| Auto Brightness Mode | select | Brightness mode: `time` (time-of-day + sun), `als` (lux curve), `manual` (light entity drives) |
| Ambient lux (internal) | sensor (packet_transport) | Internal; drives auto-brightness in `als` mode. Source: presence-bedroom `bh1750_lux` broadcast. |
| Curve Lux 1-5 | number (slider) | Lux band thresholds of the brightness step clamp |
| Curve Brightness 1-6 | number (slider) | Brightness levels per band (1-100) |
| Custom text | text | User text input (up to 150 chars) |
| Show FPS | switch | Toggle FPS overlay (replaces custom text) |
| Simulate precipitation | select | Options: "", "snow", "rain", "wet_snow" |
| Simulated precip strength | number (slider) | 0.0-2.0, step 0.5 |
| Simulated wind speed | number (slider) | 0.0-30.0, step 1.0 |
| Rain Accumulation | switch | Rain drops land on glyphs, pool on top and drip off the edges (water CA). Off = pass-through over the UI. Default on. |
| Screensaver Mode | select | "none" / "bouncing balls" / "breakout" (widget pixels are solid — balls bounce off glyphs and destroy the pixels they hit; holes self-heal) / "pixel bounce" (pixel collisions, nothing destroyed) / "snake" (terrain-aware AI: glyph avoidance, gnawing, coil unwind) / "serpentarium" (endless battle royale: N snakes, multiple foods, deaths respawn after the 15s corpse window). During precipitation the select is switched to "none" for the duration (the user's choice is parked and restored when the precipitation ends) |
| Screensaver Ball Count | number (slider) | 1-20, default 10 |
| Screensaver Speed | number (slider) | 2-60 px/s, default 30 |
| Screensaver Ball Size Min | number (slider) | 1-5 px, default 1 |
| Screensaver Ball Size Max | number (slider) | 1-5 px, default 1 |
| Screensaver Heal Time | number (slider) | 0-600 s (breakout), default 10; 0 = permanent holes |
| Screensaver Collisions | switch | Ball-ball elastic collisions, default off |
| Snake Speed | number (slider) | 5-200 px/s, default 50 (snake mode step rate) |
| Snake Growth | number (slider) | Segments gained per eaten food, 1-20, default 1; applied one segment per step |
| Snake Death Reason | text_sensor | Cause of the last death: `wall` (panel border) / `self` (own body) / `snake` (sealed by another snake or a corpse — serpentarium only); kept until the next death, `none` before the first one |
| Serpentarium Snakes | number (slider) | Snake count in the endless serpentarium battle royale, 2-10, default 5; a change while the mode is active rebuilds the units (full respawn) |
| Serpentarium Food | number (slider) | Food item count in the serpentarium, 1-5, default 2; each snake heads for the nearest item; an excess after lowering is eaten away without replacement |
| Snake Color | select | Body color scheme: `rainbow` (hue-drifting gradient, default) / `gray` (monochrome gradient) / `sim` (flat magenta + bright magenta head, for the host simulator) / `random` (vivid hue per snake from a shuffled pool, distinct by construction) |
| RGB Led | light (esp32_rmt_led_strip) | Onboard WS2812 LED |
| Indicator TX | light (binary) | TX indicator LED |
| Restart | button | Diagnostic restart |
| WiFi Signal Sensor | sensor | WiFi signal strength |
| Uptime | sensor | Device uptime |

## C++ Component: `weather_station`

### Config schema

```python
CONFIG_SCHEMA = cv.Schema({
    cv.GenerateID(): cv.declare_id(WeatherStation),
    cv.Required("panel_width"): cv.int_,
    cv.Required("panel_height"): cv.int_,
})
```

### Data structures

```cpp
struct Particle {
    float x, y;
    uint32_t timer;
    uint8_t r, g, b;
    const char *type;    // "rain", "wet_snow", "snow"
    float delay;         // seconds per pixel
    float h_accum;       // horizontal drift accumulator
};

struct Pixel {
    int16_t x, y;
    uint8_t r, g, b;
};

struct Ball {
    float x, y;      // top-left of an N x N sprite (float)
    float vx, vy;    // px/s
    uint8_t size;    // sprite side
    uint8_t r, g, b;
};

struct ExclusionRect {
    int x1, y1, x2, y2;  // inclusive panel coords, 1px margin applied
};

struct HealRecord {
    uint16_t pos;   // y * panel_width + x
    uint16_t born;  // millis() / 100 at destruction time
};
```

### Public API

```cpp
// Attach the display for direct-to-framebuffer overlay rendering (from on_boot)
void set_display(display::Display *display);

// Extra-dim mode flag (from the brightness output write_action): overlay
// pixels are drawn dimmed (OVERLAY_DIM_SCALE) instead of full brightness —
// the overlay equivalent of the clock's color_clock_dim switch
void set_extra_dim(bool v);

// Flush-path hooks (from the LVGL on_flush_start / on_flush_finish display
// triggers, with the LVGL draw buffer: RGB565, stride in bytes). flush_start:
// copy the buffer into the background snapshot, then draw the overlay INTO
// the buffer so the flush carries UI + overlay in one pass (no blink); in
// breakout mode re-applies the destruction bitmap to snapshot and buffer.
// flush_finish: erase the overlay from the buffer (restore snapshot words)
// so it is a clean UI frame again for the next snapshot copy.
void on_flush_start(uint8_t *data, uint32_t stride_bytes, uint32_t buf_w, uint32_t buf_h);
void on_flush_finish(uint8_t *data, uint32_t stride_bytes, uint32_t buf_w, uint32_t buf_h);

// Overlay render tick rate (EMA), ~50 at the 20ms cadence
float get_render_fps() const;

// Simulation setters (from template entities)
void set_simulate_precip(const std::string &v);
void set_simulate_precip_strength(float v);
void set_simulate_wind_speed(float v);

// Real weather data setters (from HA sensors)
void set_precip_type(int v);
void set_precip_strength(float v);
void set_wind_speed_real(int v);

// True while precipitation is on screen: airborne drops active, or deposited
// water still visible while drying (the drying window doubles as hysteresis).
// Read by the YAML layer (1s interval) to suppress the screensaver
bool precip_visible() const;

// Rain accumulation toggle (HA switch): drops land on glyphs, pool and drip
// via the water CA; off = pass-through. Switching off drains the CA.
void set_rain_accumulation(bool v);

// Sky data setters (from HA text sensors)
void set_sun_rising(const std::string &v);
void set_sun_setting(const std::string &v);
void set_moon_rising(const std::string &v);
void set_moon_setting(const std::string &v);

// Screensaver mode: "bouncing balls" (rect-based collisions), "breakout"
// (pixel collisions + destruction of hit pixels, arcanoid-style) or
// "pixel bounce" (pixel collisions, environment stays intact)
void set_screensaver_mode(const std::string &v);
void set_screensaver_ball_count(int v);
void set_screensaver_speed(float v);   // px/s, renormalizes live velocities
void set_screensaver_size_min(int v);  // 1-5, re-rolls live ball sizes
void set_screensaver_size_max(int v);  // 1-5, re-rolls live ball sizes

// Exclusion rects pushed from the YAML layer every second
void clear_exclusion_rects();
void add_exclusion_rect(int x1, int y1, int x2, int y2);
void commit_exclusion_rects();
```

### loop() method

Paces the 20ms overlay render tick (main loop runs at 1ms). Each tick:
1. `refresh_sky_cache_()` — at most once per second: parses HA ISO datetime strings and precomputes sun/moon/horizon overlay pixels (cached in `sky_pixels_`)
2. Build phase — copies `sky_pixels_`, runs the rain-water CA tick (`update_water_()`, deposits + water pixel output), then `update_particles_()` and `update_balls_()` into `pixels_`. The ball and snake layers are only updated while precipitation is NOT visible (`precip_visible()` — see the screensaver sections): the YAML layer switches the Screensaver Mode select to `none` for the duration, so by the time precipitation is on screen the screensaver layers are already inactive
3. Erase phase — marks `pixels_` cells in the `frame_seen_` liveness bitmap, then restores background snapshot words only over `prev_pixels_` positions NOT alive in the new frame
4. Draw phase — draws all `pixels_` via `display->draw_pixels_at()` (1x1 RGB565; pixels alive in both frames are overwritten in place, never off), then `prev_pixels_` ← `pixels_`

### Key implementation details

- **Spawn timing**: Uses a float `spawn_timer_` that advances by `to_spawn * interval_ms` regardless of how many particles actually spawned. Prevents debt accumulation when particles are at max capacity.
- **Independent particle timers**: Each particle's timer advances by `distance * delay_ms` rather than snapping to `now`. Prevents lockstep/wave patterns caused by variable `loop()` call frequency.
- **ISO datetime parsing**: Manual implementation using Howard Hinnant's days-from-civil algorithm. Parses timezone offsets (`+03:00` or `+0300`). Avoids `mktime`/`timegm` portability issues on ESP-IDF. `time(nullptr)` returns UTC epoch (timezone setting only affects `localtime()`/`strftime()`, not `time()`).
- **Sky position model**: `sky_position_()` converts rise/set times and current time to (x, y) coordinates on the screen perimeter. The upper half perimeter (left edge up → top edge → right edge down) is used when above horizon; the lower half perimeter (right edge down → bottom edge → left edge up) is used when below, traversed right-to-left. Rise time is normalized to the most recent occurrence to handle HA's "next" events correctly. `sky_neighbors_()` finds up to 2 adjacent pixels for thicker body rendering.

## Colors

| Color ID | RGB | Used by |
|----------|-----|---------|
| color_clock | 255, 255, 255 | Clock label |
| color_clock_dim | 40, 40, 40 | Clock label in extra dim mode |
| color_date | 80, 80, 80 | Date, custom text |
| color_temp_inside | 2, 100, 12 | Inside temperature |
| color_temp_outside | 20, 110, 110 | Outside temp (measured) |
| color_temp_outside_provided | 10, 60, 60 | Outside temp (provided) |
| color_co2 | 80, 80, 80 | CO2 |
| color_humidity | 80, 80, 80 | Humidity |
| color_wind | 20, 60, 110 | Wind |
| color_forecast | 60, 20, 60 | Forecast |

Colors use raw 0-255 integer values (`red_int`/`green_int`/`blue_int`) to match the original Python config exactly, with no percentage rounding.

## Not Yet Implemented

- **RGB light mode** — fill entire display with a solid color (would be a direct framebuffer fill in the component, hiding all labels)
- **Debug borders** — toggle rectangles around widget bounds (would be drawn by the component into the framebuffer)

## Debugging

The `weather_station` component embeds an HTTP screenshot server, enabled with `screenshot_port:` in the `weather_station:` config block (unset = disabled). Endpoint: `http://<device-ip>:<port>/screenshot`, response is a PNG (`Content-Type: image/png`, chunked).

The image is the exact panel state, composed from the same state the 20ms overlay render tick draws to the panel: the background snapshot `bg_` (the last LVGL-flushed UI frame, with breakout holes already zeroed) composited with the current overlay pixel list `prev_pixels_` — precipitation, water CA, balls/snake, sky arc and extra-dim colors are all included. Overlay colors are quantized through the same `overlay_word()` path the draw loop uses, so the PNG matches the panel pixel-for-pixel. The LVGL draw buffer is not read at all (the overlay only exists there for milliseconds between the flush hooks), so the server has no LVGL dependency.

Implementation notes:

- **Pause protocol:** the HTTP handler runs in the httpd task, while every panel state mutation happens in the main task (render tick, flush hooks). Before reading `bg_`/`prev_pixels_`, the handler requests a pause via a flag handshake: it sets `pause_requested_` (after draining a stale ack token — a previous request may have timed out after the main loop had already acknowledged), the facade `loop()`'s `tick()` sets `paused_` and gives the ack semaphore, the flush hooks early-return, the handler encodes, then clears the flag (the next `tick()` unpauses). The pause lasts a few milliseconds; the only visible side effect is a possible one-frame overlay blink if an LVGL flush lands inside the window (the flush then sends a UI-only frame, and the next render tick restores the overlay within 20ms).
- **Streaming PNG encoder:** stored (uncompressed) deflate blocks — one image row per IDAT chunk (a valid PNG may contain multiple IDATs, decoders concatenate them), each written directly into the chunked HTTP response as it is built: PNG signature + IHDR → zlib header `78 01` → per row a stored block (`[BFINAL/BTYPE][LEN][~LEN][filter 0 + RGB row]`) → final 4-byte Adler-32 → IEND. CRC-32 is a self-contained bitwise implementation (zlib/PNG-compatible, verified byte-for-byte against reference decoders offline). Zero heap allocations: all scratch (chunk buffer, per-row overlay colors + presence bits, ~900 B at the 128 px `kMaxWidth` bound) lives on the handler stack; wider panels return an error. The httpd task uses the IDF default 4 KB stack — a bigger stack would push the nearly-exhausted internal heap past its floor, and per-connection allocations (session, lwIP pbufs) would start failing: the server would accept and instantly close every connection (silent connections get a FIN, connections with a request get a RST). A 128x64 truecolor screenshot is ~25 KB.

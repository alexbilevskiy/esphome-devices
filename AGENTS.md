# AGENTS.md

This is a personal repo with esphome sketches and components.

- DO NOT EVER RUN ESPHOME IN ANY WAY. Not `esphome compile`, not `esphome run`, not config validation, NOT EVEN `g++ / python` syntax checks of shipped code — user compiles it himself. Do not "verify builds".
- Exception: `sim/` is a host-side snake simulator, NOT an ESPHome build. Building it (`make` in `sim/`) and running `snake_sim` is allowed and expected — it compiles the real ws_* component TUs against mock headers. See `sim/README.md`.
- ESPHome source code is at `../esphome-dev`; ESPHome docs source code is at `../esphome.io`.
- If you need to read external dependencies, first search them in `../`. If there are none, dont use webfetch for browsing github code and ask user to clone the repo instead.
- Never run any searches at root `/`. You only can search for code and artifacts in `/opt/src`


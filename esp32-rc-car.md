# ESP32 RC Car (ESPHome)

Autonomous-capable RC car running on ESP32 with ESPHome and the ESP-IDF framework. A Xiaomi LDS02RR 2D LiDAR provides a 360° scan for on-board obstacle avoidance (and, later, room mapping + path planning). Drivetrain is Ackermann: two brushed gearmotors with Hall encoders on the rear axle and a front steering servo.

> **Status: v1 works on hardware.** The LDS02RR driver (protocol parser + motor PID), the radar web server (`/` + `/scan.json`), and steering-servo control are in the component and the YAML; pins: LiDAR RX GPIO23, motor PWM GPIO19, steering servo GPIO5. Verified on device: clean 360° stream, motor held at 87% duty → 5.25-5.28 Hz (manual duty is the primary mode; PID is opt-in), radar page served from the device. Still ahead: odometry (v1.5), map + planner (v2), host sim harness, and — if wanted — a PID retry now that the LEDC timer sharing is fixed. Sections below marked *(planned)* describe targets not yet built.

## Hardware

| Component | Details |
|-----------|---------|
| MCU | ESP32 (WeMos D1 Mini 32), ESP-IDF framework |
| LiDAR | Xiaomi LDS02RR (Roborock 1st gen), 360° scan @ 5 Hz, 115200 baud, host-driven motor |
| Drive | 2× MG513 brushed DC gearmotors with Hall encoders (quadrature) on the non-steered rear axle |
| Steering | Front steering servo (S20F 180°, GPIO5); pure Ackermann — both front wheels linked by a steering trapezoid, turned by a single servo |
| Motor driver | H-bridge per motor: direction via GPIO, speed via LEDC PWM |
| Status LED | GPIO2 |
| Framework | ESP-IDF (`framework: type: esp-idf`) — **no Arduino framework** |

### Existing sketch pin usage (`esp32-rc-car.yaml`)

| Signal | GPIO | Notes |
|--------|------|-------|
| Left motor direction FWD / BWD | GPIO17 / GPIO21 | H-bridge, interlocked switches |
| Right motor direction FWD / BWD | TXD / GPIO22 | H-bridge, interlocked switches |
| Left / right motor PWM | RXD / GPIO16 | LEDC 1 kHz, currently driven through the `servo` platform |
| Status LED | GPIO2 | |
| LiDAR UART RX | GPIO23 | dedicated UART, 115200; no TX needed (stream-only) |
| LiDAR motor PWM | GPIO19 | LEDC 10 kHz, manual duty (87% ≈ 5.25 Hz) |
| Steering servo | GPIO5 | LEDC 50 Hz |
| Encoder L A/B, R A/B | *placeholder* | must be PCNT-capable pins |

The current sketch is nearly pin-saturated; only the four encoder lines still need pins.

## Software Architecture

Three independent concerns, deliberately decoupled:

1. **LiDAR driver** — owns the UART bytes and the motor PID. Produces normalized `Scan` snapshots. Hardware-specific; the only module that knows the LDS02RR wire format and spin direction.
2. **Perception / navigation** — consumes `Scan` (and, later, `Pose`). Starts as a front-obstacle query and grows into a local costmap, an occupancy grid, and a planner. Never touches hardware or HTTP.
3. **Web/telemetry** — a self-contained HTTP server exposing the live scan (`/scan.json`) and a zero-dependency browser page (`/`). Read-only observer.

Only the driver knows the sensor frame; every downstream module sees the **robot frame** (0° = forward, clockwise positive, mm). This is the contract that lets mapping and planning be added later without touching the driver.

### Why a hand-written component (not the C++ LDS library)

The reference implementation is [`kaiaai/LDS`](../../LDS) (the C++ origin of our verified Python driver [`kaiaai/lds2d`](../../lds2d)). It is an **Arduino** library: `Arduino.h`, Arduino `String`, `millis()`, and an Arduino `setup()/loop()` model. Its Arduino footprint is small (I/O is already callback-based, no `HardwareSerial`/`analogWrite` inside), but it is still Arduino-shaped.

Decision: **do not vendor it.** Use it as a protocol/behaviour reference and write the driver directly on ESPHome/ESP-IDF primitives. We already reverse-checked the protocol against real hardware with `lds2d`, and the parser is ~150 lines — cheaper to own than to shim.

### ESPHome / ESP-IDF primitives used

| Need | Primitive |
|------|-----------|
| LiDAR serial | ESPHome `uart` component (`available()` / `read_byte()` / `write_array()`) |
| LiDAR motor + steering PWM | ESPHome `output: platform: ledc` (`FloatOutput::set_level()`) |
| Wheel encoders | ESP-IDF PCNT (`driver/pcnt.h`) — hardware pulse counting, no CPU load |
| Time | `millis()` / `delay()` from `esphome/core/hal.h` (framework-agnostic) |
| HTTP | ESP-IDF `httpd_start` on a dedicated port (same pattern as `ws_screenshot`) |
| Lifecycle | ESPHome `Component` (`setup()` / `loop()`), `PollingComponent` for entity updates |

## Reference: LDS02RR protocol

Verified on real hardware (host-side `lds2d`, 5 Hz, 360/360 angles, zero CRC errors, ~0.5 mm per-angle repeatability). Format matches `kaiaai/LDS` `LDS_NEATO_XV11`:

- 22-byte packet: `0xFA | index | speed(u16 LE) | 4×[dist(u16 LE) | signal(u16 LE)] | CRC(u16 LE)`.
- `index` runs `0xA0..0xF9` = 90 packets/rotation; first angle of a packet = `(index − 0xA0) * 4`, the four samples are `+0..+3` (1° resolution).
- `speed / 64` = RPM; `scan_freq_hz = RPM / 60`.
- Per quad, MSB byte = `bit7` INVALID_DATA / `bit6` STRENGTH_WARNING / `dist[13:8]`; if either flag is set the return is invalid (`dist = 0`, `quality = 0`). Otherwise `dist` = low 14 bits (mm, max 16383) and `quality` = 16-bit signal strength.
- CRC: ten 16-bit LE words of bytes 0..19, `chk = (chk << 1) + word`, then `((chk & 0x7FFF) + (chk >> 15)) & 0x7FFF`, compared to bytes 20..21.
- **Spin direction: clockwise (`cw = true`), no angle mirroring.**
- **The motor must be held at ~300 RPM / 5 Hz.** Measured: at 5 Hz → 100% valid points, no dropped frames; at 7.1 Hz (raw 5 V, no PID) → ~34% frames lost and ~68% of returns flagged invalid. The on-board PID is therefore not optional.

### Motor control (manual duty first, PID opt-in)

The LDS02RR has no onboard motor controller: it only streams while the host spins it. The motor PWM duty is controlled **manually** from HA (`LiDAR Motor Speed`, 0-100%) — at boot the motor sits at `initial_duty` from the config. The **PID is opt-in** (`LiDAR Motor PID` switch, off by default): moving the speed number switches the driver to manual, flipping the switch hands control back to the PID with a bumpless re-seed.

Two measured failure modes shaped this: with the stock kaiaai gains (`kp 3e-3, ki 1e-3, kd 0`) the integral outruns the mechanical response and the motor limit-cycles on/off (~1 s period); detuning + an EMA filter on the PID input (~250 ms) still left a ~1 Hz duty/scan-rate limit cycle (duty pinned 88-100%, scan rate swinging 4.2↔6.3 Hz). **The real root cause of the pulsing turned out to be LEDC timer sharing, not the PID** — see below. Manual duty sidesteps the loop entirely: an open-loop fixed duty is fine for a spinning-mirror head (the scan-rate tolerance is loose; stay under the bandwidth ceiling and don't stall). The tuning view is the 1 Hz debug line `scan X Hz (target Y), duty Z%, N packets, M CRC errors`. If the scan rate rises while duty falls, the motor driver is inverted (set `inverted: true` on the LEDC pin).

**Measured on this motor (manual duty):** 87% → 5.25-5.28 Hz with a clean stream; 86% → ~4.8 Hz. The plant is nonlinear (stiction) — the linear ~70% guess derived from the host data (425 RPM at 100% duty) was wrong. 87% is now `initial_duty:` (and the HA number's `initial_value` — keep them in sync). Note 5.27 Hz is ~90% of the 115200-baud ceiling (~5.8 rotations/s), so if CRC errors climb or point counts drop, step back to 86%.

**LEDC channel mapping (the lesson):** in ESPHome's ledc, `channel: N` selects speed mode `N < 8 ? HIGH : LOW` and timer `(N % 8) / 2`. Channels sharing a timer must share the frequency — each setup reconfigures the shared timer for everyone on it. The lidar (10 kHz) originally shared a timer with the 50 Hz steering servo: every servo write re-stomped the timer, and the motor visibly pulsed no matter what the PID wrote (the logged duty looked sane; the hardware duty was not). Current layout: T0 = 1 kHz (both drive ESCs, channels 0/1), T1 = 10 kHz (lidar, channel 2), T2 = 50 Hz (steering, channel 4). Two outputs on the *same* channel number are broken outright (one LEDC channel drives one GPIO — the later one steals it).

## Planned data model & contracts

These freeze the interfaces so mapping/planning slot in later without rewrites.

```cpp
// One measurement.
struct ScanPoint { float angle_deg; uint16_t dist_mm; uint16_t quality; };

// One full rotation, normalized to the ROBOT frame, immutable snapshot.
struct Scan {
  uint16_t freq_hz_x100;          // scan rate * 100
  uint32_t timestamp_ms;
  float    angle_offset_deg;      // applied at build time
  bool     mirrored;              // applied at build time
  uint16_t points[N_BINS];        // fixed ring, N_BINS ~ 360
  uint16_t dist[N_BINS];          // mm, 0 = no return
  uint16_t quality[N_BINS];
};

// Robot pose in the map frame (dead reckoning).
struct Pose { float x_mm, y_mm, theta_rad; uint32_t timestamp_ms; };
```

- **Frame:** robot frame, 0° = forward, clockwise positive, distance in mm. The driver applies `angle_offset`/`mirror` once; nothing downstream sees the sensor frame.
- **Snapshotting:** the driver fills a back buffer; a completed rotation atomically swaps it to the front buffer. Consumers (nav, web) read the front buffer or take a copy — they never see a torn scan.
- **Filtering:** drops flagged/invalid returns and points outside `min_range`/`max_range`.
- **Pose seam:** `integrate(scan, pose)` signatures exist from day one. In v1 there is no pose source (identity/zero); adding odometry later is a drop-in.

### Memory budget (ESP32, 520 KB SRAM)

- Scan double buffer: 2 × (360 × 2 × 2 + header) ≈ 6 KB.
- Occupancy grid (v2), 5 cm/cell, 8×8 m = 160×160 cells ≈ 25 KB (1 byte/cell).
- HTTP scratch: sized to avoid a large JSON copy (see below).

## Planned file structure

```
/opt/src/esphome/
├── esp32-rc-car.yaml              # main ESPHome config
├── esp32-rc-car.md                # this document
├── components/
│   └── lidar/
│       ├── __init__.py            # config schema + codegen (also gzips the web page)
│       ├── lidar.h/.cpp           # facade Component: setup()/loop(), config wiring, entities
│       ├── lds02rr_driver.h/.cpp  # UART protocol parser + motor PID  (path B)
│       ├── scan.h/.cpp            # Scan type, double buffer, frame transform, filters
│       ├── nav.h/.cpp             # perception: v1 front-sector clearance; later costmap/planner
│       ├── map.h/.cpp             # occupancy grid, integrate(scan,pose), serialization  (v2)
│       ├── web.h/.cpp             # httpd: "/" (static) and "/scan.json" (+ later "/map.*")
│       └── assets/index.html      # viz page source (gzipped into the build)
└── sim/                           # host-side harness (planned; see below)


```

## Web server & `scan.json`

A dedicated ESP-IDF `httpd` on **port 8080**, same pattern as the weather-station screenshot server (own task, own ctrl port, bounded stack). No dependency on ESPHome `web_server`.

### Endpoints

| Path | Content | Notes |
|------|---------|-------|
| `/` | `text/html`, `Content-Encoding: gzip` | The extracted viz page. If `Accept-Encoding` lacks gzip, serve the uncompressed copy (both embedded). |
| `/scan.json` | `application/json` | Latest complete scan, **frozen format**. |

### Frozen `/scan.json` format

Byte-for-byte identical to `lds2d.viz.scan_to_dict` — valid points only:

```json
{"freq_hz": 4.93, "n": 357, "points": [{"angle": 12, "dist": 179, "quality": 15000}, ...]}
```

Freezing this means the same page works against both the device and a host-side `lds2d viz`, and the frontend never needs editing for the wire format.

### Static page

The `lds2d` viz frontend is a single dependency-free HTML string (canvas + inline JS, polls `/scan.json` every 120 ms). It is copied into `assets/index.html`, with the three template tokens (`{{MODEL}}`, `{{FLIP}}`, `{{RANGE}}`) baked in at build time by `__init__.py` (which also gzips it into a C array). Result: a zero-dependency page served straight from the device, usable in any browser and in HA via an `iframe`/`webpage` card.

### Serialization

A 360-point snapshot is ~16 KB of JSON. Avoid a heap copy: either stream the payload with chunked responses (`httpd_resp_send_chunk`) or cache the serialized scan once per rotation and serve the cached bytes. Decided at implementation time based on measured heap.

## Navigation — staged plan

The design explicitly separates a small v1 from a big final goal; each stage only adds a module, never rewrites one.

### v1 — reactive, no pose

- `nav::front_clearance()` = minimum distance over a forward sector (e.g. ±15°), plus the angle of the nearest return.
- Exposed to HA as derived entities and to YAML via a per-scan trigger, so automations can stop/turn the car. No map, no pose, no odometry.
- This is the first concrete instance of a costmap sector query, so the code path grows into v2 rather than being thrown away.

### v1.5 — odometry (`PoseSource`)

- Pure Ackermann drivetrain: front wheels steer together (trapezoid + single servo), rear axle drives.
- Encoders sit on the **non-steered rear axle** (confirmed), so first-order odometry is plain differential: `v = (v_L + v_R)/2`, `ω = (v_R − v_L)/track`, integrated to `x, y, θ`. Exact for a non-steered axle — no steering angle needed for pose.
- Steering servo command → actual steering angle needs a calibration table (for control, not for odometry).
- Encoder reading via **PCNT** (quadrature); direction sign from the H-bridge direction GPIOs (a forward move and a reverse move must differ in sign).
- Output: `Pose{x,y,theta,t}`. Still no map, but pose is computed and observable so drift can be measured.

#### Rear motors: electronic differential, not a second steering mechanism

The two rear motors are independent (H-bridge + PWM each), so they *can* be driven at different speeds. The correct role for that is an **electronic differential**, not steering:

- The steering servo is the single heading actuator — the front trapezoid sets the turn radius.
- In an Ackermann turn the inner rear wheel travels a shorter arc than the outer. There is no mechanical differential here, so driving both motors equally makes the wheels scrub on tight turns. Later, the inner/outer motor speeds can be corrected from the steering angle (an electronic differential) to keep the wheels rolling cleanly and the encoder odometry valid. v1.5 keeps it simple: both sides driven equally.
- Driving the rear motors in opposite directions to "tank steer" is **not useful** with Ackermann: the front wheels on the ground already fix the radius, so counter-rotating the rear only fights the steering geometry — scrub, slip, and a pose estimate that no longer matches the pure-rolling model behind `ω = (v_R − v_L)/track`. With the front wheels on the ground the car cannot pivot in place anyway.

Net: curvature comes from the servo, speed from the rear motors (equal in v1, electronically differentiated later). The kinematics stay clean Ackermann.

### v2 — occupancy grid + planner

- `map::integrate(scan, pose)` paints the grid (5 cm cells) from each scan; `map::clear()`.
- Planner: grid BFS/A* over the global map; local reactive avoidance from the costmap.
- Rate separation: scan 5 Hz, map integration 2–5 Hz, planning ~1 Hz / on demand, control loop as needed.
- **No loop closure.** Full SLAM (with loop closure) is out of scope for the ESP32. Realistic target is an occupancy grid with a dead-reckoning pose — good enough for a room and short runs. **Global maps are impossible without pose**, which is why v1 cannot map.

### Optional — IMU

An IMU (e.g. MPU6050) is an **inertial measurement unit**: gyroscope + accelerometer (some add a magnetometer). For a car, the yaw gyro is what matters — it measures rotation rate in the world, unlike wheel encoders which measure wheel rotation (and lie under slip). Fusing IMU yaw with encoders greatly stabilizes heading. It is **not a prerequisite**; the `PoseSource` seam already accommodates it.

## Home Assistant Integration

- **Map / scan view:** the device's `/` page in an `iframe`/`webpage` card, or an `image` card pointed at the JSON-rendering URL. No HA-side code or add-on.
- **Derived entities (native API):** a small set, throttled (~0.5–1 s) — scan rate, valid point count, nearest-obstacle distance and angle, "obstacle ahead" `binary_sensor`. These are for automations and logging.
- **Do not push raw scans through the native API / recorder.** Raw data goes over HTTP only; the recorder stays clean.
- Optional (later): expose `/map.json` or a rendered map once the grid exists.

## C++ Component: `lidar` *(planned)*

### Config schema *(planned)*

```python
CONFIG_SCHEMA = cv.Schema({
    cv.GenerateID(): cv.declare_id(Lidar),
    cv.Required(CONF_UART_ID): cv.use_id(uart.UARTComponent),
    cv.Required("motor_output"): cv.use_id(output.FloatOutput),
    cv.Optional("angle_offset", default=0.0): cv.float_,
    cv.Optional("mirror", default=False): cv.boolean,
    cv.Optional("min_range", default=50): cv.int_,       # mm
    cv.Optional("max_range", default=12000): cv.int_,    # mm
    cv.Optional("target_hz", default=5.0): cv.float_,
    cv.Optional("web_port", default=8080): cv.int_,
})
```

### Public API *(planned)*

```cpp
// Latest complete scan (front-buffer snapshot copy).
Scan latest_scan() const;

// Perception v1: nearest return in [a0,a1] deg; returns distance (mm) and sets angle.
uint16_t min_distance(float a0_deg, float a1_deg, float *out_angle_deg) const;
uint16_t front_clearance(float half_width_deg) const;

// Motor / scan-rate (mirrors the reference library).
void set_target_hz(float hz);
float get_scan_freq_hz() const;
```

### `loop()` *(planned)*

1. Drain all available UART bytes; run the packet state machine; on a completed rotation, publish a `Scan` snapshot (atomic swap).
2. Run the motor PID every 20 ms; write duty to the motor output.
3. Serve nothing here — HTTP runs in its own task and reads the snapshot under a lock/atomic pointer.

## Host Simulator *(planned)*

Reuse the weather-station `sim/` pattern: compile the **real** `lds02rr_driver.cpp`, `scan.cpp`, and `nav.cpp` on the host against mock ESPHome headers (mock `millis()`, mock UART callbacks, mock LEDC). Feed real and synthetic XV11 byte streams (we have both from the host bring-up) to exercise parsing, framing, filtering, front-clearance, and later the mapper/planner — with no car and no firmware build. This is a first-class deliverable, not an afterthought.

## Not Yet Implemented

- Camera entity rendering the scan (optional; only if extracting the viz frontend proves hard — it does not, so likely skipped).
- Occupancy grid persistence across reboots (`preferences`).
- Full SLAM with loop closure (explicitly out of scope on-device).
- Steering-servo integration and the resulting Ackermann odometry (v1.5).
- Encoder wiring + PCNT config.

## Debugging

- **Web:** `http://<device-ip>:<port>/` (live plot) and `/scan.json` (raw snapshot).
- **Entities:** scan rate, valid-point count, nearest obstacle (distance + angle), obstacle-ahead binary sensor.
- The same `/scan.json` can be pointed at by a host-side `lds2d viz` for cross-checking device output against the verified Python driver.

### Bring-up notes (learned the hard way)

- **Never put car components on GPIO1/GPIO3 while the logger is enabled** — those are the UART0 console pins. A GPIO switch on GPIO1 (TXD) reconfigures the pin away from UART0 mid-`setup()`, killing console output: every later panic prints into a dead line, so a deterministic boot-loop shows nothing but the ROM banner (`rst:0xc SW_CPU_RESET`) and looks like a crash at "Running through setup". An LEDC output on GPIO3 (RXD) fights the USB-bridge TX electrically — the terminal shows `[Warning: RX FRAMING ERROR]`. The car intentionally keeps GPIO1/GPIO3 (`gpio_pwm_l` on RXD, `sw_fw_r` on TXD), so the logger's UART sink stays permanently disabled (`baud_rate: 0`) and logs flow over WiFi only (`esphome.sh logs`). Console over USB prints boot messages until setup starts, then goes quiet — that is expected. Debug sessions that need a live UART console should temporarily move those two components to other pins.
- **The web server must not start in `setup()`.** `httpd_start()` opens a socket, which takes lwIP's tcpip core mutex — created only when the WiFi component runs its own setup, and WiFi (priority 250) runs *after* this component (600). Result: `configASSERT` in `xQueueSemaphoreTake` → `abort()` → silent reset. Fix: start the server on the first `loop()` tick, when every component has finished setup; `bind`/`listen` do not require an established WiFi connection.
- **Template numbers do not run `set_action` at boot.** `initial_value` only publishes the state; meanwhile `Servo::setup()` boots detached and drives its output to level 0 — so HA showed `Speed left/right` = 100 while the drive PWM was actually 0% until the number was nudged. Fix: an `on_boot` trigger (priority -100) re-applies each number's current state via `number.set`, which runs `set_action` unconditionally (`TemplateNumber::control()` has no same-value dedupe).

## Decisions locked

1. **Path B** — hand-written LDS02RR component; `kaiaai/LDS` is reference only, not vendored.
2. **ESP-IDF framework only** — no Arduino; use ESPHome primitives (UART, LEDC, `millis`/`delay`, PCNT, httpd).
3. **On-board PID @ 300 RPM / 5 Hz** — required by the hardware, fixes the measured over-speed degradation.
4. **Own HTTP server** on port 8080 (like `ws_screenshot`), serving `/` and `/scan.json`.
5. **`/scan.json` frozen** to the `lds2d` viz format.
6. **Static page embedded+gzipped** on the device — zero-dependency, works in HA via an iframe card.
7. **Navigation staged** v1 (reactive, no pose) → v1.5 (Ackermann odometry) → v2 (grid + planner).
8. **Pure Ackermann** drivetrain (front trapezoid + single servo, rear drive); encoders on the non-steered rear axle (confirmed), so odometry is differential. Encoders + steering servo, with PCNT and H-bridge signs, arrive in v1.5.
9. **Host sim harness** mirrors the `weather_station` pattern for hardware-free development.

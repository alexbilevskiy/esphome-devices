// Embedded radar page for the web server (served at "/").
//
// Single-file, dependency-free: canvas + poll loop, no external assets.
// Source: kaiaai/lds2d src/lds2d/viz.py INDEX_HTML (Apache-2.0), with the
// template tokens baked in for the LDS02RR on this device:
//   {{MODEL}} -> Xiaomi LDS02RR   (title + subtitle)
//   {{FLIP}}  -> false            (rotation ccw; flip if the plot mirrors)
//   {{RANGE}} -> 0                (auto-scale the range ring)
// If the plot ever comes out mirrored, rebuild with FLIP true (or make the
// token a config option) - the data itself is unaffected.
#pragma once

namespace esphome {
namespace lidar {

static const char PAGE_HTML[] = R"lidar_page(<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>LiDAR — Xiaomi LDS02RR</title>
<style>
  :root { color-scheme: dark; }
  html, body { margin: 0; height: 100%; background: #0b0e13; color: #c9d4e3;
    font: 14px/1.4 ui-monospace, "SF Mono", Menlo, Consolas, monospace; }
  #wrap { display: flex; flex-direction: column; align-items: center;
    justify-content: center; height: 100%; gap: 12px; }
  #hud { letter-spacing: .04em; }
  #hud b { color: #6cf0c2; }
  canvas { background: radial-gradient(circle at center, #11161f, #0b0e13 70%);
    border-radius: 50%; box-shadow: 0 0 60px #00000080; }
  .dim { color: #5b6776; }
</style>
</head>
<body>
<div id="wrap">
  <div id="hud" class="dim">connecting…</div>
  <canvas id="c" width="720" height="720"></canvas>
  <div class="dim">Xiaomi LDS02RR · range ring = <span id="ring">—</span> · drag-free, just watching</div>
</div>
<script>
const cv = document.getElementById("c"), ctx = cv.getContext("2d");
const hud = document.getElementById("hud"), ringLabel = document.getElementById("ring");
const CX = cv.width / 2, CY = cv.height / 2, R = cv.width / 2 - 16;
const FLIP = false;         // reverse the plotted rotation direction
const FIXED_RANGE = 0; // mm shown at the rim; 0 = auto-scale to the scan
let maxRange = 4000;           // tidy rim distance actually drawn
let smoothMax = 4000;          // damped max distance, so the scale doesn't jump

function niceRange(mm) {        // round up to a tidy ring distance
  const steps = [1000, 2000, 3000, 4000, 6000, 8000, 12000, 16000];
  for (const s of steps) if (mm <= s) return s;
  return Math.ceil(mm / 8000) * 8000;
}

function updateRange(scan) {   // grow at once, shrink slowly — see draw()
  if (FIXED_RANGE > 0) { maxRange = FIXED_RANGE; return; }
  if (!scan.points.length) return;
  let mx = 0; for (const p of scan.points) if (p.dist > mx) mx = p.dist;
  // Snap up immediately so the farthest point always fits, but ease back down
  // slowly: a wall point flickering out as someone walks by no longer makes the
  // whole plot pop to a smaller scale and back.
  if (mx > smoothMax) smoothMax = mx;
  else smoothMax += (mx - smoothMax) * 0.05;
  maxRange = niceRange(smoothMax);
}

function grid() {
  ctx.clearRect(0, 0, cv.width, cv.height);
  ctx.strokeStyle = "#1d2733"; ctx.fillStyle = "#3a4656"; ctx.lineWidth = 1;
  for (let k = 1; k <= 4; k++) {
    ctx.beginPath(); ctx.arc(CX, CY, R * k / 4, 0, 2 * Math.PI); ctx.stroke();
  }
  ctx.beginPath();
  ctx.moveTo(CX - R, CY); ctx.lineTo(CX + R, CY);
  ctx.moveTo(CX, CY - R); ctx.lineTo(CX, CY + R); ctx.stroke();
  ctx.fillText("0°", CX + 4, CY - R + 12);          // forward (sensor 0°) at top
}

function draw(scan) {
  updateRange(scan);
  ringLabel.textContent = (maxRange / 1000).toFixed(maxRange % 1000 ? 1 : 0) + " m";
  grid();
  for (const p of scan.points) {
    const ang = FLIP ? -p.angle : p.angle;
    const a = (ang - 90) * Math.PI / 180;            // 0° up, clockwise (FLIP reverses)
    const r = Math.min(p.dist / maxRange, 1) * R;
    const x = CX + r * Math.cos(a), y = CY + r * Math.sin(a);
    const t = Math.max(0.25, Math.min(1, p.quality / 200));
    ctx.fillStyle = "rgba(108,240,194," + t + ")";
    ctx.fillRect(x - 1.5, y - 1.5, 3, 3);
  }
  hud.innerHTML = "<b>" + scan.freq_hz.toFixed(1) + " Hz</b> · <b>" +
    scan.n + "</b> points";
}

async function tick() {
  try {
    const r = await fetch("/scan.json", { cache: "no-store" });
    draw(await r.json());
  } catch (e) {
    hud.textContent = "waiting for data…";
  }
}
grid();
setInterval(tick, 120);
tick();
</script>
</body>
</html>
)lidar_page";

}  // namespace lidar
}  // namespace esphome

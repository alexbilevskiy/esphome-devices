#pragma once

#include <cstdint>

// Host-simulation stand-in for esphome/core/component.h. The ws_* TUs include
// it (via ws_core.h) but use nothing from it except the millis() declaration
// the real header pulls in transitively (helpers.h) — the facade's Component
// base lives in the firmware build only. The definition is virtual-clock, see
// sim_main.cpp.

namespace esphome {
uint32_t millis();
}  // namespace esphome

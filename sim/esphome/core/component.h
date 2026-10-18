#pragma once

// Host-simulation stand-in for esphome/core/component.h. The ws_* TUs include
// it (via ws_core.h) but use nothing from it — the facade's Component base
// lives in the firmware build only.

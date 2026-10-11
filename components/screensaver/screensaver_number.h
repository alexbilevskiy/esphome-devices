#pragma once

#include "esphome/components/number/number.h"
#include "esphome/core/preferences.h"

#include "screensaver.h"

namespace esphome::screensaver {

/// The step-pace number entity (seconds): optimistic, restored across
/// reboots. The parent floors the value at its own minimum.
class ScreensaverNumber : public number::Number {
 public:
  explicit ScreensaverNumber(Screensaver *parent) : parent_(parent) {}

  /// Restore the persisted step pace and publish it; falls back to the
  /// parent's configured default on a fresh install. Called from the
  /// parent's setup().
  void restore() {
    this->pref_ = this->make_entity_preference<float>();
    float state = this->parent_->get_step_interval() / 1000.0f;
    this->pref_.load(&state);
    this->publish_state(state);
    this->parent_->set_step_interval((uint32_t) (state * 1000.0f));
  }

 protected:
  void control(float value) override {
    this->publish_state(value);
    this->parent_->set_step_interval((uint32_t) (value * 1000.0f));
    this->pref_.save(&value);
  }

  Screensaver *parent_;
  ESPPreferenceObject pref_;
};

}  // namespace esphome::screensaver

#pragma once

#include "esphome/components/select/select.h"
#include "esphome/core/preferences.h"

#include "screensaver.h"

namespace esphome::screensaver {

/// The mode select entity: optimistic, the state is restored across reboots.
class ScreensaverSelect : public select::Select {
 public:
  explicit ScreensaverSelect(Screensaver *parent) : parent_(parent) {}

  /// Restore the persisted mode and publish it; falls back to the parent's
  /// current mode on a fresh install. Called from the parent's setup().
  void restore() {
    this->pref_ = this->make_entity_preference<size_t>();
    size_t index = (size_t) this->parent_->get_mode();
    this->pref_.load(&index);
    if (index >= this->traits.get_options().size())
      index = (size_t) this->parent_->get_mode();
    this->parent_->set_mode((Mode) index);
    this->publish_state(index);
  }

 protected:
  void control(size_t index) override {
    this->parent_->set_mode((Mode) index);
    this->publish_state(index);
    this->pref_.save(&index);
  }

  Screensaver *parent_;
  ESPPreferenceObject pref_;
};

}  // namespace esphome::screensaver

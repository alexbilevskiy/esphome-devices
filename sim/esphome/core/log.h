#pragma once

// Host-simulation stand-in for esphome/core/log.h (sim/ mocks; the real
// header lives in esphome-dev). ESP_LOG* go to stderr; millis() is declared
// here and defined by the sim runner (virtual clock, +20 ms per render tick).

#include <cstdarg>
#include <cstdint>
#include <cstdio>

namespace esphome {

uint32_t millis();

inline void sim_log(char level, const char *tag, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
inline void sim_log(char level, const char *tag, const char *fmt, ...) {
  va_list args;
  va_start(args, fmt);
  std::fprintf(stderr, "[%c][%s] ", level, tag);
  std::vfprintf(stderr, fmt, args);
  std::fprintf(stderr, "\n");
  va_end(args);
}

}  // namespace esphome

#define ESP_LOGE(tag, ...) ::esphome::sim_log('E', tag, __VA_ARGS__)
#define ESP_LOGW(tag, ...) ::esphome::sim_log('W', tag, __VA_ARGS__)
#define ESP_LOGI(tag, ...) ::esphome::sim_log('I', tag, __VA_ARGS__)
#define ESP_LOGD(tag, ...) ::esphome::sim_log('D', tag, __VA_ARGS__)
#define ESP_LOGV(tag, ...) ::esphome::sim_log('V', tag, __VA_ARGS__)
#define ESP_LOGCONFIG(tag, ...) ::esphome::sim_log('C', tag, __VA_ARGS__)

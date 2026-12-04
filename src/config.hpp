#pragma once

#include "audio/eq_settings.hpp"

#include <string>

namespace radio {

struct AppConfig {
  std::string server_url;
  std::string username;
  std::string password;
  double volume = 0.8;
  bool minimal_player = false;
  // Track changes: 0 = gapless, 1..12 = crossfade seconds (DJ window).
  int crossfade_seconds = 0;
  audio::EqSettings eq;
};

class ConfigStore {
 public:
  static std::string path();
  static AppConfig load();
  static bool save(const AppConfig& config);
};

}  // namespace radio

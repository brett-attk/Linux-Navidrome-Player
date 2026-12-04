#include "config.hpp"

#include "util/log.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <system_error>
#include <nlohmann/json.hpp>

namespace fs = std::filesystem;

namespace radio {
namespace {

// A field of the wrong type keeps its default instead of discarding the
// fields after it (json::value throws on a type mismatch).
template <typename T>
T field_or(const nlohmann::json& j, const char* key, T fallback) {
  const auto it = j.find(key);
  if (it == j.end()) {
    return fallback;
  }
  try {
    return it->get<T>();
  } catch (...) {
    return fallback;
  }
}

nlohmann::json eq_to_json(const audio::EqSettings& eq) {
  nlohmann::json bands = nlohmann::json::array();
  for (double gain : eq.gains_db) {
    bands.push_back(gain);
  }
  return nlohmann::json{
      {"enabled", eq.enabled},
      {"preset", eq.preset},
      {"bands", std::move(bands)},
  };
}

audio::EqSettings eq_from_json(const nlohmann::json& j) {
  audio::EqSettings eq;
  if (!j.is_object()) {
    return eq;
  }
  eq.enabled = field_or(j, "enabled", false);
  eq.preset = field_or<std::string>(j, "preset", "Flat");
  if (j.contains("bands") && j["bands"].is_array()) {
    const auto& bands = j["bands"];
    for (std::size_t i = 0; i < audio::kEqBands && i < bands.size(); ++i) {
      if (bands[i].is_number()) {
        eq.gains_db[i] = bands[i].get<double>();
      }
    }
  } else if (const auto* preset = audio::find_eq_preset(eq.preset)) {
    eq.gains_db = preset->gains_db;
  }
  return eq;
}

}  // namespace

std::string ConfigStore::path() {
  const char* xdg = std::getenv("XDG_CONFIG_HOME");
  fs::path base;
  if (xdg && *xdg) {
    base = xdg;
  } else {
    const char* home = std::getenv("HOME");
    base = home ? fs::path(home) / ".config" : fs::path(".config");
  }
  return (base / "radio-player" / "config.json").string();
}

AppConfig ConfigStore::load() {
  AppConfig cfg;
  const auto file = path();
  std::ifstream in(file);
  if (!in) {
    return cfg;
  }

  try {
    nlohmann::json j;
    in >> j;
    if (!j.is_object()) {
      util::log_warn("config", "load failed: not a JSON object");
      return cfg;
    }
    cfg.server_url = field_or<std::string>(j, "server_url", "");
    cfg.username = field_or<std::string>(j, "username", "");
    cfg.password = field_or<std::string>(j, "password", "");
    cfg.volume = field_or(j, "volume", 0.8);
    cfg.minimal_player = field_or(j, "minimal_player", false);
    cfg.crossfade_seconds = std::clamp(field_or(j, "crossfade_seconds", 0), 0, 12);
    if (j.contains("eq")) {
      cfg.eq = eq_from_json(j["eq"]);
    }
  } catch (const std::exception& ex) {
    // Keep defaults on parse errors.
    util::log_warn("config", std::string{"load failed: "} + ex.what());
  } catch (...) {
    util::log_warn("config", "load failed: unknown error");
  }
  return cfg;
}

bool ConfigStore::save(const AppConfig& config) {
  try {
    const auto file = path();
    std::error_code ec;
    fs::create_directories(fs::path(file).parent_path(), ec);
    if (ec) {
      return false;
    }

    nlohmann::json j{
        {"server_url", config.server_url},
        {"username", config.username},
        {"password", config.password},
        {"volume", config.volume},
        {"minimal_player", config.minimal_player},
        {"crossfade_seconds", config.crossfade_seconds},
        {"eq", eq_to_json(config.eq)},
    };

    const auto tmp = file + ".tmp";
    {
      std::ofstream out(tmp, std::ios::trunc);
      if (!out) {
        return false;
      }
      // Holds the server password: owner-only, before anything is written.
      fs::permissions(tmp, fs::perms::owner_read | fs::perms::owner_write,
                      fs::perm_options::replace, ec);
      out << j.dump(2);
      if (!out) {
        fs::remove(tmp, ec);
        return false;
      }
    }
    fs::rename(tmp, file, ec);
    if (ec) {
      fs::remove(tmp, ec);
      return false;
    }
    return true;
  } catch (...) {
    return false;
  }
}

}  // namespace radio

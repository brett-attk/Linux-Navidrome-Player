#include "minitest.hpp"

#include "util/log.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

namespace fs = std::filesystem;

namespace {

std::string read_file(const fs::path& path) {
  std::ifstream in(path);
  return std::string((std::istreambuf_iterator<char>(in)),
                     std::istreambuf_iterator<char>());
}

}  // namespace

TEST(Log, writes_levels_and_categories) {
  const auto dir = fs::temp_directory_path() / "radio-player-log-test";
  std::error_code ec;
  fs::remove_all(dir, ec);
  fs::create_directories(dir, ec);
  const auto path = (dir / "test.log").string();

  radio::util::log_shutdown();
  radio::util::log_init_for_test(path);
  radio::util::log_debug("playback", "dbg detail");
  radio::util::log_info("ui", "hello info");
  radio::util::log_warn("http", "hello warning");
  radio::util::log_error("gst", "hello error");
  radio::util::log_warn("legacy without category");
  radio::util::log_shutdown();

  const std::string contents = read_file(path);
  CHECK(contents.find("[DEBUG] [playback] dbg detail") != std::string::npos);
  CHECK(contents.find("[INFO] [ui] hello info") != std::string::npos);
  CHECK(contents.find("[WARN] [http] hello warning") != std::string::npos);
  CHECK(contents.find("[ERROR] [gst] hello error") != std::string::npos);
  CHECK(contents.find("[WARN] [app] legacy without category") !=
        std::string::npos);
  CHECK(contents.find("[INFO] [app] starting") != std::string::npos);

  fs::remove_all(dir, ec);
}

TEST(Log, min_level_filters_debug) {
  const auto dir = fs::temp_directory_path() / "radio-player-log-filter-test";
  std::error_code ec;
  fs::remove_all(dir, ec);
  fs::create_directories(dir, ec);
  const auto path = (dir / "filter.log").string();

  radio::util::log_shutdown();
  radio::util::log_init_for_test(path);
  radio::util::log_set_min_level(radio::util::LogLevel::Info);
  radio::util::log_debug("playback", "should_not_appear");
  radio::util::log_info("playback", "should_appear");
  radio::util::log_shutdown();

  const std::string contents = read_file(path);
  CHECK(contents.find("should_not_appear") == std::string::npos);
  CHECK(contents.find("[INFO] [playback] should_appear") != std::string::npos);

  fs::remove_all(dir, ec);
}

// MainLoopWatchdog: a blocked main loop is logged once with the last noted
// UI action; a turning loop is not.

#include "minitest.hpp"
#include "fake_http_server.hpp"
#include "test_helpers.hpp"

#include "util/log.hpp"
#include "util/main_loop_watchdog.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>

using radio::test::pump_until;
using radio::util::MainLoopWatchdog;

namespace {

std::string read_file(const std::filesystem::path& path) {
  std::ifstream in(path);
  return std::string((std::istreambuf_iterator<char>(in)),
                     std::istreambuf_iterator<char>());
}

std::size_t count(const std::string& text, const std::string& needle) {
  std::size_t n = 0;
  for (auto pos = text.find(needle); pos != std::string::npos;
       pos = text.find(needle, pos + 1)) {
    ++n;
  }
  return n;
}

void pump_ms(int ms) {
  pump_until([] { return false; }, ms);
}

}  // namespace

TEST(MainLoopWatchdog, one_stall_logged_with_context_and_none_while_turning) {
  const auto dir = make_temp_dir("radio-player-watchdog-test");
  const auto path = dir / "test.log";
  radio::util::log_shutdown();
  radio::util::log_init_for_test(path.string());
  {
    MainLoopWatchdog watchdog(nullptr, {20, 150, 5000});
    pump_ms(300);
    CHECK_EQ(watchdog.stalls(), 0u);
    radio::util::watchdog_note("test op=block");
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    pump_ms(200);
    CHECK_EQ(watchdog.stalls(), 1u);
    CHECK(watchdog.worst_stall_ms() >= 250);
    CHECK_EQ(watchdog.hangs(), 0u);
  }
  radio::util::log_shutdown();
  const std::string log = read_file(path);
  CHECK_EQ(count(log, "[WARN] [perf] main loop stalled ms="), 1u);
  CHECK(log.find("context=test op=block") != std::string::npos);
  CHECK(log.find("main loop not responding") == std::string::npos);
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

TEST(MainLoopWatchdog, hang_reported_once_from_worker_then_stall_on_recovery) {
  const auto dir = make_temp_dir("radio-player-watchdog-hang-test");
  const auto path = dir / "test.log";
  radio::util::log_shutdown();
  radio::util::log_init_for_test(path.string());
  {
    MainLoopWatchdog watchdog(nullptr, {20, 100, 300});
    pump_ms(100);
    std::this_thread::sleep_for(std::chrono::milliseconds(800));
    CHECK_EQ(watchdog.hangs(), 1u);  // logged while still blocked
    pump_ms(100);
    CHECK_EQ(watchdog.hangs(), 1u);
    CHECK_EQ(watchdog.stalls(), 1u);
  }
  radio::util::log_shutdown();
  const std::string log = read_file(path);
  CHECK_EQ(count(log, "[ERROR] [perf] main loop not responding ms="), 1u);
  CHECK_EQ(count(log, "[WARN] [perf] main loop stalled ms="), 1u);
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

TEST(MainLoopWatchdog, note_is_trimmed_and_defaults_to_none) {
  radio::util::watchdog_note("");
  CHECK_EQ(radio::util::watchdog_last_note(), std::string("none"));
  radio::util::watchdog_note(std::string(500, 'x'));
  CHECK_EQ(radio::util::watchdog_last_note().size(), 160u);
  radio::util::watchdog_note("");
}

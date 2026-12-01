#include "minitest.hpp"

#include "util/log.hpp"

#include <glib.h>

#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <stdexcept>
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

int wait_child(pid_t pid) {
  int status = 0;
  const pid_t got = waitpid(pid, &status, 0);
  CHECK_EQ(got, pid);
  return status;
}

TEST(Log, fatal_signal_is_written_synchronously) {
  const auto dir = fs::temp_directory_path() / "radio-player-log-crash-test";
  std::error_code ec;
  fs::remove_all(dir, ec);
  fs::create_directories(dir, ec);
  const auto path = (dir / "crash.log").string();

  radio::util::log_shutdown();
  const pid_t pid = fork();
  CHECK(pid >= 0);
  if (pid <= 0) {
    if (pid == 0) {
      radio::util::log_init_for_test(path);
      radio::util::log_install_crash_handlers();
      raise(SIGSEGV);
      _exit(99);
    }
    return;
  }
  const int status = wait_child(pid);
  CHECK(WIFSIGNALED(status));
  CHECK_EQ(WTERMSIG(status), SIGSEGV);
  const std::string contents = read_file(path);
  CHECK(contents.find("[ERROR] [crash] fatal signal=SIGSEGV") != std::string::npos);
  CHECK(contents.find("fault_addr=") != std::string::npos);
  CHECK(contents.find("pid=") != std::string::npos);
  CHECK(contents.find("backtrace frames=") != std::string::npos);
  CHECK(contents.find("#0 ") != std::string::npos);
  CHECK(contents.find("module=/usr/") != std::string::npos ||
        contents.find("module=/home/") != std::string::npos ||
        contents.find("module=/lib/") != std::string::npos);

  fs::remove_all(dir, ec);
}

TEST(Log, exit_signal_is_recorded) {
  const auto dir = fs::temp_directory_path() / "radio-player-log-signal-test";
  std::error_code ec;
  fs::remove_all(dir, ec);
  fs::create_directories(dir, ec);
  const auto path = (dir / "term.log").string();

  radio::util::log_shutdown();
  const pid_t pid = fork();
  CHECK(pid >= 0);
  if (pid <= 0) {
    if (pid == 0) {
      radio::util::log_init_for_test(path);
      radio::util::log_install_crash_handlers();
      raise(SIGTERM);
      _exit(99);
    }
    return;
  }
  const int status = wait_child(pid);
  CHECK(WIFSIGNALED(status));
  CHECK_EQ(WTERMSIG(status), SIGTERM);
  const std::string contents = read_file(path);
  CHECK(contents.find("[ERROR] [crash] exit signal=SIGTERM") != std::string::npos);
  CHECK(contents.find("code=SI_TKILL") != std::string::npos ||
        contents.find("code=SI_USER") != std::string::npos);
  CHECK(contents.find("backtrace frames=") == std::string::npos);

  fs::remove_all(dir, ec);
}

TEST(Log, uncaught_exception_is_recorded) {
  const auto dir = fs::temp_directory_path() / "radio-player-log-except-test";
  std::error_code ec;
  fs::remove_all(dir, ec);
  fs::create_directories(dir, ec);
  const auto path = (dir / "except.log").string();

  radio::util::log_shutdown();
  const pid_t pid = fork();
  CHECK(pid >= 0);
  if (pid <= 0) {
    if (pid == 0) {
      radio::util::log_init_for_test(path);
      radio::util::log_install_crash_handlers();
      try {
        throw std::runtime_error("boom-crash-test");
      } catch (...) {
        std::terminate();
      }
      _exit(99);
    }
    return;
  }
  const int status = wait_child(pid);
  CHECK(WIFSIGNALED(status));
  CHECK_EQ(WTERMSIG(status), SIGABRT);
  const std::string contents = read_file(path);
  CHECK(contents.find("uncaught exception: boom-crash-test") != std::string::npos);
  CHECK(contents.find("fatal signal=SIGABRT") != std::string::npos);

  fs::remove_all(dir, ec);
}

TEST(Log, glib_warnings_are_copied_into_the_log) {
  const auto dir = fs::temp_directory_path() / "radio-player-log-glib-test";
  std::error_code ec;
  fs::remove_all(dir, ec);
  fs::create_directories(dir, ec);
  const auto path = (dir / "glib.log").string();

  radio::util::log_shutdown();
  radio::util::log_init_for_test(path);
  radio::util::log_install_glib_logger();
  g_log("Gdk", G_LOG_LEVEL_WARNING,
        "vkAcquireNextImageKHR(): swapchain (VK_SUBOPTIMAL_KHR)");
  g_log("Gtk", G_LOG_LEVEL_CRITICAL, "radio-glib-critical-probe");
  radio::util::log_shutdown();

  const std::string contents = read_file(path);
  CHECK(contents.find("[WARN] [Gdk]") != std::string::npos);
  CHECK(contents.find("VK_SUBOPTIMAL_KHR") != std::string::npos);
  CHECK(contents.find("[ERROR] [Gtk]") != std::string::npos);
  CHECK(contents.find("radio-glib-critical-probe") != std::string::npos);

  fs::remove_all(dir, ec);
}

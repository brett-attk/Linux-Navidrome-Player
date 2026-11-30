#include "util/log.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <random>
#include <string>
#include <system_error>
#include <thread>
#include <unistd.h>

namespace fs = std::filesystem;

namespace radio::util {
namespace {

constexpr std::size_t kMaxQueuedLines = 512;
constexpr std::uintmax_t kRotateBytes = 2 * 1024 * 1024;  // 2 MiB

std::mutex g_mu;
std::condition_variable g_cv;
std::deque<std::string> g_queue;
std::thread g_writer;
std::atomic<bool> g_running{false};
std::atomic<bool> g_drop_notified{false};
std::atomic<int> g_min_level{static_cast<int>(LogLevel::Info)};
bool g_min_level_override = false;
std::string g_path;
std::string g_path_override;
std::string g_run_id;
bool g_started = false;

std::string default_log_path() {
  const char* xdg = std::getenv("XDG_STATE_HOME");
  fs::path base;
  if (xdg && *xdg) {
    base = xdg;
  } else {
    const char* home = std::getenv("HOME");
    base = home ? fs::path(home) / ".local" / "state"
                : fs::path(".local") / "state";
  }
  return (base / "radio-player" / "radio-player.log").string();
}

std::string level_tag(LogLevel level) {
  switch (level) {
    case LogLevel::Debug:
      return "DEBUG";
    case LogLevel::Info:
      return "INFO";
    case LogLevel::Warning:
      return "WARN";
    case LogLevel::Error:
      return "ERROR";
  }
  return "ERROR";
}

const char* level_name(LogLevel level) {
  switch (level) {
    case LogLevel::Debug:
      return "debug";
    case LogLevel::Info:
      return "info";
    case LogLevel::Warning:
      return "warn";
    case LogLevel::Error:
      return "error";
  }
  return "error";
}

LogLevel parse_level_env(const char* raw) {
  if (raw == nullptr || *raw == '\0') {
    return LogLevel::Info;
  }
  std::string v = raw;
  for (char& c : v) {
    if (c >= 'A' && c <= 'Z') {
      c = static_cast<char>(c - 'A' + 'a');
    }
  }
  if (v == "debug" || v == "dbg") {
    return LogLevel::Debug;
  }
  if (v == "info") {
    return LogLevel::Info;
  }
  if (v == "warn" || v == "warning") {
    return LogLevel::Warning;
  }
  if (v == "error" || v == "err") {
    return LogLevel::Error;
  }
  return LogLevel::Info;
}

std::string make_run_id() {
  static constexpr char kHex[] = "0123456789abcdef";
  std::random_device rd;
  std::mt19937 gen(rd());
  std::uniform_int_distribution<int> dist(0, 15);
  std::string id(8, '0');
  for (char& c : id) {
    c = kHex[dist(gen)];
  }
  return id;
}

std::string utc_timestamp() {
  using clock = std::chrono::system_clock;
  const auto now = clock::now();
  const std::time_t t = clock::to_time_t(now);
  std::tm tm{};
  gmtime_r(&t, &tm);
  char buf[32];
  if (std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm) == 0) {
    return "unknown-time";
  }
  return buf;
}

void rotate_if_needed(const std::string& path) {
  std::error_code ec;
  if (!fs::exists(path, ec)) {
    return;
  }
  const auto size = fs::file_size(path, ec);
  if (ec || size < kRotateBytes) {
    return;
  }
  const fs::path rotated = fs::path(path).string() + ".old";
  fs::remove(rotated, ec);
  fs::rename(path, rotated, ec);
}

void writer_main(std::string path) {
  std::ofstream out(path, std::ios::out | std::ios::app);
  while (true) {
    std::deque<std::string> batch;
    {
      std::unique_lock<std::mutex> lock(g_mu);
      g_cv.wait(lock, [] {
        return !g_queue.empty() || !g_running.load(std::memory_order_relaxed);
      });
      if (g_queue.empty() && !g_running.load(std::memory_order_relaxed)) {
        break;
      }
      batch.swap(g_queue);
    }
    if (!out) {
      continue;
    }
    for (const auto& line : batch) {
      out << line << '\n';
    }
    out.flush();
  }
}

void enqueue_line_unlocked(std::string line) {
  if (!g_running.load(std::memory_order_relaxed)) {
    return;
  }
  if (g_queue.size() >= kMaxQueuedLines) {
    g_queue.pop_front();
    if (!g_drop_notified.exchange(true, std::memory_order_relaxed)) {
      g_queue.push_back(utc_timestamp() +
                        " [WARN] [log] queue full; older lines were dropped");
      if (g_queue.size() >= kMaxQueuedLines) {
        g_queue.pop_front();
      }
    }
  }
  g_queue.push_back(std::move(line));
}

void start_writer_unlocked() {
  if (g_started) {
    return;
  }
  g_path = g_path_override.empty() ? default_log_path() : g_path_override;
  if (g_run_id.empty()) {
    g_run_id = make_run_id();
  }
  if (!g_min_level_override) {
    g_min_level.store(
        static_cast<int>(parse_level_env(std::getenv("RADIO_LOG_LEVEL"))),
        std::memory_order_relaxed);
  }
  std::error_code ec;
  fs::create_directories(fs::path(g_path).parent_path(), ec);
  rotate_if_needed(g_path);
  g_running.store(true, std::memory_order_relaxed);
  g_drop_notified.store(false, std::memory_order_relaxed);
  g_writer = std::thread(writer_main, g_path);
  g_started = true;
}

}  // namespace

void log_set_path_for_test(std::string path) {
  std::lock_guard<std::mutex> lock(g_mu);
  g_path_override = std::move(path);
}

void log_init_for_test(std::string path) {
  log_set_path_for_test(std::move(path));
  // Tests force Debug regardless of RADIO_LOG_LEVEL in the environment.
  log_set_min_level(LogLevel::Debug);
  log_init();
}

void log_set_min_level(LogLevel level) {
  g_min_level_override = true;
  g_min_level.store(static_cast<int>(level), std::memory_order_relaxed);
}

LogLevel log_min_level() {
  return static_cast<LogLevel>(g_min_level.load(std::memory_order_relaxed));
}

void log_init() {
  {
    std::lock_guard<std::mutex> lock(g_mu);
    start_writer_unlocked();
    const auto level =
        static_cast<LogLevel>(g_min_level.load(std::memory_order_relaxed));
    std::string banner = utc_timestamp();
    banner += " [INFO] [app] starting pid=";
    banner += std::to_string(static_cast<long>(getpid()));
    banner += " run=";
    banner += g_run_id;
    banner += " min_level=";
    banner += level_name(level);
    banner += " path=";
    banner += g_path;
    enqueue_line_unlocked(std::move(banner));
  }
  g_cv.notify_one();
}

void log_shutdown() {
  std::thread writer;
  {
    std::lock_guard<std::mutex> lock(g_mu);
    if (!g_started) {
      return;
    }
    enqueue_line_unlocked(utc_timestamp() +
                          " [INFO] [app] shutting down run=" + g_run_id);
    g_running.store(false, std::memory_order_relaxed);
    writer = std::move(g_writer);
    g_started = false;
  }
  g_cv.notify_all();
  if (writer.joinable()) {
    writer.join();
  }
}

std::string log_path() {
  std::lock_guard<std::mutex> lock(g_mu);
  if (!g_path.empty()) {
    return g_path;
  }
  if (!g_path_override.empty()) {
    return g_path_override;
  }
  return default_log_path();
}

std::string log_run_id() {
  std::lock_guard<std::mutex> lock(g_mu);
  return g_run_id;
}

void log_message(LogLevel level, std::string_view message) {
  log_message(level, "app", message);
}

void log_message(LogLevel level, std::string_view category,
                 std::string_view message) {
  if (message.empty()) {
    return;
  }
  if (static_cast<int>(level) < g_min_level.load(std::memory_order_relaxed)) {
    return;
  }

  const std::string_view cat = category.empty() ? "app" : category;
  std::string line = utc_timestamp();
  line += " [";
  line += level_tag(level);
  line += "] [";
  line.append(cat.data(), cat.size());
  line += "] ";
  line.append(message.data(), message.size());

  {
    std::lock_guard<std::mutex> lock(g_mu);
    if (!g_started) {
      start_writer_unlocked();
    }
    enqueue_line_unlocked(std::move(line));
  }
  g_cv.notify_one();
}

}  // namespace radio::util

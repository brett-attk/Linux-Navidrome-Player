#pragma once

#include <string>
#include <string_view>

namespace radio::util {

enum class LogLevel { Debug, Info, Warning, Error };

// Thread-safe file logger. Callers enqueue lines only; a background writer
// owns all disk I/O so logging cannot stall playback/UI for filesystem waits.
//
// Format:  <utc> [<LEVEL>] [<category>] <message>
// Min level: RADIO_LOG_LEVEL=debug|info|warn|error (default info).
void log_init();
void log_shutdown();

// Override path (used by tests). Call before log_init(), or instead of it
// via log_init_for_test().
void log_set_path_for_test(std::string path);
void log_init_for_test(std::string path);

// Override min level (tests). Takes effect immediately.
void log_set_min_level(LogLevel level);
LogLevel log_min_level();

std::string log_path();
std::string log_run_id();

void log_message(LogLevel level, std::string_view category,
                 std::string_view message);
void log_message(LogLevel level, std::string_view message);

inline void log_debug(std::string_view category, std::string_view message) {
  log_message(LogLevel::Debug, category, message);
}
inline void log_debug(std::string_view message) {
  log_message(LogLevel::Debug, message);
}

inline void log_info(std::string_view category, std::string_view message) {
  log_message(LogLevel::Info, category, message);
}
inline void log_info(std::string_view message) {
  log_message(LogLevel::Info, message);
}

inline void log_warn(std::string_view category, std::string_view message) {
  log_message(LogLevel::Warning, category, message);
}
inline void log_warn(std::string_view message) {
  log_message(LogLevel::Warning, message);
}

inline void log_error(std::string_view category, std::string_view message) {
  log_message(LogLevel::Error, category, message);
}
inline void log_error(std::string_view message) {
  log_message(LogLevel::Error, message);
}

}  // namespace radio::util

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

// After log_init(). Fatal signals (with the fault address, the library that
// owned the instruction, and a backtrace), SIGTERM/SIGINT/SIGHUP, and
// uncaught exceptions are appended with write(), not the background queue,
// so a crash cannot drop them. A process that exits without log_shutdown()
// leaves an "exit without log_shutdown" line. SIGKILL cannot be caught.
void log_install_crash_handlers();

// After log_init(). Copies GLib, GTK, and GDK warnings and worse into this
// log. Critical and error messages are written synchronously because GLib
// may abort as soon as the handler returns.
void log_install_glib_logger();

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

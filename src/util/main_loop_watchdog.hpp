#pragma once

// Notices when the GLib main loop stops turning (a long handler, a big
// synchronous job) and logs it, so a UI stall can be traced to the action
// that caused it. Diagnostic only: audio runs on GStreamer threads and never
// waits for it.
//
//   [WARN] [perf] main loop stalled ms=<n> context=<last noted action>
//
// is logged once per stall, from the main thread, when the loop recovers.
// If the loop stays blocked past `hang_ms`, a worker thread also logs
//   [ERROR] [perf] main loop not responding ms=<n> context=<...>
// once, so a hang is visible even if it never recovers.

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

#include <glib.h>

namespace radio::util {

// Records what the UI was doing last ("dj op=move", "play_current", ...).
// Cheap and thread-safe; the watchdog quotes it when it reports a stall.
void watchdog_note(std::string_view what);
std::string watchdog_last_note();

class MainLoopWatchdog {
 public:
  struct Options {
    int tick_ms = 100;   // how often the main loop is pinged
    int stall_ms = 250;  // lateness beyond the tick that counts as a stall
    int hang_ms = 2000;  // still blocked after this long: log from the worker
  };

  // Attaches to `context` (nullptr = the default main context).
  explicit MainLoopWatchdog(GMainContext* context = nullptr);
  MainLoopWatchdog(GMainContext* context, Options options);
  ~MainLoopWatchdog();
  MainLoopWatchdog(const MainLoopWatchdog&) = delete;
  MainLoopWatchdog& operator=(const MainLoopWatchdog&) = delete;

  // Stalls reported so far (for tests).
  std::uint64_t stalls() const { return stalls_.load(); }
  std::uint64_t hangs() const { return hangs_.load(); }
  // Longest stall seen, in ms.
  std::int64_t worst_stall_ms() const { return worst_ms_.load(); }

 private:
  static gboolean on_tick(gpointer self);
  void worker_main();
  static std::int64_t now_ms();

  Options options_;
  GSource* source_ = nullptr;
  std::atomic<std::int64_t> last_tick_ms_{0};
  std::atomic<std::uint64_t> stalls_{0};
  std::atomic<std::uint64_t> hangs_{0};
  std::atomic<std::int64_t> worst_ms_{0};
  std::atomic<bool> hang_reported_{false};
  std::mutex mu_;
  std::condition_variable cv_;
  bool stopping_ = false;
  std::thread worker_;
};

}  // namespace radio::util

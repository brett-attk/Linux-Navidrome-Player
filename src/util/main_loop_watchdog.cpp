#include "util/main_loop_watchdog.hpp"

#include "util/log.hpp"

#include <algorithm>
#include <chrono>

namespace radio::util {
namespace {

std::mutex g_note_mu;
std::string g_note;  // guarded by g_note_mu

}  // namespace

void watchdog_note(std::string_view what) {
  std::lock_guard<std::mutex> lock(g_note_mu);
  g_note.assign(what.substr(0, 160));
}

std::string watchdog_last_note() {
  std::lock_guard<std::mutex> lock(g_note_mu);
  return g_note.empty() ? std::string{"none"} : g_note;
}

MainLoopWatchdog::MainLoopWatchdog(GMainContext* context)
    : MainLoopWatchdog(context, Options{}) {}

MainLoopWatchdog::MainLoopWatchdog(GMainContext* context, Options options)
    : options_(options) {
  options_.tick_ms = std::max(10, options_.tick_ms);
  options_.stall_ms = std::max(options_.tick_ms, options_.stall_ms);
  options_.hang_ms = std::max(options_.stall_ms, options_.hang_ms);
  last_tick_ms_ = now_ms();
  source_ = g_timeout_source_new(static_cast<guint>(options_.tick_ms));
  g_source_set_callback(source_, &MainLoopWatchdog::on_tick, this, nullptr);
  g_source_attach(source_, context);
  worker_ = std::thread([this] { worker_main(); });
  log_info("perf", "main loop watchdog on tick_ms=" +
                       std::to_string(options_.tick_ms) +
                       " stall_ms=" + std::to_string(options_.stall_ms) +
                       " hang_ms=" + std::to_string(options_.hang_ms));
}

MainLoopWatchdog::~MainLoopWatchdog() {
  {
    std::lock_guard<std::mutex> lock(mu_);
    stopping_ = true;
  }
  cv_.notify_all();
  if (worker_.joinable()) {
    worker_.join();
  }
  if (source_ != nullptr) {
    g_source_destroy(source_);
    g_source_unref(source_);
    source_ = nullptr;
  }
}

std::int64_t MainLoopWatchdog::now_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

gboolean MainLoopWatchdog::on_tick(gpointer self) {
  auto* w = static_cast<MainLoopWatchdog*>(self);
  const std::int64_t now = now_ms();
  const std::int64_t late = now - w->last_tick_ms_.load() - w->options_.tick_ms;
  w->last_tick_ms_ = now;
  w->hang_reported_ = false;
  if (late > w->options_.stall_ms) {
    ++w->stalls_;
    std::int64_t worst = w->worst_ms_.load();
    while (late > worst && !w->worst_ms_.compare_exchange_weak(worst, late)) {
    }
    log_warn("perf", "main loop stalled ms=" + std::to_string(late) +
                         " context=" + watchdog_last_note());
  }
  return G_SOURCE_CONTINUE;
}

void MainLoopWatchdog::worker_main() {
  std::unique_lock<std::mutex> lock(mu_);
  const auto poll = std::chrono::milliseconds(std::max(10, options_.tick_ms / 2));
  while (!cv_.wait_for(lock, poll, [this] { return stopping_; })) {
    const std::int64_t blocked = now_ms() - last_tick_ms_.load();
    if (blocked > options_.hang_ms && !hang_reported_.exchange(true)) {
      ++hangs_;
      log_error("perf", "main loop not responding ms=" + std::to_string(blocked) +
                            " context=" + watchdog_last_note());
    }
  }
}

}  // namespace radio::util

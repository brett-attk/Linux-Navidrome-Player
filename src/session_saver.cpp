#include "session_saver.hpp"

#include "util/log.hpp"

#include <chrono>

namespace radio {

SessionSaver::SessionSaver() : worker_([this] { worker_main(); }) {}

SessionSaver::~SessionSaver() {
  {
    std::lock_guard<std::mutex> lock(mu_);
    stopping_ = true;
  }
  cv_.notify_all();
  if (worker_.joinable()) {
    worker_.join();  // the worker drains pending_ before it exits
  }
}

void SessionSaver::save(PlaybackSession session) {
  {
    std::lock_guard<std::mutex> lock(mu_);
    pending_ = Request{false, std::move(session)};
    ++requested_;
  }
  cv_.notify_all();
}

void SessionSaver::clear() {
  {
    std::lock_guard<std::mutex> lock(mu_);
    pending_ = Request{true, {}};
    ++requested_;
  }
  cv_.notify_all();
}

void SessionSaver::flush() {
  std::unique_lock<std::mutex> lock(mu_);
  const std::uint64_t target = requested_;
  cv_.wait(lock, [&] { return done_ >= target; });
}

std::uint64_t SessionSaver::writes() const {
  std::lock_guard<std::mutex> lock(mu_);
  return writes_;
}

void SessionSaver::worker_main() {
  std::unique_lock<std::mutex> lock(mu_);
  for (;;) {
    cv_.wait(lock, [&] { return pending_.has_value() || stopping_; });
    if (!pending_) {
      return;  // stopping with nothing left
    }
    Request req = std::move(*pending_);
    pending_.reset();
    const std::uint64_t covers = requested_;
    lock.unlock();

    const auto t0 = std::chrono::steady_clock::now();
    bool ok = true;
    if (req.clear) {
      SessionStore::clear();
    } else {
      ok = SessionStore::save(req.session);
    }
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t0)
                        .count();
    if (!ok) {
      util::log_warn("session", "save failed songs=" + std::to_string(req.session.songs.size()));
    } else if (ms >= 100) {
      util::log_debug("session", "slow write songs=" + std::to_string(req.session.songs.size()) +
                                     " ms=" + std::to_string(ms));
    }

    lock.lock();
    ++writes_;
    // Requests up to `covers` were folded into this write; newer ones are
    // still in pending_.
    done_ = covers;
    cv_.notify_all();
  }
}

}  // namespace radio

#pragma once

// Writes the playback session on a background thread.
//
// A big queue (thousands of songs) takes hundreds of milliseconds to turn
// into JSON and write; on the GTK main thread that would stall the UI and
// delay the playback callbacks. The main thread only hands over a copy;
// the newest pending request wins (older unsaved ones are dropped), and
// clear() is ordered with saves so a late save can't bring back a cleared
// session.

#include "session.hpp"

#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <thread>

namespace radio {

class SessionSaver {
 public:
  SessionSaver();
  // Writes anything still pending, then stops the thread.
  ~SessionSaver();
  SessionSaver(const SessionSaver&) = delete;
  SessionSaver& operator=(const SessionSaver&) = delete;

  void save(PlaybackSession session);
  void clear();
  // Blocks until every request made so far is on disk.
  void flush();

  // For tests: writes done (saves and clears).
  std::uint64_t writes() const;

 private:
  struct Request {
    bool clear = false;
    PlaybackSession session;
  };
  void worker_main();

  mutable std::mutex mu_;
  std::condition_variable cv_;
  std::optional<Request> pending_;  // guarded by mu_
  std::uint64_t requested_ = 0;     // guarded by mu_
  std::uint64_t done_ = 0;          // guarded by mu_
  std::uint64_t writes_ = 0;        // guarded by mu_
  bool stopping_ = false;           // guarded by mu_
  std::thread worker_;
};

}  // namespace radio

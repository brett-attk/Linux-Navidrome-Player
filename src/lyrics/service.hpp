#pragma once

#include "lyrics/fetcher.hpp"
#include "lyrics/store.hpp"
#include "subsonic/models.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <string>
#include <thread>
#include <vector>

namespace radio::lyrics {

// Resolves lyrics for the current track: local store first, then LRCLIB on a
// background worker. Results are delivered on the GLib main thread via idle.
class LyricsService {
 public:
  using ReadyCb = std::function<void(const LyricsDocument& doc,
                                     const std::vector<LyricsSourceOption>& sources)>;

  LyricsService();
  ~LyricsService();

  LyricsService(const LyricsService&) = delete;
  LyricsService& operator=(const LyricsService&) = delete;

  void set_ready_callback(ReadyCb cb);

  // Begin resolve for song. Ignores empty id. Stale results for older songs
  // are dropped when a newer request is in flight.
  void request(const subsonic::Song& song);

  // Switch to a specific LRCLIB record id (from the source dropdown).
  void select_source(const subsonic::Song& song, std::int64_t external_id);

  // Forget in-flight interest (e.g. stop). Does not delete store files.
  void cancel();

  struct Job {
    subsonic::Song song;
    unsigned generation = 0;
    bool force_fetch = false;
    bool sources_only = false;
    std::optional<std::int64_t> select_id;
    std::optional<LyricsDocument> fallback;
  };

  struct SharedState {
    std::mutex mu;
    std::condition_variable cv;
    ReadyCb ready_cb;
    std::queue<Job> jobs;
    bool stop = false;
    unsigned generation = 0;
    std::string interested_song_id;
    std::atomic<bool> alive{true};
    // Cancelled by ~LyricsService so the join does not wait out an LRCLIB
    // request (20 s timeout).
    GCancellable* cancel = g_cancellable_new();

    SharedState() = default;
    SharedState(const SharedState&) = delete;
    SharedState& operator=(const SharedState&) = delete;
    ~SharedState() { g_clear_object(&cancel); }
  };

 private:
  static void worker_main(std::shared_ptr<SharedState> state);
  static void post_ready(const std::shared_ptr<SharedState>& state,
                         LyricsDocument doc,
                         std::vector<LyricsSourceOption> sources,
                         unsigned generation);
  void enqueue(Job job);

  std::shared_ptr<SharedState> state_;
  std::thread worker_;
};

}  // namespace radio::lyrics

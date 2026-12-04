#pragma once

// Two-deck playback for gapless and crossfaded track changes.
//
// Transport has the Player methods MainWindow uses and forwards them to the
// *active* deck. Volume and EQ go to both decks.
//
// Crossfade 0 = gapless: the active deck's playbin moves to the next URI
// itself ("about-to-finish", streaming thread).
//
// Crossfade N > 0: about 10 s before the fade point a main-thread check
// prerolls the next URI on the idle deck (paused, silent, buffered) and
// schedules both fade ramps in stream time on the decks' fade elements. A
// worker thread then starts the idle deck at the fade point. So the moment
// the fade begins, and the fade itself, never wait for the GTK main loop.
// The main thread only swaps which deck is "active" afterwards and stops
// the outgoing deck once it has faded out.
//
// Any user action during a fade (pause, seek, play, stop) first finishes it:
// the outgoing deck stops and the incoming one continues at full level.

#include "audio/player.hpp"

#include <glib.h>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace radio::audio {

class Transport {
 public:
  using StateCb = Player::StateCb;
  using ProgressCb = Player::ProgressCb;
  using EosCb = Player::EosCb;
  using ErrorCb = Player::ErrorCb;
  // The next track has started (gapless switch or crossfade start). Fires
  // once per automatic transition, on the main thread, with the tag given
  // to set_next_uri() for the song that actually started. In gapless mode
  // playbin may commit to the next song early ("about-to-finish"), so if
  // the queue changed after that the tag tells the caller which song it got.
  using TrackStartedCb = std::function<void(const std::string& tag)>;

  // How long before the fade point the next deck is prerolled.
  static constexpr std::int64_t kPrerollLeadNs = 10'000'000'000LL;
  static constexpr int kMaxCrossfadeSeconds = 12;
  // Back-to-back switch: start the next deck this much before the end so
  // the old one's EOS never wins the race.
  static constexpr std::int64_t kSwitchLeadNs = 30'000'000LL;

  Transport();
  ~Transport();
  Transport(const Transport&) = delete;
  Transport& operator=(const Transport&) = delete;

  void set_state_callback(StateCb cb);
  void set_progress_callback(ProgressCb cb);
  void set_eos_callback(EosCb cb);
  void set_error_callback(ErrorCb cb);
  void set_track_started_callback(TrackStartedCb cb);

  void play_uri(const std::string& uri, std::int64_t start_position_ns = -1);
  void pause();
  void resume();
  void stop();
  void toggle_pause();
  void seek(double fraction);
  void seek_ns(std::int64_t position_ns);
  void set_volume(double volume);
  double volume() const;
  void set_eq(const EqSettings& settings);

  std::int64_t position_ns() const;
  // Audible position of the active deck (Player::output_position_ns), or
  // position_ns() while that is unknown.
  std::int64_t output_position_ns() const;
  std::int64_t duration_ns() const;
  std::int64_t output_latency_ns() const;
  State state() const;
  bool pull_beat_levels(BeatLevels& out);

  // 0 = gapless, 1..12 = crossfade seconds (clamped).
  void set_crossfade_seconds(int seconds);
  int crossfade_seconds() const { return crossfade_s_; }
  // URI of the song after the current one; "" = none. Call whenever the
  // queue or current song changes.
  void set_next_uri(std::string uri, std::string tag = {});

  // For tests and logs.
  int active_deck() const { return active_; }
  const Player& deck(int index) const { return *decks_[static_cast<std::size_t>(index & 1)]; }
  bool fading() const { return fading_; }
  bool incoming_prerolled() const;

 private:
  enum class Phase { Idle, Prerolling, Armed };

  Player& active() { return *decks_[static_cast<std::size_t>(active_)]; }
  const Player& active() const { return *decks_[static_cast<std::size_t>(active_)]; }
  Player& idle() { return *decks_[static_cast<std::size_t>(1 - active_)]; }

  void wire_deck(int index);
  void on_deck_state(int index, State state);
  void on_deck_progress(int index, std::int64_t pos, std::int64_t dur);
  void on_deck_eos(int index);
  void on_deck_error(int index, const std::string& message);
  void on_deck_track_started(int index, const std::string& tag);

  bool on_check();  // main thread, every 250 ms
  void apply_gapless_uri();
  // False if the worker already started the incoming deck.
  bool arm(std::int64_t delay_ns, int deck);
  void disarm();
  // Cancels a prepared (not yet started) crossfade.
  void cancel_pending(const char* why);
  // Before any user action: complete a crossfade already under way.
  void settle(const char* why);
  void on_fade_started();  // main thread, after the worker started the deck
  void finish_fade(const char* why);
  // Fallbacks: let playbin switch by itself / start the next deck at once.
  void fall_back_to_gapless(const char* why);
  void fire_now(const char* why);
  void worker_main();

  std::array<std::unique_ptr<Player>, 2> decks_;
  int active_ = 0;
  int crossfade_s_ = 0;
  std::string next_uri_;
  std::string next_tag_;
  std::string idle_uri_;           // what the idle deck holds (prerolled)
  std::string idle_tag_;
  std::string failed_uri_;         // incoming deck failed on it: no retry
  Phase phase_ = Phase::Idle;
  bool outgoing_ramp_set_ = false;
  bool fading_ = false;            // both decks audible
  int outgoing_ = -1;              // deck fading out while fading_
  std::int64_t planned_fade_ns_ = 0;
  bool preroll_ready_logged_ = false;
  unsigned check_id_ = 0;
  unsigned finish_id_ = 0;
  double volume_ = 0.8;

  StateCb state_cb_;
  ProgressCb progress_cb_;
  EosCb eos_cb_;
  ErrorCb error_cb_;
  TrackStartedCb track_started_cb_;

  // Worker thread that starts the incoming deck at the fade point.
  GMainContext* main_context_ = nullptr;
  std::shared_ptr<std::atomic<bool>> alive_;
  std::mutex mu_;
  std::condition_variable cv_;
  bool stopping_ = false;                              // guarded by mu_
  bool armed_ = false;                                 // guarded by mu_
  std::chrono::steady_clock::time_point deadline_{};   // guarded by mu_
  int armed_deck_ = -1;                                // guarded by mu_
  std::atomic<bool> fade_started_{false};
  std::atomic<std::int64_t> fire_late_ms_{0};
  std::thread worker_;
};

}  // namespace radio::audio

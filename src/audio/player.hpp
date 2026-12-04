#pragma once

#include "audio/eq_settings.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

namespace radio::audio {

enum class State {
  Stopped,
  Playing,
  Paused,
};

// Lightweight bass/overall energy for UI visualizers. Captured off the
// playback path and polled from the UI thread.
struct BeatLevels {
  float bass = 0.0f;     // 0..1
  float overall = 0.0f;  // 0..1
};

// Network + decode cushion targets for smooth HTTP streaming.
// playbin flag bits match GstPlayFlags (download=1<<7, buffering=1<<8).
inline constexpr int kPlayFlagDownload = 1 << 7;
inline constexpr int kPlayFlagBuffering = 1 << 8;
inline constexpr std::int64_t kNetworkBufferDurationNs =
    10LL * 1000000000LL;                 // 10s progressive preroll/rebuffer
inline constexpr int kNetworkBufferSizeBytes = 4 * 1024 * 1024;  // 4 MiB
inline constexpr std::uint64_t kPlayQueueMaxTimeNs =
    3ULL * 1000000000ULL;  // 3s post-decode sink cushion

struct BufferingSettings {
  bool download_enabled = false;
  bool buffering_enabled = false;
  std::int64_t buffer_duration_ns = -1;
  int buffer_size_bytes = -1;
  std::uint64_t play_queue_max_time_ns = 0;  // 0 if play-queue absent
};

// Thin C++ wrapper around GStreamer playbin + equalizer-10bands.
// playbin's progressive download (kPlayFlagDownload) buffers each stream in
// "<dir>/<prefix>-XXXXXX" (dir = user cache dir, prefix = program name) and
// deletes it when the track ends. A killed or crashed app leaves the file
// behind, one whole track each. Removes such leftovers; returns how many.
// Call once at startup, before this process plays anything.
std::size_t purge_stale_download_buffers(const std::string& dir,
                                         const std::string& prefix);

// Spectrum analysis runs on a leaky side-chain so it cannot block playback.
class Player {
 public:
  using StateCb = std::function<void(State)>;
  using ProgressCb =
      std::function<void(std::int64_t position_ns, std::int64_t duration_ns)>;
  using EosCb = std::function<void()>;
  using ErrorCb = std::function<void(const std::string&)>;
  // `tag` is what set_next_uri() was given with the URI (e.g. a song id).
  using TrackStartedCb = std::function<void(const std::string& tag)>;

  Player();
  ~Player();

  Player(const Player&) = delete;
  Player& operator=(const Player&) = delete;

  void set_state_callback(StateCb cb);
  void set_progress_callback(ProgressCb cb);
  void set_eos_callback(EosCb cb);
  void set_error_callback(ErrorCb cb);
  // Main thread: playbin switched to the URI from set_next_uri() (gapless).
  void set_track_started_callback(TrackStartedCb cb);

  // Gapless: the URI playbin moves to when the current one ends, set from
  // its "about-to-finish" signal on a streaming thread, so the switch never
  // waits for the main loop. "" = none (the track ends with EOS).
  // Thread-safe.
  void set_next_uri(std::string uri, std::string tag = {});
  bool has_next_uri() const;

  // Loads `uri` and stops at PAUSED with the first audio decoded, so a later
  // start_prerolled() begins at once. state() stays Stopped (and no
  // state/progress callbacks run) until it actually plays.
  void preroll_uri(const std::string& uri);
  bool prerolled() const;
  // Sets the pipeline PLAYING. Safe from any thread: it touches only the
  // GStreamer pipeline, which locks its own state changes.
  void start_prerolled();
  // Main thread, after start_prerolled() ran on another thread: report
  // Playing now instead of waiting for the bus, so an immediate pause() or
  // seek() is not ignored as "not playing".
  void sync_started_state();

  // Fade gain, separate from volume(): an equal-power ramp from 1 to 0
  // (fade_in false) or 0 to 1 over [start, start + length] in stream time.
  // GStreamer applies it per buffer on the streaming thread, so a busy main
  // loop cannot stall or skip a fade. False if the fade element is missing.
  bool set_fade_ramp(std::int64_t start_stream_ns, std::int64_t length_ns,
                     bool fade_in);
  // Drops any ramp and holds the fade gain at `level` (0..1).
  void clear_fade(double level = 1.0);
  double fade_level() const;
  // The ramp's gain at a stream time (the current level when none is set).
  double fade_value_at(std::int64_t stream_ns) const;

  // start_position_ns < 0 means "start at the beginning".
  void play_uri(const std::string& uri, std::int64_t start_position_ns = -1);
  void pause();
  void resume();
  void stop();
  void toggle_pause();
  void seek(double fraction);  // 0.0 .. 1.0 of track duration
  void seek_ns(std::int64_t position_ns);
  void set_volume(double volume);  // 0.0 .. 1.0
  double volume() const;
  void set_eq(const EqSettings& settings);
  const EqSettings& eq() const { return eq_; }
  std::int64_t position_ns() const;
  // Position at the audible output sink. position_ns() asks the whole
  // pipeline, which answers with the furthest sink: the visualizer branch,
  // up to the play-queue cushion (~3 s) ahead of what is heard. Timing that
  // must match the speakers (crossfade) uses this. -1 while unknown.
  std::int64_t output_position_ns() const;
  std::int64_t duration_ns() const;
  // Estimated delay between reported stream position and audible output
  // (sink buffer / device path). Used to sync lyrics with what you hear.
  std::int64_t output_latency_ns() const;

  State state() const { return state_; }

  // Snapshot of live playbin/sink buffering props (for diagnostics/tests).
  BufferingSettings buffering_settings() const;

  // Thread-safe snapshot for visualizers. Returns true when new analyzer
  // data arrived since the previous successful pull.
  bool pull_beat_levels(BeatLevels& out);

 private:
  void on_about_to_finish();  // streaming thread
  void set_state(State state);
  bool on_bus_message(void* message);
  bool on_tick();
  void apply_pending_seek();
  void ensure_bus_and_tick();
  void apply_eq_to_element();
  void build_audio_filter();
  void build_audio_sink();
  void configure_network_buffering();
  void store_spectrum(void* structure);
  int on_bus_sync(void* message);

  void* pipeline_ = nullptr;   // GstElement* playbin
  void* equalizer_ = nullptr;  // GstElement* equalizer-10bands (owned by playbin)
  void* audio_sink_ = nullptr; // GstBin* playback+viz sink (owned by playbin)
  void* output_sink_ = nullptr;  // GstElement* "real-sink" (owned by the sink bin)
  void* fade_volume_ = nullptr;  // GstElement* volume after the EQ (owned by playbin)
  void* fade_binding_ = nullptr; // GstControlBinding* while a ramp is set
  mutable std::mutex next_uri_mu_;
  std::string next_uri_;               // guarded by next_uri_mu_
  std::string next_tag_;               // guarded by next_uri_mu_
  std::string handed_off_tag_;         // guarded by next_uri_mu_
  std::atomic<bool> next_uri_used_{false};  // about-to-finish took next_uri_
  unsigned bus_watch_id_ = 0;
  unsigned tick_id_ = 0;
  State state_ = State::Stopped;
  double volume_ = 0.8;
  std::int64_t pending_seek_ns_ = -1;
  // Last length the pipeline reported for the current track; covers brief
  // query failures during state changes. Reset by play_uri() and stop().
  mutable std::int64_t known_duration_ns_ = 0;
  // Pipeline paused to refill network buffers while app state stays Playing.
  bool buffering_paused_ = false;
  // This stream's buffer has reached 100 % once: buffering again after that
  // is an underrun (logged as a warning), not the normal fill at the start.
  bool stream_filled_ = false;
  std::int64_t filled_at_ns_ = 0;  // audible position when it last filled
  static constexpr std::int64_t kUnderrunPlayedNs = 250'000'000;
  bool destroying_ = false;
  EqSettings eq_;
  std::shared_ptr<std::atomic<bool>> alive_;

  mutable std::mutex beat_mu_;
  BeatLevels beat_levels_{};
  std::uint64_t beat_seq_ = 0;
  std::uint64_t beat_pulled_seq_ = 0;

  StateCb state_cb_;
  ProgressCb progress_cb_;
  EosCb eos_cb_;
  ErrorCb error_cb_;
  TrackStartedCb track_started_cb_;
};

}  // namespace radio::audio

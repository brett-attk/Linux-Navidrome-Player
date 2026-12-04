#include "audio/transport.hpp"

#include "util/log.hpp"
#include "util/safe.hpp"

#include <algorithm>

namespace radio::audio {
namespace {

constexpr std::int64_t kSecondNs = 1'000'000'000LL;
constexpr guint kCheckIntervalMs = 250;
// The outgoing deck is stopped this long after the fade should have ended.
// Late is harmless: its fade ramp has already brought it to silence.
constexpr guint kFinishSlackMs = 1000;

struct Ctx {
  Transport* self;
  std::shared_ptr<std::atomic<bool>> alive;
};

std::string ms(std::int64_t ns) { return std::to_string(ns / 1'000'000); }

}  // namespace

Transport::Transport() {
  decks_[0] = std::make_unique<Player>();
  decks_[1] = std::make_unique<Player>();
  alive_ = std::make_shared<std::atomic<bool>>(true);
  main_context_ = g_main_context_ref_thread_default();
  wire_deck(0);
  wire_deck(1);
  check_id_ = g_timeout_add_full(
      G_PRIORITY_DEFAULT, kCheckIntervalMs,
      +[](gpointer p) -> gboolean {
        auto* c = static_cast<Ctx*>(p);
        if (!c->alive->load()) {
          return G_SOURCE_REMOVE;
        }
        return c->self->on_check() ? G_SOURCE_CONTINUE : G_SOURCE_REMOVE;
      },
      new Ctx{this, alive_}, +[](gpointer p) { delete static_cast<Ctx*>(p); });
  worker_ = std::thread([this] { worker_main(); });
}

Transport::~Transport() {
  alive_->store(false);
  {
    std::lock_guard<std::mutex> lock(mu_);
    stopping_ = true;
    armed_ = false;
  }
  cv_.notify_all();
  if (worker_.joinable()) {
    worker_.join();
  }
  if (check_id_) {
    g_source_remove(check_id_);
    check_id_ = 0;
  }
  if (finish_id_) {
    g_source_remove(finish_id_);
    finish_id_ = 0;
  }
  state_cb_ = {};
  progress_cb_ = {};
  eos_cb_ = {};
  error_cb_ = {};
  track_started_cb_ = {};
  for (auto& deck : decks_) {
    deck->set_state_callback({});
    deck->set_progress_callback({});
    deck->set_eos_callback({});
    deck->set_error_callback({});
    deck->set_track_started_callback({});
  }
  if (main_context_) {
    g_main_context_unref(main_context_);
    main_context_ = nullptr;
  }
}

void Transport::wire_deck(int index) {
  Player& deck = *decks_[static_cast<std::size_t>(index)];
  deck.set_state_callback([this, index](State s) { on_deck_state(index, s); });
  deck.set_progress_callback([this, index](std::int64_t pos, std::int64_t dur) {
    on_deck_progress(index, pos, dur);
  });
  deck.set_eos_callback([this, index] { on_deck_eos(index); });
  deck.set_error_callback(
      [this, index](const std::string& msg) { on_deck_error(index, msg); });
  deck.set_track_started_callback(
      [this, index](const std::string& tag) { on_deck_track_started(index, tag); });
}

void Transport::set_state_callback(StateCb cb) { state_cb_ = std::move(cb); }
void Transport::set_progress_callback(ProgressCb cb) { progress_cb_ = std::move(cb); }
void Transport::set_eos_callback(EosCb cb) { eos_cb_ = std::move(cb); }
void Transport::set_error_callback(ErrorCb cb) { error_cb_ = std::move(cb); }
void Transport::set_track_started_callback(TrackStartedCb cb) {
  track_started_cb_ = std::move(cb);
}

// ---- deck events (main thread) ------------------------------------------

void Transport::on_deck_state(int index, State s) {
  if (index == active_ && state_cb_) {
    util::invoke_nothrow(state_cb_, s);
  }
}

void Transport::on_deck_progress(int index, std::int64_t pos, std::int64_t dur) {
  if (index == active_ && progress_cb_) {
    util::invoke_nothrow(progress_cb_, pos, dur);
  }
}

void Transport::on_deck_eos(int index) {
  if (fade_started_) {
    on_fade_started();  // the worker started the fade; this is the old deck
  }
  if (index != active_) {
    if (fading_ && index == outgoing_) {
      finish_fade("outgoing eos");
    }
    return;
  }
  if (phase_ == Phase::Armed && incoming_prerolled()) {
    // The song ended a moment before the worker's deadline: switch now.
    if (planned_fade_ns_ > 0) {
      util::log_warn("transport", "gap: track ended before the crossfade started");
    }
    fire_now("eos");
    finish_fade("outgoing eos");
    return;
  }
  if (phase_ != Phase::Idle) {
    util::log_warn("transport", "gap: track ended before the next deck was ready");
  }
  cancel_pending("eos");
  if (eos_cb_) {
    util::invoke_nothrow(eos_cb_);
  }
}

void Transport::on_deck_error(int index, const std::string& message) {
  if (index == active_) {
    if (error_cb_) {
      util::invoke_nothrow(error_cb_, message);
    }
    return;
  }
  if (fading_ && index == outgoing_) {
    finish_fade("outgoing error");
    return;
  }
  // The idle deck could not load the next song: fall back to gapless for
  // this transition rather than retrying on every check.
  fall_back_to_gapless("incoming deck error");
}

void Transport::on_deck_track_started(int index, const std::string& tag) {
  if (index != active_) {
    return;
  }
  util::log_info("transport", "gapless switch deck=" + std::to_string(index) +
                                  " tag=" + tag);
  if (track_started_cb_) {
    util::invoke_nothrow(track_started_cb_, tag);
  }
}

// ---- user actions --------------------------------------------------------

void Transport::play_uri(const std::string& uri, std::int64_t start_position_ns) {
  settle("play");
  cancel_pending("play");
  failed_uri_.clear();
  active().set_next_uri("");  // the caller sets the new next URI right after
  active().clear_fade(1.0);
  active().play_uri(uri, start_position_ns);
  apply_gapless_uri();
}

void Transport::pause() {
  settle("pause");
  active().pause();
}

void Transport::resume() {
  settle("resume");
  active().resume();
}

void Transport::stop() {
  settle("stop");
  cancel_pending("stop");
  active().set_next_uri("");
  active().stop();
}

void Transport::toggle_pause() {
  settle("toggle");
  active().toggle_pause();
}

void Transport::seek(double fraction) {
  settle("seek");
  cancel_pending("seek");  // the check prepares the fade again
  active().seek(fraction);
}

void Transport::seek_ns(std::int64_t position_ns) {
  settle("seek");
  cancel_pending("seek");
  active().seek_ns(position_ns);
}

void Transport::set_volume(double volume) {
  volume_ = volume;
  for (auto& deck : decks_) {
    deck->set_volume(volume);
  }
}

double Transport::volume() const { return active().volume(); }

void Transport::set_eq(const EqSettings& settings) {
  for (auto& deck : decks_) {
    deck->set_eq(settings);
  }
}

std::int64_t Transport::position_ns() const { return active().position_ns(); }
std::int64_t Transport::output_position_ns() const {
  const std::int64_t pos = active().output_position_ns();
  return pos >= 0 ? pos : active().position_ns();
}
std::int64_t Transport::duration_ns() const { return active().duration_ns(); }
std::int64_t Transport::output_latency_ns() const {
  return active().output_latency_ns();
}
State Transport::state() const { return active().state(); }
bool Transport::pull_beat_levels(BeatLevels& out) {
  return active().pull_beat_levels(out);
}

bool Transport::incoming_prerolled() const {
  return !idle_uri_.empty() &&
         decks_[static_cast<std::size_t>(1 - active_)]->prerolled();
}

void Transport::set_crossfade_seconds(int seconds) {
  seconds = std::clamp(seconds, 0, kMaxCrossfadeSeconds);
  if (seconds == crossfade_s_) {
    return;
  }
  settle("crossfade change");
  cancel_pending("crossfade change");
  crossfade_s_ = seconds;
  failed_uri_.clear();
  util::log_info("transport", seconds == 0
                                  ? std::string{"mode=gapless"}
                                  : "mode=crossfade seconds=" + std::to_string(seconds));
  apply_gapless_uri();
}

void Transport::set_next_uri(std::string uri, std::string tag) {
  if (uri.empty()) {
    tag.clear();
  }
  // Stream URLs carry a fresh auth salt each time, so compare tags (song
  // ids) when given: the same song must not be prerolled again.
  const bool same = tag.empty() ? uri == next_uri_ : tag == next_tag_ && !uri.empty();
  if (!same) {
    // A different next song: what the idle deck holds is now wrong.
    if (!fading_) {
      cancel_pending("next changed");
    }
    failed_uri_.clear();
    next_uri_ = std::move(uri);
    next_tag_ = std::move(tag);
  }
  apply_gapless_uri();
}

void Transport::apply_gapless_uri() {
  // Gapless mode hands the next URI to playbin. In crossfade mode the check
  // decides per track (short tracks fall back to gapless).
  if (crossfade_s_ <= 0) {
    active().set_next_uri(next_uri_, next_tag_);
  } else {
    active().set_next_uri("");
  }
  idle().set_next_uri("");
}

// ---- crossfade -----------------------------------------------------------

bool Transport::on_check() {
  if (fade_started_) {
    on_fade_started();
  }
  if (fading_ || crossfade_s_ <= 0) {
    return true;
  }
  Player& a = active();
  if (next_uri_.empty() || a.state() != State::Playing) {
    disarm();  // paused or nothing next: re-armed when playing again
    if (phase_ == Phase::Armed) {
      phase_ = Phase::Prerolling;
    }
    return true;
  }
  if (failed_uri_ == next_uri_) {
    a.set_next_uri(next_uri_, next_tag_);  // the second deck failed on it: plain gapless
    return true;
  }
  a.set_next_uri("");  // never let playbin switch on its own in crossfade mode
  const std::int64_t dur = a.duration_ns();
  const std::int64_t pos = a.output_position_ns();  // what is heard
  if (dur <= 0 || pos < 0) {
    return true;
  }
  // Songs not longer than twice the fade change over back to back: the same
  // two-deck switch with a zero-length fade, timed to the end of the song.
  const std::int64_t want = static_cast<std::int64_t>(crossfade_s_) * kSecondNs;
  const std::int64_t fade = dur > 2 * want ? want : 0;
  const std::int64_t fade_at = fade > 0 ? dur - fade : dur - kSwitchLeadNs;
  if (fade_at - pos > kPrerollLeadNs) {
    return true;
  }
  Player& b = idle();
  if (idle_uri_ != next_uri_) {
    b.stop();
    b.set_volume(volume_);
    if (fade > 0) {
      if (!b.set_fade_ramp(0, fade, true)) {
        fall_back_to_gapless("no fade element");
        return true;
      }
    } else {
      b.clear_fade(1.0);
    }
    b.preroll_uri(next_uri_);
    idle_uri_ = next_uri_;
    idle_tag_ = next_tag_;
    planned_fade_ns_ = fade;
    phase_ = Phase::Prerolling;
    preroll_ready_logged_ = false;
    util::log_info("transport", "preroll start deck=" + std::to_string(1 - active_) +
                                    " fade_ms=" + ms(fade) +
                                    " ahead_ms=" + ms(fade_at - pos));
    return true;
  }
  if (!b.prerolled()) {
    if (fade_at - pos <= 0) {
      util::log_warn("transport", "preroll not ready at fade point ahead_ms=" +
                                      ms(fade_at - pos));
    }
    return true;
  }
  if (!preroll_ready_logged_) {
    preroll_ready_logged_ = true;
    util::log_info("transport", "preroll ready deck=" + std::to_string(1 - active_) +
                                    " ahead_ms=" + ms(fade_at - pos));
  }
  if (fade > 0 && !outgoing_ramp_set_) {
    if (!a.set_fade_ramp(fade_at, fade, false)) {
      fall_back_to_gapless("no fade element");
      return true;
    }
    outgoing_ramp_set_ = true;
  }
  // Re-armed on every check, so drift (or a seek) is corrected; if the main
  // loop stalls, the worker still fires at the last deadline.
  if (!arm(std::max<std::int64_t>(0, fade_at - pos), 1 - active_)) {
    on_fade_started();  // the worker fired meanwhile
    return true;
  }
  phase_ = Phase::Armed;
  return true;
}

void Transport::fall_back_to_gapless(const char* why) {
  util::log_warn("transport", std::string{"crossfade unavailable for this track; "
                                          "gapless why="} + why);
  failed_uri_ = next_uri_;
  cancel_pending(why);
  active().set_next_uri(next_uri_, next_tag_);
}

void Transport::fire_now(const char* why) {
  disarm();
  if (fade_started_ || idle_uri_.empty() || !idle().prerolled()) {
    return;
  }
  util::log_info("transport", std::string{"starting next deck now why="} + why);
  fire_late_ms_ = 0;
  idle().start_prerolled();
  fade_started_ = true;
  on_fade_started();
}

bool Transport::arm(std::int64_t delay_ns, int deck) {
  {
    std::lock_guard<std::mutex> lock(mu_);
    // The worker sets fade_started_ while holding mu_. If it already fired
    // (between on_check() looking and getting here), arming again would start
    // a second, bogus transition back to the old deck.
    if (fade_started_) {
      return false;
    }
    armed_ = true;
    armed_deck_ = deck;
    deadline_ = std::chrono::steady_clock::now() + std::chrono::nanoseconds(delay_ns);
  }
  cv_.notify_all();
  return true;
}

void Transport::disarm() {
  {
    std::lock_guard<std::mutex> lock(mu_);
    armed_ = false;
  }
  cv_.notify_all();
}

void Transport::cancel_pending(const char* why) {
  disarm();
  if (fade_started_) {
    return;  // already under way: settle() handles it
  }
  const bool had = phase_ != Phase::Idle || !idle_uri_.empty() || outgoing_ramp_set_;
  if (!idle_uri_.empty()) {
    idle().stop();
    idle().clear_fade(1.0);
    idle_uri_.clear();
    idle_tag_.clear();
  }
  if (outgoing_ramp_set_) {
    active().clear_fade(1.0);
    outgoing_ramp_set_ = false;
  }
  phase_ = Phase::Idle;
  if (had) {
    util::log_info("transport", std::string{"crossfade cancelled why="} + why);
  }
}

void Transport::settle(const char* why) {
  disarm();  // after this the worker cannot start a deck
  if (fade_started_) {
    on_fade_started();
  }
  if (fading_) {
    finish_fade(why);
  }
}

void Transport::on_fade_started() {
  if (!fade_started_.exchange(false)) {
    return;
  }
  const int incoming = 1 - active_;
  outgoing_ = active_;
  active_ = incoming;
  fading_ = true;
  phase_ = Phase::Idle;
  const std::string tag = idle_tag_;
  idle_uri_.clear();
  idle_tag_.clear();
  outgoing_ramp_set_ = false;
  decks_[static_cast<std::size_t>(outgoing_)]->set_next_uri("");
  active().sync_started_state();
  const std::int64_t late = fire_late_ms_.load();
  util::log_info("transport", "fade start deck=" + std::to_string(incoming) +
                                  " fade_ms=" + ms(planned_fade_ns_) +
                                  " late_ms=" + std::to_string(late));
  // Late by more than the fade (or 250 ms for a back-to-back switch) means
  // the old song ended before the new one began: an audible gap.
  if (late * 1'000'000 > std::max<std::int64_t>(planned_fade_ns_, 250'000'000)) {
    util::log_warn("transport", "gap: crossfade started late_ms=" + std::to_string(late));
  }
  if (finish_id_) {
    g_source_remove(finish_id_);
  }
  finish_id_ = g_timeout_add_full(
      G_PRIORITY_DEFAULT,
      static_cast<guint>(planned_fade_ns_ / 1'000'000) + kFinishSlackMs,
      +[](gpointer p) -> gboolean {
        auto* c = static_cast<Ctx*>(p);
        if (c->alive->load()) {
          c->self->finish_id_ = 0;
          c->self->finish_fade("fade done");
        }
        return G_SOURCE_REMOVE;
      },
      new Ctx{this, alive_}, +[](gpointer p) { delete static_cast<Ctx*>(p); });
  if (track_started_cb_) {
    util::invoke_nothrow(track_started_cb_, tag);
  }
}

void Transport::finish_fade(const char* why) {
  if (!fading_) {
    return;
  }
  if (finish_id_) {
    g_source_remove(finish_id_);
    finish_id_ = 0;
  }
  Player& out = *decks_[static_cast<std::size_t>(outgoing_)];
  out.stop();
  out.clear_fade(1.0);
  active().clear_fade(1.0);
  fading_ = false;
  util::log_info("transport", "fade end deck=" + std::to_string(outgoing_) +
                                  " why=" + why);
  outgoing_ = -1;
  apply_gapless_uri();
}

void Transport::worker_main() {
  std::unique_lock<std::mutex> lock(mu_);
  while (!stopping_) {
    if (!armed_) {
      cv_.wait(lock, [this] { return stopping_ || armed_; });
      continue;
    }
    const auto deadline = deadline_;
    if (cv_.wait_until(lock, deadline, [this, deadline] {
          return stopping_ || !armed_ || deadline_ != deadline;
        })) {
      continue;  // stopped, disarmed or re-armed: look again
    }
    // Deadline reached while still armed: start the incoming deck now,
    // holding the lock so disarm() returns only after it has started.
    armed_ = false;
    const auto late = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now() - deadline)
                          .count();
    fire_late_ms_ = late;
    decks_[static_cast<std::size_t>(armed_deck_)]->start_prerolled();
    fade_started_ = true;
    g_main_context_invoke_full(
        main_context_, G_PRIORITY_HIGH,
        +[](gpointer p) -> gboolean {
          auto* c = static_cast<Ctx*>(p);
          if (c->alive->load()) {
            c->self->on_fade_started();
          }
          return G_SOURCE_REMOVE;
        },
        new Ctx{this, alive_}, +[](gpointer p) { delete static_cast<Ctx*>(p); });
  }
}

}  // namespace radio::audio

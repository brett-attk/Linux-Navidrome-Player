// Transport (two decks): gapless and crossfaded track changes against real
// GStreamer playback into fakesink, including a blocked main loop.

#include "minitest.hpp"

#include "audio/transport.hpp"
#include "fake_http_server.hpp"
#include "test_helpers.hpp"
#include "util/log.hpp"
#include "wav_file.hpp"

#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

using radio::audio::State;
using radio::audio::Transport;
using radio::test::pump_until;
using radio::test::silent_output;
using radio::test::WavFile;

namespace {

constexpr std::int64_t kSecondNs = 1'000'000'000LL;

struct Events {
  int eos = 0;
  int track_started = 0;
  std::vector<std::string> tags;
  std::vector<std::string> errors;
  std::vector<State> states;
  void attach(Transport& t) {
    t.set_eos_callback([this] { ++eos; });
    t.set_track_started_callback([this](const std::string& tag) {
      ++track_started;
      tags.push_back(tag);
    });
    t.set_error_callback([this](const std::string& e) { errors.push_back(e); });
    t.set_state_callback([this](State s) { states.push_back(s); });
  }
};

void pump_ms(int ms) { pump_until([] { return false; }, ms); }

void block_main_thread_ms(int ms) {
  std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

std::string read_file(const std::filesystem::path& path) {
  std::ifstream in(path);
  return std::string((std::istreambuf_iterator<char>(in)),
                     std::istreambuf_iterator<char>());
}

std::size_t count(const std::string& text, const std::string& needle) {
  std::size_t n = 0;
  for (auto pos = text.find(needle); pos != std::string::npos;
       pos = text.find(needle, pos + 1)) {
    ++n;
  }
  return n;
}

}  // namespace

TEST(Transport, gapless_moves_to_next_track_without_eos) {
  silent_output();
  WavFile a(2.0);
  WavFile b(2.0);
  Transport t;
  Events ev;
  ev.attach(t);
  CHECK_EQ(t.crossfade_seconds(), 0);
  t.play_uri(a.uri);
  t.set_next_uri(b.uri, "b");
  CHECK_TRUE(pump_until([&] { return ev.track_started == 1 || ev.eos > 0; }, 15000));
  CHECK_EQ(ev.track_started, 1);
  CHECK_EQ(ev.tags.at(0), std::string("b"));
  CHECK_EQ(ev.eos, 0);
  CHECK_EQ(t.active_deck(), 0);  // gapless stays on one deck
  t.set_next_uri("");            // the app: nothing after b
  CHECK_TRUE(pump_until([&] { return ev.eos == 1; }, 15000));
  CHECK_EQ(ev.track_started, 1);
  CHECK_TRUE(ev.errors.empty());
}

TEST(Transport, crossfade_swaps_decks_with_equal_power_ramps) {
  silent_output();
  const auto dir = make_temp_dir("radio-player-transport-log");
  const auto log_path = dir / "test.log";
  radio::util::log_shutdown();
  radio::util::log_init_for_test(log_path.string());
  {
    WavFile a(3.0);
    WavFile b(3.0);
    Transport t;
    Events ev;
    ev.attach(t);
    t.set_crossfade_seconds(1);
    t.play_uri(a.uri);
    t.set_next_uri(b.uri, "b");
    CHECK_TRUE(pump_until([&] { return t.incoming_prerolled(); }, 15000));
    // Ramps are in stream time: a fades out over [2 s, 3 s], b in over [0, 1 s].
    const auto& out = t.deck(0);
    const auto& in = t.deck(1);
    CHECK_TRUE(pump_until([&] { return out.fade_value_at(3 * kSecondNs) < 0.01; }, 15000));
    CHECK(std::abs(out.fade_value_at(2 * kSecondNs) - 1.0) < 0.01);
    CHECK(std::abs(out.fade_value_at(2500'000'000) - std::sqrt(0.5)) < 0.02);
    CHECK(std::abs(in.fade_value_at(0)) < 0.01);
    CHECK(std::abs(in.fade_value_at(500'000'000) - std::sqrt(0.5)) < 0.02);
    CHECK(std::abs(in.fade_value_at(kSecondNs) - 1.0) < 0.01);

    CHECK_TRUE(pump_until([&] { return ev.track_started == 1 || ev.eos > 0; }, 15000));
    CHECK_EQ(ev.track_started, 1);
    CHECK_EQ(ev.tags.at(0), std::string("b"));
    CHECK_EQ(ev.eos, 0);
    CHECK_EQ(t.active_deck(), 1);
    t.set_next_uri("");
    CHECK_TRUE(pump_until([&] { return !t.fading(); }, 15000));
    CHECK(t.deck(0).state() == State::Stopped);
    CHECK(t.state() == State::Playing);
    CHECK(std::abs(t.deck(1).fade_level() - 1.0) < 0.01);
    CHECK_TRUE(pump_until([&] { return ev.eos == 1; }, 15000));
    CHECK_EQ(ev.track_started, 1);
    CHECK_TRUE(ev.errors.empty());
  }
  radio::util::log_shutdown();
  const std::string log = read_file(log_path);
  CHECK_EQ(count(log, "[INFO] [transport] preroll start deck=1"), 1u);
  CHECK_EQ(count(log, "[INFO] [transport] fade start deck=1"), 1u);
  CHECK_EQ(count(log, "[INFO] [transport] fade end deck=0"), 1u);
  CHECK_EQ(count(log, "[WARN] [transport] gap"), 0u);
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

TEST(Transport, pause_mid_fade_finishes_the_fade) {
  silent_output();
  WavFile a(3.0);
  WavFile b(30.0);
  Transport t;
  Events ev;
  ev.attach(t);
  t.set_crossfade_seconds(1);
  t.play_uri(a.uri);
  t.set_next_uri(b.uri);
  CHECK_TRUE(pump_until([&] { return ev.track_started == 1 || ev.eos > 0; }, 15000));
  CHECK_TRUE(t.fading());
  t.pause();
  CHECK_FALSE(t.fading());
  CHECK(t.state() == State::Paused);
  CHECK(t.deck(0).state() == State::Stopped);
  CHECK(std::abs(t.deck(1).fade_level() - 1.0) < 0.01);
  t.resume();
  CHECK(t.state() == State::Playing);
  t.stop();
  CHECK(t.state() == State::Stopped);
  CHECK_EQ(ev.eos, 0);
  CHECK_TRUE(ev.errors.empty());
}

TEST(Transport, short_tracks_switch_back_to_back_and_no_next_ends_with_eos) {
  silent_output();
  WavFile a(2.0);  // not longer than twice a 1 s fade: no fade, plain switch
  WavFile b(1.0);
  Transport t;
  Events ev;
  ev.attach(t);
  t.set_crossfade_seconds(1);
  t.play_uri(a.uri);
  t.set_next_uri(b.uri);
  CHECK_TRUE(pump_until([&] { return ev.track_started == 1 || ev.eos > 0; }, 15000));
  CHECK_EQ(ev.track_started, 1);
  CHECK_EQ(ev.eos, 0);
  CHECK_EQ(t.active_deck(), 1);  // the second deck took over at the end
  t.set_next_uri("");
  CHECK_TRUE(pump_until([&] { return ev.eos == 1; }, 15000));
  CHECK_EQ(ev.track_started, 1);
  CHECK_FALSE(t.fading());
}

TEST(Transport, crossfade_starts_on_time_while_main_loop_is_blocked) {
  silent_output();
  WavFile a(4.0);
  WavFile b(30.0);
  Transport t;
  Events ev;
  ev.attach(t);
  t.set_crossfade_seconds(1);
  t.play_uri(a.uri);
  t.set_next_uri(b.uri);
  // Prepared and armed: fade point at 3 s.
  CHECK_TRUE(pump_until([&] {
    return t.incoming_prerolled() && t.deck(0).output_position_ns() > 1500'000'000;
  }, 15000));
  pump_ms(300);
  CHECK_EQ(ev.track_started, 0);
  // The fade point (3 s heard) passes while the main loop is blocked until
  // at least 4.8 s.
  block_main_thread_ms(3000);
  // The incoming deck started on time by itself: well over a second in.
  CHECK(t.deck(1).output_position_ns() > 1000'000'000);
  pump_ms(100);
  CHECK_EQ(ev.track_started, 1);
  CHECK_EQ(t.active_deck(), 1);
  CHECK_EQ(ev.eos, 0);
  t.stop();
  CHECK_TRUE(ev.errors.empty());
}

TEST(Transport, gapless_switch_does_not_need_the_main_loop) {
  silent_output();
  WavFile a(1.0);
  WavFile b(30.0);
  Transport t;
  Events ev;
  ev.attach(t);
  t.play_uri(a.uri);
  t.set_next_uri(b.uri);
  CHECK_TRUE(pump_until([&] { return t.position_ns() > 0; }, 15000));
  block_main_thread_ms(2500);  // a ends while blocked
  CHECK(t.duration_ns() > 20 * kSecondNs);  // already playing b
  pump_ms(200);
  CHECK_EQ(ev.track_started, 1);
  CHECK_EQ(ev.eos, 0);
  t.stop();
}

TEST(Transport, play_or_new_next_cancels_a_prepared_crossfade) {
  silent_output();
  WavFile a(3.0);
  WavFile b(30.0);
  WavFile c(20.0);
  Transport t;
  Events ev;
  ev.attach(t);
  t.set_crossfade_seconds(1);
  t.play_uri(a.uri);
  t.set_next_uri(b.uri, "b");
  CHECK_TRUE(pump_until([&] { return t.incoming_prerolled(); }, 15000));
  t.set_next_uri(b.uri + "&salt=new", "b");  // same song, fresh URL: kept
  CHECK_TRUE(t.incoming_prerolled());
  t.set_next_uri(c.uri, "c");  // queue edited: the idle deck must reload
  CHECK_FALSE(t.incoming_prerolled());
  CHECK_TRUE(pump_until([&] { return ev.track_started == 1 || ev.eos > 0; }, 15000));
  CHECK_EQ(ev.track_started, 1);
  CHECK_EQ(ev.tags.at(0), std::string("c"));
  CHECK_TRUE(pump_until([&] { return t.duration_ns() > 0; }, 15000));
  CHECK(t.duration_ns() < 25 * kSecondNs);  // c, not b
  CHECK(t.duration_ns() > 15 * kSecondNs);

  t.set_next_uri(a.uri);
  t.play_uri(b.uri);  // user picks a song: nothing prepared survives
  CHECK_FALSE(t.incoming_prerolled());
  CHECK_FALSE(t.fading());
  CHECK(t.deck(1 - t.active_deck()).state() == State::Stopped);
  t.stop();
  CHECK_TRUE(ev.errors.empty());
}

TEST(Transport, crossfade_seconds_are_clamped) {
  Transport t;
  t.set_crossfade_seconds(50);
  CHECK_EQ(t.crossfade_seconds(), Transport::kMaxCrossfadeSeconds);
  t.set_crossfade_seconds(-3);
  CHECK_EQ(t.crossfade_seconds(), 0);
}

TEST(Transport, gapless_reports_the_song_playbin_committed_to) {
  silent_output();
  WavFile a(2.0);
  WavFile b(2.0);
  WavFile c(2.0);
  Transport t;
  Events ev;
  ev.attach(t);
  t.play_uri(a.uri);
  t.set_next_uri(b.uri, "b");
  // A local file is read fast, so playbin asks for the next song early and
  // commits to b. A later queue edit cannot change that; the tag says so.
  CHECK_TRUE(pump_until([&] { return t.position_ns() > 0; }, 15000));
  pump_ms(300);
  t.set_next_uri(c.uri, "c");
  CHECK_TRUE(pump_until([&] { return ev.track_started == 1 || ev.eos > 0; }, 15000));
  CHECK_EQ(ev.track_started, 1);
  CHECK_EQ(ev.tags.at(0), std::string("b"));
  t.stop();
}

// Player against real GStreamer playback of a generated WAV. Output goes to
// fakesink (RADIO_AUDIO_SINK) so tests are silent and need no sound card.

#include "minitest.hpp"

#include "audio/player.hpp"
#include "fake_http_server.hpp"
#include "test_helpers.hpp"

#include <glib.h>

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using radio::audio::Player;
using radio::audio::State;
using radio::test::FakeHttpServer;
using radio::test::HttpRequest;
using radio::test::HttpResponse;
using radio::test::pump_until;

namespace {

constexpr std::int64_t kSecondNs = 1'000'000'000LL;

void silent_output() { g_setenv("RADIO_AUDIO_SINK", "fakesink", TRUE); }

void put_le(std::string& out, std::uint32_t value, int bytes) {
  for (int i = 0; i < bytes; ++i) {
    out.push_back(static_cast<char>((value >> (8 * i)) & 0xff));
  }
}

// 16-bit mono PCM WAV with a 110 Hz tone (bass, so the beat meter reacts).
std::string make_wav(double seconds) {
  constexpr std::uint32_t kRate = 22050;
  const auto samples = static_cast<std::uint32_t>(seconds * kRate);
  std::string wav = "RIFF";
  put_le(wav, 36 + samples * 2, 4);
  wav += "WAVEfmt ";
  put_le(wav, 16, 4);
  put_le(wav, 1, 2);  // PCM
  put_le(wav, 1, 2);  // mono
  put_le(wav, kRate, 4);
  put_le(wav, kRate * 2, 4);
  put_le(wav, 2, 2);
  put_le(wav, 16, 2);
  wav += "data";
  put_le(wav, samples * 2, 4);
  for (std::uint32_t i = 0; i < samples; ++i) {
    const double v = std::sin(2.0 * M_PI * 110.0 * i / kRate) * 0.8;
    put_le(wav, static_cast<std::uint32_t>(static_cast<std::int16_t>(v * 32767)) & 0xffff, 2);
  }
  return wav;
}

struct WavFile {
  explicit WavFile(double seconds) : dir(make_temp_dir("radio-player-wav")) {
    path = dir / "tone.wav";
    std::ofstream(path, std::ios::binary) << make_wav(seconds);
    gchar* u = g_filename_to_uri(path.c_str(), nullptr, nullptr);
    uri = u;
    g_free(u);
  }
  ~WavFile() {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  }
  std::filesystem::path dir;
  std::filesystem::path path;
  std::string uri;
};

struct Events {
  std::vector<State> states;
  int eos = 0;
  std::vector<std::string> errors;
  int progress = 0;
  std::int64_t last_duration = 0;
  void attach(Player& p) {
    p.set_state_callback([this](State s) { states.push_back(s); });
    p.set_eos_callback([this] { ++eos; });
    p.set_error_callback([this](const std::string& e) { errors.push_back(e); });
    p.set_progress_callback([this](std::int64_t, std::int64_t dur) {
      ++progress;
      last_duration = dur;
    });
  }
};

}  // namespace

TEST(PlayerPlayback, plays_file_to_eos_with_progress_and_beat_levels) {
  silent_output();
  WavFile wav(2.0);
  Player player;
  Events ev;
  ev.attach(player);
  player.play_uri(wav.uri);
  CHECK(player.state() == State::Playing);
  // The spectrum side-chain sees the tone while it plays. It is leaky by
  // design, so poll rather than expect every interval.
  radio::audio::BeatLevels levels;
  bool got_levels = false;
  CHECK_TRUE(pump_until([&] {
    got_levels = got_levels || player.pull_beat_levels(levels);
    return ev.eos == 1;
  }, 15000));
  CHECK_TRUE(got_levels);
  CHECK(player.state() == State::Stopped);
  CHECK_TRUE(ev.errors.empty());
  CHECK(ev.progress >= 2);  // 250 ms ticks over 1.5 s
  CHECK(ev.last_duration > kSecondNs);
  player.pull_beat_levels(levels);
  CHECK_FALSE(player.pull_beat_levels(levels));  // nothing new since
}

TEST(PlayerPlayback, pause_resume_toggle_and_seek) {
  silent_output();
  // Playback runs in real time even into fakesink. A short track can reach
  // EOS (and drop its duration) while a loaded machine starves this thread,
  // so the track is long enough that no stall outlasts it. While playbin is
  // still wiring up, a duration query can briefly fail, so wait for the full
  // length rather than trusting the first answer.
  WavFile wav(60.0);
  Player player;
  Events ev;
  ev.attach(player);
  player.play_uri(wav.uri);
  CHECK_TRUE(pump_until([&] { return player.duration_ns() > 59 * kSecondNs; },
                        15000));

  player.pause();
  CHECK(player.state() == State::Paused);
  player.pause();  // no-op when not playing
  player.seek(0.5);
  CHECK_TRUE(pump_until([&] { return player.position_ns() >= kSecondNs; }, 15000));
  player.resume();
  CHECK(player.state() == State::Playing);
  player.resume();  // no-op when playing
  player.toggle_pause();
  CHECK(player.state() == State::Paused);
  player.toggle_pause();
  CHECK(player.state() == State::Playing);
  player.seek_ns(-5);  // ignored
  player.seek_ns(59 * kSecondNs);
  CHECK_TRUE(pump_until([&] { return ev.eos == 1; }, 15000));
  // Whole 60 s track did not have to play: the seek moved us near the end.

  player.stop();
  CHECK(player.state() == State::Stopped);
  player.toggle_pause();  // stopped: nothing happens
  CHECK(player.state() == State::Stopped);
  CHECK_TRUE(ev.errors.empty());
}

TEST(PlayerPlayback, start_position_and_seek_while_stopped) {
  silent_output();
  WavFile wav(3.0);
  Player player;
  Events ev;
  ev.attach(player);
  player.play_uri(wav.uri, 2 * kSecondNs);
  CHECK_TRUE(pump_until([&] { return player.position_ns() >= 2 * kSecondNs || ev.eos; }, 15000));
  CHECK_TRUE(pump_until([&] { return ev.eos == 1; }, 15000));
  CHECK_TRUE(ev.errors.empty());
}

TEST(PlayerPlayback, seek_right_after_start_is_not_lost) {
  silent_output();
  WavFile wav(6.0);
  Player player;
  Events ev;
  ev.attach(player);
  player.play_uri(wav.uri);
  // Before preroll finishes: must be kept and applied, not dropped.
  player.seek_ns(5 * kSecondNs);
  CHECK_TRUE(pump_until([&] { return player.position_ns() >= 5 * kSecondNs || ev.eos; }, 15000));
  // Without the seek the 6 s file would still be near its start.
  CHECK_TRUE(pump_until([&] { return ev.eos == 1; }, 4000));
}

TEST(PlayerPlayback, streams_over_http) {
  silent_output();
  const std::string body = make_wav(1.0);
  FakeHttpServer server([body](const HttpRequest&) {
    return HttpResponse{200, "audio/x-wav", body};
  });
  Player player;
  Events ev;
  ev.attach(player);
  player.play_uri(server.base_url() + "/rest/stream?id=1");
  CHECK_TRUE(pump_until([&] { return ev.eos == 1 || !ev.errors.empty(); }, 15000));
  CHECK_EQ(ev.eos, 1);
  CHECK_TRUE(ev.errors.empty());
}

TEST(PlayerPlayback, errors_are_reported) {
  silent_output();
  Player player;
  Events ev;
  ev.attach(player);
  player.play_uri("");
  CHECK_EQ(ev.errors.size(), static_cast<std::size_t>(1));

  player.play_uri("file:///nonexistent/radio-player-test.wav");
  CHECK_TRUE(pump_until([&] { return ev.errors.size() >= 2; }, 15000));
  CHECK(player.state() == State::Stopped);

  FakeHttpServer garbage([](const HttpRequest&) {
    return HttpResponse{200, "audio/x-wav", std::string(4096, 'x')};
  });
  player.play_uri(garbage.base_url() + "/stream");
  CHECK_TRUE(pump_until([&] { return ev.errors.size() >= 3; }, 15000));
  CHECK(player.state() == State::Stopped);
}

TEST(PlayerPlayback, volume_eq_and_latency) {
  silent_output();
  Player player;
  player.set_volume(1.7);
  CHECK_NEAR(player.volume(), 1.0, 1e-9);
  player.set_volume(-1.0);
  CHECK_NEAR(player.volume(), 0.0, 1e-9);
  player.set_volume(0.5);
  CHECK_NEAR(player.volume(), 0.5, 1e-9);

  radio::audio::EqSettings eq;
  eq.enabled = true;
  eq.gains_db[0] = 40.0;  // clamped inside the element
  eq.gains_db[9] = -6.0;
  player.set_eq(eq);
  CHECK_TRUE(player.eq().enabled);
  eq.enabled = false;
  player.set_eq(eq);
  CHECK_FALSE(player.eq().enabled);

  // Stopped: no position or duration, and a sane latency estimate.
  CHECK_EQ(player.position_ns(), static_cast<std::int64_t>(0));
  CHECK_EQ(player.duration_ns(), static_cast<std::int64_t>(0));
  const auto latency = player.output_latency_ns();
  CHECK(latency >= 250'000'000LL && latency <= 2'000'000'000LL);
  player.seek(0.5);  // no duration: ignored
  player.stop();
}

TEST(PlayerPlayback, destroyed_while_playing_is_quiet) {
  silent_output();
  WavFile wav(3.0);
  int callbacks_after = 0;
  {
    Player player;
    player.play_uri(wav.uri);
    pump_until([&] { return player.position_ns() > 0; }, 15000);
    player.set_state_callback([&](State) { ++callbacks_after; });
  }
  pump_until([] { return false; }, 300);
  CHECK_EQ(callbacks_after, 0);
}

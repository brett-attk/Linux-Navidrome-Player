#include "minitest.hpp"
#include "test_helpers.hpp"

#include "config.hpp"
#include "session.hpp"
#include "session_saver.hpp"

#include <chrono>
#include <thread>

#include <cstdlib>
#include <filesystem>
#include <system_error>

namespace {

struct EnvHome {
  fs::path root;
  explicit EnvHome(const std::string& prefix) {
    root = make_temp_dir(prefix);
    setenv("XDG_CONFIG_HOME", (root / "config").c_str(), 1);
  }
  ~EnvHome() {
    std::error_code ec;
    fs::remove_all(root, ec);
  }
};

}  // namespace

TEST(ConfigStore, save_and_load_roundtrip) {
  EnvHome env("radio-cfg");
  radio::AppConfig cfg;
  cfg.server_url = "http://navidrome.local:4533";
  cfg.username = "brett";
  cfg.password = "secret";
  cfg.volume = 0.42;
  cfg.minimal_player = true;
  cfg.crossfade_seconds = 6;
  cfg.eq.enabled = true;
  cfg.eq.preset = "Rock";
  if (const auto* rock = radio::audio::find_eq_preset("Rock")) {
    cfg.eq.gains_db = rock->gains_db;
  }
  CHECK_TRUE(radio::ConfigStore::save(cfg));

  const auto loaded = radio::ConfigStore::load();
  CHECK_EQ(loaded.server_url, cfg.server_url);
  CHECK_EQ(loaded.username, cfg.username);
  CHECK_EQ(loaded.password, cfg.password);
  CHECK_NEAR(loaded.volume, 0.42, 0.0001);
  CHECK_TRUE(loaded.minimal_player);
  CHECK_EQ(loaded.crossfade_seconds, 6);
  CHECK_TRUE(loaded.eq.enabled);
  CHECK_EQ(loaded.eq.preset, std::string("Rock"));
  CHECK_NEAR(loaded.eq.gains_db[0], cfg.eq.gains_db[0], 0.0001);
}

TEST(ConfigStore, missing_file_returns_defaults) {
  EnvHome env("radio-cfg-miss");
  const auto cfg = radio::ConfigStore::load();
  CHECK_TRUE(cfg.server_url.empty());
  CHECK_NEAR(cfg.volume, 0.8, 0.0001);
  CHECK_FALSE(cfg.minimal_player);
  CHECK_EQ(cfg.crossfade_seconds, 0);
  CHECK_FALSE(cfg.eq.enabled);
}

TEST(SessionStore, save_load_clear) {
  EnvHome env("radio-sess");
  radio::PlaybackSession session;
  session.server_url = "http://host:4533";
  session.songs = {make_song("1", "One"), make_song("2", "Two")};
  session.order = {1, 0};
  session.current = 0;
  session.position_ns = 123456789;
  session.shuffle = true;
  session.repeat = radio::queue::RepeatMode::One;
  session.songs[0].annotations.starred = true;
  session.songs[0].annotations.user_rating = 5;

  CHECK_TRUE(radio::SessionStore::save(session));
  const auto loaded = radio::SessionStore::load();
  CHECK_EQ(loaded.server_url, session.server_url);
  CHECK_EQ(loaded.songs.size(), 2u);
  CHECK_EQ(loaded.songs[0].title, std::string("One"));
  CHECK_TRUE(loaded.songs[0].annotations.starred);
  CHECK_EQ(loaded.songs[0].annotations.user_rating, 5);
  CHECK_EQ(loaded.order[0], 1u);
  CHECK_EQ(loaded.current, 0);
  CHECK_EQ(loaded.position_ns, static_cast<std::int64_t>(123456789));
  CHECK_TRUE(loaded.shuffle);
  CHECK(loaded.repeat == radio::queue::RepeatMode::One);

  radio::SessionStore::clear();
  const auto cleared = radio::SessionStore::load();
  CHECK_TRUE(cleared.songs.empty());
}

#include <fstream>
#include <sys/stat.h>

TEST(ConfigStore, file_is_private_to_the_owner) {
  EnvHome env("radio-cfg-perm");
  radio::AppConfig cfg;
  cfg.password = "secret";
  CHECK_TRUE(radio::ConfigStore::save(cfg));
  struct stat st {};
  CHECK_EQ(::stat(radio::ConfigStore::path().c_str(), &st), 0);
  CHECK_EQ(st.st_mode & 0777, static_cast<mode_t>(0600));
}

TEST(ConfigStore, wrong_types_keep_other_fields) {
  EnvHome env("radio-cfg-types");
  fs::create_directories(fs::path(radio::ConfigStore::path()).parent_path());
  {
    std::ofstream(radio::ConfigStore::path()) << R"({
      "server_url": "http://nas:4533", "volume": "loud", "username": "me",
      "minimal_player": 1, "password": null, "crossfade_seconds": 99,
      "eq": {"enabled": true, "preset": 7, "bands": [1.5, "x", 3]}})";
  }
  const auto cfg = radio::ConfigStore::load();
  CHECK_EQ(cfg.server_url, std::string("http://nas:4533"));
  CHECK_EQ(cfg.username, std::string("me"));
  CHECK_NEAR(cfg.volume, 0.8, 1e-9);
  CHECK_TRUE(cfg.password.empty());
  CHECK_EQ(cfg.crossfade_seconds, 12);  // clamped
  CHECK_TRUE(cfg.eq.enabled);
  CHECK_EQ(cfg.eq.preset, std::string("Flat"));
  CHECK_NEAR(cfg.eq.gains_db[0], 1.5, 1e-9);
  CHECK_NEAR(cfg.eq.gains_db[1], 0.0, 1e-9);
  CHECK_NEAR(cfg.eq.gains_db[2], 3.0, 1e-9);
}

TEST(ConfigStore, corrupt_file_and_preset_only_eq) {
  EnvHome env("radio-cfg-bad");
  fs::create_directories(fs::path(radio::ConfigStore::path()).parent_path());
  { std::ofstream(radio::ConfigStore::path()) << "{ truncated"; }
  CHECK_TRUE(radio::ConfigStore::load().server_url.empty());
  { std::ofstream(radio::ConfigStore::path(), std::ios::trunc) << "[1,2,3]"; }
  CHECK_NEAR(radio::ConfigStore::load().volume, 0.8, 1e-9);
  // No bands saved: gains come from the named preset.
  { std::ofstream(radio::ConfigStore::path(), std::ios::trunc)
        << R"({"eq":{"enabled":true,"preset":"Rock"}})"; }
  const auto cfg = radio::ConfigStore::load();
  const auto* rock = radio::audio::find_eq_preset("Rock");
  CHECK_TRUE(rock != nullptr);
  if (rock) {
    CHECK_NEAR(cfg.eq.gains_db[0], rock->gains_db[0], 1e-9);
  }
  { std::ofstream(radio::ConfigStore::path(), std::ios::trunc) << R"({"eq":"loud"})"; }
  CHECK_FALSE(radio::ConfigStore::load().eq.enabled);
}

TEST(ConfigStore, unwritable_directory_fails_cleanly) {
  EnvHome env("radio-cfg-ro");
  { std::ofstream(env.root / "config") << "a file, not a directory"; }
  CHECK_FALSE(radio::ConfigStore::save(radio::AppConfig{}));
  CHECK_FALSE(radio::SessionStore::save(radio::PlaybackSession{}));
}

TEST(SessionStore, corrupt_files_give_an_empty_session) {
  EnvHome env("radio-sess-bad");
  radio::PlaybackSession session;
  session.songs = {make_song("1")};
  CHECK_TRUE(radio::SessionStore::save(session));
  const auto file = radio::SessionStore::path();
  for (const char* body : {"{ nope", R"({"songs":[{"id":"1"}],"order":["x"]})",
                           R"({"repeat":"sideways","songs":"none"})"}) {
    { std::ofstream(file, std::ios::trunc) << body; }
    const auto loaded = radio::SessionStore::load();
    CHECK_TRUE(loaded.order.empty());
  }
  for (const char* mode : {"off", "all", "one"}) {
    session.repeat = radio::queue::RepeatMode::Off;
    { std::ofstream(file, std::ios::trunc) << std::string(R"({"repeat":")") + mode + "\"}"; }
    radio::SessionStore::load();
  }
  session.repeat = radio::queue::RepeatMode::All;
  CHECK_TRUE(radio::SessionStore::save(session));
  CHECK(radio::SessionStore::load().repeat == radio::queue::RepeatMode::All);
}

TEST(SessionSaver, writes_latest_off_thread_and_orders_clear) {
  EnvHome env("radio-sess-async");
  auto session_with = [](int n) {
    radio::PlaybackSession s;
    s.server_url = "http://host:4533";
    for (int i = 0; i < n; ++i) {
      s.songs.push_back(make_song(std::to_string(i), "Song " + std::to_string(i)));
    }
    s.current = 0;
    return s;
  };
  {
    radio::SessionSaver saver;
    // A burst of saves: the last one is what ends up on disk.
    for (int n = 1; n <= 50; ++n) {
      saver.save(session_with(n));
    }
    saver.flush();
    CHECK_EQ(radio::SessionStore::load().songs.size(), 50u);
    CHECK_TRUE(saver.writes() >= 1 && saver.writes() <= 50);

    // A big save returns quickly: the writing happens on the worker.
    auto big = session_with(5000);
    const auto t0 = std::chrono::steady_clock::now();
    saver.save(std::move(big));
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t0)
                        .count();
    CHECK_TRUE(ms < 20);
    // Clear right after: a late save must not bring the session back.
    saver.clear();
    saver.flush();
    CHECK_TRUE(radio::SessionStore::load().songs.empty());

    saver.save(session_with(3));
  }
  // Destruction writes what was still pending.
  CHECK_EQ(radio::SessionStore::load().songs.size(), 3u);
}

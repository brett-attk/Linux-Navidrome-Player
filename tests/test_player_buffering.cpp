#include "minitest.hpp"

#include "audio/player.hpp"

#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <string>

TEST(PlayerBuffering, network_flags_and_sizes) {
  radio::audio::Player player;
  const auto cfg = player.buffering_settings();

  CHECK_TRUE(cfg.download_enabled);
  CHECK_TRUE(cfg.buffering_enabled);
  CHECK_EQ(cfg.buffer_duration_ns, radio::audio::kNetworkBufferDurationNs);
  CHECK_EQ(cfg.buffer_size_bytes, radio::audio::kNetworkBufferSizeBytes);
}

TEST(PlayerBuffering, play_queue_cushions_decode) {
  radio::audio::Player player;
  const auto cfg = player.buffering_settings();

  // Viz sink path names the queue "play-queue". If spectrum plugins are
  // missing the player falls back to a play-only sink without that queue.
  CHECK_TRUE(cfg.play_queue_max_time_ns > 0);
  CHECK_EQ(cfg.play_queue_max_time_ns, radio::audio::kPlayQueueMaxTimeNs);
}

TEST(PlayerBuffering, purge_removes_only_leftover_download_buffers) {
  namespace fs = std::filesystem;
  const fs::path dir =
      fs::temp_directory_path() /
      ("radio-purge-test-" + std::to_string(::getpid()));
  fs::remove_all(dir);
  fs::create_directories(dir);
  auto touch = [&dir](const std::string& name) {
    std::ofstream(dir / name) << "ID3 data";
  };
  touch("app.id-AB12cd");      // leftover: removed
  touch("app.id-zzzzzz");      // leftover: removed
  touch("app.id-AB12c");       // five chars: kept
  touch("app.id-AB12cde");     // seven chars: kept
  touch("app.id-AB.2cd");      // not alphanumeric: kept
  touch("other.app-AB12cd");   // another program's: kept
  fs::create_directories(dir / "app.id-DIR123");  // directory: kept

  CHECK_EQ(radio::audio::purge_stale_download_buffers(dir.string(), "app.id"),
           std::size_t{2});
  CHECK_TRUE(!fs::exists(dir / "app.id-AB12cd"));
  CHECK_TRUE(!fs::exists(dir / "app.id-zzzzzz"));
  CHECK_TRUE(fs::exists(dir / "app.id-AB12c"));
  CHECK_TRUE(fs::exists(dir / "app.id-AB12cde"));
  CHECK_TRUE(fs::exists(dir / "app.id-AB.2cd"));
  CHECK_TRUE(fs::exists(dir / "other.app-AB12cd"));
  CHECK_TRUE(fs::exists(dir / "app.id-DIR123"));
  fs::remove_all(dir);
}

TEST(PlayerBuffering, purge_tolerates_missing_dir_and_empty_args) {
  CHECK_EQ(radio::audio::purge_stale_download_buffers(
               "/nonexistent/radio-purge-dir", "app.id"),
           std::size_t{0});
  CHECK_EQ(radio::audio::purge_stale_download_buffers("", "app.id"),
           std::size_t{0});
  CHECK_EQ(radio::audio::purge_stale_download_buffers("/tmp", ""),
           std::size_t{0});
}

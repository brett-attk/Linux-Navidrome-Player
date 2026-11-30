#include "minitest.hpp"

#include "audio/player.hpp"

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

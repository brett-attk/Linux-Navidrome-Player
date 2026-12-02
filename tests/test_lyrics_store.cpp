#include "minitest.hpp"
#include "test_helpers.hpp"

#include "lyrics/store.hpp"

#include <filesystem>

namespace fs = std::filesystem;

TEST(LyricsStore, roundtrip_and_reject) {
  const auto dir =
      make_temp_dir("radio-player-lyrics-store-test");
  std::error_code ec;
  fs::remove_all(dir, ec);
  fs::create_directories(dir, ec);
  radio::lyrics::LyricsStore::set_directory_override_for_test(dir.string());

  radio::lyrics::LyricsDocument doc;
  doc.song_id = "song-1";
  doc.artist = "Artist";
  doc.title = "Title";
  doc.source = "lrclib";
  doc.synced_lrc = "[00:01.00] Hello\n";
  doc.plain = "Hello";
  doc.status = radio::lyrics::LyricsStatus::Ready;
  doc.external_id = 42;
  doc.timing_offset_ms = -500;
  doc.remember_timing_offset();
  doc.source_timing_offsets_ms[99] = 750;
  doc.skipped_external_ids = {7, 9};
  CHECK_TRUE(radio::lyrics::LyricsStore::save(doc));

  auto loaded = radio::lyrics::LyricsStore::load("song-1");
  CHECK(loaded.has_value());
  CHECK_EQ(loaded->title, std::string("Title"));
  CHECK_TRUE(loaded->has_synced());
  CHECK_EQ(loaded->timed_lines().size(), static_cast<std::size_t>(1));
  CHECK_EQ(loaded->external_id, static_cast<std::int64_t>(42));
  CHECK_EQ(loaded->timing_offset_ms, static_cast<std::int32_t>(-500));
  CHECK_EQ(loaded->source_timing_offsets_ms.at(42),
           static_cast<std::int32_t>(-500));
  CHECK_EQ(loaded->source_timing_offsets_ms.at(99),
           static_cast<std::int32_t>(750));
  CHECK_EQ(loaded->skipped_external_ids.size(), static_cast<std::size_t>(2));
  CHECK_EQ(loaded->skipped_external_ids[0], static_cast<std::int64_t>(7));
  CHECK_EQ(loaded->skipped_external_ids[1], static_cast<std::int64_t>(9));

  // Switching active source restores that source's saved nudge.
  loaded->external_id = 99;
  loaded->apply_saved_timing_offset();
  CHECK_EQ(loaded->timing_offset_ms, static_cast<std::int32_t>(750));

  loaded->external_id = 42;
  CHECK_TRUE(radio::lyrics::LyricsStore::clear_lyrics(*loaded));
  loaded = radio::lyrics::LyricsStore::load("song-1");
  CHECK(loaded.has_value());
  CHECK(loaded->status == radio::lyrics::LyricsStatus::Ready);
  CHECK_FALSE(loaded->has_displayable());
  CHECK_EQ(loaded->skipped_external_ids.back(), static_cast<std::int64_t>(42));
  CHECK_EQ(loaded->source_timing_offsets_ms.at(42),
           static_cast<std::int32_t>(-500));

  radio::lyrics::LyricsStore::clear_directory_override_for_test();
  fs::remove_all(dir, ec);
}

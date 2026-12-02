// LyricsDocument helpers (timing offsets, line selection, display text) and
// LyricsStore edge cases.

#include "minitest.hpp"
#include "test_helpers.hpp"

#include "lyrics/store.hpp"

#include <fstream>
#include <string>

using radio::lyrics::LyricsDocument;
using radio::lyrics::LyricsStatus;
using radio::lyrics::LyricsStore;

namespace {

constexpr std::int64_t kMs = 1'000'000LL;

const char* kWordYaml = R"(version: '1.0'
lines:
  - text: Hello world
    start_ms: 1000
    end_ms: 2000
    words:
      - text: 'Hello '
        start_ms: 1000
        end_ms: 1500
      - text: world
        start_ms: 1500
        end_ms: 2000
plain: |
  Hello world from yaml
)";

struct TempStore {
  TempStore() : dir(make_temp_dir("radio-lyrics-doc")) {
    LyricsStore::set_directory_override_for_test(dir.string());
  }
  ~TempStore() {
    LyricsStore::clear_directory_override_for_test();
    std::error_code ec;
    fs::remove_all(dir, ec);
  }
  fs::path dir;
};

}  // namespace

TEST(LyricsDocument, offsets_shift_lines_and_words_and_clamp_at_zero) {
  LyricsDocument doc;
  doc.lyricsfile = kWordYaml;
  doc.api_offset_ms = 200;
  doc.timing_offset_ms = 300;
  auto lines = doc.timed_lines();
  CHECK_EQ(lines.size(), static_cast<std::size_t>(1));
  CHECK_EQ(lines.at(0).offset_ns, 1500 * kMs);
  CHECK_EQ(lines.at(0).end_ns, 2500 * kMs);
  CHECK_EQ(lines.at(0).words.at(1).offset_ns, 2000 * kMs);
  CHECK_EQ(lines.at(0).words.at(1).end_ns, 2500 * kMs);

  doc.api_offset_ms = 0;
  doc.timing_offset_ms = -5000;  // earlier than the song start
  lines = doc.timed_lines();
  CHECK_EQ(lines.at(0).offset_ns, static_cast<std::int64_t>(0));
  CHECK_EQ(lines.at(0).end_ns, static_cast<std::int64_t>(0));
  CHECK_EQ(lines.at(0).words.at(0).offset_ns, static_cast<std::int64_t>(0));
  CHECK_EQ(lines.at(0).words.at(0).end_ns, static_cast<std::int64_t>(0));
}

TEST(LyricsDocument, line_source_preference) {
  LyricsDocument doc;
  doc.synced_lrc = "[00:01.00]From LRC\n[00:02.00]Second\n";
  CHECK_EQ(doc.timed_lines().size(), static_cast<std::size_t>(2));
  // A word-synced lyricsfile wins over LRC...
  doc.lyricsfile = kWordYaml;
  CHECK_EQ(doc.timed_lines().at(0).text, std::string("Hello world"));
  // ...unless it fragments into far more rows than the LRC has.
  std::string fragmented = "version: '1.0'\nlines:\n";
  for (int i = 0; i < 8; ++i) {
    fragmented += "  - text: w" + std::to_string(i) + "\n    start_ms: " +
                  std::to_string(1000 + i * 100) + "\n";
  }
  doc.lyricsfile = fragmented;
  CHECK_EQ(doc.timed_lines().at(0).text, std::string("From LRC"));
  // Unparseable lyricsfile falls back to LRC.
  doc.lyricsfile = "::: not yaml :::";
  CHECK_EQ(doc.timed_lines().size(), static_cast<std::size_t>(2));
}

TEST(LyricsDocument, display_plain_and_flags) {
  LyricsDocument doc;
  CHECK_FALSE(doc.has_displayable());
  CHECK_FALSE(doc.has_synced());
  doc.synced_lrc = "[00:01.00]Only synced";
  CHECK_EQ(doc.display_plain(), doc.synced_lrc);
  CHECK_TRUE(doc.has_synced());
  doc.lyricsfile = kWordYaml;
  CHECK(doc.display_plain().find("from yaml") != std::string::npos);
  doc.plain = "explicit plain";
  CHECK_EQ(doc.display_plain(), std::string("explicit plain"));

  LyricsDocument plain_only;
  plain_only.plain = "words";
  CHECK_TRUE(plain_only.has_displayable());
  CHECK_FALSE(plain_only.has_synced());

  doc.instrumental = true;
  CHECK_FALSE(doc.has_displayable());
  doc.instrumental = false;
  doc.status = LyricsStatus::NotFound;
  CHECK_FALSE(doc.has_displayable());
}

TEST(LyricsDocument, timing_offsets_follow_the_source) {
  LyricsDocument doc;
  doc.timing_offset_ms = 400;
  doc.apply_saved_timing_offset();  // no id: unchanged, nothing remembered
  CHECK_EQ(doc.timing_offset_ms, 400);
  CHECK_TRUE(doc.source_timing_offsets_ms.empty());
  doc.remember_timing_offset();
  CHECK_TRUE(doc.source_timing_offsets_ms.empty());

  doc.external_id = 5;
  doc.apply_saved_timing_offset();  // seeds the map from the current nudge
  CHECK_EQ(doc.source_timing_offsets_ms.at(5), 400);

  LyricsDocument next;
  next.external_id = 9;
  next.adopt_preserved_fields_from(doc);
  CHECK_EQ(next.timing_offset_ms, 0);  // a different source has no nudge yet
  next.timing_offset_ms = -150;
  next.remember_timing_offset();

  LyricsDocument back;
  back.external_id = 5;
  back.skipped_external_ids = {1};
  back.adopt_preserved_fields_from(next);
  CHECK_EQ(back.timing_offset_ms, 400);  // switching back restores it
  CHECK_EQ(back.source_timing_offsets_ms.at(9), -150);
  CHECK_EQ(back.skipped_external_ids.size(), static_cast<std::size_t>(1));

  // Older documents only had timing_offset_ms: adopted into the map.
  LyricsDocument legacy;
  legacy.external_id = 3;
  legacy.timing_offset_ms = 250;
  LyricsDocument fresh;
  fresh.external_id = 3;
  fresh.adopt_preserved_fields_from(legacy);
  CHECK_EQ(fresh.timing_offset_ms, 250);
}

TEST(LyricsStore, statuses_roundtrip) {
  TempStore store;
  for (auto status : {LyricsStatus::Ready, LyricsStatus::NotFound,
                      LyricsStatus::Rejected, LyricsStatus::Instrumental}) {
    LyricsDocument doc;
    doc.song_id = "status-song";
    doc.status = status;
    CHECK_TRUE(LyricsStore::save(doc));
    const auto loaded = LyricsStore::load("status-song");
    CHECK_TRUE(loaded && loaded->status == status);
  }
  CHECK_TRUE(LyricsStore::mark_not_found("nf", "A", "T"));
  CHECK_TRUE(LyricsStore::load("nf")->status == LyricsStatus::NotFound);
}

TEST(LyricsStore, corrupt_and_legacy_files) {
  TempStore store;
  CHECK_FALSE(LyricsStore::load("").has_value());
  CHECK_FALSE(LyricsStore::save(LyricsDocument{}));
  CHECK_FALSE(LyricsStore::remove(""));
  CHECK_TRUE(LyricsStore::remove("never-saved"));  // nothing to delete is fine

  LyricsDocument doc;
  doc.song_id = "x";
  doc.plain = "hi";
  CHECK_TRUE(LyricsStore::save(doc));
  // Find the file and corrupt it.
  fs::path file;
  for (const auto& e : fs::recursive_directory_iterator(store.dir)) {
    if (e.is_regular_file()) {
      file = e.path();
    }
  }
  CHECK_FALSE(file.empty());
  { std::ofstream(file, std::ios::trunc) << "{ not json"; }
  CHECK_FALSE(LyricsStore::load("x").has_value());
  { std::ofstream(file, std::ios::trunc) << "[1, 2]"; }
  CHECK_FALSE(LyricsStore::load("x").has_value());

  // Old cache: timing_offset_ms only, odd offset keys ignored.
  { std::ofstream(file, std::ios::trunc) << R"({"song_id":"x","plain":"hi",
      "status":"ready","external_id":12,"timing_offset_ms":-300,
      "source_timing_offsets_ms":{"abc":5,"0":7,"14":"str","15":90}})"; }
  const auto legacy = LyricsStore::load("x");
  CHECK_TRUE(legacy.has_value());
  if (legacy) {
    CHECK_EQ(legacy->timing_offset_ms, -300);
    CHECK_EQ(legacy->source_timing_offsets_ms.at(12), -300);
    CHECK_EQ(legacy->source_timing_offsets_ms.at(15), 90);
    CHECK_EQ(legacy->source_timing_offsets_ms.size(), static_cast<std::size_t>(2));
  }
  CHECK_TRUE(LyricsStore::remove("x"));
  CHECK_FALSE(LyricsStore::load("x").has_value());
}

TEST(LyricsStore, clear_lyrics_keeps_nudges_and_skips_current) {
  TempStore store;
  LyricsDocument doc;
  doc.song_id = "c";
  doc.synced_lrc = "[00:01.00]x";
  doc.external_id = 21;
  doc.timing_offset_ms = 120;
  doc.remember_timing_offset();
  CHECK_TRUE(LyricsStore::save(doc));
  CHECK_TRUE(LyricsStore::clear_lyrics(doc));
  const auto cleared = LyricsStore::load("c");
  CHECK_TRUE(cleared.has_value());
  if (cleared) {
    CHECK_FALSE(cleared->has_displayable());
    CHECK_EQ(cleared->source_timing_offsets_ms.at(21), 120);
    bool skipped = false;
    for (auto id : cleared->skipped_external_ids) {
      skipped = skipped || id == 21;
    }
    CHECK_TRUE(skipped);
  }
  CHECK_FALSE(LyricsStore::clear_lyrics(LyricsDocument{}));
}

TEST(LyricsStore, unwritable_directory_fails_cleanly) {
  const auto root = make_temp_dir("radio-lyrics-ro");
  { std::ofstream(root / "blocker") << "file"; }
  LyricsStore::set_directory_override_for_test((root / "blocker" / "lyrics").string());
  LyricsDocument doc;
  doc.song_id = "s";
  doc.plain = "p";
  CHECK_FALSE(LyricsStore::save(doc));
  CHECK_FALSE(LyricsStore::load("s").has_value());
  LyricsStore::clear_directory_override_for_test();
  std::error_code ec;
  fs::remove_all(root, ec);
}

TEST(LyricsStore, default_directory_under_cache_home) {
  LyricsStore::clear_directory_override_for_test();
  CHECK(LyricsStore::directory().find("radio-player") != std::string::npos);
}

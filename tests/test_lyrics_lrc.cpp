#include "minitest.hpp"

#include "lyrics/lrc.hpp"

TEST(LyricsLrc, parses_basic_timestamps) {
  const char* lrc =
      "[00:12.00] First line\n"
      "[00:15.50] Second line\n"
      "[01:02.05] Third line\n";
  const auto lines = radio::lyrics::parse_lrc(lrc);
  CHECK_EQ(lines.size(), static_cast<std::size_t>(3));
  CHECK_EQ(lines[0].text, std::string("First line"));
  CHECK_EQ(lines[0].offset_ns, 12'000'000'000LL);
  CHECK_EQ(lines[1].text, std::string("Second line"));
  CHECK_EQ(lines[1].offset_ns, 15'500'000'000LL);
  CHECK_EQ(lines[2].text, std::string("Third line"));
  CHECK_EQ(lines[2].offset_ns, 62'050'000'000LL);
}

TEST(LyricsLrc, multi_timestamp_and_metadata_ignored) {
  const char* lrc =
      "[ar:Someone]\n"
      "[ti:Song]\n"
      "[00:01.00][00:02.00] Shared text\n";
  const auto lines = radio::lyrics::parse_lrc(lrc);
  CHECK_EQ(lines.size(), static_cast<std::size_t>(2));
  CHECK_EQ(lines[0].text, std::string("Shared text"));
  CHECK_EQ(lines[1].text, std::string("Shared text"));
  CHECK_TRUE(lines[0].offset_ns < lines[1].offset_ns);
}

TEST(LyricsLrc, active_line_index) {
  std::vector<radio::lyrics::LyricLine> lines(3);
  lines[0].offset_ns = 5'000'000'000LL;
  lines[0].text = "a";
  lines[1].offset_ns = 10'000'000'000LL;
  lines[1].text = "b";
  lines[2].offset_ns = 20'000'000'000LL;
  lines[2].text = "c";
  CHECK_EQ(radio::lyrics::active_line_index(lines, 0), -1);
  CHECK_EQ(radio::lyrics::active_line_index(lines, 5'000'000'000LL), 0);
  CHECK_EQ(radio::lyrics::active_line_index(lines, 12'000'000'000LL), 1);
  CHECK_EQ(radio::lyrics::active_line_index(lines, 99'000'000'000LL), 2);
}

TEST(LyricsLrc, applies_offset_tag) {
  const char* lrc =
      "[offset:500]\n"
      "[00:01.00] Hello\n"
      "[offset:-200]\n"
      "[00:02.00] World\n";
  const auto parsed = radio::lyrics::parse_lrc_with_offset(lrc);
  // Last [offset:] wins (standard LRC behavior for duplicate tags).
  CHECK_EQ(parsed.meta.offset_ms, -200);
  CHECK_EQ(parsed.lines.size(), static_cast<std::size_t>(2));
  CHECK_EQ(parsed.lines[0].offset_ns, 800'000'000LL);   // 1.00s - 200ms
  CHECK_EQ(parsed.lines[1].offset_ns, 1'800'000'000LL);  // 2.00s - 200ms
}

TEST(LyricsLrc, enhanced_word_tags_and_metadata) {
  const char* lrc =
      "[ar:Artist]\n"
      "[ti:Title]\n"
      "[00:01.00] <00:01.00>Hello <00:01.50>world\n";
  const auto parsed = radio::lyrics::parse_lrc_with_offset(lrc);
  CHECK_EQ(parsed.meta.artist, std::string("Artist"));
  CHECK_EQ(parsed.meta.title, std::string("Title"));
  CHECK_EQ(parsed.lines.size(), static_cast<std::size_t>(1));
  CHECK_EQ(parsed.lines[0].words.size(), static_cast<std::size_t>(2));
  CHECK_EQ(parsed.lines[0].words[0].text, std::string("Hello "));
  CHECK_EQ(parsed.lines[0].words[1].text, std::string("world"));
  CHECK_EQ(radio::lyrics::active_word_index(parsed.lines[0], 1'200'000'000LL),
           0);
  CHECK_EQ(radio::lyrics::active_word_index(parsed.lines[0], 1'600'000'000LL),
           1);
}

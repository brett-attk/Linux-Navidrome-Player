#include "minitest.hpp"

#include "lyrics/lyricsfile.hpp"

TEST(Lyricsfile, parses_lines_words_and_metadata) {
  const char* yaml = R"(version: '1.0'
metadata:
  title: Example Song
  artist: Example Artist
  language: en
  offset_ms: 100
  instrumental: false
lines:
  - text: Hello world
    start_ms: 1200
    end_ms: 2800
    words:
      - text: 'Hello '
        start_ms: 1200
        end_ms: 1900
      - text: world
        start_ms: 1900
        end_ms: 2800
plain: |
  Hello world
)";
  const auto parsed = radio::lyrics::parse_lyricsfile(yaml);
  CHECK_TRUE(parsed.ok);
  CHECK_EQ(parsed.title, std::string("Example Song"));
  CHECK_EQ(parsed.artist, std::string("Example Artist"));
  CHECK_EQ(parsed.language, std::string("en"));
  CHECK_EQ(parsed.offset_ms, 100);
  CHECK_EQ(parsed.lines.size(), static_cast<std::size_t>(1));
  CHECK_EQ(parsed.lines[0].text, std::string("Hello world"));
  // offset_ms applied: 1200ms + 100ms
  CHECK_EQ(parsed.lines[0].offset_ns, 1'300'000'000LL);
  CHECK_EQ(parsed.lines[0].words.size(), static_cast<std::size_t>(2));
  CHECK_EQ(parsed.lines[0].words[0].text, std::string("Hello "));
  CHECK_EQ(parsed.lines[0].words[1].text, std::string("world"));
  CHECK_TRUE(parsed.plain.find("Hello world") != std::string::npos);
}

TEST(Lyricsfile, instrumental) {
  const char* yaml = R"(version: '1.0'
metadata:
  title: No Words
  artist: Band
  instrumental: true
)";
  const auto parsed = radio::lyrics::parse_lyricsfile(yaml);
  CHECK_TRUE(parsed.ok);
  CHECK_TRUE(parsed.instrumental);
  CHECK_TRUE(parsed.lines.empty());
}

TEST(Lyricsfile, lrclib_indent_keeps_words_nested) {
  // LRCLIB emits line list items at column 0 and word items at indent 2
  // (same level as start_ms), not deeper.
  const char* yaml = R"(version: '1.0'
metadata:
  title: Shape of You
  artist: Ed Sheeran
  instrumental: false
lines:
- text: The club isn't the best place to find a lover
  start_ms: 9850
  end_ms: 12010
  words:
  - text: 'The '
    start_ms: 10023
  - text: 'club '
    start_ms: 11294
  - text: lover
    start_ms: 12002
- text: So the bar is where I go
  start_ms: 12010
  end_ms: 13581
)";
  const auto parsed = radio::lyrics::parse_lyricsfile(yaml);
  CHECK_TRUE(parsed.ok);
  CHECK_EQ(parsed.lines.size(), static_cast<std::size_t>(2));
  CHECK_EQ(parsed.lines[0].text,
           std::string("The club isn't the best place to find a lover"));
  CHECK_EQ(parsed.lines[0].words.size(), static_cast<std::size_t>(3));
  CHECK_EQ(parsed.lines[0].words[0].text, std::string("The "));
  CHECK_EQ(parsed.lines[0].words[1].text, std::string("club "));
  CHECK_EQ(parsed.lines[0].words[2].text, std::string("lover"));
  CHECK_EQ(parsed.lines[1].text, std::string("So the bar is where I go"));
  CHECK_TRUE(parsed.lines[1].words.empty());
}

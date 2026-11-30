#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace radio::lyrics {

struct LyricWord {
  std::int64_t offset_ns = 0;
  std::int64_t end_ns = -1;  // <0 means unknown
  std::string text;
};

struct LyricLine {
  std::int64_t offset_ns = 0;
  std::int64_t end_ns = -1;  // <0 means unknown
  std::string text;
  std::vector<LyricWord> words;
};

struct LrcMetadata {
  std::string artist;
  std::string title;
  std::string album;
  std::string author;   // [by:]
  std::string length;   // [length:] raw
  std::int32_t offset_ms = 0;
};

struct ParsedLrc {
  std::vector<LyricLine> lines;
  LrcMetadata meta;
};

// Parse LRC / enhanced LRC. Applies [offset:±ms]. Supports <mm:ss.xx>word tags.
ParsedLrc parse_lrc_with_offset(std::string_view lrc);
std::vector<LyricLine> parse_lrc(std::string_view lrc);

// Index of the active karaoke line for position_ns, or -1 if none yet.
int active_line_index(const std::vector<LyricLine>& lines,
                      std::int64_t position_ns);

// Index of the active word within a line, or -1 if none / no words.
int active_word_index(const LyricLine& line, std::int64_t position_ns);

}  // namespace radio::lyrics

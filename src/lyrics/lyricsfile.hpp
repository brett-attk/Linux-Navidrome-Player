#pragma once

#include "lyrics/lrc.hpp"

#include <cstdint>
#include <string>
#include <string_view>

namespace radio::lyrics {

struct ParsedLyricsfile {
  bool ok = false;
  bool instrumental = false;
  std::string version;
  std::string title;
  std::string artist;
  std::string album;
  std::string language;
  std::string plain;
  std::int32_t offset_ms = 0;
  std::int32_t duration_ms = 0;
  std::vector<LyricLine> lines;
  std::string error;
};

// Best-effort Lyricsfile 1.0 YAML parser (LRCLIB subset). On failure, ok=false
// and callers should fall back to syncedLyrics / plainLyrics.
ParsedLyricsfile parse_lyricsfile(std::string_view yaml);

}  // namespace radio::lyrics

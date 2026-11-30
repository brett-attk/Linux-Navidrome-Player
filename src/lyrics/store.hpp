#pragma once

#include "lyrics/lrc.hpp"
#include "lyrics/lyricsfile.hpp"

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace radio::lyrics {

enum class LyricsStatus {
  Ready,      // has synced and/or plain text
  NotFound,   // looked up online, nothing useful
  Rejected,   // legacy clear marker; LyricsService refetches these
  Instrumental,
};

struct LyricsDocument {
  std::string song_id;
  std::string artist;
  std::string title;
  std::string album;
  std::string language;
  std::string source;  // e.g. "lrclib"
  std::string synced_lrc;
  std::string plain;
  std::string lyricsfile;  // raw Lyricsfile YAML when provided by LRCLIB
  LyricsStatus status = LyricsStatus::Ready;
  std::int64_t fetched_at_unix = 0;
  std::int32_t duration_sec = 0;
  bool instrumental = false;
  bool has_word_sync = false;
  // LRCLIB record id for the active match (0 if unknown / non-LRCLIB).
  std::int64_t external_id = 0;
  // Previously tried LRCLIB ids (timing/source retries); skipped on next fetch.
  std::vector<std::int64_t> skipped_external_ids;
  // LRCLIB JSON `offset` and/or lyricsfile metadata.offset_ms (ms).
  std::int32_t api_offset_ms = 0;
  // User nudge in milliseconds (positive = later / delay highlight).
  std::int32_t timing_offset_ms = 0;
  // Per-LRCLIB-id nudges so switching sources (and coming back) keeps timing.
  std::map<std::int64_t, std::int32_t> source_timing_offsets_ms;

  // Persist the current timing_offset_ms against external_id (no-op if id<=0).
  void remember_timing_offset();

  // Restore timing_offset_ms from source_timing_offsets_ms for external_id.
  void apply_saved_timing_offset();

  // Carry timing nudges / skip list from a previous cache entry onto a new fetch.
  void adopt_preserved_fields_from(const LyricsDocument& previous);

  std::vector<LyricLine> timed_lines() const {
    std::vector<LyricLine> lines;
    std::vector<LyricLine> lrc_lines;
    if (!synced_lrc.empty()) {
      lrc_lines = parse_lrc(synced_lrc);
    }
    if (!lyricsfile.empty()) {
      const auto parsed = parse_lyricsfile(lyricsfile);
      if (parsed.ok && !parsed.lines.empty()) {
        lines = parsed.lines;
        // Safety: if lyricsfile parse fragmented lines into near-word rows,
        // prefer the LRC line list instead.
        if (!lrc_lines.empty() && lines.size() > lrc_lines.size() * 3) {
          lines = lrc_lines;
        }
      }
    }
    if (lines.empty()) {
      lines = std::move(lrc_lines);
    }
    const std::int64_t extra_ns =
        (static_cast<std::int64_t>(api_offset_ms) +
         static_cast<std::int64_t>(timing_offset_ms)) *
        1'000'000LL;
    if (extra_ns != 0) {
      for (auto& line : lines) {
        line.offset_ns += extra_ns;
        if (line.offset_ns < 0) {
          line.offset_ns = 0;
        }
        if (line.end_ns >= 0) {
          line.end_ns += extra_ns;
          if (line.end_ns < 0) {
            line.end_ns = 0;
          }
        }
        for (auto& word : line.words) {
          word.offset_ns += extra_ns;
          if (word.offset_ns < 0) {
            word.offset_ns = 0;
          }
          if (word.end_ns >= 0) {
            word.end_ns += extra_ns;
            if (word.end_ns < 0) {
              word.end_ns = 0;
            }
          }
        }
      }
    }
    return lines;
  }

  std::string display_plain() const {
    if (!plain.empty()) {
      return plain;
    }
    if (!lyricsfile.empty()) {
      const auto parsed = parse_lyricsfile(lyricsfile);
      if (!parsed.plain.empty()) {
        return parsed.plain;
      }
    }
    return synced_lrc;
  }

  bool has_displayable() const {
    if (status == LyricsStatus::Instrumental || instrumental) {
      return false;
    }
    return status == LyricsStatus::Ready &&
           (!synced_lrc.empty() || !plain.empty() || !lyricsfile.empty());
  }
  bool has_synced() const {
    if (!has_displayable()) {
      return false;
    }
    return !timed_lines().empty();
  }
};

// On-disk lyrics under ~/.cache/radio-player/lyrics/ (keyed by song id).
class LyricsStore {
 public:
  static std::string directory();
  static std::optional<LyricsDocument> load(const std::string& song_id);
  static bool save(const LyricsDocument& doc);
  static bool remove(const std::string& song_id);
  // Drop lyric text so the next play re-fetches. Keeps timing nudges and adds
  // previous.external_id to skipped_external_ids (auto-pick prefers another).
  static bool clear_lyrics(const LyricsDocument& previous);
  // Legacy permanent reject marker (treated as refetchable by LyricsService).
  static bool mark_rejected(const std::string& song_id, const std::string& artist,
                            const std::string& title);
  static bool mark_not_found(const std::string& song_id, const std::string& artist,
                             const std::string& title);

  // Tests may override the root directory.
  static void set_directory_override_for_test(std::string path);
  static void clear_directory_override_for_test();

 private:
  static std::string path_for(const std::string& song_id);
};

}  // namespace radio::lyrics

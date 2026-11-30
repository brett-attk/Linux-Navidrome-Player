#pragma once

#include "lyrics/store.hpp"
#include "subsonic/models.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace radio::lyrics {

// One selectable LRCLIB match for the source dropdown.
struct LyricsSourceOption {
  std::int64_t external_id = 0;
  std::string title;
  std::string artist;
  std::string album;
  int duration_sec = 0;
  bool instrumental = false;
  bool has_word_sync = false;
  bool has_synced = false;
  bool has_plain = false;
  bool has_lyricsfile = false;

  // Short label for UI dropdowns.
  std::string label() const;
};

struct FetchResult {
  bool ok = false;
  bool not_found = false;
  LyricsDocument doc;
  std::vector<LyricsSourceOption> sources;
  std::string error;
};

// Blocking LRCLIB search + pick best match. Also returns ranked source options.
// skip_external_ids are deprioritized for auto-pick (still listed in sources).
FetchResult fetch_lrclib(const subsonic::Song& song,
                         const std::vector<std::int64_t>& skip_external_ids = {});

// Blocking fetch of one LRCLIB record by id. sources lists nearby search hits.
FetchResult fetch_lrclib_by_id(const subsonic::Song& song,
                               std::int64_t external_id);

// Search only — populate source dropdown without changing the active lyrics.
FetchResult list_lrclib_sources(const subsonic::Song& song);

}  // namespace radio::lyrics

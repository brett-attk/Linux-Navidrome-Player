#pragma once

#include "lyrics/store.hpp"
#include "subsonic/models.hpp"

#include <gio/gio.h>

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

// LRCLIB API root, "https://lrclib.net" by default. Tests point it at a local
// server; an empty string restores the default. Thread-safe.
void set_lrclib_base_url(std::string base_url);
std::string lrclib_base_url();

// All fetches block. `cancel` (optional) aborts an in-flight request from
// another thread; a cancelled fetch returns with an error.

// LRCLIB search + pick best match. Also returns ranked source options.
// skip_external_ids are deprioritized for auto-pick (still listed in sources).
FetchResult fetch_lrclib(const subsonic::Song& song,
                         const std::vector<std::int64_t>& skip_external_ids = {},
                         GCancellable* cancel = nullptr);

// One LRCLIB record by id. sources lists nearby search hits.
FetchResult fetch_lrclib_by_id(const subsonic::Song& song,
                               std::int64_t external_id,
                               GCancellable* cancel = nullptr);

// Search only — populate source dropdown without changing the active lyrics.
FetchResult list_lrclib_sources(const subsonic::Song& song,
                                GCancellable* cancel = nullptr);

}  // namespace radio::lyrics

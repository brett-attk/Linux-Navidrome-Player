#include "lyrics/store.hpp"

#include "util/log.hpp"

#include <glib.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <system_error>

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace radio::lyrics {

void LyricsDocument::remember_timing_offset() {
  if (external_id > 0) {
    source_timing_offsets_ms[external_id] = timing_offset_ms;
  }
}

void LyricsDocument::apply_saved_timing_offset() {
  if (external_id <= 0) {
    // Keep timing_offset_ms as-is when there is no LRCLIB id to key the map.
    return;
  }
  const auto it = source_timing_offsets_ms.find(external_id);
  if (it != source_timing_offsets_ms.end()) {
    timing_offset_ms = it->second;
  } else if (timing_offset_ms != 0) {
    source_timing_offsets_ms[external_id] = timing_offset_ms;
  }
}

void LyricsDocument::adopt_preserved_fields_from(const LyricsDocument& previous) {
  source_timing_offsets_ms = previous.source_timing_offsets_ms;
  if (previous.external_id > 0 && previous.timing_offset_ms != 0 &&
      source_timing_offsets_ms.find(previous.external_id) ==
          source_timing_offsets_ms.end()) {
    source_timing_offsets_ms[previous.external_id] = previous.timing_offset_ms;
  }
  if (skipped_external_ids.empty()) {
    skipped_external_ids = previous.skipped_external_ids;
  }
  apply_saved_timing_offset();
}

namespace {

std::mutex g_override_mu;
std::string g_dir_override;

std::string xdg_cache_home() {
  const char* xdg = std::getenv("XDG_CACHE_HOME");
  if (xdg && *xdg) {
    return xdg;
  }
  const char* home = std::getenv("HOME");
  if (home && *home) {
    return (fs::path(home) / ".cache").string();
  }
  return ".cache";
}

std::string hash_song_id(const std::string& song_id) {
  gchar* digest = g_compute_checksum_for_string(G_CHECKSUM_SHA256,
                                                song_id.c_str(), song_id.size());
  std::string out = digest ? digest : "unknown";
  g_free(digest);
  return out;
}

const char* status_to_string(LyricsStatus s) {
  switch (s) {
    case LyricsStatus::Ready:
      return "ready";
    case LyricsStatus::NotFound:
      return "not_found";
    case LyricsStatus::Rejected:
      return "rejected";
    case LyricsStatus::Instrumental:
      return "instrumental";
  }
  return "ready";
}

LyricsStatus status_from_string(const std::string& s) {
  if (s == "not_found") {
    return LyricsStatus::NotFound;
  }
  if (s == "rejected") {
    return LyricsStatus::Rejected;
  }
  if (s == "instrumental") {
    return LyricsStatus::Instrumental;
  }
  return LyricsStatus::Ready;
}

std::int64_t now_unix() {
  return std::chrono::duration_cast<std::chrono::seconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

}  // namespace

void LyricsStore::set_directory_override_for_test(std::string path) {
  std::lock_guard lock(g_override_mu);
  g_dir_override = std::move(path);
}

void LyricsStore::clear_directory_override_for_test() {
  std::lock_guard lock(g_override_mu);
  g_dir_override.clear();
}

std::string LyricsStore::directory() {
  std::lock_guard lock(g_override_mu);
  if (!g_dir_override.empty()) {
    return g_dir_override;
  }
  return (fs::path(xdg_cache_home()) / "radio-player" / "lyrics").string();
}

std::string LyricsStore::path_for(const std::string& song_id) {
  return (fs::path(directory()) / (hash_song_id(song_id) + ".json")).string();
}

std::optional<LyricsDocument> LyricsStore::load(const std::string& song_id) {
  if (song_id.empty()) {
    return std::nullopt;
  }
  const auto path = path_for(song_id);
  std::ifstream in(path);
  if (!in) {
    return std::nullopt;
  }
  try {
    json j;
    in >> j;
    LyricsDocument doc;
    doc.song_id = j.value("song_id", song_id);
    doc.artist = j.value("artist", "");
    doc.title = j.value("title", "");
    doc.album = j.value("album", "");
    doc.source = j.value("source", "");
    doc.language = j.value("language", "");
    doc.synced_lrc = j.value("synced_lrc", "");
    doc.plain = j.value("plain", "");
    doc.lyricsfile = j.value("lyricsfile", "");
    doc.status = status_from_string(j.value("status", "ready"));
    doc.fetched_at_unix = j.value("fetched_at_unix", static_cast<std::int64_t>(0));
    doc.duration_sec = j.value("duration_sec", 0);
    doc.instrumental = j.value("instrumental", false);
    doc.has_word_sync = j.value("has_word_sync", false);
    doc.external_id = j.value("external_id", static_cast<std::int64_t>(0));
    doc.api_offset_ms = j.value("api_offset_ms", 0);
    doc.timing_offset_ms = j.value("timing_offset_ms", 0);
    if (j.contains("skipped_external_ids") && j["skipped_external_ids"].is_array()) {
      for (const auto& item : j["skipped_external_ids"]) {
        if (item.is_number_integer()) {
          doc.skipped_external_ids.push_back(item.get<std::int64_t>());
        }
      }
    }
    if (j.contains("source_timing_offsets_ms") &&
        j["source_timing_offsets_ms"].is_object()) {
      for (auto it = j["source_timing_offsets_ms"].begin();
           it != j["source_timing_offsets_ms"].end(); ++it) {
        if (!it.value().is_number_integer()) {
          continue;
        }
        try {
          const auto id = static_cast<std::int64_t>(std::stoll(it.key()));
          if (id > 0) {
            doc.source_timing_offsets_ms[id] = it.value().get<std::int32_t>();
          }
        } catch (...) {
        }
      }
    }
    // Older caches only had timing_offset_ms; seed the per-source map.
    if (doc.external_id > 0 && doc.timing_offset_ms != 0 &&
        doc.source_timing_offsets_ms.find(doc.external_id) ==
            doc.source_timing_offsets_ms.end()) {
      doc.source_timing_offsets_ms[doc.external_id] = doc.timing_offset_ms;
    }
    doc.apply_saved_timing_offset();
    return doc;
  } catch (const std::exception& ex) {
    util::log_warn("lyrics", std::string{"store load failed: "} + ex.what());
    return std::nullopt;
  } catch (...) {
    util::log_warn("lyrics", "store load failed: unknown error");
    return std::nullopt;
  }
}

bool LyricsStore::save(const LyricsDocument& doc) {
  if (doc.song_id.empty()) {
    return false;
  }
  std::error_code ec;
  fs::create_directories(directory(), ec);
  if (ec) {
    util::log_warn("lyrics", "store mkdir failed: " + ec.message());
    return false;
  }
  json offsets = json::object();
  for (const auto& [id, ms] : doc.source_timing_offsets_ms) {
    if (id > 0) {
      offsets[std::to_string(id)] = ms;
    }
  }
  const json j{
      {"song_id", doc.song_id},
      {"artist", doc.artist},
      {"title", doc.title},
      {"album", doc.album},
      {"language", doc.language},
      {"source", doc.source},
      {"synced_lrc", doc.synced_lrc},
      {"plain", doc.plain},
      {"lyricsfile", doc.lyricsfile},
      {"status", status_to_string(doc.status)},
      {"fetched_at_unix",
       doc.fetched_at_unix > 0 ? doc.fetched_at_unix : now_unix()},
      {"duration_sec", doc.duration_sec},
      {"instrumental", doc.instrumental},
      {"has_word_sync", doc.has_word_sync},
      {"external_id", doc.external_id},
      {"skipped_external_ids", doc.skipped_external_ids},
      {"api_offset_ms", doc.api_offset_ms},
      {"timing_offset_ms", doc.timing_offset_ms},
      {"source_timing_offsets_ms", std::move(offsets)},
  };
  const auto path = path_for(doc.song_id);
  const auto tmp = path + ".tmp";
  try {
    {
      std::ofstream out(tmp, std::ios::out | std::ios::trunc);
      if (!out) {
        util::log_warn("lyrics", "store save open failed id=" + doc.song_id);
        return false;
      }
      out << j.dump(2);
    }
    fs::rename(tmp, path, ec);
    if (ec) {
      util::log_warn("lyrics", "store save rename failed id=" + doc.song_id +
                                   " msg=" + ec.message());
      fs::remove(tmp, ec);
      return false;
    }
    util::log_debug("lyrics", "store saved id=" + doc.song_id + " status=" +
                                  status_to_string(doc.status) +
                                  " external_id=" +
                                  std::to_string(doc.external_id));
    return true;
  } catch (const std::exception& ex) {
    util::log_warn("lyrics", std::string{"store save failed: "} + ex.what());
    fs::remove(tmp, ec);
    return false;
  }
}

bool LyricsStore::remove(const std::string& song_id) {
  if (song_id.empty()) {
    return false;
  }
  std::error_code ec;
  const bool ok = fs::remove(path_for(song_id), ec) || !ec;
  if (ok) {
    util::log_info("lyrics", "store removed id=" + song_id);
  } else {
    util::log_warn("lyrics", "store remove failed id=" + song_id +
                                 " msg=" + ec.message());
  }
  return ok;
}

bool LyricsStore::clear_lyrics(const LyricsDocument& previous) {
  if (previous.song_id.empty()) {
    return false;
  }
  LyricsDocument doc;
  doc.song_id = previous.song_id;
  doc.artist = previous.artist;
  doc.title = previous.title;
  doc.album = previous.album;
  doc.source = "user";
  doc.status = LyricsStatus::Ready;
  doc.fetched_at_unix = now_unix();
  doc.skipped_external_ids = previous.skipped_external_ids;
  doc.source_timing_offsets_ms = previous.source_timing_offsets_ms;
  if (previous.external_id > 0) {
    const auto it =
        std::find(doc.skipped_external_ids.begin(),
                  doc.skipped_external_ids.end(), previous.external_id);
    if (it == doc.skipped_external_ids.end()) {
      doc.skipped_external_ids.push_back(previous.external_id);
    }
  }
  util::log_info("lyrics", "clear lyrics id=" + previous.song_id +
                               " skipped_external_id=" +
                               std::to_string(previous.external_id) +
                               " skip_count=" +
                               std::to_string(doc.skipped_external_ids.size()));
  return save(doc);
}

bool LyricsStore::mark_rejected(const std::string& song_id,
                                const std::string& artist,
                                const std::string& title) {
  LyricsDocument previous;
  previous.song_id = song_id;
  previous.artist = artist;
  previous.title = title;
  if (auto existing = load(song_id)) {
    previous = *existing;
    previous.artist = artist.empty() ? previous.artist : artist;
    previous.title = title.empty() ? previous.title : title;
  }
  return clear_lyrics(previous);
}

bool LyricsStore::mark_not_found(const std::string& song_id,
                                 const std::string& artist,
                                 const std::string& title) {
  LyricsDocument doc;
  doc.song_id = song_id;
  doc.artist = artist;
  doc.title = title;
  doc.source = "lrclib";
  doc.status = LyricsStatus::NotFound;
  doc.fetched_at_unix = now_unix();
  return save(doc);
}

}  // namespace radio::lyrics

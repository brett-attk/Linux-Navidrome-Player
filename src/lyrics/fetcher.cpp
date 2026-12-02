#include "lyrics/fetcher.hpp"

#include "lyrics/lyricsfile.hpp"
#include "util/log.hpp"

#include <glib.h>
#include <libsoup/soup.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <mutex>
#include <sstream>
#include <string>

using json = nlohmann::json;

namespace radio::lyrics {
namespace {

std::string url_encode(const std::string& value) {
  gchar* encoded = g_uri_escape_string(value.c_str(), nullptr, FALSE);
  std::string result = encoded ? encoded : value;
  g_free(encoded);
  return result;
}

std::string ascii_lower(std::string s) {
  for (char& c : s) {
    if (c >= 'A' && c <= 'Z') {
      c = static_cast<char>(c - 'A' + 'a');
    }
  }
  return s;
}

std::string json_string_or_empty(const json& item, const char* key) {
  if (!item.contains(key) || item[key].is_null()) {
    return {};
  }
  if (item[key].is_string()) {
    return item[key].get<std::string>();
  }
  return {};
}

constexpr const char* kDefaultLrclibBase = "https://lrclib.net";

std::mutex& base_url_mutex() {
  static std::mutex mu;
  return mu;
}

std::string& base_url_storage() {
  static std::string url = kDefaultLrclibBase;
  return url;
}

std::string build_search_url(const subsonic::Song& song) {
  std::ostringstream oss;
  oss << lrclib_base_url() << "/api/search?track_name=" << url_encode(song.title)
      << "&artist_name=" << url_encode(song.artist);
  if (!song.album.empty()) {
    oss << "&album_name=" << url_encode(song.album);
  }
  return oss.str();
}

std::int32_t api_offset_to_ms(const json& item) {
  if (!item.contains("offset") || !item["offset"].is_number()) {
    return 0;
  }
  const double value = item["offset"].get<double>();
  // LRCLIB historically used seconds; values beyond ±120 are treated as ms.
  if (value >= -120.0 && value <= 120.0) {
    return static_cast<std::int32_t>(std::lround(value * 1000.0));
  }
  return static_cast<std::int32_t>(std::lround(value));
}

double score_candidate(const json& j, const subsonic::Song& song) {
  if (j.value("instrumental", false)) {
    // Still selectable so the UI can show "instrumental".
    return 1.0;
  }

  const std::string synced = json_string_or_empty(j, "syncedLyrics");
  const std::string plain = json_string_or_empty(j, "plainLyrics");
  const std::string lyricsfile = json_string_or_empty(j, "lyricsfile");
  if (synced.empty() && plain.empty() && lyricsfile.empty()) {
    return -1;
  }

  double score = 0;
  if (j.value("hasWordSync", false) ||
      (!lyricsfile.empty() && lyricsfile.find("words:") != std::string::npos)) {
    score += 2000.0;
  } else if (!synced.empty()) {
    score += 1000.0;
  } else if (!lyricsfile.empty()) {
    score += 900.0;
  } else {
    score += 100.0;
  }

  const int cand_dur = j.value("duration", 0);
  if (song.duration > 0 && cand_dur > 0) {
    const int diff = std::abs(song.duration - cand_dur);
    if (diff <= 2) {
      score += 250.0;
    } else if (diff <= 5) {
      score += 120.0;
    } else if (diff <= 15) {
      score += 40.0;
    } else {
      score -= static_cast<double>(diff);
    }
  }

  const std::string track =
      ascii_lower(j.value("trackName", j.value("name", "")));
  const std::string artist = ascii_lower(j.value("artistName", ""));
  if (!track.empty() && track == ascii_lower(song.title)) {
    score += 50.0;
  }
  if (!artist.empty() && artist == ascii_lower(song.artist)) {
    score += 50.0;
  }
  if (!song.album.empty()) {
    const std::string album = ascii_lower(j.value("albumName", ""));
    if (!album.empty() && album == ascii_lower(song.album)) {
      score += 25.0;
    }
  }
  return score;
}

void fill_document_from_item(LyricsDocument& doc, const json& item,
                             const subsonic::Song& song) {
  doc.song_id = song.id;
  doc.source = "lrclib";
  doc.external_id = item.value("id", static_cast<std::int64_t>(0));
  doc.title = json_string_or_empty(item, "trackName");
  if (doc.title.empty()) {
    doc.title = json_string_or_empty(item, "name");
  }
  if (doc.title.empty()) {
    doc.title = song.title;
  }
  doc.artist = json_string_or_empty(item, "artistName");
  if (doc.artist.empty()) {
    doc.artist = song.artist;
  }
  doc.album = json_string_or_empty(item, "albumName");
  if (doc.album.empty()) {
    doc.album = song.album;
  }
  doc.duration_sec = item.value("duration", 0);
  doc.instrumental = item.value("instrumental", false);
  doc.has_word_sync = item.value("hasWordSync", false);
  doc.synced_lrc = json_string_or_empty(item, "syncedLyrics");
  doc.plain = json_string_or_empty(item, "plainLyrics");
  doc.lyricsfile = json_string_or_empty(item, "lyricsfile");
  doc.api_offset_ms = api_offset_to_ms(item);

  if (!doc.lyricsfile.empty()) {
    const auto parsed = parse_lyricsfile(doc.lyricsfile);
    if (parsed.ok) {
      if (!parsed.language.empty()) {
        doc.language = parsed.language;
      }
      if (parsed.instrumental) {
        doc.instrumental = true;
      }
      if (!parsed.lines.empty()) {
        doc.has_word_sync =
            doc.has_word_sync ||
            std::any_of(parsed.lines.begin(), parsed.lines.end(),
                        [](const LyricLine& line) {
                          return !line.words.empty();
                        });
      }
      if (doc.plain.empty() && !parsed.plain.empty()) {
        doc.plain = parsed.plain;
      }
      // lyricsfile metadata.offset_ms is already applied inside parse; if the
      // JSON also has offset, keep api_offset_ms for timed_lines() extras only
      // when it did not come from the YAML (avoid double-applying YAML offset).
      if (parsed.offset_ms != 0 && doc.api_offset_ms == 0) {
        // Already baked into parsed lines; timed_lines() will re-parse YAML and
        // re-apply. Do not also add via api_offset_ms.
      }
    }
  }

  // Enrich from LRC metadata tags when API fields are sparse.
  if (!doc.synced_lrc.empty()) {
    const auto lrc = parse_lrc_with_offset(doc.synced_lrc);
    if (doc.artist.empty() && !lrc.meta.artist.empty()) {
      doc.artist = lrc.meta.artist;
    }
    if (doc.title.empty() && !lrc.meta.title.empty()) {
      doc.title = lrc.meta.title;
    }
    if (doc.album.empty() && !lrc.meta.album.empty()) {
      doc.album = lrc.meta.album;
    }
    // [offset:] is applied inside parse_lrc; do not also add via api_offset_ms.
  }

  if (doc.instrumental) {
    doc.status = LyricsStatus::Instrumental;
    doc.synced_lrc.clear();
    doc.plain.clear();
    // Keep lyricsfile for diagnostics but treat as non-displayable.
  } else {
    doc.status = LyricsStatus::Ready;
  }

  doc.fetched_at_unix =
      std::chrono::duration_cast<std::chrono::seconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count();
}

LyricsSourceOption option_from_item(const json& item) {
  LyricsSourceOption opt;
  opt.external_id = item.value("id", static_cast<std::int64_t>(0));
  opt.title = json_string_or_empty(item, "trackName");
  if (opt.title.empty()) {
    opt.title = json_string_or_empty(item, "name");
  }
  opt.artist = json_string_or_empty(item, "artistName");
  opt.album = json_string_or_empty(item, "albumName");
  opt.duration_sec = item.value("duration", 0);
  opt.instrumental = item.value("instrumental", false);
  opt.has_word_sync = item.value("hasWordSync", false);
  opt.has_synced = !json_string_or_empty(item, "syncedLyrics").empty() ||
                   !json_string_or_empty(item, "lyricsfile").empty();
  opt.has_plain = !json_string_or_empty(item, "plainLyrics").empty();
  opt.has_lyricsfile = !json_string_or_empty(item, "lyricsfile").empty();
  if (!opt.has_word_sync && opt.has_lyricsfile) {
    const auto lf = json_string_or_empty(item, "lyricsfile");
    opt.has_word_sync = lf.find("words:") != std::string::npos;
  }
  return opt;
}

std::string http_get(const std::string& url, guint* status_out,
                     std::string* error_out, GCancellable* cancel) {
  SoupSession* session = soup_session_new();
  if (!session) {
    if (error_out) {
      *error_out = "could not create HTTP session";
    }
    return {};
  }
  soup_session_set_timeout(session, 20);

  SoupMessage* msg = soup_message_new("GET", url.c_str());
  if (!msg) {
    g_object_unref(session);
    if (error_out) {
      *error_out = "could not create request";
    }
    return {};
  }
  auto* headers = soup_message_get_request_headers(msg);
  soup_message_headers_replace(
      headers, "User-Agent",
      "radio-player/0.1.0 (https://github.com/brett-attk/Linux-Navidrome-Player)");

  GError* error = nullptr;
  GBytes* bytes = soup_session_send_and_read(session, msg, cancel, &error);
  const guint status = soup_message_get_status(msg);
  if (status_out) {
    *status_out = status;
  }
  g_object_unref(msg);

  if (error != nullptr) {
    if (error_out) {
      *error_out = error->message ? error->message : "network error";
    }
    g_error_free(error);
    g_object_unref(session);
    return {};
  }

  std::string body;
  if (bytes) {
    gsize size = 0;
    const auto* data =
        static_cast<const char*>(g_bytes_get_data(bytes, &size));
    if (data && size > 0) {
      body.assign(data, size);
    }
    g_bytes_unref(bytes);
  }
  g_object_unref(session);
  return body;
}

struct SearchRanked {
  std::vector<std::pair<double, json>> ranked;  // score desc
  std::string error;
  bool not_found = false;
};

SearchRanked search_ranked(const subsonic::Song& song, GCancellable* cancel) {
  SearchRanked out;
  if (song.title.empty() || song.artist.empty()) {
    out.error = "missing title or artist";
    return out;
  }
  const std::string url = build_search_url(song);
  guint status = 0;
  std::string net_error;
  const std::string body = http_get(url, &status, &net_error, cancel);
  if (!net_error.empty() && body.empty()) {
    out.error = net_error;
    return out;
  }
  if (status < 200 || status >= 300) {
    out.error = "HTTP " + std::to_string(status);
    return out;
  }
  if (body.empty()) {
    out.not_found = true;
    return out;
  }
  try {
    const json arr = json::parse(body);
    if (!arr.is_array() || arr.empty()) {
      out.not_found = true;
      return out;
    }
    for (const auto& item : arr) {
      if (!item.is_object()) {
        continue;
      }
      const double score = score_candidate(item, song);
      if (score < 0) {
        continue;
      }
      out.ranked.push_back({score, item});
    }
    std::sort(out.ranked.begin(), out.ranked.end(),
              [](const auto& a, const auto& b) { return a.first > b.first; });
    if (out.ranked.empty()) {
      out.not_found = true;
    }
  } catch (const std::exception& ex) {
    out.error = ex.what();
  }
  return out;
}

std::vector<LyricsSourceOption> options_from_ranked(
    const std::vector<std::pair<double, json>>& ranked) {
  std::vector<LyricsSourceOption> sources;
  sources.reserve(ranked.size());
  for (const auto& [score, item] : ranked) {
    (void)score;
    LyricsSourceOption opt = option_from_item(item);
    if (opt.external_id > 0) {
      sources.push_back(std::move(opt));
    }
  }
  return sources;
}

}  // namespace

void set_lrclib_base_url(std::string base_url) {
  while (!base_url.empty() && base_url.back() == '/') {
    base_url.pop_back();
  }
  std::lock_guard<std::mutex> lock(base_url_mutex());
  base_url_storage() = base_url.empty() ? kDefaultLrclibBase : base_url;
}

std::string lrclib_base_url() {
  std::lock_guard<std::mutex> lock(base_url_mutex());
  return base_url_storage();
}

std::string LyricsSourceOption::label() const {
  std::ostringstream oss;
  oss << "#" << external_id;
  if (duration_sec > 0) {
    const int m = duration_sec / 60;
    const int s = duration_sec % 60;
    oss << " · " << m << ":" << (s < 10 ? "0" : "") << s;
  }
  if (instrumental) {
    oss << " · instrumental";
  } else if (has_word_sync) {
    oss << " · word sync";
  } else if (has_synced) {
    oss << " · synced";
  } else if (has_plain) {
    oss << " · plain";
  }
  if (!album.empty() && album != ".") {
    oss << " · " << album;
  }
  return oss.str();
}

FetchResult fetch_lrclib(const subsonic::Song& song,
                         const std::vector<std::int64_t>& skip_external_ids,
                         GCancellable* cancel) {
  FetchResult out;
  out.doc.song_id = song.id;
  out.doc.artist = song.artist;
  out.doc.title = song.title;
  out.doc.album = song.album;
  out.doc.source = "lrclib";
  out.doc.skipped_external_ids = skip_external_ids;

  util::log_debug("lyrics", "lrclib search id=" + song.id + " title=\"" +
                                song.title + "\" artist=\"" + song.artist +
                                "\" skips=" +
                                std::to_string(skip_external_ids.size()));
  const SearchRanked ranked = search_ranked(song, cancel);
  if (!ranked.error.empty()) {
    out.error = ranked.error;
    util::log_warn("lyrics", "lrclib search failed id=" + song.id + " msg=\"" +
                                 out.error + "\"");
    return out;
  }
  if (ranked.not_found || ranked.ranked.empty()) {
    out.not_found = true;
    util::log_info("lyrics", "lrclib no results id=" + song.id);
    return out;
  }

  out.sources = options_from_ranked(ranked.ranked);

  auto is_skipped = [&](std::int64_t id) {
    return id > 0 &&
           std::find(skip_external_ids.begin(), skip_external_ids.end(), id) !=
               skip_external_ids.end();
  };

  std::size_t pick = 0;
  bool found_unskipped = false;
  for (std::size_t i = 0; i < ranked.ranked.size(); ++i) {
    const auto id =
        ranked.ranked[i].second.value("id", static_cast<std::int64_t>(0));
    if (!is_skipped(id)) {
      pick = i;
      found_unskipped = true;
      break;
    }
  }
  if (!found_unskipped) {
    util::log_debug("lyrics", "lrclib all candidates skipped id=" + song.id +
                                  "; using top-ranked");
  }
  fill_document_from_item(out.doc, ranked.ranked[pick].second, song);
  out.doc.skipped_external_ids = skip_external_ids;

  if (out.doc.instrumental || out.doc.status == LyricsStatus::Instrumental) {
    out.ok = true;
    util::log_debug("lyrics", "lrclib instrumental id=" + song.id +
                                  " external_id=" +
                                  std::to_string(out.doc.external_id));
    return out;
  }
  if (!out.doc.has_displayable()) {
    out.not_found = true;
    util::log_info("lyrics", "lrclib empty lyrics id=" + song.id);
    return out;
  }
  out.ok = true;
  util::log_debug("lyrics", "lrclib matched id=" + song.id + " external_id=" +
                                std::to_string(out.doc.external_id) +
                                " sources=" +
                                std::to_string(out.sources.size()) +
                                " word_sync=" +
                                (out.doc.has_word_sync ? "true" : "false"));
  return out;
}

FetchResult fetch_lrclib_by_id(const subsonic::Song& song,
                               std::int64_t external_id,
                               GCancellable* cancel) {
  FetchResult out;
  out.doc.song_id = song.id;
  out.doc.artist = song.artist;
  out.doc.title = song.title;
  out.doc.album = song.album;
  out.doc.source = "lrclib";

  if (external_id <= 0) {
    out.error = "invalid external id";
    util::log_warn("lyrics", "lrclib get-by-id invalid id song=" + song.id);
    return out;
  }

  // Prefer the chosen record from search results when present (avoids a
  // second download). Fall back to GET /api/get/{id}.
  const SearchRanked ranked = search_ranked(song, cancel);
  if (!ranked.error.empty()) {
    out.error = ranked.error;
    util::log_warn("lyrics", "lrclib select search failed id=" + song.id +
                                 " msg=\"" + out.error + "\"");
    return out;
  }
  out.sources = options_from_ranked(ranked.ranked);

  for (const auto& [score, item] : ranked.ranked) {
    (void)score;
    if (item.value("id", static_cast<std::int64_t>(0)) == external_id) {
      fill_document_from_item(out.doc, item, song);
      out.ok = out.doc.has_displayable() || out.doc.instrumental ||
               out.doc.status == LyricsStatus::Instrumental;
      if (!out.ok) {
        out.not_found = true;
      }
      util::log_debug("lyrics", "lrclib select from search id=" + song.id +
                                    " external_id=" +
                                    std::to_string(external_id) + " ok=" +
                                    (out.ok ? "true" : "false"));
      return out;
    }
  }

  const std::string url =
      lrclib_base_url() + "/api/get/" + std::to_string(external_id);
  util::log_debug("lyrics", "lrclib get-by-id song=" + song.id +
                                " external_id=" + std::to_string(external_id));
  guint status = 0;
  std::string net_error;
  const std::string body = http_get(url, &status, &net_error, cancel);
  if (!net_error.empty() && body.empty()) {
    out.error = net_error;
    util::log_warn("lyrics", "lrclib get-by-id network id=" + song.id +
                                 " msg=\"" + out.error + "\"");
    return out;
  }
  if (status == 404) {
    out.not_found = true;
    util::log_info("lyrics", "lrclib get-by-id 404 song=" + song.id +
                                 " external_id=" + std::to_string(external_id));
    return out;
  }
  if (status < 200 || status >= 300 || body.empty()) {
    out.error = "HTTP " + std::to_string(status);
    util::log_warn("lyrics", "lrclib get-by-id http id=" + song.id + " msg=\"" +
                                 out.error + "\"");
    return out;
  }
  try {
    const json item = json::parse(body);
    if (!item.is_object()) {
      out.error = "bad get-by-id payload";
      util::log_warn("lyrics", "lrclib get-by-id bad payload song=" + song.id);
      return out;
    }
    fill_document_from_item(out.doc, item, song);
    LyricsSourceOption selected = option_from_item(item);
    bool found = false;
    for (const auto& s : out.sources) {
      if (s.external_id == selected.external_id) {
        found = true;
        break;
      }
    }
    if (!found && selected.external_id > 0) {
      out.sources.insert(out.sources.begin(), std::move(selected));
    }
    out.ok = out.doc.has_displayable() || out.doc.instrumental ||
             out.doc.status == LyricsStatus::Instrumental;
    if (!out.ok) {
      out.not_found = true;
    }
    util::log_debug("lyrics", "lrclib get-by-id ok song=" + song.id +
                                  " external_id=" +
                                  std::to_string(external_id));
    return out;
  } catch (const std::exception& ex) {
    out.error = ex.what();
    util::log_warn("lyrics", "lrclib get-by-id parse id=" + song.id +
                                 " msg=\"" + out.error + "\"");
    return out;
  }
}

FetchResult list_lrclib_sources(const subsonic::Song& song,
                                GCancellable* cancel) {
  FetchResult out;
  out.doc.song_id = song.id;
  const SearchRanked ranked = search_ranked(song, cancel);
  if (!ranked.error.empty()) {
    out.error = ranked.error;
    return out;
  }
  if (ranked.not_found) {
    out.not_found = true;
    return out;
  }
  out.sources = options_from_ranked(ranked.ranked);
  out.ok = !out.sources.empty();
  return out;
}

}  // namespace radio::lyrics


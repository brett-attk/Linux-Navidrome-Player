// LRCLIB fetcher against an in-process server: candidate ranking, skip lists,
// get-by-id fallback, error handling and cancellation.

#include "minitest.hpp"

#include "fake_http_server.hpp"
#include "lyrics/fetcher.hpp"
#include "test_helpers.hpp"

#include <gio/gio.h>

#include <chrono>
#include <string>
#include <thread>

using radio::lyrics::FetchResult;
using radio::lyrics::LyricsSourceOption;
using radio::lyrics::LyricsStatus;
using radio::test::FakeHttpServer;
using radio::test::HttpRequest;
using radio::test::HttpResponse;

namespace {

// Points the fetcher at `server` for one test and restores the default.
struct LrclibAt {
  explicit LrclibAt(const FakeHttpServer& server) {
    radio::lyrics::set_lrclib_base_url(server.base_url() + "/");
  }
  ~LrclibAt() { radio::lyrics::set_lrclib_base_url(""); }
};

radio::subsonic::Song song() {
  auto s = make_song("song-1", "Hello World");
  s.artist = "The Band";
  s.album = "First";
  s.duration = 200;
  return s;
}

HttpResponse json_body(const std::string& body, int status = 200) {
  return HttpResponse{status, "application/json", body};
}

constexpr const char* kWordSyncYaml =
    "version: '1.0'\\nmetadata:\\n  language: en\\nlines:\\n  - text: Hello world\\n"
    "    start_ms: 1200\\n    end_ms: 2800\\n    words:\\n      - text: 'Hello '\\n"
    "        start_ms: 1200\\n        end_ms: 1900\\n      - text: world\\n"
    "        start_ms: 1900\\n        end_ms: 2800\\n"
    "plain: |\\n  Hello world\\n";

// Search results: plain-only (id 1), synced with matching metadata (id 2),
// synced with wrong duration (id 3), empty record (id 4, dropped).
const std::string kSearch = R"([
  {"id":1,"trackName":"Hello World","artistName":"The Band","duration":200,
   "plainLyrics":"hello\nworld"},
  {"id":2,"trackName":"hello world","artistName":"the band","albumName":"First",
   "duration":201,"syncedLyrics":"[00:01.00]Hello\n[00:02.00]World","offset":1.5},
  {"id":3,"trackName":"Hello World","artistName":"The Band","duration":260,
   "syncedLyrics":"[00:01.00]Other"},
  {"id":4,"trackName":"Hello World","artistName":"The Band"}
])";

}  // namespace

TEST(LyricsFetcher, base_url_defaults_and_trims) {
  CHECK_EQ(radio::lyrics::lrclib_base_url(), std::string("https://lrclib.net"));
  radio::lyrics::set_lrclib_base_url("http://example.test//");
  CHECK_EQ(radio::lyrics::lrclib_base_url(), std::string("http://example.test"));
  radio::lyrics::set_lrclib_base_url("");
  CHECK_EQ(radio::lyrics::lrclib_base_url(), std::string("https://lrclib.net"));
}

TEST(LyricsFetcher, picks_best_synced_match_and_sends_query) {
  FakeHttpServer server([](const HttpRequest&) { return json_body(kSearch); });
  LrclibAt at(server);
  const FetchResult r = radio::lyrics::fetch_lrclib(song());
  CHECK_TRUE(r.ok);
  CHECK_EQ(r.doc.external_id, static_cast<std::int64_t>(2));
  CHECK(r.doc.status == LyricsStatus::Ready);
  CHECK_EQ(r.doc.api_offset_ms, 1500);  // seconds -> ms
  CHECK_EQ(r.doc.album, std::string("First"));
  // Every usable candidate is offered as a source; the empty one is not.
  CHECK_EQ(r.sources.size(), static_cast<std::size_t>(3));
  CHECK_EQ(r.sources.at(0).external_id, static_cast<std::int64_t>(2));

  const auto req = server.requests().at(0);
  CHECK_EQ(req.path, std::string("/api/search"));
  CHECK_EQ(req.query.at("track_name"), std::string("Hello World"));
  CHECK_EQ(req.query.at("artist_name"), std::string("The Band"));
  CHECK_EQ(req.query.at("album_name"), std::string("First"));
}

TEST(LyricsFetcher, skip_list_moves_to_next_candidate) {
  FakeHttpServer server([](const HttpRequest&) { return json_body(kSearch); });
  LrclibAt at(server);
  const FetchResult r = radio::lyrics::fetch_lrclib(song(), {2});
  CHECK_TRUE(r.ok);
  CHECK(r.doc.external_id != 2);
  CHECK_EQ(r.doc.skipped_external_ids.size(), static_cast<std::size_t>(1));
  // All skipped: fall back to the top-ranked record.
  const FetchResult all = radio::lyrics::fetch_lrclib(song(), {1, 2, 3});
  CHECK_TRUE(all.ok);
  CHECK_EQ(all.doc.external_id, static_cast<std::int64_t>(2));
}

TEST(LyricsFetcher, word_sync_lyricsfile_wins_and_sets_language) {
  const std::string body = std::string(R"([
    {"id":7,"trackName":"Hello World","artistName":"The Band","duration":200,
     "syncedLyrics":"[00:01.00]Hello"},
    {"id":8,"trackName":"Hello World","artistName":"The Band","duration":200,
     "offset":250,"lyricsfile":")") + kWordSyncYaml + R"("}])";
  FakeHttpServer server([body](const HttpRequest&) { return json_body(body); });
  LrclibAt at(server);
  const FetchResult r = radio::lyrics::fetch_lrclib(song());
  CHECK_TRUE(r.ok);
  CHECK_EQ(r.doc.external_id, static_cast<std::int64_t>(8));
  CHECK_TRUE(r.doc.has_word_sync);
  CHECK_EQ(r.doc.language, std::string("en"));
  CHECK_EQ(r.doc.api_offset_ms, 250);  // beyond +-120 means milliseconds
  CHECK_FALSE(r.doc.plain.empty());    // taken from the lyricsfile
  bool word_sync_label = false;
  for (const auto& s : r.sources) {
    if (s.external_id == 8) {
      word_sync_label = s.label().find("word sync") != std::string::npos;
    }
  }
  CHECK_TRUE(word_sync_label);
}

TEST(LyricsFetcher, instrumental_and_not_found) {
  {
    FakeHttpServer server([](const HttpRequest&) {
      return json_body(R"([{"id":5,"trackName":"Hello World","instrumental":true,
                            "plainLyrics":"ignored"}])");
    });
    LrclibAt at(server);
    const FetchResult r = radio::lyrics::fetch_lrclib(song());
    CHECK_TRUE(r.ok);
    CHECK(r.doc.status == LyricsStatus::Instrumental);
    CHECK_TRUE(r.doc.plain.empty());
  }
  for (const char* body : {"[]", "{}", R"([{"id":9}])", "[1,2]"}) {
    FakeHttpServer server([body](const HttpRequest&) { return json_body(body); });
    LrclibAt at(server);
    const FetchResult r = radio::lyrics::fetch_lrclib(song());
    CHECK_FALSE(r.ok);
    CHECK_TRUE(r.not_found);
  }
}

TEST(LyricsFetcher, http_and_parse_errors) {
  {
    FakeHttpServer server([](const HttpRequest&) { return json_body("oops", 500); });
    LrclibAt at(server);
    const FetchResult r = radio::lyrics::fetch_lrclib(song());
    CHECK_FALSE(r.ok);
    CHECK_EQ(r.error, std::string("HTTP 500"));
    CHECK_FALSE(radio::lyrics::list_lrclib_sources(song()).error.empty());
    CHECK_FALSE(radio::lyrics::fetch_lrclib_by_id(song(), 3).error.empty());
  }
  {
    FakeHttpServer server([](const HttpRequest&) { return json_body("[not json"); });
    LrclibAt at(server);
    CHECK_FALSE(radio::lyrics::fetch_lrclib(song()).error.empty());
  }
  {
    // Missing title/artist: refused without a request.
    FakeHttpServer server([](const HttpRequest&) { return json_body(kSearch); });
    LrclibAt at(server);
    auto blank = song();
    blank.artist.clear();
    CHECK_FALSE(radio::lyrics::fetch_lrclib(blank).error.empty());
    CHECK_EQ(server.request_count(), static_cast<std::size_t>(0));
  }
}

TEST(LyricsFetcher, by_id_uses_search_hit_then_get_endpoint) {
  FakeHttpServer server([](const HttpRequest& req) {
    if (req.path == "/api/search") {
      return json_body(kSearch);
    }
    if (req.path == "/api/get/42") {
      return json_body(R"({"id":42,"trackName":"Hello World","artistName":"The Band",
                          "syncedLyrics":"[00:03.00]Forty two"})");
    }
    if (req.path == "/api/get/43") {
      return json_body("gone", 404);
    }
    if (req.path == "/api/get/44") {
      return json_body("err", 503);
    }
    if (req.path == "/api/get/45") {
      return json_body("[1]");
    }
    if (req.path == "/api/get/46") {
      return json_body("{bad");
    }
    return json_body("[]");
  });
  LrclibAt at(server);

  const FetchResult from_search = radio::lyrics::fetch_lrclib_by_id(song(), 3);
  CHECK_TRUE(from_search.ok);
  CHECK_EQ(from_search.doc.external_id, static_cast<std::int64_t>(3));
  CHECK_EQ(server.count("/api/get/"), static_cast<std::size_t>(0));

  const FetchResult fetched = radio::lyrics::fetch_lrclib_by_id(song(), 42);
  CHECK_TRUE(fetched.ok);
  CHECK_EQ(fetched.doc.external_id, static_cast<std::int64_t>(42));
  CHECK_EQ(fetched.sources.at(0).external_id, static_cast<std::int64_t>(42));

  CHECK_TRUE(radio::lyrics::fetch_lrclib_by_id(song(), 43).not_found);
  CHECK_EQ(radio::lyrics::fetch_lrclib_by_id(song(), 44).error, std::string("HTTP 503"));
  CHECK_FALSE(radio::lyrics::fetch_lrclib_by_id(song(), 45).error.empty());
  CHECK_FALSE(radio::lyrics::fetch_lrclib_by_id(song(), 46).error.empty());
  CHECK_FALSE(radio::lyrics::fetch_lrclib_by_id(song(), 0).error.empty());
}

TEST(LyricsFetcher, list_sources_only) {
  FakeHttpServer server([](const HttpRequest& req) {
    return json_body(req.query.at("track_name") == "Nothing" ? "[]" : kSearch);
  });
  LrclibAt at(server);
  const FetchResult listed = radio::lyrics::list_lrclib_sources(song());
  CHECK_TRUE(listed.ok);
  CHECK_EQ(listed.sources.size(), static_cast<std::size_t>(3));
  auto none = song();
  none.title = "Nothing";
  CHECK_TRUE(radio::lyrics::list_lrclib_sources(none).not_found);
}

TEST(LyricsFetcher, source_labels) {
  LyricsSourceOption o;
  o.external_id = 12;
  o.duration_sec = 185;
  o.has_synced = true;
  o.album = "Live";
  CHECK_EQ(o.label(), std::string("#12 · 3:05 · synced · Live"));
  o.instrumental = true;
  o.album = ".";
  CHECK_EQ(o.label(), std::string("#12 · 3:05 · instrumental"));
  LyricsSourceOption plain;
  plain.external_id = 3;
  plain.duration_sec = 61;
  plain.has_plain = true;
  CHECK_EQ(plain.label(), std::string("#3 · 1:01 · plain"));
}

TEST(LyricsFetcher, cancel_aborts_blocking_request) {
  FakeHttpServer server([](const HttpRequest&) {
    HttpResponse r;
    r.hang = true;
    return r;
  });
  LrclibAt at(server);
  GCancellable* cancel = g_cancellable_new();
  std::thread canceller([cancel] {
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    g_cancellable_cancel(cancel);
  });
  const auto started = std::chrono::steady_clock::now();
  const FetchResult r = radio::lyrics::fetch_lrclib(song(), {}, cancel);
  const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now() - started)
                          .count();
  canceller.join();
  g_object_unref(cancel);
  CHECK_FALSE(r.ok);
  CHECK_FALSE(r.error.empty());
  CHECK(waited < 5000);
}

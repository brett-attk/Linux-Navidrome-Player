// LyricsService: cache-first resolution, background LRCLIB fetch, results
// delivered on the main loop, stale-result dropping and shutdown.

#include "minitest.hpp"

#include "fake_http_server.hpp"
#include "lyrics/service.hpp"
#include "lyrics/store.hpp"
#include "test_helpers.hpp"

#include <chrono>
#include <filesystem>
#include <string>
#include <vector>

using radio::lyrics::LyricsDocument;
using radio::lyrics::LyricsService;
using radio::lyrics::LyricsSourceOption;
using radio::lyrics::LyricsStatus;
using radio::lyrics::LyricsStore;
using radio::test::FakeHttpServer;
using radio::test::HttpRequest;
using radio::test::HttpResponse;
using radio::test::pump_until;

namespace {

const std::string kSearch = R"([
  {"id":11,"trackName":"Song","artistName":"Band","duration":180,
   "syncedLyrics":"[00:01.00]Line one\n[00:02.00]Line two"},
  {"id":12,"trackName":"Song","artistName":"Band","duration":180,
   "plainLyrics":"plain words"}
])";

// Temporary lyrics store + LRCLIB pointed at `server` for one test.
struct Env {
  explicit Env(const FakeHttpServer& server)
      : dir(make_temp_dir("radio-lyrics-service")) {
    LyricsStore::set_directory_override_for_test(dir.string());
    radio::lyrics::set_lrclib_base_url(server.base_url());
  }
  ~Env() {
    radio::lyrics::set_lrclib_base_url("");
    LyricsStore::clear_directory_override_for_test();
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  }
  std::filesystem::path dir;
};

radio::subsonic::Song song(const std::string& id = "s1") {
  auto s = make_song(id, "Song");
  s.artist = "Band";
  s.duration = 180;
  return s;
}

struct Results {
  std::vector<LyricsDocument> docs;
  std::vector<std::vector<LyricsSourceOption>> sources;
  LyricsService::ReadyCb callback() {
    return [this](const LyricsDocument& doc,
                  const std::vector<LyricsSourceOption>& src) {
      docs.push_back(doc);
      sources.push_back(src);
    };
  }
};

FakeHttpServer::Handler search_returns(std::string body, int status = 200) {
  return [body = std::move(body), status](const HttpRequest&) {
    return HttpResponse{status, "application/json", body};
  };
}

}  // namespace

TEST(LyricsService, cache_miss_fetches_saves_and_delivers) {
  FakeHttpServer server(search_returns(kSearch));
  Env env(server);
  Results got;
  LyricsService service;
  service.set_ready_callback(got.callback());
  service.request(song());
  CHECK_TRUE(pump_until([&] { return !got.docs.empty(); }));
  CHECK_EQ(got.docs.at(0).external_id, static_cast<std::int64_t>(11));
  CHECK_EQ(got.sources.at(0).size(), static_cast<std::size_t>(2));
  const auto saved = LyricsStore::load("s1");
  CHECK_TRUE(saved.has_value());
  CHECK_TRUE(saved && saved->has_displayable());
}

TEST(LyricsService, cache_hit_lists_sources_without_refetching_lyrics) {
  FakeHttpServer server(search_returns(kSearch));
  Env env(server);
  LyricsDocument cached;
  cached.song_id = "s1";
  cached.title = "Song";
  cached.artist = "Band";
  cached.synced_lrc = "[00:05.00]Cached";
  cached.external_id = 12;
  CHECK_TRUE(LyricsStore::save(cached));

  Results got;
  LyricsService service;
  service.set_ready_callback(got.callback());
  service.request(song());
  CHECK_TRUE(pump_until([&] { return !got.docs.empty(); }));
  CHECK_EQ(got.docs.at(0).synced_lrc, std::string("[00:05.00]Cached"));
  CHECK_EQ(got.docs.at(0).external_id, static_cast<std::int64_t>(12));
  CHECK_EQ(got.sources.at(0).size(), static_cast<std::size_t>(2));
}

TEST(LyricsService, not_found_is_cached_as_terminal) {
  FakeHttpServer server(search_returns("[]"));
  Env env(server);
  Results got;
  LyricsService service;
  service.set_ready_callback(got.callback());
  service.request(song());
  CHECK_TRUE(pump_until([&] { return got.docs.size() == 1; }));
  CHECK(got.docs.at(0).status == LyricsStatus::NotFound);
  const auto saved = LyricsStore::load("s1");
  CHECK_TRUE(saved && saved->status == LyricsStatus::NotFound);

  // Asking again uses the cache (one sources-only search, no new lyrics).
  service.request(song());
  CHECK_TRUE(pump_until([&] { return got.docs.size() == 2; }));
  CHECK(got.docs.at(1).status == LyricsStatus::NotFound);
}

TEST(LyricsService, fetch_error_reports_error_source) {
  FakeHttpServer server(search_returns("down", 500));
  Env env(server);
  Results got;
  LyricsService service;
  service.set_ready_callback(got.callback());
  service.request(song());
  CHECK_TRUE(pump_until([&] { return !got.docs.empty(); }));
  CHECK_EQ(got.docs.at(0).source, std::string("error"));
  CHECK_FALSE(LyricsStore::load("s1").has_value());
}

TEST(LyricsService, select_source_switches_record) {
  FakeHttpServer server(search_returns(kSearch));
  Env env(server);
  Results got;
  LyricsService service;
  service.set_ready_callback(got.callback());
  service.request(song());
  CHECK_TRUE(pump_until([&] { return got.docs.size() == 1; }));
  service.select_source(song(), 12);
  CHECK_TRUE(pump_until([&] { return got.docs.size() == 2; }));
  CHECK_EQ(got.docs.at(1).external_id, static_cast<std::int64_t>(12));
  CHECK_EQ(got.docs.at(1).plain, std::string("plain words"));
  // Invalid requests are ignored.
  service.select_source(song(), 0);
  service.select_source(radio::subsonic::Song{}, 12);
  service.request(radio::subsonic::Song{});
  pump_until([] { return false; }, 200);
  CHECK_EQ(got.docs.size(), static_cast<std::size_t>(2));
}

TEST(LyricsService, failed_select_keeps_current_lyrics) {
  FakeHttpServer server([](const HttpRequest& req) {
    if (req.path == "/api/search") {
      return HttpResponse{200, "application/json", kSearch};
    }
    return HttpResponse{404, "text/plain", "gone"};  // /api/get/99
  });
  Env env(server);
  Results got;
  LyricsService service;
  service.set_ready_callback(got.callback());
  service.request(song());
  CHECK_TRUE(pump_until([&] { return got.docs.size() == 1; }));
  service.select_source(song(), 99);
  CHECK_TRUE(pump_until([&] { return got.docs.size() == 2; }));
  CHECK_EQ(got.docs.at(1).external_id, static_cast<std::int64_t>(11));
  CHECK_EQ(got.docs.at(1).source, std::string("no_alternate"));
}

TEST(LyricsService, rejected_cache_refetches_skipping_rejected_ids) {
  FakeHttpServer server(search_returns(kSearch));
  Env env(server);
  LyricsDocument prev;
  prev.song_id = "s1";
  prev.synced_lrc = "[00:01.00]Wrong song";
  prev.external_id = 11;
  CHECK_TRUE(LyricsStore::save(prev));
  CHECK_TRUE(LyricsStore::mark_rejected("s1", "Band", "Song"));

  Results got;
  LyricsService service;
  service.set_ready_callback(got.callback());
  service.request(song());
  CHECK_TRUE(pump_until([&] { return !got.docs.empty(); }));
  CHECK(got.docs.at(0).external_id != 11);
}

TEST(LyricsService, cancel_and_newer_requests_drop_stale_results) {
  FakeHttpServer server(search_returns(kSearch));
  Env env(server);
  Results got;
  LyricsService service;
  service.set_ready_callback(got.callback());
  service.request(song("old"));
  service.cancel();
  pump_until([] { return false; }, 400);
  CHECK_TRUE(got.docs.empty());

  service.request(song("first"));
  service.request(song("second"));
  CHECK_TRUE(pump_until([&] { return !got.docs.empty(); }));
  pump_until([] { return false; }, 300);
  CHECK_EQ(got.docs.size(), static_cast<std::size_t>(1));
  CHECK_EQ(got.docs.at(0).song_id, std::string("second"));
}

TEST(LyricsService, destructor_does_not_wait_for_slow_server) {
  FakeHttpServer server([](const HttpRequest&) {
    HttpResponse r;
    r.hang = true;
    return r;
  });
  Env env(server);
  bool called = false;
  auto started = std::chrono::steady_clock::now();
  {
    LyricsService service;
    service.set_ready_callback(
        [&](const LyricsDocument&, const std::vector<LyricsSourceOption>&) {
          called = true;
        });
    service.request(song());
    pump_until([&] { return server.request_count() == 1; }, 2000);
    started = std::chrono::steady_clock::now();
  }
  const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now() - started)
                          .count();
  pump_until([] { return false; }, 200);
  CHECK(waited < 3000);
  CHECK_FALSE(called);
}

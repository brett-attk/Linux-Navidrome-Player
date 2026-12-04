#pragma once

// In-process fake Navidrome + LRCLIB shared by the UI tests (main window and
// DJ window). Every route answers from small fixtures: two artists, three
// albums (al1..al3) of three songs each (<album>-s1..s3), and a search3
// result covering all three sections.

#include "config.hpp"
#include "fake_http_server.hpp"
#include "minitest.hpp"

#include <adwaita.h>
#include <gdk-pixbuf/gdk-pixbuf.h>

#include <cmath>
#include <cstdint>
#include <functional>
#include <string>

namespace radio::test::ui::fake {

using radio::test::FakeHttpServer;
using radio::test::HttpRequest;
using radio::test::HttpResponse;
using radio::test::pump_until;
using radio::test::subsonic_ok;

// Long enough to act on a track before the album (and its session) ends.
inline constexpr double kTrackSeconds = 6.0;

inline void put_le(std::string& out, std::uint32_t v, int bytes) {
  for (int i = 0; i < bytes; ++i) {
    out.push_back(static_cast<char>((v >> (8 * i)) & 0xff));
  }
}

inline std::string wav(double seconds) {
  constexpr std::uint32_t kRate = 22050;
  const auto n = static_cast<std::uint32_t>(seconds * kRate);
  std::string w = "RIFF";
  put_le(w, 36 + n * 2, 4);
  w += "WAVEfmt ";
  put_le(w, 16, 4);
  put_le(w, 1, 2);
  put_le(w, 1, 2);
  put_le(w, kRate, 4);
  put_le(w, kRate * 2, 4);
  put_le(w, 2, 2);
  put_le(w, 16, 2);
  w += "data";
  put_le(w, n * 2, 4);
  for (std::uint32_t i = 0; i < n; ++i) {
    const double s = std::sin(2.0 * M_PI * 90.0 * i / kRate) * 0.7;
    put_le(w, static_cast<std::uint32_t>(static_cast<std::int16_t>(s * 32767)) & 0xffff, 2);
  }
  return w;
}

inline std::string png() {
  GdkPixbuf* pb = gdk_pixbuf_new(GDK_COLORSPACE_RGB, FALSE, 8, 64, 64);
  gdk_pixbuf_fill(pb, 0x3366ccff);
  gchar* buf = nullptr;
  gsize len = 0;
  gdk_pixbuf_save_to_buffer(pb, &buf, &len, "png", nullptr, nullptr);
  std::string out(buf, len);
  g_free(buf);
  g_object_unref(pb);
  return out;
}

inline std::string song_json(const std::string& album, int n) {
  const std::string id = album + "-s" + std::to_string(n);
  return R"({"id":")" + id + R"(","title":"Track )" + std::to_string(n) +
         R"(","album":"Album )" + album + R"(","albumId":")" + album +
         R"(","artist":"Band A","artistId":"ar1","coverArt":"c-)" + album +
         R"(","duration":)" + std::to_string(static_cast<int>(kTrackSeconds)) + R"(,"track":)" + std::to_string(n) + "}";
}

inline std::string album_json(const std::string& id) {
  return R"({"id":")" + id + R"(","name":"Album )" + id +
         R"(","artist":"Band A","artistId":"ar1","coverArt":"c-)" + id +
         R"(","songCount":3,"year":2020})";
}

// Navidrome + LRCLIB in one server.
inline FakeHttpServer::Handler navidrome() {
  const std::string audio = wav(kTrackSeconds);
  const std::string cover = png();
  return [audio, cover](const HttpRequest& req) -> HttpResponse {
    const std::string ep = req.path.substr(req.path.rfind('/') + 1);
    auto ok = [](const std::string& inner) {
      return HttpResponse{200, "application/json", subsonic_ok(inner)};
    };
    auto id = [&] { return req.query.count("id") ? req.query.at("id") : ""; };
    if (req.path == "/api/search") {
      return HttpResponse{200, "application/json", R"([{"id":5,"trackName":")" +
                          req.query.at("track_name") + R"(","artistName":"Band A","duration":2,
          "syncedLyrics":"[00:00.20]First line\n[00:01.00]Second line\n[00:01.60]Third line"}])"};
    }
    if (ep == "stream") {
      return HttpResponse{200, "audio/x-wav", audio};
    }
    if (ep == "getCoverArt") {
      return HttpResponse{200, "image/png", cover};
    }
    if (ep == "getArtists") {
      return ok(R"("artists":{"index":[{"name":"B","artist":[
          {"id":"ar1","name":"Band A","albumCount":2,"coverArt":"c-al1"},
          {"id":"ar2","name":"Band B","albumCount":1}]}]})");
    }
    if (ep == "getArtist") {
      return ok(R"("artist":{"id":")" + id() + R"(","name":"Band A","album":[)" +
                album_json("al1") + "," + album_json("al2") + "]}");
    }
    if (ep == "getAlbumList2") {
      return ok(R"("albumList2":{"album":[)" + album_json("al1") + "," +
                album_json("al2") + "," + album_json("al3") + "]}");
    }
    if (ep == "getAlbum") {
      return ok(R"("album":{"id":")" + id() + R"(","name":"Album","song":[)" +
                song_json(id(), 1) + "," + song_json(id(), 2) + "," +
                song_json(id(), 3) + "]}");
    }
    if (ep == "getStarred2") {
      return ok(R"("starred2":{"song":[)" + song_json("al3", 1) + "]}");
    }
    if (ep == "getRandomSongs") {
      return ok(R"("randomSongs":{"song":[)" + song_json("al2", 2) + "]}");
    }
    if (ep == "search3") {
      // Matches every fixture album/song so DJ search has all three sections.
      return ok(R"("searchResult3":{"artist":[{"id":"ar1","name":"Band A","albumCount":2}],"album":[)" +
                album_json("al1") + "," + album_json("al2") + R"(],"song":[)" +
                song_json("al1", 1) + "," + song_json("al2", 2) + "," +
                song_json("al3", 3) + "]}");
    }
    return ok("");  // ping, scrobble, star, unstar, setRating
  };
}

inline AdwApplication* test_app() {
  static AdwApplication* app = [] {
    auto* a = adw_application_new("dev.radio.UiTests", G_APPLICATION_NON_UNIQUE);
    g_application_register(G_APPLICATION(a), nullptr, nullptr);
    return a;
  }();
  return app;
}

inline void save_config(const std::string& url, bool minimal = false) {
  radio::AppConfig cfg;
  cfg.server_url = url;
  cfg.username = url.empty() ? "" : "alice";
  cfg.password = url.empty() ? "" : "pw";
  cfg.minimal_player = minimal;
  CHECK_TRUE(radio::ConfigStore::save(cfg));
}

inline bool wait(const std::function<bool()>& done, int ms = 15000) {
  return pump_until(done, ms);
}

}  // namespace radio::test::ui::fake

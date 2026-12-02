#include "minitest.hpp"

#include "subsonic/library_poller.hpp"

#include "fake_http_server.hpp"

#include <gio/gio.h>

#include <chrono>
#include <string>
#include <thread>

TEST(LibraryPoller, build_token_api_url_shape) {
  const auto url = radio::subsonic::build_token_api_url(
      "http://host:4533/", "brett", "secret", "getArtists");
  CHECK(url.find("http://host:4533/rest/getArtists?") == 0u);
  CHECK(url.find("u=brett") != std::string::npos);
  CHECK(url.find("&t=") != std::string::npos);
  CHECK(url.find("&s=") != std::string::npos);
  CHECK(url.find("c=radio-player-sync") != std::string::npos);
  CHECK(url.find("f=json") != std::string::npos);
}

TEST(LibraryPoller, build_token_api_url_rejects_incomplete) {
  CHECK_TRUE(radio::subsonic::build_token_api_url("", "u", "p", "getArtists")
                 .empty());
  CHECK_TRUE(radio::subsonic::build_token_api_url("http://h", "", "p",
                                                  "getArtists")
                 .empty());
}

TEST(LibraryPoller, parse_artists_response) {
  const char* body = R"({
    "subsonic-response": {
      "status": "ok",
      "version": "1.16.1",
      "artists": {
        "index": [
          {"name": "A", "artist": [
            {"id": "1", "name": "Alpha", "albumCount": 2},
            {"id": "2", "name": "Amber", "albumCount": 1}
          ]},
          {"name": "B", "artist": {"id": "3", "name": "Beta", "albumCount": 4}}
        ]
      }
    }
  })";
  std::vector<radio::subsonic::Artist> artists;
  std::string error;
  CHECK_TRUE(radio::subsonic::parse_artists_response(body, artists, error));
  CHECK_TRUE(error.empty());
  CHECK_EQ(artists.size(), 3u);
  CHECK_EQ(artists[0].name, std::string("Alpha"));
  CHECK_EQ(artists[2].id, std::string("3"));
}

TEST(LibraryPoller, parse_album_list_response) {
  const char* body = R"({
    "subsonic-response": {
      "status": "ok",
      "version": "1.16.1",
      "albumList2": {
        "album": [
          {"id": "a1", "name": "One", "artist": "A"},
          {"id": "a2", "name": "Two", "artist": "B"}
        ]
      }
    }
  })";
  std::vector<radio::subsonic::Album> albums;
  std::string error;
  CHECK_TRUE(radio::subsonic::parse_album_list_response(body, albums, error));
  CHECK_EQ(albums.size(), 2u);
  CHECK_EQ(albums[1].name, std::string("Two"));
}

TEST(LibraryPoller, parse_api_error) {
  const char* body = R"({
    "subsonic-response": {
      "status": "failed",
      "error": {"code": 40, "message": "Wrong username or password"}
    }
  })";
  std::vector<radio::subsonic::Artist> artists;
  std::string error;
  CHECK_FALSE(radio::subsonic::parse_artists_response(body, artists, error));
  CHECK(error.find("Wrong username") != std::string::npos);
  CHECK_TRUE(artists.empty());
}

TEST(LibraryPoller, parse_starred_and_random) {
  const char* starred = R"({
    "subsonic-response": {
      "status": "ok",
      "starred2": {
        "artist": {"id": "a1", "name": "Fav Artist"},
        "album": [{"id": "al1", "name": "Fav Album", "artist": "X"}],
        "song": [{"id": "s1", "title": "Fav Song"}]
      }
    }
  })";
  radio::subsonic::Starred out;
  std::string error;
  CHECK_TRUE(radio::subsonic::parse_starred_response(starred, out, error));
  CHECK_EQ(out.artists.size(), 1u);
  CHECK_EQ(out.albums.size(), 1u);
  CHECK_EQ(out.songs.size(), 1u);
  CHECK_EQ(out.songs[0].title, std::string("Fav Song"));

  const char* random = R"({
    "subsonic-response": {
      "status": "ok",
      "randomSongs": {
        "song": [
          {"id": "r1", "title": "One"},
          {"id": "r2", "title": "Two"}
        ]
      }
    }
  })";
  std::vector<radio::subsonic::Song> songs;
  CHECK_TRUE(
      radio::subsonic::parse_random_songs_response(random, songs, error));
  CHECK_EQ(songs.size(), 2u);
  CHECK_EQ(songs[1].id, std::string("r2"));
}

TEST(LibraryPoller, equivalence_helpers) {
  radio::subsonic::Artist a;
  a.id = "1";
  a.name = "A";
  a.album_count = 2;
  radio::subsonic::Artist b = a;
  CHECK_TRUE(radio::subsonic::library_artists_equivalent({a}, {b}));
  b.album_count = 3;
  CHECK_FALSE(radio::subsonic::library_artists_equivalent({a}, {b}));

  radio::subsonic::Album al;
  al.id = "x";
  al.name = "N";
  al.artist = "A";
  radio::subsonic::Album bl = al;
  CHECK_TRUE(radio::subsonic::library_albums_equivalent({al}, {bl}));
  bl.name = "Other";
  CHECK_FALSE(radio::subsonic::library_albums_equivalent({al}, {bl}));
}

// A server that accepts the TCP connection but never answers: the sync blocks
// inside a request (25 s timeout each). stop() must cancel it, not wait it out
// — the UI thread calls stop() while closing the window.
TEST(LibraryPoller, stop_cancels_in_flight_sync) {
  GError* error = nullptr;
  GSocket* listener = g_socket_new(G_SOCKET_FAMILY_IPV4, G_SOCKET_TYPE_STREAM,
                                   G_SOCKET_PROTOCOL_TCP, &error);
  CHECK_TRUE(listener != nullptr);
  if (listener == nullptr) {
    g_clear_error(&error);
    return;
  }
  GInetAddress* loopback = g_inet_address_new_loopback(G_SOCKET_FAMILY_IPV4);
  GSocketAddress* any_port = g_inet_socket_address_new(loopback, 0);
  const bool bound = g_socket_bind(listener, any_port, TRUE, &error) &&
                     g_socket_listen(listener, &error);
  g_object_unref(any_port);
  g_object_unref(loopback);
  CHECK_TRUE(bound);
  if (!bound) {
    g_clear_error(&error);
    g_object_unref(listener);
    return;
  }
  GSocketAddress* local = g_socket_get_local_address(listener, &error);
  const guint16 port =
      g_inet_socket_address_get_port(G_INET_SOCKET_ADDRESS(local));
  g_object_unref(local);

  {
    radio::subsonic::LibraryPoller poller;
    poller.set_credentials("http://127.0.0.1:" + std::to_string(port), "user",
                           "secret");
    poller.set_update_callback([](radio::subsonic::LibrarySnapshot) {});
    poller.start();
    poller.request_sync();
    // Let the worker connect and block waiting for a response.
    std::this_thread::sleep_for(std::chrono::milliseconds(400));

    const auto started = std::chrono::steady_clock::now();
    poller.stop();
    const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - started)
                            .count();
    CHECK(waited < 3000);
  }
  g_object_unref(listener);
}

namespace {

using radio::test::FakeHttpServer;
using radio::test::HttpRequest;
using radio::test::HttpResponse;
using radio::test::pump_until;
using radio::test::subsonic_error;
using radio::test::subsonic_ok;

// A Navidrome that answers every endpoint the poller uses. `fail` names one
// endpoint to answer with a Subsonic error instead.
FakeHttpServer::Handler library_server(std::string fail = "") {
  return [fail](const HttpRequest& req) {
    const std::string endpoint = req.path.substr(req.path.rfind('/') + 1);
    std::string tag = endpoint;
    if (endpoint == "getAlbumList2") {
      tag += ":" + req.query.at("type");
    }
    if (!fail.empty() && tag == fail) {
      return HttpResponse{200, "application/json", subsonic_error(0, "boom " + fail)};
    }
    if (endpoint == "getArtists") {
      return HttpResponse{200, "application/json", subsonic_ok(
          R"("artists":{"index":[{"name":"A","artist":[{"id":"a1","name":"ABBA"}]}]})")};
    }
    if (endpoint == "getAlbumList2") {
      return HttpResponse{200, "application/json", subsonic_ok(
          R"("albumList2":{"album":[{"id":"al-)" + req.query.at("type") + R"(","name":"X"}]})")};
    }
    if (endpoint == "getStarred2") {
      std::string songs;
      for (int i = 0; i < 25; ++i) {
        songs += std::string(i ? "," : "") + R"({"id":"s)" + std::to_string(i) + R"("})";
      }
      return HttpResponse{200, "application/json",
                          subsonic_ok(R"("starred2":{"song":[)" + songs + "]}")};
    }
    if (endpoint == "getRandomSongs") {
      return HttpResponse{200, "application/json",
                          subsonic_ok(R"("randomSongs":{"song":[{"id":"r1"}]})")};
    }
    return HttpResponse{404, "text/plain", "no"};
  };
}

// Runs one requested sync and returns the snapshot the UI callback got.
radio::subsonic::LibrarySnapshot sync_once(FakeHttpServer& server) {
  radio::subsonic::LibraryPoller poller;
  poller.set_credentials(server.base_url() + "/", "alice", "pw");
  bool got = false;
  radio::subsonic::LibrarySnapshot result;
  poller.set_update_callback([&](radio::subsonic::LibrarySnapshot snap) {
    result = std::move(snap);
    got = true;
  });
  poller.start();
  poller.start();  // second start is a no-op
  poller.request_sync();
  pump_until([&] { return got; }, 10000);
  poller.stop();
  CHECK_TRUE(got);
  return result;
}

}  // namespace

TEST(LibraryPoller, sync_delivers_full_snapshot_on_main_loop) {
  FakeHttpServer server(library_server());
  const auto snap = sync_once(server);
  CHECK_TRUE(snap.ok);
  CHECK_EQ(snap.artists.size(), static_cast<std::size_t>(1));
  CHECK_EQ(snap.home_recent.at(0).id, std::string("al-recent"));
  CHECK_EQ(snap.home_frequent.at(0).id, std::string("al-frequent"));
  CHECK_EQ(snap.home_newest.at(0).id, std::string("al-newest"));
  CHECK_EQ(snap.home_highest.at(0).id, std::string("al-highest"));
  // Home shows at most 20 starred songs.
  CHECK_EQ(snap.home_starred.songs.size(), static_cast<std::size_t>(20));
  CHECK_EQ(snap.home_random_songs.size(), static_cast<std::size_t>(1));
}

TEST(LibraryPoller, sync_failure_at_each_stage_reports_error) {
  for (const char* stage : {"getArtists", "getAlbumList2:frequent",
                            "getStarred2", "getRandomSongs"}) {
    FakeHttpServer server(library_server(stage));
    const auto snap = sync_once(server);
    CHECK_FALSE(snap.ok);
    CHECK(snap.error.find(std::string("boom ") + stage) != std::string::npos);
  }
}

TEST(LibraryPoller, no_sync_without_credentials_or_callback) {
  FakeHttpServer server(library_server());
  radio::subsonic::LibraryPoller poller;
  poller.set_interval(std::chrono::seconds(1));  // clamped up to 30 s
  poller.start();
  poller.request_sync();  // no credentials
  pump_until([] { return false; }, 150);
  poller.set_credentials(server.base_url(), "alice", "pw");
  poller.request_sync();  // no callback
  pump_until([] { return false; }, 150);
  poller.set_update_callback([](radio::subsonic::LibrarySnapshot) {});
  poller.clear_credentials();
  poller.request_sync();
  pump_until([] { return false; }, 150);
  poller.stop();
  poller.stop();  // idempotent
  CHECK_EQ(server.request_count(), static_cast<std::size_t>(0));
}

TEST(LibraryPoller, ok_without_payload_parses_as_empty) {
  const std::string body = R"({"subsonic-response":{"status":"ok","version":"1.16.1"}})";
  std::string error;
  std::vector<radio::subsonic::Artist> artists;
  CHECK_TRUE(radio::subsonic::parse_artists_response(body, artists, error));
  CHECK_TRUE(artists.empty());
  std::vector<radio::subsonic::Album> albums;
  CHECK_TRUE(radio::subsonic::parse_album_list_response(body, albums, error));
  CHECK_TRUE(albums.empty());
  radio::subsonic::Starred starred;
  CHECK_TRUE(radio::subsonic::parse_starred_response(body, starred, error));
  CHECK_TRUE(starred.songs.empty());
  std::vector<radio::subsonic::Song> songs;
  CHECK_TRUE(radio::subsonic::parse_random_songs_response(body, songs, error));
  CHECK_TRUE(songs.empty());
  // Wrong shapes too.
  const std::string odd =
      R"({"subsonic-response":{"status":"ok","artists":[1],"albumList2":"x","starred2":3,"randomSongs":null}})";
  CHECK_TRUE(radio::subsonic::parse_artists_response(odd, artists, error));
  CHECK_TRUE(radio::subsonic::parse_album_list_response(odd, albums, error));
  CHECK_TRUE(radio::subsonic::parse_starred_response(odd, starred, error));
  CHECK_TRUE(radio::subsonic::parse_random_songs_response(odd, songs, error));
}

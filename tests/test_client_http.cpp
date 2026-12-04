// Subsonic client against an in-process HTTP server: every endpoint's happy
// path, server-side API errors, transport failures and teardown.

#include "minitest.hpp"

#include "fake_http_server.hpp"
#include "subsonic/client.hpp"

#include <glib.h>

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

using radio::subsonic::Album;
using radio::subsonic::Artist;
using radio::subsonic::Client;
using radio::subsonic::ClientError;
using radio::subsonic::Song;
using radio::subsonic::Starred;
using radio::test::FakeHttpServer;
using radio::test::HttpRequest;
using radio::test::HttpResponse;
using radio::test::pump_until;
using radio::test::subsonic_error;
using radio::test::subsonic_ok;

namespace {

// Answers /rest/<endpoint> from a table; anything else gets a bare "ok".
FakeHttpServer::Handler routes(std::map<std::string, HttpResponse> table) {
  return [table = std::move(table)](const HttpRequest& req) {
    for (const auto& [endpoint, response] : table) {
      if (req.path == "/rest/" + endpoint) {
        return response;
      }
    }
    return HttpResponse{200, "application/json", subsonic_ok()};
  };
}

HttpResponse ok_json(const std::string& inner) {
  return HttpResponse{200, "application/json", subsonic_ok(inner)};
}

std::unique_ptr<Client> client_for(const FakeHttpServer& server) {
  auto client = std::make_unique<Client>();
  client->set_credentials(server.base_url() + "/", "alice", "s3cret");
  return client;
}

}  // namespace

TEST(ClientHttp, ping_ok_sends_token_auth_not_password) {
  FakeHttpServer server(routes({}));
  auto client = client_for(server);
  bool done = false;
  std::optional<ClientError> result;
  client->ping([&](std::optional<ClientError> err) {
    result = err;
    done = true;
  });
  CHECK_TRUE(pump_until([&] { return done; }));
  CHECK_FALSE(result.has_value());

  const auto requests = server.requests();
  CHECK_EQ(requests.size(), static_cast<std::size_t>(1));
  const auto& q = requests.at(0).query;
  CHECK_EQ(requests.at(0).path, std::string("/rest/ping"));
  CHECK_EQ(q.at("u"), std::string("alice"));
  CHECK_EQ(q.at("f"), std::string("json"));
  CHECK_EQ(q.count("p"), static_cast<std::size_t>(0));
  // t = md5(password + salt)
  gchar* expect = g_compute_checksum_for_string(
      G_CHECKSUM_MD5, ("s3cret" + q.at("s")).c_str(), -1);
  CHECK_EQ(q.at("t"), std::string(expect));
  g_free(expect);
}

TEST(ClientHttp, ping_reports_api_error_and_bad_json) {
  {
    FakeHttpServer server(routes(
        {{"ping", {200, "application/json", subsonic_error(40, "Wrong username or password")}}}));
    auto client = client_for(server);
    std::optional<ClientError> result;
    bool done = false;
    client->ping([&](std::optional<ClientError> err) {
      result = err;
      done = true;
    });
    CHECK_TRUE(pump_until([&] { return done; }));
    CHECK_TRUE(result.has_value());
    CHECK_EQ(result->code, 40);
    CHECK_EQ(result->message, std::string("Wrong username or password"));
  }
  {
    FakeHttpServer server(routes({{"ping", {200, "text/plain", "not json"}}}));
    auto client = client_for(server);
    std::optional<ClientError> result;
    bool done = false;
    client->ping([&](std::optional<ClientError> err) {
      result = err;
      done = true;
    });
    CHECK_TRUE(pump_until([&] { return done; }));
    CHECK_TRUE(result.has_value());
  }
}

TEST(ClientHttp, unconfigured_calls_fail_immediately) {
  Client client;
  int errors = 0;
  client.ping([&](std::optional<ClientError> err) { errors += err ? 1 : 0; });
  client.get_artists([&](std::vector<Artist>, std::optional<ClientError> err) {
    errors += err ? 1 : 0;
  });
  client.get_artist_albums("a1", [&](std::vector<Album>, std::optional<ClientError> err) {
    errors += err ? 1 : 0;
  });
  client.get_album_list("newest", 5, 0, [&](std::vector<Album>, std::optional<ClientError> err) {
    errors += err ? 1 : 0;
  });
  client.get_album_songs("al1", [&](std::vector<Song>, std::optional<ClientError> err) {
    errors += err ? 1 : 0;
  });
  client.get_starred([&](Starred, std::optional<ClientError> err) { errors += err ? 1 : 0; });
  client.get_random_songs(5, [&](std::vector<Song>, std::optional<ClientError> err) {
    errors += err ? 1 : 0;
  });
  client.get_cover_art("c1", 100, [&](std::vector<unsigned char>, std::optional<ClientError> err) {
    errors += err ? 1 : 0;
  });
  client.set_starred("s1", true, [&](std::optional<ClientError> err) { errors += err ? 1 : 0; });
  client.set_rating("s1", 3, [&](std::optional<ClientError> err) { errors += err ? 1 : 0; });
  client.scrobble("s1", true);  // silently ignored
  CHECK_EQ(errors, 10);
}

TEST(ClientHttp, get_artists_flattens_index_letters) {
  FakeHttpServer server(routes({{"getArtists", ok_json(R"("artists":{"index":[
      {"name":"A","artist":[{"id":"a1","name":"ABBA","albumCount":3},
                            {"id":"a2","name":"Air"}]},
      {"name":"B","artist":{"id":"b1","name":"Beck","starred":"2024-01-01T00:00:00Z"}},
      {"name":"C"}]})")}}));
  auto client = client_for(server);
  std::vector<Artist> artists;
  bool done = false;
  client->get_artists([&](std::vector<Artist> a, std::optional<ClientError> err) {
    CHECK_FALSE(err.has_value());
    artists = std::move(a);
    done = true;
  });
  CHECK_TRUE(pump_until([&] { return done; }));
  CHECK_EQ(artists.size(), static_cast<std::size_t>(3));
  CHECK_EQ(artists.at(0).album_count, 3);
  CHECK_EQ(artists.at(2).name, std::string("Beck"));
  CHECK_TRUE(artists.at(2).annotations.starred);
}

TEST(ClientHttp, album_endpoints_parse_and_send_params) {
  FakeHttpServer server(routes({
      {"getArtist", ok_json(R"("artist":{"id":"a1","album":[{"id":"al1","name":"One"},{"id":"al2","name":"Two"}]})")},
      {"getAlbumList2", ok_json(R"("albumList2":{"album":{"id":"al9","name":"Solo","year":2001}})")},
      {"getAlbum", ok_json(R"("album":{"id":"al1","song":[{"id":"s1","title":"T1","track":1,"duration":200},{"id":"s2","title":"T2"}]})")},
  }));
  auto client = client_for(server);
  std::vector<Album> artist_albums;
  std::vector<Album> listed;
  std::vector<Song> songs;
  int done = 0;
  client->get_artist_albums("a1", [&](std::vector<Album> a, std::optional<ClientError> err) {
    CHECK_FALSE(err.has_value());
    artist_albums = std::move(a);
    ++done;
  });
  client->get_album_list("newest", 7, 14, [&](std::vector<Album> a, std::optional<ClientError> err) {
    CHECK_FALSE(err.has_value());
    listed = std::move(a);
    ++done;
  });
  client->get_album_songs("al1", [&](std::vector<Song> s, std::optional<ClientError> err) {
    CHECK_FALSE(err.has_value());
    songs = std::move(s);
    ++done;
  });
  CHECK_TRUE(pump_until([&] { return done == 3; }));
  CHECK_EQ(artist_albums.size(), static_cast<std::size_t>(2));
  CHECK_EQ(listed.size(), static_cast<std::size_t>(1));
  CHECK_EQ(listed.at(0).year, 2001);
  CHECK_EQ(songs.size(), static_cast<std::size_t>(2));
  CHECK_EQ(songs.at(0).duration, 200);

  bool saw_list = false;
  for (const auto& r : server.requests()) {
    if (r.path == "/rest/getAlbumList2") {
      saw_list = true;
      CHECK_EQ(r.query.at("type"), std::string("newest"));
      CHECK_EQ(r.query.at("size"), std::string("7"));
      CHECK_EQ(r.query.at("offset"), std::string("14"));
    }
  }
  CHECK_TRUE(saw_list);
}

TEST(ClientHttp, starred_and_random_songs) {
  FakeHttpServer server(routes({
      {"getStarred2", ok_json(R"("starred2":{"artist":[{"id":"a1","name":"A"}],"album":{"id":"al1","name":"B"},"song":[{"id":"s1","title":"C"},{"id":"s2","title":"D"}]})")},
      {"getRandomSongs", ok_json(R"("randomSongs":{"song":[{"id":"r1","title":"R"}]})")},
  }));
  auto client = client_for(server);
  Starred starred;
  std::vector<Song> random;
  int done = 0;
  client->get_starred([&](Starred s, std::optional<ClientError> err) {
    CHECK_FALSE(err.has_value());
    starred = std::move(s);
    ++done;
  });
  client->get_random_songs(5000, [&](std::vector<Song> s, std::optional<ClientError> err) {
    CHECK_FALSE(err.has_value());
    random = std::move(s);
    ++done;
  });
  CHECK_TRUE(pump_until([&] { return done == 2; }));
  CHECK_EQ(starred.artists.size(), static_cast<std::size_t>(1));
  CHECK_EQ(starred.albums.size(), static_cast<std::size_t>(1));
  CHECK_EQ(starred.songs.size(), static_cast<std::size_t>(2));
  CHECK_EQ(random.size(), static_cast<std::size_t>(1));
  for (const auto& r : server.requests()) {
    if (r.path == "/rest/getRandomSongs") {
      // An absurd size is clamped before it reaches the server.
      CHECK(std::stoi(r.query.at("size")) <= 500);
    }
  }
}

TEST(ClientHttp, list_endpoints_report_api_errors_and_bad_json) {
  FakeHttpServer server([](const HttpRequest& req) {
    if (req.path == "/rest/getArtists" || req.path == "/rest/getAlbum" ||
        req.path == "/rest/getStarred2") {
      return HttpResponse{200, "application/json", subsonic_error(70, "Not found")};
    }
    return HttpResponse{200, "application/json", "{broken"};
  });
  auto client = client_for(server);
  int errors = 0;
  int done = 0;
  auto count = [&](const std::optional<ClientError>& err) {
    errors += err ? 1 : 0;
    ++done;
  };
  client->get_artists([&](std::vector<Artist> a, std::optional<ClientError> err) {
    CHECK_TRUE(a.empty());
    count(err);
  });
  client->get_album_songs("x", [&](std::vector<Song>, std::optional<ClientError> err) { count(err); });
  client->get_starred([&](Starred, std::optional<ClientError> err) { count(err); });
  client->get_artist_albums("x", [&](std::vector<Album>, std::optional<ClientError> err) { count(err); });
  client->get_album_list("random", 3, 0, [&](std::vector<Album>, std::optional<ClientError> err) { count(err); });
  client->get_random_songs(3, [&](std::vector<Song>, std::optional<ClientError> err) { count(err); });
  client->set_starred("x", false, [&](std::optional<ClientError> err) { count(err); });
  client->set_rating("x", 2, [&](std::optional<ClientError> err) { count(err); });
  CHECK_TRUE(pump_until([&] { return done == 8; }));
  CHECK_EQ(errors, 8);
}

TEST(ClientHttp, star_unstar_rating_and_scrobble_requests) {
  FakeHttpServer server(routes({}));
  auto client = client_for(server);
  int done = 0;
  client->set_starred("s1", true, [&](std::optional<ClientError> err) {
    CHECK_FALSE(err.has_value());
    ++done;
  });
  client->set_starred("s1", false, [&](std::optional<ClientError> err) {
    CHECK_FALSE(err.has_value());
    ++done;
  });
  client->set_rating("s1", 9, [&](std::optional<ClientError> err) {
    CHECK_FALSE(err.has_value());
    ++done;
  });
  client->scrobble("s1", true);
  client->scrobble("s1", false);
  CHECK_TRUE(pump_until([&] { return done == 3 && server.count("/rest/scrobble") == 2; }));
  CHECK_EQ(server.count("/rest/star"), static_cast<std::size_t>(1));
  CHECK_EQ(server.count("/rest/unstar"), static_cast<std::size_t>(1));
  std::vector<std::string> submissions;
  for (const auto& r : server.requests()) {
    if (r.path == "/rest/setRating") {
      CHECK_EQ(r.query.at("rating"), std::string("5"));  // clamped
    }
    if (r.path == "/rest/scrobble") {
      submissions.push_back(r.query.at("submission"));
    }
  }
  CHECK_EQ(submissions.size(), static_cast<std::size_t>(2));
}

TEST(ClientHttp, cover_art_bytes_and_http_errors) {
  FakeHttpServer server([](const HttpRequest& req) {
    if (req.query.count("id") && req.query.at("id") == "missing") {
      return HttpResponse{404, "text/html", "<html>Not Found</html>"};
    }
    if (req.query.count("id") && req.query.at("id") == "empty") {
      return HttpResponse{200, "image/png", ""};
    }
    return HttpResponse{200, "image/png", std::string("\x89PNG\r\n\x1a\n", 8)};
  });
  auto client = client_for(server);
  std::vector<unsigned char> image;
  std::optional<ClientError> missing_err;
  std::optional<ClientError> empty_err;
  int done = 0;
  client->get_cover_art("c1", 5000, [&](std::vector<unsigned char> b, std::optional<ClientError> err) {
    CHECK_FALSE(err.has_value());
    image = std::move(b);
    ++done;
  });
  client->get_cover_art("missing", 100, [&](std::vector<unsigned char> b, std::optional<ClientError> err) {
    // An HTML error page must not be handed to the image decoder as a cover.
    CHECK_TRUE(b.empty());
    missing_err = err;
    ++done;
  });
  client->get_cover_art("empty", 100, [&](std::vector<unsigned char>, std::optional<ClientError> err) {
    empty_err = err;
    ++done;
  });
  CHECK_TRUE(pump_until([&] { return done == 3; }));
  CHECK_EQ(image.size(), static_cast<std::size_t>(8));
  CHECK_TRUE(missing_err.has_value());
  CHECK_TRUE(empty_err.has_value());
  for (const auto& r : server.requests()) {
    if (r.query.at("id") == "c1") {
      CHECK_EQ(r.query.at("size"), std::string("1200"));  // clamped
      CHECK_EQ(r.query.count("f"), static_cast<std::size_t>(0));
    }
  }
}

TEST(ClientHttp, json_endpoint_http_error_status_is_an_error) {
  FakeHttpServer server([](const HttpRequest&) {
    return HttpResponse{502, "text/html", "<html>Bad Gateway</html>"};
  });
  auto client = client_for(server);
  std::optional<ClientError> result;
  bool done = false;
  client->ping([&](std::optional<ClientError> err) {
    result = err;
    done = true;
  });
  CHECK_TRUE(pump_until([&] { return done; }));
  CHECK_TRUE(result.has_value());
  if (result) {
    CHECK(result->message.find("502") != std::string::npos);
  }
}

TEST(ClientHttp, connection_refused_reports_transport_error) {
  std::string dead_url;
  {
    FakeHttpServer server(routes({}));
    dead_url = server.base_url();
  }  // port is closed now
  Client client;
  client.set_credentials(dead_url, "alice", "pw");
  std::optional<ClientError> result;
  bool done = false;
  client.ping([&](std::optional<ClientError> err) {
    result = err;
    done = true;
  });
  CHECK_TRUE(pump_until([&] { return done; }));
  CHECK_TRUE(result.has_value());
}

TEST(ClientHttp, destroyed_client_never_calls_back) {
  FakeHttpServer server([](const HttpRequest&) {
    HttpResponse r;
    r.hang = true;
    return r;
  });
  bool called = false;
  {
    auto client = client_for(server);
    client->get_artists([&](std::vector<Artist>, std::optional<ClientError>) { called = true; });
    client->get_cover_art("c", 100, [&](std::vector<unsigned char>, std::optional<ClientError>) {
      called = true;
    });
    pump_until([&] { return server.request_count() >= 2; }, 2000);
  }
  // Let any late completion run; it must be a no-op.
  pump_until([] { return false; }, 200);
  CHECK_FALSE(called);
}

TEST(ClientHttp, abort_pending_fails_in_flight_requests) {
  FakeHttpServer server([](const HttpRequest&) {
    HttpResponse r;
    r.hang = true;
    return r;
  });
  auto client = client_for(server);
  std::optional<ClientError> result;
  bool done = false;
  client->ping([&](std::optional<ClientError> err) {
    result = err;
    done = true;
  });
  CHECK_TRUE(pump_until([&] { return server.request_count() == 1; }, 2000));
  client->abort_pending();
  CHECK_TRUE(pump_until([&] { return done; }, 2000));
  CHECK_TRUE(result.has_value());
}

// A server that answers "ok" but leaves out the payload (or sends the wrong
// shape) used to abort the whole app inside nlohmann's const operator[].
TEST(ClientHttp, ok_without_payload_gives_empty_results_not_a_crash) {
  for (const char* body :
       {R"({"subsonic-response":{"status":"ok","version":"1.16.1"}})",
        R"({"subsonic-response":{"status":"ok","artists":[],"artist":"x","albumList2":7,"album":null,"starred2":[],"randomSongs":"no"}})"}) {
    FakeHttpServer server([body](const HttpRequest&) {
      return HttpResponse{200, "application/json", body};
    });
    auto client = client_for(server);
    int done = 0;
    std::size_t total = 0;
    auto count = [&](std::size_t n) {
      total += n;
      ++done;
    };
    client->get_artists([&](std::vector<Artist> a, std::optional<ClientError>) { count(a.size()); });
    client->get_artist_albums("a1", [&](std::vector<Album> a, std::optional<ClientError>) { count(a.size()); });
    client->get_album_list("newest", 5, 0, [&](std::vector<Album> a, std::optional<ClientError>) { count(a.size()); });
    client->get_album_songs("al1", [&](std::vector<Song> s, std::optional<ClientError>) { count(s.size()); });
    client->get_starred([&](Starred s, std::optional<ClientError>) {
      count(s.artists.size() + s.albums.size() + s.songs.size());
    });
    client->get_random_songs(5, [&](std::vector<Song> s, std::optional<ClientError>) { count(s.size()); });
    CHECK_TRUE(pump_until([&] { return done == 6; }));
    CHECK_EQ(total, static_cast<std::size_t>(0));
  }
}

TEST(ClientHttp, search3_sends_encoded_query_and_clamped_counts) {
  FakeHttpServer server(routes({{"search3", ok_json(R"("searchResult3":{
      "artist":{"id":"ar1","name":"AC/DC"},
      "album":[{"id":"al1","name":"Live"}],
      "song":[{"id":"s1","title":"Thunder"},{"id":"s2","title":"Back"}]})")}}));
  auto client = client_for(server);
  bool done = false;
  radio::subsonic::SearchResult result;
  std::optional<ClientError> error;
  GThread* delivered_on = nullptr;
  client->search3("AC/DC & co", 5, 9999, -3,
                  [&](radio::subsonic::SearchResult r,
                      std::optional<ClientError> err) {
                    result = std::move(r);
                    error = err;
                    delivered_on = g_thread_self();
                    done = true;
                  });
  CHECK_TRUE(pump_until([&] { return done; }));
  CHECK_FALSE(error.has_value());
  // Parsed on a worker, delivered back on the calling (main) thread.
  CHECK(delivered_on == g_thread_self());
  CHECK_EQ(result.artists.size(), 1u);
  CHECK_EQ(result.artists[0].name, std::string("AC/DC"));
  CHECK_EQ(result.albums.size(), 1u);
  CHECK_EQ(result.songs.size(), 2u);
  const auto requests = server.requests();
  CHECK_EQ(requests.size(), 1u);
  const auto& q = requests.at(0).query;
  CHECK_EQ(q.at("query"), std::string("AC/DC & co"));
  CHECK_EQ(q.at("artistCount"), std::string("5"));
  CHECK_EQ(q.at("albumCount"), std::string("500"));
  CHECK_EQ(q.at("songCount"), std::string("0"));
}

TEST(ClientHttp, search3_errors_and_empty_query) {
  FakeHttpServer server(routes({{"search3", HttpResponse{200, "application/json",
                                     subsonic_error(10, "missing param")}}}));
  auto client = client_for(server);
  bool done = false;
  std::optional<ClientError> error;
  client->search3("x", 1, 1, 1,
                  [&](radio::subsonic::SearchResult, std::optional<ClientError> err) {
                    error = err;
                    done = true;
                  });
  CHECK_TRUE(pump_until([&] { return done; }));
  CHECK_TRUE(error.has_value());
  CHECK_EQ(error->message, std::string("missing param"));

  bool rejected = false;
  client->search3("", 1, 1, 1,
                  [&](radio::subsonic::SearchResult r, std::optional<ClientError> err) {
                    rejected = err.has_value() && r.songs.empty();
                  });
  CHECK_TRUE(rejected);  // no request, answered at once
  CHECK_EQ(server.requests().size(), 1u);
}

TEST(ClientHttp, search3_bad_json_is_an_error_not_a_crash) {
  FakeHttpServer server(routes({{"search3",
                                 HttpResponse{200, "application/json", "{nope"}}}));
  auto client = client_for(server);
  bool done = false;
  std::optional<ClientError> error;
  client->search3("x", 1, 1, 1,
                  [&](radio::subsonic::SearchResult, std::optional<ClientError> err) {
                    error = err;
                    done = true;
                  });
  CHECK_TRUE(pump_until([&] { return done; }));
  CHECK_TRUE(error.has_value());
}

TEST(ClientHttp, destroyed_client_drops_a_parse_in_flight) {
  // A large reply, so the worker is likely still parsing at teardown.
  std::string songs;
  for (int i = 0; i < 20000; ++i) {
    songs += std::string(i ? "," : "") + R"({"id":"s)" + std::to_string(i) +
             R"(","title":"Song"})";
  }
  FakeHttpServer server(
      routes({{"search3", ok_json(R"("searchResult3":{"song":[)" + songs + "]}")}}));
  auto client = client_for(server);
  bool called = false;
  client->search3("x", 1, 1, 500,
                  [&](radio::subsonic::SearchResult, std::optional<ClientError>) {
                    called = true;
                  });
  CHECK_TRUE(pump_until([&] { return !server.requests().empty(); }));
  client.reset();
  radio::test::pump_until([] { return false; }, 1500);
  CHECK_FALSE(called);
}

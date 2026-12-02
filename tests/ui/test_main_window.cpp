// The whole app against an in-process fake Navidrome + LRCLIB: connect,
// browse, play, rate, lyrics, karaoke, mini mode and shutdown. Config,
// session and caches live in the temporary XDG dirs set by the test main.

#include "ui_test_support.hpp"

#include "config.hpp"
#include "lyrics/fetcher.hpp"
#include "session.hpp"
#include "ui/beat_stage.hpp"
#include "ui/main_window.hpp"

#include <adwaita.h>
#include <gdk-pixbuf/gdk-pixbuf.h>

#include <cmath>
#include <cstdint>
#include <string>

namespace ui = radio::test::ui;
using radio::test::FakeHttpServer;
using radio::test::HttpRequest;
using radio::test::HttpResponse;
using radio::test::pump_until;
using radio::test::subsonic_error;
using radio::test::subsonic_ok;

namespace radio::ui {

// Friend of MainWindow: lets tests press the same handlers the buttons do.
struct MainWindowTestAccess {
  MainWindow& w;

  GtkWindow* window() const { return GTK_WINDOW(w.window_); }
  bool home_loaded() const { return !w.home_recent_.empty(); }
  const std::vector<subsonic::Album>& recent() const { return w.home_recent_; }
  const std::vector<subsonic::Song>& content_songs() const { return w.content_songs_; }
  const std::vector<subsonic::Artist>& artists() const { return w.artists_; }
  const queue::PlayQueue& queue() const { return w.queue_; }
  audio::Player& player() const { return w.player_; }
  bool lyrics_ready() const { return w.lyrics_available_; }
  bool lyrics_open() const { return w.lyrics_window_ != nullptr; }
  bool karaoke() const { return w.karaoke_fullscreen_; }
  bool minimal() const { return w.minimal_player_; }
  GtkWidget* karaoke_button() const { return GTK_WIDGET(w.karaoke_button_); }
  BeatStage* stage() const { return w.beat_stage_.get(); }
  bool server_dot_green() const {
    return w.server_dot_ != nullptr && gtk_widget_has_css_class(w.server_dot_, "connected");
  }

  void show_album(const subsonic::Album& a) { w.show_album_songs(a); }
  void show_artist(const subsonic::Artist& a) { w.show_artist_albums(a); }
  void play(std::size_t index) { w.play_songs(w.content_songs_, index); }
  void nav_artists() { w.set_nav(MainWindow::NavPage::Artists); }
  void nav_home() { w.set_nav(MainWindow::NavPage::Home); }
  void refresh() { w.refresh_current_view(); }
  void next() { w.on_next(); }
  void prev() { w.on_prev(); }
  void play_pause() { w.on_play_pause(); }
  // Toggle handlers read their button, so press the button like a user.
  static void flip(GtkToggleButton* b) {
    gtk_toggle_button_set_active(b, !gtk_toggle_button_get_active(b));
  }
  void shuffle() { flip(w.shuffle_button_); }
  void repeat() { w.on_repeat(); }
  void favorite() { flip(w.favorite_button_); }
  void rate(int stars) { w.on_set_rating(stars); }
  void open_eq() { w.on_open_eq(); }
  void toggle_lyrics() { w.on_toggle_lyrics(); }
  void toggle_karaoke() { w.on_toggle_karaoke_fullscreen(); }
  void toggle_minimal() { flip(w.minimal_button_); }
  bool key(guint keyval, GdkModifierType mods = static_cast<GdkModifierType>(0)) {
    return w.on_key_pressed(keyval, mods);
  }
};

}  // namespace radio::ui

using Access = radio::ui::MainWindowTestAccess;

namespace {

// Long enough to act on a track before the album (and its session) ends.
constexpr double kTrackSeconds = 6.0;

void put_le(std::string& out, std::uint32_t v, int bytes) {
  for (int i = 0; i < bytes; ++i) {
    out.push_back(static_cast<char>((v >> (8 * i)) & 0xff));
  }
}

std::string wav(double seconds) {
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

std::string png() {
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

std::string song_json(const std::string& album, int n) {
  const std::string id = album + "-s" + std::to_string(n);
  return R"({"id":")" + id + R"(","title":"Track )" + std::to_string(n) +
         R"(","album":"Album )" + album + R"(","albumId":")" + album +
         R"(","artist":"Band A","artistId":"ar1","coverArt":"c-)" + album +
         R"(","duration":)" + std::to_string(static_cast<int>(kTrackSeconds)) + R"(,"track":)" + std::to_string(n) + "}";
}

std::string album_json(const std::string& id) {
  return R"({"id":")" + id + R"(","name":"Album )" + id +
         R"(","artist":"Band A","artistId":"ar1","coverArt":"c-)" + id +
         R"(","songCount":3,"year":2020})";
}

// Navidrome + LRCLIB in one server.
FakeHttpServer::Handler navidrome() {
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
    return ok("");  // ping, scrobble, star, unstar, setRating
  };
}

AdwApplication* test_app() {
  static AdwApplication* app = [] {
    auto* a = adw_application_new("dev.radio.UiTests", G_APPLICATION_NON_UNIQUE);
    g_application_register(G_APPLICATION(a), nullptr, nullptr);
    return a;
  }();
  return app;
}

void save_config(const std::string& url, bool minimal = false) {
  radio::AppConfig cfg;
  cfg.server_url = url;
  cfg.username = url.empty() ? "" : "alice";
  cfg.password = url.empty() ? "" : "pw";
  cfg.minimal_player = minimal;
  CHECK_TRUE(radio::ConfigStore::save(cfg));
}

bool wait(const std::function<bool()>& done, int ms = 15000) {
  return pump_until(done, ms);
}

// Hands the app back with the first album open and track 1 playing.
void start_playing(Access& a) {
  CHECK_TRUE(wait([&] { return a.home_loaded(); }));
  a.show_album(a.recent().at(0));
  CHECK_TRUE(wait([&] { return a.content_songs().size() == 3; }));
  a.play(0);
  CHECK_TRUE(wait([&] { return a.player().position_ns() > 0; }));
}

}  // namespace

TEST(MainWindowUi, browse_play_rate_and_shutdown) {
  ui::NoGtkWarnings no_warnings;
  FakeHttpServer server(navidrome());
  radio::lyrics::set_lrclib_base_url(server.base_url());
  save_config(server.base_url());
  {
    radio::ui::MainWindow window(test_app(), false);
    window.present();
    Access a{window};
    start_playing(a);
    CHECK_EQ(a.queue().size(), static_cast<std::size_t>(3));

    // Transport.
    a.next();
    CHECK_EQ(a.queue().current_index(), 1);
    a.prev();
    a.play_pause();
    CHECK(a.player().state() == radio::audio::State::Paused);
    a.play_pause();
    CHECK(a.player().state() == radio::audio::State::Playing);
    a.shuffle();
    a.shuffle();
    a.repeat();
    a.repeat();
    a.repeat();

    // Annotations go to the server.
    a.favorite();
    a.rate(4);
    a.rate(0);
    CHECK_TRUE(wait([&] { return server.count("/rest/star") >= 1 &&
                                 server.count("/rest/setRating") >= 2; }));

    // Past half the track: the listen is scrobbled.
    CHECK_TRUE(wait([&] { return server.count("/rest/scrobble") >= 1; }, 20000));

    // Browse by artist.
    a.nav_artists();
    CHECK_TRUE(wait([&] { return a.artists().size() == 2; }));
    a.show_artist(a.artists().at(0));
    ui::pump_for(200);
    a.refresh();
    ui::pump_for(200);
    a.nav_home();
    a.refresh();
    ui::pump_for(300);

    // Equalizer dialog opens and closes.
    a.open_eq();
    ui::pump_for(100);
    bool eq_open = false;
    for (GtkWindow* w : ui::toplevels(a.window())) {
      const char* t = gtk_window_get_title(w);
      if (t && std::string(t) == "Equalizer") {
        eq_open = true;
        gtk_window_close(w);
      }
    }
    CHECK_TRUE(eq_open);
    ui::pump_for(100);

    gtk_window_close(a.window());
    ui::pump_for(100);
  }
  // Session saved for next start.
  const auto session = radio::SessionStore::load();
  CHECK_EQ(session.songs.size(), static_cast<std::size_t>(3));
  radio::lyrics::set_lrclib_base_url("");
}

TEST(MainWindowUi, lyrics_panel_and_karaoke) {
  ui::NoGtkWarnings no_warnings;
  FakeHttpServer server(navidrome());
  radio::lyrics::set_lrclib_base_url(server.base_url());
  save_config(server.base_url());
  {
    radio::ui::MainWindow window(test_app(), false);
    window.present();
    Access a{window};
    start_playing(a);
    a.play_pause();  // hold the track so lyrics stay for this song
    CHECK_TRUE(wait([&] { return a.lyrics_ready(); }));

    a.toggle_lyrics();
    CHECK_TRUE(a.lyrics_open());
    ui::pump_for(300);

    // Karaoke fullscreen twice: via the button handler and via F11 / Esc.
    a.toggle_karaoke();
    CHECK_TRUE(a.karaoke());
    a.play_pause();
    ui::pump_for(600);
    a.toggle_karaoke();
    CHECK_FALSE(a.karaoke());
    ui::pump_for(200);
    CHECK_TRUE(a.key(GDK_KEY_F11));
    CHECK_TRUE(a.karaoke());
    ui::pump_for(300);
    a.key(GDK_KEY_a, static_cast<GdkModifierType>(GDK_CONTROL_MASK | GDK_SHIFT_MASK));
    ui::pump_for(100);
    CHECK_TRUE(a.key(GDK_KEY_Escape));
    CHECK_FALSE(a.karaoke());
    CHECK_TRUE(a.lyrics_open());  // the docked panel comes back
    ui::pump_for(200);

    a.toggle_lyrics();
    CHECK_FALSE(a.lyrics_open());

    // Close while karaoke is up (the original crash).
    a.toggle_karaoke();
    CHECK_TRUE(a.karaoke());
    ui::pump_for(300);
    gtk_window_close(a.window());
    ui::pump_for(100);
  }
  radio::lyrics::set_lrclib_base_url("");
}

TEST(MainWindowUi, mini_mode_blocks_maximize_and_karaoke) {
  ui::NoGtkWarnings no_warnings;
  FakeHttpServer server(navidrome());
  radio::lyrics::set_lrclib_base_url(server.base_url());
  save_config(server.base_url());
  {
    radio::ui::MainWindow window(test_app(), false);
    window.present();
    Access a{window};
    start_playing(a);

    a.toggle_karaoke();
    CHECK_TRUE(a.karaoke());
    a.toggle_minimal();  // leaves karaoke first
    CHECK_TRUE(a.minimal());
    CHECK_FALSE(a.karaoke());
    CHECK_FALSE(gtk_widget_get_visible(a.karaoke_button()));

    a.toggle_karaoke();
    CHECK_FALSE(a.karaoke());
    a.key(GDK_KEY_F11);
    CHECK_FALSE(a.karaoke());
    gtk_window_maximize(a.window());
    ui::pump_for(300);
    CHECK_FALSE(gtk_window_is_maximized(a.window()));
    gtk_window_fullscreen(a.window());
    ui::pump_for(300);
    CHECK_FALSE(gtk_window_is_fullscreen(a.window()));

    a.toggle_minimal();
    CHECK_FALSE(a.minimal());
    CHECK_TRUE(gtk_widget_get_visible(a.karaoke_button()));
    ui::pump_for(200);
    // Karaoke right after leaving mini mode (the 260 px layout warning).
    a.toggle_karaoke();
    CHECK_TRUE(a.karaoke());
    ui::pump_for(300);
    a.toggle_karaoke();
    ui::pump_for(100);
    gtk_window_close(a.window());
    ui::pump_for(100);
  }
  // Starting in mini mode (saved in config).
  save_config(server.base_url(), true);
  {
    radio::ui::MainWindow window(test_app(), false);
    window.present();
    Access a{window};
    CHECK_TRUE(a.minimal());
    CHECK_TRUE(wait([&] { return a.home_loaded(); }));
    gtk_window_close(a.window());
    ui::pump_for(100);
  }
  radio::lyrics::set_lrclib_base_url("");
}

TEST(MainWindowUi, opengl_home_visuals_and_restored_session) {
  ui::NoGtkWarnings no_warnings;
  FakeHttpServer server(navidrome());
  radio::lyrics::set_lrclib_base_url(server.base_url());
  save_config(server.base_url());
  {
    radio::ui::MainWindow window(test_app(), true);
    window.present();
    Access a{window};
    start_playing(a);
    a.next();  // remember a position in the middle of the album
    CHECK_TRUE(wait([&] { return a.player().position_ns() > 0; }));
    CHECK_TRUE(a.stage() != nullptr);
    ui::pump_for(1500);  // beat visuals running on GL
    a.toggle_karaoke();
    ui::pump_for(800);
    a.toggle_karaoke();
    ui::pump_for(300);
    gtk_window_close(a.window());
    ui::pump_for(100);
  }
  {
    // Same server again: the queue and track come back.
    radio::ui::MainWindow window(test_app(), false);
    window.present();
    Access a{window};
    CHECK_TRUE(wait([&] { return a.queue().size() == 3; }));
    CHECK_EQ(a.queue().current_index(), 1);
    gtk_window_close(a.window());
    ui::pump_for(100);
  }
  radio::lyrics::set_lrclib_base_url("");
}

TEST(MainWindowUi, first_run_asks_for_a_server) {
  ui::NoGtkWarnings no_warnings;
  FakeHttpServer server(navidrome());
  radio::lyrics::set_lrclib_base_url(server.base_url());
  save_config("");
  radio::SessionStore::clear();
  {
    radio::ui::MainWindow window(test_app(), false);
    window.present();
    Access a{window};
    GtkWindow* dialog = nullptr;
    wait([&] {
      for (GtkWindow* w : ui::toplevels(a.window())) {
        const char* t = gtk_window_get_title(w);
        if (t && std::string(t) == "Connect to Navidrome") {
          dialog = w;
        }
      }
      return dialog != nullptr;
    }, 3000);
    CHECK_TRUE(dialog != nullptr);
    CHECK_FALSE(a.server_dot_green());
    if (dialog) {
      auto entries = ui::find_all(GTK_WIDGET(dialog), GTK_TYPE_ENTRY);
      gtk_editable_set_text(GTK_EDITABLE(entries.at(0)), server.base_url().c_str());
      gtk_editable_set_text(GTK_EDITABLE(entries.at(1)), "alice");
      gtk_editable_set_text(GTK_EDITABLE(entries.at(2)), "pw");
      ui::click(ui::button_with_label(GTK_WIDGET(dialog), "Connect"));
    }
    CHECK_TRUE(wait([&] { return a.home_loaded(); }));
    CHECK_TRUE(a.server_dot_green());
    CHECK_EQ(radio::ConfigStore::load().username, std::string("alice"));
    gtk_window_close(a.window());
    ui::pump_for(100);
  }
  radio::lyrics::set_lrclib_base_url("");
}

TEST(MainWindowUi, server_dot_stays_off_when_login_fails) {
  ui::NoGtkWarnings no_warnings;
  FakeHttpServer server([](const radio::test::HttpRequest&) {
    return radio::test::HttpResponse{
        200, "application/json", subsonic_error(40, "Wrong username or password")};
  });
  save_config(server.base_url());
  radio::SessionStore::clear();
  {
    radio::ui::MainWindow window(test_app(), false);
    window.present();
    Access a{window};
    GtkWindow* dialog = nullptr;
    // A failed ping reopens the connect dialog.
    wait([&] {
      for (GtkWindow* w : ui::toplevels(a.window())) {
        const char* t = gtk_window_get_title(w);
        if (t && std::string(t) == "Connect to Navidrome") {
          dialog = w;
        }
      }
      return dialog != nullptr;
    }, 5000);
    CHECK_TRUE(dialog != nullptr);
    CHECK_TRUE(server.count("/rest/ping") >= 1);
    CHECK_FALSE(a.server_dot_green());
    if (dialog) {
      gtk_window_close(dialog);
      ui::pump_for(50);
    }
    gtk_window_close(a.window());
    ui::pump_for(100);
  }
}

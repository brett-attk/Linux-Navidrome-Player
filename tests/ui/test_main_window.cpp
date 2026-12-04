// The whole app against an in-process fake Navidrome + LRCLIB: connect,
// browse, play, rate, lyrics, karaoke, mini mode and shutdown. Config,
// session and caches live in the temporary XDG dirs set by the test main.

#include "ui_test_support.hpp"
#include "fake_navidrome.hpp"
#include "main_window_access.hpp"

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
using namespace radio::test::ui::fake;

using Access = radio::ui::MainWindowTestAccess;

namespace {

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

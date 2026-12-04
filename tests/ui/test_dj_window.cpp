// DJ mode: the separate "DJ Mode" window driven against the real MainWindow
// and the in-process fake Navidrome. Opening/closing, search and browse,
// adding (play now / next / append / drag-drop), reordering and removing,
// timing labels, crossfade setting, EQ, two-way sync with the main window,
// and a 5,000-song queue that must stay cheap on the main thread.

#include "ui_test_support.hpp"
#include "fake_navidrome.hpp"
#include "main_window_access.hpp"

#include "config.hpp"
#include "ui/dj_window.hpp"
#include "ui/cover_loader.hpp"
#include "ui/row_covers.hpp"
#include "util/main_loop_watchdog.hpp"

#include <adwaita.h>

#include <chrono>
#include <string>
#include <vector>

namespace ui = radio::test::ui;
using namespace radio::test::ui::fake;

namespace radio::ui {

// Friend of DjWindow: the same handlers its widgets call.
struct DjWindowTestAccess {
  DjWindow& d;

  GtkWindow* window() const { return d.window_; }
  std::size_t browser_rows() const { return d.entries_.size(); }
  bool has_entry(const std::string& id) const {
    for (const auto& e : d.entries_) {
      if (e.id == id) return true;
    }
    return false;
  }
  std::size_t entry_index(const std::string& id) const {
    for (std::size_t i = 0; i < d.entries_.size(); ++i) {
      if (d.entries_[i].id == id) return i;
    }
    return static_cast<std::size_t>(-1);
  }
  bool has_add_all() const {
    for (const auto& e : d.entries_) {
      if (e.kind == DjWindow::EntryKind::AddAll) return true;
    }
    return false;
  }
  // Row images (browser or queue) currently showing a loaded cover.
  static int covers_shown(GtkWidget* list) {
    int n = 0;
    for (GtkWidget* w : ::radio::test::ui::find_all(list, GTK_TYPE_IMAGE)) {
      if (gtk_widget_has_css_class(w, "dj-cover") && gtk_widget_get_visible(w) &&
          gtk_image_get_storage_type(GTK_IMAGE(w)) == GTK_IMAGE_PAINTABLE) {
        ++n;
      }
    }
    return n;
  }
  int browser_covers() const { return covers_shown(GTK_WIDGET(d.browser_list_)); }
  int queue_covers() const { return covers_shown(GTK_WIDGET(d.queue_list_)); }
  std::string browse_title() const { return gtk_label_get_text(d.browse_title_); }
  void search(const std::string& text) {
    gtk_editable_set_text(GTK_EDITABLE(d.search_entry_), text.c_str());
    d.on_search_changed();  // skip the entry's 300 ms debounce
  }
  void activate(std::size_t index) { d.activate_entry(index); }
  void back() { d.go_back(); }
  void tab_starred() { gtk_toggle_button_set_active(d.starred_tab_, TRUE); }
  void tab_random() { gtk_toggle_button_set_active(d.random_tab_, TRUE); }
  void action(const std::string& name, const std::string& arg) { d.on_action(name, arg); }
  bool drop(const std::string& payload, std::size_t index) { return d.handle_drop(payload, index); }
  // Payload a queue-row drag would carry for up-next row `row`.
  std::string row_payload(std::size_t row) const {
    return "q:" + std::to_string(d.upcoming_begin() + row) + ":" + d.shown_ids_.at(row);
  }
  std::string row_arg(std::size_t row) const { return row_payload(row).substr(2); }
  const std::vector<std::string>& shown() const { return d.shown_ids_; }
  guint model_rows() const { return g_list_model_get_n_items(G_LIST_MODEL(d.queue_model_)); }
  void select_row(guint row) {
    gtk_selection_model_select_item(GTK_SELECTION_MODEL(d.queue_selection_), row, TRUE);
  }
  void delete_key() { d.remove_selected(); }
  std::string summary() const { return gtk_label_get_text(d.summary_label_); }
  std::string now_title() const { return gtk_label_get_text(d.now_title_); }
  void refresh_timing() { d.refresh_timing(); }
  void set_crossfade(int s) { gtk_spin_button_set_value(d.crossfade_spin_, s); }
  int crossfade_shown() const { return gtk_spin_button_get_value_as_int(d.crossfade_spin_); }
  void click_eq() { g_signal_emit_by_name(d.eq_button_, "clicked"); }
  void select_entry(std::size_t index) {
    gtk_selection_model_select_item(GTK_SELECTION_MODEL(d.browser_selection_),
                                    static_cast<guint>(index), TRUE);
  }
  bool sensitive(const char* label) const {
    GtkWidget* b = ::radio::test::ui::button_with_label(GTK_WIDGET(d.window_), label);
    return b != nullptr && gtk_widget_get_sensitive(b);
  }
  void click_named(const char* tooltip) {
    ::radio::test::ui::click(
        ::radio::test::ui::widget_with_tooltip(GTK_WIDGET(d.window_), tooltip));
  }
  void click(const char* label) {
    ::radio::test::ui::click(::radio::test::ui::button_with_label(GTK_WIDGET(d.window_), label));
  }
};

}  // namespace radio::ui

using Access = radio::ui::MainWindowTestAccess;
using Dj = radio::ui::DjWindowTestAccess;

namespace {

void start_playing(Access& a) {
  CHECK_TRUE(wait([&] { return a.home_loaded(); }));
  a.show_album(a.recent().at(0));
  CHECK_TRUE(wait([&] { return a.content_songs().size() == 3; }));
  a.play(0);
  CHECK_TRUE(wait([&] { return a.player().position_ns() > 0; }));
}

std::vector<std::string> upcoming_ids(const radio::queue::PlayQueue& q) {
  std::vector<std::string> out;
  for (std::size_t i = q.upcoming_begin(); i < q.size(); ++i) out.push_back(q.at(i)->id);
  return out;
}

radio::ui::DjWindow& open_dj(Access& a) {
  ui::click(a.dj_button());
  CHECK_TRUE(a.dj() != nullptr);
  return *a.dj();
}

}  // namespace

TEST(DjWindowUi, opens_once_closes_and_survives_main_window_close) {
  ui::NoGtkWarnings no_warnings;
  FakeHttpServer server(navidrome());
  save_config(server.base_url());
  {
    radio::ui::MainWindow window(test_app(), false, true);
    window.present();
    Access a{window};
    CHECK_TRUE(wait([&] { return a.home_loaded(); }));
    CHECK_TRUE(a.dj() == nullptr);
    CHECK_TRUE(a.dj_button() != nullptr);

    // Header button opens it; Ctrl+D brings the same one forward.
    auto& dj = open_dj(a);
    Dj d{dj};
    CHECK_EQ(std::string(gtk_window_get_title(d.window())), std::string("DJ Mode"));
    CHECK_FALSE(gtk_window_get_modal(d.window()));
    CHECK_TRUE(a.key(GDK_KEY_d, GDK_CONTROL_MASK));
    CHECK_TRUE(a.dj() == &dj);
    int dj_windows = 0;
    for (GtkWindow* w : ui::toplevels()) {
      const char* t = gtk_window_get_title(w);
      if (t && std::string(t) == "DJ Mode") ++dj_windows;
    }
    CHECK_EQ(dj_windows, 1);
    // The artist index loads by itself.
    CHECK_TRUE(wait([&] { return d.has_entry("ar1") && d.has_entry("ar2"); }));

    // Closing the window drops it; the app keeps going.
    gtk_window_close(d.window());
    CHECK_TRUE(a.dj() == nullptr);
    ui::pump_for(50);

    // Open again, then destroy the main window with DJ still open.
    open_dj(a);
    CHECK_TRUE(wait([&] { return Dj{*a.dj()}.browser_rows() > 0; }));
  }
  ui::pump_for(100);
  for (GtkWindow* w : ui::toplevels()) {
    const char* t = gtk_window_get_title(w);
    CHECK_FALSE(t && std::string(t) == "DJ Mode");
  }
}

TEST(DjWindowUi, search_browse_and_add_songs) {
  ui::NoGtkWarnings no_warnings;
  FakeHttpServer server(navidrome());
  save_config(server.base_url());
  {
    radio::ui::MainWindow window(test_app(), false, true);
    window.present();
    Access a{window};
    CHECK_TRUE(wait([&] { return a.home_loaded(); }));
    Dj d{open_dj(a)};

    // Search: artists, albums and songs from search3.
    d.search("track");
    CHECK_TRUE(wait([&] { return d.has_entry("al3-s3"); }));
    CHECK_TRUE(d.has_entry("ar1"));
    CHECK_TRUE(d.has_entry("al1"));
    CHECK_EQ(d.browse_title(), std::string("Search"));
    CHECK_TRUE(server.count("/rest/search3") >= 1);

    // Nothing queued: the song becomes current but does not start.
    d.action("add-append", "s:al1-s1");
    CHECK_EQ(a.queue().current()->id, std::string("al1-s1"));
    CHECK_EQ(d.now_title(), std::string("Track 1"));
    ui::pump_for(300);
    CHECK(a.player().state() == radio::audio::State::Stopped);
    a.play_pause();
    CHECK_TRUE(wait([&] { return a.player().position_ns() > 0; }));
    d.action("add-append", "s:al3-s3");
    d.action("add-play-next", "s:al2-s2");
    CHECK(upcoming_ids(a.queue()) == (std::vector<std::string>{"al2-s2", "al3-s3"}));
    CHECK(d.shown() == upcoming_ids(a.queue()));
    CHECK_EQ(d.model_rows(), static_cast<guint>(2));
    // The transport is handed the song that really comes next.
    CHECK_EQ(a.pushed_next_id(), std::string("al2-s2"));

    // Play now: inserted after the current song and playing.
    d.action("add-play-now", "s:al3-s3");
    CHECK_TRUE(wait([&] { return a.queue().current()->id == "al3-s3"; }));
    CHECK_TRUE(wait([&] { return d.now_title() == "Track 3"; }));

    // Clearing the search goes back to artists; drill down to an album.
    d.search("");
    CHECK_TRUE(wait([&] { return d.has_entry("ar1"); }));
    d.activate(d.entry_index("ar1"));
    CHECK_TRUE(wait([&] { return d.has_entry("al2"); }));
    d.activate(d.entry_index("al2"));
    CHECK_TRUE(wait([&] { return d.has_add_all() && d.has_entry("al2-s3"); }));
    d.back();
    CHECK_TRUE(wait([&] { return d.has_entry("al1") && !d.has_add_all(); }));

    // Whole album via its menu item (fetched asynchronously).
    const std::size_t before = a.queue().size();
    d.action("add-append", "l:al1");
    CHECK_TRUE(wait([&] { return a.queue().size() == before + 3; }));

    // The buttons under each list act on the selected row (keyboard and
    // screen-reader path; same handlers as the context menus).
    CHECK_FALSE(d.sensitive("Add to queue"));
    d.search("track");
    CHECK_TRUE(wait([&] { return d.has_entry("al2-s1") || d.has_entry("al3-s3"); }));
    d.select_entry(d.entry_index("ar1"));
    CHECK_TRUE(d.sensitive("Open"));
    CHECK_FALSE(d.sensitive("Add to queue"));
    d.select_entry(d.entry_index("al3-s3"));
    CHECK_FALSE(d.sensitive("Open"));
    CHECK_TRUE(d.sensitive("Add to queue"));
    const std::size_t n = a.queue().size();
    d.click("Add to queue");
    CHECK_EQ(a.queue().size(), n + 1);
    CHECK_EQ(a.queue().at(a.queue().size() - 1)->id, std::string("al3-s3"));
    d.click("Play next");
    CHECK_EQ(d.shown().front(), std::string("al3-s3"));
    CHECK_FALSE(d.sensitive("Remove"));
    d.select_row(0);
    CHECK_TRUE(d.sensitive("Remove"));
    d.click("Remove");
    CHECK_EQ(a.queue().size(), n + 1);
    d.select_row(static_cast<guint>(d.shown().size() - 1));
    d.click("Move to top");
    CHECK_EQ(d.shown().front(), std::string("al3-s3"));
    d.select_row(0);
    d.click("Play now");
    CHECK_TRUE(wait([&] { return a.queue().current()->id == "al3-s3"; }));

    // Starred and random tabs.
    d.tab_starred();
    CHECK_TRUE(wait([&] { return d.has_entry("al3-s1"); }));
    d.tab_random();
    CHECK_TRUE(wait([&] { return d.has_entry("al2-s2"); }));
  }
}

TEST(DjWindowUi, reorder_remove_timing_and_sync) {
  ui::NoGtkWarnings no_warnings;
  FakeHttpServer server(navidrome());
  save_config(server.base_url());
  {
    radio::ui::MainWindow window(test_app(), false, true);
    window.present();
    Access a{window};
    start_playing(a);  // al1-s1 playing, s2 and s3 up next
    Dj d{open_dj(a)};
    CHECK(d.shown() == (std::vector<std::string>{"al1-s2", "al1-s3"}));
    CHECK_EQ(d.now_title(), std::string("Track 1"));
    CHECK_EQ(a.pushed_next_id(), std::string("al1-s2"));

    // Drag the last row above the first: queue and transport follow.
    CHECK_TRUE(d.drop(d.row_payload(1), 0));
    CHECK(d.shown() == (std::vector<std::string>{"al1-s3", "al1-s2"}));
    CHECK(upcoming_ids(a.queue()) == d.shown());
    CHECK_EQ(a.pushed_next_id(), std::string("al1-s3"));
    // Dropping onto itself changes nothing.
    CHECK_TRUE(d.drop(d.row_payload(0), 0));
    CHECK(d.shown() == (std::vector<std::string>{"al1-s3", "al1-s2"}));

    // Browser drops land at the drop point; albums insert all their songs.
    d.search("track");
    CHECK_TRUE(wait([&] { return d.has_entry("al2-s2"); }));
    CHECK_TRUE(d.drop("s:al2-s2", 1));
    CHECK(d.shown() == (std::vector<std::string>{"al1-s3", "al2-s2", "al1-s2"}));
    CHECK_TRUE(d.drop("l:al3", 99));  // past the end: append
    CHECK_TRUE(wait([&] { return d.shown().size() == 6; }));
    CHECK_EQ(d.shown().back(), std::string("al3-s3"));

    // Right-click menu: play next, remove; Delete key on the selection.
    d.action("queue-play-next", d.row_arg(5));
    CHECK_EQ(d.shown().front(), std::string("al3-s3"));
    d.action("queue-remove", d.row_arg(0));
    CHECK_EQ(d.shown().size(), static_cast<std::size_t>(5));
    CHECK_EQ(a.pushed_next_id(), std::string("al1-s3"));
    d.select_row(0);
    d.delete_key();
    CHECK(d.shown() == (std::vector<std::string>{"al2-s2", "al1-s2", "al3-s1", "al3-s2"}));
    // A stale row (the queue moved since the menu opened) is found by id.
    const std::string stale = "0:al3-s2";
    d.action("queue-remove", stale);
    CHECK(d.shown() == (std::vector<std::string>{"al2-s2", "al1-s2", "al3-s1"}));
    // The current song can't be removed from the queue.
    CHECK_FALSE(window.dj_remove(static_cast<std::size_t>(a.queue().current_index())));
    CHECK_EQ(a.queue().current()->id, std::string("al1-s1"));

    // Timing: 3 songs of 6 s after the current one.
    d.refresh_timing();
    CHECK_TRUE(d.summary().rfind("3 songs · ", 0) == 0);
    CHECK_TRUE(d.summary().find(" left · ends ") != std::string::npos);

    // Main window Next -> DJ follows; DJ Play now -> main follows.
    a.next();
    CHECK_TRUE(wait([&] { return d.now_title() == "Track 2" &&
                                 a.queue().current()->id == "al2-s2"; }));
    CHECK(d.shown() == (std::vector<std::string>{"al1-s2", "al3-s1"}));
    d.action("queue-play-now", d.row_arg(1));
    CHECK_TRUE(wait([&] { return a.queue().current()->id == "al3-s1"; }));
    CHECK_TRUE(d.shown().empty());
    d.refresh_timing();
    CHECK_TRUE(d.summary().rfind("Nothing up next", 0) == 0);

    // Shuffle / clear up next.
    window.dj_append({a.content_songs().begin(), a.content_songs().end()});
    CHECK_EQ(d.shown().size(), static_cast<std::size_t>(3));
    d.click("Shuffle up next");
    CHECK_EQ(d.shown().size(), static_cast<std::size_t>(3));
    CHECK_EQ(a.queue().current()->id, std::string("al3-s1"));
    d.click("Clear up next");
    CHECK_TRUE(d.shown().empty());
    CHECK_TRUE(a.pushed_next_id().empty());
  }
  // Queue edits are saved (deferred save flushed at shutdown).
  CHECK_TRUE(radio::SessionStore::load().songs.size() >= 1);
}

TEST(DjWindowUi, crossfade_setting_and_eq) {
  ui::NoGtkWarnings no_warnings;
  FakeHttpServer server(navidrome());
  save_config(server.base_url());
  {
    radio::ui::MainWindow window(test_app(), false, true);
    window.present();
    Access a{window};
    CHECK_TRUE(wait([&] { return a.home_loaded(); }));
    Dj d{open_dj(a)};
    CHECK_EQ(d.crossfade_shown(), 0);

    d.set_crossfade(6);
    CHECK_EQ(a.crossfade_config(), 6);
    CHECK_EQ(a.player().crossfade_seconds(), 6);
    CHECK_EQ(radio::ConfigStore::load().crossfade_seconds, 6);
    d.set_crossfade(0);
    CHECK_EQ(a.player().crossfade_seconds(), 0);

    // EQ opens over the DJ window.
    const auto before = ui::toplevels().size();
    d.click_eq();
    ui::pump_for(50);
    const auto wins = ui::toplevels();
    CHECK_EQ(wins.size(), before + 1);
    GtkWindow* eq = nullptr;
    for (GtkWindow* w : wins) {
      if (gtk_window_get_transient_for(w) == d.window()) eq = w;
    }
    CHECK_TRUE(eq != nullptr);
    // Closing DJ takes its EQ dialog with it.
    gtk_window_close(d.window());
    ui::pump_for(50);
    CHECK_EQ(ui::toplevels().size(), before - 1);
  }
}

TEST(DjWindowUi, big_queue_edits_stay_cheap_on_main_thread) {
  ui::NoGtkWarnings no_warnings;
  FakeHttpServer server(navidrome());
  save_config(server.base_url());
  {
    radio::ui::MainWindow window(test_app(), false, true);
    window.present();
    Access a{window};
    start_playing(a);
    Dj d{open_dj(a)};

    std::vector<radio::subsonic::Song> many;
    many.reserve(5000);
    for (int i = 0; i < 5000; ++i) {
      radio::subsonic::Song s;
      s.id = "big-" + std::to_string(i);
      s.title = "Big " + std::to_string(i);
      s.artist = "Band A";
      s.duration = 180;
      many.push_back(std::move(s));
    }
    window.dj_append(std::move(many));
    CHECK_EQ(d.model_rows(), static_cast<guint>(5002));
    ui::pump_for(300);  // first layout of the list

    using clock = std::chrono::steady_clock;
    radio::util::MainLoopWatchdog watchdog;
    std::int64_t worst_us = 0;
    std::string worst_op;
    auto timed = [&](const char* op, const std::function<void()>& fn) {
      const auto t0 = clock::now();
      fn();
      const auto us =
          std::chrono::duration_cast<std::chrono::microseconds>(clock::now() - t0).count();
      if (us > worst_us) {
        worst_us = us;
        worst_op = op;
      }
      ui::pump_for(5);  // let the list relayout like it would between clicks
    };
    for (int i = 0; i < 40; ++i) {
      timed("drag-move", [&] { CHECK_TRUE(d.drop(d.row_payload(4000 - i * 50), i)); });
      timed("remove", [&] { d.action("queue-remove", d.row_arg(2500 + i)); });
      timed("play-next", [&] { d.action("queue-play-next", d.row_arg(4500 - i)); });
    }
    timed("timing", [&] { d.refresh_timing(); });
    // Whole-list operations rebuild every row: one click, own budget.
    const auto t_shuffle = clock::now();
    d.click("Shuffle up next");
    const auto shuffle_us = std::chrono::duration_cast<std::chrono::microseconds>(
                                clock::now() - t_shuffle)
                                .count();
    if (shuffle_us >= 100'000) {
      ::radio::test::fail(__FILE__, __LINE__, "shuffle us=" + std::to_string(shuffle_us));
    }
    // (The 6 s fixture song may have handed over to the next one meanwhile.)
    const auto upcoming = upcoming_ids(a.queue());
    CHECK_TRUE(upcoming.size() >= 5002 - 40 - 1);
    CHECK(d.shown() == upcoming);
    CHECK_EQ(d.model_rows(), static_cast<guint>(upcoming.size()));
    d.refresh_timing();
    CHECK_TRUE(d.summary().rfind(std::to_string(upcoming.size()) + " songs · ", 0) == 0);
    ui::pump_for(300);
    CHECK_EQ(watchdog.stalls(), static_cast<std::uint64_t>(0));
    // Row edits (drag, remove, play next) touch one or two rows.
    if (worst_us >= 20'000) {
      ::radio::test::fail(__FILE__, __LINE__,
                          "slowest DJ edit op=" + worst_op + " us=" + std::to_string(worst_us));
    }
    // Playback never stopped.
    CHECK(a.player().state() == radio::audio::State::Playing);
  }
}

TEST(DjWindowUi, rows_show_album_art) {
  ui::NoGtkWarnings no_warnings;
  FakeHttpServer server(navidrome());
  save_config(server.base_url());
  {
    radio::ui::MainWindow window(test_app(), false, true);
    window.present();
    Access a{window};
    start_playing(a);  // al1 songs queued
    Dj d{open_dj(a)};
    // Up next rows (album al1) and search rows get their covers.
    CHECK_TRUE(wait([&] { return d.queue_covers() >= 2; }));
    d.search("track");
    CHECK_TRUE(wait([&] { return d.has_entry("al3-s3"); }));
    // Two albums and three songs (the fixture's search artist has no
    // cover, so it keeps its icon).
    CHECK_TRUE(wait([&] { return d.browser_covers() >= 5; }));
  }
}

namespace {

// A 2x2 PNG of one colour; the red channel tells covers apart.
std::string png_rgb(guint32 rgba) {
  GdkPixbuf* pb = gdk_pixbuf_new(GDK_COLORSPACE_RGB, TRUE, 8, 2, 2);
  gdk_pixbuf_fill(pb, rgba);
  gchar* buf = nullptr;
  gsize len = 0;
  gdk_pixbuf_save_to_buffer(pb, &buf, &len, "png", nullptr, nullptr);
  std::string out(buf, len);
  g_free(buf);
  g_object_unref(pb);
  return out;
}

int red_of(GtkImage* image) {
  GdkPaintable* p = gtk_image_get_paintable(image);
  if (!p || !GDK_IS_TEXTURE(p)) {
    return -1;
  }
  GdkTexture* tex = GDK_TEXTURE(p);
  const int w = gdk_texture_get_width(tex);
  const int h = gdk_texture_get_height(tex);
  std::vector<guchar> px(static_cast<std::size_t>(w * h * 4));
  gdk_texture_download(tex, px.data(), static_cast<gsize>(w * 4));
  // GDK_MEMORY_DEFAULT is B8G8R8A8 premultiplied: red is byte 2.
  return px[2];
}

std::size_t requests_for(const FakeHttpServer& server, const std::string& id) {
  std::size_t n = 0;
  for (const auto& r : server.requests()) {
    if (r.path.find("getCoverArt") != std::string::npos && r.query.count("id") &&
        r.query.at("id") == id) {
      ++n;
    }
  }
  return n;
}

}  // namespace

TEST(RowCovers, recycled_rows_get_only_their_own_cover_and_requests_are_shared) {
  ui::NoGtkWarnings no_warnings;
  const std::string red = png_rgb(0xff0000ff);
  const std::string blue = png_rgb(0x0000ffff);
  FakeHttpServer server([&](const radio::test::HttpRequest& req) -> radio::test::HttpResponse {
    const std::string id = req.query.count("id") ? req.query.at("id") : "";
    return {200, "image/png", id.rfind("red", 0) == 0 ? red : blue};
  });
  radio::subsonic::Client client;
  client.set_credentials(server.base_url(), "alice", "pw");
  {
    radio::ui::RowCovers covers(client, 16, 2);
    GtkWidget* recycled = gtk_image_new();
    GtkWidget* a = gtk_image_new();
    GtkWidget* b = gtk_image_new();
    GtkWidget* c = gtk_image_new();
    for (GtkWidget* w : {recycled, a, b, c}) g_object_ref_sink(w);

    // A row asks for one cover, then is recycled for another before the
    // first arrives: it must end up with the second.
    covers.show(GTK_IMAGE(recycled), "red-1", "audio-x-generic-symbolic");
    covers.show(GTK_IMAGE(recycled), "blue-1", "audio-x-generic-symbolic");
    // Three rows showing the same album: one request.
    for (GtkWidget* w : {a, b, c}) covers.show(GTK_IMAGE(w), "red-2", "audio-x-generic-symbolic");

    CHECK_TRUE(wait([&] {
      return covers.in_flight() == 0 && red_of(GTK_IMAGE(recycled)) >= 0 &&
             red_of(GTK_IMAGE(c)) >= 0;
    }));
    ui::pump_for(100);  // let the abandoned red-1 load finish too
    CHECK_EQ(red_of(GTK_IMAGE(recycled)), 0);  // blue, not red
    for (GtkWidget* w : {a, b, c}) CHECK_EQ(red_of(GTK_IMAGE(w)), 255);
    CHECK_EQ(requests_for(server, "red-2"), 1u);

    // Cached now: shown at once, no new request.
    GtkWidget* d = g_object_ref_sink(gtk_image_new());
    covers.show(GTK_IMAGE(d), "red-2", "audio-x-generic-symbolic");
    CHECK_EQ(red_of(GTK_IMAGE(d)), 255);
    CHECK_EQ(requests_for(server, "red-2"), 1u);

    // No cover id: placeholder icon.
    covers.show(GTK_IMAGE(d), "", "audio-x-generic-symbolic");
    CHECK(gtk_image_get_storage_type(GTK_IMAGE(d)) == GTK_IMAGE_ICON_NAME);
    for (GtkWidget* w : {recycled, a, b, c, d}) g_object_unref(w);
  }
}

TEST(DjWindowUi, adding_never_starts_playback) {
  ui::NoGtkWarnings no_warnings;
  FakeHttpServer server(navidrome());
  save_config(server.base_url());
  {
    // Leave a saved session behind (al1 queue, track 1 current).
    radio::ui::MainWindow window(test_app(), false, true);
    window.present();
    Access a{window};
    start_playing(a);
  }
  {
    // Restored and waiting for play: stopped, queue not empty.
    radio::ui::MainWindow window(test_app(), false, true);
    window.present();
    Access a{window};
    CHECK_TRUE(wait([&] { return a.home_loaded() && a.queue().current() != nullptr; }));
    CHECK(a.player().state() == radio::audio::State::Stopped);
    const std::string restored_id = a.queue().current()->id;
    const std::size_t restored = a.queue().size();
    Dj d{open_dj(a)};
    d.search("track");
    CHECK_TRUE(wait([&] { return d.has_entry("al3-s3") && d.has_entry("al2-s2"); }));

    // Double-click while stopped: queued, nothing starts.
    d.activate(d.entry_index("al3-s3"));
    CHECK_EQ(a.queue().size(), restored + 1);
    CHECK_EQ(a.queue().current()->id, restored_id);
    CHECK_EQ(d.shown().back(), std::string("al3-s3"));
    ui::pump_for(300);
    CHECK(a.player().state() == radio::audio::State::Stopped);

    // While playing it only queues as well.
    a.play_pause();
    CHECK_TRUE(wait([&] { return a.player().position_ns() > 0; }));
    d.activate(d.entry_index("al2-s2"));
    CHECK_EQ(a.queue().size(), restored + 2);
    CHECK_EQ(a.queue().current()->id, restored_id);

    // Play the queue to its end: nothing is current any more.
    while (a.queue().current() != nullptr) {
      a.next();
    }
    CHECK(a.player().state() == radio::audio::State::Stopped);
    // Adding now makes the new song current (Up next empty, not the
    // finished songs), still without playing; play starts that song.
    d.activate(d.entry_index("al2-s2"));
    CHECK_EQ(a.queue().current()->id, std::string("al2-s2"));
    CHECK_TRUE(d.shown().empty());
    CHECK_EQ(d.now_title(), std::string("Track 2"));
    ui::pump_for(300);
    CHECK(a.player().state() == radio::audio::State::Stopped);
    a.play_pause();
    CHECK_TRUE(wait([&] { return a.player().position_ns() > 0 &&
                                 a.queue().current()->id == "al2-s2"; }));
  }
}

TEST(DjWindowUi, starting_a_queued_song_updates_the_main_window) {
  ui::NoGtkWarnings no_warnings;
  FakeHttpServer server(navidrome());
  save_config(server.base_url());
  {
    radio::ui::MainWindow window(test_app(), false, true);
    window.present();
    Access a{window};
    start_playing(a);  // al1-s1 playing; al1-s2, al1-s3 up next
    Dj d{open_dj(a)};
    window.dj_append({a.content_songs().begin(), a.content_songs().end()});
    CHECK_EQ(a.now_title(), std::string("Track 1"));

    auto expect_now = [&](const std::string& id, const std::string& title) {
      CHECK_TRUE(wait([&] { return a.queue().current()->id == id; }));
      CHECK_EQ(a.current_song_id(), id);
      CHECK_EQ(a.now_title(), title);
      CHECK_EQ(a.now_subtitle(), std::string("Band A — Album al1"));
      CHECK_TRUE(a.song_detail().find(title) != std::string::npos);
      CHECK_EQ(d.now_title(), title);
    };
    // Each way of starting a song from the DJ queue.
    d.action("queue-play-now", d.row_arg(1));  // al1-s3 (right-click menu)
    expect_now("al1-s3", "Track 3");
    d.select_row(0);
    d.click("Play now");                        // button
    expect_now("al1-s1", "Track 1");
    window.dj_play_at(a.queue().upcoming_begin() + 1);  // double-click
    expect_now("al1-s3", "Track 3");
    // Transport in the DJ window.
    d.click_named("Previous");
    CHECK_TRUE(wait([&] { return a.now_title() != "Track 3"; }));
    CHECK_EQ(a.now_title(), d.now_title());
  }
}

TEST(CoverLoader, late_download_does_not_replace_a_newer_cover) {
  ui::NoGtkWarnings no_warnings;
  const std::string red = png_rgb(0xff0000ff);
  const std::string blue = png_rgb(0x0000ffff);
  FakeHttpServer server([&](const radio::test::HttpRequest& req) -> radio::test::HttpResponse {
    const std::string id = req.query.count("id") ? req.query.at("id") : "";
    return {200, "image/png", id.rfind("red", 0) == 0 ? red : blue};
  });
  radio::subsonic::Client client;
  client.set_credentials(server.base_url(), "alice", "pw");
  // The newer song's cover is already in memory.
  const std::vector<unsigned char> blue_bytes(blue.begin(), blue.end());
  GdkTexture* blue_tex = radio::ui::CoverLoader::decode(blue_bytes, 56);
  CHECK_TRUE(blue_tex != nullptr);
  radio::ui::CoverLoader::remember("blue-late-test", 56, blue_tex);
  g_object_unref(blue_tex);

  GtkWidget* img = g_object_ref_sink(gtk_image_new());
  // Song A's cover starts downloading, then song B starts (cached cover).
  radio::ui::CoverLoader::load_async(GTK_IMAGE(img), client, "red-late-test", 120, 56);
  CHECK_TRUE(radio::ui::CoverLoader::apply_cached(GTK_IMAGE(img), "blue-late-test", 120, 56));
  CHECK_EQ(red_of(GTK_IMAGE(img)), 0);
  // A's download finishes afterwards: B's cover stays.
  CHECK_TRUE(wait([&] { return requests_for(server, "red-late-test") == 1; }));
  ui::pump_for(300);
  CHECK_EQ(red_of(GTK_IMAGE(img)), 0);

  // A placeholder also cancels a pending download.
  radio::ui::CoverLoader::load_async(GTK_IMAGE(img), client, "red-late-test-2", 120, 56);
  radio::ui::CoverLoader::show_placeholder(GTK_IMAGE(img), "folder-music-symbolic");
  CHECK_TRUE(wait([&] { return requests_for(server, "red-late-test-2") == 1; }));
  ui::pump_for(300);
  CHECK(gtk_image_get_storage_type(GTK_IMAGE(img)) == GTK_IMAGE_ICON_NAME);
  g_object_unref(img);
}

TEST(DjWindowUi, dj_mode_is_off_without_the_flag) {
  ui::NoGtkWarnings no_warnings;
  FakeHttpServer server(navidrome());
  save_config(server.base_url());
  {
    radio::ui::MainWindow window(test_app(), false);  // default: no --dj-mode
    window.present();
    Access a{window};
    CHECK_TRUE(wait([&] { return a.home_loaded(); }));
    CHECK_TRUE(a.dj_button() == nullptr);
    for (GtkWindow* w : ui::toplevels()) {
      CHECK_TRUE(ui::button_with_label(GTK_WIDGET(w), "DJ") == nullptr);
    }
    // Ctrl+D is not taken, and asking for the window opens nothing.
    CHECK_FALSE(a.key(GDK_KEY_d, GDK_CONTROL_MASK));
    a.open_dj_window();
    ui::pump_for(50);
    CHECK_TRUE(a.dj() == nullptr);
    for (GtkWindow* w : ui::toplevels()) {
      const char* title = gtk_window_get_title(w);
      CHECK_FALSE(title && std::string(title) == "DJ Mode");
    }
  }
}

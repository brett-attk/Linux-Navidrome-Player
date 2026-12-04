#include "ui/main_window.hpp"

#include "app_icon.hpp"
#include "ui/connect_dialog.hpp"
#include "ui/cover_loader.hpp"
#include "ui/eq_dialog.hpp"
#include "ui/beat_stage.hpp"
#include "util/log.hpp"
#include "util/main_loop_watchdog.hpp"
#include "util/safe.hpp"
#include "util/scrobble.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <iterator>
#include <memory>
#include <unordered_set>

namespace radio::ui {
namespace {

constexpr std::int64_t kNsPerSec = 1000000000LL;

const char* repeat_label(queue::RepeatMode mode) {
  switch (mode) {
    case queue::RepeatMode::All:
      return "all";
    case queue::RepeatMode::One:
      return "one";
    case queue::RepeatMode::Off:
      return "off";
  }
  return "off";
}

// The system's title-bar button layout (e.g. "icon:minimize,maximize,close")
// without maximize, so mini mode keeps the user's button side and order.
std::string decoration_layout_without_maximize() {
  gchar* layout = nullptr;
  if (GtkSettings* settings = gtk_settings_get_default()) {
    g_object_get(settings, "gtk-decoration-layout", &layout, nullptr);
  }
  const std::string source = layout != nullptr ? layout : ":minimize,close";
  g_free(layout);
  std::string out;
  std::string item;
  auto flush = [&] {
    if (!item.empty() && item != "maximize") {
      if (!out.empty() && out.back() != ':') {
        out += ',';
      }
      out += item;
    }
    item.clear();
  };
  for (const char c : source) {
    if (c == ',' || c == ':') {
      flush();
      if (c == ':') {
        out += ':';
      }
    } else if (c != ' ') {
      item += c;
    }
  }
  flush();
  return out;
}

GtkWidget* make_list_row(const std::string& title, const std::string& subtitle) {
  auto* row = gtk_list_box_row_new();
  auto* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
  gtk_widget_set_margin_top(box, 8);
  gtk_widget_set_margin_bottom(box, 8);
  gtk_widget_set_margin_start(box, 10);
  gtk_widget_set_margin_end(box, 10);
  auto* t = gtk_label_new(title.c_str());
  gtk_widget_set_halign(t, GTK_ALIGN_START);
  gtk_label_set_ellipsize(GTK_LABEL(t), PANGO_ELLIPSIZE_END);
  auto* s = gtk_label_new(subtitle.c_str());
  gtk_widget_set_halign(s, GTK_ALIGN_START);
  gtk_widget_add_css_class(s, "dim-label");
  gtk_label_set_ellipsize(GTK_LABEL(s), PANGO_ELLIPSIZE_END);
  gtk_box_append(GTK_BOX(box), t);
  gtk_box_append(GTK_BOX(box), s);
  gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), box);
  return row;
}

void clear_list(GtkListBox* list) {
  while (auto* child = gtk_widget_get_first_child(GTK_WIDGET(list))) {
    gtk_list_box_remove(list, child);
  }
}

void scroll_list_row_into_view(GtkListBox* list, GtkListBoxRow* row) {
  if (!GTK_IS_LIST_BOX(list) || !GTK_IS_LIST_BOX_ROW(row)) {
    return;
  }
  GtkWidget* scrolled =
      gtk_widget_get_ancestor(GTK_WIDGET(list), GTK_TYPE_SCROLLED_WINDOW);
  if (!scrolled) {
    return;
  }
  GtkAdjustment* vadj =
      gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(scrolled));
  if (!vadj) {
    return;
  }
  graphene_rect_t bounds;
  if (!gtk_widget_compute_bounds(GTK_WIDGET(row), GTK_WIDGET(list), &bounds)) {
    return;
  }
  const double row_top = static_cast<double>(bounds.origin.y);
  const double row_bottom =
      row_top + static_cast<double>(bounds.size.height);
  const double visible_top = gtk_adjustment_get_value(vadj);
  const double page = gtk_adjustment_get_page_size(vadj);
  const double visible_bottom = visible_top + page;
  if (row_top < visible_top) {
    gtk_adjustment_set_value(vadj, row_top);
  } else if (row_bottom > visible_bottom) {
    gtk_adjustment_set_value(vadj, std::max(0.0, row_bottom - page));
  }
}

}  // namespace

MainWindow::MainWindow(AdwApplication* app, bool opengl_home_fx, bool dj_mode)
    : app_(app), opengl_home_fx_(opengl_home_fx), dj_mode_(dj_mode) {
  config_ = ConfigStore::load();
  player_.set_volume(config_.volume);
  player_.set_eq(config_.eq);
  player_.set_crossfade_seconds(config_.crossfade_seconds);
  player_.set_track_started_callback(
      [this](const std::string& tag) { on_track_started(tag); });

  player_.set_state_callback([this](audio::State state) {
    if (!ui_alive_ || !GTK_IS_BUTTON(play_pause_button_)) {
      return;
    }
    const char* icon =
        state == audio::State::Playing ? "media-playback-pause-symbolic"
                                       : "media-playback-start-symbolic";
    gtk_button_set_icon_name(play_pause_button_, icon);
    sync_beat_stage_active();
    if (dj_window_) {
      dj_window_->state_changed();
    }
  });

  player_.set_progress_callback([this](std::int64_t pos, std::int64_t dur) {
    if (!ui_alive_ || seeking_ || dur <= 0) {
      return;
    }
    update_progress_labels(pos, dur);
    if (lyrics_window_) {
      lyrics_window_->set_position_ns(pos, player_.output_latency_ns());
    }
    if (karaoke_overlay_) {
      karaoke_overlay_->set_position_ns(pos, player_.output_latency_ns());
    }
    // Submit once the listen threshold is crossed, even before track end.
    maybe_submit_scrobble(false);
    if (dj_window_) {
      dj_window_->progress(pos, dur);
    }
  });

  lyrics_service_.set_ready_callback(
      [this](const lyrics::LyricsDocument& doc,
             const std::vector<lyrics::LyricsSourceOption>& sources) {
        if (!ui_alive_) {
          return;
        }
        on_lyrics_ready(doc, sources);
      });

  player_.set_eos_callback([this] {
    if (!ui_alive_) {
      return;
    }
    maybe_submit_scrobble(true);
    on_next();
  });

  player_.set_error_callback([this](const std::string& err) {
    radio::util::log_error("playback",
                           std::string{"player error song_id="} +
                               current_song_id_ + " msg=\"" + err + "\"");
    if (!ui_alive_) {
      return;
    }
    set_status("Playback error: " + radio::util::friendly_network_message(err), 5);
  });
}

MainWindow::~MainWindow() {
  // Destroy the window before the C++ side. GTK unrealizes it first, so the
  // OpenGL area frees its resources through a BeatStage that is still alive,
  // and then emits "destroy", which runs on_ui_destroyed() (clears window_).
  if (ui_alive_ && GTK_IS_WINDOW(window_)) {
    gtk_window_destroy(GTK_WINDOW(window_));
  }
  if (ui_alive_) {
    on_ui_destroyed();
  }
}

void MainWindow::present() {
  build_ui();
  if (config_.minimal_player) {
    set_minimal_player(true);
  }
  // Nothing plays yet: start the idle scene if Home shows the stage.
  sync_beat_stage_active();
  gtk_window_present(GTK_WINDOW(window_));
  if (config_.server_url.empty() || config_.username.empty()) {
    show_connect_dialog(true);
  } else {
    connect_with(config_);
  }
}

void MainWindow::clear_container(GtkWidget* box) {
  while (auto* child = gtk_widget_get_first_child(box)) {
    gtk_box_remove(GTK_BOX(box), child);
  }
}

std::vector<subsonic::Artist> MainWindow::artists_from_frequent_albums(
    const std::vector<subsonic::Album>& albums, std::size_t limit) {
  std::vector<subsonic::Artist> out;
  std::unordered_set<std::string> seen;
  for (const auto& album : albums) {
    if (album.artist_id.empty() || !seen.insert(album.artist_id).second) {
      continue;
    }
    subsonic::Artist artist;
    artist.id = album.artist_id;
    artist.name = album.artist.empty() ? "Unknown Artist" : album.artist;
    artist.cover_art = album.cover_art;
    artist.play_count = album.play_count;
    out.push_back(std::move(artist));
    if (out.size() >= limit) {
      break;
    }
  }
  return out;
}

void MainWindow::on_ui_destroyed() {
  if (!ui_alive_) {
    return;
  }
  close_dj_window();
  flush_session_save();
  if (dj_reset_id_) {
    g_source_remove(dj_reset_id_);
    dj_reset_id_ = 0;
  }
  dj_closed_.reset();
  if (karaoke_fullscreen_) {
    leave_karaoke_fullscreen();
  }
  if (karaoke_layout_log_id_) {
    g_source_remove(karaoke_layout_log_id_);
    karaoke_layout_log_id_ = 0;
  }
  ui_alive_ = false;
  ++home_generation_;
  if (status_clear_id_) {
    g_source_remove(status_clear_id_);
    status_clear_id_ = 0;
  }
  if (session_save_id_) {
    g_source_remove(session_save_id_);
    session_save_id_ = 0;
  }
  stop_lyrics_button_pulse();
  stop_beat_stage_timer();
  stop_library_poller();
  close_lyrics_window();
  lyrics_service_.cancel();
  lyrics_service_.set_ready_callback({});
  if (beat_stage_) {
    beat_stage_->detach();
    beat_stage_.reset();
  }
  karaoke_overlay_.reset();
  karaoke_layer_ = nullptr;
  content_stack_ = nullptr;
  try {
    save_playback_session();
  } catch (...) {
  }
  client_.abort_pending();
  player_.set_state_callback({});
  player_.set_progress_callback({});
  player_.set_eos_callback({});
  player_.set_error_callback({});
  player_.set_track_started_callback({});
  player_.stop();

  play_pause_button_ = nullptr;
  seek_scale_ = nullptr;
  time_elapsed_ = nullptr;
  time_total_ = nullptr;
  status_label_ = nullptr;
  server_dot_ = nullptr;
  favorite_button_ = nullptr;
  clear_rating_button_ = nullptr;
  cover_image_ = nullptr;
  now_title_ = nullptr;
  now_subtitle_ = nullptr;
  home_sections_ = nullptr;
  minimal_button_ = nullptr;
  eq_button_ = nullptr;
  lyrics_button_ = nullptr;
  karaoke_button_ = nullptr;
  rating_box_ = nullptr;
  clear_rating_button_ = nullptr;
  volume_box_ = nullptr;
  volume_scale_ = nullptr;
  toolbar_view_ = nullptr;
  header_bar_ = nullptr;
  shell_ = nullptr;
  lyrics_slot_ = nullptr;
  browse_paned_ = nullptr;
  player_bar_ = nullptr;
  rating_buttons_.clear();
  window_ = nullptr;
  if (content_ref_) {
    // Last: finalizes the widget tree now that nothing here points into it.
    GtkWidget* content = content_ref_;
    content_ref_ = nullptr;
    g_object_unref(content);
  }
}

void MainWindow::build_ui() {
  window_ = ADW_APPLICATION_WINDOW(adw_application_window_new(GTK_APPLICATION(app_)));
  gtk_window_set_title(GTK_WINDOW(window_), "Radio Player");
  gtk_window_set_default_size(GTK_WINDOW(window_), 1100, 720);
  radio::apply_window_icon(GTK_WINDOW(window_));
  ui_alive_ = true;
  g_signal_connect_swapped(window_, "destroy",
                           G_CALLBACK(+[](gpointer self) {
                             static_cast<MainWindow*>(self)->on_ui_destroyed();
                           }),
                           this);

  // Shell: main app on the left, optional lyrics drawer on the right with a
  // 10px gap. Opening the drawer grows the window so the main UI keeps its
  // width (Wayland-safe; separate toplevels can't be positioned).
  shell_ = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
  adw_application_window_set_content(window_, shell_);
  content_ref_ = GTK_WIDGET(g_object_ref(shell_));

  toolbar_view_ = ADW_TOOLBAR_VIEW(adw_toolbar_view_new());
  gtk_widget_set_hexpand(GTK_WIDGET(toolbar_view_), TRUE);
  gtk_widget_set_vexpand(GTK_WIDGET(toolbar_view_), TRUE);
  gtk_box_append(GTK_BOX(shell_), GTK_WIDGET(toolbar_view_));

  lyrics_slot_ = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
  gtk_widget_set_margin_start(lyrics_slot_, 10);  // gap from main app
  gtk_widget_set_hexpand(lyrics_slot_, FALSE);
  gtk_widget_set_vexpand(lyrics_slot_, TRUE);
  gtk_widget_set_visible(lyrics_slot_, FALSE);
  gtk_box_append(GTK_BOX(shell_), lyrics_slot_);

  auto* header = adw_header_bar_new();
  header_bar_ = ADW_HEADER_BAR(header);
  adw_toolbar_view_add_top_bar(toolbar_view_, header);

  auto* connect_btn = gtk_button_new();
  {
    auto* content = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    server_dot_ = gtk_drawing_area_new();  // styled entirely by CSS
    gtk_widget_add_css_class(server_dot_, "server-dot");
    gtk_widget_set_valign(server_dot_, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(content), server_dot_);
    gtk_box_append(GTK_BOX(content), gtk_label_new("Server"));
    gtk_button_set_child(GTK_BUTTON(connect_btn), content);
  }
  set_server_connected(false);
  g_signal_connect_swapped(connect_btn, "clicked",
                           G_CALLBACK(+[](gpointer self) {
                             static_cast<MainWindow*>(self)->show_connect_dialog(false);
                           }),
                           this);
  adw_header_bar_pack_start(ADW_HEADER_BAR(header), connect_btn);

  auto* refresh_btn = gtk_button_new_from_icon_name("view-refresh-symbolic");
  gtk_widget_set_tooltip_text(refresh_btn, "Refresh current view from server");
  g_signal_connect_swapped(refresh_btn, "clicked",
                           G_CALLBACK(+[](gpointer self) {
                             static_cast<MainWindow*>(self)->refresh_current_view();
                           }),
                           this);
  adw_header_bar_pack_start(ADW_HEADER_BAR(header), refresh_btn);
  if (dj_mode_) {
    dj_button_ = gtk_button_new_with_label("DJ");
    gtk_widget_set_tooltip_text(dj_button_,
                                "DJ mode: browse, search and arrange the queue (Ctrl+D)");
    g_signal_connect_swapped(dj_button_, "clicked",
                             G_CALLBACK(+[](gpointer self) {
                               static_cast<MainWindow*>(self)->open_dj_window();
                             }),
                             this);
    adw_header_bar_pack_start(ADW_HEADER_BAR(header), dj_button_);
  }

  status_label_ = GTK_LABEL(gtk_label_new(""));
  gtk_widget_add_css_class(GTK_WIDGET(status_label_), "dim-label");
  adw_header_bar_pack_end(ADW_HEADER_BAR(header), GTK_WIDGET(status_label_));

  auto* outer = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
  content_stack_ = GTK_STACK(gtk_stack_new());
  gtk_stack_set_transition_type(content_stack_, GTK_STACK_TRANSITION_TYPE_NONE);
  gtk_widget_set_hexpand(GTK_WIDGET(content_stack_), TRUE);
  gtk_widget_set_vexpand(GTK_WIDGET(content_stack_), TRUE);
  gtk_stack_add_named(content_stack_, outer, "player");

  karaoke_layer_ = gtk_overlay_new();
  gtk_widget_set_hexpand(karaoke_layer_, TRUE);
  gtk_widget_set_vexpand(karaoke_layer_, TRUE);
  gtk_widget_add_css_class(karaoke_layer_, "karaoke-layer");
  karaoke_overlay_ = std::make_unique<KaraokeOverlay>();
  gtk_stack_add_named(content_stack_, karaoke_layer_, "karaoke");
  adw_toolbar_view_set_content(toolbar_view_, GTK_WIDGET(content_stack_));

  browse_paned_ = gtk_paned_new(GTK_ORIENTATION_HORIZONTAL);
  gtk_widget_set_vexpand(browse_paned_, TRUE);
  gtk_box_append(GTK_BOX(outer), browse_paned_);
  auto* paned = browse_paned_;

  auto* left = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
  gtk_widget_set_size_request(left, 260, -1);
  gtk_paned_set_start_child(GTK_PANED(paned), left);
  gtk_paned_set_resize_start_child(GTK_PANED(paned), FALSE);
  // Never squeeze the Home column below its 260px minimum. GtkPaned allows
  // that by default, and right after mini mode (before the paned has a real
  // position) it measured the column at width 0, which GTK warns about.
  gtk_paned_set_shrink_start_child(GTK_PANED(paned), FALSE);

  auto* switcher = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_widget_add_css_class(switcher, "linked");
  gtk_widget_set_margin_top(switcher, 8);
  gtk_widget_set_margin_bottom(switcher, 8);
  gtk_widget_set_margin_start(switcher, 8);
  gtk_widget_set_margin_end(switcher, 8);
  gtk_box_append(GTK_BOX(left), switcher);

  home_btn_ = GTK_TOGGLE_BUTTON(gtk_toggle_button_new_with_label("Home"));
  artists_btn_ = GTK_TOGGLE_BUTTON(gtk_toggle_button_new_with_label("Artists"));
  gtk_toggle_button_set_group(artists_btn_, home_btn_);
  gtk_toggle_button_set_active(home_btn_, TRUE);
  gtk_box_append(GTK_BOX(switcher), GTK_WIDGET(home_btn_));
  gtk_box_append(GTK_BOX(switcher), GTK_WIDGET(artists_btn_));

  browse_stack_ = GTK_STACK(gtk_stack_new());
  gtk_widget_set_vexpand(GTK_WIDGET(browse_stack_), TRUE);
  gtk_box_append(GTK_BOX(left), GTK_WIDGET(browse_stack_));

  beat_stage_ = std::make_unique<BeatStage>();
  beat_stage_->set_renderer_changed_callback([this](bool use_opengl) {
    opengl_home_fx_ = use_opengl;
    util::log_warn("ui", std::string{"Home beat visuals renderer changed to "} +
                             (use_opengl ? "opengl" : "cairo") +
                             "; see category=beat in " + util::log_path());
  });
  if (opengl_home_fx_) {
    util::log_info("ui",
                   "enabling OpenGL Home beat visuals (default) "
                   "log_path=" +
                       util::log_path());
    if (beat_stage_->set_use_opengl(true)) {
      util::log_info("ui",
                     "OpenGL Home beat visuals enable requested ok; watch "
                     "category=beat for realize/first-frame");
    } else {
      opengl_home_fx_ = false;
      util::log_warn(
          "ui",
          "OpenGL Home beat visuals requested but unavailable; using Cairo. "
          "See category=beat errors in " +
              util::log_path());
    }
  } else {
    util::log_info("ui", "Home beat visuals using Cairo (--no-opengl-home-fx)");
  }
  gtk_stack_add_named(browse_stack_, beat_stage_->widget(), "home");

  auto* artist_scroll = gtk_scrolled_window_new();
  artist_list_ = GTK_LIST_BOX(gtk_list_box_new());
  gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(artist_scroll),
                                GTK_WIDGET(artist_list_));
  gtk_stack_add_named(browse_stack_, artist_scroll, "artists");

  g_signal_connect(home_btn_, "toggled",
                   G_CALLBACK(+[](GtkToggleButton* btn, gpointer self) {
                     if (gtk_toggle_button_get_active(btn)) {
                       static_cast<MainWindow*>(self)->set_nav(NavPage::Home);
                     }
                   }),
                   this);
  g_signal_connect(artists_btn_, "toggled",
                   G_CALLBACK(+[](GtkToggleButton* btn, gpointer self) {
                     if (gtk_toggle_button_get_active(btn)) {
                       static_cast<MainWindow*>(self)->set_nav(NavPage::Artists);
                     }
                   }),
                   this);

  g_signal_connect(
      artist_list_, "row-activated",
      G_CALLBACK(+[](GtkListBox*, GtkListBoxRow* row, gpointer self) {
        auto* w = static_cast<MainWindow*>(self);
        const int idx = gtk_list_box_row_get_index(row);
        if (idx >= 0 && idx < static_cast<int>(w->artists_.size())) {
          w->show_artist_albums(w->artists_[static_cast<std::size_t>(idx)]);
        }
      }),
      this);

  main_stack_ = GTK_STACK(gtk_stack_new());
  gtk_paned_set_end_child(GTK_PANED(paned), GTK_WIDGET(main_stack_));

  // Home page
  auto* home_scroll = gtk_scrolled_window_new();
  home_sections_ = GTK_BOX(gtk_box_new(GTK_ORIENTATION_VERTICAL, 18));
  gtk_widget_set_margin_top(GTK_WIDGET(home_sections_), 16);
  gtk_widget_set_margin_bottom(GTK_WIDGET(home_sections_), 16);
  gtk_widget_set_margin_start(GTK_WIDGET(home_sections_), 16);
  gtk_widget_set_margin_end(GTK_WIDGET(home_sections_), 16);
  gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(home_scroll),
                                GTK_WIDGET(home_sections_));
  gtk_stack_add_named(main_stack_, home_scroll, "home");

  // Library page
  auto* right = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
  content_title_ = GTK_LABEL(gtk_label_new("Select an artist or album"));
  gtk_widget_set_halign(GTK_WIDGET(content_title_), GTK_ALIGN_START);
  gtk_widget_add_css_class(GTK_WIDGET(content_title_), "title-2");
  gtk_widget_set_margin_top(GTK_WIDGET(content_title_), 12);
  gtk_widget_set_margin_start(GTK_WIDGET(content_title_), 12);
  gtk_widget_set_margin_end(GTK_WIDGET(content_title_), 12);
  gtk_box_append(GTK_BOX(right), GTK_WIDGET(content_title_));

  song_detail_label_ = GTK_LABEL(gtk_label_new(""));
  gtk_widget_set_halign(GTK_WIDGET(song_detail_label_), GTK_ALIGN_START);
  gtk_label_set_wrap(song_detail_label_, TRUE);
  gtk_widget_add_css_class(GTK_WIDGET(song_detail_label_), "dim-label");
  gtk_widget_set_margin_start(GTK_WIDGET(song_detail_label_), 12);
  gtk_widget_set_margin_end(GTK_WIDGET(song_detail_label_), 12);
  gtk_widget_set_margin_bottom(GTK_WIDGET(song_detail_label_), 8);
  gtk_box_append(GTK_BOX(right), GTK_WIDGET(song_detail_label_));

  auto* content_scroll = gtk_scrolled_window_new();
  gtk_widget_set_vexpand(content_scroll, TRUE);
  gtk_box_append(GTK_BOX(right), content_scroll);
  content_list_ = GTK_LIST_BOX(gtk_list_box_new());
  gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(content_scroll),
                                GTK_WIDGET(content_list_));
  gtk_stack_add_named(main_stack_, right, "library");

  g_signal_connect(
      content_list_, "row-activated",
      G_CALLBACK(+[](GtkListBox*, GtkListBoxRow* row, gpointer self) {
        auto* w = static_cast<MainWindow*>(self);
        const int idx = gtk_list_box_row_get_index(row);
        if (w->content_is_songs_) {
          if (idx >= 0 && idx < static_cast<int>(w->content_songs_.size())) {
            w->update_song_details(
                &w->content_songs_[static_cast<std::size_t>(idx)]);
            w->play_songs(w->content_songs_, static_cast<std::size_t>(idx));
          }
        } else if (idx >= 0 &&
                   idx < static_cast<int>(w->content_albums_.size())) {
          w->show_album_songs(w->content_albums_[static_cast<std::size_t>(idx)]);
        }
      }),
      this);

  g_signal_connect(
      content_list_, "row-selected",
      G_CALLBACK(+[](GtkListBox*, GtkListBoxRow* row, gpointer self) {
        auto* w = static_cast<MainWindow*>(self);
        if (!row || !w->content_is_songs_) {
          return;
        }
        const int idx = gtk_list_box_row_get_index(row);
        if (idx >= 0 && idx < static_cast<int>(w->content_songs_.size())) {
          w->update_song_details(
              &w->content_songs_[static_cast<std::size_t>(idx)]);
        }
      }),
      this);

  // Player bar
  player_bar_ = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
  gtk_widget_add_css_class(player_bar_, "toolbar");
  gtk_widget_set_margin_top(player_bar_, 8);
  gtk_widget_set_margin_bottom(player_bar_, 10);
  gtk_widget_set_margin_start(player_bar_, 12);
  gtk_widget_set_margin_end(player_bar_, 12);
  gtk_box_append(GTK_BOX(outer), player_bar_);

  auto* now_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
  gtk_box_append(GTK_BOX(player_bar_), now_row);

  cover_image_ = GTK_IMAGE(gtk_image_new_from_icon_name("folder-music-symbolic"));
  gtk_image_set_pixel_size(cover_image_, 56);
  gtk_box_append(GTK_BOX(now_row), GTK_WIDGET(cover_image_));

  auto* now_text = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
  gtk_widget_set_hexpand(now_text, TRUE);
  gtk_box_append(GTK_BOX(now_row), now_text);
  now_title_ = GTK_LABEL(gtk_label_new("Nothing playing"));
  gtk_widget_set_halign(GTK_WIDGET(now_title_), GTK_ALIGN_START);
  gtk_label_set_ellipsize(now_title_, PANGO_ELLIPSIZE_END);
  now_subtitle_ = GTK_LABEL(gtk_label_new(""));
  gtk_widget_set_halign(GTK_WIDGET(now_subtitle_), GTK_ALIGN_START);
  gtk_widget_add_css_class(GTK_WIDGET(now_subtitle_), "dim-label");
  gtk_label_set_ellipsize(now_subtitle_, PANGO_ELLIPSIZE_END);
  gtk_box_append(GTK_BOX(now_text), GTK_WIDGET(now_title_));
  gtk_box_append(GTK_BOX(now_text), GTK_WIDGET(now_subtitle_));

  auto* seek_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_box_append(GTK_BOX(player_bar_), seek_row);
  time_elapsed_ = GTK_LABEL(gtk_label_new("0:00"));
  time_total_ = GTK_LABEL(gtk_label_new("0:00"));
  seek_scale_ =
      GTK_SCALE(gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0, 1, 0.001));
  gtk_scale_set_draw_value(seek_scale_, FALSE);
  gtk_widget_set_hexpand(GTK_WIDGET(seek_scale_), TRUE);
  gtk_box_append(GTK_BOX(seek_row), GTK_WIDGET(time_elapsed_));
  gtk_box_append(GTK_BOX(seek_row), GTK_WIDGET(seek_scale_));
  gtk_box_append(GTK_BOX(seek_row), GTK_WIDGET(time_total_));

  g_signal_connect(
      seek_scale_, "change-value",
      G_CALLBACK(+[](GtkRange*, GtkScrollType, gdouble value,
                     gpointer self) -> gboolean {
        auto* w = static_cast<MainWindow*>(self);
        w->seeking_ = true;
        radio::util::log_info(
            "ui", "seek fraction=" + std::to_string(value) +
                      " song_id=" + w->current_song_id_);
        w->player_.seek(value);
        w->seeking_ = false;
        return FALSE;
      }),
      this);

  auto* controls_row = gtk_center_box_new();
  gtk_box_append(GTK_BOX(player_bar_), controls_row);

  minimal_button_ = GTK_TOGGLE_BUTTON(gtk_toggle_button_new());
  gtk_button_set_icon_name(GTK_BUTTON(minimal_button_),
                           "view-restore-symbolic");
  gtk_widget_set_tooltip_text(GTK_WIDGET(minimal_button_),
                              "Minimal player view");
  gtk_widget_add_css_class(GTK_WIDGET(minimal_button_), "circular");
  gtk_widget_set_size_request(GTK_WIDGET(minimal_button_), 44, 44);
  gtk_widget_set_margin_end(GTK_WIDGET(minimal_button_), 8);
  gtk_center_box_set_start_widget(GTK_CENTER_BOX(controls_row),
                                  GTK_WIDGET(minimal_button_));

  auto* controls = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_center_box_set_center_widget(GTK_CENTER_BOX(controls_row), controls);

  shuffle_button_ = GTK_TOGGLE_BUTTON(gtk_toggle_button_new());
  gtk_button_set_icon_name(GTK_BUTTON(shuffle_button_),
                           "media-playlist-shuffle-symbolic");
  gtk_box_append(GTK_BOX(controls), GTK_WIDGET(shuffle_button_));

  auto* prev = gtk_button_new_from_icon_name("media-skip-backward-symbolic");
  play_pause_button_ =
      GTK_BUTTON(gtk_button_new_from_icon_name("media-playback-start-symbolic"));
  auto* next = gtk_button_new_from_icon_name("media-skip-forward-symbolic");
  gtk_box_append(GTK_BOX(controls), prev);
  gtk_box_append(GTK_BOX(controls), GTK_WIDGET(play_pause_button_));
  gtk_box_append(GTK_BOX(controls), next);

  repeat_button_ =
      GTK_BUTTON(gtk_button_new_from_icon_name("media-playlist-repeat-symbolic"));
  gtk_box_append(GTK_BOX(controls), GTK_WIDGET(repeat_button_));

  favorite_button_ = GTK_TOGGLE_BUTTON(gtk_toggle_button_new());
  gtk_button_set_icon_name(GTK_BUTTON(favorite_button_),
                           "non-starred-symbolic");
  gtk_widget_set_tooltip_text(GTK_WIDGET(favorite_button_),
                              "Favorite / unfavorite on server");
  gtk_widget_set_sensitive(GTK_WIDGET(favorite_button_), FALSE);
  gtk_box_append(GTK_BOX(controls), GTK_WIDGET(favorite_button_));

  rating_box_ = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_widget_add_css_class(rating_box_, "linked");
  gtk_widget_set_tooltip_text(rating_box_, "Your rating (saved on Navidrome)");
  gtk_box_append(GTK_BOX(controls), rating_box_);
  rating_buttons_.clear();
  GtkToggleButton* rating_group = nullptr;
  for (int i = 1; i <= 5; ++i) {
    auto* btn = GTK_TOGGLE_BUTTON(gtk_toggle_button_new_with_label(
        std::to_string(i).c_str()));
    if (rating_group) {
      gtk_toggle_button_set_group(btn, rating_group);
    } else {
      rating_group = btn;
    }
    gtk_widget_set_sensitive(GTK_WIDGET(btn), FALSE);
    gtk_box_append(GTK_BOX(rating_box_), GTK_WIDGET(btn));
    rating_buttons_.push_back(btn);
    g_signal_connect(
        btn, "toggled",
        G_CALLBACK(+[](GtkToggleButton* button, gpointer self) {
          auto* w = static_cast<MainWindow*>(self);
          if (w->updating_annotation_ui_ ||
              !gtk_toggle_button_get_active(button)) {
            return;
          }
          const char* label = gtk_button_get_label(GTK_BUTTON(button));
          w->on_set_rating(label ? std::atoi(label) : 0);
        }),
        this);
  }

  clear_rating_button_ = GTK_BUTTON(gtk_button_new_with_label("0"));
  gtk_widget_set_tooltip_text(GTK_WIDGET(clear_rating_button_), "Clear rating");
  gtk_widget_set_sensitive(GTK_WIDGET(clear_rating_button_), FALSE);
  gtk_box_append(GTK_BOX(controls), GTK_WIDGET(clear_rating_button_));
  g_signal_connect_swapped(clear_rating_button_, "clicked",
                           G_CALLBACK(+[](gpointer self) {
                             static_cast<MainWindow*>(self)->on_set_rating(0);
                           }),
                           this);

  volume_box_ = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
  gtk_widget_set_margin_start(volume_box_, 24);
  gtk_box_append(GTK_BOX(controls), volume_box_);
  gtk_box_append(GTK_BOX(volume_box_),
                 gtk_image_new_from_icon_name("audio-volume-high-symbolic"));
  volume_scale_ =
      GTK_SCALE(gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0, 1, 0.01));
  gtk_widget_set_size_request(GTK_WIDGET(volume_scale_), 120, -1);
  gtk_scale_set_draw_value(volume_scale_, FALSE);
  gtk_range_set_value(GTK_RANGE(volume_scale_), config_.volume);
  gtk_box_append(GTK_BOX(volume_box_), GTK_WIDGET(volume_scale_));

  auto* end_controls = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_widget_set_margin_start(end_controls, 8);
  gtk_center_box_set_end_widget(GTK_CENTER_BOX(controls_row), end_controls);

  eq_button_ = GTK_BUTTON(gtk_button_new_with_label("EQ"));
  gtk_widget_set_tooltip_text(GTK_WIDGET(eq_button_), "Open equalizer");
  gtk_widget_add_css_class(GTK_WIDGET(eq_button_), "circular");
  gtk_widget_set_size_request(GTK_WIDGET(eq_button_), 44, 44);
  gtk_box_append(GTK_BOX(end_controls), GTK_WIDGET(eq_button_));
  if (config_.eq.enabled) {
    gtk_widget_add_css_class(GTK_WIDGET(eq_button_), "suggested-action");
  }

  lyrics_button_ = GTK_BUTTON(gtk_button_new_with_label("Aa"));
  gtk_widget_set_tooltip_text(GTK_WIDGET(lyrics_button_), "Show lyrics");
  gtk_widget_add_css_class(GTK_WIDGET(lyrics_button_), "circular");
  gtk_widget_set_size_request(GTK_WIDGET(lyrics_button_), 44, 44);
  gtk_widget_set_sensitive(GTK_WIDGET(lyrics_button_), FALSE);
  gtk_box_append(GTK_BOX(end_controls), GTK_WIDGET(lyrics_button_));

  karaoke_button_ =
      GTK_BUTTON(gtk_button_new_from_icon_name("view-fullscreen-symbolic"));
  gtk_widget_set_tooltip_text(GTK_WIDGET(karaoke_button_), "Karaoke fullscreen");
  gtk_widget_add_css_class(GTK_WIDGET(karaoke_button_), "circular");
  gtk_widget_set_size_request(GTK_WIDGET(karaoke_button_), 44, 44);
  gtk_box_append(GTK_BOX(end_controls), GTK_WIDGET(karaoke_button_));

  auto* css = gtk_css_provider_new();
  gtk_css_provider_load_from_string(
      css,
      ".circular {"
      "  border-radius: 999px;"
      "  min-width: 44px;"
      "  min-height: 44px;"
      "  padding: 0;"
      "  font-weight: 700;"
      "}"
      "@keyframes lyrics-pulse {"
      "  0% { opacity: 1; }"
      "  50% { opacity: 0.55; }"
      "  100% { opacity: 1; }"
      "}"
      ".lyrics-ready {"
      "  animation: lyrics-pulse 1.6s ease-in-out infinite;"
      "}"
      ".beat-stage {"
      "  background-color: #080a14;"
      "  border-radius: 8px;"
      "  margin: 8px;"
      "}"
      ".beat-stage-viewport {"
      "  border-radius: 8px;"
      "  min-height: 120px;"
      "}"
      ".beat-stage-lock {"
      "  color: rgba(230, 235, 245, 0.75);"
      "  -gtk-icon-shadow: 0 1px 2px rgba(0, 0, 0, 0.65);"
      "}"
      ".beat-stage.beat-stage-fill {"
      "  border-radius: 0;"
      "  margin: 0;"
      "}"
      ".beat-stage-fill .beat-stage-viewport {"
      "  border-radius: 0;"
      "}"
      ".karaoke-layer {"
      "  background-color: #080a14;"
      "}"
      ".server-dot {"
      "  min-width: 8px;"
      "  min-height: 8px;"
      "  border-radius: 999px;"
      "  border: 1px solid alpha(currentColor, 0.45);"
      "  background-color: transparent;"
      "}"
      ".server-dot.connected {"
      "  border-color: #2ec27e;"
      "  background-color: #33d17a;"
      "}");
  gtk_style_context_add_provider_for_display(
      gdk_display_get_default(), GTK_STYLE_PROVIDER(css),
      GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
  g_object_unref(css);

  g_signal_connect_swapped(eq_button_, "clicked",
                           G_CALLBACK(+[](gpointer self) {
                             static_cast<MainWindow*>(self)->on_open_eq();
                           }),
                           this);
  g_signal_connect_swapped(lyrics_button_, "clicked",
                           G_CALLBACK(+[](gpointer self) {
                             static_cast<MainWindow*>(self)->on_toggle_lyrics();
                           }),
                           this);
  g_signal_connect_swapped(karaoke_button_, "clicked",
                           G_CALLBACK(+[](gpointer self) {
                             static_cast<MainWindow*>(self)
                                 ->on_toggle_karaoke_fullscreen();
                           }),
                           this);
  g_signal_connect(
      window_, "notify::fullscreened",
      G_CALLBACK(+[](GObject*, GParamSpec*, gpointer self) {
        auto* w = static_cast<MainWindow*>(self);
        if (!w->ui_alive_ || w->leaving_karaoke_) {
          return;
        }
        if (!w->karaoke_fullscreen_) {
          // Mini mode never goes fullscreen, whatever asked for it
          // (compositor shortcut, window menu).
          if (w->minimal_player_ && GTK_IS_WINDOW(w->window_) &&
              gtk_window_is_fullscreen(GTK_WINDOW(w->window_))) {
            util::log_info("ui", "fullscreen refused in minimal mode");
            gtk_window_unfullscreen(GTK_WINDOW(w->window_));
          }
          return;
        }
        if (GTK_IS_WINDOW(w->window_) &&
            !gtk_window_is_fullscreen(GTK_WINDOW(w->window_))) {
          w->leave_karaoke_fullscreen();
        }
      }),
      this);
  g_signal_connect(
      window_, "notify::maximized",
      G_CALLBACK(+[](GObject*, GParamSpec*, gpointer self) {
        auto* w = static_cast<MainWindow*>(self);
        // Mini mode has no maximize button; also undo title-bar
        // double-click and compositor shortcuts.
        if (w->ui_alive_ && w->minimal_player_ && GTK_IS_WINDOW(w->window_) &&
            gtk_window_is_maximized(GTK_WINDOW(w->window_))) {
          util::log_info("ui", "maximize refused in minimal mode");
          gtk_window_unmaximize(GTK_WINDOW(w->window_));
        }
      }),
      this);
  g_signal_connect_swapped(minimal_button_, "toggled",
                           G_CALLBACK(+[](gpointer self) {
                             static_cast<MainWindow*>(self)
                                 ->on_toggle_minimal_player();
                           }),
                           this);

  g_signal_connect_swapped(prev, "clicked",
                           G_CALLBACK(+[](gpointer s) {
                             static_cast<MainWindow*>(s)->on_prev();
                           }),
                           this);
  g_signal_connect_swapped(play_pause_button_, "clicked",
                           G_CALLBACK(+[](gpointer s) {
                             static_cast<MainWindow*>(s)->on_play_pause();
                           }),
                           this);
  g_signal_connect_swapped(next, "clicked",
                           G_CALLBACK(+[](gpointer s) {
                             static_cast<MainWindow*>(s)->on_next();
                           }),
                           this);
  g_signal_connect_swapped(shuffle_button_, "toggled",
                           G_CALLBACK(+[](gpointer s) {
                             static_cast<MainWindow*>(s)->on_shuffle();
                           }),
                           this);
  g_signal_connect_swapped(repeat_button_, "clicked",
                           G_CALLBACK(+[](gpointer s) {
                             static_cast<MainWindow*>(s)->on_repeat();
                           }),
                           this);
  g_signal_connect(
      favorite_button_, "toggled",
      G_CALLBACK(+[](GtkToggleButton*, gpointer self) {
        auto* w = static_cast<MainWindow*>(self);
        if (!w->updating_annotation_ui_) {
          w->on_toggle_favorite();
        }
      }),
      this);
  g_signal_connect(
      volume_scale_, "value-changed",
      G_CALLBACK(+[](GtkRange* range, gpointer self) {
        auto* w = static_cast<MainWindow*>(self);
        const double vol = gtk_range_get_value(range);
        w->player_.set_volume(vol);
        w->config_.volume = vol;
        radio::util::log_info("ui", "volume=" + std::to_string(vol));
        ConfigStore::save(w->config_);
      }),
      this);

  set_nav(NavPage::Home);
  install_shortcuts();

  session_save_id_ = g_timeout_add_seconds(
      5,
      +[](gpointer self) -> gboolean {
        auto* w = static_cast<MainWindow*>(self);
        if (!w->ui_alive_) {
          w->session_save_id_ = 0;
          return G_SOURCE_REMOVE;
        }
        if (w->player_.state() != audio::State::Stopped &&
            w->queue_.current()) {
          w->save_playback_session();
        }
        return G_SOURCE_CONTINUE;
      },
      this);
}

void MainWindow::set_nav(NavPage page) {
  current_nav_ = page;
  switch (page) {
    case NavPage::Home:
      gtk_stack_set_visible_child_name(browse_stack_, "home");
      gtk_stack_set_visible_child_name(main_stack_, "home");
      load_home();
      break;
    case NavPage::Artists:
      gtk_stack_set_visible_child_name(browse_stack_, "artists");
      gtk_stack_set_visible_child_name(main_stack_, "library");
      // Always re-fetch so newly scanned library content shows up.
      load_artists();
      break;
  }
  sync_beat_stage_active();
}

void MainWindow::refresh_current_view() {
  switch (current_nav_) {
    case NavPage::Home:
      load_home();
      break;
    case NavPage::Artists:
      load_artists();
      break;
  }
}

GtkWidget* MainWindow::make_home_section(const char* title, GtkWidget* row) {
  auto* section = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
  auto* label = gtk_label_new(title);
  gtk_widget_set_halign(label, GTK_ALIGN_START);
  gtk_widget_add_css_class(label, "title-3");
  gtk_box_append(GTK_BOX(section), label);

  auto* scroll = gtk_scrolled_window_new();
  gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll),
                                 GTK_POLICY_AUTOMATIC, GTK_POLICY_NEVER);
  gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), row);
  gtk_widget_set_size_request(scroll, -1, 170);
  gtk_box_append(GTK_BOX(section), scroll);
  return section;
}

void MainWindow::load_tile_cover(GtkImage* image, const std::string& cover_id) {
  CoverLoader::load(image, client_, cover_id, 120, 96);
}

GtkWidget* MainWindow::make_album_tile(const subsonic::Album& album) {
  auto* button = gtk_button_new();
  gtk_widget_set_size_request(button, 120, -1);
  auto* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
  auto* image = GTK_IMAGE(gtk_image_new());
  gtk_image_set_pixel_size(image, 96);
  if (!CoverLoader::apply_cached(image, album.cover_art, 120, 96)) {
    gtk_image_set_from_icon_name(image, "media-optical-cd-audio-symbolic");
    CoverLoader::load_async(image, client_, album.cover_art, 120, 96);
  }
  gtk_box_append(GTK_BOX(box), GTK_WIDGET(image));
  auto* title =
      gtk_label_new(annotate_title(album.name, album.annotations).c_str());
  gtk_label_set_ellipsize(GTK_LABEL(title), PANGO_ELLIPSIZE_END);
  gtk_label_set_width_chars(GTK_LABEL(title), 14);
  gtk_label_set_max_width_chars(GTK_LABEL(title), 14);
  std::string sub = album.artist;
  const auto badge = format_annotations(album.annotations);
  if (!badge.empty()) {
    sub += " · " + badge;
  }
  auto* subtitle = gtk_label_new(sub.c_str());
  gtk_widget_add_css_class(subtitle, "dim-label");
  gtk_label_set_ellipsize(GTK_LABEL(subtitle), PANGO_ELLIPSIZE_END);
  gtk_label_set_width_chars(GTK_LABEL(subtitle), 14);
  gtk_box_append(GTK_BOX(box), title);
  gtk_box_append(GTK_BOX(box), subtitle);
  gtk_button_set_child(GTK_BUTTON(button), box);

  // GTK signal handlers are C function pointers, so they cannot capture locals.
  // Heap-allocate (window*, album*) and free it in the GClosure notify below.
  auto* album_copy = new subsonic::Album(album);
  auto album_clicked = +[](GtkButton*, gpointer data) {
    auto* payload =
        static_cast<std::pair<MainWindow*, subsonic::Album*>*>(data);
    payload->first->show_album_songs(*payload->second);
    gtk_toggle_button_set_active(payload->first->artists_btn_, TRUE);
    gtk_stack_set_visible_child_name(payload->first->main_stack_, "library");
    gtk_stack_set_visible_child_name(payload->first->browse_stack_, "artists");
  };
  auto album_destroy = +[](gpointer data, GClosure*) {
    auto* payload =
        static_cast<std::pair<MainWindow*, subsonic::Album*>*>(data);
    delete payload->second;
    delete payload;
  };
  g_signal_connect_data(button, "clicked", G_CALLBACK(album_clicked),
                        new std::pair<MainWindow*, subsonic::Album*>(this,
                                                                    album_copy),
                        album_destroy, static_cast<GConnectFlags>(0));
  return button;
}

GtkWidget* MainWindow::make_artist_tile(const subsonic::Artist& artist) {
  auto* button = gtk_button_new();
  gtk_widget_set_size_request(button, 120, -1);
  auto* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
  auto* image = GTK_IMAGE(gtk_image_new());
  gtk_image_set_pixel_size(image, 96);
  if (!CoverLoader::apply_cached(image, artist.cover_art, 120, 96)) {
    gtk_image_set_from_icon_name(image, "avatar-default-symbolic");
    CoverLoader::load_async(image, client_, artist.cover_art, 120, 96);
  }
  gtk_box_append(GTK_BOX(box), GTK_WIDGET(image));
  auto* title =
      gtk_label_new(annotate_title(artist.name, artist.annotations).c_str());
  gtk_label_set_ellipsize(GTK_LABEL(title), PANGO_ELLIPSIZE_END);
  gtk_label_set_width_chars(GTK_LABEL(title), 14);
  gtk_box_append(GTK_BOX(box), title);
  const auto badge = format_annotations(artist.annotations);
  if (!badge.empty()) {
    auto* subtitle = gtk_label_new(badge.c_str());
    gtk_widget_add_css_class(subtitle, "dim-label");
    gtk_label_set_ellipsize(GTK_LABEL(subtitle), PANGO_ELLIPSIZE_END);
    gtk_box_append(GTK_BOX(box), subtitle);
  }
  gtk_button_set_child(GTK_BUTTON(button), box);

  auto* artist_copy = new subsonic::Artist(artist);
  auto artist_clicked = +[](GtkButton*, gpointer data) {
    auto* payload =
        static_cast<std::pair<MainWindow*, subsonic::Artist*>*>(data);
    payload->first->show_artist_albums(*payload->second);
    gtk_toggle_button_set_active(payload->first->home_btn_, FALSE);
    gtk_toggle_button_set_active(payload->first->artists_btn_, TRUE);
    gtk_stack_set_visible_child_name(payload->first->main_stack_, "library");
    gtk_stack_set_visible_child_name(payload->first->browse_stack_, "artists");
  };
  auto artist_destroy = +[](gpointer data, GClosure*) {
    auto* payload =
        static_cast<std::pair<MainWindow*, subsonic::Artist*>*>(data);
    delete payload->second;
    delete payload;
  };
  g_signal_connect_data(
      button, "clicked", G_CALLBACK(artist_clicked),
      new std::pair<MainWindow*, subsonic::Artist*>(this, artist_copy),
      artist_destroy, static_cast<GConnectFlags>(0));
  return button;
}

GtkWidget* MainWindow::make_song_tile(const subsonic::Song& song,
                                      const std::vector<subsonic::Song>& context,
                                      std::size_t index) {
  auto* button = gtk_button_new();
  gtk_widget_set_size_request(button, 120, -1);
  auto* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
  auto* image = GTK_IMAGE(gtk_image_new());
  gtk_image_set_pixel_size(image, 96);
  if (!CoverLoader::apply_cached(image, song.cover_art, 120, 96)) {
    gtk_image_set_from_icon_name(image, "audio-x-generic-symbolic");
    CoverLoader::load_async(image, client_, song.cover_art, 120, 96);
  }
  gtk_box_append(GTK_BOX(box), GTK_WIDGET(image));
  auto* title =
      gtk_label_new(annotate_title(song.title, song.annotations).c_str());
  gtk_label_set_ellipsize(GTK_LABEL(title), PANGO_ELLIPSIZE_END);
  gtk_label_set_width_chars(GTK_LABEL(title), 14);
  std::string sub = song.artist;
  const auto badge = format_annotations(song.annotations);
  if (!badge.empty()) {
    sub += " · " + badge;
  }
  auto* subtitle = gtk_label_new(sub.c_str());
  gtk_widget_add_css_class(subtitle, "dim-label");
  gtk_label_set_ellipsize(GTK_LABEL(subtitle), PANGO_ELLIPSIZE_END);
  gtk_box_append(GTK_BOX(box), title);
  gtk_box_append(GTK_BOX(box), subtitle);
  gtk_button_set_child(GTK_BUTTON(button), box);

  struct SongPayload {
    MainWindow* window;
    std::vector<subsonic::Song> songs;
    std::size_t index;
  };
  auto* payload = new SongPayload{this, context, index};
  auto song_clicked = +[](GtkButton*, gpointer data) {
    auto* p = static_cast<SongPayload*>(data);
    p->window->play_songs(p->songs, p->index);
  };
  auto song_destroy = +[](gpointer data, GClosure*) {
    delete static_cast<SongPayload*>(data);
  };
  g_signal_connect_data(button, "clicked", G_CALLBACK(song_clicked), payload,
                        song_destroy, static_cast<GConnectFlags>(0));
  return button;
}

void MainWindow::load_home() {
  if (!ui_alive_ || !home_sections_) {
    return;
  }
  if (!client_.configured()) {
    clear_container(GTK_WIDGET(home_sections_));
    auto* hint = gtk_label_new("Connect to a Navidrome server to load Home.");
    gtk_widget_add_css_class(hint, "dim-label");
    gtk_widget_set_halign(hint, GTK_ALIGN_START);
    gtk_box_append(home_sections_, hint);
    return;
  }

  set_status("Loading Home from server…", 0);
  // Bump generation so in-flight replies from a previous refresh are ignored.
  ++home_generation_;
  const int generation = home_generation_;
  home_loads_pending_ = 6;  // recent/frequent/newest/highest/starred/random
  home_recent_.clear();
  home_frequent_.clear();
  home_newest_.clear();
  home_highest_.clear();
  home_top_artists_.clear();
  home_starred_artists_.clear();
  home_starred_albums_.clear();
  home_starred_songs_.clear();
  home_random_songs_.clear();

  // Shared by all six Home requests: rebuild the UI only after the last reply
  // for *this* generation arrives. Captures `this` + generation by value.
  auto finish_one = [this, generation] {
    if (!ui_alive_ || generation != home_generation_ || !home_sections_) {
      return;
    }
    if (--home_loads_pending_ > 0) {
      return;  // still waiting on sibling requests
    }
    rebuild_home_sections();
    set_status("Home updated from server");
  };

  client_.get_album_list(
      "recent", 20, 0,
      [this, generation, finish_one](std::vector<subsonic::Album> albums,
                                     std::optional<subsonic::ClientError> err) {
        if (!ui_alive_) {
          return;
        }
        if (generation == home_generation_ && !err) {
          home_recent_ = std::move(albums);
        } else if (generation == home_generation_ && err &&
                   radio::util::looks_like_network_error(err->message)) {
          set_status(radio::util::friendly_network_message(err->message), 5);
        }
        finish_one();
      });

  client_.get_album_list(
      "frequent", 30, 0,
      [this, generation, finish_one](std::vector<subsonic::Album> albums,
                                     std::optional<subsonic::ClientError> err) {
        if (!ui_alive_) {
          return;
        }
        if (generation == home_generation_ && !err) {
          home_frequent_ = std::move(albums);
          home_top_artists_ =
              artists_from_frequent_albums(home_frequent_, 20);
        }
        finish_one();
      });

  client_.get_album_list(
      "newest", 20, 0,
      [this, generation, finish_one](std::vector<subsonic::Album> albums,
                                     std::optional<subsonic::ClientError> err) {
        if (!ui_alive_) {
          return;
        }
        if (generation == home_generation_ && !err) {
          home_newest_ = std::move(albums);
        }
        finish_one();
      });

  client_.get_album_list(
      "highest", 20, 0,
      [this, generation, finish_one](std::vector<subsonic::Album> albums,
                                     std::optional<subsonic::ClientError> err) {
        if (!ui_alive_) {
          return;
        }
        if (generation == home_generation_ && !err) {
          home_highest_ = std::move(albums);
        }
        finish_one();
      });

  client_.get_starred(
      [this, generation, finish_one](subsonic::Starred starred,
                                     std::optional<subsonic::ClientError> err) {
        if (!ui_alive_) {
          return;
        }
        if (generation == home_generation_ && !err) {
          home_starred_artists_ = std::move(starred.artists);
          home_starred_albums_ = std::move(starred.albums);
          home_starred_songs_ = std::move(starred.songs);
          if (home_starred_songs_.size() > 20) {
            home_starred_songs_.resize(20);
          }
        }
        finish_one();
      });

  client_.get_random_songs(
      20,
      [this, generation, finish_one](std::vector<subsonic::Song> songs,
                                     std::optional<subsonic::ClientError> err) {
        if (!ui_alive_) {
          return;
        }
        if (generation == home_generation_ && !err) {
          home_random_songs_ = std::move(songs);
        }
        finish_one();
      });
}

void MainWindow::rebuild_home_sections() {
  if (!ui_alive_ || !home_sections_) {
    return;
  }
  clear_container(GTK_WIDGET(home_sections_));

  auto add_album_row = [this](const char* title,
                              const std::vector<subsonic::Album>& albums) {
    if (albums.empty()) {
      return;
    }
    auto* row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    for (const auto& album : albums) {
      gtk_box_append(GTK_BOX(row), make_album_tile(album));
    }
    gtk_box_append(home_sections_, make_home_section(title, row));
  };
  auto add_artist_row = [this](const char* title,
                               const std::vector<subsonic::Artist>& artists) {
    if (artists.empty()) {
      return;
    }
    auto* row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    for (const auto& artist : artists) {
      gtk_box_append(GTK_BOX(row), make_artist_tile(artist));
    }
    gtk_box_append(home_sections_, make_home_section(title, row));
  };
  auto add_song_row = [this](const char* title,
                             const std::vector<subsonic::Song>& songs) {
    if (songs.empty()) {
      return;
    }
    auto* row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    for (std::size_t i = 0; i < songs.size(); ++i) {
      gtk_box_append(GTK_BOX(row), make_song_tile(songs[i], songs, i));
    }
    gtk_box_append(home_sections_, make_home_section(title, row));
  };

  add_album_row("Recently Played", home_recent_);
  add_album_row("Most Played Albums", home_frequent_);
  add_artist_row("Top Artists", home_top_artists_);
  add_album_row("Recently Added", home_newest_);
  add_album_row("Highest Rated", home_highest_);
  add_artist_row("Favorite Artists", home_starred_artists_);
  add_album_row("Favorite Albums", home_starred_albums_);
  add_song_row("Favorite Songs", home_starred_songs_);
  add_song_row("Discover", home_random_songs_);
}

void MainWindow::show_connect_dialog(bool force) {
  (void)force;
  auto* dlg = new ConnectDialog(GTK_WINDOW(window_), config_);
  dlg->present([this, dlg](std::optional<ConnectResult> result) {
    std::unique_ptr<ConnectDialog> guard(dlg);
    if (!result) {
      return;
    }
    config_.server_url = result->server_url;
    config_.username = result->username;
    config_.password = result->password;
    ConfigStore::save(config_);
    connect_with(config_);
  });
}

void MainWindow::connect_with(const AppConfig& cfg) {
  if (cfg.server_url.empty() || cfg.username.empty()) {
    util::log_warn("ui", "connect missing server_url or username");
    set_status("Server URL and username are required", 5);
    show_connect_dialog(true);
    return;
  }
  util::log_info("ui", "connecting host=" + cfg.server_url +
                           " user=" + cfg.username);
  set_status("Connecting…", 0);
  set_server_connected(false);
  client_.set_credentials(cfg.server_url, cfg.username, cfg.password);
  // set_credentials aborts in-flight calls, and their callbacks still run
  // (with "Operation was cancelled"). Only this connect's ping may act.
  const unsigned generation = ++connect_generation_;
  start_library_poller();
  client_.ping([this, generation](std::optional<subsonic::ClientError> err) {
    if (!ui_alive_ || generation != connect_generation_) {
      return;
    }
    set_server_connected(!err);
    if (err) {
      // Home and artists were requested alongside the ping; drop whatever
      // they still deliver from a server we could not connect to.
      ++home_generation_;
      ++artists_load_generation_;
      util::log_error("ui", "connect failed code=" +
                                std::to_string(err->code) + " msg=\"" +
                                err->message + "\"");
      set_status("Connect failed: " +
                     radio::util::friendly_network_message(err->message),
                 5);
      show_connect_dialog(true);
      return;
    }
    util::log_info("ui", "connected host=" + client_.base_url());
    set_status("Connected to " + client_.base_url());
    restore_playback_session();
  });
  // Not gated on the ping: a slow ping no longer delays Home and the artist
  // list. The session shares connections, so this costs no extra handshake.
  load_home();
  load_artists();
}

void MainWindow::set_server_connected(bool connected) {
  if (server_dot_ == nullptr) {
    return;
  }
  if (connected) {
    gtk_widget_add_css_class(server_dot_, "connected");
  } else {
    gtk_widget_remove_css_class(server_dot_, "connected");
  }
  gtk_widget_set_tooltip_text(
      gtk_widget_get_parent(gtk_widget_get_parent(server_dot_)),
      connected ? ("Connected to " + client_.base_url()).c_str()
                : "Not connected to a server");
}

void MainWindow::start_library_poller() {
  // First background pass ~45s after connect; then every 3 minutes.
  library_poller_.set_interval(std::chrono::seconds(180));
  library_poller_.set_update_callback(
      [this](subsonic::LibrarySnapshot snapshot) {
        on_library_snapshot(std::move(snapshot));
      });
  library_poller_.set_credentials(config_.server_url, config_.username,
                                  config_.password);
  library_poller_.start();
}

void MainWindow::stop_library_poller() {
  library_poller_.set_update_callback({});
  library_poller_.clear_credentials();
  library_poller_.stop();
}

void MainWindow::populate_artist_list() {
  if (!GTK_IS_LIST_BOX(artist_list_)) {
    return;
  }
  clear_list(artist_list_);
  for (const auto& a : artists_) {
    std::string sub = std::to_string(a.album_count) +
                      (a.album_count == 1 ? " album" : " albums");
    const auto badge = format_annotations(a.annotations);
    if (!badge.empty()) {
      sub += " · " + badge;
    }
    gtk_list_box_append(
        artist_list_,
        make_list_row(annotate_title(a.name, a.annotations), sub));
  }
}

void MainWindow::on_library_snapshot(subsonic::LibrarySnapshot snapshot) {
  if (!ui_alive_ || !snapshot.ok) {
    return;
  }

  util::log_info("library",
                 "snapshot applied artists=" +
                     std::to_string(snapshot.artists.size()) + " recent=" +
                     std::to_string(snapshot.home_recent.size()) +
                     " starred_songs=" +
                     std::to_string(snapshot.home_starred.songs.size()) +
                     " random=" +
                     std::to_string(snapshot.home_random_songs.size()));

  // Apply on the main thread only. Never touch the player or abort UI HTTP.
  const bool artists_changed =
      !subsonic::library_artists_equivalent(artists_, snapshot.artists);
  if (dj_window_ && artists_changed) {
    dj_window_->library_changed();
  }

  auto starred_songs = snapshot.home_starred.songs;
  if (starred_songs.size() > 20) {
    starred_songs.resize(20);
  }
  const bool home_changed =
      !subsonic::library_albums_equivalent(home_recent_, snapshot.home_recent) ||
      !subsonic::library_albums_equivalent(home_frequent_,
                                          snapshot.home_frequent) ||
      !subsonic::library_albums_equivalent(home_newest_, snapshot.home_newest) ||
      !subsonic::library_albums_equivalent(home_highest_,
                                          snapshot.home_highest) ||
      !subsonic::library_artists_equivalent(home_starred_artists_,
                                           snapshot.home_starred.artists) ||
      !subsonic::library_albums_equivalent(home_starred_albums_,
                                          snapshot.home_starred.albums) ||
      !subsonic::library_songs_equivalent(home_starred_songs_, starred_songs) ||
      !subsonic::library_songs_equivalent(home_random_songs_,
                                         snapshot.home_random_songs);

  if (!artists_changed && !home_changed) {
    return;
  }

  if (artists_changed) {
    ++artists_load_generation_;
    artists_ = std::move(snapshot.artists);
    populate_artist_list();
  }

  if (home_changed) {
    // Invalidate any in-flight interactive Home load so it cannot overwrite
    // this fresher background snapshot.
    ++home_generation_;
    home_loads_pending_ = 0;
    home_recent_ = std::move(snapshot.home_recent);
    home_frequent_ = std::move(snapshot.home_frequent);
    home_newest_ = std::move(snapshot.home_newest);
    home_highest_ = std::move(snapshot.home_highest);
    home_top_artists_ = artists_from_frequent_albums(home_frequent_, 20);
    home_starred_artists_ = std::move(snapshot.home_starred.artists);
    home_starred_albums_ = std::move(snapshot.home_starred.albums);
    home_starred_songs_ = std::move(starred_songs);
    home_random_songs_ = std::move(snapshot.home_random_songs);
    if (current_nav_ == NavPage::Home && !minimal_player_) {
      rebuild_home_sections();
      set_status("Home updated from server", 3);
    }
  } else if (current_nav_ == NavPage::Artists && artists_changed) {
    set_status(std::to_string(artists_.size()) + " artists (updated)", 3);
  }
}

void MainWindow::load_artists() {
  if (!client_.configured()) {
    set_status("Not connected to a server", 5);
    return;
  }
  const unsigned generation = ++artists_load_generation_;
  set_status("Loading artists…", 0);
  client_.get_artists([this, generation](std::vector<subsonic::Artist> artists,
                                         std::optional<subsonic::ClientError> err) {
    if (!ui_alive_ || generation != artists_load_generation_) {
      return;
    }
    if (err) {
      set_status(radio::util::friendly_network_message(err->message), 5);
      return;
    }
    artists_ = std::move(artists);
    populate_artist_list();
    set_status(std::to_string(artists_.size()) + " artists");
  });
}

void MainWindow::show_artist_albums(const subsonic::Artist& artist) {
  if (!ui_alive_ || artist.id.empty()) {
    return;
  }
  gtk_stack_set_visible_child_name(main_stack_, "library");
  set_status("Loading albums for " + artist.name + "…", 0);
  client_.get_artist_albums(
      artist.id,
      [this, name = artist.name](std::vector<subsonic::Album> albums,
                                 std::optional<subsonic::ClientError> err) {
        if (!ui_alive_) {
          return;
        }
        if (err) {
          set_status(radio::util::friendly_network_message(err->message), 5);
          return;
        }
        content_is_songs_ = false;
        content_albums_ = std::move(albums);
        content_songs_.clear();
        clear_list(content_list_);
        gtk_label_set_text(content_title_, name.c_str());
        gtk_label_set_text(song_detail_label_, "Select an album");
        for (const auto& a : content_albums_) {
          std::string sub = a.artist;
          if (a.year > 0) {
            sub += " · " + std::to_string(a.year);
          }
          const auto badge = format_annotations(a.annotations);
          if (!badge.empty()) {
            sub += " · " + badge;
          }
          gtk_list_box_append(
              content_list_,
              make_list_row(annotate_title(a.name, a.annotations), sub));
        }
        set_status(std::to_string(content_albums_.size()) + " albums");
      });
}

void MainWindow::show_album_songs(const subsonic::Album& album) {
  if (!ui_alive_ || album.id.empty()) {
    return;
  }
  gtk_stack_set_visible_child_name(main_stack_, "library");
  set_status("Loading songs…", 0);
  client_.get_album_songs(
      album.id,
      [this, album](std::vector<subsonic::Song> songs,
                    std::optional<subsonic::ClientError> err) {
        if (!ui_alive_) {
          return;
        }
        if (err) {
          set_status(radio::util::friendly_network_message(err->message), 5);
          return;
        }
        content_is_songs_ = true;
        content_songs_ = std::move(songs);
        content_albums_.clear();
        clear_list(content_list_);
        gtk_label_set_text(content_title_, album.name.c_str());
        gtk_label_set_text(song_detail_label_,
                           (album.artist + " · " +
                            std::to_string(content_songs_.size()) + " tracks")
                               .c_str());
        for (const auto& s : content_songs_) {
          gtk_list_box_append(content_list_,
                              make_list_row(song_list_title(s),
                                            song_list_subtitle(s)));
        }
        set_status(std::to_string(content_songs_.size()) + " songs");
        // Layout may not be ready yet; select/scroll on the next idle.
        g_idle_add_full(
            G_PRIORITY_DEFAULT_IDLE,
            +[](gpointer self) -> gboolean {
              auto* w = static_cast<MainWindow*>(self);
              if (w->ui_alive_) {
                w->sync_playing_song_list_selection();
              }
              return G_SOURCE_REMOVE;
            },
            this, nullptr);
      });
}

void MainWindow::update_song_details(const subsonic::Song* song) {
  if (!song) {
    has_selected_song_ = false;
    gtk_label_set_text(song_detail_label_, "");
    return;
  }
  selected_song_ = *song;
  has_selected_song_ = true;
  std::string detail = annotate_title(song->title, song->annotations);
  detail += " — " + song->artist;
  if (!song->album.empty()) {
    detail += " · " + song->album;
  }
  detail += " · " + format_time(song->duration);
  if (song->year > 0) {
    detail += " · " + std::to_string(song->year);
  }
  if (!song->genre.empty()) {
    detail += " · " + song->genre;
  }
  if (song->bit_rate > 0) {
    detail += " · " + std::to_string(song->bit_rate) + " kbps";
  }
  if (song->play_count > 0) {
    detail += " · " + std::to_string(song->play_count) + " plays";
  }
  const auto badge = format_annotations(song->annotations);
  if (!badge.empty()) {
    detail += " · " + badge;
  }
  if (song->annotations.average_rating > 0.0 &&
      song->annotations.user_rating == 0) {
    detail +=
        " · community " +
        format_rating_stars(
            static_cast<int>(std::lround(song->annotations.average_rating)));
  }
  if (!song->suffix.empty()) {
    detail += " · " + song->suffix;
  }
  if (GTK_IS_LABEL(song_detail_label_)) {
    gtk_label_set_text(song_detail_label_, detail.c_str());
  }
}

void MainWindow::sync_playing_annotation_controls() {
  if (const auto* song = queue_.current()) {
    sync_annotation_controls(song->annotations, true);
  } else {
    sync_annotation_controls({}, false);
  }
}

void MainWindow::sync_playing_song_list_selection() {
  if (!ui_alive_ || !content_is_songs_ || !GTK_IS_LIST_BOX(content_list_)) {
    return;
  }
  const auto* song = queue_.current();
  if (!song || song->id.empty()) {
    return;
  }

  int match = -1;
  for (std::size_t i = 0; i < content_songs_.size(); ++i) {
    if (content_songs_[i].id == song->id) {
      match = static_cast<int>(i);
      break;
    }
  }
  if (match < 0) {
    return;
  }

  GtkListBoxRow* row =
      gtk_list_box_get_row_at_index(content_list_, match);
  if (!row) {
    return;
  }
  if (gtk_list_box_get_selected_row(content_list_) != row) {
    gtk_list_box_select_row(content_list_, row);
  }
  scroll_list_row_into_view(content_list_, row);
}

void MainWindow::sync_annotation_controls(
    const subsonic::Annotations& annotations, bool enabled) {
  if (!GTK_IS_TOGGLE_BUTTON(favorite_button_) ||
      !GTK_IS_BUTTON(clear_rating_button_)) {
    return;
  }
  updating_annotation_ui_ = true;
  gtk_widget_set_sensitive(GTK_WIDGET(favorite_button_), enabled);
  gtk_widget_set_sensitive(GTK_WIDGET(clear_rating_button_), enabled);
  gtk_toggle_button_set_active(favorite_button_, annotations.starred);
  gtk_button_set_icon_name(GTK_BUTTON(favorite_button_),
                           annotations.starred ? "starred-symbolic"
                                               : "non-starred-symbolic");
  const int rating = annotations.user_rating;
  for (std::size_t i = 0; i < rating_buttons_.size(); ++i) {
    auto* btn = rating_buttons_[i];
    if (!GTK_IS_TOGGLE_BUTTON(btn)) {
      continue;
    }
    const int value = static_cast<int>(i) + 1;
    gtk_widget_set_sensitive(GTK_WIDGET(btn), enabled);
    // Highlight only 1–5; rating 0 means none selected.
    const bool selected = rating >= 1 && rating <= 5 && rating == value;
    gtk_toggle_button_set_active(btn, selected);
    if (selected) {
      gtk_widget_add_css_class(GTK_WIDGET(btn), "suggested-action");
    } else {
      gtk_widget_remove_css_class(GTK_WIDGET(btn), "suggested-action");
    }
  }
  updating_annotation_ui_ = false;
}

void MainWindow::maybe_submit_scrobble(bool force) {
  // Navidrome increments play count only on scrobble(submission=true).
  if (current_song_id_.empty()) {
    return;
  }
  if (!util::scrobble_eligible(player_.position_ns(), player_.duration_ns(),
                               force, scrobbled_current_)) {
    return;
  }
  util::log_info("playback",
                 "scrobble submit id=" + current_song_id_ +
                     " force=" + (force ? "true" : "false") +
                     " position_ns=" + std::to_string(player_.position_ns()) +
                     " duration_ns=" + std::to_string(player_.duration_ns()));
  client_.scrobble(current_song_id_, true);
  scrobbled_current_ = true;
}

void MainWindow::play_songs(std::vector<subsonic::Song> songs,
                            std::size_t start_index) {
  maybe_submit_scrobble(false);
  resume_position_ns_ = -1;
  util::log_info("queue", "replace size=" + std::to_string(songs.size()) +
                              " start_index=" + std::to_string(start_index));
  queue_.replace(std::move(songs), start_index);
  play_current();
}

void MainWindow::update_progress_labels(std::int64_t position_ns,
                                        std::int64_t duration_ns) {
  if (!GTK_IS_RANGE(seek_scale_) || !GTK_IS_LABEL(time_elapsed_) ||
      !GTK_IS_LABEL(time_total_) || duration_ns <= 0) {
    return;
  }
  const double frac =
      static_cast<double>(position_ns) / static_cast<double>(duration_ns);
  gtk_range_set_value(GTK_RANGE(seek_scale_), std::clamp(frac, 0.0, 1.0));
  gtk_label_set_text(time_elapsed_, format_ns(position_ns).c_str());
  gtk_label_set_text(time_total_, format_ns(duration_ns).c_str());
}

void MainWindow::sync_transport_buttons() {
  if (!GTK_IS_TOGGLE_BUTTON(shuffle_button_) || !GTK_IS_BUTTON(repeat_button_)) {
    return;
  }
  updating_annotation_ui_ = true;
  gtk_toggle_button_set_active(shuffle_button_, queue_.shuffle());
  updating_annotation_ui_ = false;

  const char* icon = "media-playlist-repeat-symbolic";
  switch (queue_.repeat()) {
    case queue::RepeatMode::Off:
      icon = "media-playlist-repeat-symbolic";
      gtk_widget_remove_css_class(GTK_WIDGET(repeat_button_), "suggested-action");
      break;
    case queue::RepeatMode::All:
      icon = "media-playlist-repeat-symbolic";
      gtk_widget_add_css_class(GTK_WIDGET(repeat_button_), "suggested-action");
      break;
    case queue::RepeatMode::One:
      icon = "media-playlist-repeat-song-symbolic";
      gtk_widget_add_css_class(GTK_WIDGET(repeat_button_), "suggested-action");
      break;
  }
  gtk_button_set_icon_name(repeat_button_, icon);
}

void MainWindow::save_playback_session() {
  if (client_.base_url().empty() || queue_.empty() || !queue_.current()) {
    return;
  }
  PlaybackSession session;
  session.server_url = client_.base_url();
  session.songs = queue_.songs();
  session.order = queue_.order();
  session.current = queue_.current_index();
  session.shuffle = queue_.shuffle();
  session.repeat = queue_.repeat();
  if (player_.state() != audio::State::Stopped) {
    session.position_ns = player_.position_ns();
  } else if (resume_position_ns_ > 0) {
    session.position_ns = resume_position_ns_;
  } else {
    session.position_ns = 0;
  }
  session_saver_.save(std::move(session));
}

void MainWindow::restore_playback_session() {
  const auto session = SessionStore::load();
  if (session.songs.empty() || session.server_url != client_.base_url()) {
    util::log_info("session", "restore skipped empty_or_host_mismatch");
    return;
  }
  queue_.restore(session.songs, session.order, session.current, session.shuffle,
                 session.repeat);
  const auto* song = queue_.current();
  if (!song) {
    return;
  }

  resume_position_ns_ = std::max<std::int64_t>(session.position_ns, 0);
  current_song_id_ = song->id;
  scrobbled_current_ = false;
  util::log_info("session",
                 "restored songs=" + std::to_string(session.songs.size()) +
                     " index=" + std::to_string(session.current) +
                     " position_ns=" + std::to_string(resume_position_ns_) +
                     " song_id=" + song->id + " shuffle=" +
                     (session.shuffle ? "true" : "false") +
                     " repeat=" + repeat_label(session.repeat));
  set_now_playing(*song);
  update_song_details(song);
  sync_playing_annotation_controls();
  sync_playing_song_list_selection();
  sync_transport_buttons();

  const std::int64_t duration_ns =
      song->duration > 0 ? static_cast<std::int64_t>(song->duration) * kNsPerSec
                         : 0;
  if (duration_ns > 0) {
    update_progress_labels(resume_position_ns_, duration_ns);
  } else if (resume_position_ns_ > 0) {
    update_progress_labels(resume_position_ns_, resume_position_ns_);
  }

  set_status("Ready to resume — press play");
}

void MainWindow::play_current() {
  const auto* song = queue_.current();
  if (!song) {
    sync_playing_annotation_controls();
    return;
  }
  const std::string uri = client_.stream_url(song->id);
  if (uri.empty()) {
    radio::util::log_error(
        "playback", "cannot stream: not connected or missing song id");
    set_status("Cannot stream: not connected or missing song id", 5);
    return;
  }
  util::watchdog_note("play_current");
  const std::int64_t start_ns = resume_position_ns_;
  resume_position_ns_ = -1;
  const subsonic::Song current = *song;
  make_current_song_ui(current, start_ns);
  player_.play_uri(uri, start_ns);
  set_status("Playing " + current.title);
  on_queue_changed("play");
}

void MainWindow::make_current_song_ui(const subsonic::Song& song,
                                      std::int64_t start_ns) {
  current_song_id_ = song.id;
  scrobbled_current_ = false;
  set_now_playing(song);
  update_song_details(&song);
  sync_playing_annotation_controls();
  sync_playing_song_list_selection();
  util::log_info(
      "playback",
      "play_current id=" + song.id + " title=\"" + song.title +
          "\" artist=\"" + song.artist + "\" album_id=" + song.album_id +
          " index=" + std::to_string(queue_.current_index()) + "/" +
          std::to_string(queue_.size()) +
          " start_ns=" + std::to_string(start_ns));
  current_lyrics_ = {};
  lyrics_sources_.clear();
  set_lyrics_button_available(false);
  if (lyrics_window_ && lyrics_window_->is_open()) {
    lyrics_window_->show_loading(song.artist, song.title);
  }
  if (karaoke_overlay_) {
    karaoke_overlay_->show_loading(song.artist, song.title);
  }
  lyrics_service_.request(song);
  // Now-playing notification (does not increment play count).
  client_.scrobble(song.id, false);
}

void MainWindow::on_track_started(const std::string& tag) {
  if (!ui_alive_) {
    return;
  }
  util::watchdog_note("track_started");
  // The previous song played to (nearly) its end.
  maybe_submit_scrobble(true);
  const auto next = queue_.next();
  if (!next) {
    // The queue was emptied after the transport took the next song.
    util::log_warn("queue", "auto-advance with nothing queued; stopping tag=" + tag);
    end_of_queue();
    return;
  }
  if (!tag.empty() && tag != next->id) {
    // Gapless committed to a song before the queue was edited: play the
    // song the queue says is next instead.
    util::log_warn("queue", "auto-advance got song_id=" + tag + " but queue next is " +
                                next->id + "; switching");
    play_current();
    return;
  }
  util::log_info("queue", "auto-advance song_id=" + next->id + " index=" +
                              std::to_string(queue_.current_index()) + "/" +
                              std::to_string(queue_.size()));
  make_current_song_ui(*next, -1);
  set_status("Playing " + next->title);
  on_queue_changed("auto-advance");
}

void MainWindow::on_queue_changed(const char* why, bool defer_save) {
  if (!defer_save) {
    if (session_defer_id_) {
      g_source_remove(session_defer_id_);
      session_defer_id_ = 0;
    }
    save_playback_session();
  } else if (!session_defer_id_) {
    session_defer_id_ = g_timeout_add_full(
        G_PRIORITY_DEFAULT_IDLE, 500,
        +[](gpointer self) -> gboolean {
          auto* w = static_cast<MainWindow*>(self);
          w->session_defer_id_ = 0;
          util::watchdog_note("session save (deferred)");
          w->save_playback_session();
          return G_SOURCE_REMOVE;
        },
        this, nullptr);
  }
  push_next_track();
  if (dj_window_) {
    dj_window_->queue_changed();
  }
  util::log_debug("queue", std::string{"changed why="} + why + " size=" +
                               std::to_string(queue_.size()) + " current=" +
                               std::to_string(queue_.current_index()));
}

void MainWindow::push_next_track() {
  std::optional<subsonic::Song> next;
  if (queue_.current() != nullptr) {
    next = queue_.peek_next();
  }
  const std::string id = next ? next->id : std::string{};
  if (id != pushed_next_id_) {
    util::log_info("queue", "next for transport song_id=" + (id.empty() ? "none" : id));
    pushed_next_id_ = id;
  }
  // Always re-sent: play_uri() clears the transport's next song.
  player_.set_next_uri(next ? client_.stream_url(next->id) : std::string{}, id);
}

void MainWindow::apply_song_annotation_locally(
    const std::string& song_id, const subsonic::Annotations& annotations) {
  auto patch = [&](subsonic::Song& song) {
    if (song.id == song_id) {
      song.annotations = annotations;
    }
  };
  for (auto& song : content_songs_) {
    patch(song);
  }
  for (auto& song : home_starred_songs_) {
    patch(song);
  }
  for (auto& song : home_random_songs_) {
    patch(song);
  }
  queue_.update_annotations(song_id, annotations);
  if (has_selected_song_ && selected_song_.id == song_id) {
    selected_song_.annotations = annotations;
    update_song_details(&selected_song_);
  }
  refresh_content_song_rows(song_id);

  const auto* playing = queue_.current();
  if (playing && playing->id == song_id) {
    // Keep favorites list coherent with server starring for the playing track.
    if (annotations.starred) {
      bool found = false;
      for (const auto& song : home_starred_songs_) {
        if (song.id == song_id) {
          found = true;
          break;
        }
      }
      if (!found) {
        home_starred_songs_.insert(home_starred_songs_.begin(), *playing);
      }
    } else {
      home_starred_songs_.erase(
          std::remove_if(home_starred_songs_.begin(), home_starred_songs_.end(),
                         [&](const subsonic::Song& s) { return s.id == song_id; }),
          home_starred_songs_.end());
    }
  }
  sync_playing_annotation_controls();
}

void MainWindow::refresh_content_song_rows(const std::string& song_id) {
  if (!content_is_songs_ || !GTK_IS_LIST_BOX(content_list_) || song_id.empty()) {
    return;
  }
  for (std::size_t i = 0; i < content_songs_.size(); ++i) {
    const auto& song = content_songs_[i];
    if (song.id != song_id) {
      continue;
    }
    auto* row =
        gtk_list_box_get_row_at_index(content_list_, static_cast<int>(i));
    if (!row) {
      continue;
    }
    auto* box = gtk_list_box_row_get_child(row);
    if (!box) {
      continue;
    }
    auto* title_w = gtk_widget_get_first_child(box);
    auto* subtitle_w = title_w ? gtk_widget_get_next_sibling(title_w) : nullptr;
    if (!GTK_IS_LABEL(title_w) || !GTK_IS_LABEL(subtitle_w)) {
      continue;
    }
    gtk_label_set_text(GTK_LABEL(title_w), song_list_title(song).c_str());
    gtk_label_set_text(GTK_LABEL(subtitle_w), song_list_subtitle(song).c_str());
  }
}

void MainWindow::on_toggle_favorite() {
  const auto* playing = queue_.current();
  if (!playing) {
    return;
  }
  const bool starred = gtk_toggle_button_get_active(favorite_button_);
  const std::string id = playing->id;
  const auto base = playing->annotations;
  util::log_info("ui", std::string{"favorite id="} + id +
                           " starred=" + (starred ? "true" : "false"));
  client_.set_starred(id, starred, [this, id, starred, base](
                                       std::optional<subsonic::ClientError> err) {
    if (!ui_alive_) {
      return;
    }
    if (err) {
      util::log_error("ui", "favorite failed id=" + id + " code=" +
                                std::to_string(err->code) + " msg=\"" +
                                err->message + "\"");
      set_status("Favorite update failed: " +
                     radio::util::friendly_network_message(err->message),
                 5);
      sync_playing_annotation_controls();
      return;
    }
    auto annotations = base;
    annotations.starred = starred;
    if (starred && annotations.starred_at.empty()) {
      annotations.starred_at = "now";
    }
    if (!starred) {
      annotations.starred_at.clear();
    }
    apply_song_annotation_locally(id, annotations);
    set_status(starred ? "Saved favorite on server" : "Removed favorite on server");
  });
}

void MainWindow::on_set_rating(int rating) {
  const auto* playing = queue_.current();
  if (!playing) {
    return;
  }
  rating = std::clamp(rating, 0, 5);
  const std::string id = playing->id;
  const auto base = playing->annotations;
  util::log_info("ui", "rating id=" + id + " value=" + std::to_string(rating));
  client_.set_rating(id, rating, [this, id, rating, base](
                                     std::optional<subsonic::ClientError> err) {
    if (!ui_alive_) {
      return;
    }
    if (err) {
      util::log_error("ui", "rating failed id=" + id + " code=" +
                                std::to_string(err->code) + " msg=\"" +
                                err->message + "\"");
      set_status("Rating update failed: " +
                     radio::util::friendly_network_message(err->message),
                 5);
      sync_playing_annotation_controls();
      return;
    }
    auto annotations = base;
    annotations.user_rating = rating;
    apply_song_annotation_locally(id, annotations);
    set_status(rating == 0 ? "Cleared rating on server"
                           : ("Saved rating " + std::to_string(rating) +
                              "/5 on server"));
  });
}

void MainWindow::on_prev() {
  util::log_info("ui", "prev song_id=" + current_song_id_);
  maybe_submit_scrobble(false);
  if (queue_.previous()) {
    play_current();
  }
}

void MainWindow::on_play_pause() {
  util::log_info("ui", std::string{"play_pause state="} +
                           (player_.state() == audio::State::Playing
                                ? "playing"
                                : player_.state() == audio::State::Paused
                                      ? "paused"
                                      : "stopped"));
  if (player_.state() == audio::State::Stopped) {
    if (queue_.current()) {
      play_current();
    } else if (content_is_songs_ && !content_songs_.empty()) {
      play_songs(content_songs_, 0);
    }
    return;
  }
  player_.toggle_pause();
  save_playback_session();
}

void MainWindow::on_next() {
  util::log_info("ui", "next song_id=" + current_song_id_);
  maybe_submit_scrobble(false);
  if (queue_.next()) {
    play_current();
  } else {
    end_of_queue();
  }
}

void MainWindow::end_of_queue() {
  {
    util::log_info("queue", "end of queue");
    close_lyrics_window();
    lyrics_service_.cancel();
    set_lyrics_button_available(false);
    current_lyrics_ = {};
    lyrics_sources_.clear();
    player_.stop();
    current_song_id_.clear();
    resume_position_ns_ = -1;
    if (GTK_IS_LABEL(now_title_)) {
      gtk_label_set_text(now_title_, "Nothing playing");
    }
    if (GTK_IS_LABEL(now_subtitle_)) {
      gtk_label_set_text(now_subtitle_, "");
    }
    if (beat_stage_) {
      beat_stage_->set_track_info({}, {}, {});
    }
    if (karaoke_overlay_) {
      karaoke_overlay_->show_status("Nothing playing");
    }
    sync_playing_annotation_controls();
    session_saver_.clear();
    push_next_track();
    if (dj_window_) {
      dj_window_->queue_changed();
    }
  }
}

void MainWindow::on_shuffle() {
  if (updating_annotation_ui_) {
    return;
  }
  const bool on = gtk_toggle_button_get_active(shuffle_button_);
  util::log_info("queue", std::string{"shuffle="} + (on ? "true" : "false"));
  queue_.set_shuffle(on);
  on_queue_changed("shuffle");
}

void MainWindow::on_repeat() {
  queue_.cycle_repeat();
  util::log_info("queue",
                 std::string{"repeat="} + repeat_label(queue_.repeat()));
  sync_transport_buttons();
  on_queue_changed("repeat");
}

void MainWindow::apply_eq_settings(const audio::EqSettings& settings) {
  util::log_info("ui", std::string{"eq enabled="} +
                           (settings.enabled ? "true" : "false") +
                           " preset=\"" + settings.preset + "\"");
  config_.eq = settings;
  player_.set_eq(settings);
  ConfigStore::save(config_);
  if (GTK_IS_BUTTON(eq_button_)) {
    if (settings.enabled) {
      gtk_widget_add_css_class(GTK_WIDGET(eq_button_), "suggested-action");
    } else {
      gtk_widget_remove_css_class(GTK_WIDGET(eq_button_), "suggested-action");
    }
  }
}

void MainWindow::on_open_eq() {
  if (!ui_alive_ || !window_) {
    return;
  }
  util::log_info("ui", "open eq dialog");
  auto* dialog = new EqDialog(
      GTK_WINDOW(window_), config_.eq,
      [this](const audio::EqSettings& settings) { apply_eq_settings(settings); });
  dialog->present();
}

void MainWindow::stop_lyrics_button_pulse() {
  if (lyrics_pulse_id_) {
    g_source_remove(lyrics_pulse_id_);
    lyrics_pulse_id_ = 0;
  }
  if (GTK_IS_BUTTON(lyrics_button_)) {
    gtk_widget_remove_css_class(GTK_WIDGET(lyrics_button_), "lyrics-ready");
  }
}

void MainWindow::start_lyrics_button_pulse() {
  if (!GTK_IS_BUTTON(lyrics_button_)) {
    return;
  }
  stop_lyrics_button_pulse();
  gtk_widget_add_css_class(GTK_WIDGET(lyrics_button_), "lyrics-ready");
  // A few pulses (~3s), then leave the suggested-action style only.
  constexpr unsigned kPulseSeconds = 3;
  lyrics_pulse_id_ = g_timeout_add_seconds(
      kPulseSeconds,
      +[](gpointer self) -> gboolean {
        auto* w = static_cast<MainWindow*>(self);
        w->lyrics_pulse_id_ = 0;
        if (w->ui_alive_ && GTK_IS_BUTTON(w->lyrics_button_)) {
          gtk_widget_remove_css_class(GTK_WIDGET(w->lyrics_button_),
                                     "lyrics-ready");
        }
        return G_SOURCE_REMOVE;
      },
      this);
}

void MainWindow::set_lyrics_button_available(bool available) {
  const bool newly_available = available && !lyrics_available_;
  lyrics_available_ = available;
  if (!GTK_IS_BUTTON(lyrics_button_)) {
    return;
  }
  // Keep clickable while the panel is open so the user can dismiss it even
  // when the new track has no lyrics yet.
  const bool panel_open = lyrics_window_ && lyrics_window_->is_open();
  gtk_widget_set_sensitive(GTK_WIDGET(lyrics_button_),
                           (available || panel_open) ? TRUE : FALSE);
  if (available && !panel_open) {
    gtk_widget_add_css_class(GTK_WIDGET(lyrics_button_), "suggested-action");
    gtk_widget_set_tooltip_text(GTK_WIDGET(lyrics_button_), "Show lyrics");
    if (newly_available) {
      start_lyrics_button_pulse();
    }
  } else if (available && panel_open) {
    stop_lyrics_button_pulse();
    gtk_widget_add_css_class(GTK_WIDGET(lyrics_button_), "suggested-action");
    gtk_widget_set_tooltip_text(GTK_WIDGET(lyrics_button_), "Hide lyrics");
  } else {
    stop_lyrics_button_pulse();
    gtk_widget_remove_css_class(GTK_WIDGET(lyrics_button_), "suggested-action");
    gtk_widget_set_tooltip_text(
        GTK_WIDGET(lyrics_button_),
        panel_open ? "Hide lyrics" : "Lyrics not available");
  }
}

void MainWindow::adjust_window_for_lyrics_drawer(bool opening) {
  if (!window_ || !ui_alive_) {
    return;
  }
  constexpr int kGapPx = 10;
  const int drawer_extra = LyricsWindow::kPreferredWidth + kGapPx;

  if (opening) {
    if (lyrics_drawer_expanded_window_) {
      return;
    }
    // Lock the main column to its current width so the drawer can't steal
    // space if the window resize lands a frame later.
    if (toolbar_view_) {
      const int main_w = gtk_widget_get_width(GTK_WIDGET(toolbar_view_));
      if (main_w > 1) {
        gtk_widget_set_size_request(GTK_WIDGET(toolbar_view_), main_w, -1);
      }
    }
    const int width = gtk_widget_get_width(GTK_WIDGET(window_));
    const int height = gtk_widget_get_height(GTK_WIDGET(window_));
    if (width > 1 && height > 1) {
      gtk_window_set_default_size(GTK_WINDOW(window_), width + drawer_extra,
                                  height);
      lyrics_drawer_expanded_window_ = true;
      util::log_debug("lyrics", "grow window for drawer +" +
                                    std::to_string(drawer_extra) + "px");
    }
    return;
  }

  if (!lyrics_drawer_expanded_window_) {
    return;
  }
  if (toolbar_view_) {
    gtk_widget_set_size_request(GTK_WIDGET(toolbar_view_), -1, -1);
  }
  const int width = gtk_widget_get_width(GTK_WIDGET(window_));
  const int height = gtk_widget_get_height(GTK_WIDGET(window_));
  if (width > 1 && height > 1) {
    gtk_window_set_default_size(GTK_WINDOW(window_),
                                std::max(400, width - drawer_extra), height);
  }
  lyrics_drawer_expanded_window_ = false;
  util::log_debug("lyrics", "shrink window after drawer -" +
                                std::to_string(drawer_extra) + "px");
}

void MainWindow::close_lyrics_window() {
  if (!lyrics_window_) {
    return;
  }
  util::log_debug("lyrics", "close panel");
  if (GTK_IS_WIDGET(lyrics_slot_)) {
    while (auto* child = gtk_widget_get_first_child(lyrics_slot_)) {
      gtk_box_remove(GTK_BOX(lyrics_slot_), child);
    }
    gtk_widget_set_visible(lyrics_slot_, FALSE);
  }
  adjust_window_for_lyrics_drawer(false);
  // Drop without invoking the user-close callback (avoids re-entrancy).
  lyrics_window_.reset();
  set_lyrics_button_available(lyrics_available_);
}

void MainWindow::on_lyrics_ready(
    const lyrics::LyricsDocument& doc,
    const std::vector<lyrics::LyricsSourceOption>& sources) {
  if (doc.song_id != current_song_id_) {
    return;
  }

  if (!sources.empty()) {
    lyrics_sources_ = sources;
  }

  const bool panel_open = lyrics_window_ && lyrics_window_->is_open();
  const bool no_alternate = doc.source == "no_alternate";
  const bool fetch_error = doc.source == "error";

  if (doc.has_displayable()) {
    current_lyrics_ = doc;
    if (no_alternate || fetch_error) {
      // Transient markers from a failed source switch; keep as lrclib.
      current_lyrics_.source = "lrclib";
    }
    set_lyrics_button_available(true);
    util::log_debug("lyrics", "ui ready id=" + doc.song_id + " sources=" +
                                  std::to_string(lyrics_sources_.size()) +
                                  " external_id=" +
                                  std::to_string(current_lyrics_.external_id) +
                                  (no_alternate ? " keep_previous" : ""));
    if (panel_open) {
      lyrics_window_->set_document(current_lyrics_);
      lyrics_window_->set_sources(lyrics_sources_, current_lyrics_.external_id);
      lyrics_window_->set_position_ns(player_.position_ns(),
                                     player_.output_latency_ns());
    }
    if (karaoke_overlay_) {
      karaoke_overlay_->set_document(current_lyrics_);
      karaoke_overlay_->set_position_ns(player_.position_ns(),
                                       player_.output_latency_ns());
    }
    if (no_alternate) {
      set_status("Couldn’t load that lyrics source", 4);
    } else if (fetch_error && panel_open) {
      set_status("Unable to fetch lyrics source", 4);
    }
    return;
  }

  // Sources-only refresh with non-displayable doc shouldn't wipe good lyrics.
  if (current_lyrics_.has_displayable() &&
      current_lyrics_.song_id == current_song_id_ && !sources.empty()) {
    if (panel_open) {
      lyrics_window_->set_sources(lyrics_sources_, current_lyrics_.external_id);
    }
    return;
  }

  current_lyrics_ = {};
  set_lyrics_button_available(false);

  std::string message = "No lyrics found for this track.";
  if (doc.status == lyrics::LyricsStatus::Instrumental || doc.instrumental) {
    message = "This track is instrumental.";
  } else if (doc.status == lyrics::LyricsStatus::Rejected) {
    message = "Lyrics were removed for this track.";
  } else if (fetch_error) {
    message = "Unable to fetch lyrics right now.";
  }
  if (karaoke_overlay_) {
    karaoke_overlay_->show_status(message);
  }
  if (!panel_open) {
    return;
  }
  lyrics_window_->show_unavailable(doc.artist, doc.title, message);
}

void MainWindow::on_toggle_lyrics() {
  if (!ui_alive_ || !window_ || !lyrics_slot_) {
    return;
  }
  if (lyrics_window_) {
    close_lyrics_window();
    return;
  }
  if (!lyrics_available_ || !current_lyrics_.has_displayable() ||
      current_lyrics_.song_id != current_song_id_) {
    return;
  }
  stop_lyrics_button_pulse();
  lyrics_window_ = std::make_unique<LyricsWindow>(
      current_lyrics_,
      [this] {
        if (current_lyrics_.song_id.empty()) {
          return;
        }
        lyrics::LyricsStore::clear_lyrics(current_lyrics_);
        current_lyrics_ = {};
        lyrics_sources_.clear();
        set_lyrics_button_available(false);
        if (karaoke_overlay_) {
          if (const auto* song = queue_.current()) {
            karaoke_overlay_->show_loading(song->artist, song->title);
          } else {
            karaoke_overlay_->show_status("Lyrics loading…");
          }
        }
        set_status("Lyrics deleted — will fetch again", 4);
        // Defer teardown — we're inside the panel's button handler.
        g_idle_add(
            +[](gpointer self) -> gboolean {
              auto* w = static_cast<MainWindow*>(self);
              w->close_lyrics_window();
              // Re-fetch while this track is still current.
              if (w->ui_alive_) {
                if (const auto* s = w->queue_.current()) {
                  if (s->id == w->current_song_id_) {
                    w->lyrics_service_.request(*s);
                  }
                }
              }
              return G_SOURCE_REMOVE;
            },
            this);
      },
      [this](std::int64_t external_id) {
        const auto* song = queue_.current();
        if (!song || !lyrics_window_ || external_id <= 0) {
          return;
        }
        set_status("Loading lyrics source…", 4);
        lyrics_service_.select_source(*song, external_id);
      },
      [this] {
        // Closed via panel X button — defer so we aren't destroying from
        // inside LyricsWindow::close().
        g_idle_add(
            +[](gpointer self) -> gboolean {
              static_cast<MainWindow*>(self)->close_lyrics_window();
              return G_SOURCE_REMOVE;
            },
            this);
      },
      [this](std::int32_t timing_offset_ms) {
        if (!lyrics_window_ ||
            lyrics_window_->song_id() != current_song_id_ ||
            current_lyrics_.song_id != current_song_id_) {
          return;
        }
        current_lyrics_.timing_offset_ms = timing_offset_ms;
        if (lyrics_window_->document().external_id > 0) {
          current_lyrics_.external_id = lyrics_window_->document().external_id;
        }
        current_lyrics_.remember_timing_offset();
        if (current_lyrics_.has_displayable()) {
          if (!lyrics::LyricsStore::save(current_lyrics_)) {
            util::log_warn("lyrics", "timing offset save failed id=" +
                                         current_lyrics_.song_id);
          }
          if (karaoke_overlay_) {
            karaoke_overlay_->set_document(current_lyrics_);
            karaoke_overlay_->set_position_ns(player_.position_ns(),
                                             player_.output_latency_ns());
          }
        }
      });
  adjust_window_for_lyrics_drawer(true);
  gtk_box_append(GTK_BOX(lyrics_slot_), lyrics_window_->widget());
  gtk_widget_set_visible(lyrics_slot_, TRUE);
  lyrics_window_->present();
  lyrics_window_->set_sources(lyrics_sources_, current_lyrics_.external_id);
  lyrics_window_->set_position_ns(player_.position_ns(),
                                  player_.output_latency_ns());
  set_lyrics_button_available(true);
}

void MainWindow::on_toggle_minimal_player() {
  if (updating_minimal_ui_ || !GTK_IS_TOGGLE_BUTTON(minimal_button_)) {
    return;
  }
  const bool minimal = gtk_toggle_button_get_active(minimal_button_);
  util::log_info("ui", std::string{"minimal_player="} +
                           (minimal ? "true" : "false"));
  set_minimal_player(minimal);
  ConfigStore::save(config_);
}

void MainWindow::install_shortcuts() {
  if (!GTK_IS_WIDGET(window_)) {
    return;
  }
  auto* keys = gtk_event_controller_key_new();
  gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(keys),
                                             GTK_PHASE_CAPTURE);
  g_signal_connect(
      keys, "key-pressed",
      G_CALLBACK(+[](GtkEventControllerKey*, guint keyval, guint /*keycode*/,
                     GdkModifierType state, gpointer self) -> gboolean {
        return static_cast<MainWindow*>(self)->on_key_pressed(keyval, state)
                   ? TRUE
                   : FALSE;
      }),
      this);
  gtk_widget_add_controller(GTK_WIDGET(window_), GTK_EVENT_CONTROLLER(keys));

  auto* motion = gtk_event_controller_motion_new();
  g_signal_connect(
      motion, "motion",
      G_CALLBACK(+[](GtkEventControllerMotion*, double, double, gpointer self) {
        static_cast<MainWindow*>(self)->reveal_karaoke_cursor();
      }),
      this);
  gtk_widget_add_controller(GTK_WIDGET(window_), GTK_EVENT_CONTROLLER(motion));
}

bool MainWindow::on_key_pressed(guint keyval, GdkModifierType state) {
  if (!ui_alive_ || !beat_stage_) {
    return false;
  }
  const GdkModifierType mods =
      static_cast<GdkModifierType>(state & (GDK_CONTROL_MASK | GDK_SHIFT_MASK |
                                            GDK_ALT_MASK | GDK_SUPER_MASK));
  if (mods == static_cast<GdkModifierType>(GDK_CONTROL_MASK | GDK_SHIFT_MASK) &&
      (keyval == GDK_KEY_a || keyval == GDK_KEY_A)) {
    beat_stage_->advance_effect();
    return true;
  }
  if (dj_mode_ && mods == GDK_CONTROL_MASK && (keyval == GDK_KEY_d || keyval == GDK_KEY_D)) {
    open_dj_window();
    return true;
  }
  if (mods == 0 && keyval == GDK_KEY_F11) {
    on_toggle_karaoke_fullscreen();
    return true;
  }
  if (mods == 0 && keyval == GDK_KEY_Escape && karaoke_fullscreen_) {
    leave_karaoke_fullscreen();
    return true;
  }
  return false;
}

bool MainWindow::beat_stage_visible() const {
  return ui_alive_ && (karaoke_fullscreen_ ||
                       (!minimal_player_ && current_nav_ == NavPage::Home));
}

bool MainWindow::beat_stage_should_run() const {
  return beat_stage_visible() && player_.state() == audio::State::Playing;
}

void MainWindow::on_toggle_karaoke_fullscreen() {
  if (karaoke_fullscreen_) {
    leave_karaoke_fullscreen();
  } else {
    enter_karaoke_fullscreen();
  }
}

void MainWindow::enter_karaoke_fullscreen() {
  if (!ui_alive_ || karaoke_fullscreen_ || leaving_karaoke_) {
    return;
  }
  if (minimal_player_) {
    // Mini mode is a small fixed player; expand it first (F11 lands here).
    util::log_info("ui", "karaoke fullscreen refused in minimal mode");
    return;
  }
  if (!beat_stage_ || !GTK_IS_WIDGET(beat_stage_->widget()) || !browse_stack_ ||
      !browse_paned_ || !GTK_IS_WINDOW(window_)) {
    return;
  }

  // Keep the stage parented where it already is. Unparenting unrealizes the
  // GtkGLArea, and the new context's first frame aborts inside Mesa's LLVM
  // shader compiler (malloc, SIGABRT). Expand this column to the screen
  // instead so the existing context only resizes.
  gtk_widget_add_css_class(beat_stage_->widget(), "beat-stage-fill");
  beat_stage_->set_presentation(true);
  if (karaoke_overlay_) {
    beat_stage_->set_foreground(karaoke_overlay_->widget());
  }
  gtk_stack_set_visible_child_name(browse_stack_, "home");

  karaoke_paned_pos_ = gtk_paned_get_position(GTK_PANED(browse_paned_));
  gtk_widget_set_visible(browse_paned_, TRUE);
  gtk_paned_set_resize_start_child(GTK_PANED(browse_paned_), TRUE);
  gtk_paned_set_resize_end_child(GTK_PANED(browse_paned_), FALSE);
  // Hiding the library pane makes the paned measure the Home column at
  // width 0, below its 260px minimum. Detach it instead so the column is
  // the only pane and receives the full allocation.
  if (GTK_IS_WIDGET(main_stack_) &&
      gtk_paned_get_end_child(GTK_PANED(browse_paned_)) ==
          GTK_WIDGET(main_stack_)) {
    g_object_ref(main_stack_);
    gtk_paned_set_end_child(GTK_PANED(browse_paned_), nullptr);
    karaoke_detached_library_ = true;
  }
  if (GtkWidget* column = gtk_widget_get_parent(GTK_WIDGET(browse_stack_))) {
    gtk_widget_set_hexpand(column, TRUE);
    gtk_widget_set_vexpand(column, TRUE);
    if (GtkWidget* switcher = gtk_widget_get_first_child(column);
        switcher != nullptr && switcher != GTK_WIDGET(browse_stack_)) {
      gtk_widget_set_visible(switcher, FALSE);
    }
  }
  if (player_bar_) {
    gtk_widget_set_visible(player_bar_, FALSE);
  }

  lyrics_drawer_hidden_for_karaoke_ =
      lyrics_slot_ && gtk_widget_get_visible(lyrics_slot_);
  if (lyrics_slot_) {
    gtk_widget_set_visible(lyrics_slot_, FALSE);
  }

  if (toolbar_view_) {
    adw_toolbar_view_set_reveal_top_bars(toolbar_view_, FALSE);
    adw_toolbar_view_set_extend_content_to_top_edge(toolbar_view_, TRUE);
    adw_toolbar_view_set_extend_content_to_bottom_edge(toolbar_view_, TRUE);
  }

  karaoke_fullscreen_ = true;
  gtk_window_fullscreen(GTK_WINDOW(window_));
  if (karaoke_overlay_ && current_lyrics_.has_displayable() &&
      current_lyrics_.song_id == current_song_id_) {
    karaoke_overlay_->set_document(current_lyrics_);
    karaoke_overlay_->set_position_ns(player_.position_ns(),
                                     player_.output_latency_ns());
  }
  sync_beat_stage_active();
  reveal_karaoke_cursor();
  if (karaoke_layout_log_id_) {
    g_source_remove(karaoke_layout_log_id_);
  }
  karaoke_layout_log_id_ = g_timeout_add(
      400, +[](gpointer self) -> gboolean {
        auto* window = static_cast<MainWindow*>(self);
        window->karaoke_layout_log_id_ = 0;
        if (!window->ui_alive_ || !window->karaoke_fullscreen_ ||
            !window->beat_stage_ ||
            !GTK_IS_WIDGET(window->beat_stage_->widget())) {
          return G_SOURCE_REMOVE;
        }
        GtkWidget* stage = window->beat_stage_->widget();
        util::log_info("ui",
                       "karaoke stage size=" +
                           std::to_string(gtk_widget_get_width(stage)) + "x" +
                           std::to_string(gtk_widget_get_height(stage)));
        return G_SOURCE_REMOVE;
      },
      this);
  util::log_info("ui", std::string{"karaoke fullscreen on renderer="} +
                           (beat_stage_->use_opengl() ? "opengl" : "cairo") +
                           " effect_lock=" +
                           (beat_stage_->effect_locked() ? "true" : "false") +
                           " gl_context=kept");
}

void MainWindow::leave_karaoke_fullscreen() {
  if (!karaoke_fullscreen_ || leaving_karaoke_) {
    return;
  }
  leaving_karaoke_ = true;
  karaoke_fullscreen_ = false;

  // Closing the window drops fullscreen, which calls back in here. The stacks
  // and toolbar are already finalized, so restoring the layout only logs
  // criticals. Drop the karaoke state and let disposal finish.
  if (GTK_IS_WIDGET(window_) &&
      gtk_widget_in_destruction(GTK_WIDGET(window_))) {
    if (karaoke_cursor_hide_id_) {
      g_source_remove(karaoke_cursor_hide_id_);
      karaoke_cursor_hide_id_ = 0;
    }
    if (karaoke_layout_log_id_) {
      g_source_remove(karaoke_layout_log_id_);
      karaoke_layout_log_id_ = 0;
    }
    if (karaoke_detached_library_ && GTK_IS_WIDGET(main_stack_)) {
      g_object_unref(main_stack_);
      karaoke_detached_library_ = false;
    }
    karaoke_cursor_hidden_ = false;
    leaving_karaoke_ = false;
    util::log_info("ui", "karaoke fullscreen off during destroy");
    return;
  }

  if (GTK_IS_WINDOW(window_) &&
      gtk_window_is_fullscreen(GTK_WINDOW(window_))) {
    gtk_window_unfullscreen(GTK_WINDOW(window_));
  }

  cancel_karaoke_cursor_hide();
  if (karaoke_layout_log_id_) {
    g_source_remove(karaoke_layout_log_id_);
    karaoke_layout_log_id_ = 0;
  }
  if (beat_stage_) {
    beat_stage_->set_foreground(nullptr);
  }

  if (beat_stage_ && GTK_IS_WIDGET(beat_stage_->widget())) {
    gtk_widget_remove_css_class(beat_stage_->widget(), "beat-stage-fill");
  }
  if (browse_stack_ && current_nav_ == NavPage::Artists) {
    gtk_stack_set_visible_child_name(browse_stack_, "artists");
  }
  if (browse_stack_) {
    if (GtkWidget* column = gtk_widget_get_parent(GTK_WIDGET(browse_stack_))) {
      if (GtkWidget* switcher = gtk_widget_get_first_child(column);
          switcher != nullptr && switcher != GTK_WIDGET(browse_stack_)) {
        gtk_widget_set_visible(switcher, TRUE);
      }
    }
  }
  if (browse_paned_) {
    gtk_paned_set_resize_start_child(GTK_PANED(browse_paned_), FALSE);
    gtk_paned_set_resize_end_child(GTK_PANED(browse_paned_), TRUE);
    if (karaoke_detached_library_ && GTK_IS_WIDGET(main_stack_) &&
        gtk_paned_get_end_child(GTK_PANED(browse_paned_)) == nullptr) {
      gtk_paned_set_end_child(GTK_PANED(browse_paned_), GTK_WIDGET(main_stack_));
      g_object_unref(main_stack_);
      karaoke_detached_library_ = false;
    }
    gtk_paned_set_position(GTK_PANED(browse_paned_), karaoke_paned_pos_);
    gtk_widget_set_visible(browse_paned_, !minimal_player_);
  }
  if (browse_stack_) {
    if (GtkWidget* column = gtk_widget_get_parent(GTK_WIDGET(browse_stack_))) {
      gtk_widget_set_hexpand(column, FALSE);
      gtk_widget_set_vexpand(column, FALSE);
    }
  }
  if (player_bar_) {
    gtk_widget_set_visible(player_bar_, TRUE);
  }

  if (toolbar_view_) {
    adw_toolbar_view_set_reveal_top_bars(toolbar_view_, TRUE);
    adw_toolbar_view_set_extend_content_to_top_edge(toolbar_view_, FALSE);
    adw_toolbar_view_set_extend_content_to_bottom_edge(toolbar_view_, FALSE);
  }
  if (lyrics_drawer_hidden_for_karaoke_ && GTK_IS_WIDGET(lyrics_slot_) &&
      lyrics_window_ && lyrics_window_->is_open()) {
    gtk_widget_set_visible(lyrics_slot_, TRUE);
  }
  lyrics_drawer_hidden_for_karaoke_ = false;

  if (beat_stage_) {
    beat_stage_->set_presentation(false);
  }
  leaving_karaoke_ = false;
  if (ui_alive_) {
    sync_beat_stage_active();
  }
  util::log_info("ui", "karaoke fullscreen off");
}

void MainWindow::reveal_karaoke_cursor() {
  if (!karaoke_fullscreen_ || !ui_alive_ || !GTK_IS_WIDGET(window_)) {
    return;
  }
  if (karaoke_cursor_hidden_) {
    gtk_widget_set_cursor(GTK_WIDGET(window_), nullptr);
    karaoke_cursor_hidden_ = false;
  }
  if (karaoke_cursor_hide_id_) {
    g_source_remove(karaoke_cursor_hide_id_);
    karaoke_cursor_hide_id_ = 0;
  }
  constexpr guint kIdleSec = 3;
  karaoke_cursor_hide_id_ = g_timeout_add_seconds(
      kIdleSec, +[](gpointer self) -> gboolean {
        auto* w = static_cast<MainWindow*>(self);
        w->karaoke_cursor_hide_id_ = 0;
        if (!w->ui_alive_ || !w->karaoke_fullscreen_ ||
            !GTK_IS_WIDGET(w->window_)) {
          return G_SOURCE_REMOVE;
        }
        gtk_widget_set_cursor_from_name(GTK_WIDGET(w->window_), "none");
        w->karaoke_cursor_hidden_ = true;
        return G_SOURCE_REMOVE;
      },
      this);
}

void MainWindow::cancel_karaoke_cursor_hide() {
  if (karaoke_cursor_hide_id_) {
    g_source_remove(karaoke_cursor_hide_id_);
    karaoke_cursor_hide_id_ = 0;
  }
  karaoke_cursor_hidden_ = false;
  if (GTK_IS_WIDGET(window_)) {
    gtk_widget_set_cursor(GTK_WIDGET(window_), nullptr);
  }
}

void MainWindow::ensure_beat_stage_timer() {
  if (beat_stage_timer_id_ || !ui_alive_ || !beat_stage_ ||
      !GTK_IS_WIDGET(beat_stage_->widget())) {
    return;
  }
  // Frame clock, not a fixed timeout: syncs to the display, pauses while the
  // stage is unmapped or the window is minimized, and cannot outlive the
  // widget it is attached to.
  beat_stage_last_frame_us_ = 0;
  beat_stage_step_acc_ = 0.0;
  beat_stage_timer_id_ = gtk_widget_add_tick_callback(
      beat_stage_->widget(),
      +[](GtkWidget*, GdkFrameClock* clock, gpointer self) -> gboolean {
        return static_cast<MainWindow*>(self)->on_beat_stage_tick(
                   gdk_frame_clock_get_frame_time(clock))
                   ? G_SOURCE_CONTINUE
                   : G_SOURCE_REMOVE;
      },
      this, nullptr);
}

void MainWindow::stop_beat_stage_timer() {
  if (!beat_stage_timer_id_) {
    return;
  }
  // BeatStage keeps a ref on its widget, so it is valid until detach().
  if (beat_stage_ && GTK_IS_WIDGET(beat_stage_->widget())) {
    gtk_widget_remove_tick_callback(beat_stage_->widget(),
                                    beat_stage_timer_id_);
  }
  beat_stage_timer_id_ = 0;
}

void MainWindow::sync_beat_stage_active() {
  if (!beat_stage_) {
    return;
  }
  const bool should_run = beat_stage_should_run();
  beat_stage_->set_active(should_run);
  // Paused or stopped while the stage is on screen: the disco ball.
  beat_stage_->set_idle_scene(beat_stage_visible() && !should_run);
  if (should_run || beat_stage_->idle_scene_running()) {
    ensure_beat_stage_timer();
  }
}

bool MainWindow::on_beat_stage_tick(gint64 frame_time_us) {
  if (!ui_alive_ || !beat_stage_) {
    beat_stage_timer_id_ = 0;
    return false;
  }

  // Accumulate real time and step the simulation in fixed units. A long gap
  // (stage was hidden, window minimized) restarts the clock instead of
  // replaying seconds of animation in one frame.
  constexpr double kStep = BeatStage::kStepSeconds;
  constexpr gint64 kMaxGapUs = 250000;
  constexpr int kMaxStepsPerFrame = 4;
  gint64 gap_us = static_cast<gint64>(kStep * 1e6);
  if (beat_stage_last_frame_us_ > 0) {
    const gint64 real_gap = frame_time_us - beat_stage_last_frame_us_;
    if (real_gap >= 0 && real_gap <= kMaxGapUs) {
      gap_us = real_gap;
    }
  }
  beat_stage_last_frame_us_ = frame_time_us;
  beat_stage_step_acc_ += static_cast<double>(gap_us) / 1e6;
  if (beat_stage_step_acc_ < kStep) {
    return true;  // high-refresh display: nothing to advance this frame
  }

  const bool should_run = beat_stage_should_run();
  if (should_run) {
    audio::BeatLevels levels;
    if (player_.pull_beat_levels(levels)) {
      beat_stage_->on_levels(levels.bass, levels.overall);
    }
  } else {
    beat_stage_->set_active(false);
  }

  bool keep_going = true;
  int steps = 0;
  while (keep_going && beat_stage_step_acc_ >= kStep &&
         steps < kMaxStepsPerFrame) {
    beat_stage_step_acc_ -= kStep;
    ++steps;
    keep_going = beat_stage_->tick();
  }
  if (beat_stage_step_acc_ >= kStep) {
    beat_stage_step_acc_ = 0.0;  // too far behind; drop the backlog
  }
  if (!keep_going) {
    beat_stage_timer_id_ = 0;
  }
  return keep_going;
}

void MainWindow::set_minimal_player(bool minimal) {
  if (!ui_alive_) {
    return;
  }
  const bool changed = minimal_player_ != minimal;
  if (minimal && karaoke_fullscreen_) {
    leave_karaoke_fullscreen();
  }
  minimal_player_ = minimal;
  config_.minimal_player = minimal;

  // Mini mode: close and minimize only, and no way into fullscreen.
  if (header_bar_) {
    if (minimal) {
      const std::string layout = decoration_layout_without_maximize();
      adw_header_bar_set_decoration_layout(header_bar_, layout.c_str());
    } else {
      adw_header_bar_set_decoration_layout(header_bar_, nullptr);
    }
  }
  if (GTK_IS_BUTTON(karaoke_button_)) {
    gtk_widget_set_visible(GTK_WIDGET(karaoke_button_), !minimal);
  }
  bool was_maximized = false;
  if (minimal && GTK_IS_WINDOW(window_)) {
    if (gtk_window_is_maximized(GTK_WINDOW(window_))) {
      was_maximized = true;
      if (changed) {
        maximize_after_minimal_ = true;
      }
      gtk_window_unmaximize(GTK_WINDOW(window_));
    }
    if (gtk_window_is_fullscreen(GTK_WINDOW(window_))) {
      gtk_window_unfullscreen(GTK_WINDOW(window_));
    }
  }

  updating_minimal_ui_ = true;
  if (GTK_IS_TOGGLE_BUTTON(minimal_button_)) {
    if (gtk_toggle_button_get_active(minimal_button_) != minimal) {
      gtk_toggle_button_set_active(minimal_button_, minimal);
    }
    gtk_button_set_icon_name(
        GTK_BUTTON(minimal_button_),
        minimal ? "view-fullscreen-symbolic" : "view-restore-symbolic");
    gtk_widget_set_tooltip_text(
        GTK_WIDGET(minimal_button_),
        minimal ? "Expand to full player" : "Minimal player view");
    if (minimal) {
      gtk_widget_add_css_class(GTK_WIDGET(minimal_button_), "suggested-action");
    } else {
      gtk_widget_remove_css_class(GTK_WIDGET(minimal_button_),
                                  "suggested-action");
    }
  }
  updating_minimal_ui_ = false;

  if (browse_paned_) {
    gtk_widget_set_visible(browse_paned_, !minimal);
    // Browse owns leftover vertical space; player bar stays natural height.
    gtk_widget_set_vexpand(browse_paned_, TRUE);
  }
  sync_beat_stage_active();
  if (toolbar_view_) {
    // Keep the title bar in mini mode so the window stays draggable.
    adw_toolbar_view_set_reveal_top_bars(toolbar_view_, TRUE);
    adw_toolbar_view_set_extend_content_to_top_edge(toolbar_view_, FALSE);
    adw_toolbar_view_set_extend_content_to_bottom_edge(toolbar_view_, FALSE);
  }
  if (rating_box_) {
    gtk_widget_set_visible(rating_box_, !minimal);
  }
  if (GTK_IS_BUTTON(clear_rating_button_)) {
    gtk_widget_set_visible(GTK_WIDGET(clear_rating_button_), !minimal);
  }
  if (volume_box_) {
    gtk_widget_set_margin_start(volume_box_, minimal ? 8 : 24);
  }
  if (GTK_IS_SCALE(volume_scale_)) {
    gtk_widget_set_size_request(GTK_WIDGET(volume_scale_),
                                minimal ? 72 : 120, -1);
  }
  if (GTK_IS_IMAGE(cover_image_)) {
    gtk_image_set_pixel_size(cover_image_, minimal ? 44 : 56);
  }
  if (player_bar_) {
    // Even inset on every side under the title bar.
    constexpr int kMiniPad = 12;
    gtk_widget_set_margin_top(player_bar_, minimal ? kMiniPad : 8);
    gtk_widget_set_margin_bottom(player_bar_, minimal ? kMiniPad : 10);
    gtk_widget_set_margin_start(player_bar_, minimal ? kMiniPad : 12);
    gtk_widget_set_margin_end(player_bar_, minimal ? kMiniPad : 12);
    // Never let the player bar eat leftover height — that left a blank grey
    // strip under the controls after leaving minimal mode.
    gtk_widget_set_vexpand(player_bar_, FALSE);
    gtk_widget_set_valign(player_bar_, GTK_ALIGN_END);
  }

  if (!window_) {
    return;
  }

  if (minimal) {
    // A maximized size is not the size to come back to.
    if (changed && !was_maximized &&
        gtk_widget_get_mapped(GTK_WIDGET(window_))) {
      const int width = gtk_widget_get_width(GTK_WIDGET(window_));
      const int height = gtk_widget_get_height(GTK_WIDGET(window_));
      if (width > 1 && height > 1) {
        normal_window_width_ = width;
        normal_window_height_ = height;
      }
    }
    constexpr int kMiniPad = 12;
    constexpr int kMiniWidth = 520;
    constexpr int kHeaderAllowance = 48;
    // The controls row is wider than 520 once the karaoke button is present.
    // Measuring or sizing below that minimum makes GTK build a clip region
    // for a widget that does not fit, and the next paint aborts in pixman
    // (malloc tcache corruption).
    int mini_width = kMiniWidth;
    int bar_min_w = 0;
    int content_h = 0;
    if (player_bar_) {
      gtk_widget_measure(player_bar_, GTK_ORIENTATION_HORIZONTAL, -1,
                         &bar_min_w, nullptr, nullptr, nullptr);
      mini_width = std::max(kMiniWidth, bar_min_w);
      gtk_widget_measure(player_bar_, GTK_ORIENTATION_VERTICAL, mini_width,
                         &content_h, nullptr, nullptr, nullptr);
    }
    util::log_info("ui", "minimal window width=" + std::to_string(mini_width) +
                             " bar_min=" + std::to_string(bar_min_w));
    // Title bar + player content + matching top/bottom pad.
    const int mini_height =
        std::max(180, kHeaderAllowance + content_h + (kMiniPad * 2));
    gtk_window_set_default_size(GTK_WINDOW(window_), mini_width, mini_height);
  } else if (changed) {
    gtk_window_set_default_size(GTK_WINDOW(window_), normal_window_width_,
                                normal_window_height_);
    if (maximize_after_minimal_) {
      maximize_after_minimal_ = false;
      gtk_window_maximize(GTK_WINDOW(window_));
    }
  }
}

void MainWindow::set_status(const std::string& text,
                            unsigned clear_after_seconds) {
  if (status_clear_id_) {
    g_source_remove(status_clear_id_);
    status_clear_id_ = 0;
  }
  if (!ui_alive_ || !GTK_IS_LABEL(status_label_)) {
    return;
  }
  gtk_label_set_text(status_label_, text.c_str());
  if (text.empty() || clear_after_seconds == 0) {
    return;
  }
  status_clear_id_ = g_timeout_add_seconds(
      clear_after_seconds,
      +[](gpointer self) -> gboolean {
        auto* w = static_cast<MainWindow*>(self);
        w->status_clear_id_ = 0;
        if (w->ui_alive_ && GTK_IS_LABEL(w->status_label_)) {
          gtk_label_set_text(w->status_label_, "");
        }
        return G_SOURCE_REMOVE;
      },
      this);
}

void MainWindow::set_now_playing(const subsonic::Song& song) {
  if (GTK_IS_LABEL(now_title_)) {
    gtk_label_set_text(now_title_, song.title.c_str());
  }
  if (GTK_IS_LABEL(now_subtitle_)) {
    gtk_label_set_text(now_subtitle_,
                       (song.artist + " — " + song.album).c_str());
  }
  load_cover(song.cover_art);
  if (beat_stage_) {
    beat_stage_->set_track_info(song.title, song.artist, song.album);
  }
}

void MainWindow::load_cover(const std::string& cover_id) {
  if (!GTK_IS_IMAGE(cover_image_)) {
    return;
  }
  if (cover_id.empty()) {
    CoverLoader::show_placeholder(cover_image_, "folder-music-symbolic");
    return;
  }
  if (!CoverLoader::apply_cached(cover_image_, cover_id, 120, 56)) {
    gtk_image_set_from_icon_name(cover_image_, "folder-music-symbolic");
    CoverLoader::load_async(cover_image_, client_, cover_id, 120, 56);
  }
}

std::string MainWindow::format_time(int seconds) {
  if (seconds < 0) {
    seconds = 0;
  }
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%d:%02d", seconds / 60, seconds % 60);
  return buf;
}

std::string MainWindow::format_ns(std::int64_t ns) {
  const int seconds = static_cast<int>(ns / kNsPerSec);
  return format_time(seconds);
}

std::string MainWindow::format_rating_stars(int rating) {
  rating = std::clamp(rating, 0, 5);
  std::string out;
  out.reserve(15);
  for (int i = 1; i <= 5; ++i) {
    out += (i <= rating) ? "★" : "☆";
  }
  return out;
}

std::string MainWindow::format_annotations(const subsonic::Annotations& a) {
  std::string out;
  if (a.starred) {
    out += "Favorite";
  }
  if (a.user_rating > 0) {
    if (!out.empty()) {
      out += " · ";
    }
    out += format_rating_stars(a.user_rating);
  } else if (a.average_rating > 0.0) {
    if (!out.empty()) {
      out += " · ";
    }
    out += "avg " + format_rating_stars(
                        static_cast<int>(std::lround(a.average_rating)));
  }
  return out;
}

std::string MainWindow::annotate_title(const std::string& title,
                                       const subsonic::Annotations& a) {
  if (a.starred) {
    return std::string("♥ ") + title;
  }
  return title;
}

std::string MainWindow::song_list_title(const subsonic::Song& song) {
  std::string title = song.title;
  if (song.track > 0) {
    title = std::to_string(song.track) + ". " + title;
  }
  return annotate_title(title, song.annotations);
}

std::string MainWindow::song_list_subtitle(const subsonic::Song& song) {
  std::string sub = format_time(song.duration);
  const auto badge = format_annotations(song.annotations);
  if (!badge.empty()) {
    sub += " · " + badge;
  }
  return sub;
}

// ---- DJ mode (DjHost) -------------------------------------------------------

void MainWindow::open_dj_window() {
  if (!ui_alive_) {
    return;
  }
  if (!dj_mode_) {
    util::log_info("dj", "not enabled (start with --dj-mode)");
    return;
  }
  util::watchdog_note("dj open");
  if (dj_window_) {
    util::log_info("dj", "window already open; presenting");
    dj_window_->present();
    return;
  }
  dj_window_ = std::make_unique<DjWindow>(*this, [this] {
    // Called from the DJ window's close-request: stop notifying it now,
    // free it once its signal handler has returned.
    dj_closed_ = std::move(dj_window_);
    if (!dj_reset_id_) {
      dj_reset_id_ = g_idle_add_full(
          G_PRIORITY_DEFAULT_IDLE,
          +[](gpointer self) -> gboolean {
            auto* w = static_cast<MainWindow*>(self);
            w->dj_reset_id_ = 0;
            w->dj_closed_.reset();
            return G_SOURCE_REMOVE;
          },
          this, nullptr);
    }
  });
  dj_window_->present();
}

void MainWindow::close_dj_window() {
  if (dj_window_) {
    util::log_info("dj", "window closed by app");
    dj_window_.reset();
  }
}

void MainWindow::flush_session_save() {
  if (session_defer_id_) {
    g_source_remove(session_defer_id_);
    session_defer_id_ = 0;
    save_playback_session();
  }
}

std::int64_t MainWindow::dj_position_ns() const {
  if (player_.state() == audio::State::Stopped) {
    return std::max<std::int64_t>(resume_position_ns_, 0);
  }
  return std::max<std::int64_t>(player_.output_position_ns(), 0);
}

std::int64_t MainWindow::dj_duration_ns() const {
  const std::int64_t dur = player_.duration_ns();
  if (dur > 0) {
    return dur;
  }
  const auto* song = queue_.current();
  return song && song->duration > 0
             ? static_cast<std::int64_t>(song->duration) * kNsPerSec
             : 0;
}

namespace {
std::string queue_state(const queue::PlayQueue& q) {
  return "size=" + std::to_string(q.size()) +
         " current=" + std::to_string(q.current_index());
}
}  // namespace

void MainWindow::dj_after_insert(const char* op, std::size_t added, std::size_t first_pos) {
  util::log_info("queue", std::string{op} + " added=" + std::to_string(added) +
                              " at=" + std::to_string(first_pos) + " " + queue_state(queue_));
  // Adding never starts playback. If nothing is current (empty queue, or
  // the queue played to its end), the first added song becomes current,
  // ready for the play button, like a restored session.
  if (added > 0 && player_.state() == audio::State::Stopped) {
    if (!queue_.current() && queue_.at(first_pos)) {
      queue_.jump(first_pos);
    }
    const auto* song = queue_.current();
    if (song && song->id != current_song_id_) {
      show_ready_song(*song);
    }
  }
  on_queue_changed(op, true);
}

void MainWindow::show_ready_song(const subsonic::Song& song) {
  util::log_info("queue", "ready song_id=" + song.id + " (press play)");
  current_song_id_ = song.id;
  scrobbled_current_ = false;
  resume_position_ns_ = -1;
  set_now_playing(song);
  update_song_details(&song);
  sync_playing_annotation_controls();
  sync_playing_song_list_selection();
  sync_transport_buttons();
  const std::int64_t duration_ns =
      song.duration > 0 ? static_cast<std::int64_t>(song.duration) * kNsPerSec : 0;
  if (duration_ns > 0) {
    update_progress_labels(0, duration_ns);
  }
  set_status("Ready — press play");
}

void MainWindow::dj_play_next(std::vector<subsonic::Song> songs) {
  const std::size_t n = songs.size();
  const std::size_t at = queue_.upcoming_begin();
  queue_.play_next(std::move(songs));
  dj_after_insert("play_next", n, at);
}

void MainWindow::dj_append(std::vector<subsonic::Song> songs) {
  const std::size_t n = songs.size();
  const std::size_t at = queue_.size();
  queue_.append(std::move(songs));
  dj_after_insert("append", n, at);
}

void MainWindow::dj_insert(std::size_t pos, std::vector<subsonic::Song> songs) {
  const std::size_t n = songs.size();
  // Never before or at the current song: the DJ list only shows what's next.
  pos = std::clamp(pos, queue_.upcoming_begin(), queue_.size());
  queue_.insert(pos, std::move(songs));
  dj_after_insert(("insert pos=" + std::to_string(pos)).c_str(), n, pos);
}

void MainWindow::dj_play_now(std::vector<subsonic::Song> songs) {
  if (songs.empty()) {
    return;
  }
  const std::size_t n = songs.size();
  const bool had_current = queue_.current() != nullptr;
  const std::size_t at = queue_.upcoming_begin();
  queue_.play_next(std::move(songs));
  util::log_info("queue", "play_now added=" + std::to_string(n) + " " +
                              queue_state(queue_));
  maybe_submit_scrobble(false);
  queue_.jump(had_current ? at : queue_.upcoming_begin());
  resume_position_ns_ = -1;
  play_current();
}

bool MainWindow::dj_move(std::size_t from, std::size_t to) {
  const bool ok = queue_.move(from, to);
  util::log_info("queue", "move from=" + std::to_string(from) + " to=" +
                              std::to_string(to) + (ok ? " " : " refused ") +
                              queue_state(queue_));
  if (ok) {
    sync_playing_song_list_selection();
    on_queue_changed("move", true);
  }
  return ok;
}

bool MainWindow::dj_remove(std::size_t pos) {
  const auto* song = queue_.at(pos);
  const std::string id = song ? song->id : std::string{};
  const bool ok = queue_.remove(pos);
  util::log_info("queue", "remove pos=" + std::to_string(pos) + " song_id=" + id +
                              (ok ? " " : " refused ") + queue_state(queue_));
  if (ok) {
    on_queue_changed("remove", true);
  }
  return ok;
}

void MainWindow::dj_play_at(std::size_t pos) {
  if (!queue_.at(pos)) {
    return;
  }
  util::log_info("queue", "jump pos=" + std::to_string(pos) + " " + queue_state(queue_));
  maybe_submit_scrobble(false);
  queue_.jump(pos);
  resume_position_ns_ = -1;
  play_current();
}

void MainWindow::dj_clear_upcoming() {
  queue_.clear_upcoming();
  util::log_info("queue", "clear_upcoming " + queue_state(queue_));
  on_queue_changed("clear_upcoming", true);
}

void MainWindow::dj_shuffle_upcoming() {
  queue_.shuffle_upcoming();
  util::log_info("queue", "shuffle_upcoming " + queue_state(queue_));
  on_queue_changed("shuffle_upcoming", true);
}

void MainWindow::dj_open_eq(GtkWindow* parent) {
  if (!ui_alive_) {
    return;
  }
  util::log_info("ui", "open eq dialog from=dj");
  auto* dialog = new EqDialog(
      parent ? parent : GTK_WINDOW(window_), config_.eq,
      [this](const audio::EqSettings& settings) { apply_eq_settings(settings); });
  dialog->present();
}

void MainWindow::dj_set_crossfade_seconds(int seconds) {
  seconds = std::clamp(seconds, 0, audio::Transport::kMaxCrossfadeSeconds);
  if (seconds == config_.crossfade_seconds) {
    return;
  }
  config_.crossfade_seconds = seconds;
  player_.set_crossfade_seconds(seconds);
  util::log_info("transport", seconds == 0 ? std::string{"mode=gapless"}
                                           : "mode=crossfade seconds=" +
                                                 std::to_string(seconds));
  ConfigStore::save(config_);
  push_next_track();
}

}  // namespace radio::ui

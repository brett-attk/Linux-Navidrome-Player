#pragma once

// MainWindowTestAccess: the friend struct UI tests use to reach MainWindow's
// handlers and state. Shared by every test file that drives the app.

#include "ui/main_window.hpp"

#include <gtk/gtk.h>

#include <string>
#include <vector>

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
  audio::Transport& player() const { return w.player_; }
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
  // Now-playing info shown in the main window.
  std::string now_title() const { return gtk_label_get_text(w.now_title_); }
  std::string now_subtitle() const { return gtk_label_get_text(w.now_subtitle_); }
  std::string song_detail() const { return gtk_label_get_text(w.song_detail_label_); }
  const std::string& current_song_id() const { return w.current_song_id_; }
  // DJ mode.
  DjWindow* dj() const { return w.dj_window_.get(); }
  GtkWidget* dj_button() const { return w.dj_button_; }
  void open_dj_window() { w.open_dj_window(); }
  const std::string& pushed_next_id() const { return w.pushed_next_id_; }
  int crossfade_config() const { return w.config_.crossfade_seconds; }
  bool key(guint keyval, GdkModifierType mods = static_cast<GdkModifierType>(0)) {
    return w.on_key_pressed(keyval, mods);
  }
};

}  // namespace radio::ui


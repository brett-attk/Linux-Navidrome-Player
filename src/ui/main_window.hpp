#pragma once

#include "audio/player.hpp"
#include "audio/transport.hpp"
#include "config.hpp"
#include "lyrics/service.hpp"
#include "lyrics/store.hpp"
#include "queue/play_queue.hpp"
#include "session.hpp"
#include "session_saver.hpp"
#include "subsonic/client.hpp"
#include "subsonic/library_poller.hpp"
#include "subsonic/models.hpp"
#include "ui/beat_stage.hpp"
#include "ui/dj_host.hpp"
#include "ui/dj_window.hpp"
#include "ui/karaoke_overlay.hpp"
#include "ui/lyrics_window.hpp"

#include <memory>

#include <adwaita.h>
#include <gtk/gtk.h>

#include <string>
#include <vector>

namespace radio::ui {

// Top-level window: browse UI + transport + Subsonic client + GStreamer player.
//
// Important lifetime rule: many lambdas capture `this` and run later (HTTP,
// timers). Before touching widgets they must check `ui_alive_`, which becomes
// false in on_ui_destroyed().
class MainWindow final : public DjHost {
  friend struct MainWindowTestAccess;  // tests/ui only

 public:
  // `explicit` prevents accidental MainWindow window = app; conversions.
  // opengl_home_fx enables the GtkGLArea beat-stage path (on by default; CLI
  // --no-opengl-home-fx turns it off). It falls back to Cairo on GL failure.
  // dj_mode: offer the DJ window (header button, Ctrl+D). Off by default;
  // the app turns it on with --dj-mode.
  explicit MainWindow(AdwApplication* app, bool opengl_home_fx = true, bool dj_mode = false);
  ~MainWindow() override;
  void present();

  // DjHost (the DJ window's view of the app; see ui/dj_host.hpp).
  const queue::PlayQueue& dj_queue() const override { return queue_; }
  subsonic::Client& dj_client() override { return client_; }
  audio::State dj_playback_state() const override { return player_.state(); }
  std::int64_t dj_position_ns() const override;
  std::int64_t dj_duration_ns() const override;
  void dj_play_next(std::vector<subsonic::Song> songs) override;
  void dj_append(std::vector<subsonic::Song> songs) override;
  void dj_insert(std::size_t pos, std::vector<subsonic::Song> songs) override;
  void dj_play_now(std::vector<subsonic::Song> songs) override;
  bool dj_move(std::size_t from, std::size_t to) override;
  bool dj_remove(std::size_t pos) override;
  void dj_play_at(std::size_t pos) override;
  void dj_clear_upcoming() override;
  void dj_shuffle_upcoming() override;
  void dj_prev() override { on_prev(); }
  void dj_play_pause() override { on_play_pause(); }
  void dj_next() override { on_next(); }
  void dj_open_eq(GtkWindow* parent) override;
  int dj_crossfade_seconds() const override { return config_.crossfade_seconds; }
  void dj_set_crossfade_seconds(int seconds) override;

 private:
  enum class NavPage { Home, Artists };

  void build_ui();
  void on_ui_destroyed();
  void show_connect_dialog(bool force);
  void connect_with(const AppConfig& cfg);
  void set_nav(NavPage page);
  void load_home();
  void rebuild_home_sections();
  void refresh_current_view();
  void load_artists();
  void populate_artist_list();
  void start_library_poller();
  void stop_library_poller();
  void on_library_snapshot(subsonic::LibrarySnapshot snapshot);
  void show_artist_albums(const subsonic::Artist& artist);
  void show_album_songs(const subsonic::Album& album);
  void update_song_details(const subsonic::Song* song);
  void sync_annotation_controls(const subsonic::Annotations& annotations,
                                bool enabled);
  void sync_playing_annotation_controls();
  // Select/scroll the playing track in the visible song list, if present.
  void sync_playing_song_list_selection();
  void play_songs(std::vector<subsonic::Song> songs, std::size_t start_index);
  void play_current();
  // Now-playing UI, lyrics, now-playing scrobble for the current queue song,
  // without touching playback (an automatic transition already started it).
  void make_current_song_ui(const subsonic::Song& song, std::int64_t start_ns);
  // Transport started the next song by itself (gapless or crossfade).
  void on_track_started(const std::string& tag);
  // After any change to the queue or the current song: saves the session,
  // hands the next song to the transport, tells the DJ window.
  // defer_save: coalesce the session write (rapid DJ edits on big queues).
  void on_queue_changed(const char* why, bool defer_save = false);
  void flush_session_save();
  void push_next_track();
  // Stops playback and clears the now-playing UI (queue ran out).
  void end_of_queue();
  void open_dj_window();
  void close_dj_window();
  // After DJ adds songs (first one at play-order `first_pos`): queue only;
  // never starts playback.
  void dj_after_insert(const char* op, std::size_t added, std::size_t first_pos);
  // Shows `song` as current without playing it (waits for the play button).
  void show_ready_song(const subsonic::Song& song);
  void maybe_submit_scrobble(bool force = false);
  void save_playback_session();
  void restore_playback_session();
  void update_progress_labels(std::int64_t position_ns, std::int64_t duration_ns);
  void sync_transport_buttons();
  void on_prev();
  void on_play_pause();
  void on_next();
  void on_shuffle();
  void on_repeat();
  void on_toggle_favorite();
  void on_set_rating(int rating);
  void on_open_eq();
  void on_toggle_lyrics();
  void on_toggle_karaoke_fullscreen();
  void enter_karaoke_fullscreen();
  void leave_karaoke_fullscreen();
  void reveal_karaoke_cursor();
  void cancel_karaoke_cursor_hide();
  // Stage on screen: Home column (not mini mode) or karaoke fullscreen.
  bool beat_stage_visible() const;
  bool beat_stage_should_run() const;
  void on_lyrics_ready(const lyrics::LyricsDocument& doc,
                       const std::vector<lyrics::LyricsSourceOption>& sources);
  void set_lyrics_button_available(bool available);
  void start_lyrics_button_pulse();
  void stop_lyrics_button_pulse();
  void close_lyrics_window();
  // Grow/shrink the window so the lyrics drawer is additive (main UI
  // keeps its width). Off-screen overflow is fine — user can move/resize.
  void adjust_window_for_lyrics_drawer(bool opening);
  void on_toggle_minimal_player();
  void set_minimal_player(bool minimal);
  void ensure_beat_stage_timer();
  void stop_beat_stage_timer();
  // Frame-clock tick on the beat stage widget; steps the simulation at a
  // fixed rate whatever the display refresh rate.
  bool on_beat_stage_tick(gint64 frame_time_us);
  void sync_beat_stage_active();
  void install_shortcuts();
  bool on_key_pressed(guint keyval, GdkModifierType state);
  void apply_eq_settings(const audio::EqSettings& settings);
  void apply_song_annotation_locally(const std::string& song_id,
                                     const subsonic::Annotations& annotations);
  void refresh_content_song_rows(const std::string& song_id);
  void set_status(const std::string& text, unsigned clear_after_seconds = 3);
  void set_server_connected(bool connected);
  void set_now_playing(const subsonic::Song& song);
  void load_cover(const std::string& cover_id);
  void load_tile_cover(GtkImage* image, const std::string& cover_id);
  GtkWidget* make_home_section(const char* title, GtkWidget* row);
  GtkWidget* make_album_tile(const subsonic::Album& album);
  GtkWidget* make_artist_tile(const subsonic::Artist& artist);
  GtkWidget* make_song_tile(const subsonic::Song& song,
                            const std::vector<subsonic::Song>& context,
                            std::size_t index);
  void clear_container(GtkWidget* box);
  static std::string format_time(int seconds);
  static std::string format_ns(std::int64_t ns);
  static std::string format_rating_stars(int rating);
  static std::string format_annotations(const subsonic::Annotations& a);
  static std::string annotate_title(const std::string& title,
                                    const subsonic::Annotations& a);
  static std::string song_list_title(const subsonic::Song& song);
  static std::string song_list_subtitle(const subsonic::Song& song);
  static std::vector<subsonic::Artist> artists_from_frequent_albums(
      const std::vector<subsonic::Album>& albums, std::size_t limit);

  AdwApplication* app_ = nullptr;
  AdwApplicationWindow* window_ = nullptr;
  AdwToolbarView* toolbar_view_ = nullptr;
  // Main title bar; mini mode drops its maximize button.
  AdwHeaderBar* header_bar_ = nullptr;
  GtkWidget* shell_ = nullptr;        // horizontal: main app | lyrics panel
  GtkWidget* lyrics_slot_ = nullptr;  // right column, 10px gap via margin
  GtkWidget* browse_paned_ = nullptr;
  GtkWidget* player_bar_ = nullptr;

  GtkStack* browse_stack_ = nullptr;
  GtkStack* content_stack_ = nullptr;
  GtkStack* main_stack_ = nullptr;
  GtkListBox* artist_list_ = nullptr;
  GtkListBox* content_list_ = nullptr;
  GtkLabel* content_title_ = nullptr;
  GtkLabel* song_detail_label_ = nullptr;
  GtkLabel* status_label_ = nullptr;
  GtkWidget* server_dot_ = nullptr;  // green when the server answered ping
  GtkBox* home_sections_ = nullptr;
  GtkToggleButton* home_btn_ = nullptr;
  GtkToggleButton* artists_btn_ = nullptr;

  GtkLabel* now_title_ = nullptr;
  GtkLabel* now_subtitle_ = nullptr;
  GtkImage* cover_image_ = nullptr;
  GtkLabel* time_elapsed_ = nullptr;
  GtkLabel* time_total_ = nullptr;
  GtkScale* seek_scale_ = nullptr;
  GtkScale* volume_scale_ = nullptr;
  GtkButton* play_pause_button_ = nullptr;
  GtkToggleButton* shuffle_button_ = nullptr;
  GtkButton* repeat_button_ = nullptr;
  GtkToggleButton* favorite_button_ = nullptr;
  GtkWidget* rating_box_ = nullptr;
  GtkButton* clear_rating_button_ = nullptr;
  GtkWidget* volume_box_ = nullptr;
  GtkButton* eq_button_ = nullptr;
  GtkButton* lyrics_button_ = nullptr;
  GtkButton* karaoke_button_ = nullptr;
  GtkToggleButton* minimal_button_ = nullptr;
  std::vector<GtkToggleButton*> rating_buttons_;

  subsonic::Client client_;
  subsonic::LibraryPoller library_poller_;
  // Two decks: gapless / crossfaded track changes (audio::Transport).
  audio::Transport player_;
  // Session writes happen off the main thread (big queues are slow to save).
  SessionSaver session_saver_;
  std::string pushed_next_id_;  // last next-song id handed to player_
  queue::PlayQueue queue_;
  lyrics::LyricsService lyrics_service_;
  std::unique_ptr<LyricsWindow> lyrics_window_;
  // DJ mode pop-up (null while closed). Opened by the header "DJ" button or
  // Ctrl+D; all of its queue edits come back through the DjHost methods.
  std::unique_ptr<DjWindow> dj_window_;
  std::unique_ptr<DjWindow> dj_closed_;  // freed from an idle after close
  unsigned dj_reset_id_ = 0;
  unsigned session_defer_id_ = 0;  // debounced save after DJ edits
  GtkWidget* dj_button_ = nullptr;
  std::unique_ptr<KaraokeOverlay> karaoke_overlay_;
  GtkWidget* karaoke_layer_ = nullptr;
  lyrics::LyricsDocument current_lyrics_;
  std::vector<lyrics::LyricsSourceOption> lyrics_sources_;
  bool lyrics_available_ = false;
  bool lyrics_drawer_expanded_window_ = false;
  bool opengl_home_fx_ = false;
  bool dj_mode_ = false;
  AppConfig config_;

  std::vector<subsonic::Artist> artists_;
  std::vector<subsonic::Album> content_albums_;
  std::vector<subsonic::Song> content_songs_;
  std::vector<subsonic::Album> home_recent_;
  std::vector<subsonic::Album> home_frequent_;
  std::vector<subsonic::Album> home_newest_;
  std::vector<subsonic::Album> home_highest_;
  std::vector<subsonic::Album> home_starred_albums_;
  std::vector<subsonic::Artist> home_top_artists_;
  std::vector<subsonic::Artist> home_starred_artists_;
  std::vector<subsonic::Song> home_random_songs_;
  std::vector<subsonic::Song> home_starred_songs_;
  subsonic::Song selected_song_;
  bool has_selected_song_ = false;
  bool content_is_songs_ = false;
  bool seeking_ = false;              // user is dragging the seek bar
  bool scrobbled_current_ = false;    // already sent submission=true for this track
  bool updating_annotation_ui_ = false;  // ignore toggle signals we caused ourselves
  bool updating_minimal_ui_ = false;     // ignore toggle signals we caused ourselves
  bool minimal_player_ = false;
  bool karaoke_fullscreen_ = false;
  bool leaving_karaoke_ = false;
  bool lyrics_drawer_hidden_for_karaoke_ = false;
  bool karaoke_cursor_hidden_ = false;
  unsigned karaoke_cursor_hide_id_ = 0;
  unsigned karaoke_layout_log_id_ = 0;
  // Paned split to restore after fullscreen. Karaoke expands the Home stage
  // in place; moving it would destroy the OpenGL context.
  int karaoke_paned_pos_ = 0;
  // Extra ref while the library pane is detached from the paned.
  bool karaoke_detached_library_ = false;
  NavPage current_nav_ = NavPage::Home;
  // Window was maximized when mini mode began; maximize again on leaving.
  bool maximize_after_minimal_ = false;
  int normal_window_width_ = 1100;
  int normal_window_height_ = 720;
  // gtk_widget_add_tick_callback id on beat_stage_->widget().
  unsigned beat_stage_timer_id_ = 0;
  // Strong ref on the window content (shell_). Window disposal frees child
  // widgets before "destroy" is emitted; this keeps every widget pointer the
  // teardown in on_ui_destroyed() touches valid until it is done.
  GtkWidget* content_ref_ = nullptr;
  gint64 beat_stage_last_frame_us_ = 0;
  double beat_stage_step_acc_ = 0.0;
  std::unique_ptr<BeatStage> beat_stage_;
  std::string current_song_id_;
  // Home loads several endpoints in parallel. `home_loads_pending_` counts
  // outstanding replies; `home_generation_` invalidates stale replies if the
  // user refreshes before older requests finish.
  int home_loads_pending_ = 0;
  int home_generation_ = 0;
  unsigned artists_load_generation_ = 0;
  // Bumped per connect_with(); a ping reply from an earlier connect is stale.
  unsigned connect_generation_ = 0;
  unsigned status_clear_id_ = 0;   // g_timeout source id (0 = none)
  unsigned session_save_id_ = 0;
  unsigned lyrics_pulse_id_ = 0;   // clears pulse class after a few seconds
  bool ui_alive_ = false;
  std::int64_t resume_position_ns_ = -1;  // restored position; consumed on play
};

}  // namespace radio::ui

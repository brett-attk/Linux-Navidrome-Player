#pragma once

#include "lyrics/fetcher.hpp"
#include "lyrics/store.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include <gtk/gtk.h>

namespace radio::ui {

// Karaoke lyrics side panel (docked in the main window, not a separate toplevel).
// Caller owns lifetime; call close() to hide and tear down widgets.
class LyricsWindow {
 public:
  using DeleteCb = std::function<void()>;
  using SourceSelectedCb = std::function<void(std::int64_t external_id)>;
  using ClosedCb = std::function<void()>;
  using OffsetCb = std::function<void(std::int32_t timing_offset_ms)>;

  LyricsWindow(lyrics::LyricsDocument doc, DeleteCb on_delete,
               SourceSelectedCb on_source_selected, ClosedCb on_closed,
               OffsetCb on_offset = {});
  ~LyricsWindow();

  LyricsWindow(const LyricsWindow&) = delete;
  LyricsWindow& operator=(const LyricsWindow&) = delete;

  GtkWidget* widget() const { return root_; }

  // Preferred panel width (excluding the gap from the main shell).
  static constexpr int kPreferredWidth = 420;

  void present();
  void close();
  void set_position_ns(std::int64_t position_ns,
                       std::int64_t output_latency_ns = 0);

  void show_loading(const std::string& artist, const std::string& title);
  void set_document(lyrics::LyricsDocument doc);
  void set_sources(std::vector<lyrics::LyricsSourceOption> sources,
                   std::int64_t selected_external_id);
  void show_unavailable(const std::string& artist, const std::string& title,
                        const std::string& message);

  const std::string& song_id() const { return doc_.song_id; }
  const lyrics::LyricsDocument& document() const { return doc_; }
  bool is_open() const { return open_ && root_; }

 private:
  void build();
  void rebuild_lines();
  void update_highlight(int index);
  void update_word_highlight(int line_index, int word_index);
  void set_header(const std::string& artist, const std::string& title);
  void clear_lines();
  void reset_song_state();
  void show_status_message(const std::string& message);
  void set_actions_visible(bool visible);
  void set_timing_offset_ms(std::int32_t offset_ms);
  void sync_timing_scale();
  void on_timing_scale_changed();
  // Color the trough from center (0) to the thumb; rest stays grey.
  void update_timing_scale_fill();
  void update_source_label();
  void update_source_dropdown();
  void on_source_dropdown_changed();
  void render_line_label(std::size_t line_index, int active_word);

  GtkWidget* root_ = nullptr;
  GtkLabel* title_label_ = nullptr;
  GtkLabel* artist_label_ = nullptr;
  GtkScrolledWindow* scroll_ = nullptr;
  GtkBox* lines_box_ = nullptr;
  GtkWidget* actions_box_ = nullptr;
  GtkWidget* delete_btn_ = nullptr;
  GtkWidget* source_row_ = nullptr;
  GtkDropDown* source_dropdown_ = nullptr;
  GtkWidget* timing_box_ = nullptr;
  GtkScale* timing_scale_ = nullptr;
  GtkCssProvider* timing_fill_css_ = nullptr;
  GtkLabel* source_label_ = nullptr;
  std::vector<GtkLabel*> line_labels_;
  lyrics::LyricsDocument doc_;
  std::vector<lyrics::LyricLine> timed_;
  std::vector<lyrics::LyricsSourceOption> sources_;
  int active_index_ = -1;
  int active_word_index_ = -1;
  std::int64_t last_position_ns_ = 0;
  std::int64_t last_latency_ns_ = 0;
  DeleteCb on_delete_;
  SourceSelectedCb on_source_selected_;
  ClosedCb on_closed_;
  OffsetCb on_offset_;
  bool open_ = false;
  // Pending idle re-sync from present(); removed in the destructor so it
  // cannot run on a closed (freed) panel.
  unsigned resync_idle_id_ = 0;
  bool synced_ = false;
  bool updating_sources_ = false;
  bool updating_timing_ = false;
};

}  // namespace radio::ui

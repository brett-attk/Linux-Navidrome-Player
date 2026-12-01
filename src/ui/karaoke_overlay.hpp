#pragma once

#include "lyrics/store.hpp"

#include <cstdint>
#include <string>
#include <vector>

#include <gtk/gtk.h>

namespace radio::ui {

// Scrolling karaoke column drawn over the beat stage. Several rows stay on
// screen. The active row stays bright and inside the middle half of the
// screen, between the top and bottom quarters. The others fade by distance.
// Input-transparent. This object holds its own ref on the widget.
class KaraokeOverlay {
 public:
  KaraokeOverlay();
  ~KaraokeOverlay();

  KaraokeOverlay(const KaraokeOverlay&) = delete;
  KaraokeOverlay& operator=(const KaraokeOverlay&) = delete;

  GtkWidget* widget() const { return root_; }

  void set_document(const lyrics::LyricsDocument& doc);
  void show_loading(const std::string& artist, const std::string& title);
  void show_status(const std::string& message);
  void set_position_ns(std::int64_t position_ns,
                       std::int64_t output_latency_ns = 0);

 private:
  enum class Mode { Status, Plain, Synced };

  void build();
  void clear_lines();
  void set_mode(Mode mode);
  void append_line(const std::string& text);
  void restyle();
  void queue_scroll();
  // True when the lyric column's top or bottom padding changed and the row
  // bounds are stale until the next frame.
  bool ensure_band_padding(int height);
  void scroll_to_active();
  void animate_scroll_to(double target);
  gboolean on_follow_tick();
  gboolean on_scroll_tick(GdkFrameClock* clock);

  GtkWidget* root_ = nullptr;
  GtkLabel* status_label_ = nullptr;
  GtkScrolledWindow* scroll_ = nullptr;
  GtkWidget* lines_box_ = nullptr;
  std::vector<GtkLabel*> line_labels_;

  lyrics::LyricsDocument doc_;
  std::vector<lyrics::LyricLine> timed_;
  Mode mode_ = Mode::Status;
  int active_index_ = -1;
  std::int64_t last_position_ns_ = 0;
  std::int64_t last_latency_ns_ = 0;

  guint follow_tick_ = 0;
  guint scroll_tick_ = 0;
  bool band_dirty_ = true;
  int band_rechecks_ = 0;
  int band_height_ = -1;
  double scroll_from_ = 0;
  double scroll_to_ = 0;
  gint64 scroll_t0_ = 0;
};

}  // namespace radio::ui

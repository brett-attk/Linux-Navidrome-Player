#include "ui/karaoke_overlay.hpp"

#include "lyrics/lrc.hpp"

#include <algorithm>
#include <cmath>
#include <string>

namespace radio::ui {
namespace {

void set_can_target_false(GtkWidget* widget) {
  if (!GTK_IS_WIDGET(widget)) {
    return;
  }
  gtk_widget_set_can_target(widget, FALSE);
  for (GtkWidget* child = gtk_widget_get_first_child(widget); child != nullptr;
       child = gtk_widget_get_next_sibling(child)) {
    set_can_target_false(child);
  }
}

std::string line_display(const lyrics::LyricLine& line) {
  if (!line.text.empty()) {
    return line.text;
  }
  std::string joined;
  for (const auto& word : line.words) {
    joined += word.text;
  }
  return joined;
}

const char* distance_class(int distance, bool active) {
  if (active) {
    return "karaoke-d0";
  }
  if (distance <= 1) {
    return "karaoke-d1";
  }
  if (distance == 2) {
    return "karaoke-d2";
  }
  if (distance == 3) {
    return "karaoke-d3";
  }
  if (distance == 4) {
    return "karaoke-d4";
  }
  return "karaoke-dfar";
}

}  // namespace

KaraokeOverlay::KaraokeOverlay() { build(); }

KaraokeOverlay::~KaraokeOverlay() {
  if (follow_tick_ != 0 && GTK_IS_WIDGET(root_)) {
    gtk_widget_remove_tick_callback(root_, follow_tick_);
    follow_tick_ = 0;
  }
  if (scroll_tick_ != 0 && GTK_IS_WIDGET(root_)) {
    gtk_widget_remove_tick_callback(root_, scroll_tick_);
    scroll_tick_ = 0;
  }
  clear_lines();
  if (GTK_IS_WIDGET(root_) && gtk_widget_get_parent(root_) != nullptr) {
    gtk_widget_unparent(root_);
  }
  if (GTK_IS_WIDGET(root_)) {
    g_object_unref(root_);
  }
  root_ = nullptr;
  status_label_ = nullptr;
  scroll_ = nullptr;
  lines_box_ = nullptr;
}

void KaraokeOverlay::build() {
  static bool css_loaded = false;
  if (!css_loaded) {
    auto* css = gtk_css_provider_new();
    gtk_css_provider_load_from_string(
        css,
        ".karaoke-scroll {"
        "  background-color: rgba(0, 0, 0, 0.28);"
        "  border-radius: 20px;"
        "}"
        ".karaoke-row {"
        "  color: white;"
        "  font-size: 22px;"
        "  font-weight: 500;"
        "  opacity: 0.16;"
        "  transition: opacity 420ms ease-in-out;"
        "  text-shadow: 0 2px 8px rgba(0, 0, 0, 0.95),"
        "               0 0 18px rgba(0, 0, 0, 0.85);"
        "}"
        ".karaoke-d0 {"
        "  font-size: 32px;"
        "  font-weight: 700;"
        "  opacity: 1;"
        "}"
        ".karaoke-d1 { opacity: 0.78; }"
        ".karaoke-d2 { opacity: 0.55; }"
        ".karaoke-d3 { opacity: 0.36; }"
        ".karaoke-d4 { opacity: 0.22; }"
        ".karaoke-dfar { opacity: 0.08; }"
        ".karaoke-status {"
        "  color: white;"
        "  font-size: 22px;"
        "  font-weight: 600;"
        "  opacity: 0.9;"
        "  text-shadow: 0 2px 8px rgba(0, 0, 0, 0.95);"
        "}");
    gtk_style_context_add_provider_for_display(
        gdk_display_get_default(), GTK_STYLE_PROVIDER(css),
        GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_object_unref(css);
    css_loaded = true;
  }

  root_ = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
  gtk_widget_set_hexpand(root_, TRUE);
  gtk_widget_set_vexpand(root_, TRUE);
  gtk_widget_add_css_class(root_, "karaoke-overlay");

  status_label_ = GTK_LABEL(gtk_label_new(""));
  gtk_label_set_wrap(status_label_, TRUE);
  gtk_label_set_justify(status_label_, GTK_JUSTIFY_CENTER);
  gtk_label_set_xalign(status_label_, 0.5f);
  gtk_widget_set_halign(GTK_WIDGET(status_label_), GTK_ALIGN_CENTER);
  gtk_widget_set_valign(GTK_WIDGET(status_label_), GTK_ALIGN_CENTER);
  gtk_widget_set_hexpand(GTK_WIDGET(status_label_), TRUE);
  gtk_widget_set_vexpand(GTK_WIDGET(status_label_), TRUE);
  gtk_widget_set_margin_start(GTK_WIDGET(status_label_), 48);
  gtk_widget_set_margin_end(GTK_WIDGET(status_label_), 48);
  gtk_widget_add_css_class(GTK_WIDGET(status_label_), "karaoke-status");
  gtk_box_append(GTK_BOX(root_), GTK_WIDGET(status_label_));

  scroll_ = GTK_SCROLLED_WINDOW(gtk_scrolled_window_new());
  // Vertical EXTERNAL keeps the viewport at the allocated height and still
  // scrolls. NEVER sizes the window to the whole lyric column, the fullscreen
  // surface clips it, and the adjustment refuses to move.
  gtk_scrolled_window_set_policy(scroll_, GTK_POLICY_NEVER, GTK_POLICY_EXTERNAL);
  gtk_scrolled_window_set_kinetic_scrolling(scroll_, FALSE);
  gtk_scrolled_window_set_overlay_scrolling(scroll_, FALSE);
  gtk_widget_set_hexpand(GTK_WIDGET(scroll_), TRUE);
  gtk_widget_set_vexpand(GTK_WIDGET(scroll_), TRUE);
  gtk_widget_set_margin_top(GTK_WIDGET(scroll_), 56);
  gtk_widget_set_margin_bottom(GTK_WIDGET(scroll_), 48);
  gtk_widget_set_margin_start(GTK_WIDGET(scroll_), 72);
  gtk_widget_set_margin_end(GTK_WIDGET(scroll_), 72);
  gtk_widget_add_css_class(GTK_WIDGET(scroll_), "karaoke-scroll");
  gtk_box_append(GTK_BOX(root_), GTK_WIDGET(scroll_));

  lines_box_ = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
  gtk_widget_set_hexpand(lines_box_, TRUE);
  gtk_widget_set_margin_top(lines_box_, 28);
  gtk_widget_set_margin_bottom(lines_box_, 28);
  gtk_widget_set_margin_start(lines_box_, 28);
  gtk_widget_set_margin_end(lines_box_, 28);
  gtk_scrolled_window_set_child(scroll_, lines_box_);

  g_signal_connect(root_, "map",
                   G_CALLBACK(+[](GtkWidget*, gpointer self) {
                     static_cast<KaraokeOverlay*>(self)->queue_scroll();
                   }),
                   this);
  follow_tick_ = gtk_widget_add_tick_callback(
      root_,
      +[](GtkWidget*, GdkFrameClock*, gpointer self) -> gboolean {
        return static_cast<KaraokeOverlay*>(self)->on_follow_tick();
      },
      this, nullptr);

  g_object_ref_sink(root_);
  set_can_target_false(root_);
  show_status("Nothing playing");
}

void KaraokeOverlay::clear_lines() {
  line_labels_.clear();
  if (!GTK_IS_WIDGET(lines_box_)) {
    return;
  }
  while (GtkWidget* child = gtk_widget_get_first_child(lines_box_)) {
    gtk_box_remove(GTK_BOX(lines_box_), child);
  }
}

void KaraokeOverlay::set_mode(Mode mode) {
  mode_ = mode;
  const bool lyrics = mode != Mode::Status;
  if (GTK_IS_WIDGET(status_label_)) {
    gtk_widget_set_visible(GTK_WIDGET(status_label_), !lyrics);
  }
  if (GTK_IS_WIDGET(scroll_)) {
    gtk_widget_set_visible(GTK_WIDGET(scroll_), lyrics);
  }
}

void KaraokeOverlay::append_line(const std::string& text) {
  auto* label = GTK_LABEL(gtk_label_new(text.c_str()));
  gtk_label_set_wrap(label, TRUE);
  gtk_label_set_wrap_mode(label, PANGO_WRAP_WORD_CHAR);
  gtk_label_set_justify(label, GTK_JUSTIFY_CENTER);
  gtk_label_set_xalign(label, 0.5f);
  gtk_label_set_lines(label, 3);
  gtk_label_set_ellipsize(label, PANGO_ELLIPSIZE_END);
  gtk_widget_set_halign(GTK_WIDGET(label), GTK_ALIGN_CENTER);
  gtk_widget_set_hexpand(GTK_WIDGET(label), TRUE);
  gtk_widget_add_css_class(GTK_WIDGET(label), "karaoke-row");
  gtk_widget_add_css_class(GTK_WIDGET(label), "karaoke-dfar");
  gtk_box_append(GTK_BOX(lines_box_), GTK_WIDGET(label));
  gtk_widget_set_can_target(GTK_WIDGET(label), FALSE);
  line_labels_.push_back(label);
}

void KaraokeOverlay::show_status(const std::string& message) {
  if (GTK_IS_WIDGET(root_) && scroll_tick_ != 0) {
    gtk_widget_remove_tick_callback(root_, scroll_tick_);
    scroll_tick_ = 0;
  }
  set_mode(Mode::Status);
  active_index_ = -1;
  timed_.clear();
  clear_lines();
  if (GTK_IS_LABEL(status_label_)) {
    gtk_label_set_text(status_label_, message.c_str());
  }
}

void KaraokeOverlay::show_loading(const std::string& artist,
                                  const std::string& title) {
  std::string message = "Lyrics loading…";
  if (!title.empty()) {
    message = "Lyrics loading… ";
    message += title;
    if (!artist.empty()) {
      message += " — ";
      message += artist;
    }
  }
  show_status(message);
}

void KaraokeOverlay::set_document(const lyrics::LyricsDocument& doc) {
  doc_ = doc;
  timed_ = doc_.timed_lines();
  active_index_ = -2;
  clear_lines();
  if (timed_.empty()) {
    set_mode(Mode::Plain);
    const std::string plain = doc_.display_plain();
    std::size_t start = 0;
    while (start < plain.size()) {
      const std::size_t end = plain.find('\n', start);
      const std::string row = plain.substr(
          start, end == std::string::npos ? std::string::npos : end - start);
      if (!row.empty()) {
        append_line(row);
      }
      if (end == std::string::npos) {
        break;
      }
      start = end + 1;
    }
    if (line_labels_.empty() && !plain.empty()) {
      append_line(plain);
    }
    restyle();
    queue_scroll();
    return;
  }
  for (const auto& line : timed_) {
    append_line(line_display(line));
  }
  set_mode(Mode::Synced);
  // -2 forces the first position sample to paint and scroll.
  active_index_ = -2;
  set_position_ns(last_position_ns_, last_latency_ns_);
}

void KaraokeOverlay::restyle() {
  if (mode_ == Mode::Plain) {
    static const char* kClasses[] = {"karaoke-d0", "karaoke-d1", "karaoke-d2",
                                     "karaoke-d3", "karaoke-d4", "karaoke-dfar"};
    for (auto* label : line_labels_) {
      if (!GTK_IS_WIDGET(label)) {
        continue;
      }
      for (const char* css : kClasses) {
        gtk_widget_remove_css_class(GTK_WIDGET(label), css);
      }
      gtk_widget_add_css_class(GTK_WIDGET(label), "karaoke-d2");
    }
    return;
  }
  const int focus = active_index_ < 0 ? 0 : active_index_;
  const bool highlight = mode_ == Mode::Synced && active_index_ >= 0;
  static const char* kClasses[] = {"karaoke-d0", "karaoke-d1", "karaoke-d2",
                                   "karaoke-d3", "karaoke-d4", "karaoke-dfar"};
  for (int i = 0; i < static_cast<int>(line_labels_.size()); ++i) {
    auto* label = line_labels_[static_cast<std::size_t>(i)];
    if (!GTK_IS_WIDGET(label)) {
      continue;
    }
    for (const char* css : kClasses) {
      gtk_widget_remove_css_class(GTK_WIDGET(label), css);
    }
    const int distance = std::abs(i - focus);
    const bool active = highlight && i == active_index_;
    gtk_widget_add_css_class(GTK_WIDGET(label),
                             distance_class(distance, active));
  }
}

void KaraokeOverlay::queue_scroll() {
  band_dirty_ = true;
  // The active row's font size changes layout on the frames after restyle.
  band_rechecks_ = 3;
}

bool KaraokeOverlay::ensure_band_padding(int height) {
  if (!GTK_IS_WIDGET(lines_box_) || !GTK_IS_WIDGET(scroll_) || height <= 1) {
    return false;
  }
  // The first line can rest at 25% of the screen and the last line at 75%.
  // The scroll widget's own margins sit outside that content.
  const int scroll_top = gtk_widget_get_margin_top(GTK_WIDGET(scroll_));
  const int scroll_bottom = gtk_widget_get_margin_bottom(GTK_WIDGET(scroll_));
  const int quarter = static_cast<int>(height * 0.25);
  const int pad_top = std::max(0, quarter - scroll_top);
  const int pad_bottom = std::max(0, quarter - scroll_bottom);
  if (gtk_widget_get_margin_top(lines_box_) == pad_top &&
      gtk_widget_get_margin_bottom(lines_box_) == pad_bottom) {
    return false;
  }
  gtk_widget_set_margin_top(lines_box_, pad_top);
  gtk_widget_set_margin_bottom(lines_box_, pad_bottom);
  return true;
}

void KaraokeOverlay::scroll_to_active() {
  if (mode_ == Mode::Status || !GTK_IS_SCROLLED_WINDOW(scroll_) ||
      line_labels_.empty() || !gtk_widget_get_mapped(GTK_WIDGET(scroll_))) {
    return;
  }
  const int height = gtk_widget_get_height(root_);
  if (height <= 1) {
    band_dirty_ = true;
    return;
  }
  if (ensure_band_padding(height)) {
    band_dirty_ = true;
    return;
  }
  int focus = 0;
  if (mode_ == Mode::Synced && active_index_ >= 0 &&
      active_index_ < static_cast<int>(line_labels_.size())) {
    focus = active_index_;
  }
  auto* label = line_labels_[static_cast<std::size_t>(focus)];
  graphene_rect_t bounds{};
  if (!GTK_IS_WIDGET(label) ||
      !gtk_widget_compute_bounds(GTK_WIDGET(label), root_, &bounds) ||
      bounds.size.height < 1.0f) {
    band_dirty_ = true;
    return;
  }
  GtkAdjustment* adj = gtk_scrolled_window_get_vadjustment(scroll_);
  if (adj == nullptr || gtk_adjustment_get_page_size(adj) < 1.0) {
    band_dirty_ = true;
    return;
  }
  const double safe_top = height * 0.25;
  const double safe_bottom = height * 0.75;
  const double row_top = bounds.origin.y;
  const double row_bottom = bounds.origin.y + bounds.size.height;
  double delta = 0;
  if ((row_bottom - row_top) > (safe_bottom - safe_top)) {
    delta = ((row_top + row_bottom) * 0.5) - ((safe_top + safe_bottom) * 0.5);
  } else if (row_top < safe_top) {
    delta = row_top - safe_top;
  } else if (row_bottom > safe_bottom) {
    delta = row_bottom - safe_bottom;
  }
  animate_scroll_to(gtk_adjustment_get_value(adj) + delta);
}

gboolean KaraokeOverlay::on_follow_tick() {
  const int height = GTK_IS_WIDGET(root_) ? gtk_widget_get_height(root_) : 0;
  if (!band_dirty_ && band_rechecks_ <= 0 && height == band_height_) {
    return G_SOURCE_CONTINUE;
  }
  if (band_rechecks_ > 0) {
    --band_rechecks_;
  }
  band_height_ = height;
  band_dirty_ = false;
  scroll_to_active();
  return G_SOURCE_CONTINUE;
}

void KaraokeOverlay::animate_scroll_to(double target) {
  GtkAdjustment* adj = GTK_IS_SCROLLED_WINDOW(scroll_)
                           ? gtk_scrolled_window_get_vadjustment(scroll_)
                           : nullptr;
  if (adj == nullptr) {
    return;
  }
  const double page = gtk_adjustment_get_page_size(adj);
  const double upper = gtk_adjustment_get_upper(adj);
  const double max_value = std::max(0.0, upper - page);
  target = std::clamp(target, 0.0, max_value);
  if (!GTK_IS_WIDGET(root_) || !gtk_widget_get_mapped(root_)) {
    gtk_adjustment_set_value(adj, target);
    return;
  }
  scroll_from_ = gtk_adjustment_get_value(adj);
  scroll_to_ = target;
  if (std::abs(scroll_to_ - scroll_from_) < 1.0) {
    gtk_adjustment_set_value(adj, target);
    return;
  }
  scroll_t0_ = g_get_monotonic_time();
  if (scroll_tick_ == 0) {
    scroll_tick_ = gtk_widget_add_tick_callback(
        root_,
        +[](GtkWidget*, GdkFrameClock* clock, gpointer self) -> gboolean {
          return static_cast<KaraokeOverlay*>(self)->on_scroll_tick(clock);
        },
        this, nullptr);
  }
}

gboolean KaraokeOverlay::on_scroll_tick(GdkFrameClock* clock) {
  GtkAdjustment* adj = GTK_IS_SCROLLED_WINDOW(scroll_)
                           ? gtk_scrolled_window_get_vadjustment(scroll_)
                           : nullptr;
  if (adj == nullptr) {
    scroll_tick_ = 0;
    return G_SOURCE_REMOVE;
  }
  const gint64 now = clock != nullptr ? gdk_frame_clock_get_frame_time(clock)
                                      : g_get_monotonic_time();
  constexpr double kDurationUs = 480000.0;
  double t = static_cast<double>(now - scroll_t0_) / kDurationUs;
  if (t >= 1.0) {
    gtk_adjustment_set_value(adj, scroll_to_);
    scroll_tick_ = 0;
    // Layout may still settle after the font-size change. Look once more.
    band_dirty_ = true;
    return G_SOURCE_REMOVE;
  }
  t = std::clamp(t, 0.0, 1.0);
  t = t * t * (3.0 - 2.0 * t);
  gtk_adjustment_set_value(adj, scroll_from_ + (scroll_to_ - scroll_from_) * t);
  return G_SOURCE_CONTINUE;
}

void KaraokeOverlay::set_position_ns(std::int64_t position_ns,
                                     std::int64_t output_latency_ns) {
  last_position_ns_ = position_ns;
  last_latency_ns_ = output_latency_ns;
  if (mode_ != Mode::Synced || timed_.empty()) {
    return;
  }
  const std::int64_t heard_ns = position_ns > output_latency_ns
                                    ? position_ns - output_latency_ns
                                    : 0;
  const int idx = lyrics::active_line_index(timed_, heard_ns);
  if (idx == active_index_) {
    return;
  }
  active_index_ = idx;
  restyle();
  queue_scroll();
}

}  // namespace radio::ui

#include "ui/lyrics_window.hpp"

#include "util/log.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>

#include <glib.h>

namespace radio::ui {
namespace {

constexpr std::int32_t kTimingOffsetMaxMs = 5000;
constexpr double kTimingScaleStepMs = 100.0;  // 0.1 s

// Scale axis: left (negative) = slow down, right (positive) = speed up.
// Stored timing_offset_ms is the opposite sign (positive = later/slower).
std::int32_t scale_value_to_timing_offset_ms(std::int32_t scale_ms) {
  return -scale_ms;
}
std::int32_t timing_offset_to_scale_value_ms(std::int32_t offset_ms) {
  return -offset_ms;
}

void style_line(GtkLabel* label, bool active, bool synced) {
  if (!label) {
    return;
  }
  gtk_widget_remove_css_class(GTK_WIDGET(label), "lyrics-active");
  gtk_widget_remove_css_class(GTK_WIDGET(label), "lyrics-dim");
  if (!synced) {
    return;
  }
  if (active) {
    gtk_widget_add_css_class(GTK_WIDGET(label), "lyrics-active");
  } else {
    gtk_widget_add_css_class(GTK_WIDGET(label), "lyrics-dim");
  }
}

std::string pango_escape(const std::string& text) {
  gchar* escaped = g_markup_escape_text(text.c_str(), -1);
  std::string out = escaped ? escaped : text;
  g_free(escaped);
  return out;
}

}  // namespace

LyricsWindow::LyricsWindow(lyrics::LyricsDocument doc, DeleteCb on_delete,
                           SourceSelectedCb on_source_selected,
                           ClosedCb on_closed, OffsetCb on_offset)
    : doc_(std::move(doc)),
      on_delete_(std::move(on_delete)),
      on_source_selected_(std::move(on_source_selected)),
      on_closed_(std::move(on_closed)),
      on_offset_(std::move(on_offset)) {
  timed_ = doc_.timed_lines();
  synced_ = !timed_.empty();
  build();
}

LyricsWindow::~LyricsWindow() {
  if (resync_idle_id_ != 0) {
    g_source_remove(resync_idle_id_);
    resync_idle_id_ = 0;
  }
  open_ = false;
  on_closed_ = {};
  on_delete_ = {};
  on_source_selected_ = {};
  on_offset_ = {};
  root_ = nullptr;
  title_label_ = nullptr;
  artist_label_ = nullptr;
  scroll_ = nullptr;
  lines_box_ = nullptr;
  actions_box_ = nullptr;
  delete_btn_ = nullptr;
  source_row_ = nullptr;
  source_dropdown_ = nullptr;
  timing_box_ = nullptr;
  timing_scale_ = nullptr;
  if (timing_fill_css_) {
    gtk_style_context_remove_provider_for_display(
        gdk_display_get_default(), GTK_STYLE_PROVIDER(timing_fill_css_));
    g_object_unref(timing_fill_css_);
    timing_fill_css_ = nullptr;
  }
  source_label_ = nullptr;
  line_labels_.clear();
  sources_.clear();
  active_index_ = -1;
  active_word_index_ = -1;
  last_position_ns_ = 0;
  last_latency_ns_ = 0;
}

void LyricsWindow::build() {
  static bool css_loaded = false;
  if (!css_loaded) {
    auto* css = gtk_css_provider_new();
    gtk_css_provider_load_from_string(
        css,
        ".lyrics-line {"
        "  margin-top: 4px;"
        "  margin-bottom: 4px;"
        "  opacity: 0.42;"
        "  font-weight: 400;"
        "  transition: opacity 420ms ease-in-out;"
        "}"
        ".lyrics-active {"
        "  opacity: 1;"
        "  font-weight: 600;"
        "}"
        ".lyrics-dim {"
        "  opacity: 0.42;"
        "  font-weight: 400;"
        "}"
        ".lyrics-status {"
        "  opacity: 0.7;"
        "  margin-top: 24px;"
        "}"
        ".lyrics-panel {"
        "  background-color: alpha(@window_bg_color, 1.0);"
        "}"
        ".lyrics-timing-scale trough {"
        "  min-height: 8px;"
        "  background-color: alpha(@theme_fg_color, 0.15);"
        "}"
        /* Native highlight is wrong for a center-zero slider; we paint fill. */
        ".lyrics-timing-scale trough highlight {"
        "  background: none;"
        "  background-color: transparent;"
        "  min-width: 0;"
        "  min-height: 0;"
        "}");
    gtk_style_context_add_provider_for_display(
        gdk_display_get_default(), GTK_STYLE_PROVIDER(css),
        GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_object_unref(css);
    css_loaded = true;
  }

  root_ = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
  gtk_widget_add_css_class(root_, "lyrics-panel");
  gtk_widget_set_size_request(root_, kPreferredWidth, -1);
  gtk_widget_set_hexpand(root_, FALSE);
  gtk_widget_set_vexpand(root_, TRUE);
  gtk_widget_set_margin_top(root_, 8);
  gtk_widget_set_margin_bottom(root_, 8);
  gtk_widget_set_margin_end(root_, 8);

  auto* header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_box_append(GTK_BOX(root_), header);

  title_label_ = GTK_LABEL(gtk_label_new("Lyrics"));
  gtk_label_set_ellipsize(title_label_, PANGO_ELLIPSIZE_END);
  gtk_label_set_xalign(title_label_, 0.0f);
  gtk_widget_set_hexpand(GTK_WIDGET(title_label_), TRUE);
  gtk_box_append(GTK_BOX(header), GTK_WIDGET(title_label_));

  auto* close_btn = gtk_button_new_from_icon_name("window-close-symbolic");
  gtk_widget_set_tooltip_text(close_btn, "Hide lyrics");
  gtk_widget_add_css_class(close_btn, "flat");
  gtk_box_append(GTK_BOX(header), close_btn);
  g_signal_connect_swapped(close_btn, "clicked",
                           G_CALLBACK(+[](gpointer self) {
                             static_cast<LyricsWindow*>(self)->close();
                           }),
                           this);

  artist_label_ = GTK_LABEL(gtk_label_new(""));
  gtk_widget_add_css_class(GTK_WIDGET(artist_label_), "dim-label");
  gtk_widget_set_halign(GTK_WIDGET(artist_label_), GTK_ALIGN_START);
  gtk_label_set_ellipsize(artist_label_, PANGO_ELLIPSIZE_END);
  gtk_box_append(GTK_BOX(root_), GTK_WIDGET(artist_label_));

  scroll_ = GTK_SCROLLED_WINDOW(gtk_scrolled_window_new());
  gtk_widget_set_vexpand(GTK_WIDGET(scroll_), TRUE);
  gtk_widget_set_hexpand(GTK_WIDGET(scroll_), TRUE);
  gtk_scrolled_window_set_policy(scroll_, GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
  gtk_box_append(GTK_BOX(root_), GTK_WIDGET(scroll_));

  lines_box_ = GTK_BOX(gtk_box_new(GTK_ORIENTATION_VERTICAL, 2));
  gtk_widget_set_margin_start(GTK_WIDGET(lines_box_), 4);
  gtk_widget_set_margin_end(GTK_WIDGET(lines_box_), 4);
  gtk_scrolled_window_set_child(scroll_, GTK_WIDGET(lines_box_));

  actions_box_ = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
  gtk_box_append(GTK_BOX(root_), actions_box_);

  delete_btn_ = gtk_button_new_with_label("Delete lyrics");
  gtk_widget_set_tooltip_text(
      delete_btn_,
      "Remove these lyrics and fetch another match");
  gtk_widget_add_css_class(delete_btn_, "destructive-action");
  gtk_box_append(GTK_BOX(actions_box_), delete_btn_);
  g_signal_connect_swapped(
      delete_btn_, "clicked", G_CALLBACK(+[](gpointer self) {
        auto* w = static_cast<LyricsWindow*>(self);
        util::log_info("lyrics", "ui delete id=" + w->doc_.song_id +
                                     " external_id=" +
                                     std::to_string(w->doc_.external_id));
        if (w->on_delete_) {
          w->on_delete_();
        }
      }),
      this);

  source_row_ = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
  gtk_box_append(GTK_BOX(actions_box_), source_row_);
  auto* source_heading = gtk_label_new("Available sources");
  gtk_widget_add_css_class(source_heading, "dim-label");
  gtk_widget_set_halign(source_heading, GTK_ALIGN_START);
  gtk_box_append(GTK_BOX(source_row_), source_heading);

  GtkStringList* model = gtk_string_list_new(nullptr);
  source_dropdown_ = GTK_DROP_DOWN(gtk_drop_down_new(G_LIST_MODEL(model), nullptr));
  gtk_widget_set_tooltip_text(
      GTK_WIDGET(source_dropdown_),
      "Choose another LRCLIB match if timing or lyrics look wrong");
  gtk_box_append(GTK_BOX(source_row_), GTK_WIDGET(source_dropdown_));
  g_signal_connect_swapped(
      source_dropdown_, "notify::selected",
      G_CALLBACK(+[](gpointer self) {
        static_cast<LyricsWindow*>(self)->on_source_dropdown_changed();
      }),
      this);

  timing_box_ = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_widget_set_hexpand(timing_box_, TRUE);
  gtk_box_append(GTK_BOX(actions_box_), timing_box_);

  auto* slow_down = gtk_label_new("Slow down");
  gtk_widget_add_css_class(slow_down, "dim-label");
  gtk_widget_set_tooltip_text(
      slow_down, "Show lyrics later (when the highlight feels early)");
  gtk_box_append(GTK_BOX(timing_box_), slow_down);

  // Scale: left/negative = slow down, right/positive = speed up, center = 0.
  // timing_offset_ms uses the opposite sign (positive = later/slower).
  timing_scale_ = GTK_SCALE(gtk_scale_new_with_range(
      GTK_ORIENTATION_HORIZONTAL, -kTimingOffsetMaxMs, kTimingOffsetMaxMs,
      kTimingScaleStepMs));
  gtk_scale_set_draw_value(timing_scale_, FALSE);
  // Disable native origin fill; we paint center→thumb ourselves.
  gtk_scale_set_has_origin(timing_scale_, FALSE);
  gtk_widget_add_css_class(GTK_WIDGET(timing_scale_), "lyrics-timing-scale");
  gtk_widget_set_hexpand(GTK_WIDGET(timing_scale_), TRUE);
  gtk_widget_set_tooltip_text(
      GTK_WIDGET(timing_scale_),
      "Drag to shift lyric timing. Left = slower, right = faster.");
  timing_fill_css_ = gtk_css_provider_new();
  gtk_style_context_add_provider_for_display(
      gdk_display_get_default(), GTK_STYLE_PROVIDER(timing_fill_css_),
      GTK_STYLE_PROVIDER_PRIORITY_APPLICATION + 10);
  gtk_box_append(GTK_BOX(timing_box_), GTK_WIDGET(timing_scale_));
  g_signal_connect_swapped(
      timing_scale_, "value-changed",
      G_CALLBACK(+[](gpointer self) {
        static_cast<LyricsWindow*>(self)->on_timing_scale_changed();
      }),
      this);

  auto* speed_up = gtk_label_new("Speed up");
  gtk_widget_add_css_class(speed_up, "dim-label");
  gtk_widget_set_tooltip_text(
      speed_up, "Show lyrics earlier (when the highlight feels late)");
  gtk_box_append(GTK_BOX(timing_box_), speed_up);

  source_label_ = GTK_LABEL(gtk_label_new(""));
  gtk_widget_add_css_class(GTK_WIDGET(source_label_), "dim-label");
  gtk_widget_set_halign(GTK_WIDGET(source_label_), GTK_ALIGN_START);
  gtk_label_set_ellipsize(source_label_, PANGO_ELLIPSIZE_END);
  gtk_label_set_xalign(source_label_, 0.0f);
  gtk_box_append(GTK_BOX(root_), GTK_WIDGET(source_label_));

  set_header(doc_.artist, doc_.title);
  if (doc_.has_displayable()) {
    rebuild_lines();
    set_actions_visible(true);
  } else {
    show_status_message("Loading lyrics…");
    set_actions_visible(false);
  }
  sync_timing_scale();
  update_source_label();
  update_source_dropdown();
}

void LyricsWindow::present() {
  open_ = true;
  if (root_) {
    gtk_widget_set_visible(root_, TRUE);
  }
  // Value set during build() can be lost before the scale is parented/mapped;
  // re-apply the saved offset now and once more on the next idle.
  sync_timing_scale();
  if (resync_idle_id_ != 0) {
    g_source_remove(resync_idle_id_);
  }
  resync_idle_id_ = g_idle_add(
      +[](gpointer self) -> gboolean {
        auto* w = static_cast<LyricsWindow*>(self);
        w->resync_idle_id_ = 0;
        if (w->open_ && w->timing_scale_) {
          w->sync_timing_scale();
        }
        return G_SOURCE_REMOVE;
      },
      this);
  util::log_info("lyrics", "panel open id=" + doc_.song_id + " synced=" +
                               (synced_ ? "true" : "false") + " lines=" +
                               std::to_string(synced_ ? timed_.size()
                                                      : line_labels_.size()) +
                               " external_id=" +
                               std::to_string(doc_.external_id) +
                               " timing_offset_ms=" +
                               std::to_string(doc_.timing_offset_ms));
}

void LyricsWindow::set_header(const std::string& artist,
                              const std::string& title) {
  if (title_label_) {
    const std::string text =
        title.empty() ? "Lyrics" : ("Lyrics — " + title);
    gtk_label_set_text(title_label_, text.c_str());
  }
  if (artist_label_) {
    gtk_label_set_text(artist_label_, artist.c_str());
    gtk_widget_set_visible(GTK_WIDGET(artist_label_),
                           artist.empty() ? FALSE : TRUE);
  }
}

void LyricsWindow::reset_song_state() {
  active_index_ = -1;
  active_word_index_ = -1;
  last_position_ns_ = 0;
  last_latency_ns_ = 0;
  timed_.clear();
  synced_ = false;
  sources_.clear();
  doc_ = {};
  sync_timing_scale();
  update_source_label();
  update_source_dropdown();
}

void LyricsWindow::clear_lines() {
  line_labels_.clear();
  active_index_ = -1;
  active_word_index_ = -1;
  timed_.clear();
  synced_ = false;
  if (!lines_box_) {
    return;
  }
  while (auto* child = gtk_widget_get_first_child(GTK_WIDGET(lines_box_))) {
    gtk_box_remove(lines_box_, child);
  }
}

void LyricsWindow::show_status_message(const std::string& message) {
  clear_lines();
  if (!lines_box_) {
    return;
  }
  auto* label = GTK_LABEL(gtk_label_new(message.c_str()));
  gtk_label_set_wrap(label, TRUE);
  gtk_label_set_xalign(label, 0.0f);
  gtk_widget_add_css_class(GTK_WIDGET(label), "lyrics-status");
  gtk_widget_add_css_class(GTK_WIDGET(label), "dim-label");
  gtk_box_append(lines_box_, GTK_WIDGET(label));
}

void LyricsWindow::set_actions_visible(bool visible) {
  if (actions_box_) {
    gtk_widget_set_visible(actions_box_, visible ? TRUE : FALSE);
  }
  if (timing_box_) {
    gtk_widget_set_visible(timing_box_,
                           (visible && synced_) ? TRUE : FALSE);
  }
  if (source_row_) {
    gtk_widget_set_visible(source_row_,
                           (visible && !sources_.empty()) ? TRUE : FALSE);
  }
}

void LyricsWindow::update_timing_scale_fill() {
  if (!timing_scale_ || !timing_fill_css_) {
    return;
  }
  const double min_v = static_cast<double>(-kTimingOffsetMaxMs);
  const double max_v = static_cast<double>(kTimingOffsetMaxMs);
  const double value = gtk_range_get_value(GTK_RANGE(timing_scale_));
  const double span = max_v - min_v;
  // Percent along the trough from the left edge.
  const double thumb_pct = ((value - min_v) / span) * 100.0;
  const double zero_pct = ((0.0 - min_v) / span) * 100.0;
  const double lo = std::min(zero_pct, thumb_pct);
  const double hi = std::max(zero_pct, thumb_pct);

  char css[768];
  if (std::abs(hi - lo) < 0.05) {
    // At zero: fully grey trough, no accent band.
    std::snprintf(
        css, sizeof(css),
        ".lyrics-timing-scale trough {"
        "  background-image: none;"
        "  background-color: alpha(@theme_fg_color, 0.15);"
        "}"
        ".lyrics-timing-scale trough highlight {"
        "  background: none;"
        "  background-color: transparent;"
        "}");
  } else {
    // Accent only between center (0) and the thumb; grey elsewhere.
    std::snprintf(
        css, sizeof(css),
        ".lyrics-timing-scale trough {"
        "  background-image: linear-gradient(to right,"
        "    alpha(@theme_fg_color, 0.15) 0%%,"
        "    alpha(@theme_fg_color, 0.15) %.4f%%,"
        "    @accent_bg_color %.4f%%,"
        "    @accent_bg_color %.4f%%,"
        "    alpha(@theme_fg_color, 0.15) %.4f%%,"
        "    alpha(@theme_fg_color, 0.15) 100%%);"
        "}"
        ".lyrics-timing-scale trough highlight {"
        "  background: none;"
        "  background-color: transparent;"
        "}",
        lo, lo, hi, hi);
  }
  gtk_css_provider_load_from_string(timing_fill_css_, css);
}

void LyricsWindow::sync_timing_scale() {
  if (!timing_scale_) {
    return;
  }
  doc_.apply_saved_timing_offset();
  const auto scale_ms =
      timing_offset_to_scale_value_ms(doc_.timing_offset_ms);
  updating_timing_ = true;
  GtkAdjustment* adj =
      gtk_range_get_adjustment(GTK_RANGE(timing_scale_));
  if (adj) {
    gtk_adjustment_set_value(adj, static_cast<double>(scale_ms));
  } else {
    gtk_range_set_value(GTK_RANGE(timing_scale_),
                        static_cast<double>(scale_ms));
  }
  updating_timing_ = false;
  update_timing_scale_fill();
  util::log_debug("lyrics", "timing scale sync id=" + doc_.song_id +
                                " offset_ms=" +
                                std::to_string(doc_.timing_offset_ms) +
                                " scale_ms=" + std::to_string(scale_ms));
}

void LyricsWindow::on_timing_scale_changed() {
  if (!timing_scale_) {
    return;
  }
  update_timing_scale_fill();
  if (updating_timing_ || !synced_) {
    return;
  }
  const double raw = gtk_range_get_value(GTK_RANGE(timing_scale_));
  const auto snapped = static_cast<std::int32_t>(
      std::lround(raw / kTimingScaleStepMs) * kTimingScaleStepMs);
  set_timing_offset_ms(scale_value_to_timing_offset_ms(snapped));
}

void LyricsWindow::update_source_label() {
  if (!source_label_) {
    return;
  }
  std::string label;
  if (doc_.source == "lrclib") {
    label = "Source: LRCLIB";
    if (doc_.external_id > 0) {
      label += " #" + std::to_string(doc_.external_id);
    }
    if (doc_.has_word_sync) {
      label += " · word sync";
    } else if (!doc_.synced_lrc.empty() || !doc_.lyricsfile.empty()) {
      label += " · synced";
    } else if (doc_.has_displayable()) {
      label += " · plain";
    }
  } else if (doc_.source == "user") {
    label = "Source: removed by user";
  } else if (!doc_.source.empty() && doc_.source != "error" &&
             doc_.source != "no_alternate") {
    label = "Source: " + doc_.source;
  }

  if (label.empty()) {
    gtk_label_set_text(source_label_, "");
    gtk_widget_set_visible(GTK_WIDGET(source_label_), FALSE);
    return;
  }
  gtk_label_set_text(source_label_, label.c_str());
  gtk_widget_set_visible(GTK_WIDGET(source_label_), TRUE);
}

void LyricsWindow::update_source_dropdown() {
  if (!source_dropdown_) {
    return;
  }
  updating_sources_ = true;
  GtkStringList* model = gtk_string_list_new(nullptr);
  guint selected = GTK_INVALID_LIST_POSITION;
  for (std::size_t i = 0; i < sources_.size(); ++i) {
    gtk_string_list_append(model, sources_[i].label().c_str());
    if (sources_[i].external_id == doc_.external_id) {
      selected = static_cast<guint>(i);
    }
  }
  gtk_drop_down_set_model(source_dropdown_, G_LIST_MODEL(model));
  if (selected != GTK_INVALID_LIST_POSITION) {
    gtk_drop_down_set_selected(source_dropdown_, selected);
  }
  updating_sources_ = false;
  if (source_row_) {
    const bool show = doc_.has_displayable() && !sources_.empty();
    gtk_widget_set_visible(source_row_, show ? TRUE : FALSE);
  }
}

void LyricsWindow::on_source_dropdown_changed() {
  if (updating_sources_ || !source_dropdown_ || !on_source_selected_) {
    return;
  }
  const guint selected = gtk_drop_down_get_selected(source_dropdown_);
  if (selected == GTK_INVALID_LIST_POSITION ||
      selected >= sources_.size()) {
    return;
  }
  const std::int64_t id = sources_[selected].external_id;
  if (id <= 0 || id == doc_.external_id) {
    return;
  }
  util::log_info("lyrics", "ui select source id=" + doc_.song_id +
                               " external_id=" + std::to_string(id));
  on_source_selected_(id);
}

void LyricsWindow::set_sources(std::vector<lyrics::LyricsSourceOption> sources,
                               std::int64_t selected_external_id) {
  sources_ = std::move(sources);
  if (selected_external_id > 0) {
    doc_.external_id = selected_external_id;
  }
  update_source_dropdown();
  update_source_label();
}

void LyricsWindow::set_timing_offset_ms(std::int32_t offset_ms) {
  if (!synced_) {
    return;
  }
  const std::int32_t next =
      std::clamp(offset_ms, -kTimingOffsetMaxMs, kTimingOffsetMaxMs);
  if (next == doc_.timing_offset_ms) {
    return;
  }
  doc_.timing_offset_ms = next;
  doc_.remember_timing_offset();
  timed_ = doc_.timed_lines();
  active_index_ = -1;
  active_word_index_ = -1;
  sync_timing_scale();
  util::log_info("lyrics", "ui timing offset id=" + doc_.song_id +
                               " external_id=" +
                               std::to_string(doc_.external_id) +
                               " offset_ms=" +
                               std::to_string(doc_.timing_offset_ms));
  if (on_offset_) {
    on_offset_(doc_.timing_offset_ms);
  }
  set_position_ns(last_position_ns_, last_latency_ns_);
}

void LyricsWindow::show_loading(const std::string& artist,
                               const std::string& title) {
  reset_song_state();
  doc_.artist = artist;
  doc_.title = title;
  set_header(artist, title);
  show_status_message("Loading lyrics…");
  set_actions_visible(false);
  util::log_debug("lyrics", "panel loading title=\"" + title + "\"");
}

void LyricsWindow::set_document(lyrics::LyricsDocument doc) {
  // Drop prior-song karaoke state before installing the new document.
  active_index_ = -1;
  active_word_index_ = -1;
  last_position_ns_ = 0;
  last_latency_ns_ = 0;
  doc_ = std::move(doc);
  doc_.apply_saved_timing_offset();
  timed_ = doc_.timed_lines();
  synced_ = !timed_.empty();
  set_header(doc_.artist, doc_.title);
  rebuild_lines();
  set_actions_visible(doc_.has_displayable());
  sync_timing_scale();
  update_source_label();
  update_source_dropdown();
  util::log_debug(
      "lyrics",
      "panel refresh id=" + doc_.song_id + " synced=" +
          (synced_ ? "true" : "false") + " word_sync=" +
          (doc_.has_word_sync ? "true" : "false") + " lines=" +
          std::to_string(synced_ ? timed_.size() : line_labels_.size()) +
          " external_id=" + std::to_string(doc_.external_id) +
          " timing_offset_ms=" + std::to_string(doc_.timing_offset_ms));
}

void LyricsWindow::show_unavailable(const std::string& artist,
                                    const std::string& title,
                                    const std::string& message) {
  reset_song_state();
  doc_.artist = artist;
  doc_.title = title;
  set_header(artist, title);
  show_status_message(message);
  set_actions_visible(false);
  util::log_info("lyrics", "panel unavailable title=\"" + title +
                               "\" msg=\"" + message + "\"");
}

void LyricsWindow::render_line_label(std::size_t line_index, int active_word) {
  if (line_index >= line_labels_.size() || line_index >= timed_.size()) {
    return;
  }
  auto* label = line_labels_[line_index];
  const auto& line = timed_[line_index];
  if (line.words.empty() || active_word < 0) {
    gtk_label_set_text(label, line.text.c_str());
    return;
  }
  std::string markup;
  for (std::size_t i = 0; i < line.words.size(); ++i) {
    const std::string escaped = pango_escape(line.words[i].text);
    if (static_cast<int>(i) == active_word) {
      markup += "<b><span underline=\"single\">";
      markup += escaped;
      markup += "</span></b>";
    } else {
      markup += escaped;
    }
  }
  gtk_label_set_markup(label, markup.c_str());
}

void LyricsWindow::rebuild_lines() {
  clear_lines();
  if (!lines_box_) {
    return;
  }

  timed_ = doc_.timed_lines();
  synced_ = !timed_.empty();

  if (synced_) {
    for (const auto& line : timed_) {
      auto* label = GTK_LABEL(gtk_label_new(line.text.c_str()));
      gtk_label_set_wrap(label, TRUE);
      gtk_label_set_xalign(label, 0.0f);
      gtk_label_set_use_markup(label, TRUE);
      gtk_widget_add_css_class(GTK_WIDGET(label), "lyrics-line");
      style_line(label, false, true);
      gtk_box_append(lines_box_, GTK_WIDGET(label));
      line_labels_.push_back(label);
    }
  } else {
    const std::string text = doc_.display_plain();
    auto* label = GTK_LABEL(gtk_label_new(text.c_str()));
    gtk_label_set_wrap(label, TRUE);
    gtk_label_set_xalign(label, 0.0f);
    gtk_label_set_selectable(label, TRUE);
    gtk_box_append(lines_box_, GTK_WIDGET(label));
    line_labels_.push_back(label);
  }
}

void LyricsWindow::set_position_ns(std::int64_t position_ns,
                                   std::int64_t output_latency_ns) {
  last_position_ns_ = position_ns;
  last_latency_ns_ = output_latency_ns;
  if (!synced_ || !open_ || !root_) {
    return;
  }
  // Position leads audible output; subtract sink/device latency so the
  // highlight tracks what you hear (common karaoke-player approach).
  const std::int64_t heard_ns =
      position_ns > output_latency_ns ? position_ns - output_latency_ns : 0;
  const int idx = lyrics::active_line_index(timed_, heard_ns);
  if (idx != active_index_) {
    update_highlight(idx);
  }
  if (idx >= 0 && idx < static_cast<int>(timed_.size())) {
    const int word =
        lyrics::active_word_index(timed_[static_cast<std::size_t>(idx)],
                                  heard_ns);
    update_word_highlight(idx, word);
  } else {
    update_word_highlight(-1, -1);
  }
}

void LyricsWindow::update_word_highlight(int line_index, int word_index) {
  if (line_index == active_index_ && word_index == active_word_index_) {
    return;
  }
  if (active_index_ >= 0 &&
      active_index_ < static_cast<int>(timed_.size()) &&
      !timed_[static_cast<std::size_t>(active_index_)].words.empty()) {
    render_line_label(static_cast<std::size_t>(active_index_), -1);
  }
  active_word_index_ = word_index;
  if (line_index >= 0 && line_index < static_cast<int>(timed_.size()) &&
      !timed_[static_cast<std::size_t>(line_index)].words.empty()) {
    render_line_label(static_cast<std::size_t>(line_index), word_index);
  }
}

void LyricsWindow::update_highlight(int index) {
  if (index == active_index_) {
    return;
  }
  if (active_index_ >= 0 &&
      active_index_ < static_cast<int>(line_labels_.size())) {
    style_line(line_labels_[static_cast<std::size_t>(active_index_)], false,
               true);
    if (active_index_ < static_cast<int>(timed_.size()) &&
        !timed_[static_cast<std::size_t>(active_index_)].words.empty()) {
      render_line_label(static_cast<std::size_t>(active_index_), -1);
    }
  }
  active_index_ = index;
  active_word_index_ = -1;
  if (active_index_ < 0 ||
      active_index_ >= static_cast<int>(line_labels_.size())) {
    return;
  }
  auto* label = line_labels_[static_cast<std::size_t>(active_index_)];
  style_line(label, true, true);

  // Only scroll when the active line nears the bottom of the viewport.
  GtkAdjustment* vadj = gtk_scrolled_window_get_vadjustment(scroll_);
  if (!vadj || !GTK_IS_WIDGET(label)) {
    return;
  }
  const double page = gtk_adjustment_get_page_size(vadj);
  const double upper = gtk_adjustment_get_upper(vadj);
  const double value = gtk_adjustment_get_value(vadj);
  graphene_rect_t bounds;
  if (!gtk_widget_compute_bounds(GTK_WIDGET(label), GTK_WIDGET(lines_box_),
                                 &bounds)) {
    return;
  }
  const double line_top = bounds.origin.y;
  const double line_bottom = bounds.origin.y + bounds.size.height;
  const double view_top = value;
  const double view_bottom = value + page;
  const double max_scroll = std::max(0.0, upper - page);

  if (line_bottom < view_top) {
    gtk_adjustment_set_value(
        vadj, std::clamp(line_top - (page * 0.2), 0.0, max_scroll));
    return;
  }

  const double bottom_zone = view_bottom - (page * 0.25);
  if (line_bottom <= bottom_zone) {
    return;
  }
  const double target = line_top - (page * 0.45);
  gtk_adjustment_set_value(vadj, std::clamp(target, 0.0, max_scroll));
}

void LyricsWindow::close() {
  if (!open_ && !root_) {
    return;
  }
  const bool was_open = open_;
  open_ = false;
  if (root_) {
    gtk_widget_set_visible(root_, FALSE);
  }
  if (was_open) {
    util::log_debug("lyrics", "panel closed id=" + doc_.song_id);
    if (on_closed_) {
      on_closed_();
    }
  }
}

}  // namespace radio::ui

#include "ui/dj_window.hpp"

#include "app_icon.hpp"
#include "queue/queue_timing.hpp"
#include "util/log.hpp"
#include "util/main_loop_watchdog.hpp"
#include "util/safe.hpp"

#include <adwaita.h>

#include <algorithm>
#include <cstddef>
#include <limits>

namespace radio::ui {
namespace {

constexpr std::size_t kNpos = std::numeric_limits<std::size_t>::max();
constexpr std::size_t kSongCacheLimit = 20000;
constexpr int kSearchDelayMs = 300;
constexpr int kRandomCount = 100;
constexpr std::int64_t kSecondNs = 1'000'000'000LL;
constexpr int kCoverPx = 40;  // row album art

const char* kCss = R"(
.dj-drop-before { box-shadow: inset 0 3px 0 0 @accent_bg_color; }
.dj-drop-after { box-shadow: inset 0 -3px 0 0 @accent_bg_color; }
.dj-header { font-weight: bold; opacity: 0.75; margin-top: 6px; }
.dj-start, .dj-duration { font-feature-settings: "tnum"; }
.dj-now-title { font-weight: bold; font-size: 1.15em; }
.dj-handle { opacity: 0.5; }
.dj-cover { border-radius: 4px; }
)";

std::string join_subtitle(const std::string& a, const std::string& b) {
  if (a.empty()) {
    return b;
  }
  if (b.empty()) {
    return a;
  }
  return a + " — " + b;
}

// "123:songid" -> (123, "songid").
bool split_pos_id(const std::string& arg, std::size_t* pos, std::string* id) {
  const auto colon = arg.find(':');
  if (colon == std::string::npos || colon == 0) {
    return false;
  }
  try {
    *pos = static_cast<std::size_t>(std::stoull(arg.substr(0, colon)));
  } catch (...) {
    return false;
  }
  *id = arg.substr(colon + 1);
  return !id->empty();
}

GtkWidget* row_of(GtkWidget* widget, GtkWidget* stop) {
  for (GtkWidget* w = widget; w != nullptr && w != stop; w = gtk_widget_get_parent(w)) {
    if (g_object_get_data(G_OBJECT(w), "dj-item") != nullptr) {
      return w;
    }
  }
  return nullptr;
}

GtkListItem* item_of(GtkWidget* row) {
  return row ? static_cast<GtkListItem*>(g_object_get_data(G_OBJECT(row), "dj-item"))
             : nullptr;
}

GtkWidget* label_child(GtkWidget* row, const char* key) {
  return static_cast<GtkWidget*>(g_object_get_data(G_OBJECT(row), key));
}

GtkWidget* make_label(const char* css, bool expand, PangoEllipsizeMode ellipsize) {
  auto* label = gtk_label_new("");
  gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
  gtk_label_set_ellipsize(GTK_LABEL(label), ellipsize);
  gtk_widget_set_hexpand(label, expand);
  if (css) {
    gtk_widget_add_css_class(label, css);
  }
  return label;
}

// A button that runs DjWindow::on_selection_button(<name>).
GtkWidget* selection_button(const char* label, const char* tooltip, DjWindow* self,
                            void (*cb)(GtkButton*, gpointer)) {
  auto* b = gtk_button_new_with_label(label);
  gtk_widget_set_tooltip_text(b, tooltip);
  gtk_widget_set_sensitive(b, FALSE);
  g_signal_connect(b, "clicked", G_CALLBACK(cb), self);
  return b;
}

}  // namespace

DjWindow::DjWindow(DjHost& host, ClosedCb on_closed)
    : host_(host),
      on_closed_(std::move(on_closed)),
      covers_(std::make_unique<RowCovers>(host.dj_client(), kCoverPx)) {
  install_css();
  build_ui();
  install_actions();
  util::log_info("dj", "window open");
  show_view(BrowseView{BrowseKind::Artists, {}, "Artists"}, false);
  sync_queue_rows();
  refresh_now_playing();
  state_changed();
  refresh_timing();
  timing_id_ = g_timeout_add_seconds_full(
      G_PRIORITY_DEFAULT_IDLE, 1,
      +[](gpointer self) -> gboolean {
        static_cast<DjWindow*>(self)->refresh_timing();
        return G_SOURCE_CONTINUE;
      },
      this, nullptr);
}

DjWindow::~DjWindow() {
  *alive_ = false;
  teardown();
}

void DjWindow::teardown() {
  // Pending network replies must not touch widgets from here on.
  *alive_ = false;
  covers_.reset();  // drops queued cover loads and their image refs
  if (timing_id_) {
    g_source_remove(timing_id_);
    timing_id_ = 0;
  }
  if (timing_idle_id_) {
    g_source_remove(timing_idle_id_);
    timing_idle_id_ = 0;
  }
  // Popovers are parented to the list views; unparent them before the
  // lists are disposed.
  for (GtkWidget** popover : {&browser_menu_, &queue_menu_}) {
    if (*popover) {
      gtk_widget_unparent(*popover);
      *popover = nullptr;
    }
  }
  bound_queue_items_.clear();
  drop_row_ = nullptr;
  if (window_) {
    GtkWindow* w = window_;
    window_ = nullptr;
    if (!closing_) {
      gtk_window_destroy(w);
    }
  }
}

void DjWindow::present() {
  if (window_) {
    gtk_window_present(window_);
  }
}

void DjWindow::note(const std::string& what) {
  util::watchdog_note("dj " + what);
  util::log_info("dj", what);
}

void DjWindow::install_css() {
  static bool installed = false;
  if (installed || gdk_display_get_default() == nullptr) {
    return;
  }
  installed = true;
  auto* provider = gtk_css_provider_new();
  gtk_css_provider_load_from_string(provider, kCss);
  gtk_style_context_add_provider_for_display(
      gdk_display_get_default(), GTK_STYLE_PROVIDER(provider),
      GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
  g_object_unref(provider);
}

// ---- layout ----------------------------------------------------------------

void DjWindow::build_ui() {
  window_ = GTK_WINDOW(adw_window_new());
  gtk_window_set_title(window_, kTitle);
  gtk_window_set_default_size(window_, 1100, 720);
  radio::apply_window_icon(window_);
  g_signal_connect(window_, "close-request",
                   G_CALLBACK(+[](GtkWindow*, gpointer self) -> gboolean {
                     auto* w = static_cast<DjWindow*>(self);
                     w->note("window close");
                     w->closing_ = true;
                     w->teardown();  // GTK destroys the window after this
                     if (w->on_closed_) {
                       util::invoke_nothrow(w->on_closed_);
                     }
                     return FALSE;
                   }),
                   this);

  auto* toolbar = adw_toolbar_view_new();
  auto* header = adw_header_bar_new();
  adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(toolbar), header);
  adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(toolbar), build_top_bar());

  auto* paned = gtk_paned_new(GTK_ORIENTATION_HORIZONTAL);
  gtk_paned_set_start_child(GTK_PANED(paned), build_browser());
  gtk_paned_set_end_child(GTK_PANED(paned), build_queue());
  gtk_paned_set_position(GTK_PANED(paned), 520);
  gtk_paned_set_shrink_start_child(GTK_PANED(paned), FALSE);
  gtk_paned_set_shrink_end_child(GTK_PANED(paned), FALSE);
  adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(toolbar), paned);
  adw_window_set_content(ADW_WINDOW(window_), toolbar);

  auto* keys = gtk_shortcut_controller_new();
  gtk_shortcut_controller_set_scope(GTK_SHORTCUT_CONTROLLER(keys), GTK_SHORTCUT_SCOPE_LOCAL);
  gtk_shortcut_controller_add_shortcut(
      GTK_SHORTCUT_CONTROLLER(keys),
      gtk_shortcut_new(gtk_keyval_trigger_new(GDK_KEY_w, GDK_CONTROL_MASK),
                       gtk_named_action_new("window.close")));
  gtk_shortcut_controller_add_shortcut(
      GTK_SHORTCUT_CONTROLLER(keys),
      gtk_shortcut_new(
          gtk_keyval_trigger_new(GDK_KEY_f, GDK_CONTROL_MASK),
          gtk_callback_action_new(
              +[](GtkWidget*, GVariant*, gpointer self) -> gboolean {
                auto* w = static_cast<DjWindow*>(self);
                if (w->search_entry_) {
                  gtk_widget_grab_focus(GTK_WIDGET(w->search_entry_));
                }
                return TRUE;
              },
              this, nullptr)));
  gtk_widget_add_controller(GTK_WIDGET(window_), keys);
}

// Prev / play-pause / next and the time, shown over the queue list.
GtkWidget* DjWindow::build_transport() {
  auto* bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_widget_set_margin_top(bar, 4);

  auto* linked = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_widget_add_css_class(linked, "linked");
  gtk_box_append(GTK_BOX(bar), linked);
  auto make_button = [&](const char* icon, const char* name, void (DjHost::*fn)()) {
    auto* b = gtk_button_new_from_icon_name(icon);
    gtk_widget_set_tooltip_text(b, name);
    gtk_accessible_update_property(GTK_ACCESSIBLE(b), GTK_ACCESSIBLE_PROPERTY_LABEL, name, -1);
    struct Bound {
      DjWindow* self;
      void (DjHost::*fn)();
      const char* name;
    };
    g_signal_connect_data(
        b, "clicked", G_CALLBACK(+[](GtkButton*, gpointer p) {
          auto* d = static_cast<Bound*>(p);
          d->self->note(std::string{"transport "} + d->name);
          (d->self->host_.*(d->fn))();
        }),
        new Bound{this, fn, name}, +[](gpointer p, GClosure*) { delete static_cast<Bound*>(p); },
        G_CONNECT_DEFAULT);
    gtk_box_append(GTK_BOX(linked), b);
    return GTK_BUTTON(b);
  };
  make_button("media-skip-backward-symbolic", "Previous", &DjHost::dj_prev);
  play_button_ = make_button("media-playback-start-symbolic", "Play/Pause", &DjHost::dj_play_pause);
  make_button("media-skip-forward-symbolic", "Next", &DjHost::dj_next);

  time_label_ = GTK_LABEL(make_label("dj-duration", true, PANGO_ELLIPSIZE_NONE));
  gtk_widget_set_margin_start(GTK_WIDGET(time_label_), 6);
  gtk_box_append(GTK_BOX(bar), GTK_WIDGET(time_label_));
  return bar;
}

// Mixing settings: crossfade and EQ.
GtkWidget* DjWindow::build_top_bar() {
  auto* bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_widget_set_margin_start(bar, 12);
  gtk_widget_set_margin_end(bar, 12);
  gtk_widget_set_margin_top(bar, 6);
  gtk_widget_set_margin_bottom(bar, 6);
  gtk_widget_set_halign(bar, GTK_ALIGN_END);

  crossfade_label_ = GTK_LABEL(gtk_label_new("Crossfade"));
  gtk_widget_set_margin_start(GTK_WIDGET(crossfade_label_), 12);
  gtk_box_append(GTK_BOX(bar), GTK_WIDGET(crossfade_label_));
  crossfade_spin_ = GTK_SPIN_BUTTON(gtk_spin_button_new_with_range(0, 12, 1));
  gtk_widget_set_tooltip_text(GTK_WIDGET(crossfade_spin_),
                              "Seconds to overlap songs. 0 plays them back to back "
                              "with no gap (gapless).");
  gtk_accessible_update_property(GTK_ACCESSIBLE(crossfade_spin_),
                                 GTK_ACCESSIBLE_PROPERTY_LABEL, "Crossfade seconds", -1);
  updating_spin_ = true;
  gtk_spin_button_set_value(crossfade_spin_, host_.dj_crossfade_seconds());
  updating_spin_ = false;
  g_signal_connect(crossfade_spin_, "value-changed",
                   G_CALLBACK(+[](GtkSpinButton* spin, gpointer self) {
                     auto* w = static_cast<DjWindow*>(self);
                     if (w->updating_spin_) {
                       return;
                     }
                     const int seconds = gtk_spin_button_get_value_as_int(spin);
                     w->note("crossfade seconds=" + std::to_string(seconds));
                     w->host_.dj_set_crossfade_seconds(seconds);
                     w->refresh_timing();
                   }),
                   this);
  gtk_box_append(GTK_BOX(bar), GTK_WIDGET(crossfade_spin_));

  eq_button_ = GTK_BUTTON(gtk_button_new_with_label("EQ"));
  gtk_widget_set_tooltip_text(GTK_WIDGET(eq_button_), "Equalizer");
  g_signal_connect(eq_button_, "clicked", G_CALLBACK(+[](GtkButton*, gpointer self) {
                     auto* w = static_cast<DjWindow*>(self);
                     w->note("eq open");
                     w->host_.dj_open_eq(w->window_);
                   }),
                   this);
  gtk_box_append(GTK_BOX(bar), GTK_WIDGET(eq_button_));
  return bar;
}

GtkWidget* DjWindow::build_browser() {
  auto* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
  gtk_widget_set_margin_start(box, 12);
  gtk_widget_set_margin_end(box, 6);
  gtk_widget_set_margin_bottom(box, 12);
  gtk_widget_set_size_request(box, 320, -1);

  search_entry_ = GTK_SEARCH_ENTRY(gtk_search_entry_new());
  gtk_search_entry_set_search_delay(search_entry_, kSearchDelayMs);
  gtk_search_entry_set_placeholder_text(search_entry_, "Search artists, albums, songs");
  gtk_accessible_update_property(GTK_ACCESSIBLE(search_entry_), GTK_ACCESSIBLE_PROPERTY_LABEL,
                                 "Search library", -1);
  g_signal_connect(search_entry_, "search-changed",
                   G_CALLBACK(+[](GtkSearchEntry*, gpointer self) {
                     static_cast<DjWindow*>(self)->on_search_changed();
                   }),
                   this);
  gtk_box_append(GTK_BOX(box), GTK_WIDGET(search_entry_));

  auto* nav = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
  back_button_ = GTK_BUTTON(gtk_button_new_from_icon_name("go-previous-symbolic"));
  gtk_widget_set_tooltip_text(GTK_WIDGET(back_button_), "Back");
  gtk_accessible_update_property(GTK_ACCESSIBLE(back_button_), GTK_ACCESSIBLE_PROPERTY_LABEL,
                                 "Back", -1);
  g_signal_connect(back_button_, "clicked", G_CALLBACK(+[](GtkButton*, gpointer self) {
                     static_cast<DjWindow*>(self)->go_back();
                   }),
                   this);
  gtk_box_append(GTK_BOX(nav), GTK_WIDGET(back_button_));
  auto* tabs = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_widget_add_css_class(tabs, "linked");
  artists_tab_ = GTK_TOGGLE_BUTTON(gtk_toggle_button_new_with_label("Artists"));
  starred_tab_ = GTK_TOGGLE_BUTTON(gtk_toggle_button_new_with_label("Starred"));
  random_tab_ = GTK_TOGGLE_BUTTON(gtk_toggle_button_new_with_label("Random"));
  gtk_toggle_button_set_group(starred_tab_, artists_tab_);
  gtk_toggle_button_set_group(random_tab_, artists_tab_);
  for (auto [tab, kind, title] :
       {std::tuple{artists_tab_, BrowseKind::Artists, "Artists"},
        std::tuple{starred_tab_, BrowseKind::Starred, "Starred"},
        std::tuple{random_tab_, BrowseKind::Random, "Random"}}) {
    gtk_box_append(GTK_BOX(tabs), GTK_WIDGET(tab));
    g_object_set_data(G_OBJECT(tab), "dj-kind", GINT_TO_POINTER(static_cast<int>(kind)));
    g_object_set_data(G_OBJECT(tab), "dj-title", const_cast<char*>(title));
    g_signal_connect(tab, "toggled", G_CALLBACK(+[](GtkToggleButton* b, gpointer self) {
                       auto* w = static_cast<DjWindow*>(self);
                       if (w->updating_tabs_ || !gtk_toggle_button_get_active(b)) {
                         return;
                       }
                       const auto kind = static_cast<BrowseKind>(
                           GPOINTER_TO_INT(g_object_get_data(G_OBJECT(b), "dj-kind")));
                       const char* title =
                           static_cast<const char*>(g_object_get_data(G_OBJECT(b), "dj-title"));
                       w->history_.clear();
                       if (w->search_entry_) {
                         gtk_editable_set_text(GTK_EDITABLE(w->search_entry_), "");
                       }
                       w->show_view(BrowseView{kind, {}, title}, false);
                     }),
                     this);
  }
  gtk_box_append(GTK_BOX(nav), tabs);
  browse_title_ = GTK_LABEL(make_label("heading", true, PANGO_ELLIPSIZE_END));
  gtk_box_append(GTK_BOX(nav), GTK_WIDGET(browse_title_));
  gtk_box_append(GTK_BOX(box), nav);

  browse_status_ = GTK_LABEL(make_label("dim-label", true, PANGO_ELLIPSIZE_END));
  gtk_box_append(GTK_BOX(box), GTK_WIDGET(browse_status_));

  // The same choices as the right-click menu, for the selected row: works
  // from the keyboard and for screen readers (which can't right-click).
  auto* row_actions = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
  open_button_ = selection_button(
      "Open", "Show the selected artist's albums or album's songs", this,
      +[](GtkButton*, gpointer self) { static_cast<DjWindow*>(self)->on_browser_button("open"); });
  play_next_button_ = selection_button(
      "Play next", "Queue the selected song or album right after the current song", this,
      +[](GtkButton*, gpointer self) { static_cast<DjWindow*>(self)->on_browser_button("add-play-next"); });
  append_button_ = selection_button(
      "Add to queue", "Add the selected song or album to the end of the queue", this,
      +[](GtkButton*, gpointer self) { static_cast<DjWindow*>(self)->on_browser_button("add-append"); });
  gtk_box_append(GTK_BOX(row_actions), open_button_);
  gtk_box_append(GTK_BOX(row_actions), play_next_button_);
  gtk_box_append(GTK_BOX(row_actions), append_button_);
  gtk_box_append(GTK_BOX(box), row_actions);

  browser_model_ = gtk_string_list_new(nullptr);
  browser_selection_ = gtk_single_selection_new(G_LIST_MODEL(browser_model_));
  gtk_single_selection_set_autoselect(browser_selection_, FALSE);
  gtk_single_selection_set_can_unselect(browser_selection_, TRUE);
  g_signal_connect(browser_selection_, "notify::selected",
                   G_CALLBACK(+[](GObject*, GParamSpec*, gpointer self) {
                     static_cast<DjWindow*>(self)->sync_selection_buttons();
                   }),
                   this);
  auto* factory = gtk_signal_list_item_factory_new();
  g_signal_connect(factory, "setup", G_CALLBACK(browser_setup), this);
  g_signal_connect(factory, "bind", G_CALLBACK(browser_bind), this);
  browser_list_ = GTK_LIST_VIEW(
      gtk_list_view_new(GTK_SELECTION_MODEL(browser_selection_), factory));
  gtk_accessible_update_property(GTK_ACCESSIBLE(browser_list_), GTK_ACCESSIBLE_PROPERTY_LABEL,
                                 "Library", -1);
  g_signal_connect(browser_list_, "activate",
                   G_CALLBACK(+[](GtkListView*, guint position, gpointer self) {
                     static_cast<DjWindow*>(self)->activate_entry(position);
                   }),
                   this);
  auto* scroll = gtk_scrolled_window_new();
  gtk_widget_set_vexpand(scroll, TRUE);
  gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), GTK_WIDGET(browser_list_));
  gtk_box_append(GTK_BOX(box), scroll);

  browser_menu_ = gtk_popover_menu_new_from_model(nullptr);
  gtk_popover_set_has_arrow(GTK_POPOVER(browser_menu_), FALSE);
  gtk_widget_set_parent(browser_menu_, GTK_WIDGET(browser_list_));
  return box;
}

GtkWidget* DjWindow::build_queue() {
  auto* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
  gtk_widget_set_margin_start(box, 6);
  gtk_widget_set_margin_end(box, 12);
  gtk_widget_set_margin_bottom(box, 12);
  gtk_widget_set_size_request(box, 360, -1);

  auto* now = gtk_label_new("Now playing");
  gtk_label_set_xalign(GTK_LABEL(now), 0.0f);
  gtk_widget_add_css_class(now, "dim-label");
  gtk_box_append(GTK_BOX(box), now);
  now_title_ = GTK_LABEL(make_label("dj-now-title", true, PANGO_ELLIPSIZE_END));
  gtk_box_append(GTK_BOX(box), GTK_WIDGET(now_title_));
  now_detail_ = GTK_LABEL(make_label("dim-label", true, PANGO_ELLIPSIZE_END));
  gtk_box_append(GTK_BOX(box), GTK_WIDGET(now_detail_));
  gtk_box_append(GTK_BOX(box), build_transport());

  auto* header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
  gtk_widget_set_margin_top(header, 8);
  auto* up = gtk_label_new("Up next");
  gtk_widget_add_css_class(up, "heading");
  gtk_box_append(GTK_BOX(header), up);
  summary_label_ = GTK_LABEL(make_label("dim-label", true, PANGO_ELLIPSIZE_END));
  gtk_box_append(GTK_BOX(header), GTK_WIDGET(summary_label_));
  auto* shuffle = gtk_button_new_with_label("Shuffle up next");
  g_signal_connect(shuffle, "clicked", G_CALLBACK(+[](GtkButton*, gpointer self) {
                     auto* w = static_cast<DjWindow*>(self);
                     w->note("op=shuffle_upcoming");
                     w->host_.dj_shuffle_upcoming();
                   }),
                   this);
  gtk_box_append(GTK_BOX(header), shuffle);
  auto* clear = gtk_button_new_with_label("Clear up next");
  g_signal_connect(clear, "clicked", G_CALLBACK(+[](GtkButton*, gpointer self) {
                     auto* w = static_cast<DjWindow*>(self);
                     w->note("op=clear_upcoming");
                     w->host_.dj_clear_upcoming();
                   }),
                   this);
  gtk_box_append(GTK_BOX(header), clear);
  gtk_box_append(GTK_BOX(box), header);

  auto* row_actions = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
  queue_play_button_ = selection_button(
      "Play now", "Play the selected song now", this,
      +[](GtkButton*, gpointer self) { static_cast<DjWindow*>(self)->on_queue_button("queue-play-now"); });
  queue_top_button_ = selection_button(
      "Move to top", "Play the selected song next", this,
      +[](GtkButton*, gpointer self) { static_cast<DjWindow*>(self)->on_queue_button("queue-play-next"); });
  queue_remove_button_ = selection_button(
      "Remove", "Remove the selected song from the queue (Delete)", this,
      +[](GtkButton*, gpointer self) { static_cast<DjWindow*>(self)->on_queue_button("queue-remove"); });
  gtk_box_append(GTK_BOX(row_actions), queue_play_button_);
  gtk_box_append(GTK_BOX(row_actions), queue_top_button_);
  gtk_box_append(GTK_BOX(row_actions), queue_remove_button_);
  gtk_box_append(GTK_BOX(box), row_actions);

  queue_model_ = gtk_string_list_new(nullptr);
  queue_selection_ = gtk_single_selection_new(G_LIST_MODEL(queue_model_));
  gtk_single_selection_set_autoselect(queue_selection_, FALSE);
  gtk_single_selection_set_can_unselect(queue_selection_, TRUE);
  g_signal_connect(queue_selection_, "notify::selected",
                   G_CALLBACK(+[](GObject*, GParamSpec*, gpointer self) {
                     static_cast<DjWindow*>(self)->sync_selection_buttons();
                   }),
                   this);
  auto* factory = gtk_signal_list_item_factory_new();
  g_signal_connect(factory, "setup", G_CALLBACK(queue_setup), this);
  g_signal_connect(factory, "bind", G_CALLBACK(queue_bind), this);
  g_signal_connect(factory, "unbind", G_CALLBACK(queue_unbind), this);
  queue_list_ =
      GTK_LIST_VIEW(gtk_list_view_new(GTK_SELECTION_MODEL(queue_selection_), factory));
  gtk_accessible_update_property(GTK_ACCESSIBLE(queue_list_), GTK_ACCESSIBLE_PROPERTY_LABEL,
                                 "Up next", -1);
  g_signal_connect(queue_list_, "activate",
                   G_CALLBACK(+[](GtkListView*, guint position, gpointer self) {
                     auto* w = static_cast<DjWindow*>(self);
                     if (position < w->shown_ids_.size()) {
                       const std::size_t pos = w->resolve_queue_pos(
                           w->upcoming_begin() + position, w->shown_ids_[position]);
                       if (pos != kNpos) {
                         w->note("op=play_at pos=" + std::to_string(pos));
                         w->host_.dj_play_at(pos);
                       }
                     }
                   }),
                   this);

  // Drops: songs/albums from the browser, rows from this list.
  auto* drop = gtk_drop_target_new(G_TYPE_STRING,
                                   static_cast<GdkDragAction>(GDK_ACTION_COPY | GDK_ACTION_MOVE));
  g_signal_connect(drop, "motion",
                   G_CALLBACK(+[](GtkDropTarget*, double x, double y, gpointer self) {
                     auto* w = static_cast<DjWindow*>(self);
                     GtkWidget* row = nullptr;
                     bool after = false;
                     w->drop_index_at(x, y, &row, &after);
                     w->set_drop_highlight(row, after);
                     return GDK_ACTION_MOVE;
                   }),
                   this);
  g_signal_connect(drop, "leave", G_CALLBACK(+[](GtkDropTarget*, gpointer self) {
                     static_cast<DjWindow*>(self)->clear_drop_highlight();
                   }),
                   this);
  g_signal_connect(drop, "drop",
                   G_CALLBACK(+[](GtkDropTarget*, const GValue* value, double x, double y,
                                  gpointer self) -> gboolean {
                     auto* w = static_cast<DjWindow*>(self);
                     w->clear_drop_highlight();
                     const char* payload = G_VALUE_HOLDS_STRING(value) ? g_value_get_string(value)
                                                                       : nullptr;
                     if (!payload) {
                       return FALSE;
                     }
                     const std::size_t index = w->drop_index_at(x, y, nullptr, nullptr);
                     return w->handle_drop(payload, index) ? TRUE : FALSE;
                   }),
                   this);
  gtk_widget_add_controller(GTK_WIDGET(queue_list_), GTK_EVENT_CONTROLLER(drop));

  auto* keys = gtk_event_controller_key_new();
  g_signal_connect(keys, "key-pressed",
                   G_CALLBACK(+[](GtkEventControllerKey*, guint keyval, guint, GdkModifierType,
                                  gpointer self) -> gboolean {
                     if (keyval == GDK_KEY_Delete || keyval == GDK_KEY_KP_Delete) {
                       static_cast<DjWindow*>(self)->remove_selected();
                       return TRUE;
                     }
                     return FALSE;
                   }),
                   this);
  gtk_widget_add_controller(GTK_WIDGET(queue_list_), keys);

  auto* scroll = gtk_scrolled_window_new();
  gtk_widget_set_vexpand(scroll, TRUE);
  gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), GTK_WIDGET(queue_list_));
  gtk_box_append(GTK_BOX(box), scroll);

  queue_menu_ = gtk_popover_menu_new_from_model(nullptr);
  gtk_popover_set_has_arrow(GTK_POPOVER(queue_menu_), FALSE);
  gtk_widget_set_parent(queue_menu_, GTK_WIDGET(queue_list_));
  return box;
}

void DjWindow::install_actions() {
  auto* group = g_simple_action_group_new();
  for (const char* name :
       {"queue-remove", "queue-play-next", "queue-play-now", "add-play-now",
        "add-play-next", "add-append", "open"}) {
    auto* action = g_simple_action_new(name, G_VARIANT_TYPE_STRING);
    g_signal_connect(action, "activate",
                     G_CALLBACK(+[](GSimpleAction* a, GVariant* param, gpointer self) {
                       static_cast<DjWindow*>(self)->on_action(
                           g_action_get_name(G_ACTION(a)),
                           param ? g_variant_get_string(param, nullptr) : "");
                     }),
                     this);
    g_action_map_add_action(G_ACTION_MAP(group), G_ACTION(action));
    g_object_unref(action);
  }
  gtk_widget_insert_action_group(GTK_WIDGET(window_), "dj", G_ACTION_GROUP(group));
  g_object_unref(group);
}

// ---- row factories ---------------------------------------------------------

void DjWindow::browser_setup(GtkSignalListItemFactory*, GtkListItem* item, gpointer self) {
  auto* row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_widget_set_margin_top(row, 3);
  gtk_widget_set_margin_bottom(row, 3);
  gtk_widget_set_margin_start(row, 6);
  gtk_widget_set_margin_end(row, 6);
  auto* icon = gtk_image_new();
  gtk_image_set_pixel_size(GTK_IMAGE(icon), kCoverPx);
  gtk_widget_set_size_request(icon, kCoverPx, kCoverPx);
  gtk_widget_add_css_class(icon, "dj-cover");
  gtk_widget_set_overflow(icon, GTK_OVERFLOW_HIDDEN);
  auto* text = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
  auto* title = make_label(nullptr, true, PANGO_ELLIPSIZE_END);
  auto* subtitle = make_label("dim-label", true, PANGO_ELLIPSIZE_END);
  auto* duration = make_label("dj-duration", false, PANGO_ELLIPSIZE_NONE);
  gtk_box_append(GTK_BOX(text), title);
  gtk_box_append(GTK_BOX(text), subtitle);
  gtk_box_append(GTK_BOX(row), icon);
  gtk_box_append(GTK_BOX(row), text);
  gtk_box_append(GTK_BOX(row), duration);
  g_object_set_data(G_OBJECT(row), "dj-item", item);
  g_object_set_data(G_OBJECT(row), "dj-icon", icon);
  g_object_set_data(G_OBJECT(row), "dj-title", title);
  g_object_set_data(G_OBJECT(row), "dj-subtitle", subtitle);
  g_object_set_data(G_OBJECT(row), "dj-duration", duration);
  gtk_list_item_set_child(item, row);

  auto* drag = gtk_drag_source_new();
  gtk_drag_source_set_actions(drag, GDK_ACTION_COPY);
  g_signal_connect(drag, "prepare",
                   G_CALLBACK(+[](GtkDragSource* source, double, double,
                                  gpointer self) -> GdkContentProvider* {
                     auto* w = static_cast<DjWindow*>(self);
                     GtkWidget* r =
                         gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(source));
                     const guint pos = gtk_list_item_get_position(item_of(r));
                     if (pos >= w->entries_.size()) {
                       return nullptr;
                     }
                     const Entry& e = w->entries_[pos];
                     std::string payload;
                     if (e.kind == EntryKind::Song) {
                       payload = "s:" + e.id;
                     } else if (e.kind == EntryKind::Album) {
                       payload = "l:" + e.id;
                     } else {
                       return nullptr;  // artists and headers are not draggable
                     }
                     util::log_info("dj", "drag start " + payload);
                     return gdk_content_provider_new_typed(G_TYPE_STRING, payload.c_str());
                   }),
                   self);
  gtk_widget_add_controller(row, GTK_EVENT_CONTROLLER(drag));

  auto* click = gtk_gesture_click_new();
  gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(click), GDK_BUTTON_SECONDARY);
  g_signal_connect(click, "pressed",
                   G_CALLBACK(+[](GtkGestureClick* g, int, double x, double y, gpointer self) {
                     auto* w = static_cast<DjWindow*>(self);
                     GtkWidget* r = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(g));
                     const guint pos = gtk_list_item_get_position(item_of(r));
                     if (pos >= w->entries_.size()) {
                       return;
                     }
                     const Entry& e = w->entries_[pos];
                     GMenu* menu = g_menu_new();
                     auto add = [&](const char* label, const char* action, const std::string& arg) {
                       GMenuItem* mi = g_menu_item_new(label, nullptr);
                       g_menu_item_set_action_and_target_value(mi, action,
                                                               g_variant_new_string(arg.c_str()));
                       g_menu_append_item(menu, mi);
                       g_object_unref(mi);
                     };
                     if (e.kind == EntryKind::Song) {
                       add("Play now", "dj.add-play-now", "s:" + e.id);
                       add("Play next", "dj.add-play-next", "s:" + e.id);
                       add("Add to queue", "dj.add-append", "s:" + e.id);
                     } else if (e.kind == EntryKind::Album || e.kind == EntryKind::AddAll) {
                       add("Play album next", "dj.add-play-next", "l:" + e.id);
                       add("Add album to queue", "dj.add-append", "l:" + e.id);
                     } else if (e.kind == EntryKind::Artist) {
                       add("Open", "dj.open", "a:" + std::to_string(pos));
                     }
                     if (g_menu_model_get_n_items(G_MENU_MODEL(menu)) > 0) {
                       const graphene_point_t pt = GRAPHENE_POINT_INIT(
                           static_cast<float>(x), static_cast<float>(y));
                       graphene_point_t p;
                       if (gtk_widget_compute_point(r, GTK_WIDGET(w->browser_list_),
                                                    &pt,
                                                    &p)) {
                         w->popup_menu(GTK_WIDGET(w->browser_list_), w->browser_menu_,
                                       G_MENU_MODEL(menu), p.x, p.y);
                       }
                     }
                     g_object_unref(menu);
                   }),
                   self);
  gtk_widget_add_controller(row, GTK_EVENT_CONTROLLER(click));
}

void DjWindow::browser_bind(GtkSignalListItemFactory*, GtkListItem* item, gpointer self) {
  auto* w = static_cast<DjWindow*>(self);
  GtkWidget* row = gtk_list_item_get_child(item);
  const guint pos = gtk_list_item_get_position(item);
  if (!row || pos >= w->entries_.size()) {
    return;
  }
  const Entry& e = w->entries_[pos];
  const char* icon = "";
  switch (e.kind) {
    case EntryKind::Artist: icon = "avatar-default-symbolic"; break;
    case EntryKind::Album: icon = "media-optical-symbolic"; break;
    case EntryKind::Song: icon = "audio-x-generic-symbolic"; break;
    case EntryKind::AddAll: icon = "list-add-symbolic"; break;
    case EntryKind::Header: break;
  }
  auto* image = GTK_IMAGE(label_child(row, "dj-icon"));
  if (!w->covers_) {
    gtk_image_set_from_icon_name(image, icon);
  } else if (e.kind == EntryKind::Artist || e.kind == EntryKind::Album ||
             e.kind == EntryKind::Song) {
    // Album art (artist image for artists), the type icon until it loads.
    w->covers_->show(image, e.cover, icon);
  } else {
    w->covers_->show(image, "", icon);
  }
  gtk_widget_set_visible(GTK_WIDGET(image), e.kind != EntryKind::Header);
  auto* title = label_child(row, "dj-title");
  gtk_label_set_text(GTK_LABEL(title), e.title.c_str());
  if (e.kind == EntryKind::Header) {
    gtk_widget_add_css_class(title, "dj-header");
  } else {
    gtk_widget_remove_css_class(title, "dj-header");
  }
  auto* subtitle = label_child(row, "dj-subtitle");
  gtk_label_set_text(GTK_LABEL(subtitle), e.subtitle.c_str());
  gtk_widget_set_visible(subtitle, !e.subtitle.empty());
  gtk_label_set_text(GTK_LABEL(label_child(row, "dj-duration")),
                     e.seconds > 0 ? format_duration(e.seconds * kSecondNs).c_str() : "");
  gtk_list_item_set_activatable(item, e.kind != EntryKind::Header);
  gtk_list_item_set_selectable(item, e.kind != EntryKind::Header);
  const std::string a11y = e.subtitle.empty() ? e.title : e.title + ", " + e.subtitle;
  gtk_list_item_set_accessible_label(item, a11y.c_str());
}

void DjWindow::queue_setup(GtkSignalListItemFactory*, GtkListItem* item, gpointer self) {
  auto* row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_widget_set_margin_top(row, 3);
  gtk_widget_set_margin_bottom(row, 3);
  gtk_widget_set_margin_start(row, 6);
  gtk_widget_set_margin_end(row, 6);
  auto* handle = gtk_image_new_from_icon_name("list-drag-handle-symbolic");
  gtk_widget_add_css_class(handle, "dj-handle");
  auto* text = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
  auto* title = make_label(nullptr, true, PANGO_ELLIPSIZE_END);
  auto* subtitle = make_label("dim-label", true, PANGO_ELLIPSIZE_END);
  gtk_box_append(GTK_BOX(text), title);
  gtk_box_append(GTK_BOX(text), subtitle);
  auto* times = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
  auto* start = make_label("dj-start", false, PANGO_ELLIPSIZE_NONE);
  auto* duration = make_label("dim-label", false, PANGO_ELLIPSIZE_NONE);
  gtk_label_set_xalign(GTK_LABEL(start), 1.0f);
  gtk_label_set_xalign(GTK_LABEL(duration), 1.0f);
  gtk_widget_add_css_class(duration, "dj-duration");
  gtk_box_append(GTK_BOX(times), start);
  gtk_box_append(GTK_BOX(times), duration);
  auto* cover = gtk_image_new();
  gtk_image_set_pixel_size(GTK_IMAGE(cover), kCoverPx);
  gtk_widget_set_size_request(cover, kCoverPx, kCoverPx);
  gtk_widget_add_css_class(cover, "dj-cover");
  gtk_widget_set_overflow(cover, GTK_OVERFLOW_HIDDEN);
  gtk_box_append(GTK_BOX(row), handle);
  gtk_box_append(GTK_BOX(row), cover);
  gtk_box_append(GTK_BOX(row), text);
  gtk_box_append(GTK_BOX(row), times);
  g_object_set_data(G_OBJECT(row), "dj-cover", cover);
  g_object_set_data(G_OBJECT(row), "dj-item", item);
  g_object_set_data(G_OBJECT(row), "dj-title", title);
  g_object_set_data(G_OBJECT(row), "dj-subtitle", subtitle);
  g_object_set_data(G_OBJECT(row), "dj-start", start);
  g_object_set_data(G_OBJECT(row), "dj-duration", duration);
  gtk_list_item_set_child(item, row);

  auto* drag = gtk_drag_source_new();
  gtk_drag_source_set_actions(drag, GDK_ACTION_MOVE);
  g_signal_connect(drag, "prepare",
                   G_CALLBACK(+[](GtkDragSource* source, double, double,
                                  gpointer self) -> GdkContentProvider* {
                     auto* w = static_cast<DjWindow*>(self);
                     GtkWidget* r =
                         gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(source));
                     const guint pos = gtk_list_item_get_position(item_of(r));
                     if (pos >= w->shown_ids_.size()) {
                       return nullptr;
                     }
                     const std::string payload = "q:" +
                                                 std::to_string(w->upcoming_begin() + pos) + ":" +
                                                 w->shown_ids_[pos];
                     util::log_info("dj", "drag start " + payload);
                     return gdk_content_provider_new_typed(G_TYPE_STRING, payload.c_str());
                   }),
                   self);
  g_signal_connect(drag, "drag-begin",
                   G_CALLBACK(+[](GtkDragSource* source, GdkDrag*, gpointer) {
                     GtkWidget* r =
                         gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(source));
                     GdkPaintable* paintable = gtk_widget_paintable_new(r);
                     gtk_drag_source_set_icon(source, paintable, 0, 0);
                     g_object_unref(paintable);
                   }),
                   nullptr);
  gtk_widget_add_controller(row, GTK_EVENT_CONTROLLER(drag));

  auto* click = gtk_gesture_click_new();
  gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(click), GDK_BUTTON_SECONDARY);
  g_signal_connect(click, "pressed",
                   G_CALLBACK(+[](GtkGestureClick* g, int, double x, double y, gpointer self) {
                     auto* w = static_cast<DjWindow*>(self);
                     GtkWidget* r = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(g));
                     const guint pos = gtk_list_item_get_position(item_of(r));
                     if (pos >= w->shown_ids_.size()) {
                       return;
                     }
                     gtk_selection_model_select_item(GTK_SELECTION_MODEL(w->queue_selection_),
                                                     pos, TRUE);
                     const std::string arg =
                         std::to_string(w->upcoming_begin() + pos) + ":" + w->shown_ids_[pos];
                     GMenu* menu = g_menu_new();
                     auto add = [&](const char* label, const char* action) {
                       GMenuItem* mi = g_menu_item_new(label, nullptr);
                       g_menu_item_set_action_and_target_value(mi, action,
                                                               g_variant_new_string(arg.c_str()));
                       g_menu_append_item(menu, mi);
                       g_object_unref(mi);
                     };
                     add("Play now", "dj.queue-play-now");
                     add("Play next", "dj.queue-play-next");
                     add("Remove from queue", "dj.queue-remove");
                     const graphene_point_t pt = GRAPHENE_POINT_INIT(
                         static_cast<float>(x), static_cast<float>(y));
                     graphene_point_t p;
                     if (gtk_widget_compute_point(r, GTK_WIDGET(w->queue_list_),
                                                  &pt,
                                                  &p)) {
                       w->popup_menu(GTK_WIDGET(w->queue_list_), w->queue_menu_,
                                     G_MENU_MODEL(menu), p.x, p.y);
                     }
                     g_object_unref(menu);
                   }),
                   self);
  gtk_widget_add_controller(row, GTK_EVENT_CONTROLLER(click));
}

void DjWindow::queue_bind(GtkSignalListItemFactory*, GtkListItem* item, gpointer self) {
  auto* w = static_cast<DjWindow*>(self);
  GtkWidget* row = gtk_list_item_get_child(item);
  const guint pos = gtk_list_item_get_position(item);
  if (!row || pos >= w->shown_ids_.size()) {
    return;
  }
  w->bound_queue_items_.insert(item);
  const auto* song = w->host_.dj_queue().at(w->upcoming_begin() + pos);
  if (song && song->id == w->shown_ids_[pos]) {
    if (w->covers_) {
      w->covers_->show(GTK_IMAGE(label_child(row, "dj-cover")), song->cover_art,
                       "audio-x-generic-symbolic");
    }
    gtk_label_set_text(GTK_LABEL(label_child(row, "dj-title")), song->title.c_str());
    gtk_label_set_text(GTK_LABEL(label_child(row, "dj-subtitle")),
                       join_subtitle(song->artist, song->album).c_str());
    gtk_label_set_text(GTK_LABEL(label_child(row, "dj-duration")),
                       song->duration > 0
                           ? format_duration(song->duration * kSecondNs).c_str()
                           : "");
    gtk_list_item_set_accessible_label(item, (song->title + ", " + song->artist).c_str());
  }
  gtk_label_set_text(GTK_LABEL(label_child(row, "dj-start")), "");
}

void DjWindow::queue_unbind(GtkSignalListItemFactory*, GtkListItem* item, gpointer self) {
  auto* w = static_cast<DjWindow*>(self);
  w->bound_queue_items_.erase(item);
  if (GtkWidget* row = gtk_list_item_get_child(item); row && row == w->drop_row_) {
    w->clear_drop_highlight();
  }
}

// ---- browser ---------------------------------------------------------------

void DjWindow::show_view(BrowseView view, bool push_history) {
  if (push_history) {
    history_.push_back(view_);
  }
  view_ = std::move(view);
  if (browse_title_) {
    gtk_label_set_text(browse_title_, view_.title.c_str());
  }
  if (back_button_) {
    gtk_widget_set_sensitive(GTK_WIDGET(back_button_), !history_.empty());
  }
  updating_tabs_ = true;
  if (view_.kind == BrowseKind::Artists && artists_tab_) {
    gtk_toggle_button_set_active(artists_tab_, TRUE);
  } else if (view_.kind == BrowseKind::Starred && starred_tab_) {
    gtk_toggle_button_set_active(starred_tab_, TRUE);
  } else if (view_.kind == BrowseKind::Random && random_tab_) {
    gtk_toggle_button_set_active(random_tab_, TRUE);
  }
  updating_tabs_ = false;
  load_view();
}

void DjWindow::go_back() {
  if (history_.empty()) {
    return;
  }
  BrowseView prev = history_.back();
  history_.pop_back();
  note("browse back to=\"" + prev.title + "\"");
  show_view(std::move(prev), false);
}

void DjWindow::library_changed() {
  // Only the artist index follows the library by itself; reloading search
  // results or an open album under the user would lose their place.
  if (view_.kind != BrowseKind::Artists || closing_) {
    return;
  }
  note("library changed; reloading artists");
  load_view();
}

void DjWindow::load_view() {
  const unsigned gen = ++load_generation_;
  std::weak_ptr<bool> alive = alive_;
  auto current = [alive, gen, this] {
    const auto a = alive.lock();
    return a && *a && gen == load_generation_;
  };
  set_entries({}, "Loading…");
  auto& client = host_.dj_client();
  auto fail = [this](const subsonic::ClientError& err) {
    util::log_warn("dj", "browse failed: " + err.message);
    set_entries({}, "Couldn’t load: " + err.message);
  };
  auto song_entry = [](const subsonic::Song& s) {
    return Entry{EntryKind::Song, s.id, s.title, join_subtitle(s.artist, s.album), s.duration,
                 s.cover_art};
  };
  auto album_entry = [](const subsonic::Album& a) {
    return Entry{EntryKind::Album, a.id, a.name,
                 join_subtitle(a.artist, a.year > 0 ? std::to_string(a.year) : ""), a.duration,
                 a.cover_art};
  };
  auto artist_entry = [](const subsonic::Artist& a) {
    return Entry{EntryKind::Artist, a.id, a.name,
                 a.album_count > 0 ? std::to_string(a.album_count) + " albums" : "", 0,
                 a.cover_art};
  };
  note("browse view=\"" + view_.title + "\"");
  switch (view_.kind) {
    case BrowseKind::Artists:
      client.get_artists([=, this](std::vector<subsonic::Artist> artists,
                                   std::optional<subsonic::ClientError> err) {
        if (!current()) return;
        if (err) return fail(*err);
        std::vector<Entry> out;
        out.reserve(artists.size());
        for (const auto& a : artists) out.push_back(artist_entry(a));
        set_entries(std::move(out), std::to_string(artists.size()) + " artists");
      });
      break;
    case BrowseKind::Starred:
      client.get_starred([=, this](subsonic::Starred starred,
                                   std::optional<subsonic::ClientError> err) {
        if (!current()) return;
        if (err) return fail(*err);
        remember_songs(starred.songs);
        std::vector<Entry> out;
        if (!starred.songs.empty()) out.push_back(Entry{EntryKind::Header, {}, "Songs", {}, 0, {}});
        for (const auto& s : starred.songs) out.push_back(song_entry(s));
        if (!starred.albums.empty()) out.push_back(Entry{EntryKind::Header, {}, "Albums", {}, 0, {}});
        for (const auto& a : starred.albums) out.push_back(album_entry(a));
        if (!starred.artists.empty()) out.push_back(Entry{EntryKind::Header, {}, "Artists", {}, 0, {}});
        for (const auto& a : starred.artists) out.push_back(artist_entry(a));
        set_entries(std::move(out), out.empty() ? "Nothing starred yet" : "");
      });
      break;
    case BrowseKind::Random:
      client.get_random_songs(kRandomCount, [=, this](std::vector<subsonic::Song> songs,
                                                      std::optional<subsonic::ClientError> err) {
        if (!current()) return;
        if (err) return fail(*err);
        remember_songs(songs);
        std::vector<Entry> out;
        for (const auto& s : songs) out.push_back(song_entry(s));
        set_entries(std::move(out), std::to_string(songs.size()) + " random songs");
      });
      break;
    case BrowseKind::Search:
      client.search3(view_.id, 20, 30, 100,
                     [=, this](subsonic::SearchResult r, std::optional<subsonic::ClientError> err) {
                       if (!current()) return;
                       if (err) return fail(*err);
                       remember_songs(r.songs);
                       util::log_info("dj", "search results artists=" +
                                                std::to_string(r.artists.size()) +
                                                " albums=" + std::to_string(r.albums.size()) +
                                                " songs=" + std::to_string(r.songs.size()));
                       std::vector<Entry> out;
                       if (!r.artists.empty())
                         out.push_back(Entry{EntryKind::Header, {}, "Artists", {}, 0, {}});
                       for (const auto& a : r.artists) out.push_back(artist_entry(a));
                       if (!r.albums.empty())
                         out.push_back(Entry{EntryKind::Header, {}, "Albums", {}, 0, {}});
                       for (const auto& a : r.albums) out.push_back(album_entry(a));
                       if (!r.songs.empty())
                         out.push_back(Entry{EntryKind::Header, {}, "Songs", {}, 0, {}});
                       for (const auto& s : r.songs) out.push_back(song_entry(s));
                       set_entries(std::move(out), out.empty() ? "No matches" : "");
                     });
      break;
    case BrowseKind::ArtistAlbums:
      client.get_artist_albums(view_.id, [=, this](std::vector<subsonic::Album> albums,
                                                   std::optional<subsonic::ClientError> err) {
        if (!current()) return;
        if (err) return fail(*err);
        std::vector<Entry> out;
        for (const auto& a : albums) out.push_back(album_entry(a));
        set_entries(std::move(out), std::to_string(albums.size()) + " albums");
      });
      break;
    case BrowseKind::AlbumSongs:
      client.get_album_songs(view_.id, [=, this](std::vector<subsonic::Song> songs,
                                                 std::optional<subsonic::ClientError> err) {
        if (!current()) return;
        if (err) return fail(*err);
        remember_songs(songs);
        std::vector<Entry> out;
        if (!songs.empty()) {
          out.push_back(Entry{EntryKind::AddAll, view_.id,
                              "Add all " + std::to_string(songs.size()) + " songs", {}, 0, {}});
        }
        for (const auto& s : songs) out.push_back(song_entry(s));
        set_entries(std::move(out), "");
      });
      break;
  }
}

void DjWindow::set_entries(std::vector<Entry> entries, const std::string& status) {
  if (!browser_model_) {
    return;
  }
  entries_ = std::move(entries);
  std::vector<std::string> keys;
  keys.reserve(entries_.size());
  for (const auto& e : entries_) {
    keys.push_back(e.id.empty() ? e.title : e.id);
  }
  std::vector<const char*> ptrs;
  ptrs.reserve(keys.size() + 1);
  for (const auto& k : keys) {
    ptrs.push_back(k.c_str());
  }
  ptrs.push_back(nullptr);
  // Whole-list replacement: every visible row rebinds, so binding by
  // position is safe for the browser.
  gtk_string_list_splice(browser_model_, 0,
                         g_list_model_get_n_items(G_LIST_MODEL(browser_model_)), ptrs.data());
  if (browse_status_) {
    gtk_label_set_text(browse_status_, status.c_str());
    gtk_widget_set_visible(GTK_WIDGET(browse_status_), !status.empty());
  }
  sync_selection_buttons();
}

void DjWindow::remember_songs(const std::vector<subsonic::Song>& songs) {
  if (songs_.size() + songs.size() > kSongCacheLimit) {
    songs_.clear();
  }
  for (const auto& s : songs) {
    songs_[s.id] = s;
  }
}

void DjWindow::on_search_changed() {
  const char* text = gtk_editable_get_text(GTK_EDITABLE(search_entry_));
  std::string query = text ? text : "";
  query.erase(0, query.find_first_not_of(' '));
  if (query == last_search_) {
    return;
  }
  last_search_ = query;
  if (query.empty()) {
    if (view_.kind == BrowseKind::Search) {
      history_.clear();
      show_view(BrowseView{BrowseKind::Artists, {}, "Artists"}, false);
    }
    return;
  }
  // Never log the query text itself, only its size.
  note("search query_len=" + std::to_string(query.size()));
  history_.clear();
  show_view(BrowseView{BrowseKind::Search, query, "Search"}, false);
}

void DjWindow::activate_entry(std::size_t index) {
  if (index >= entries_.size()) {
    return;
  }
  const Entry e = entries_[index];
  switch (e.kind) {
    case EntryKind::Artist:
      show_view(BrowseView{BrowseKind::ArtistAlbums, e.id, e.title}, true);
      break;
    case EntryKind::Album:
      show_view(BrowseView{BrowseKind::AlbumSongs, e.id, e.title}, true);
      break;
    case EntryKind::Song:
      on_action("add-append", "s:" + e.id);
      break;
    case EntryKind::AddAll:
      on_action("add-append", "l:" + e.id);
      break;
    case EntryKind::Header:
      break;
  }
}

void DjWindow::with_album_songs(const std::string& album_id,
                                std::function<void(std::vector<subsonic::Song>)> then) {
  std::weak_ptr<bool> alive = alive_;
  host_.dj_client().get_album_songs(
      album_id, [alive, this, then = std::move(then)](std::vector<subsonic::Song> songs,
                                                      std::optional<subsonic::ClientError> err) {
        const auto a = alive.lock();
        if (!a || !*a) {
          return;
        }
        if (err) {
          util::log_warn("dj", "album fetch failed: " + err->message);
          return;
        }
        remember_songs(songs);
        then(std::move(songs));
      });
}

// ---- actions ---------------------------------------------------------------

void DjWindow::on_action(const std::string& name, const std::string& arg) {
  util::watchdog_note("dj action=" + name);
  if (name == "queue-remove" || name == "queue-play-next" || name == "queue-play-now") {
    std::size_t abs = 0;
    std::string id;
    if (!split_pos_id(arg, &abs, &id)) {
      return;
    }
    const std::size_t pos = resolve_queue_pos(abs, id);
    if (pos == kNpos) {
      util::log_warn("dj", "op=" + name + " song_id=" + id + " no longer queued");
      return;
    }
    if (name == "queue-remove") {
      const bool ok = host_.dj_remove(pos);
      note("op=remove pos=" + std::to_string(pos) + " song_id=" + id +
           (ok ? "" : " refused=current"));
    } else if (name == "queue-play-next") {
      note("op=move from=" + std::to_string(pos) + " to=" + std::to_string(upcoming_begin()) +
           " song_id=" + id);
      host_.dj_move(pos, upcoming_begin());
    } else {
      note("op=play_at pos=" + std::to_string(pos) + " song_id=" + id);
      host_.dj_play_at(pos);
    }
    return;
  }
  if (name == "open") {
    // "a:<entry index>"
    try {
      const std::size_t index = std::stoul(arg.substr(2));
      activate_entry(index);
    } catch (...) {
    }
    return;
  }
  if (name != "add-play-now" && name != "add-play-next" && name != "add-append") {
    return;
  }
  auto apply = [this, name](std::vector<subsonic::Song> songs, const std::string& what) {
    if (songs.empty()) {
      return;
    }
    note("op=" + name + " " + what + " songs=" + std::to_string(songs.size()));
    if (name == "add-play-now") {
      host_.dj_play_now(std::move(songs));
    } else if (name == "add-play-next") {
      host_.dj_play_next(std::move(songs));
    } else {
      host_.dj_append(std::move(songs));
    }
  };
  if (arg.rfind("s:", 0) == 0) {
    const auto it = songs_.find(arg.substr(2));
    if (it != songs_.end()) {
      apply({it->second}, "song_id=" + it->first);
    }
  } else if (arg.rfind("l:", 0) == 0) {
    const std::string album_id = arg.substr(2);
    with_album_songs(album_id, [apply, album_id](std::vector<subsonic::Song> songs) {
      apply(std::move(songs), "album_id=" + album_id);
    });
  }
}

void DjWindow::on_browser_button(const std::string& action) {
  const guint sel = gtk_single_selection_get_selected(browser_selection_);
  if (sel == GTK_INVALID_LIST_POSITION || sel >= entries_.size()) {
    return;
  }
  const Entry e = entries_[sel];
  if (action == "open") {
    if (e.kind == EntryKind::Artist || e.kind == EntryKind::Album) {
      activate_entry(sel);
    }
    return;
  }
  if (e.kind == EntryKind::Song) {
    on_action(action, "s:" + e.id);
  } else if (e.kind == EntryKind::Album || e.kind == EntryKind::AddAll) {
    on_action(action, "l:" + e.id);
  }
}

void DjWindow::on_queue_button(const std::string& action) {
  const guint sel = gtk_single_selection_get_selected(queue_selection_);
  if (sel == GTK_INVALID_LIST_POSITION || sel >= shown_ids_.size()) {
    return;
  }
  on_action(action, std::to_string(upcoming_begin() + sel) + ":" + shown_ids_[sel]);
}

void DjWindow::sync_selection_buttons() {
  if (!*alive_ || !browser_selection_ || !queue_selection_) {
    return;
  }
  const guint b = gtk_single_selection_get_selected(browser_selection_);
  const Entry* e = b != GTK_INVALID_LIST_POSITION && b < entries_.size() ? &entries_[b] : nullptr;
  const bool openable = e && (e->kind == EntryKind::Artist || e->kind == EntryKind::Album);
  const bool addable = e && (e->kind == EntryKind::Song || e->kind == EntryKind::Album ||
                             e->kind == EntryKind::AddAll);
  gtk_widget_set_sensitive(open_button_, openable);
  gtk_widget_set_sensitive(play_next_button_, addable);
  gtk_widget_set_sensitive(append_button_, addable);
  const guint q = gtk_single_selection_get_selected(queue_selection_);
  const bool row = q != GTK_INVALID_LIST_POSITION && q < shown_ids_.size();
  gtk_widget_set_sensitive(queue_play_button_, row);
  gtk_widget_set_sensitive(queue_top_button_, row);
  gtk_widget_set_sensitive(queue_remove_button_, row);
}

void DjWindow::popup_menu(GtkWidget*, GtkWidget* popover, GMenuModel* model, double x,
                          double y) {
  if (!popover) {
    return;
  }
  gtk_popover_menu_set_menu_model(GTK_POPOVER_MENU(popover), model);
  const GdkRectangle rect{static_cast<int>(x), static_cast<int>(y), 1, 1};
  gtk_popover_set_pointing_to(GTK_POPOVER(popover), &rect);
  gtk_popover_popup(GTK_POPOVER(popover));
}

// ---- queue -----------------------------------------------------------------

std::size_t DjWindow::upcoming_begin() const { return host_.dj_queue().upcoming_begin(); }

std::size_t DjWindow::resolve_queue_pos(std::size_t abs_pos, const std::string& song_id) const {
  const auto& q = host_.dj_queue();
  const std::size_t begin = q.upcoming_begin();
  if (abs_pos >= begin) {
    if (const auto* s = q.at(abs_pos); s && s->id == song_id) {
      return abs_pos;
    }
  }
  // The queue moved (auto-advance, another edit): find the song again,
  // nearest to where it was.
  std::size_t best = kNpos;
  std::size_t best_dist = kNpos;
  for (std::size_t i = begin; i < q.size(); ++i) {
    if (q.at(i)->id == song_id) {
      const std::size_t dist = i > abs_pos ? i - abs_pos : abs_pos - i;
      if (dist < best_dist) {
        best = i;
        best_dist = dist;
      }
    }
  }
  return best;
}

void DjWindow::queue_changed() {
  sync_queue_rows();
  sync_selection_buttons();
  refresh_now_playing();
  // Timing walks the whole queue: once per burst of edits, after the edit
  // has returned, not inside each one.
  if (!timing_idle_id_) {
    timing_idle_id_ = g_idle_add_full(
        G_PRIORITY_DEFAULT_IDLE,
        +[](gpointer self) -> gboolean {
          auto* w = static_cast<DjWindow*>(self);
          w->timing_idle_id_ = 0;
          w->refresh_timing();
          return G_SOURCE_REMOVE;
        },
        this, nullptr);
  }
}

void DjWindow::sync_queue_rows() {
  if (!queue_model_) {
    return;
  }
  // Compares the queue with the rows in place and copies only the ids that
  // changed: with thousands of songs queued, every edit stays a few
  // microseconds of work plus a one- or two-row model splice.
  const auto& q = host_.dj_queue();
  const std::size_t begin = q.upcoming_begin();
  const std::size_t n_new = q.size() > begin ? q.size() - begin : 0;
  const std::size_t n_old = shown_ids_.size();
  auto id_at = [&](std::size_t i) -> const std::string& { return q.at(begin + i)->id; };

  std::size_t prefix = 0;
  while (prefix < n_new && prefix < n_old && id_at(prefix) == shown_ids_[prefix]) {
    ++prefix;
  }
  std::size_t suffix = 0;
  while (suffix < n_new - prefix && suffix < n_old - prefix &&
         id_at(n_new - 1 - suffix) == shown_ids_[n_old - 1 - suffix]) {
    ++suffix;
  }
  const std::size_t removed = n_old - prefix - suffix;
  const std::size_t added = n_new - prefix - suffix;
  if (removed == 0 && added == 0) {
    return;
  }
  // A single row moved (drag, "Play next"): the changed span is that row's
  // old and new places plus everything between, which can be thousands of
  // rows. Apply it as one removal and one insertion instead.
  if (removed == added && removed >= 2) {
    const std::size_t last = removed - 1;
    bool down = shown_ids_[prefix] == id_at(prefix + last);  // [x a b] -> [a b x]
    for (std::size_t i = 0; down && i < last; ++i) {
      down = shown_ids_[prefix + 1 + i] == id_at(prefix + i);
    }
    bool up = !down && shown_ids_[prefix + last] == id_at(prefix);  // [a b x] -> [x a b]
    for (std::size_t i = 0; up && i < last; ++i) {
      up = shown_ids_[prefix + i] == id_at(prefix + 1 + i);
    }
    if (down || up) {
      const std::size_t from = prefix + (down ? 0 : last);
      const std::size_t to = prefix + (down ? last : 0);
      std::string moved = shown_ids_[from];
      // Same rotation on shown_ids_ (before the splice: bind reads it).
      if (down) {
        std::rotate(shown_ids_.begin() + static_cast<std::ptrdiff_t>(from),
                    shown_ids_.begin() + static_cast<std::ptrdiff_t>(from + 1),
                    shown_ids_.begin() + static_cast<std::ptrdiff_t>(to + 1));
      } else {
        std::rotate(shown_ids_.begin() + static_cast<std::ptrdiff_t>(to),
                    shown_ids_.begin() + static_cast<std::ptrdiff_t>(from),
                    shown_ids_.begin() + static_cast<std::ptrdiff_t>(from + 1));
      }
      const char* insert[] = {moved.c_str(), nullptr};
      gtk_string_list_splice(queue_model_, static_cast<guint>(from), 1, nullptr);
      gtk_string_list_splice(queue_model_, static_cast<guint>(to), 0, insert);
      util::log_debug("dj", "queue row moved from=" + std::to_string(from) +
                                " to=" + std::to_string(to));
      return;
    }
  }
  // Update shown_ids_ first (bind reads it during the splice).
  const auto at = shown_ids_.begin() + static_cast<std::ptrdiff_t>(prefix);
  shown_ids_.erase(at, at + static_cast<std::ptrdiff_t>(removed));
  std::vector<std::string> fresh;
  fresh.reserve(added);
  for (std::size_t i = 0; i < added; ++i) {
    fresh.push_back(id_at(prefix + i));
  }
  shown_ids_.insert(shown_ids_.begin() + static_cast<std::ptrdiff_t>(prefix),
                    std::make_move_iterator(fresh.begin()), std::make_move_iterator(fresh.end()));
  std::vector<const char*> additions;
  additions.reserve(added + 1);
  for (std::size_t i = 0; i < added; ++i) {
    additions.push_back(shown_ids_[prefix + i].c_str());
  }
  additions.push_back(nullptr);
  gtk_string_list_splice(queue_model_, static_cast<guint>(prefix), static_cast<guint>(removed),
                         additions.data());
  util::log_debug("dj", "queue rows spliced at=" + std::to_string(prefix) + " removed=" +
                            std::to_string(removed) + " added=" + std::to_string(added));
}

void DjWindow::remove_selected() {
  const guint sel = gtk_single_selection_get_selected(queue_selection_);
  if (sel == GTK_INVALID_LIST_POSITION || sel >= shown_ids_.size()) {
    return;
  }
  on_action("queue-remove", std::to_string(upcoming_begin() + sel) + ":" + shown_ids_[sel]);
}

std::size_t DjWindow::drop_index_at(double x, double y, GtkWidget** row_out,
                                    bool* after_out) const {
  GtkWidget* list = GTK_WIDGET(queue_list_);
  GtkWidget* picked = gtk_widget_pick(list, x, y, GTK_PICK_DEFAULT);
  GtkWidget* row = row_of(picked, list);
  GtkListItem* item = item_of(row);
  const guint pos = item ? gtk_list_item_get_position(item) : GTK_INVALID_LIST_POSITION;
  if (!row || pos == GTK_INVALID_LIST_POSITION || pos >= shown_ids_.size()) {
    if (row_out) *row_out = nullptr;
    return shown_ids_.size();  // below the last row: append
  }
  graphene_rect_t bounds;
  bool after = false;
  if (gtk_widget_compute_bounds(row, list, &bounds)) {
    after = y > bounds.origin.y + bounds.size.height / 2.0f;
  }
  if (row_out) *row_out = row;
  if (after_out) *after_out = after;
  return pos + (after ? 1 : 0);
}

void DjWindow::set_drop_highlight(GtkWidget* row, bool after) {
  if (row != drop_row_) {
    clear_drop_highlight();
  }
  drop_row_ = row;
  if (row) {
    gtk_widget_remove_css_class(row, after ? "dj-drop-before" : "dj-drop-after");
    gtk_widget_add_css_class(row, after ? "dj-drop-after" : "dj-drop-before");
  }
}

void DjWindow::clear_drop_highlight() {
  if (drop_row_) {
    gtk_widget_remove_css_class(drop_row_, "dj-drop-before");
    gtk_widget_remove_css_class(drop_row_, "dj-drop-after");
    drop_row_ = nullptr;
  }
}

bool DjWindow::handle_drop(const std::string& payload, std::size_t insert_index) {
  util::watchdog_note("dj drop");
  const std::size_t begin = upcoming_begin();
  const std::size_t target = begin + std::min(insert_index, shown_ids_.size());
  if (payload.rfind("q:", 0) == 0) {
    std::size_t abs = 0;
    std::string id;
    if (!split_pos_id(payload.substr(2), &abs, &id)) {
      return false;
    }
    const std::size_t from = resolve_queue_pos(abs, id);
    if (from == kNpos) {
      util::log_warn("dj", "drop: song_id=" + id + " no longer queued");
      return false;
    }
    std::size_t to = target > from ? target - 1 : target;
    to = std::min(to, host_.dj_queue().size() - 1);
    note("op=move from=" + std::to_string(from) + " to=" + std::to_string(to) +
         " song_id=" + id + " via=drag");
    return from == to || host_.dj_move(from, to);
  }
  if (payload.rfind("s:", 0) == 0) {
    const auto it = songs_.find(payload.substr(2));
    if (it == songs_.end()) {
      return false;
    }
    note("op=insert pos=" + std::to_string(target) + " song_id=" + it->first + " via=drag");
    host_.dj_insert(target, {it->second});
    return true;
  }
  if (payload.rfind("l:", 0) == 0) {
    const std::string album_id = payload.substr(2);
    note("op=insert album_id=" + album_id + " pos=" + std::to_string(target) + " via=drag");
    with_album_songs(album_id, [this, target](std::vector<subsonic::Song> songs) {
      // The queue may have changed while the album loaded; clamp.
      host_.dj_insert(std::min(target, host_.dj_queue().size()), std::move(songs));
    });
    return true;
  }
  return false;
}

void DjWindow::refresh_now_playing() {
  const auto* song = host_.dj_queue().current();
  const std::string title = song ? song->title : "Nothing playing";
  const std::string detail = song ? join_subtitle(song->artist, song->album) : "";
  if (now_title_) gtk_label_set_text(now_title_, title.c_str());
  if (now_detail_) gtk_label_set_text(now_detail_, detail.c_str());
}

void DjWindow::state_changed() {
  if (!play_button_) {
    return;
  }
  const bool playing = host_.dj_playback_state() == audio::State::Playing;
  gtk_button_set_icon_name(play_button_, playing ? "media-playback-pause-symbolic"
                                                 : "media-playback-start-symbolic");
}

void DjWindow::progress(std::int64_t, std::int64_t) {
  // Throttled: the main window ticks every 250 ms; the label needs ~2 Hz.
  const std::int64_t now = g_get_monotonic_time();
  if (now - last_progress_ui_us_ < 500'000 || !time_label_) {
    return;
  }
  last_progress_ui_us_ = now;
  const std::int64_t pos = host_.dj_position_ns();
  const std::int64_t dur = host_.dj_duration_ns();
  const std::string text =
      dur > 0 ? format_duration(pos) + " / " + format_duration(dur) : std::string{};
  gtk_label_set_text(time_label_, text.c_str());
}

void DjWindow::refresh_timing() {
  if (!summary_label_ || closing_) {
    return;
  }
  const auto& q = host_.dj_queue();
  const auto* current = q.current();
  const std::size_t begin = q.upcoming_begin();
  std::int64_t dur = host_.dj_duration_ns();
  if (dur <= 0 && current) {
    dur = static_cast<std::int64_t>(current->duration) * kSecondNs;
  }
  const bool active = current && host_.dj_playback_state() != audio::State::Stopped;
  const std::int64_t remaining =
      active ? std::max<std::int64_t>(0, dur - std::max<std::int64_t>(0, host_.dj_position_ns()))
             : 0;
  std::vector<int> seconds;
  seconds.reserve(q.size() > begin ? q.size() - begin : 0);
  for (std::size_t i = begin; i < q.size(); ++i) {
    seconds.push_back(q.at(i)->duration);
  }
  const auto timeline =
      queue::compute_timeline(remaining, dur, seconds, host_.dj_crossfade_seconds());
  std::string summary;
  if (seconds.empty()) {
    summary = active ? "Nothing up next · ends " + clock_after(timeline.total_ns)
                     : "Nothing up next";
  } else {
    summary = std::to_string(seconds.size()) + (seconds.size() == 1 ? " song · " : " songs · ") +
              format_duration(timeline.total_ns) + " left";
    if (active) {
      summary += " · ends " + clock_after(timeline.total_ns);
    }
  }
  gtk_label_set_text(summary_label_, summary.c_str());
  // Only rows that are on screen have widgets to update.
  for (GtkListItem* item : bound_queue_items_) {
    GtkWidget* row = gtk_list_item_get_child(item);
    const guint pos = gtk_list_item_get_position(item);
    if (!row || pos >= timeline.start_offsets_ns.size()) {
      continue;
    }
    const std::string start = active ? clock_after(timeline.start_offsets_ns[pos]) : "";
    gtk_label_set_text(GTK_LABEL(label_child(row, "dj-start")), start.c_str());
  }
}

std::string DjWindow::clock_after(std::int64_t offset_ns) {
  GDateTime* now = g_date_time_new_now_local();
  GDateTime* at = g_date_time_add_seconds(now, static_cast<gdouble>(offset_ns) / 1e9);
  gchar* text = g_date_time_format(at, "%-l:%M %p");
  std::string out = text ? text : "";
  g_free(text);
  g_date_time_unref(at);
  g_date_time_unref(now);
  return out;
}

std::string DjWindow::format_duration(std::int64_t ns) {
  const std::int64_t total = std::max<std::int64_t>(0, ns / kSecondNs);
  const std::int64_t h = total / 3600;
  const std::int64_t m = (total / 60) % 60;
  const std::int64_t s = total % 60;
  char buf[32];
  if (h > 0) {
    g_snprintf(buf, sizeof buf, "%lld:%02lld:%02lld", static_cast<long long>(h),
               static_cast<long long>(m), static_cast<long long>(s));
  } else {
    g_snprintf(buf, sizeof buf, "%lld:%02lld", static_cast<long long>(m),
               static_cast<long long>(s));
  }
  return buf;
}

}  // namespace radio::ui

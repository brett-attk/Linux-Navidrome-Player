#pragma once

// DJ mode: a separate window for queue work. Browse or search the library,
// drag songs and albums into "Up next", drag to reorder, right-click (or
// Delete) to remove, set crossfade/gapless, open the EQ, and see when each
// song starts and when the queue runs out.
//
// It talks to the app only through DjHost, so it can be opened and closed
// at any time without affecting playback. All network replies arrive
// asynchronously (the client parses big replies off the main thread), lists
// are virtualized (GtkListView), and queue edits update only the rows that
// changed, so heavy DJ use never stalls the main loop.

#include "subsonic/models.hpp"
#include "ui/dj_host.hpp"
#include "ui/row_covers.hpp"

#include <gtk/gtk.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace radio::ui {

class DjWindow {
  friend struct DjWindowTestAccess;  // tests/ui only

 public:
  using ClosedCb = std::function<void()>;
  static constexpr const char* kTitle = "DJ Mode";

  // on_closed runs when the user closes the window; the owner should then
  // drop this object (from an idle callback is fine).
  DjWindow(DjHost& host, ClosedCb on_closed);
  ~DjWindow();
  DjWindow(const DjWindow&) = delete;
  DjWindow& operator=(const DjWindow&) = delete;

  void present();
  GtkWindow* window() const { return window_; }

  // Notifications from the host.
  void queue_changed();
  void progress(std::int64_t position_ns, std::int64_t duration_ns);
  void state_changed();
  void library_changed();

 private:
  enum class BrowseKind { Artists, Starred, Random, Search, ArtistAlbums, AlbumSongs };
  struct BrowseView {
    BrowseKind kind = BrowseKind::Artists;
    std::string id;     // artist / album id for drill-down views
    std::string title;
  };
  enum class EntryKind { Header, Artist, Album, Song, AddAll };
  struct Entry {
    EntryKind kind = EntryKind::Header;
    std::string id;
    std::string title;
    std::string subtitle;
    int seconds = 0;
    std::string cover;  // cover art id ("" = type icon only)
  };

  void build_ui();
  GtkWidget* build_top_bar();
  GtkWidget* build_transport();
  GtkWidget* build_browser();
  GtkWidget* build_queue();
  void install_actions();
  void install_css();
  void teardown();

  // Browser.
  void show_view(BrowseView view, bool push_history);
  void go_back();
  void load_view();
  void set_entries(std::vector<Entry> entries, const std::string& status);
  void remember_songs(const std::vector<subsonic::Song>& songs);
  void on_search_changed();
  void activate_entry(std::size_t index);
  void with_album_songs(const std::string& album_id,
                        std::function<void(std::vector<subsonic::Song>)> then);

  // Queue list.
  void sync_queue_rows();
  void refresh_now_playing();
  void refresh_timing();
  std::size_t upcoming_begin() const;
  std::size_t drop_index_at(double x, double y, GtkWidget** row_out,
                            bool* after_out) const;
  void set_drop_highlight(GtkWidget* row, bool after);
  void clear_drop_highlight();
  bool handle_drop(const std::string& payload, std::size_t insert_index);
  // Absolute queue position of the upcoming row `index`, checking it still
  // holds `song_id` (the queue can move under a drag); npos if gone.
  std::size_t resolve_queue_pos(std::size_t abs_pos, const std::string& song_id) const;
  void remove_selected();
  // Buttons acting on the selected browser / queue row.
  void on_browser_button(const std::string& action);
  void on_queue_button(const std::string& action);
  void sync_selection_buttons();

  // Context menus.
  void popup_menu(GtkWidget* list, GtkWidget* popover, GMenuModel* model,
                  double x, double y);
  void on_action(const std::string& name, const std::string& arg);

  // Row factories (GtkSignalListItemFactory callbacks).
  static void browser_setup(GtkSignalListItemFactory*, GtkListItem*, gpointer);
  static void browser_bind(GtkSignalListItemFactory*, GtkListItem*, gpointer);
  static void queue_setup(GtkSignalListItemFactory*, GtkListItem*, gpointer);
  static void queue_bind(GtkSignalListItemFactory*, GtkListItem*, gpointer);
  static void queue_unbind(GtkSignalListItemFactory*, GtkListItem*, gpointer);

  void note(const std::string& what);
  static std::string clock_after(std::int64_t offset_ns);
  static std::string format_duration(std::int64_t ns);

  DjHost& host_;
  ClosedCb on_closed_;
  std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
  // Row album art (off-main-thread decode; see ui/row_covers.hpp).
  std::unique_ptr<RowCovers> covers_;
  GtkWindow* window_ = nullptr;
  bool closing_ = false;

  // Transport (over the queue) and top bar (crossfade, EQ).
  GtkButton* play_button_ = nullptr;
  GtkLabel* time_label_ = nullptr;
  GtkSpinButton* crossfade_spin_ = nullptr;
  GtkLabel* crossfade_label_ = nullptr;
  GtkButton* eq_button_ = nullptr;
  bool updating_spin_ = false;

  // Browser.
  GtkSearchEntry* search_entry_ = nullptr;
  GtkButton* back_button_ = nullptr;
  GtkLabel* browse_title_ = nullptr;
  GtkLabel* browse_status_ = nullptr;
  GtkToggleButton* artists_tab_ = nullptr;
  GtkToggleButton* starred_tab_ = nullptr;
  GtkToggleButton* random_tab_ = nullptr;
  GtkStringList* browser_model_ = nullptr;   // owned by the selection model
  GtkSingleSelection* browser_selection_ = nullptr;
  GtkListView* browser_list_ = nullptr;
  GtkWidget* browser_menu_ = nullptr;        // GtkPopoverMenu
  GtkWidget* open_button_ = nullptr;
  GtkWidget* play_next_button_ = nullptr;
  GtkWidget* append_button_ = nullptr;
  std::vector<Entry> entries_;
  BrowseView view_;
  std::vector<BrowseView> history_;
  unsigned load_generation_ = 0;
  bool updating_tabs_ = false;
  std::string last_search_;
  std::unordered_map<std::string, subsonic::Song> songs_;  // by id, for drops

  // Queue.
  GtkLabel* now_title_ = nullptr;
  GtkLabel* now_detail_ = nullptr;
  GtkLabel* summary_label_ = nullptr;
  GtkStringList* queue_model_ = nullptr;
  GtkSingleSelection* queue_selection_ = nullptr;
  GtkListView* queue_list_ = nullptr;
  GtkWidget* queue_menu_ = nullptr;          // GtkPopoverMenu
  GtkWidget* queue_play_button_ = nullptr;
  GtkWidget* queue_top_button_ = nullptr;
  GtkWidget* queue_remove_button_ = nullptr;
  std::vector<std::string> shown_ids_;       // mirrors queue_model_
  std::unordered_set<GtkListItem*> bound_queue_items_;
  GtkWidget* drop_row_ = nullptr;            // row showing the drop line
  unsigned timing_id_ = 0;
  unsigned timing_idle_id_ = 0;  // coalesced refresh after queue edits
  std::int64_t last_progress_ui_us_ = 0;
};

}  // namespace radio::ui

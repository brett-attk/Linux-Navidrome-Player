// Docked lyrics panel and fullscreen karaoke overlay.

#include "ui_test_support.hpp"

#include "lyrics/store.hpp"
#include "ui/karaoke_overlay.hpp"
#include "ui/lyrics_window.hpp"

#include <cstdint>
#include <vector>

using radio::lyrics::LyricsDocument;
using radio::lyrics::LyricsSourceOption;
namespace ui = radio::test::ui;

namespace {

constexpr std::int64_t kMs = 1'000'000LL;

LyricsDocument synced_doc(const std::string& id = "song-1") {
  LyricsDocument doc;
  doc.song_id = id;
  doc.title = "Test Song";
  doc.artist = "Test Artist";
  doc.source = "lrclib";
  doc.external_id = 77;
  std::string lrc;
  for (int i = 0; i < 40; ++i) {
    char ts[16];
    std::snprintf(ts, sizeof ts, "[%02d:%02d.00]", (i * 2) / 60, (i * 2) % 60);
    lrc += std::string(ts) + "Line number " + std::to_string(i) + "\n";
  }
  doc.synced_lrc = lrc;
  return doc;
}

LyricsDocument word_doc() {
  LyricsDocument doc = synced_doc("song-w");
  doc.has_word_sync = true;
  doc.lyricsfile = R"(version: '1.0'
lines:
  - text: Hello there world
    start_ms: 500
    end_ms: 2500
    words:
      - text: 'Hello '
        start_ms: 500
        end_ms: 1000
      - text: 'there '
        start_ms: 1000
        end_ms: 1800
      - text: world
        start_ms: 1800
        end_ms: 2500
  - text: Second line here
    start_ms: 3000
    end_ms: 5000
)";
  return doc;
}

std::vector<LyricsSourceOption> sources() {
  std::vector<LyricsSourceOption> out(3);
  for (int i = 0; i < 3; ++i) {
    out[i].external_id = 77 + i;
    out[i].duration_sec = 180 + i;
    out[i].has_synced = true;
  }
  return out;
}

void sweep(const std::function<void(std::int64_t)>& set_pos, std::int64_t to_ms,
           std::int64_t step_ms) {
  for (std::int64_t t = 0; t <= to_ms; t += step_ms) {
    set_pos(t * kMs);
    g_main_context_iteration(nullptr, FALSE);
  }
  ui::pump_for(30);
}

}  // namespace

TEST(LyricsWindowUi, follows_playback_and_reports_user_actions) {
  ui::NoGtkWarnings no_warnings;
  int deletes = 0;
  int closes = 0;
  std::vector<std::int64_t> picked;
  std::vector<std::int32_t> offsets;
  radio::ui::LyricsWindow panel(
      synced_doc(), [&] { ++deletes; },
      [&](std::int64_t id) { picked.push_back(id); }, [&] { ++closes; },
      [&](std::int32_t ms) { offsets.push_back(ms); });
  auto* window = ui::host_window(panel.widget(), radio::ui::LyricsWindow::kPreferredWidth, 700);
  panel.present();
  CHECK_TRUE(panel.is_open());
  CHECK_EQ(panel.song_id(), std::string("song-1"));
  sweep([&](std::int64_t ns) { panel.set_position_ns(ns, 200 * kMs); }, 80'000, 250);
  // Seeking backwards re-highlights earlier lines.
  sweep([&](std::int64_t ns) { panel.set_position_ns(ns); }, 4'000, 500);

  panel.set_sources(sources(), 77);
  auto dropdowns = ui::find_all(panel.widget(), GTK_TYPE_DROP_DOWN);
  CHECK_EQ(dropdowns.size(), static_cast<std::size_t>(1));
  CHECK_TRUE(picked.empty());  // setting the list is not a user pick
  gtk_drop_down_set_selected(GTK_DROP_DOWN(dropdowns.at(0)), 2);
  ui::pump_for(10);
  CHECK_EQ(picked.size(), static_cast<std::size_t>(1));
  CHECK_EQ(picked.at(0), static_cast<std::int64_t>(79));

  auto scales = ui::find_all(panel.widget(), GTK_TYPE_SCALE);
  CHECK_EQ(scales.size(), static_cast<std::size_t>(1));
  gtk_range_set_value(GTK_RANGE(scales.at(0)), 500.0);
  ui::pump_for(10);
  CHECK_FALSE(offsets.empty());
  if (!offsets.empty()) {
    CHECK(offsets.back() != 0);
  }

  ui::click(ui::button_with_label(panel.widget(), "Delete lyrics"));
  CHECK_EQ(deletes, 1);

  panel.close();
  CHECK_EQ(closes, 1);
  CHECK_FALSE(panel.is_open());
  panel.close();  // already closed: no second callback
  CHECK_EQ(closes, 1);
  ui::destroy_window(window);
}

TEST(LyricsWindowUi, loading_plain_unavailable_and_new_documents) {
  ui::NoGtkWarnings no_warnings;
  radio::ui::LyricsWindow panel(LyricsDocument{}, {}, {}, {});
  auto* window = ui::host_window(panel.widget(), 420, 600);
  panel.present();
  panel.show_loading("Artist", "Title");
  ui::pump_for(20);

  LyricsDocument plain;
  plain.song_id = "plain";
  plain.plain = "First verse\nSecond verse\n\nChorus";
  panel.set_document(plain);
  panel.set_position_ns(5'000 * kMs);  // unsynced: nothing to follow
  ui::pump_for(20);
  CHECK_EQ(panel.document().song_id, std::string("plain"));

  panel.set_document(word_doc());
  sweep([&](std::int64_t ns) { panel.set_position_ns(ns); }, 6'000, 100);
  panel.show_unavailable("Artist", "Title", "No lyrics found");
  ui::pump_for(20);

  LyricsDocument instrumental = synced_doc("inst");
  instrumental.instrumental = true;
  instrumental.status = radio::lyrics::LyricsStatus::Instrumental;
  panel.set_document(instrumental);
  panel.set_sources({}, 0);
  ui::pump_for(20);
  ui::destroy_window(window);
}

TEST(LyricsWindowUi, destroyed_before_its_idle_runs) {
  ui::NoGtkWarnings no_warnings;
  auto* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
  auto* window = ui::host_window(box, 420, 400);
  {
    radio::ui::LyricsWindow panel(synced_doc(), {}, {}, {});
    gtk_box_append(GTK_BOX(box), panel.widget());
    panel.present();  // queues an idle resync
    gtk_box_remove(GTK_BOX(box), panel.widget());
  }
  ui::pump_for(50);  // the idle must have been cancelled
  ui::destroy_window(window);
}

TEST(KaraokeOverlayUi, word_and_line_highlighting) {
  ui::NoGtkWarnings no_warnings;
  radio::ui::KaraokeOverlay overlay;
  auto* window = ui::host_window(overlay.widget(), 1280, 720);
  overlay.show_loading("Test Artist", "Test Song");
  ui::pump_for(20);
  overlay.set_document(word_doc());
  sweep([&](std::int64_t ns) { overlay.set_position_ns(ns, 150 * kMs); }, 6'000, 50);
  overlay.set_document(synced_doc());
  sweep([&](std::int64_t ns) { overlay.set_position_ns(ns); }, 82'000, 400);
  // Jump back to the start.
  overlay.set_position_ns(0);
  ui::pump_for(50);

  LyricsDocument plain;
  plain.song_id = "p";
  plain.plain = "Unsynced words";
  overlay.set_document(plain);
  overlay.show_status("No synced lyrics");
  gtk_window_set_default_size(window, 640, 360);
  ui::pump_for(50);
  ui::destroy_window(window);
}

// Connect and equalizer dialogs, driven through their real widgets.

#include "ui_test_support.hpp"

#include "audio/eq_settings.hpp"
#include "ui/connect_dialog.hpp"
#include "ui/eq_dialog.hpp"

#include <optional>

namespace ui = radio::test::ui;

namespace {

GtkWindow* newest_toplevel_titled(const char* title) {
  GtkWindow* found = nullptr;
  for (GtkWindow* w : ui::toplevels()) {
    const char* t = gtk_window_get_title(w);
    if (t != nullptr && std::string(t) == title) {
      found = w;
    }
  }
  return found;
}

void set_entry(GtkWidget* entry, const char* text) {
  gtk_editable_set_text(GTK_EDITABLE(entry), text);
}

}  // namespace

TEST(ConnectDialogUi, prefills_and_returns_entered_values) {
  ui::NoGtkWarnings no_warnings;
  auto* parent = ui::host_window(gtk_label_new("parent"), 400, 300);
  radio::AppConfig initial;
  initial.server_url = "http://old:4533";
  initial.username = "old-user";
  radio::ui::ConnectDialog dialog(parent, initial);
  std::optional<std::optional<radio::ui::ConnectResult>> result;
  dialog.present([&](std::optional<radio::ui::ConnectResult> r) { result = r; });
  ui::pump_for(50);

  GtkWindow* window = newest_toplevel_titled("Connect to Navidrome");
  CHECK_TRUE(window != nullptr);
  auto entries = ui::find_all(GTK_WIDGET(window), GTK_TYPE_ENTRY);
  CHECK_EQ(entries.size(), static_cast<std::size_t>(3));
  if (entries.size() == 3) {
    CHECK_EQ(std::string(gtk_editable_get_text(GTK_EDITABLE(entries[0]))),
             std::string("http://old:4533"));
    set_entry(entries[0], "http://new:4533");
    set_entry(entries[1], "alice");
    set_entry(entries[2], "pw");
  }
  ui::click(ui::button_with_label(GTK_WIDGET(window), "Connect"));
  ui::pump_for(30);
  CHECK_TRUE(result.has_value() && result->has_value());
  if (result && *result) {
    CHECK_EQ((*result)->server_url, std::string("http://new:4533"));
    CHECK_EQ((*result)->username, std::string("alice"));
    CHECK_EQ((*result)->password, std::string("pw"));
  }
  CHECK_TRUE(newest_toplevel_titled("Connect to Navidrome") == nullptr);
  ui::destroy_window(parent);
}

TEST(ConnectDialogUi, cancel_and_window_close_report_nothing) {
  ui::NoGtkWarnings no_warnings;
  auto* parent = ui::host_window(gtk_label_new("parent"), 400, 300);
  {
    radio::ui::ConnectDialog dialog(parent, radio::AppConfig{});
    int calls = 0;
    bool got_value = true;
    dialog.present([&](std::optional<radio::ui::ConnectResult> r) {
      ++calls;
      got_value = r.has_value();
    });
    ui::pump_for(30);
    ui::click(ui::button_with_label(
        GTK_WIDGET(newest_toplevel_titled("Connect to Navidrome")), "Cancel"));
    ui::pump_for(30);
    CHECK_EQ(calls, 1);
    CHECK_FALSE(got_value);
  }
  {
    radio::ui::ConnectDialog dialog(parent, radio::AppConfig{});
    int calls = 0;
    dialog.present([&](std::optional<radio::ui::ConnectResult> r) {
      ++calls;
      CHECK_FALSE(r.has_value());
    });
    ui::pump_for(30);
    gtk_window_close(newest_toplevel_titled("Connect to Navidrome"));
    ui::pump_for(30);
    CHECK_EQ(calls, 1);
  }
  ui::destroy_window(parent);
}

TEST(EqDialogUi, switch_presets_and_bands_report_changes) {
  ui::NoGtkWarnings no_warnings;
  auto* parent = ui::host_window(gtk_label_new("parent"), 400, 300);
  radio::audio::EqSettings initial;
  initial.preset = "Rock";
  std::vector<radio::audio::EqSettings> changes;
  auto* dialog = new radio::ui::EqDialog(  // deletes itself on close
      parent, initial,
      [&](const radio::audio::EqSettings& s) { changes.push_back(s); });
  dialog->present();
  ui::pump_for(50);
  GtkWindow* window = newest_toplevel_titled("Equalizer");
  CHECK_TRUE(window != nullptr);
  CHECK_TRUE(changes.empty());  // building the UI reports nothing

  auto switches = ui::find_all(GTK_WIDGET(window), GTK_TYPE_SWITCH);
  CHECK_EQ(switches.size(), static_cast<std::size_t>(1));
  gtk_switch_set_active(GTK_SWITCH(switches.at(0)), TRUE);
  ui::pump_for(10);
  CHECK_FALSE(changes.empty());
  CHECK_TRUE(!changes.empty() && changes.back().enabled);

  // Pick another preset: gains follow it.
  auto dropdowns = ui::find_all(GTK_WIDGET(window), GTK_TYPE_DROP_DOWN);
  CHECK_EQ(dropdowns.size(), static_cast<std::size_t>(1));
  const auto& presets = radio::audio::eq_presets();
  gtk_drop_down_set_selected(GTK_DROP_DOWN(dropdowns.at(0)),
                             static_cast<guint>(presets.size()));  // last preset
  ui::pump_for(10);
  CHECK_EQ(changes.back().preset, presets.back().name);
  CHECK_NEAR(changes.back().gains_db[0], presets.back().gains_db[0], 1e-6);

  // Moving a band makes it Custom.
  auto scales = ui::find_all(GTK_WIDGET(window), GTK_TYPE_SCALE);
  CHECK_EQ(scales.size(), static_cast<std::size_t>(radio::audio::kEqBands));
  gtk_range_set_value(GTK_RANGE(scales.at(3)), 7.0);
  ui::pump_for(10);
  CHECK_NEAR(changes.back().gains_db[3], 7.0, 1e-6);
  CHECK_EQ(changes.back().preset, std::string("Custom"));
  gtk_drop_down_set_selected(GTK_DROP_DOWN(dropdowns.at(0)), 0);  // "Custom"
  ui::pump_for(10);

  ui::click(ui::button_with_label(GTK_WIDGET(window), "Close"));
  ui::pump_for(30);
  CHECK_TRUE(newest_toplevel_titled("Equalizer") == nullptr);
  ui::destroy_window(parent);
}

TEST(EqDialogUi, closes_with_its_parent) {
  ui::NoGtkWarnings no_warnings;
  auto* parent = ui::host_window(gtk_label_new("parent"), 400, 300);
  auto* dialog = new radio::ui::EqDialog(parent, radio::audio::EqSettings{},
                                         [](const radio::audio::EqSettings&) {});
  dialog->present();
  ui::pump_for(30);
  ui::destroy_window(parent);  // dialog must free itself, not crash
  CHECK_TRUE(newest_toplevel_titled("Equalizer") == nullptr);
}

TEST(EqDialogUi, title_bar_close_frees_once) {
  ui::NoGtkWarnings no_warnings;
  auto* parent = ui::host_window(gtk_label_new("parent"), 400, 300);
  auto* dialog = new radio::ui::EqDialog(parent, radio::audio::EqSettings{},
                                         [](const radio::audio::EqSettings&) {});
  dialog->present();
  ui::pump_for(30);
  // Same path as the window's X button: close-request, then destroy.
  gtk_window_close(newest_toplevel_titled("Equalizer"));
  ui::pump_for(30);
  CHECK_TRUE(newest_toplevel_titled("Equalizer") == nullptr);
  ui::destroy_window(parent);
}

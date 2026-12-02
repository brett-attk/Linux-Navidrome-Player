// UI test runner. Re-runs itself inside a private Xvfb server so windows
// never appear on the desktop; skips (exit 77) when xvfb-run is missing.
// RADIO_UI_TEST_USE_DESKTOP=1 runs on the current display instead.

#include "ui_test_support.hpp"

#include "lyrics/fetcher.hpp"
#include "lyrics/store.hpp"
#include "test_helpers.hpp"
#include "util/log.hpp"

#include <adwaita.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <vector>

namespace radio::test::ui {
namespace {

std::mutex g_warn_mu;
std::vector<std::string> g_warnings;

bool interesting_domain(const char* domain) {
  if (domain == nullptr) {
    return true;
  }
  for (const char* d : {"Gtk", "Gdk", "Gsk", "GLib", "GLib-GObject", "GLib-GIO",
                        "Adwaita", "Pango", "GdkPixbuf"}) {
    if (std::strcmp(domain, d) == 0) {
      return true;
    }
  }
  return false;
}

GLogWriterOutput record_warnings(GLogLevelFlags level, const GLogField* fields,
                                 gsize n_fields, gpointer) {
  const int masked = level & G_LOG_LEVEL_MASK;
  if (masked == G_LOG_LEVEL_WARNING || masked == G_LOG_LEVEL_CRITICAL) {
    const char* domain = nullptr;
    const char* message = nullptr;
    for (gsize i = 0; i < n_fields; ++i) {
      if (fields[i].length >= 0) {
        continue;
      }
      if (std::strcmp(fields[i].key, "GLIB_DOMAIN") == 0) {
        domain = static_cast<const char*>(fields[i].value);
      } else if (std::strcmp(fields[i].key, "MESSAGE") == 0) {
        message = static_cast<const char*>(fields[i].value);
      }
    }
    if (interesting_domain(domain)) {
      std::lock_guard<std::mutex> lock(g_warn_mu);
      g_warnings.push_back(std::string(domain ? domain : "?") + ": " +
                           (message ? message : "(no message)"));
    }
  }
  return g_log_writer_default(level, fields, n_fields, nullptr);
}

int rerun_under_xvfb(char** argv) {
  gchar* xvfb = g_find_program_in_path("xvfb-run");
  if (xvfb == nullptr) {
    std::cout << "[radio-ui-tests] SKIP: xvfb-run not found (install xvfb, or set "
                 "RADIO_UI_TEST_USE_DESKTOP=1)\n";
    return 77;
  }
  g_setenv("RADIO_UI_TEST_UNDER_XVFB", "1", TRUE);
  g_setenv("GDK_BACKEND", "x11", TRUE);
  g_unsetenv("WAYLAND_DISPLAY");
  std::vector<char*> args = {xvfb, const_cast<char*>("-a"), const_cast<char*>("-s"),
                             const_cast<char*>("-screen 0 1920x1080x24 -nolisten tcp"),
                             argv[0], nullptr};
  execv(xvfb, args.data());
  std::perror("execv xvfb-run");
  return 1;
}

}  // namespace

std::vector<std::string> take_gtk_warnings() {
  std::lock_guard<std::mutex> lock(g_warn_mu);
  std::vector<std::string> out;
  out.swap(g_warnings);
  return out;
}

GtkWindow* host_window(GtkWidget* child, int width, int height) {
  auto* window = GTK_WINDOW(gtk_window_new());
  gtk_window_set_default_size(window, width, height);
  gtk_window_set_child(window, child);
  gtk_window_present(window);
  pump_until([&] { return gtk_widget_get_mapped(GTK_WIDGET(window)); }, 5000);
  pump_for(50);
  return window;
}

void destroy_window(GtkWindow* window) {
  gtk_window_destroy(window);
  pump_for(30);
}

}  // namespace radio::test::ui

int main(int, char** argv) {
  if (g_getenv("RADIO_UI_TEST_UNDER_XVFB") == nullptr &&
      g_getenv("RADIO_UI_TEST_USE_DESKTOP") == nullptr) {
    return radio::test::ui::rerun_under_xvfb(argv);
  }

  // Never touch the user's config, session, lyrics, covers or log.
  const auto home = make_temp_dir("radio-ui-tests");
  for (const char* var : {"XDG_CONFIG_HOME", "XDG_CACHE_HOME", "XDG_STATE_HOME",
                          "XDG_DATA_HOME"}) {
    const auto dir = home / var;
    std::filesystem::create_directories(dir);
    g_setenv(var, dir.c_str(), TRUE);
  }
  std::cout << std::unitbuf;  // keep test names if a test crashes
  // Same renderer the app forces (src/main.cpp); Xvfb has no Vulkan.
  if (g_getenv("GSK_RENDERER") == nullptr) {
    g_setenv("GSK_RENDERER", "gl", TRUE);
  }
  // Xvfb has no Vulkan; skip GDK's probe (and Mesa's noise about it).
  g_setenv("GDK_DISABLE", "vulkan", TRUE);
  g_setenv("GDK_DEBUG", "vulkan-disable", FALSE);
  g_setenv("RADIO_AUDIO_SINK", "fakesink", TRUE);
  g_setenv("GSETTINGS_BACKEND", "memory", TRUE);
  g_setenv("NO_AT_BRIDGE", "1", TRUE);
  // CI runners have no accessibility bus; GTK 4 warns about it on the first
  // window, and the tests treat any GTK warning as a failure.
  g_setenv("GTK_A11Y", "none", TRUE);
  radio::util::log_init_for_test((home / "ui-tests.log").string());

  if (!gtk_init_check()) {
    std::cout << "[radio-ui-tests] SKIP: no display\n";
    return 77;
  }
  adw_init();
  g_log_set_writer_func(radio::test::ui::record_warnings, nullptr, nullptr);

  const int rc = radio::test::run_all();
  if (rc != 0) {
    std::cout << "[radio-ui-tests] app log: " << (home / "ui-tests.log") << "\n";
  }
  radio::util::log_shutdown();
  if (rc == 0) {
    std::error_code ec;
    std::filesystem::remove_all(home, ec);
  }
  return rc;
}

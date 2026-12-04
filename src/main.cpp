#include "app_icon.hpp"
#include "audio/player.hpp"
#include "cache/cover_cache.hpp"
#include "ui/main_window.hpp"
#include "util/log.hpp"
#include "util/main_loop_watchdog.hpp"

#include <adwaita.h>

#include <memory>

namespace {

// Owns the single main window for the process lifetime.
std::unique_ptr<radio::ui::MainWindow> g_window;

// Filled by GApplication option parsing before activate. OpenGL is the
// default; the beat stage falls back to Cairo on its own when GL is missing
// or fails, and --no-opengl-home-fx forces Cairo.
gboolean g_opengl_home_fx = TRUE;
// DJ mode (the DJ window) is offered only with --dj-mode.
gboolean g_dj_mode = FALSE;

void on_activate(GApplication* app, gpointer) {
  radio::util::log_info("app", "activate");
  radio::register_app_icon_theme();
  // GApplication may emit "activate" more than once (e.g. re-launch); reuse window.
  if (!g_window) {
    // First activation runs only in the primary instance (a second launch
    // just activates this one), before anything has played here.
    const char* prgname = g_get_prgname();
    radio::audio::purge_stale_download_buffers(
        g_get_user_cache_dir(), prgname != nullptr ? prgname : "");
    radio::util::log_info(
        "app", std::string{"creating main window opengl_home_fx="} +
                   (g_opengl_home_fx ? "true" : "false") +
                   " dj_mode=" + (g_dj_mode ? "true" : "false"));
    g_window = std::make_unique<radio::ui::MainWindow>(
        ADW_APPLICATION(app), g_opengl_home_fx != FALSE, g_dj_mode != FALSE);
  }
  g_window->present();
}

}  // namespace

int main(int argc, char** argv) {
  // GTK's default Vulkan renderer crashes in libvulkan_radeon.so (null write
  // at offset 8) when a surface is resized. Karaoke fullscreen and the
  // equalizer dialog both do that. The GL renderer does not. An explicit
  // GSK_RENDERER in the environment still wins.
  if (g_getenv("GSK_RENDERER") == nullptr) {
    g_setenv("GSK_RENDERER", "gl", TRUE);
  }
  radio::util::log_init();
  radio::util::log_install_crash_handlers();
  radio::util::log_install_glib_logger();
  adw_init();
  g_set_prgname(radio::kAppIconName);
  g_set_application_name("Radio Player");
  radio::util::log_info("app", "log_path=" + radio::util::log_path() +
                                   " run_id=" + radio::util::log_run_id());
  const char* gsk_renderer = g_getenv("GSK_RENDERER");
  radio::util::log_info("app", std::string{"gsk_renderer="} +
                                   (gsk_renderer != nullptr ? gsk_renderer
                                                            : "default"));
  radio::util::log_info("app", "purging expired cover cache");
  radio::cache::CoverCache::purge_expired();
  auto* app = adw_application_new(radio::kAppIconName,
                                  G_APPLICATION_DEFAULT_FLAGS);

  const GOptionEntry entries[] = {
      {"no-opengl-home-fx", 0, G_OPTION_FLAG_REVERSE, G_OPTION_ARG_NONE,
       &g_opengl_home_fx,
       "Draw Home beat visuals with Cairo instead of OpenGL (OpenGL is the "
       "default and falls back to Cairo when unsupported)",
       nullptr},
      // Kept so older launch scripts still start; OpenGL is now the default.
      {"opengl-home-fx", 0, G_OPTION_FLAG_HIDDEN, G_OPTION_ARG_NONE,
       &g_opengl_home_fx, "Use OpenGL for Home beat visuals (the default)",
       nullptr},
      {"dj-mode", 0, 0, G_OPTION_ARG_NONE, &g_dj_mode,
       "Enable DJ mode: a DJ button (and Ctrl+D) opens a separate window for "
       "search, queue arranging, crossfade and queue timing",
       nullptr},
      {nullptr, 0, 0, G_OPTION_ARG_NONE, nullptr, nullptr, nullptr},
  };
  g_application_add_main_option_entries(G_APPLICATION(app), entries);

  g_signal_connect(app, "activate", G_CALLBACK(on_activate), nullptr);
  int status = 0;
  {
    // Logs main-loop stalls ([perf]) so UI work that blocks can be traced.
    radio::util::MainLoopWatchdog watchdog;
    // Blocks here until the app quits; returns process exit code.
    status = g_application_run(G_APPLICATION(app), argc, argv);
  }
  if (g_opengl_home_fx) {
    radio::util::log_info(
        "app",
        std::string{"opengl-home-fx was on; inspect category=beat lines in "} +
            radio::util::log_path());
  }
  radio::util::log_info("app", "application_run finished status=" +
                                   std::to_string(status));
  g_window.reset();  // destroy C++ window before dropping the GApplication ref
  g_object_unref(app);
  radio::util::log_shutdown();
  return status;
}

#include "minitest.hpp"

#include "util/log.hpp"

#include <glib.h>

#include <filesystem>
#include <string>
#include <system_error>

int main() {
  // Anything logged without a test's own log file (log_init_for_test) goes
  // to the default XDG state path: keep that away from the user's real
  // ~/.local/state/radio-player/radio-player.log.
  gchar* tmp = g_dir_make_tmp("radio-tests-XXXXXX", nullptr);
  const std::string state_dir = tmp ? tmp : "";
  g_free(tmp);
  if (!state_dir.empty()) {
    g_setenv("XDG_STATE_HOME", state_dir.c_str(), TRUE);
  }

  const int rc = radio::test::run_all();
  // Ensure no joinable log writer remains if a test logged without shutdown.
  radio::util::log_shutdown();

  if (!state_dir.empty()) {
    std::error_code ec;
    std::filesystem::remove_all(state_dir, ec);
  }
  return rc;
}

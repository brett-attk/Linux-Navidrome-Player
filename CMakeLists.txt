cmake_minimum_required(VERSION 3.20)
project(radio-player VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Debug aid: AddressSanitizer + UndefinedBehaviorSanitizer for every target.
#   cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug -DRADIO_SANITIZE=ON
option(RADIO_SANITIZE "Build with AddressSanitizer and UBSan" OFF)
if(RADIO_SANITIZE)
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer
                      -fno-sanitize-recover=undefined)
  add_link_options(-fsanitize=address,undefined)
endif()

# Line/branch coverage with gcov. Report with scripts/coverage.py:
#   cmake -S . -B build-cov -DCMAKE_BUILD_TYPE=Debug -DRADIO_COVERAGE=ON
#   cmake --build build-cov && python3 scripts/coverage.py build-cov
option(RADIO_COVERAGE "Instrument for gcov line coverage" OFF)
if(RADIO_COVERAGE)
  add_compile_options(--coverage -O0)
  add_compile_definitions(RADIO_COVERAGE=1)
  add_link_options(--coverage)
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(GTK4 REQUIRED IMPORTED_TARGET gtk4)
pkg_check_modules(ADWAITA REQUIRED IMPORTED_TARGET libadwaita-1)
pkg_check_modules(GSTREAMER REQUIRED IMPORTED_TARGET gstreamer-1.0)
pkg_check_modules(GST_AUDIO REQUIRED IMPORTED_TARGET gstreamer-audio-1.0)
pkg_check_modules(GST_CONTROLLER REQUIRED IMPORTED_TARGET gstreamer-controller-1.0)
pkg_check_modules(LIBSOUP REQUIRED IMPORTED_TARGET libsoup-3.0)
pkg_check_modules(GDKPIXBUF REQUIRED IMPORTED_TARGET gdk-pixbuf-2.0)
pkg_check_modules(EPOXY REQUIRED IMPORTED_TARGET epoxy)

find_package(nlohmann_json 3.2.0 QUIET)
if(NOT nlohmann_json_FOUND)
  message(STATUS "nlohmann_json package not found; expecting system include <nlohmann/json.hpp>")
endif()

# Shared non-UI library used by the app and unit tests.
add_library(radio-core STATIC
  src/config.cpp
  src/session.cpp
  src/session_saver.cpp
  src/cache/cover_cache.cpp
  src/subsonic/client.cpp
  src/subsonic/parse.cpp
  src/subsonic/library_poller.cpp
  src/audio/player.cpp
  src/audio/transport.cpp
  src/queue/play_queue.cpp
  src/discovery/lan_discovery.cpp
  src/lyrics/lrc.cpp
  src/lyrics/lyricsfile.cpp
  src/lyrics/store.cpp
  src/lyrics/fetcher.cpp
  src/lyrics/service.cpp
  src/util/log.cpp
  src/util/main_loop_watchdog.cpp
)

target_include_directories(radio-core PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(radio-core PUBLIC
  PkgConfig::GTK4
  PkgConfig::GSTREAMER
  PkgConfig::GST_AUDIO
  PkgConfig::GST_CONTROLLER
  PkgConfig::LIBSOUP
  PkgConfig::GDKPIXBUF
)

if(nlohmann_json_FOUND)
  target_link_libraries(radio-core PUBLIC nlohmann_json::nlohmann_json)
endif()

target_compile_options(radio-core PRIVATE -Wall -Wextra -Wpedantic)

# GTK/libadwaita UI, shared by the app and the UI tests.
add_library(radio-ui STATIC
  src/ui/connect_dialog.cpp
  src/ui/cover_loader.cpp
  src/ui/eq_dialog.cpp
  src/ui/lyrics_window.cpp
  src/ui/karaoke_overlay.cpp
  src/ui/beat_stage.cpp
  src/ui/beat_stage_cairo.cpp
  src/ui/beat_stage_gl.cpp
  src/ui/gl_object.cpp
  src/ui/main_window.cpp
  src/ui/dj_window.cpp
  src/ui/row_covers.cpp
)

target_link_libraries(radio-ui PUBLIC
  radio-core
  PkgConfig::ADWAITA
  PkgConfig::EPOXY
)

target_compile_options(radio-ui PRIVATE -Wall -Wextra -Wpedantic)

# Resolve icons from the source tree while developing / running from build/.
target_compile_definitions(radio-ui PUBLIC
  RADIO_ICON_DIR="${CMAKE_SOURCE_DIR}/data/icons"
)

add_executable(radio-player src/main.cpp)
target_link_libraries(radio-player PRIVATE radio-ui)
target_compile_options(radio-player PRIVATE -Wall -Wextra -Wpedantic)

enable_testing()
add_executable(radio-tests
  tests/test_main.cpp
  tests/test_play_queue.cpp
  tests/test_queue_timing.cpp
  tests/test_util_safe.cpp
  tests/test_log.cpp
  tests/test_main_loop_watchdog.cpp
  tests/test_eq_settings.cpp
  tests/test_config_session.cpp
  tests/test_cover_cache.cpp
  tests/test_subsonic_parse.cpp
  tests/test_client_urls.cpp
  tests/test_client_http.cpp
  tests/test_lan_discovery.cpp
  tests/test_beat_math.cpp
  tests/test_scrobble.cpp
  tests/test_library_poller.cpp
  tests/test_player_buffering.cpp
  tests/test_player_playback.cpp
  tests/test_transport.cpp
  tests/test_lyrics_lrc.cpp
  tests/test_lyricsfile.cpp
  tests/test_lyrics_store.cpp
  tests/test_lyrics_fetcher.cpp
  tests/test_lyrics_service.cpp
  tests/test_lyrics_document.cpp
)

target_include_directories(radio-tests PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/tests
)

target_link_libraries(radio-tests PRIVATE radio-core)
target_compile_options(radio-tests PRIVATE -Wall -Wextra -Wpedantic)

add_test(NAME radio-tests COMMAND radio-tests)

include(GNUInstallDirs)

configure_file(
  ${CMAKE_SOURCE_DIR}/data/ai.workspace.radioplayer.desktop.in
  ${CMAKE_BINARY_DIR}/ai.workspace.radioplayer.desktop
  @ONLY
)

install(TARGETS radio-player RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(DIRECTORY ${CMAKE_SOURCE_DIR}/data/icons/hicolor
        DESTINATION ${CMAKE_INSTALL_DATADIR}/icons)
install(FILES ${CMAKE_BINARY_DIR}/ai.workspace.radioplayer.desktop
        DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)

# UI tests need a display. The binary re-runs itself inside a private Xvfb
# server (xvfb-run) so nothing appears on the desktop, and skips (exit 77)
# when xvfb-run is not installed.
add_executable(radio-ui-tests
  tests/ui/test_ui_main.cpp
  tests/ui/test_beat_stage.cpp
  tests/ui/test_lyrics_widgets.cpp
  tests/ui/test_dialogs.cpp
  tests/ui/test_main_window.cpp
  tests/ui/test_dj_window.cpp
)

target_include_directories(radio-ui-tests PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/tests
)

target_link_libraries(radio-ui-tests PRIVATE radio-ui)
target_compile_options(radio-ui-tests PRIVATE -Wall -Wextra -Wpedantic)

add_test(NAME radio-ui-tests COMMAND radio-ui-tests)
set_tests_properties(radio-ui-tests PROPERTIES
  SKIP_RETURN_CODE 77
  TIMEOUT 300
)
set_tests_properties(radio-tests PROPERTIES
  ENVIRONMENT "RADIO_AUDIO_SINK=fakesink"
)

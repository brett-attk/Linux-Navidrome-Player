# Linux Navidrome Player

A desktop music player for Linux that connects to a [Navidrome](https://www.navidrome.org/) music server (or another server that speaks the same common “Subsonic” web API that many self-hosted libraries use).

Browse your library, play albums and queues, favorite and rate songs, and keep your server’s play history up to date while you listen.

Built with GTK 4 and libadwaita (the usual toolkit for modern GNOME-style Linux apps), in C++.

**License:** [MIT](LICENSE)

---

## Requirements

- A Linux desktop (Wayland or X11)
- CMake **3.20+**
- A C++20 compiler (`g++` or `clang++`)
- Development packages for GTK 4, libadwaita, GStreamer (audio playback), libsoup 3 (HTTP), and nlohmann-json
- A Navidrome server you can reach on your network (or another Subsonic-compatible server)

---

## 1. Install dependencies

### Debian / Ubuntu

```bash
sudo apt update
sudo apt install \
  build-essential \
  cmake \
  pkg-config \
  libgtk-4-dev \
  libadwaita-1-dev \
  libgstreamer1.0-dev \
  libgstreamer-plugins-base1.0-dev \
  gstreamer1.0-plugins-good \
  gstreamer1.0-plugins-bad \
  gstreamer1.0-libav \
  libsoup-3.0-dev \
  libepoxy-dev \
  nlohmann-json3-dev
```

### Fedora

```bash
sudo dnf install \
  gcc-c++ \
  cmake \
  pkgconf-pkg-config \
  gtk4-devel \
  libadwaita-devel \
  gstreamer1-devel \
  gstreamer1-plugins-base-devel \
  gstreamer1-plugins-good \
  gstreamer1-plugins-bad-free \
  gstreamer1-plugin-libav \
  libsoup3-devel \
  libepoxy-devel \
  json-devel
```

### Arch Linux

```bash
sudo pacman -S --needed \
  base-devel \
  cmake \
  gtk4 \
  libadwaita \
  gstreamer \
  gst-plugins-base \
  gst-plugins-good \
  gst-plugins-bad \
  gst-libav \
  libsoup3 \
  libepoxy \
  nlohmann-json
```

To run the UI tests you also need Xvfb: `xvfb` (Debian/Ubuntu), `xorg-x11-server-Xvfb` (Fedora) or `xorg-server-xvfb` (Arch). Without it they are skipped.

---

## 2. Get the source

```bash
git clone https://github.com/brett-attk/Linux-Navidrome-Player.git
cd Linux-Navidrome-Player
```

Or, if you already have this directory:

```bash
cd /path/to/Linux-Navidrome-Player
```

---

## 3. Configure

Create a Release build directory:

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
```

For a Debug build instead:

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
```

---

## 4. Build

```bash
cmake --build build -j"$(nproc)"
```

| Binary | Path |
|--------|------|
| App | `build/radio-player` |
| Unit tests | `build/radio-tests` |
| UI tests | `build/radio-ui-tests` |

---

## 5. Run (from the build tree)

```bash
./build/radio-player

# Home beat visuals use OpenGL by default (desktop OpenGL 3.3 core or
# OpenGL ES 3.0, e.g. ARM boards) and fall back to Cairo when GL is
# unsupported or fails. To force Cairo:
./build/radio-player --no-opengl-home-fx

# DJ mode (the DJ button and Ctrl+D) is only offered with:
./build/radio-player --dj-mode
```

To install it into your user app menu (Activities / launcher) with the retro radio icon, see [§7 Install so it appears with your other apps](#7-install-so-it-appears-with-your-other-apps).

### First-time connection

1. On launch, the **Connect to Navidrome** dialog appears (or click **Server** in the header bar).
2. Enter:
   - **Server URL** — for example `http://192.168.1.10:4533` (Navidrome’s default port is **4533**)
   - **Username**
   - **Password**
3. Or click **Discover on LAN** to search your local network for a server automatically.
4. Click **Connect**.

Saved settings live on your machine only:

| What | Where |
|------|--------|
| Server login | `~/.config/radio-player/config.json` |
| Last queue / playback position | `~/.config/radio-player/session.json` |
| Downloaded album art | `~/.cache/radio-player/covers/` |
| Cached song lyrics | `~/.cache/radio-player/lyrics/` |
| App log (actions + diagnostics) | `~/.local/state/radio-player/radio-player.log` |

### Logging

The player writes an async, rotating log for bug reports and root-cause analysis.

- **Levels:** `DEBUG`, `INFO`, `WARN`, `ERROR` (default minimum: `INFO`)
- **Format:** `<utc> [<LEVEL>] [<category>] <message>` with `key=value` fields
- **Categories:** `app`, `ui`, `playback`, `queue`, `http`, `library`, `session`, `config`, `gst`, `transport`, `dj`, `perf`
  - `transport`: track changes (gapless switch, crossfade preroll/start/end, `gap:` warnings when a change was audible)
  - `dj`: the DJ window (opened/closed, browse, search by query length only, every queue edit with positions and song ids)
  - `perf`: main-loop watchdog. `main loop stalled ms=… context=…` names the last UI action when the GTK main thread was blocked for 250 ms or more
  - `playback`: `underrun:` warnings mean the music paused mid-track to refill its network buffer
- **Verbosity:** set `RADIO_LOG_LEVEL=debug|info|warn|error` before launching
- **Secrets:** passwords, auth tokens, and full stream/API URLs are never logged

When reporting a bug, attach `~/.local/state/radio-player/radio-player.log` from the affected run (the startup line includes `pid=` and `run=`).

---

## How listening is recorded on the server (“scrobbling”)

Just starting to stream a file is not enough for Navidrome to treat a song as “played.” The player must also **tell the server** that you listened.

That report is traditionally called a **scrobble** (the same idea as Last.fm “scrobbling”): a small message from the player saying “this user listened to this track.”

This app does that in two steps:

1. When a track **starts**, it notifies the server that it is now playing (does not usually increase the play count).
2. After you have listened long enough — about **30 seconds** or **half the song**, whichever comes first — or when the track ends / you skip after that point, it sends a **submitted** listen. That is what updates **play counts**, **Recently Played**, and similar Home sections on the server.

So if play counts look wrong in another client, check that this player stayed open long enough on the track for a submitted listen to be sent.

---

## 6. Run tests

```bash
cmake --build build -j"$(nproc)"
ctest --test-dir build --output-on-failure
```

There are two test binaries:

- `radio-tests`: everything below the UI (Subsonic client, library sync, lyrics, playback, config, logging). Network tests talk to a small HTTP server inside the test process, and playback goes to a silent GStreamer `fakesink`, so nothing needs a real server or sound card.
- `radio-ui-tests`: the GTK side, including the whole main window against a fake Navidrome (browse, play, rate, lyrics, karaoke, mini mode, shutdown), the DJ window (search, browse, add, drag-and-drop, remove, timing, crossfade, EQ, and a 5,000-song queue that must stay within a main-thread time budget), every beat visual with Cairo and OpenGL, and the dialogs. It re-runs itself inside a private Xvfb server, so no windows appear on your desktop. Without `xvfb-run` (package `xvfb`) it is skipped. Any GTK warning or critical fails the test.

Run one directly, optionally filtered by name:

```bash
./build/radio-tests
RADIO_TEST_FILTER=LyricsService ./build/radio-tests
RADIO_TEST_FILTER=MainWindowUi ./build/radio-ui-tests
```

Neither binary touches your real config, session, lyrics cache or log: the UI tests use temporary XDG directories.

Line coverage (no extra tools beyond GCC's `gcov`):

```bash
cmake -S . -B build-cov -DCMAKE_BUILD_TYPE=Debug -DRADIO_COVERAGE=ON
cmake --build build-cov -j"$(nproc)"
python3 scripts/coverage.py build-cov --min 78 --min-ui 78
```

When Claude Code works in this repository, a Stop hook (`.claude/settings.json` → `scripts/ai-test-gate.py`) builds and runs both test binaries in `build-check/` every time it finishes a turn, and sends any failure back to it to fix. Once the tests pass it also rebuilds the app in `build/` (`build/radio-player`), so it is ready to run without building it yourself. It is skipped when no file under `src/`, `tests/` or `CMakeLists.txt` changed since the last passing run.

Random UI clicks against a live window (needs a graphical session, and Radio Player must not already be running). The script prints a seed you can pass back to replay a failure. It restores `~/.config/radio-player/config.json` and `session.json` when it finishes. It launches the app with `--dj-mode`, opens the DJ window and works the queue from there (search, tabs, rows, transport, crossfade, EQ, shuffle/clear up next, fast bursts), leaving it open some of the time while it clicks the main window. Besides crashes and GTK errors, a run fails on a playback interruption: a `gap:` between tracks, a mid-track `underrun:`, or a main-loop stall of 500 ms or more (shorter stalls are listed at the end). `--no-dj` launches without DJ mode and fails if a DJ button appears.

```bash
python3 scripts/chaos-monkey.py
python3 scripts/chaos-monkey.py --seed 61351128 --sessions 3 --actions 40
```

To catch memory errors (use-after-free, overflows) while clicking around, build with AddressSanitizer and UBSan and point the script at that binary. A sanitizer report on stderr counts as a failure.

```bash
cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug -DRADIO_SANITIZE=ON
cmake --build build-asan -j"$(nproc)"
ASAN_OPTIONS=detect_leaks=0 ctest --test-dir build-asan --output-on-failure
ASAN_OPTIONS=detect_leaks=0 python3 scripts/chaos-monkey.py --binary build-asan/radio-player
```

---

## 7. Install so it appears with your other apps

Install **Radio Player** for your user account so it shows up in the system app menu (GNOME Activities, KDE Application Launcher, etc.) with the retro radio icon. No root/`sudo` required.

### Steps (user-local install)

From the project root:

```bash
# 1) Configure with your user prefix (so the menu Exec= path is correct)
cmake -S . -B build \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX="$HOME/.local"

# 2) Build
cmake --build build -j"$(nproc)"

# 3) Install binary, .desktop entry, and icons
cmake --install build

# 4) Refresh desktop/icon caches (ignore errors if a tool is missing)
update-desktop-database "$HOME/.local/share/applications" 2>/dev/null || true
gtk-update-icon-cache -f -t "$HOME/.local/share/icons/hicolor" 2>/dev/null || true
```

### What gets installed

| What | Where |
|------|--------|
| Binary | `~/.local/bin/radio-player` |
| App menu entry | `~/.local/share/applications/ai.workspace.radioplayer.desktop` |
| Icons (retro radio) | `~/.local/share/icons/hicolor/*/apps/ai.workspace.radioplayer.*` |

### Launch it

1. Open your app menu / Activities overview.
2. Search for **Radio Player** — it should appear with the wooden retro radio icon.
3. Or run from a terminal:

```bash
~/.local/bin/radio-player
```

If the terminal says “command not found”, add `~/.local/bin` to your `PATH` (many distros already do this after a new login). Example for bash — add to `~/.bashrc` then open a new terminal:

```bash
export PATH="$HOME/.local/bin:$PATH"
```

If the icon looks stale after reinstalling, log out/in or run the `gtk-update-icon-cache` line again.

### System-wide install (optional)

```bash
cmake -S . -B build \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX=/usr/local
cmake --build build -j"$(nproc)"
sudo cmake --install build
sudo update-desktop-database /usr/local/share/applications 2>/dev/null || true
sudo gtk-update-icon-cache -f -t /usr/local/share/icons/hicolor 2>/dev/null || true
```

### Uninstall (user install)

```bash
rm -f "$HOME/.local/bin/radio-player"
rm -f "$HOME/.local/share/applications/ai.workspace.radioplayer.desktop"
rm -f "$HOME/.local/share/icons/hicolor/"*/apps/ai.workspace.radioplayer.*
update-desktop-database "$HOME/.local/share/applications" 2>/dev/null || true
gtk-update-icon-cache -f -t "$HOME/.local/share/icons/hicolor" 2>/dev/null || true
```

---

## Features

- **Home** view driven by the server: recently played, most played, top artists, newly added, highest rated, favorites, and a random “discover” row
- Browse by **artist** (and albums within an artist); Home rows also open albums directly
- Playback controls: previous / play-pause / next, seek bar, volume
- Play queue with **shuffle** and **repeat** (off, all songs, or one song)
- **DJ mode** (start with `--dj-mode`; then the **DJ** button in the header, or **Ctrl+D**; without the flag neither is there): a separate window just for the queue, which can sit on another monitor while the main window keeps playing. Every artist, album and song row (and each queued song) shows a small cover, loaded and decoded in the background so scrolling stays smooth. Search the library or browse artists, starred songs and random picks, then double-click, drag, or right-click a song or album (**Play now**, **Play next**, **Add to queue**). Drag rows in **Up next** to reorder them; right-click a row (or press **Delete**) to remove it. The buttons under each list (**Open**, **Play next**, **Add to queue**; **Play now**, **Move to top**, **Remove**) do the same for the selected row, from the keyboard or a screen reader. **Shuffle up next** and **Clear up next** leave the current song alone. The header shows how many songs are left, their total time and the clock time the queue ends, and each row shows when it will start. Previous / play-pause / next and the song time sit over the queue, under **Now playing**; crossfade and **EQ** are in the bar at the top. Adding never starts playback: if nothing is queued, the first song you add waits as the current song until you press play. Closing the DJ window never stops playback
- **Gapless and crossfade**: songs follow each other with no gap by default. In the DJ window set **Crossfade** to 1–12 seconds to fade each song into the next (equal-power curves inside GStreamer, timed by a worker thread, so a busy UI can't delay or stretch a fade). Songs no longer than twice the fade still change over back to back with no gap. The setting is remembered
- **Favorites** and **1–5 star ratings** saved back to your Navidrome account
- Listening reports to the server (see [scrobbling](#how-listening-is-recorded-on-the-server-scrobbling) above) so play history stays accurate
- Album art cached on disk for about two weeks so covers load quickly next time
- Remembers your last queue and place in the song on quit; press play to resume
- **Lyrics**: while a song plays, lyrics are fetched in the background from [LRCLIB](https://lrclib.net/) (cached locally). The **Aa** button next to EQ pulses when lyrics are ready; open the side panel for karaoke-style highlighting. Honors LRCLIB fields (including `lyricsfile` / word-sync when present), LRC metadata and `[offset:]`, enhanced word tags, and estimated audio-output latency. Use the **Available sources** dropdown to switch LRCLIB matches, and the timing slider (**Slow down** ↔ **Speed up**) to shift highlight timing (saved per song/source and restored next time). Use **Delete lyrics** if the match is wrong — it clears the cache and fetches again (preferring another LRCLIB match). Karaoke state is fully reset on each track change. Fullscreen karaoke uses that same timing, including the slider nudge.
- **Equalizer** (10 bands) with genre presets; turn it off for normal/flat sound
- Optional **local network discovery** to find a Navidrome server without typing its address
- **Minimal player** mode: hide the browse panes and shrink to a compact, draggable player window (toggle in the player bar; preference is remembered). The mini window has only minimize and close buttons: it cannot be maximized, and karaoke fullscreen (and **F11**) is unavailable until you expand back to the full player. A window that was maximized before mini mode is maximized again when you expand
- **Beat stage** on Home while a song is playing: random on-beat visuals (fireworks, neon bars, color snow, starfield, and more) with shifting colors. Click to lock/unlock the current animation; **Ctrl+Shift+A** skips to the next one. Rendering uses OpenGL by default (additive glow plus perspective 3D on starfield/tunnel/orbits) and falls back to Cairo when OpenGL is unsupported or fails; `--no-opengl-home-fx` forces Cairo. The fullscreen button in the player bar (or **F11**; **Escape** leaves) fills the screen with that same stage — OpenGL unless it fell back or was turned off, otherwise Cairo — and overlays a scrolling lyric column: several rows stay visible, the current row stays bright inside the middle half of the screen, and the others fade as they move off. Fullscreen hides the click-to-lock hint, ignores clicks so a pinned animation stays pinned, and hides the pointer after a few seconds until you move it. It also skips the title, artist, and album text animations (Title Wave, Name Halo, Credit Fly, Echo Stack) so they do not cover the lyrics; a pinned text animation returns when you leave. Analysis runs on a leaky side-chain so **playback stays primary** if visuals fall behind
- **Background library sync**: Home rows and artists refresh periodically on a worker thread with its own network session (~45s after connect, then about every 3 minutes), so new server content appears without navigating away — and without interrupting playback

---

## Project layout

```text
src/                 Application source code
  audio/             GStreamer playback, two-deck gapless/crossfade transport, EQ, beat-level analysis
  ui/                GTK windows (including Home beat stage and the DJ window)
  queue/             Play queue / shuffle / repeat
  subsonic/          Navidrome / Subsonic API client
  lyrics/            Lyrics store, LRC parse, LRCLIB fetch, background service
  util/              Shared helpers (logging, scrobble rules, safe callbacks, main-loop watchdog)
tests/               Unit tests (radio-tests); tests/ui/ holds the GTK tests (radio-ui-tests)
scripts/             CLI tools (chaos-monkey.py randomly clicks the live app)
data/icons/          Application icon
data/*.desktop.in    Desktop menu entry template
CMakeLists.txt       Build instructions for CMake
LICENSE              MIT license text
```

---

## Privacy note

Your server username and password are stored in plain text under `~/.config/radio-player/` so the app can reconnect. Do not share that folder, and only use the app on accounts you trust.

---

## Troubleshooting

**App builds but won’t play audio**

```bash
gst-inspect-1.0 playbin >/dev/null && echo "playbin OK"
```

If that fails, install the GStreamer plugin packages listed in the dependency section for your distro.

**Connect fails**

- Confirm the URL includes `http://` or `https://` and the correct port (often **4533**)
- Confirm your Navidrome user is allowed to use API / Subsonic clients
- Try **Discover on LAN**, or test the same URL in another music client
- Check `~/.local/state/radio-player/radio-player.log` for recent warnings/errors

**Clean rebuild**

```bash
rm -rf build
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)"
```

---

## Contributing

Issues and pull requests are welcome. Please run the unit tests before opening a PR:

```bash
ctest --test-dir build --output-on-failure
```

---

## License

This project is released under the [MIT License](LICENSE).

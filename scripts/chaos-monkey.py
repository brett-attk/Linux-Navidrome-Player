#!/usr/bin/env python3
"""Click through Radio Player at random and stop when it breaks.

The app is a single instance. This script refuses to start when one is
already running, so it does not drive or close a player you are using.

It uses the saved Navidrome login. It does not type credentials, favorite,
rate, or move the equalizer sliders. Shuffle, repeat, the queue, and minimal
mode can change while a session runs; config.json and session.json are copied
back at the end unless you pass --keep-session.

Keyboard events from AT-SPI do not reach the window, so fullscreen karaoke is
left by closing the window. That ends the session.

DJ mode: the "DJ" header button opens the separate "DJ Mode" window, which is
left open some of the time while the main window is clicked. DJ actions:
search, the Artists/Starred/Random tabs, Back, selecting a library row and
pressing Open / Play next / Add to queue, selecting a queue row and pressing
Play now / Move to top / Remove, the DJ transport, crossfade (random 0-12 s),
EQ, Shuffle/Clear up next, and fast bursts of these while music plays.
AT-SPI cannot right-click or drag, so the context menus and drag-and-drop
are covered by the UI tests (tests/ui/test_dj_window.cpp) instead.

A run fails on a fatal signal, a GTK/Adwaita/GLib/Gdk error, a "Trying to
measure" warning, an unexpected exit, or a shutdown with no "shutting down"
line. Playback interruptions fail it too: a gap between tracks or a mid-track
underrun, a main loop that stopped responding, or one stalled for
STALL_FAIL_MS or more. Shorter stalls are listed at the end of the run.
Replay a failure with the printed seed.

Examples:
  python3 scripts/chaos-monkey.py
  python3 scripts/chaos-monkey.py --seed 61351128 --sessions 3 --actions 40
  python3 scripts/chaos-monkey.py --no-opengl --sessions 1 --actions 12
  python3 scripts/chaos-monkey.py --no-dj --sessions 1 --actions 12

The app is launched with --dj-mode so the DJ window gets exercised; --no-dj
launches it without, and fails if a DJ button shows up anyway.
"""

from __future__ import annotations

import argparse
import os
import random
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
APP_NAME = "ai.workspace.radioplayer"
FRAME_NAME = "Radio Player"
EQ_FRAME = "Equalizer"
CONNECT_FRAME = "Connect to Navidrome"
DJ_FRAME = "DJ Mode"
DJ_SEARCH_WORDS = ("a", "the", "love", "night", "e", "zz", "")
# A main-loop stall this long fails the run; shorter ones are reported.
STALL_FAIL_MS = 500

BAD_LOG_MARKERS = (
    "[crash]",
    "fatal signal=",
    "Trying to measure",
    "[ERROR] [Gtk]",
    "[ERROR] [Adwaita]",
    "[ERROR] [GLib",
    "[ERROR] [Gdk",
    # Playback interruptions.
    "[WARN] [transport] gap",
    "[WARN] [playback] underrun",
    "[ERROR] [perf] main loop not responding",
)
STALL_MARKER = "[WARN] [perf] main loop stalled ms="

BAD_ERR_MARKERS = (
    "ERROR: AddressSanitizer",
    "runtime error:",  # UBSan
    "CRITICAL",
    "Trying to measure",
    "fatal signal=",
)

TRANSPORT = {
    "shuffle": 0,
    "prev": 1,
    "play": 2,
    "next": 3,
    "repeat": 4,
}


def config_dir() -> Path:
    xdg = os.environ.get("XDG_CONFIG_HOME")
    base = Path(xdg) if xdg else Path.home() / ".config"
    return base / "radio-player"


def log_path() -> Path:
    xdg = os.environ.get("XDG_STATE_HOME")
    base = Path(xdg) if xdg else Path.home() / ".local" / "state"
    return base / "radio-player" / "radio-player.log"


def import_atspi():
    try:
        import gi

        gi.require_version("Atspi", "2.0")
        from gi.repository import Atspi
    except Exception as exc:  # noqa: BLE001 - tell the user what to install
        print(
            "AT-SPI is not available. Install python3-gi and gir1.2-atspi-2.0 "
            f"({exc}).",
            file=sys.stderr,
        )
        return None
    return Atspi


def read_new(path: Path, pos: int) -> tuple[int, str]:
    if not path.exists():
        return pos, ""
    with path.open("r", errors="replace") as handle:
        handle.seek(pos)
        text = handle.read()
        return handle.tell(), text


DJ_POOL = (
    "dj-search",
    "dj-search",
    "dj-add",
    "dj-add",
    "dj-add",
    "dj-queue-row",
    "dj-queue-row",
    "dj:Artists",
    "dj:Starred",
    "dj:Random",
    "dj:Back",
    "dj:Previous",
    "dj:Play/Pause",
    "dj:Next",
    "dj:EQ",
    "dj:Shuffle up next",
    "dj:Clear up next",
    "dj-crossfade",
    "dj-burst",
    "dj-close",
    "dj-open",  # already open: brings it forward
)
DJ_BURST = ("dj-add", "dj-queue-row", "dj:Shuffle up next", "dj:Next", "dj-crossfade", "dj-search", "dj-add", "dj-queue-row")


def bad_lines(text: str, markers: tuple[str, ...]) -> list[str]:
    return [line for line in text.splitlines() if any(m in line for m in markers)]


def stall_ms(line: str) -> int:
    try:
        return int(line.split(STALL_MARKER, 1)[1].split()[0])
    except (IndexError, ValueError):
        return 0


class Session:
    def __init__(self, atspi, generation: int, binary: Path, opengl: bool, out_dir: Path,
                 dj: bool = True):
        self.atspi = atspi
        self.dj = dj
        self.generation = generation
        self.out_dir = out_dir
        self.stdout_path = out_dir / f"session-{generation}.out"
        self.stderr_path = out_dir / f"session-{generation}.err"
        cmd = [str(binary)]
        if not opengl:
            cmd.append("--no-opengl-home-fx")
        if dj:
            cmd.append("--dj-mode")
        self.stdout_handle = self.stdout_path.open("w")
        self.stderr_handle = self.stderr_path.open("w")
        self.proc = subprocess.Popen(
            cmd,
            cwd=ROOT,
            stdout=self.stdout_handle,
            stderr=self.stderr_handle,
        )
        log = log_path()
        self.pos = log.stat().st_size if log.exists() else 0
        self.err_pos = 0
        self.closed_on_purpose = False
        self.actions: list[str] = []
        self.stalls: list[str] = []

    def close_handles(self) -> None:
        self.stdout_handle.close()
        self.stderr_handle.close()

    def alive(self) -> bool:
        return self.proc.poll() is None

    def app(self):
        desktop = self.atspi.get_desktop(0)
        for index in range(desktop.get_child_count()):
            acc = desktop.get_child_at_index(index)
            if (acc.get_name() or "") == APP_NAME:
                return acc
        return None

    def wait_ready(self) -> bool:
        deadline = time.time() + 20
        while time.time() < deadline:
            if not self.alive():
                return False
            root = self.app()
            if root is not None and self.find(root, "Home") is not None:
                time.sleep(0.4)
                return True
            time.sleep(0.25)
        return self.app() is not None

    def find_all(self, acc, name, out=None, depth=0):
        if out is None:
            out = []
        if acc is None or depth > 24:
            return out
        if (acc.get_name() or "") == name:
            out.append(acc)
        try:
            count = acc.get_child_count()
        except Exception:  # noqa: BLE001 - a dying tree raises here
            return out
        for index in range(count):
            try:
                child = acc.get_child_at_index(index)
            except Exception:  # noqa: BLE001
                continue
            self.find_all(child, name, out, depth + 1)
        return out

    def find(self, acc, name):
        hits = self.find_all(acc, name)
        return hits[0] if hits else None

    def frame_of(self, acc) -> str:
        while acc is not None:
            try:
                if (acc.get_role_name() or "") == "frame":
                    return acc.get_name() or ""
                acc = acc.get_parent()
            except Exception:  # noqa: BLE001
                return ""
        return ""

    def main_frame(self, root):
        if root is None:
            return None
        try:
            count = root.get_child_count()
        except Exception:  # noqa: BLE001
            return None
        for index in range(count):
            child = root.get_child_at_index(index)
            role = child.get_role_name() or ""
            name = child.get_name() or ""
            if role == "frame" and name == FRAME_NAME:
                return child
        return None

    def click(self, acc) -> bool:
        if acc is None:
            return False
        try:
            iface = acc.get_action_iface()
        except Exception:  # noqa: BLE001
            return False
        if iface is None or iface.get_n_actions() < 1:
            return False
        return bool(iface.do_action(0))

    def transport(self, root, index):
        favorite = self.find(root, "Favorite / unfavorite on server")
        row = favorite.get_parent() if favorite is not None else None
        if row is None:
            return None
        try:
            if row.get_child_count() <= index:
                return None
            return row.get_child_at_index(index)
        except Exception:  # noqa: BLE001
            return None

    def rows(self, acc, out=None, depth=0):
        if out is None:
            out = []
        if acc is None or depth > 22 or len(out) > 40:
            return out
        try:
            role = acc.get_role_name() or ""
            name = acc.get_name() or ""
            iface = acc.get_action_iface()
            count = acc.get_child_count()
        except Exception:  # noqa: BLE001
            return out
        if (
            role in ("list item", "table cell")
            and name
            and iface is not None
            and iface.get_n_actions() > 0
        ):
            out.append(acc)
        for index in range(count):
            try:
                child = acc.get_child_at_index(index)
            except Exception:  # noqa: BLE001
                continue
            self.rows(child, out, depth + 1)
        return out

    def karaoke_open(self, root) -> bool:
        # Fullscreen hides the player bar and the Home/Artists switcher.
        # The play button and Home both leave the tree. Minimal mode hides
        # Home but keeps the player bar, so both checks are required.
        return self.transport(root, TRANSPORT["play"]) is None and self.find(root, "Home") is None

    def connect_open(self, root) -> bool:
        return self.find(root, CONNECT_FRAME) is not None

    def eq_open(self, root) -> bool:
        return self.find(root, EQ_FRAME) is not None

    def close_eq(self) -> bool:
        root = self.app()
        for acc in self.find_all(root, "Close"):
            try:
                role = acc.get_role_name() or ""
            except Exception:  # noqa: BLE001
                continue
            if self.frame_of(acc) == EQ_FRAME and role == "button":
                return self.click(acc)
        return False

    def cancel_connect(self) -> bool:
        root = self.app()
        for acc in self.find_all(root, "Cancel"):
            if self.frame_of(acc) == CONNECT_FRAME:
                return self.click(acc)
        return self.click(self.find(root, "Cancel"))

    def toggle_maximize(self) -> bool:
        frame = self.main_frame(self.app())
        if frame is None:
            return False
        iface = frame.get_action_iface()
        if iface is None or iface.get_n_actions() < 3:
            return False
        return bool(iface.do_action(2))

    def close_main(self) -> bool:
        frame = self.main_frame(self.app())
        if frame is None:
            return False
        iface = frame.get_action_iface()
        if iface is None or iface.get_n_actions() < 1:
            return False
        self.closed_on_purpose = True
        return bool(iface.do_action(0))

    def click_named(self, name: str) -> bool:
        # Main-window buttons: the DJ window has its own "Artists", "EQ"...
        scope = self.main_frame(self.app()) or self.app()
        return self.click(self.find(scope, name))

    # ---- DJ mode ---------------------------------------------------------

    def dj_frame(self):
        root = self.app()
        if root is None:
            return None
        try:
            count = root.get_child_count()
        except Exception:  # noqa: BLE001
            return None
        for index in range(count):
            try:
                child = root.get_child_at_index(index)
                if (child.get_role_name() or "") == "frame" and (child.get_name() or "") == DJ_FRAME:
                    return child
            except Exception:  # noqa: BLE001
                continue
        return None

    def dj_open(self) -> bool:
        return self.dj_frame() is not None

    def dj_find(self, name: str):
        return self.find(self.dj_frame(), name)

    def dj_click(self, name: str) -> bool:
        return self.click(self.dj_find(name))

    def dj_close(self) -> bool:
        frame = self.dj_frame()
        if frame is None:
            return False
        iface = frame.get_action_iface()
        if iface is None or iface.get_n_actions() < 1:
            return False
        return bool(iface.do_action(0))

    def dj_search(self) -> bool:
        entry = self.dj_find("Search library")
        if entry is None:
            return False
        iface = entry.get_editable_text_iface()
        if iface is None:
            return False
        return bool(iface.set_text_contents(random.choice(DJ_SEARCH_WORDS)))

    def dj_crossfade(self) -> bool:
        spin = self.dj_find("Crossfade seconds")
        if spin is None:
            return False
        iface = spin.get_value_iface()
        if iface is None:
            return False
        return bool(iface.set_current_value(float(random.randint(0, 12))))

    def dj_list(self, name: str):
        for acc in self.find_all(self.dj_frame(), name):
            try:
                if (acc.get_role_name() or "") == "list":
                    return acc
            except Exception:  # noqa: BLE001
                continue
        return None

    def dj_select(self, list_name: str) -> bool:
        lst = self.dj_list(list_name)
        if lst is None:
            return False
        count = lst.get_child_count()
        if count < 1:
            return False
        sel = lst.get_selection_iface()
        if sel is None:
            return False
        return bool(sel.select_child(random.randrange(count)))

    def dj_row_action(self, list_name: str, buttons: tuple[str, ...]) -> bool:
        # AT-SPI can't right-click: select a row, then press one of the
        # buttons that act on the selection (same handlers as the menu).
        if not self.dj_select(list_name):
            return True  # empty or still loading
        time.sleep(0.05)
        return self.dj_click(random.choice(buttons))

    def click_transport(self, label: str) -> bool:
        return self.click(self.transport(self.app(), TRANSPORT[label]))

    def failure_text(self) -> tuple[list[str], str]:
        self.pos, log_text = read_new(log_path(), self.pos)
        self.err_pos, err_text = read_new(self.stderr_path, self.err_pos)
        hits = bad_lines(log_text, BAD_LOG_MARKERS)
        for line in bad_lines(log_text, (STALL_MARKER,)):
            if stall_ms(line) >= STALL_FAIL_MS:
                hits.append(line)
            else:
                self.stalls.append(line)
        hits.extend(f"stderr: {line}" for line in bad_lines(err_text, BAD_ERR_MARKERS))
        return hits, log_text

    def step(self, label: str, fn, delay: float | None = None) -> bool:
        ok = False
        try:
            ok = bool(fn())
        except Exception as exc:  # noqa: BLE001 - keep going unless the app died
            print(f"  EXC {label}: {exc}")
        self.actions.append(label)
        print(f"  {label} -> {ok} alive={self.alive()}")
        time.sleep(delay if delay is not None else random.uniform(0.2, 0.6))
        hits, _log_text = self.failure_text()
        died = not self.alive() and not self.closed_on_purpose
        if hits or died:
            print("FAIL")
            for line in hits:
                print(line)
            if died:
                print(f"exit={self.proc.returncode}")
            return False
        return True

    def act(self, label: str, delay: float | None = None) -> bool:
        root = self.app()
        if root is None or not self.alive():
            print("FAIL accessibility tree disappeared")
            return False
        if label == "eq-close":
            return self.step(label, self.close_eq, delay)
        if label == "dj-open":
            return self.step(label, lambda: self.click_named("DJ"), delay)
        if label == "dj-close":
            return self.step(label, self.dj_close, delay)
        if label == "dj-search":
            return self.step(label, self.dj_search, delay)
        if label == "dj-crossfade":
            return self.step(label, self.dj_crossfade, delay)
        if label == "dj-add":
            return self.step(label, lambda: self.dj_row_action("Library", ("Add to queue", "Play next", "Open")), delay)
        if label == "dj-queue-row":
            return self.step(label, lambda: self.dj_row_action("Up next", ("Remove", "Move to top", "Play now")), delay)
        if label.startswith("dj:"):
            return self.step(label, lambda name=label[3:]: self.dj_click(name), delay)
        if label == "dj-burst":
            # Fast mixed DJ edits while music plays.
            for burst in random.sample(DJ_BURST, k=len(DJ_BURST)):
                if not self.act(burst, 0.08):
                    return False
            return True
        if label == "server-cancel":
            return self.step(label, self.cancel_connect, delay)
        if label == "maximize":
            return self.step(label, self.toggle_maximize, delay)
        if label == "row":
            found = self.rows(self.app())
            if not found:
                return self.step("row-none", lambda: True, delay)
            row = random.choice(found)
            name = (row.get_name() or "row")[:48]
            return self.step(f"row:{name}", lambda target=row: self.click(target), delay)
        if label == "burst-transport":
            for burst in ("next", "play", "prev", "next", "play"):
                if not self.step(burst, lambda name=burst: self.click_transport(name), 0.08):
                    return False
            return True
        if label == "chrome":
            # Whichever minimal-mode button is currently labeled.
            if self.find(root, "Expand to full player") is not None:
                return self.step("Expand to full player", lambda: self.click_named("Expand to full player"), delay)
            return self.step("Minimal player view", lambda: self.click_named("Minimal player view"), delay)
        if label in TRANSPORT:
            return self.step(label, lambda name=label: self.click_transport(name), delay)
        return self.step(label, lambda name=label: self.click_named(name), delay)

    def random_action(self, root) -> bool:
        if self.connect_open(root):
            return self.act("server-cancel")
        if self.dj_open() and not self.karaoke_open(root) and random.random() < 0.6:
            if self.eq_open(root) and random.random() < 0.45:
                return self.act("eq-close")
            return self.act(random.choice(DJ_POOL))
        if self.karaoke_open(root):
            options = ["maximize"]
            if self.eq_open(root):
                options.append("eq-close")
            if self.rows(root):
                options.append("row")
            return self.act(random.choice(options), 0.35)
        # Leave the equalizer up some of the time. Opening karaoke on top of
        # it is the resize that used to abort in the GL driver.
        if self.eq_open(root) and random.random() < 0.45:
            return self.act("eq-close")
        pool = [
            "play",
            "prev",
            "next",
            "next",
            "shuffle",
            "repeat",
            "EQ",
            "Aa",
            "Karaoke fullscreen",
            "chrome",
            "Home",
            "Artists",
            "Server",
            "maximize",
            "row",
            "burst-transport",
            "dj-open",
            "dj-open",
            "dj-open",
        ]
        if not self.dj:
            pool = [label for label in pool if not label.startswith("dj-")]
        return self.act(random.choice(pool))

    def finish(self) -> bool:
        if not self.alive():
            return self.closed_on_purpose
        root = self.app()
        if root is None:
            print("FAIL accessibility tree disappeared before close")
            return False
        if self.connect_open(root):
            if not self.act("server-cancel"):
                return False
            root = self.app()
        if root is not None and self.eq_open(root) and random.random() < 0.5:
            if not self.act("eq-close", 0.3):
                return False
            root = self.app()
        # Close DJ first half the time; otherwise the main window takes it down.
        if self.dj_open() and random.random() < 0.5:
            if not self.act("dj-close", 0.3):
                return False
            root = self.app()
        if root is not None and not self.karaoke_open(root):
            if not self.act("Karaoke fullscreen", 0.9):
                return False
        if self.alive():
            if not self.act("maximize", 0.4):
                return False
        if self.alive():
            if not self.step("close-window", self.close_main, 0.3):
                return False
        time.sleep(0.8)
        if self.alive():
            print("FAIL still running after close")
            return False
        hits, _log_text = self.failure_text()
        if hits:
            print("FAIL late log")
            for line in hits:
                print(line)
            return False
        with log_path().open("r", errors="replace") as handle:
            handle.seek(max(0, log_path().stat().st_size - 6000))
            tail = handle.read()
        if "shutting down" not in tail and "exit signal=" not in tail:
            print("FAIL no shutdown line")
            print(tail[-800:])
            return False
        print(f"session {self.generation} ok actions={len(self.actions)}")
        if self.stalls:
            print(f"  main-loop stalls under {STALL_FAIL_MS} ms: {len(self.stalls)}")
            for line in self.stalls[-5:]:
                print(f"    {line}")
        return True

    def run(self, actions: int) -> bool:
        print(f"session {self.generation} pid={self.proc.pid}")
        if not self.wait_ready():
            print("FAIL app did not appear")
            print(f"  stdout={self.stdout_path}")
            print(f"  stderr={self.stderr_path}")
            return False
        root = self.app()
        if self.connect_open(root):
            print("FAIL connect dialog is up; not typing credentials")
            self.act("server-cancel")
            self.close_main()
            return False
        # One scripted pass so playback and a dialog resize always happen,
        # then the random clicks.
        if not self.dj:
            scope = self.main_frame(root) or root
            if self.find(scope, "DJ") is not None:
                print("FAIL DJ button shown without --dj-mode")
                self.close_main()
                return False
        start = ("EQ", "Aa", "Artists", "chrome") + (("dj-open", "dj-open") if self.dj else ())
        for label in ("play", random.choice(start)):
            if not self.act(label):
                return False
        for _ in range(actions):
            if not self.alive():
                break
            root = self.app()
            if root is None:
                print("FAIL accessibility tree disappeared")
                return False
            if not self.random_action(root):
                return False
        return self.finish()


def snapshot_session(dest: Path) -> list[Path]:
    saved = []
    folder = config_dir()
    dest.mkdir(parents=True, exist_ok=True)
    for name in ("config.json", "session.json"):
        source = folder / name
        if source.exists():
            target = dest / name
            shutil.copy2(source, target)
            saved.append(source)
    return saved


def restore_session(dest: Path) -> None:
    folder = config_dir()
    folder.mkdir(parents=True, exist_ok=True)
    for name in ("config.json", "session.json"):
        source = dest / name
        if source.exists():
            shutil.copy2(source, folder / name)


def already_running(atspi) -> bool:
    desktop = atspi.get_desktop(0)
    for index in range(desktop.get_child_count()):
        acc = desktop.get_child_at_index(index)
        if (acc.get_name() or "") == APP_NAME:
            return True
    probe = subprocess.run(["pgrep", "-x", "radio-player"], capture_output=True)
    return probe.returncode == 0


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Randomly click Radio Player and fail if it crashes or logs a GTK error.",
    )
    parser.add_argument("--seed", type=int, default=None, help="Replay a previous run.")
    parser.add_argument("--sessions", type=int, default=3, help="How many app launches (default 3).")
    parser.add_argument(
        "--actions",
        type=int,
        default=24,
        help="Random clicks per session, after a short scripted start (default 24).",
    )
    parser.add_argument(
        "--binary",
        type=Path,
        default=ROOT / "build" / "radio-player",
        help="radio-player binary to launch.",
    )
    parser.add_argument(
        "--no-opengl",
        action="store_true",
        help="Launch with --no-opengl-home-fx (Cairo visuals).",
    )
    parser.add_argument(
        "--no-dj",
        action="store_true",
        help="Launch without --dj-mode (no DJ window; checks the DJ button is absent).",
    )
    parser.add_argument(
        "--keep-session",
        action="store_true",
        help="Leave shuffle, repeat, queue, and minimal mode where the clicks put them.",
    )
    args = parser.parse_args()
    if args.sessions < 1 or args.actions < 0:
        parser.error("--sessions must be >= 1 and --actions must be >= 0")
    return args


def main() -> int:
    args = parse_args()
    if not os.environ.get("DISPLAY") and not os.environ.get("WAYLAND_DISPLAY"):
        print("No DISPLAY or WAYLAND_DISPLAY. This script needs a graphical session.", file=sys.stderr)
        return 2
    binary = args.binary if args.binary.is_absolute() else ROOT / args.binary
    if not binary.is_file():
        print(f"Binary not found: {binary}", file=sys.stderr)
        print("Build it with: cmake --build build -j\"$(nproc)\"", file=sys.stderr)
        return 2
    atspi = import_atspi()
    if atspi is None:
        return 2
    if already_running(atspi):
        print(
            "Radio Player is already running. Quit it first so this script "
            "does not click through or close that window.",
            file=sys.stderr,
        )
        return 2

    seed = args.seed if args.seed is not None else random.randrange(1 << 30)
    random.seed(seed)
    print(f"seed={seed} sessions={args.sessions} actions={args.actions} opengl={not args.no_opengl} dj={not args.no_dj}")

    work = Path(tempfile.mkdtemp(prefix="radio-player-chaos-"))
    print(f"logs={work}")
    saved = snapshot_session(work / "session-backup")
    ok = True
    try:
        for generation in range(1, args.sessions + 1):
            session = Session(atspi, generation, binary, not args.no_opengl, work,
                              dj=not args.no_dj)
            try:
                if not session.run(args.actions):
                    ok = False
                    break
            finally:
                if session.alive():
                    session.proc.terminate()
                    try:
                        session.proc.wait(timeout=3)
                    except subprocess.TimeoutExpired:
                        session.proc.kill()
                session.close_handles()
            time.sleep(0.6)
    finally:
        if args.keep_session:
            print("session files left as the clicks changed them")
        elif saved:
            restore_session(work / "session-backup")
            print("restored config.json and session.json")
    print("PASS" if ok else "FAIL")
    print(f"seed={seed}")
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())

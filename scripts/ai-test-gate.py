#!/usr/bin/env python3
"""Build and run the unit tests when an AI coding turn changed the code.

Wired as a Claude Code Stop hook in .claude/settings.json. Each time Claude
finishes a turn:

  * If nothing under src/, tests/ or the CMake files changed since the last
    passing run, it exits at once (no rebuild).
  * Otherwise it builds build-check/ (Debug) and runs ctest.
  * Once the tests pass it also builds the app the user runs,
    build/radio-player (Release), so it is never stale after a change.
  * On failure it blocks the stop and hands the failing output back, so the
    change gets fixed before the turn ends. After MAX_BLOCKS failed attempts
    in a row it stops blocking and warns the user instead of looping.

Run it by hand to check the tree the same way:  python3 scripts/ai-test-gate.py
"""

from __future__ import annotations

import hashlib
import json
import os
import subprocess
import sys
from pathlib import Path

ROOT = Path(os.environ.get("CLAUDE_PROJECT_DIR") or Path(__file__).resolve().parent.parent)
BUILD = ROOT / "build-check"
STAMP = BUILD / ".ai-test-gate-pass"
BLOCKS = BUILD / ".ai-test-gate-blocks"
WATCHED = ["src", "tests", "CMakeLists.txt"]
APP_BUILD = ROOT / "build"
APP_STAMP = APP_BUILD / ".ai-app-build"
MAX_BLOCKS = 3
TAIL_CHARS = 6000


def fingerprint() -> str:
    """Hash of every tracked or new (not ignored) file we build from."""
    listed = subprocess.run(
        ["git", "ls-files", "-co", "--exclude-standard", "--", *WATCHED],
        cwd=ROOT, capture_output=True, text=True, check=True,
    ).stdout.split()
    digest = hashlib.sha256()
    for name in sorted(set(listed)):
        path = ROOT / name
        digest.update(name.encode())
        if path.is_file():
            digest.update(path.read_bytes())
    return digest.hexdigest()


def run(cmd: list[str]) -> tuple[bool, str]:
    proc = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True)
    return proc.returncode == 0, proc.stdout + proc.stderr


def check() -> tuple[bool, str]:
    jobs = str(os.cpu_count() or 2)
    steps = [
        ["cmake", "-S", ".", "-B", str(BUILD), "-DCMAKE_BUILD_TYPE=Debug"],
        ["cmake", "--build", str(BUILD), "-j", jobs],
        ["ctest", "--test-dir", str(BUILD), "--output-on-failure", "-j", jobs],
    ]
    for cmd in steps:
        ok, output = run(cmd)
        if not ok:
            return False, f"$ {' '.join(cmd)}\n{output}"
    return True, ""


def build_app() -> tuple[bool, str]:
    """Build build/radio-player; keep the user's cache if build/ exists."""
    jobs = str(os.cpu_count() or 2)
    steps = []
    if not (APP_BUILD / "CMakeCache.txt").exists():
        steps.append(["cmake", "-S", ".", "-B", str(APP_BUILD),
                      "-DCMAKE_BUILD_TYPE=Release"])
    steps.append(["cmake", "--build", str(APP_BUILD), "--target", "radio-player",
                  "-j", jobs])
    for cmd in steps:
        ok, output = run(cmd)
        if not ok:
            return False, f"$ {' '.join(cmd)}\n{output}"
    return True, ""


def stamped(path: Path, value: str) -> bool:
    return path.exists() and path.read_text().strip() == value


def read_int(path: Path) -> int:
    try:
        return int(path.read_text().strip() or 0)
    except (OSError, ValueError):
        return 0


def main() -> int:
    hook_mode = not sys.stdin.isatty()
    if hook_mode:
        try:
            json.load(sys.stdin)  # Stop hook payload; nothing in it is needed
        except json.JSONDecodeError:
            pass

    current = fingerprint()
    tests_ok = stamped(STAMP, current)
    if tests_ok and stamped(APP_STAMP, current):
        if read_int(BLOCKS):
            BLOCKS.write_text("0")  # back to a known-good tree
        return 0

    ok, output = (True, "") if tests_ok else check()
    BUILD.mkdir(exist_ok=True)
    if ok:
        STAMP.write_text(current)
        ok, output = build_app()
    if ok:
        APP_STAMP.write_text(current)
        BLOCKS.write_text("0")
        if not hook_mode:
            print("unit tests passed; build/radio-player is up to date")
        return 0

    tail = output[-TAIL_CHARS:]
    if not hook_mode:
        print(tail)
        return 1

    blocks = read_int(BLOCKS) + 1
    BLOCKS.write_text(str(blocks))
    if blocks > MAX_BLOCKS:
        BLOCKS.write_text("0")
        print(json.dumps({
            "systemMessage": (
                f"Unit tests still fail after {MAX_BLOCKS} attempts; stopping. "
                "Run: python3 scripts/ai-test-gate.py"
            ),
        }))
        return 0
    print(json.dumps({
        "decision": "block",
        "reason": (
            "The build, unit tests or app build (build/) fail after your changes "
            f"(attempt {blocks}/{MAX_BLOCKS}). Fix the cause, do not weaken "
            "or skip tests. Output:\n" + tail
        ),
    }))
    return 0


if __name__ == "__main__":
    sys.exit(main())

#!/usr/bin/env python3
"""Run all tests (ctest) in a coverage build and print line coverage per file.

Needs a tree configured with -DRADIO_COVERAGE=ON. Uses only gcov (ships with
GCC); no gcovr/lcov required.

  cmake -S . -B build-cov -DCMAKE_BUILD_TYPE=Debug -DRADIO_COVERAGE=ON
  cmake --build build-cov -j"$(nproc)"
  python3 scripts/coverage.py build-cov            # table
  python3 scripts/coverage.py build-cov --min 80   # also fail under 80% (core)
  python3 scripts/coverage.py build-cov --min-ui 60  # ...or under 60% (UI)
  python3 scripts/coverage.py build-cov --uncovered src/queue/play_queue.cpp

Only files under src/ count. UI files (src/ui/, src/main.cpp) are listed
separately; radio-ui-tests covers them inside a private Xvfb server.
"""

from __future__ import annotations

import argparse
import gzip
import json
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
UI_PREFIXES = ("src/ui/", "src/main.cpp", "src/app_icon.hpp")


def run_tests(build: Path) -> None:
    """Run every registered test (unit + UI) via ctest, from zeroed counters."""
    for gcda in build.rglob("*.gcda"):
        gcda.unlink()
    result = subprocess.run(
        ["ctest", "--test-dir", str(build), "--output-on-failure"],
        capture_output=True, text=True,
    )
    summary = [l for l in result.stdout.splitlines() if "tests passed" in l or "Skipped" in l]
    sys.stdout.write("\n".join(summary) + "\n" if summary else "")
    if result.returncode != 0:
        sys.stdout.write(result.stdout)
        sys.stderr.write(result.stderr)
        sys.exit("tests failed; coverage not computed")


def collect(build: Path) -> dict[str, dict[int, int]]:
    """Map repo-relative source path -> {line: hit count} (max over objects)."""
    lines: dict[str, dict[int, int]] = {}
    # Every compiled object has a .gcno; objects no test executed have no
    # .gcda, and gcov then reports their lines as never run. Feeding the
    # .gcno files keeps untested files in the report at 0% instead of hidden.
    gcnos = sorted(build.rglob("*.gcno"))
    if not gcnos:
        sys.exit(f"no .gcno files under {build}; is it a RADIO_COVERAGE=ON build?")
    with tempfile.TemporaryDirectory() as out:
        subprocess.run(
            ["gcov", "--json-format", "--preserve-paths", *map(str, gcnos)],
            cwd=out, capture_output=True, check=False,
        )
        for report in Path(out).glob("*.gcov.json.gz"):
            data = json.loads(gzip.decompress(report.read_bytes()))
            for entry in data.get("files", []):
                path = Path(entry["file"])
                if not path.is_absolute():
                    path = (Path(data.get("current_working_directory", ROOT)) / path)
                try:
                    rel = path.resolve().relative_to(ROOT).as_posix()
                except ValueError:
                    continue
                if not rel.startswith("src/"):
                    continue
                hits = lines.setdefault(rel, {})
                for line in entry.get("lines", []):
                    number = line["line_number"]
                    hits[number] = max(hits.get(number, 0), line["count"])
    return lines


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("build", type=Path, help="RADIO_COVERAGE=ON build directory")
    parser.add_argument("--min", type=float, default=None,
                        help="Exit 1 if core (non-UI) line coverage is below this percent.")
    parser.add_argument("--min-ui", type=float, default=None,
                        help="Exit 1 if UI line coverage is below this percent.")
    parser.add_argument("--uncovered", metavar="FILE",
                        help="List uncovered line numbers for one source file.")
    args = parser.parse_args()
    build = args.build.resolve()

    run_tests(build)
    lines = collect(build)

    if args.uncovered:
        hits = lines.get(args.uncovered, {})
        missed = sorted(n for n, c in hits.items() if c == 0)
        print(f"{args.uncovered}: {len(missed)} uncovered lines")
        print(" ".join(map(str, missed)))
        return 0

    rows = []
    for path, hits in sorted(lines.items()):
        total = len(hits)
        covered = sum(1 for c in hits.values() if c > 0)
        rows.append((path, covered, total))

    def table(title: str, subset: list[tuple[str, int, int]]) -> float:
        covered = sum(r[1] for r in subset)
        total = sum(r[2] for r in subset)
        pct = 100.0 * covered / total if total else 100.0
        print(f"\n{title}")
        for path, c, t in subset:
            print(f"  {100.0 * c / t if t else 100.0:6.1f}%  {c:5d}/{t:<5d}  {path}")
        print(f"  {pct:6.1f}%  {covered:5d}/{total:<5d}  TOTAL")
        return pct

    core = [r for r in rows if not r[0].startswith(UI_PREFIXES)]
    ui = [r for r in rows if r[0].startswith(UI_PREFIXES)]
    core_pct = table("Core (radio-tests)", core)
    ui_pct = table("UI (radio-ui-tests, under Xvfb)", ui) if ui else 100.0
    all_covered = sum(r[1] for r in rows)
    all_total = sum(r[2] for r in rows)
    print(f"\nAll code: {100.0 * all_covered / all_total if all_total else 100.0:.1f}%"
          f"  ({all_covered}/{all_total} lines)")

    status = 0
    if args.min is not None and core_pct < args.min:
        print(f"core coverage {core_pct:.1f}% is below --min {args.min:.1f}%")
        status = 1
    if args.min_ui is not None and ui_pct < args.min_ui:
        print(f"UI coverage {ui_pct:.1f}% is below --min-ui {args.min_ui:.1f}%")
        status = 1
    return status


if __name__ == "__main__":
    sys.exit(main())

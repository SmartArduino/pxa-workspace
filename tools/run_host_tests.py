#!/usr/bin/env python3
"""Run every host test that needs no board, simulator build or firmware build.

Tests are discovered by name, so a new test_*.py, test_*.sh or *_test.py joins
the run without being registered here. Only tests that take an input from their
caller are listed below. A missing optional dependency skips its tests with the
reason; --strict turns that into a failure.

  tools/run_host_tests.py                 run everything available
  tools/run_host_tests.py pxadb tools/    run paths containing either text
  tools/run_host_tests.py --list          show what would run or be skipped
"""
from __future__ import annotations

import argparse
import concurrent.futures
import dataclasses
import importlib.util
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
TEST_NAME = re.compile(r"(^|/)(test[-_][^/]*\.(py|sh)|[^/]*_test\.py)$")

COVERED = "runs from the component's test_host.sh"
SIMULATOR = "needs a simulator build"
CALLER_INPUT = {
    "firmware/boards/esp-mosaico/tests/power_action_test.py": COVERED,
    "firmware/boards/esp-mosaico/tests/test_lvgl.sh": SIMULATOR,
    "firmware/boards/pai-touch/tests/test_performance_build.py": "needs a firmware build",
    "firmware/components/pxa_board_common/tests/test_boot_screen.sh": SIMULATOR,
    "host/esp-idf/components/pxa/tests/test_freetype_raster.py": "needs --output",
    "host/esp-idf/components/pxa/tests/test_installations.py": COVERED,
    "host/esp-idf/components/pxa/tests/test_launch_manifest.py": COVERED,
    "host/esp-idf/components/pxa/tests/test_legacy_migration.py": COVERED,
    "host/esp-idf/components/pxa/tests/test_legacy_update.py": COVERED,
    "host/esp-idf/components/pxa/tests/test_publisher_binding.py": "needs a publishing server checkout",
    "host/esp-idf/components/pxa_system_clock/tests/test_ui.py": SIMULATOR,
    "tools/system-comparison/test_wamr_memory_alias.py": "needs WAMR tools",
    "tools/test-ai-tutorials.py": "needs a website checkout",
    "tools/test-app-matrix.py": "needs built Apps and a simulator",
    "tools/test-game-system-gestures.sh": SIMULATOR,
    "tools/test-lvgl-input-lock.sh": SIMULATOR,
    "tools/test-pxa-resources.sh": "needs App sources and a simulator",
    "tools/test-website-tutorials.py": "needs a website checkout",
}
MODULES = {
    "tools/fonts/test_common_font.py": "fontTools",
    "tools/fonts/test_study_font.py": "fontTools",
    "tools/pxadb-gui/test_pxadb_gui.py": "PySide6",
    "tools/test_idf_component_registry.py": "idf_component_tools",
}
MANAGED = ROOT / "firmware/managed_components"
# These compile sources whose headers come from the component registry.
MANAGED_INDIRECT = {
    "host/esp-idf/components/pxadb/tests/test_dual_session.py",
    "host/esp-idf/components/pxadb/tests/test_stdio_framing.py",
}


@dataclasses.dataclass(frozen=True)
class Result:
    path: str
    status: str  # "ok", "FAIL" or "skip"
    seconds: float = 0.0
    output: str = ""


def discover(root: Path = ROOT) -> list[str]:
    listed = subprocess.run(
        ["git", "-C", str(root), "ls-files", "--cached", "--others", "--exclude-standard"],
        check=True, capture_output=True, text=True, encoding="utf-8").stdout.splitlines()
    return sorted({path for path in listed
                   if TEST_NAME.search(path) and "/vendor/" not in path and (root / path).is_file()})


def supports_cpp26() -> bool:
    compiler = os.environ.get("CXX", "c++")
    if shutil.which(compiler) is None:
        return False
    return subprocess.run([compiler, "-std=c++2c", "-fsyntax-only", "-x", "c++", os.devnull],
                          capture_output=True).returncode == 0


def missing_input(path: str) -> str:
    """Tests that can never run from here; not a problem with this machine."""
    return CALLER_INPUT.get(path, "")


def missing_dependency(path: str) -> str:
    """Tests that would run after installing something."""
    module = MODULES.get(path)
    if module and importlib.util.find_spec(module) is None:
        return f"needs the Python module {module}"
    if not MANAGED.is_dir():
        text = (ROOT / path).read_text(encoding="utf-8")
        if path in MANAGED_INDIRECT or "managed_components" in text:
            return "needs firmware/managed_components; run tools/fetch_test_components.py"
    if path.endswith("test_native_raster_demo.sh") and not supports_cpp26():
        return "needs a C++26 compiler; set CXX"
    return ""


def run_test(path: str, timeout: float) -> Result:
    command = [sys.executable if path.endswith(".py") else "bash", str(ROOT / path)]
    started = time.monotonic()
    # Output goes to a file: a killed shell can leave children holding a pipe.
    with tempfile.TemporaryFile() as output:
        try:
            code = subprocess.run(command, cwd=ROOT, stdin=subprocess.DEVNULL, stdout=output,
                                  stderr=subprocess.STDOUT, timeout=timeout).returncode
            note = "" if code == 0 else f"exit status {code}\n"
        except subprocess.TimeoutExpired:
            code, note = 1, f"no result after {timeout:g} s\n"
        output.seek(0)
        text = output.read().decode("utf-8", "replace")
    return Result(path, "FAIL" if code else "ok", time.monotonic() - started, text + note)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("filters", nargs="*", help="run only paths containing one of these texts")
    parser.add_argument("-j", "--jobs", type=int, default=max(1, (os.cpu_count() or 2) // 2),
                        help="tests to run at the same time (default: half the processors)")
    parser.add_argument("--timeout", type=float, default=900, help="seconds allowed for one test")
    parser.add_argument("--strict", action="store_true", help="fail when a dependency is missing")
    parser.add_argument("--list", action="store_true", help="show the selection without running it")
    arguments = parser.parse_args(argv)
    if arguments.jobs < 1 or arguments.timeout <= 0:
        parser.error("--jobs and --timeout must be positive")

    selected = [path for path in discover()
                if not arguments.filters or any(text in path for text in arguments.filters)]
    if not selected:
        parser.error("no test matches")
    runnable: list[str] = []
    unavailable = 0
    for path in selected:
        dependency = missing_dependency(path)
        reason = missing_input(path) or dependency
        if not reason:
            runnable.append(path)
            continue
        unavailable += not missing_input(path)
        print(f"skip          {path}: {reason}", flush=True)
    if arguments.list:
        for path in runnable:
            print(f"run           {path}")
        return 0

    failed: list[Result] = []
    with concurrent.futures.ThreadPoolExecutor(arguments.jobs) as pool:
        jobs = [pool.submit(run_test, path, arguments.timeout) for path in runnable]
        for job in concurrent.futures.as_completed(jobs):
            result = job.result()
            print(f"{result.status:4} {result.seconds:6.1f} s {result.path}", flush=True)
            if result.status == "FAIL":
                failed.append(result)
    for result in failed:
        print(f"\n===== {result.path}\n" + "\n".join(result.output.splitlines()[-60:]))
    print(f"\n{len(runnable) - len(failed)} passed, {len(failed)} failed, "
          f"{len(selected) - len(runnable)} skipped")
    if arguments.strict and unavailable:
        print(f"{unavailable} tests need a missing dependency (--strict)")
        return 1
    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(main())

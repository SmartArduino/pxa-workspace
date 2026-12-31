#!/usr/bin/env python3
"""Download the registry components that host tests compile, without ESP-IDF.

A firmware build puts them in firmware/managed_components/. A machine that only
runs host tests, such as CI, gets the same locked versions here; the component
manager checks each download against the hash in the lock file.

  python3 -m pip install 'idf-component-manager>=3.1,<4'
  tools/fetch_test_components.py
"""
from __future__ import annotations

import argparse
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
LOCK = ROOT / "firmware/boards/espp4-a/idf-6.3.lock"
DESTINATION = ROOT / "firmware/managed_components"
COMPONENTS = {
    "espressif/esp_new_jpeg",
    "espressif/freetype",
    "joltwallet/littlefs",
    "lvgl/lvgl",
}


def main() -> int:
    argparse.ArgumentParser(description=__doc__,
                            formatter_class=argparse.RawDescriptionHelpFormatter).parse_args()
    # Keep what a firmware build put there; its board may lock other versions.
    absent = {name: path for name in sorted(COMPONENTS)
              if not (path := DESTINATION / name.replace("/", "__")).exists()}
    if not absent:
        print(f"{DESTINATION.relative_to(ROOT)} is complete")
        return 0
    from idf_component_tools.lock import LockManager
    from idf_component_tools.sources.fetcher import ComponentFetcher

    locked = {component.name: component for component in LockManager(str(LOCK)).load().dependencies}
    unlocked = sorted(COMPONENTS - locked.keys())
    if unlocked:
        raise SystemExit(f"{LOCK.relative_to(ROOT)} does not lock {', '.join(unlocked)}")
    for name, path in absent.items():
        print(f"{name} {locked[name].version}", flush=True)
        ComponentFetcher(locked[name], path).download()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

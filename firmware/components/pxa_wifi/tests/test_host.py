#!/usr/bin/env python3
"""Exercise the real PXA manager, credential store and form decoder with a virtual radio."""
import os
from pathlib import Path
import subprocess
import tempfile


def main():
    tests = Path(__file__).resolve().parent
    component = tests.parent
    repo = component.parents[2]
    with tempfile.TemporaryDirectory(prefix="pxa-wifi-test-") as tmp:
        root = Path(tmp)
        for name in ("esp_wifi", "esp_wifi_default", "esp_event", "esp_log", "esp_netif",
                     "esp_timer", "nvs"):
            (root / (name + ".h")).write_text('#include "fake_idf.h"\n')
        exe = root / "radio"
        subprocess.run([os.environ.get("CXX", "clang++"), "-std=c++17", "-Wall", "-Wextra",
                        "-Werror", "-g", "-pthread", "-fsanitize=address,undefined",
                        "-I", root, "-I", tests, "-I", component, "-I", component / "include",
                        "-I", repo / "extensions/wifi-location/include",
                        "-I", repo / "deps/pxa-system/libpxa/include",
                        component.parent / "pxa/src/services/pxa_esp_wifi_location.cc",
                        component / "manager.cc", component / "profiles.cc", tests / "radio_test.cc",
                        "-o", exe], check=True)
        subprocess.run([exe], check=True)
        subprocess.run([exe, "rescue"], check=True)


if __name__ == "__main__":
    main()

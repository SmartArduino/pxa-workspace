#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Check one isolated SDK example build, including the linked license gates."""
from __future__ import annotations

import argparse
from collections import Counter
import json
from pathlib import Path
import re
import subprocess
import sys


def require(condition, message):
    if not condition:
        raise ValueError(message)


def check(build, mode):
    workspace = Path(__file__).resolve().parents[3]
    description = json.loads((build / "project_description.json").read_text())
    project = Path(description["project_path"]).resolve()
    compiler = Path(description["c_compiler"])
    idf = Path(description["idf_path"]).resolve()
    lock = project / "pxa-host-sdk.lock.json"
    sdk = (project / json.loads(lock.read_text())["install_dir"]).resolve()
    require(sdk.is_relative_to(project), "SDK must be installed inside the isolated project")
    subprocess.run([sys.executable, workspace / "tools/host-sdk/pxa_host_sdk.py", "verify",
                    "--root", sdk, "--lock", lock], check=True)
    paths = Counter()
    commands = build / "compile_commands.json"
    for unit in json.loads(commands.read_text()):
        path = (Path(unit["directory"]) / unit["file"]).resolve()
        require(any(path.is_relative_to(root) for root in (project, build, idf)),
                f"Source outside project, build directory and ESP-IDF: {path}")
        if path.is_relative_to(sdk):
            paths[path.relative_to(sdk).as_posix()] += 1
    require(paths, "No archived SDK sources compiled")
    require(not any(count != 1 for count in paths.values()), "SDK source compiled more than once")
    require(not (sdk / "firmware").exists(), "SDK must not contain the official firmware tree")
    manager = "host/esp-idf/components/pxa_embed/manager.c"
    require((manager in paths) == (mode == "EMBED"), "Unexpected manager selection")
    flags = (build / "build.ninja").read_text()
    require(("--wrap=lv_indev_read" in flags) == (mode != "CUSTOM"),
            "LVGL input serialization does not match the example")
    cache = (build / "CMakeCache.txt").read_text()
    nm = re.search(r"^CMAKE_NM:FILEPATH=(.+)$", cache, re.MULTILINE)[1]
    listing = subprocess.check_output([nm, "--defined-only", build / description["app_elf"]], text=True)
    symbols = {line.split()[-1] for line in listing.splitlines() if line.strip()}
    require(("__wrap_lv_indev_read" in symbols) == (mode != "CUSTOM"),
            "LVGL input wrapper must be linked exactly when serialization is enabled")
    if mode == "PRODUCT":
        required = {"pxa_product_start", "pxsys_reference_lvgl_create", "pxa_port_register"}
    else:
        required = {"pxa_embed_start"}
        if mode == "EMBED":
            required.add("pxa_embed_manager_mount")
        forbidden = ("pxsys_reference_", "pxa_bluetooth_", "pxadb_", "pxa_product_", "pxa_board_")
        linked = sorted(s for s in symbols if s.startswith(forbidden))
        require(not linked, f"Unexpected Product symbols: {linked[:10]}")
        excluded = ("pxa_system_reference_ui", "pxa_bluetooth", "pxadb", "pxa_product")
        require(not any(f"/{component}/" in path for component in excluded for path in paths),
                "Unexpected Product component compiled")
    require(required <= symbols, f"Missing symbols: {required - symbols}")
    print(f"{mode}: {len(paths)} unique SDK sources, isolated dependencies and entry points verified",
          flush=True)
    subprocess.run([sys.executable, workspace / "tools/audit-system-binaries.py",
                    "--map", build / (description["project_name"] + ".map"),
                    "--idf-root", idf, "--firmware-root", project, "--compiler", compiler], check=True)
    subprocess.run([sys.executable, sdk / "deps/pxa-system/tools/licensing/check_system_licenses.py",
                    "--compile-commands", commands, "--ninja-dependencies",
                    "--toolchain-root", compiler.parent.parent], check=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    parser.add_argument("mode", choices=["EMBED", "CUSTOM", "PRODUCT"])
    args = parser.parse_args()
    check(args.build.resolve(), args.mode)

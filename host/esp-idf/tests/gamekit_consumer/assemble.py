#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Assemble the GameKit 2 acceptance project from a verified offline SDK kit."""

import argparse
import hashlib
import re
import shutil
import struct
import subprocess
import sys
from pathlib import Path, PurePosixPath


def identify_and_hash(package):
    header = package.read(64)
    if len(header) != 64 or struct.unpack_from("<4sHHH", header) != (b"PXAC", 0, 2, 64):
        raise ValueError("expected a PXA Container 0.2 test package")
    length = struct.unpack_from("<I", header, 16)[0]
    if not 12 <= length <= 65536:
        raise ValueError("invalid test manifest length")
    manifest = package.read(length)
    if (len(manifest) != length or manifest[:4] != b"PXAM" or
            struct.unpack_from("<I", manifest, 8)[0] != length - 12):
        raise ValueError("invalid test manifest")

    fields = {}
    offset = 12
    while offset < length:
        if length - offset < 4:
            raise ValueError("truncated test manifest record")
        tag, size = struct.unpack_from("<HH", manifest, offset)
        tag &= 0x7fff
        offset += 4
        if offset + size > length or tag in fields:
            raise ValueError("invalid test manifest record")
        if tag in (1, 2):
            fields[tag] = manifest[offset:offset + size]
        offset += size
    if len(fields.get(1, b"")) != 32 or not fields.get(2):
        raise ValueError("missing publisher or app ID in the test manifest")
    identity = fields[1].hex() + ":" + fields[2].decode("ascii")
    package.seek(0)
    digest = hashlib.sha256()
    for chunk in iter(lambda: package.read(65536), b""):
        digest.update(chunk)
    return identity, digest.hexdigest()


def main():
    here = Path(__file__).resolve().parent
    workspace = here.parents[3]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--lock", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--managed-components", required=True, type=Path)
    parser.add_argument("--identity", required=True)
    parser.add_argument("--package", required=True, type=Path, help="Local signed package, only hashed")
    parser.add_argument("--device-path", default="/pxa/PXA/media/host-counter.pxa")
    args = parser.parse_args()

    if not re.fullmatch(r"[0-9a-f]{64}:[a-zA-Z0-9][a-zA-Z0-9._-]{0,63}", args.identity):
        parser.error("identity must be a full publisher fingerprint and app ID")
    path = PurePosixPath(args.device_path)
    if (not re.fullmatch(r"/pxa/(?:[a-zA-Z0-9_.-]+/)*[a-zA-Z0-9_.-]+\.pxa", args.device_path)
            or any(part in {".", "..", "host-sdk-gamekit", "sdcard"} for part in path.parts)
            or str(path) != args.device_path):
        parser.error("device path must be a .pxa file on /pxa outside the test directory and SD")
    if args.output.exists():
        parser.error("output already exists")

    board = workspace / "firmware" / "boards" / "doit-gamekit-2"
    managed = ("lvgl__lvgl", "espressif__freetype", "joltwallet__littlefs",
               "espressif__esp_audio_codec", "espressif__cjson")
    for component in managed:
        if not (args.managed_components / component / "CMakeLists.txt").is_file():
            parser.error(f"missing cached managed component {component}")

    try:
        with args.package.open("rb") as package:
            identity, digest = identify_and_hash(package)
    except (OSError, ValueError) as error:
        parser.error(str(error))
    if identity != args.identity:
        parser.error("the test package identity does not match --identity")

    subprocess.run([
        sys.executable, str(workspace / "tools/host-sdk/pxa_host_sdk.py"), "example",
        "--lock", str(args.lock.resolve()), "--output", str(args.output.resolve())
    ], check=True)

    shutil.copytree(here / "project", args.output, dirs_exist_ok=True)
    # The official board is deliberately absent. Copy only its panel sources
    # and the pure rotation header; keep the original source and MIT notice.
    driver = args.output / "main" / "panel"
    driver.mkdir()
    shutil.copyfile(board / "src/doit_gamekit_2_panel.cc", driver / "doit_gamekit_2_panel.cc")
    for name in ("config", "panel", "rotation", "recovery"):
        header = f"doit_gamekit_2_{name}.h"
        shutil.copyfile(board / "include" / header, driver / header)
    common = driver / "pxa_board_common"
    common.mkdir()
    shutil.copyfile(workspace / "firmware/components/pxa_board_common/include/pxa_board_common/rgb565_rotation.h",
                    common / "rgb565_rotation.h")
    shutil.copyfile(workspace / "LICENSE", driver / "LICENSE")
    shutil.copyfile(board / "partitions-large-app.csv", args.output / "partitions.csv")
    for component in managed:
        # The SDK requires the short name "lvgl". With the registry manager
        # disabled an EXTRA_COMPONENT_DIR is named after its directory.
        name = "lvgl" if component == "lvgl__lvgl" else component
        shutil.copytree(args.managed_components / component, args.output / "managed_components" / name)

    config = args.output / "main" / "test_package.h"
    config.write_text(
        '#pragma once\n'
        f'#define TEST_IDENTITY "{args.identity}"\n'
        f'#define TEST_SOURCE "{args.device_path}"\n'
        f'#define TEST_SHA256 "{digest}"\n',
        encoding="utf-8")
    print(f"Standalone project: {args.output.resolve()} with package SHA256 {digest}")


if __name__ == "__main__":
    main()

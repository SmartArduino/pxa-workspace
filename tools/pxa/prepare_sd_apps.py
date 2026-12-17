#!/usr/bin/env python3
"""Build a fresh, device-independent SD preload tree from signed native PXA files."""
from __future__ import annotations

import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools/pxadb"))
import pxadb
from package_compatibility import target_name


def installer_path(devkit: Path | None) -> Path:
    name = "pxsys_package_installer" + (".exe" if os.name == "nt" else "")
    if devkit:
        return devkit / "simulator/bin" / name
    if directory := os.environ.get("PXA_SIMULATOR_DIR"):
        return Path(directory) / name
    if cli := shutil.which("pxa"):
        bundled = Path(cli).resolve().parents[1] / "simulator/bin" / name
        if bundled.is_file():
            return bundled
    return ROOT / "build/simulator/pai-touch" / name


def stage_app(package: Path, target: str, installer: Path, apps: Path) -> None:
    if not package.is_file() or package.suffix.lower() != ".pxa":
        raise ValueError(f"Expected a signed .pxa file: {package}")
    manifest = pxadb.read_package_manifest(package)
    if len(manifest) > 16384:  # PXA_ESP_SIGNED_MANIFEST_MAX_BYTES
        raise ValueError(f"{package}: manifest exceeds the firmware limit of 16 KiB")
    publisher, app = pxadb.package_composite_identity(package).split(":")
    if not re.fullmatch(r"[a-z][a-z0-9_.-]{0,63}", app):
        raise ValueError(f"Unsupported SD app ID: {app}")
    fields = list(pxadb.manifest_records(manifest[12:]))
    keys = [value for tag, value in fields if tag == 11]
    if len(keys) != 1 or not 0 < len(keys[0]) <= 4096:
        raise ValueError(f"{app}: expected one embedded publisher public key")
    if any(tag == 13 or (tag == 12 and value != b"\x01") for tag, value in fields):
        raise ValueError(f"{app}: SD preloads require a standalone app with bundled resources")
    components = [value for tag, value in fields if tag == 16]
    if not components:
        raise ValueError(f"{app}: no executable components")
    for component in components:
        artifacts = [dict(pxadb.manifest_records(value))
                     for tag, value in pxadb.manifest_records(component) if tag == 4]
        if (len(artifacts) != 1 or artifacts[0].get(1) != b"\x02"
                or artifacts[0].get(3) != target.encode("ascii")):
            raise ValueError(f"{app}: each component must contain only the {target} AOT")

    home = apps / publisher / app
    if home.exists():
        raise ValueError(f"Duplicate SD app: {publisher}:{app}")
    # The native installer verifies the signature and every payload file.
    # Export only its verified program directory, never its state or receipts.
    with tempfile.TemporaryDirectory(prefix="pxa-preload-") as temporary:
        state = Path(temporary) / "state"
        state.mkdir()
        public = state.parent / "publisher.der"
        public.write_bytes(keys[0])
        subprocess.run([installer, "--storage-root", state, "--publisher-key", public,
                        "--source", package.resolve(), "--expected-id", app], check=True)
        programs = list((state / "packages").glob("*/manifest.pxm"))
        if len(programs) != 1 or programs[0].read_bytes() != manifest:
            raise ValueError(f"{app}: installed manifest differs from the selected package")
        home.mkdir(parents=True)
        shutil.copytree(programs[0].parent, home / "package", copy_function=shutil.copyfile)
    print(f"Prepared {app} ({target})")


def prepare(output: Path, target: str, installer: Path, packages: list[Path]) -> None:
    if not installer.is_file():
        raise ValueError("Native package installer missing. Specify --devkit PATH to an extracted DevKit.")
    if os.path.lexists(output):
        raise ValueError(f"Choose a new output directory to preserve existing data: {output}")
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output.parent, prefix=".pxa-preload-") as temporary:
        tree = Path(temporary) / "card"
        for package in packages:
            stage_app(package, target_name(target), installer, tree / "PXA/apps")
        tree.rename(output)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--target", choices=("esp32s3", "esp32s31", "esp32p4"), required=True)
    parser.add_argument("--devkit", type=Path, help="Extracted PXA DevKit root")
    parser.add_argument("--output", type=Path, required=True, help="New directory for the SD card contents")
    parser.add_argument("packages", type=Path, nargs="+")
    args = parser.parse_args()
    try:
        prepare(args.output, args.target, installer_path(args.devkit), args.packages)
    except (OSError, ValueError, pxadb.PxaDbError, subprocess.CalledProcessError) as error:
        parser.error(str(error))


if __name__ == "__main__":
    main()

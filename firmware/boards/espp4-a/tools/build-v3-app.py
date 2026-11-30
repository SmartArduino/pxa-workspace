#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Build with the shared P4 AOT recipe and record the tested chip revision."""
import argparse
import json
import os
import math
from pathlib import Path
import subprocess


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("app", help="Source directory, e.g. local/pxa-apps/duke3d")
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--chip-revision", type=float, required=True,
                        help="Revision already verified on the actual target device")
    args = parser.parse_args()
    project = Path(__file__).resolve().parents[4]
    sdk = project / "deps/pxa-system"
    recipe = json.loads((sdk / "config/aot-targets.json").read_text())["esp32p4"]
    minimum = recipe["minimum_revision"]
    if not math.isfinite(args.chip_revision) or args.chip_revision < minimum:
        parser.error(f"the P4 AOT recipe requires a verified ESP32-P4 revision >= {minimum}")
    source = Path(args.app).resolve()
    metadata = json.loads((source / "package.json").read_text())
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    (output / "hardware-requirements.json").write_text(json.dumps({
        "chip": "esp32p4", "minimum_revision": minimum,
        "verified_revision": args.chip_revision, "abi": "ilp32f",
        "flags": recipe["flags"],
    }, indent=2) + "\n")
    env = os.environ.copy()
    env["PXSYS_ROOT"] = str(sdk)
    # Keep the actual publisher/signature workflow, resource binding and app
    # identity. No replacement of installed packages occurs during this build.
    subprocess.run(["bash", str(project / "tools/app.sh"), "build", source.name,
                    "--board", "espp4-a", "--target", "esp32p4", "--aot-only",
                    "--source-root", str(source.parent), "--output", str(output / "package")],
                   env=env, check=True, cwd=project)
    print("Built", metadata["id"], f"for ESP32-P4 v{minimum}+ with the ILP32F ABI", flush=True)


if __name__ == "__main__":
    main()

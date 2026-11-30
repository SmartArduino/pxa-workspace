#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Build a self-contained RV32 image and generate its firmware allowlist entry."""
import argparse
import hashlib
from pathlib import Path
import subprocess


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("compiler")
    parser.add_argument("output", type=Path)
    parser.add_argument("header", type=Path)
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    probe = root / "apps/pxa-native-emulator-probe"
    elf = args.output.with_suffix(".elf")
    objcopy = subprocess.check_output(
        [args.compiler, "-print-prog-name=objcopy"], text=True).strip()
    subprocess.run([
        args.compiler, "-march=rv32imafc_zicsr_zifencei", "-mabi=ilp32f",
        "-mtune=esp32p4", "-O2", "-std=gnu17", "-fno-common", "-fpie",
        "-fvisibility=hidden", "-fno-stack-protector", "-fno-jump-tables",
        "-msmall-data-limit=0", "-ffreestanding", "-ffunction-sections",
        "-fdata-sections", "-fno-asynchronous-unwind-tables", "-nostdlib",
        "-DPXA_EMULATOR_PIC=1", "-I", str(probe / "include"),
        "-I", str(probe / "vendor/peanut-gb"),
        str(probe / "src/emulator_core.c"), str(root / "src/module_memory.c"),
        "-Wl,--gc-sections,--no-relax,--no-undefined,--fatal-warnings",
        "-Wl,-T," + str(root / "tools/module.ld"), "-o", elf,
    ], check=True)
    subprocess.run([objcopy, "-j", ".pxa_module", "-O", "binary", elf, args.output],
                   check=True)
    image = args.output.read_bytes()
    if not 0 < len(image) <= 65536:
        raise SystemExit(f"Unsupported module size {len(image)}")
    digest = ", ".join(f"0x{byte:02x}" for byte in hashlib.sha256(image).digest())
    args.header.write_text(
        f"#define PXA_EMULATOR_IMAGE_BYTES {len(image)}u\n"
        f"#define PXA_EMULATOR_IMAGE_SHA256 {{ {digest} }}\n",
        encoding="utf-8",
    )


if __name__ == "__main__":
    main()

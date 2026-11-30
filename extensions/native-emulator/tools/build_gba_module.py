#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Link the approved, position-independent GBA core for ESP32-P4 v3.2."""
import argparse
import hashlib
from pathlib import Path
import subprocess


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("compiler")
    parser.add_argument("include", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("header", type=Path)
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    elf = args.output.with_suffix(".elf")

    def binutil(name):
        return subprocess.check_output([args.compiler, "-print-prog-name=" + name], text=True).strip()

    subprocess.run([
        args.compiler, "-march=rv32imafc_zicsr_zifencei_zba_zbb_zbs_zcb", "-mabi=ilp32f",
        "-mtune=esp32p4", "-O3", "-std=gnu17", "-fpie", "-fvisibility=hidden",
        "-fno-stack-protector", "-fno-jump-tables", "-fno-strict-aliasing", "-msmall-data-limit=0",
        "-fsingle-precision-constant",
        "-ffreestanding", "-ffunction-sections", "-fdata-sections", "-fno-asynchronous-unwind-tables",
        "-nostdlib", "-DPXA_GBA_MODULE=1", "-I", str(root / "include"),
        "-I", str(root / "vendor/skyemu"), "-I", str(args.include),
        str(root / "src/gba_backend.c"), str(root / "src/module_memory.c"),
        str(root / "src/gba_module_memory.c"), "-lgcc",
        "-Wl,--gc-sections,--no-relax,--no-undefined,--fatal-warnings,--emit-relocs",
        "-Wl,-T," + str(root / "tools/gba_module.ld"), "-o", elf,
    ], check=True)
    relocs = subprocess.check_output([binutil("readelf"), "-rW", elf], text=True)
    if any("R_RISCV_32 " in line or "R_RISCV_HI20 " in line for line in relocs.splitlines()):
        raise SystemExit("GBA module contains an absolute address")
    subprocess.run([binutil("objcopy"), "-j", ".pxa_module", "-O", "binary", elf, args.output], check=True)
    image = args.output.read_bytes()
    if not 0 < len(image) <= 256 * 1024:
        raise SystemExit(f"Unsupported module size {len(image)}")
    digest = ", ".join(f"0x{byte:02x}" for byte in hashlib.sha256(image).digest())
    args.header.write_text(
        f"#define PXA_GBA_IMAGE_BYTES {len(image)}u\n#define PXA_GBA_IMAGE_SHA256 {{ {digest} }}\n",
        encoding="utf-8",
    )


if __name__ == "__main__":
    main()

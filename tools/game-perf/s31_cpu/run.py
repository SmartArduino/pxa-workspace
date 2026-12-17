#!/usr/bin/env python3
"""Build an ESP32-S31 HP-core probe. Only --port plus --mac resets a device."""
import argparse
from pathlib import Path
import re
import subprocess
import sys
import time


def validate(data):
    """Match every measured operation to the probe built from this source."""
    source = Path(__file__).with_name("probe.c").read_text()
    expected = re.findall(r"^\s*RUN\((\w+),\s*(\d+)\);", source, re.M)
    lines = data.decode("ascii", errors="replace").splitlines()
    header = "S31 RAM groups=2048 samples=31"
    trailer = ["S31 timing complete", "S31 instret_delta=129", "S31 done"]
    if not expected or header not in lines or lines[-3:] != trailer:
        raise RuntimeError("missing RAM probe header, counter check or completion")
    rows = lines[lines.index(header) + 1:-3]
    if len(rows) != len(expected):
        raise RuntimeError(f"expected {len(expected)} measurements, got {len(rows)}")
    medians = {}
    for (name, width), line in zip(expected, rows):
        match = re.fullmatch(rf"S31 op={name} width={width} min=(\d+) median=(\d+) p90=(\d+)", line)
        if not match or name in medians:
            raise RuntimeError(f"invalid measurement for {name}: {line!r}")
        low, median, high = map(int, match.groups())
        if not 0 < low <= median <= high:
            raise RuntimeError(f"inconsistent cycle counts for {name}")
        medians[name] = median
    return medians


def build(output, compiler):
    here = Path(__file__).resolve().parent
    elf = output / "probe.elf"
    image = output / "probe.bin"
    subprocess.run([compiler, "-O2", "-ffreestanding", "-mabi=ilp32f",
                    "-march=rv32imafc_zicsr_zicntr_zba_zbb_zbs", "-msmall-data-limit=0",
                    "-nostdlib", "-Wl,--no-relax", "-T", here / "probe.ld",
                    here / "probe.c", "-o", elf], check=True)
    subprocess.run([sys.executable, "-m", "esptool", "--chip", "esp32s31",
                    "elf2image", "-o", image, elf], check=True)
    return image


def run(port, mac, image):
    import esptool
    # The loader resets the chip into download mode. Keep UART0 open during
    # handoff and always reboot back into the installed firmware, even on error.
    with esptool.detect_chip(port, baud=115200) as chip:
        try:
            if chip.CHIP_NAME != "ESP32-S31" or bytes(chip.read_mac()) != mac:
                raise RuntimeError("unexpected chip or MAC, refusing RAM transfer")
            esptool.load_ram(chip, str(image))
            stream = chip._port
            stream.timeout = .2
            deadline = time.monotonic() + 8
            data = bytearray()
            while time.monotonic() < deadline:
                line = stream.readline()
                data.extend(line)
                if b"S31 done" in line:
                    break
        finally:
            esptool.reset_chip(chip)
    return bytes(data)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True, help="new artifact directory")
    parser.add_argument("--cc", default="riscv32-esp-elf-gcc")
    parser.add_argument("--port", help="reset and run in SRAM on an idle board")
    parser.add_argument("--mac", help="expected base MAC, e.g. 01:23:45:67:89:ab")
    args = parser.parse_args()
    if bool(args.port) != bool(args.mac) or (args.mac and not re.fullmatch(
            r"(?:[0-9a-fA-F]{2}:){5}[0-9a-fA-F]{2}", args.mac)):
        parser.error("--port and valid --mac are required together")
    args.output.mkdir(parents=True, exist_ok=False)
    image = build(args.output, args.cc)
    if args.port:
        data = run(args.port, bytes.fromhex(args.mac.replace(":", "")), image)
        (args.output / "cycles.log").write_bytes(data)
        medians = validate(data)
        print(data.decode("ascii", errors="replace"))
        for name in medians:
            if name + "_ind" in medians:
                delta = (medians[name] - medians[name + "_ind"]) / 2048
                print(f"{name} dependent minus independent: {delta:+.3f} cycles/group")


if __name__ == "__main__":
    main()

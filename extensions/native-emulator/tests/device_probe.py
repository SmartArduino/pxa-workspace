#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Compare three emulator backends on an ESPP4-A with the probe installed."""
import argparse
import json
from pathlib import Path
import re
import sys
import time

WORKSPACE = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(WORKSPACE / "tools/pxadb"))
import pxadb


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", required=True)
    parser.add_argument("--serial", required=True)
    parser.add_argument("--package", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--aot-only", action="store_true")
    mode.add_argument("--expect-native-rejection", action="store_true")
    parser.add_argument("--cycles", type=int, default=3)
    args = parser.parse_args()
    if args.cycles < 1:
        parser.error("--cycles must be positive")
    args.output.mkdir(parents=True, exist_ok=True)
    identity = pxadb.package_composite_identity(args.package)
    all_runs = []
    with pxadb.open_client(args.port, 6) as client, (args.output / "events.jsonl").open(
        "w", encoding="utf-8", buffering=1
    ) as log:
        records = []

        def record(frame):
            records.append(frame.payload)
            log.write(json.dumps([time.monotonic(), frame.kind, frame.payload]) + "\n")

        def request(command):
            rows = client.request(command, timeout=12)
            if not command.startswith("SCREENSHOT"):
                log.write(json.dumps([time.monotonic(), command, [r.payload for r in rows]]) + "\n")
            return rows

        def active_apps():
            return [r.payload.split("\t", 1)[0] for r in request("PACKAGES")
                    if r.kind == "PKG" and "active=1;" in r.payload]

        def memory():
            scopes = {}
            for row in request("MEMORY"):
                if row.kind != "DATA":
                    continue
                fields = pxadb.info_properties(row.payload)
                scope = fields.pop("scope", "")
                if scope in {"heap", "surface"}:
                    scopes[scope] = {key: int(value) for key, value in fields.items()}
            if not {"heap", "surface"} <= scopes.keys():
                raise RuntimeError(f"Incomplete memory diagnostics {scopes}")
            return scopes

        def app_inactive():
            deadline = time.monotonic() + 10
            while time.monotonic() < deadline:
                active = active_apps()
                if not active:
                    return
                if active != [identity]:
                    raise RuntimeError(f"Another application is active {active}")
                time.sleep(.06)
            raise RuntimeError("Probe did not exit")

        info = pxadb.info_properties(request("INFO")[-1].payload)
        if (info.get("serial"), info.get("board"), info.get("pxa")) != (
                args.serial, "espp4-a", "ready"):
            raise RuntimeError(f"Unexpected device {info}")
        client.log_callback = record
        client.raw_callback = lambda line: log.write(
            json.dumps([time.monotonic(), "RAW", line.decode("utf-8", "replace")]) + "\n")
        client.subscribe_logs()
        if active_apps():
            raise RuntimeError("A foreground application is already active")
        request("INPUT KEY HOME")
        time.sleep(1)
        request("INPUT SWIPE 240 790 240 230 400 12")
        request("INPUT SYNC")
        time.sleep(.5)
        for cycle in range(args.cycles):
            before = memory()
            records.clear()
            stop_us = None
            try:
                begin = time.monotonic()
                request(f"PACKAGE run {identity}")
                launch_us = round((time.monotonic() - begin) * 1_000_000)
                deadline = time.monotonic() + 24
                while time.monotonic() < deadline:
                    client.pump_logs()
                    if any("EMU-PROBE error" in row or "EMU-PROBE mode=2" in row
                           for row in records):
                        break
                    time.sleep(.04)
                measured = memory()
                if cycle == 0:
                    capture = pxadb.screenshot_capture(request("SCREENSHOT JPEG AFTER_PRESENT"))
                    pxadb.write_screenshot(capture, args.output / "display.jpg")
            finally:
                if identity in active_apps():
                    begin = time.monotonic()
                    request(f"PACKAGE stop {identity}")
                    app_inactive()
                    stop_us = round((time.monotonic() - begin) * 1_000_000)
                client.pump_logs()

            after = memory()
            frames = [dict(re.findall(r"(\w+)=([0-9a-f]+)", row.split("EMU-PROBE ", 1)[1]))
                      for row in records if "EMU-PROBE mode=" in row]
            result = {"before": before, "while_active": measured, "after": after,
                      "frames": frames, "launch_command_us": launch_us, "stop_command_us": stop_us,
                      "native_log": [r for r in records if "PxaNativeEmulator" in r],
                      "probe_errors": [r for r in records if "EMU-PROBE error" in r]}
            all_runs.append(result)
            (args.output / "results.json").write_text(
                json.dumps({"firmware": info["elf_sha256"], "serial": args.serial,
                            "runs": all_runs}, indent=2) + "\n", encoding="utf-8")
            want_modes = ["0", "1", "2"]
            if args.aot_only:
                want_modes = ["0"]
            if args.expect_native_rejection:
                want_modes = ["0", "1"]
                if not any("mode=2 stage=native-open-result status=-4" in row
                           for row in result["probe_errors"]):
                    raise RuntimeError(f"The unapproved image was not rejected {result}")
            if [row["mode"] for row in frames] != want_modes:
                raise RuntimeError(f"Wrong set of completed backends {frames} {result['probe_errors']}")
            for row in frames:
                if (row.get("frames"), row.get("hash")) != ("120", "e0e107c5"):
                    raise RuntimeError(f"Unexpected frame count or RGB565 hash {row}")
                if int(row.get("submitted", 0)) <= 0:
                    raise RuntimeError(f"The probe submitted no display frames {row}")
            if "2" in want_modes and not any("close backend=2" in row for row in records):
                raise RuntimeError("The app stop did not close the dynamic backend")
            if any(after["surface"][key] for key in ("frame", "mailbox", "probe", "scratch")):
                raise RuntimeError(f"Surface allocations persisted after exit {after}")
            print(f"Cycle {cycle+1} complete", flush=True)


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Measure an installed Host Probe on a real device. Never replaces a package or flashes firmware."""
from __future__ import annotations

import argparse
import json
import math
from pathlib import Path
import re
import statistics
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[4] / "tools" / "pxadb"))
import pxadb


def percentiles(values):
    if not values:
        raise ValueError("no samples")
    ordered = sorted(values)
    return {"count": len(values), "p50": statistics.median(values),
            "p95": ordered[math.ceil(.95 * len(values)) - 1],
            "p99": ordered[math.ceil(.99 * len(values)) - 1], "max": ordered[-1]}


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


class Monitor:
    def __init__(self, client, args, events):
        self.client = client
        self.args = args
        self.events = events
        self.readings = []
        self.identity = args.publisher + ":pxa-host-probe"
        self.started = time.monotonic()
        client.hello()
        self.info = self.properties("INFO")
        require(self.info.get("serial") == args.serial and
                self.info.get("elf_sha256") == args.elf, "wrong device or firmware")
        require(self.info.get("pxa") == "ready", "Host not ready")
        client.log_callback = lambda f: self.log(f.payload)
        client.raw_callback = lambda raw: self.log(raw.decode(errors="replace").strip())
        client.subscribe_logs()
        self.check_active(args.mode == "window")

    def log(self, message):
        if not message:
            return
        self.record("log", message)
        marker = re.search(r"HostProbe: (catalog_ms=\d+ .*)", message)
        if marker:
            self.readings.append({k: int(v) for k, v in re.findall(r"(\w+)=(\d+)", marker[1])})

    def record(self, kind, value):
        print(json.dumps({"t": time.monotonic() - self.started, kind: value}), file=self.events, flush=True)

    def pump(self, seconds):
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            self.client.pump_logs()
            time.sleep(.01)

    def check_active(self, active, *, transition=False):
        # PACKAGE run/stop acknowledges a request, not the lifecycle event.
        # Never wait through another app taking the foreground.
        deadline = time.monotonic() + (10 if transition else 0)
        while True:
            rows = {f.payload.split("\t")[0]: f.payload
                    for f in self.client.request("PACKAGES", timeout=15) if f.kind == "PKG"}
            require("installed=1" in rows.get(self.identity, ""), "probe not installed")
            running = {k for k, v in rows.items() if "active=1" in v}
            require(not running - {self.identity}, "unexpected active package")
            if bool(running) == active:
                return
            require(time.monotonic() < deadline, "probe did not reach the expected state")
            self.pump(.15)

    def properties(self, command):
        result = {}
        for frame in self.client.request(command, timeout=20):
            if frame.kind in ("DATA", "OK"):
                result.update(pxadb.info_properties(frame.payload))
        return result

    def memory(self):
        result = {}
        for frame in self.client.request("MEMORY"):
            if frame.kind == "DATA":
                props = pxadb.info_properties(frame.payload)
                scope = props.pop("scope")
                name = props.pop("name", "")
                result[scope + (":" + name if name else "")] = {k: int(v) for k, v in props.items()}
        return result

    def stop_probe(self):
        before = len(self.readings)
        counts = {k: int(v) for k, v in self.properties("PERF STOP").items()}
        self.pump(.12)
        self.record("perf", counts)
        require(counts["completed"] > 0 and counts["first_us"] > 0, "no Guest frame reached panel")
        require(not any(counts[k] for k in ("raster_overflow", "present_overflow", "surface_changed")),
                "incomplete samples or a surface switch")
        return counts, self.readings[-1] if len(self.readings) > before else None

    def window(self):
        # The probe must already be visible. Authorize optional PCM playback on
        # the device before recording. Do not automate a permission dialog.
        args = self.args
        x, y = int(self.info["width"]) // 2, int(self.info["height"]) // 2
        require(x >= 40 and y >= 40, "screen too small for the input workload")
        self.check_active(True)
        self.properties("PERF INPUT")
        self.client.request("PERF START")
        started = time.monotonic()
        down = False
        intervals = []
        try:
            # A held touch generates multiple samples on the device. Keep its
            # complete hardware histogram intact until the end of the window.
            for i in range(round(args.seconds * 2)):
                self.pump(max(0, started + .5 * i - time.monotonic()))
                down = not down
                phase = "DOWN" if down else "UP"
                self.client.request(f"INPUT POINTER {phase} {x} {y} 0")
                self.client.request("INPUT SYNC")
                self.record("pointer", phase)
                require(time.monotonic() < started + .5 * i + 2, "UI or serial backlog")
            self.pump(max(0, started + args.seconds - time.monotonic()))
            metrics = {k: int(v) for k, v in self.properties("PERF INPUT").items()}
            self.record("input", metrics)
            counts, observer = self.stop_probe()
            for offset in range(0, counts["present"], 16):
                page = self.properties(f"PERF READ present {offset}")
                intervals.extend(int(v) for v in page["values"].split(",") if v)
            require(len(intervals) == counts["present"] == counts["completed"] - 1,
                    "incomplete panel interval series")
            require(metrics.get("visible_count", 0) >= args.seconds, "missing input samples")
            return {"counters": counts, "observer": observer, "presentation_us": intervals,
                    "frame": percentiles(intervals), "input": metrics}
        finally:
            if down:
                self.client.request(f"INPUT POINTER UP {x} {y} 0")
            self.client.request("PERF CLEAR")

    def cycle(self):
        self.check_active(False)
        self.client.request("PERF START")
        running = False
        try:
            self.client.request("PACKAGE run " + self.identity, timeout=20)
            running = True
            self.pump(self.args.settle)
            self.check_active(True, transition=True)
            self.pump(.15)
            counts, observer = self.stop_probe()
            # A remote launch is not user activity. Touch only the verified
            # running probe after the measurement so idle lock cannot cover
            # subsequent cycles. Keep the product's sleep settings intact.
            x, y = int(self.info["width"]) // 2, int(self.info["height"]) // 2
            require(x >= 40 and y >= 40, "screen too small for the input workload")
            self.client.request(f"INPUT TAP {x} {y}")
            self.client.request("INPUT SYNC")
        finally:
            self.client.request("PERF CLEAR")
            if running:
                self.client.request("PACKAGE stop " + self.identity, timeout=20)
        self.pump(self.args.settle)
        self.check_active(False, transition=True)
        return {"request_to_first_us": counts["first_us"], "observer": observer,
                "memory": self.memory()}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mode", choices=["cycles", "window"])
    parser.add_argument("--port", required=True)
    parser.add_argument("--baud", type=int, default=2000000)
    parser.add_argument("--serial", required=True)
    parser.add_argument("--elf", required=True)
    parser.add_argument("--publisher", required=True)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--repeat", type=int)
    parser.add_argument("--seconds", type=int, default=300)
    parser.add_argument("--settle", type=float, default=1.2)
    args = parser.parse_args()
    if not re.fullmatch("[0-9a-f]{64}", args.publisher) or not re.fullmatch("[0-9a-f]{64}", args.elf):
        parser.error("publisher and elf must be SHA-256 identifiers")
    if args.repeat is None:
        args.repeat = 100 if args.mode == "cycles" else 3
    if not 1 <= args.seconds <= 300 or args.repeat <= 0 or not .2 <= args.settle <= 10:
        parser.error("invalid duration or repeat count")
    args.output.mkdir(parents=True, exist_ok=False)
    with pxadb.PxaDbClient(args.port, 10, baudrate=args.baud) as client, \
            (args.output / "events.jsonl").open("w") as events:
        monitor = Monitor(client, args, events)
        report = {"device": monitor.info, "identity": monitor.identity, "mode": args.mode, "samples": []}
        if args.mode == "cycles":
            report["warmup"] = monitor.cycle()
        for index in range(args.repeat):
            result = monitor.cycle() if args.mode == "cycles" else monitor.window()
            report["samples"].append(result)
            path = args.output / "result.json"
            path.with_suffix(".tmp").write_text(json.dumps(report, indent=2) + "\n")
            path.with_suffix(".tmp").replace(path)
            print(index + 1, result.get("frame", result.get("request_to_first_us")),
                  result.get("input", ""), result.get("observer"), flush=True)
        client.unsubscribe_logs()


if __name__ == "__main__":
    main()

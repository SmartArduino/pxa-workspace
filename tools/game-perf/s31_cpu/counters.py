#!/usr/bin/env python3
"""Sample S31 CPU and L1 counters while an application is running, or analyze JSONL."""
import argparse
import json
from pathlib import Path
import sys
import time


def summarize(rows):
    if len(rows) < 2:
        raise ValueError("at least two snapshots required")
    first = rows[0]
    fields = ("cycles0", "inst0", "cycles1", "inst1")
    metrics = ("accesses", "stall_events", "conflicts", "fills", "writebacks")
    totals = dict.fromkeys(fields, 0)
    cache_us = 0
    units = {name: {k: 0 for i, k in enumerate(metrics) if row["mask"] & (1 << i)}
             for name, row in first["units"].items()}
    for a, b in zip(rows, rows[1:]):
        # Reject gaps well before a 32-bit cycle counter can wrap twice.
        if not a["running"] or not 0 < b["us"] - a["us"] <= 5_000_000:
            raise ValueError("counter window interrupted or sampling gap too large")
        if a["units"].keys() != b["units"].keys():
            raise ValueError("cache unit set changed")
        for field in fields:
            totals[field] += (b[field] - a[field]) & 0xffffffff
        if b.get("reset"):
            continue  # exclude the small transport gap between READ and START
        cache_us += b["us"] - a["us"]
        for name, data in units.items():
            before, after = a["units"][name], b["units"][name]
            if before["mask"] != after["mask"]:
                raise ValueError("counter support changed")
            for key in data:
                # The cache unit saturates, unlike the RISC-V cycle and instret CSRs.
                if not 0 <= before[key] <= after[key] < 0xffffffff:
                    raise ValueError(f"{name} {key} reset or saturated")
                data[key] += after[key] - before[key]
    for data in units.values():
        if data.get("accesses") and "fills" in data:
            data["miss_pct"] = 100 * data["fills"] / data["accesses"]
    for i in range(2):
        if totals[f"cycles{i}"]:
            totals[f"ipc{i}"] = totals[f"inst{i}"] / totals[f"cycles{i}"]
    return {"us": rows[-1]["us"] - first["us"], "cache_us": cache_us, **totals, "units": units}


def capture(client, duration, output):
    from pxadb import read_s31_counters
    rows = []

    def take(action):
        row = read_s31_counters(client, action)
        if action == "start":
            row["reset"] = True
        rows.append(row)
        if output:
            print(json.dumps(row), file=output, flush=True)

    try:
        take("start")
        end = time.monotonic() + duration
        restart = time.monotonic() + 8
        while (remaining := end - time.monotonic()) > 2:
            time.sleep(2)
            take("read")
            if time.monotonic() >= restart:
                take("start")
                restart = time.monotonic() + 8
        time.sleep(max(0, end - time.monotonic()))
    finally:
        if rows:
            take("stop")
    return summarize(rows)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument("--port")
    source.add_argument("--analyze", type=Path)
    parser.add_argument("--seconds", type=int, default=30)
    parser.add_argument("--baud", type=int, default=2000000)
    parser.add_argument("--output", type=Path, help="Save raw snapshots to a new JSONL file")
    args = parser.parse_args()
    if args.analyze:
        result = summarize([json.loads(s) for s in args.analyze.read_text().splitlines()])
    else:
        if args.seconds < 1:
            parser.error("duration must be positive")
        sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "pxadb"))
        import pxadb
        with pxadb.open_client(args.port, 10, baudrate=args.baud) as client:
            info = pxadb.info_properties(client.request("INFO")[-1].payload)
            if info.get("target") != "esp32s31":
                parser.error("expected ESP32-S31")
            if args.output:
                with args.output.open("x") as output:
                    result = capture(client, args.seconds, output)
            else:
                result = capture(client, args.seconds, None)
    print(json.dumps(result, indent=2))


if __name__ == "__main__":
    main()

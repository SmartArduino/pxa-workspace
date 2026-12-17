#!/usr/bin/env python3
"""Capture one Billy DASH playback on a serial S31, or gate saved runs offline."""
from __future__ import annotations

import argparse
from datetime import datetime
import json
import math
from pathlib import Path
import re
from statistics import mean, median
import sys
import time

ROOT = Path(__file__).resolve().parents[2]
START, END = 3, 48  # seconds from the first live BILI_STREAM
SAMPLE = re.compile(r"^SAMPLE [\d.]+ ([\d.]+) presentation_fps_x10=(\d+)$", re.M)
KEEP = ("BILI_STREAM ", "BILI_SURFACE ", "BILI_AUDIO using ", "BILI shown=",
        "BILI_VIDEO using ", "BILI_TIME ",
        "BILI_CLOCK ", "PxaVideo: H264 ", "PxaEncodedAudio: AAC queue ",
        "PxaEncodedAudio: decoded=")


def require(ok, message):
    if not ok:
        raise ValueError(message)


def capture(client, output, wait):
    """The user starts playback. Do not inject input or change board settings."""
    def request(command):
        return client.request(command, timeout=10)[-1].payload

    def write(line):
        print(line, file=output, flush=True)

    info = fields(request("INFO"))
    require(info.get("target") == "esp32s31" and info.get("board"), "expected an ESP32-S31")
    write("META " + json.dumps({k: info[k] for k in ("board", "target", "elf_sha256", "version")}))
    request("PERF FPS")  # Detect firmware without the board callback before timing.
    ready = None

    def observe(frame):
        nonlocal ready
        if frame.kind == "DROP":
            write("DROP")
            return
        stamp, _, text = frame.payload.partition("\t")
        text = re.sub(r"\x1b\[[0-9;]*m", "", text)
        if any(marker in text for marker in KEEP):
            write(f"{stamp} LOG {text}")
            if "BILI_STREAM bvid=" in text and ready is None:
                ready = time.monotonic()

    client.log_callback = lambda frame: None  # LOGSUB may replay an earlier run.
    client.raw_callback = lambda raw: None  # Keep unrelated console output out of the report.
    client.subscribe_logs()
    try:
        client.pump_logs()
        request("MEMORY START")
        try:
            origin = time.monotonic()
            ping = origin + 10
            client.log_callback = observe
            print("Ready. Start Billy playback from the beginning at 1x with audio.", flush=True)
            while ready is None:
                require(time.monotonic() - origin < wait, "no live BILI_STREAM")
                if time.monotonic() >= ping:
                    request("PING")
                    ping = time.monotonic() + 10
                client.pump_logs()
                time.sleep(.02)
            # Sample away from integer boundaries. Never synthesize missed values.
            tick = ready + .5
            while time.monotonic() < ready + END + 1:
                client.pump_logs()
                if time.monotonic() >= tick:
                    fps = request("PERF FPS")
                    now = time.monotonic()
                    write(f"SAMPLE {now-origin:.3f} {now-ready:.3f} {fps}")
                    tick += 1
                time.sleep(.02)
        finally:
            frames = client.request("MEMORY STOP", timeout=10)
            for frame in frames:
                if frame.payload.startswith("scope=heap;"):
                    write("LOCAL_MIN " + frame.payload)
    finally:
        client.unsubscribe_logs()


def fields(line):
    return dict(re.findall(r"(\w+)=([^;\s]+)", line))


def analyze(text, legacy_board=None):
    headers = re.findall(r"^META (.+)$", text, re.M)
    require(len(headers) <= 1 and not re.search(r"^(?:\d+ )?DROP\b", text, re.M),
            "multiple runs or dropped logs")
    meta = json.loads(headers[0]) if headers else {"board": legacy_board, "target": "esp32s31"}
    require(isinstance(meta, dict) and meta.get("target") == "esp32s31" and meta.get("board"),
            "missing S31 metadata (use --legacy-board only for known historical logs)")
    board = meta["board"]
    require(not legacy_board or board == legacy_board, "board label conflicts with recorded metadata")
    digest = meta.get("elf_sha256")
    if digest is not None:
        require(isinstance(digest, str) and re.fullmatch("[0-9a-f]{64}", digest), "invalid ELF hash")

    def rows(marker):
        return [fields(line) for line in text.splitlines() if marker in line]

    def one(marker):
        found = rows(marker)
        require(len(found) == 1, f"expected one {marker.strip()}, got {len(found)}")
        return found[0]

    stream = one("BILI_STREAM bvid=")
    require((stream["format"], stream["audio"], stream["headers_status"]) == ("dash", "1", "0"),
            "expected successful DASH video with audio")
    decoder = one("H264 decoder esp_openh264 ")
    require(decoder["mode"] in ("FAST", "MAX_SPEED") and decoder["pie"] in ("0", "1"),
            "invalid H.264 mode or PIE flag")
    surface = [r for r in rows("BILI_SURFACE ") if "output" in r]
    require(len(surface) == 1, "missing or ambiguous output surface")
    audio = one("PxaEncodedAudio: AAC queue ")
    require("BILI_AUDIO using Host AAC queue" in text, "Host AAC inactive")
    require("BILI_VIDEO using Host decode queue" in text, "Host video queue inactive")
    heap = one("LOCAL_MIN scope=heap;")
    timing = [(float(t), int(n) / 10) for t, n in SAMPLE.findall(text)]
    window = [(t, fps) for t, fps in timing if START <= t < END]
    require(len(window) == END - START and window[0][0] < START + 1.2 and window[-1][0] >= END - 1.2
            and all(.5 <= b[0] - a[0] <= 1.5 for a, b in zip(window, window[1:])),
            "incomplete or irregular 45 s FPS window")
    fps = [v for _, v in window]
    clocks = rows("BILI_CLOCK media_ms=")
    video = rows("BILI shown=")
    aac = rows("PxaEncodedAudio: decoded=")
    costs = rows("BILI_TIME ")
    require(len(clocks) >= 8 and len(video) >= 8 and len(aac) >= 2, "incomplete decoder/clock statistics")
    require(int(clocks[0]["media_ms"]) < 6000, "start at the beginning")
    require(40000 <= int(clocks[-1]["media_ms"]) <= 51000, "incomplete or non-1x playback")
    for items, key in ((video, "decoded"), (video, "shown"), (aac, "decoded"),
                       (clocks, "media_ms"), (clocks, "mixer_ms")):
        values = [int(r[key]) for r in items]
        require(values == sorted(values) and values[-1] > values[0] >= 0, f"reset or stalled {key}")
    valid = [c for c in clocks if int(c["media_ms"]) > 0]
    last = video[-1]
    require(int(last["decode_mean_us"]) > 0 and int(aac[-1]["aac_ms"]) > 0, "missing decode time")
    host = surface[0].get("host") == "1"
    require(host or surface[0].get("mapped") == "1", "unknown surface path")
    shown, skipped = int(last["shown"]), int(last["skipped"])
    require(skipped >= 0, "negative skipped frame count")
    return dict(board=board, firmware=digest, bvid=stream["bvid"],
                size=stream["size"], profile=stream["profile"], level=stream["level"], qn=stream["qn"],
                output=surface[0]["output"], video=surface[0]["video"], host_surface=host,
                rate=int(audio["rate"]), channels=int(audio["channels"]),
                mode=decoder["mode"], pie=int(decoder["pie"]),
                parser_internal="H264 parser stack in internal SRAM" in text,
                fps=round(mean(fps), 3), low_seconds=sum(v < 10 for v in fps), zero_seconds=fps.count(0),
                skipped_pct=round(100 * skipped / (shown + skipped), 2),
                h264_ms=int(last["decode_mean_us"]) / 1000,
                aac_ms=round(int(aac[-1]["aac_ms"]) / int(aac[-1]["decoded"]), 4),
                net_ms=int(costs[-1]["net_ms"]) if costs else None,
                lag_ms=median(abs(int(c["lag_ms"])) for c in valid),
                holds=max(int(c["holds"]) for c in clocks), empty=max(int(c["empty"]) for c in clocks),
                mixer_ms=int(clocks[-1]["mixer_ms"]), sram_min=int(heap["sram_min"]))


def failures(base, run, min_fps=0, min_sram_kib=0):
    for key in ("board", "bvid", "size", "profile", "level", "qn", "output", "video", "rate", "channels"):
        require(base[key] == run[key], f"different {key}: {base[key]} vs {run[key]}")
    checks = {
        "fps": run["fps"] < max(min_fps, base["fps"] * .85),
        "low_seconds": run["low_seconds"] > base["low_seconds"] + 2,
        "zero_seconds": run["zero_seconds"] > base["zero_seconds"],
        "skipped_pct": run["skipped_pct"] > base["skipped_pct"] + 5,
        "h264_ms": run["h264_ms"] > base["h264_ms"] * 1.20,
        "aac_ms": run["aac_ms"] > base["aac_ms"] * 1.20,
        "lag_ms": run["lag_ms"] > base["lag_ms"] + 250,
        "mixer_ms": run["mixer_ms"] < base["mixer_ms"] - 1500,
        "holds": run["holds"] > 0,
        "empty": run["empty"] > 0,
        "sram_min": run["sram_min"] < 1024 * min_sram_kib,
        "host_surface": base["host_surface"] and not run["host_surface"],
        "pie": run["pie"] < base["pie"],
        "mode": base["mode"] == "MAX_SPEED" and run["mode"] != base["mode"],
        "parser_internal": base["parser_internal"] and not run["parser_internal"],
    }
    return [key for key, failed in checks.items() if failed]


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="action", required=True)
    record = sub.add_parser("record", help="passively record one run; start the video when prompted")
    record.add_argument("--port", required=True)
    record.add_argument("--baud", type=int, default=2000000)
    record.add_argument("--wait", type=int, default=90)
    compare = sub.add_parser("compare", help="compare complete recordings to one known-good run")
    compare.add_argument("baseline", type=Path)
    compare.add_argument("runs", type=Path, nargs="+")
    compare.add_argument("--min-fps", type=float, default=0, help="optional board-specific absolute floor")
    compare.add_argument("--min-sram-kib", type=int, default=0, help="minimum internal heap during capture")
    compare.add_argument("--same-firmware", action="store_true", help="require identical ELF hashes for reinstall tests")
    compare.add_argument("--legacy-board", help="explicit board ID for historical logs without META")
    args = parser.parse_args(argv)
    try:
        if args.action == "record":
            import pxadb
            path = ROOT / "local/artifacts/billy-regression" / datetime.now().strftime("%Y%m%d-%H%M%S") / "playback.log"
            path.parent.mkdir(parents=True, exist_ok=True)
            print(path, flush=True)
            with path.open("x") as output, pxadb.open_client(args.port, 10, baudrate=args.baud) as client:
                capture(client, output, args.wait)
            print(json.dumps(analyze(path.read_text()), sort_keys=True))
            return 0
        require(math.isfinite(args.min_fps) and args.min_fps >= 0, "invalid FPS floor")
        require(args.min_sram_kib >= 0, "invalid SRAM floor")
        base = analyze(args.baseline.read_text(), args.legacy_board)
        require(base["fps"] > 0 and not failures(base, base, args.min_fps, args.min_sram_kib),
                "unhealthy baseline")
        print(json.dumps({"baseline": str(args.baseline), **base}, sort_keys=True))
        failed = False
        for path in args.runs:
            run = analyze(path.read_text(), args.legacy_board)
            if args.same_firmware:
                require(base["firmware"] and base["firmware"] == run["firmware"],
                        "missing or different firmware hash")
            issues = failures(base, run, args.min_fps, args.min_sram_kib)
            print(json.dumps({"run": str(path), "failures": issues, **run}, sort_keys=True))
            failed |= bool(issues)
        return int(failed)
    except (OSError, ValueError, RuntimeError, KeyError) as error:
        print(f"Invalid measurement: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())

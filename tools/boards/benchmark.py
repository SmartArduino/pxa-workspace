#!/usr/bin/env python3
"""Capture or replay board performance telemetry from PXADB."""

from __future__ import annotations

import argparse
from datetime import datetime
import json
import math
from pathlib import Path
import statistics
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "pxadb"))
import pxadb


ARTIFACT_ROOT = Path(__file__).resolve().parents[2] / "local/artifacts/board-benchmark"
FORMAT = "pxa-board-benchmark-v1"
MODES = ("passive", "game", "display")
PAGE_SIZE = 16


def board_id(name):
    return name.lower() if isinstance(name, str) else name


def uint(value):
    if isinstance(value, str) and value.isascii() and value.isdecimal():
        value = int(value)
    if type(value) is not int or value < 0:
        raise ValueError(f"expected a nonnegative integer, got {value!r}")
    return value


def response_properties(client, command):
    return pxadb.info_properties(client.request(command)[-1].payload)


def memory_snapshot(payloads):
    scopes = {}
    for payload in payloads:
        fields = pxadb.info_properties(payload)
        scope = fields.pop("scope")
        if scope == "kind":
            scope += ":" + fields.pop("name")
        if scope in scopes or not fields:
            raise ValueError(f"invalid memory scope {scope!r}")
        scopes[scope] = {key: uint(value) for key, value in fields.items()}
    if "heap" not in scopes:
        raise ValueError("PXADB MEMORY returned no heap data")
    return scopes


def active_packages(client):
    packages = []
    for frame in client.request("PACKAGES"):
        if frame.kind == "PKG":
            identity, _, version, flags = frame.payload.split("\t", 3)
            if pxadb.info_properties(flags).get("active") == "1":
                packages.append([identity, version])
    return sorted(packages)


def read_series(client, kind, expected):
    values = []
    for offset in range(0, expected, PAGE_SIZE):
        fields = response_properties(client, f"PERF READ {kind} {offset}")
        samples = [uint(item) for item in fields["values"].split(",")]
        if (uint(fields["offset"]) != offset or uint(fields["count"]) != len(samples)
                or len(samples) != min(PAGE_SIZE, expected - offset)):
            raise ValueError(f"invalid PERF READ {kind} page at {offset}")
        values.extend(samples)
    return values


def capture_probe(client, mode, seconds):
    start = "PERF START display" if mode == "display" else "PERF START"
    clear = True
    try:
        try:
            client.request(start)
        except pxadb.PxaDbRejectedError:
            clear = False
            raise
        time.sleep(seconds)
        counters = {key: uint(value) for key, value in response_properties(client, "PERF STOP").items()}
        if (("display" in counters or mode == "display")
                and counters.get("display") != int(mode == "display")):
            raise ValueError("firmware returned the wrong PERF window mode")
        run = {"counters": counters}
        capacity = counters["capacity"]
        for kind in ("raster", "present"):
            count = counters[kind]
            if count > capacity or count > 65536:
                raise ValueError(f"invalid PERF {kind} count: {count}")
            run[kind + "_us"] = read_series(client, kind, count)
        return run
    finally:
        # A start timeout may have left the probe active on the device.
        if clear:
            try:
                client.request("PERF CLEAR")
            except (OSError, pxadb.PxaDbError) as error:
                raise ValueError(f"could not release device PERF probe: {error}") from error


def capture_device(args):
    mode = args.mode or "passive"
    with pxadb.open_client(args.port, args.timeout or 10, baudrate=args.baud) as client:
        info = response_properties(client, "INFO")
        if board_id(info.get("board")) != args.board:
            raise ValueError(f"expected board {args.board!r}, device reported {info.get('board')!r}")
        hello = pxadb.info_properties(client.device_info)
        capabilities = hello.get("capabilities", "").split(",")
        if mode != "passive" and "perf-raster" not in capabilities:
            raise ValueError("device does not advertise perf-raster; use passive sampling")

        warmup = args.warmup if args.warmup is not None else 1
        time.sleep(warmup)
        packages = active_packages(client)
        repeat = args.repeat or 3
        seconds = args.seconds or 2
        runs = []
        for index in range(repeat):
            current = {}
            if mode != "passive":
                current = capture_probe(client, mode, seconds)
            elif "perf-fps" in capabilities:
                current["presentation_fps_x10"] = uint(
                    response_properties(client, "PERF FPS")["presentation_fps_x10"])
            current["memory"] = memory_snapshot(
                frame.payload for frame in client.request("MEMORY") if frame.kind == "DATA")
            current["repeat"] = index
            if active_packages(client) != packages:
                raise ValueError("active package identity or version changed during measurement")
            runs.append(current)
            if mode == "passive" and index + 1 < repeat:
                time.sleep(seconds)

        info_after = response_properties(client, "INFO")
        for key in ("board", "serial", "elf_sha256", "version", "width", "height"):
            if info.get(key) != info_after.get(key):
                raise ValueError(f"device {key} changed during measurement")
        return {"format": FORMAT, "board": args.board, "mode": mode, "source": "pxadb",
                "workload": args.workload, "seconds": seconds, "warmup": warmup, "hello": hello,
                "active_packages": packages, "info": info, "info_after": info_after, "runs": runs}


def load_capture(path, expected_board=None, workload=None):
    data = json.loads(path.read_text(encoding="utf-8"))
    if not isinstance(data, dict) or not isinstance(data.get("runs"), list) or not data["runs"]:
        raise ValueError("expected a JSON object with a nonempty runs array")
    if "format" in data and data["format"] != FORMAT:
        raise ValueError(f"unknown capture format {data['format']!r}")
    if data.get("format") != FORMAT:
        if data.get("passed") is not True:
            raise ValueError("expected a completed device-display/gameplay measurement")
        data["format"] = FORMAT
        data["source"] = "legacy-probe"
        for run in data["runs"]:
            if "counters" not in run:
                run["counters"] = run.pop("perf")
            if isinstance(run.get("memory"), list):
                run["memory"] = memory_snapshot(run["memory"])
        modes = {uint(run["counters"].get("display", 0)) for run in data["runs"]}
        if modes not in ({0}, {1}):
            raise ValueError("legacy report mixes different PERF window modes")
        data["mode"] = "display" if modes == {1} else "game"

    if data.get("mode") not in MODES:
        raise ValueError("invalid or missing capture mode")
    info_board = board_id(data.get("info", {}).get("board"))
    capture_board = board_id(data.get("board"))
    if info_board and capture_board and info_board != capture_board:
        raise ValueError("capture board differs from device INFO")
    capture_board = info_board or capture_board
    if expected_board and capture_board and capture_board != expected_board:
        raise ValueError(f"expected board {expected_board!r}, capture recorded {capture_board!r}")
    if not capture_board and data.get("source") != "legacy-probe":
        raise ValueError("capture does not identify its board")
    data["board"] = capture_board or expected_board
    if not data["board"]:
        raise ValueError("baseline must identify its board; import the legacy measurement first")
    data["board_recorded"] = data.get("board_recorded", capture_board is not None)
    if workload and data.get("workload") not in (None, workload):
        raise ValueError("--workload differs from the capture label")
    data["workload"] = workload or data.get("workload")
    return data


def series_statistics(samples):
    ordered = sorted(samples)
    return {"samples": len(ordered), "median_us": statistics.median(ordered),
            "p95_us": ordered[(95 * len(ordered) + 99) // 100 - 1],
            "p99_us": ordered[(99 * len(ordered) + 99) // 100 - 1]}


def summarize_run(run, mode):
    metrics = {}
    observations = []
    if mode == "passive":
        if "presentation_fps_x10" in run:
            metrics["presentation_fps_snapshot"] = uint(run["presentation_fps_x10"]) / 10
        else:
            observations.append("presentation_fps_unavailable")
    else:
        counters = run["counters"]
        if "display" in counters and uint(counters["display"]) != int(mode == "display"):
            raise ValueError("PERF counters differ from the capture mode")
        changed = uint(counters["surface_changed"])
        if changed:
            observations.append("surface_changed")
        for kind, label in (("raster", "host_raster"), ("present", "completion_interval")):
            count = uint(counters[kind])
            overflow = uint(counters[kind + "_overflow"])
            samples = list(map(uint, run.get(kind + "_us", [])))
            if len(samples) != count:
                raise ValueError(f"expected {count} {kind} samples, got {len(samples)}")
            if overflow or not count:
                observations.append(f"{kind}_{'overflow' if overflow else 'no_samples'}")
            elif not changed:
                metrics.update({f"{label}_{key}": value for key, value in series_statistics(samples).items()})

        if "completed" in counters:
            completed = uint(counters["completed"])
            intervals = uint(counters["present"]) + uint(counters["present_overflow"])
            if max(0, completed - 1) != intervals:
                raise ValueError("PERF completion counter differs from interval count")
            if not changed:
                metrics["completed_frame_events"] = completed
                if completed and "window_us" in counters:
                    window_us = uint(counters["window_us"])
                    if window_us == 0:
                        raise ValueError("PERF returned a zero-length window")
                    metrics["window_completed_fps"] = completed * 1_000_000 / window_us
                else:
                    observations.append("window_duration_unavailable" if completed else "no_completion_events")
        else:
            observations.append("completed_counter_unavailable")

    heap = run.get("memory", {}).get("heap", {})
    for area in ("sram", "psram"):
        for field in ("free", "largest"):
            key = f"{area}_{field}"
            if key in heap:
                metrics[key + "_bytes"] = uint(heap[key])
    return {"metrics": metrics, "observations": observations}


def summarize(data):
    mode = data["mode"]
    rows = [{**summarize_run(run, mode),
             **{key: run[key] for key in ("scene", "rotation", "repeat") if key in run}}
            for run in data["runs"]]
    groups = {}
    for row in rows:
        key = json.dumps({field: row[field] for field in ("scene", "rotation") if field in row},
                         sort_keys=True)
        groups.setdefault(key, []).append(row["metrics"])
    medians = {}
    for key, members in groups.items():
        common = set.intersection(*(set(member) for member in members))
        medians[key] = {metric: statistics.median(member[metric] for member in members)
                        for metric in common}
    metadata = {key: data.get(key) for key in ("board", "mode", "source", "workload", "seconds", "warmup",
                                                "app", "active_packages", "package_sha256", "manifest_sha256")}
    metadata["board_recorded"] = data.get("board_recorded", True)
    metadata["firmware_elf_sha256"] = data.get("info", {}).get("elf_sha256")
    return {**metadata, "runs": rows, "median_by_scene": medians}


def compare(candidate, baseline):
    if not candidate.get("workload") or candidate["workload"] != baseline.get("workload"):
        raise ValueError("comparison requires the same explicit workload label in both captures")
    if candidate["mode"] != baseline["mode"]:
        raise ValueError("comparison requires the same mode in both captures")
    matching = ["seconds", "warmup", "app", "active_packages"]
    if candidate["board"] == baseline["board"]:
        matching.extend(("package_sha256", "manifest_sha256"))
    for key in matching:
        if candidate[key] is not None and baseline[key] is not None and candidate[key] != baseline[key]:
            raise ValueError(f"comparison requires matching {key}")

    groups = candidate["median_by_scene"]
    baseline_groups = baseline["median_by_scene"]
    if groups.keys() != baseline_groups.keys():
        raise ValueError("comparison requires matching scenes and rotations")
    deltas = {}
    for group, metrics in groups.items():
        base_metrics = baseline_groups[group]
        deltas[group] = {metric: {"baseline": base_metrics[metric], "candidate": metrics[metric],
                                  "delta": metrics[metric] - base_metrics[metric]}
                         for metric in metrics.keys() & base_metrics.keys()}
    return {"baseline": {key: baseline[key] for key in ("board", "board_recorded", "source", "firmware_elf_sha256")},
            "median_deltas_by_scene": deltas}


def artifact_directory():
    ARTIFACT_ROOT.mkdir(parents=True, exist_ok=True)
    while True:
        path = ARTIFACT_ROOT / datetime.now().strftime("%Y%m%d-%H%M%S")
        try:
            path.mkdir()
        except FileExistsError:
            time.sleep(0.1)
        else:
            return path


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("board")
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument("--input", type=Path, help="replay capture.json or a completed legacy probe report")
    source.add_argument("--port", help="sample an explicit PXADB endpoint")
    parser.add_argument("--workload", help="label a reproducible workload for comparisons")
    parser.add_argument("--baseline", type=Path, help="compare with another labeled capture.json")
    parser.add_argument("--mode", choices=MODES, help="device sampling mode (default: passive)")
    parser.add_argument("--repeat", type=int, help="device samples or probe windows (default: 3)")
    parser.add_argument("--seconds", type=float, help="device sample spacing or requested probe duration (default: 2)")
    parser.add_argument("--warmup", type=float, help="seconds before first device sample (default: 1)")
    parser.add_argument("--baud", type=int, help="override the PXADB serial baud rate")
    parser.add_argument("--timeout", type=float, help="PXADB command timeout in seconds (default: 10)")
    args = parser.parse_args(argv)
    args.board = board_id(args.board)
    if args.workload is not None:
        args.workload = args.workload.strip()
        if not args.workload:
            parser.error("--workload must be nonempty")
    if args.input and any(getattr(args, key) is not None for key in
                          ("mode", "repeat", "seconds", "warmup", "baud", "timeout")):
        parser.error("device sampling options require --port")
    if args.repeat is not None and args.repeat < 1:
        parser.error("--repeat must be positive")
    if args.baud is not None and args.baud < 1:
        parser.error("--baud must be positive")
    for key in ("seconds", "warmup", "timeout"):
        value = getattr(args, key)
        if value is not None and (not math.isfinite(value) or value < 0 or (key != "warmup" and value == 0)):
            parser.error(f"--{key} must be {'nonnegative' if key == 'warmup' else 'positive'} and finite")

    try:
        baseline = summarize(load_capture(args.baseline)) if args.baseline else None
        capture = load_capture(args.input, args.board, args.workload) if args.input else capture_device(args)
        report = summarize(capture)
        if baseline is not None:
            report["comparison"] = compare(report, baseline)
        output = artifact_directory()
        for name, data in (("capture.json", capture), ("report.json", report)):
            (output / name).write_text(json.dumps(data, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    except (OSError, TypeError, ValueError, AttributeError, KeyError, pxadb.PxaDbError) as error:
        print(f"board benchmark: {error}", file=sys.stderr)
        return 1
    print(output)
    return 0


if __name__ == "__main__":
    sys.exit(main())

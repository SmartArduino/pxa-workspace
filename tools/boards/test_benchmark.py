import argparse
import json
import unittest
from unittest.mock import Mock, patch

import benchmark


class FakeClient:
    def __init__(self, capabilities, replies):
        self.device_info = f"capabilities={capabilities};serial=board-1"
        self.replies = replies
        self.commands = []

    def request(self, command):
        self.commands.append(command)
        response = self.replies[command]
        if isinstance(response, Exception):
            raise response
        if isinstance(response, str):
            response = [("OK", response)]
        return [benchmark.pxadb.Frame(len(self.commands), kind, payload) for kind, payload in response]

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        pass


def probe_run(**overrides):
    run = {"repeat": 0, "counters": {"display": 0, "raster": 2, "present": 2,
                                    "raster_overflow": 0, "present_overflow": 0,
                                    "surface_changed": 0, "completed": 3, "window_us": 100000},
           "raster_us": [100, 200], "present_us": [10000, 20000],
           "memory": {"heap": {"sram_free": 12000, "sram_min": 8000}}}
    run["counters"].update(overrides)
    return run


def device_args(mode=None, board="sample-board"):
    return argparse.Namespace(mode=mode, board=board, workload="repeatable scene", port="fake-port",
                              timeout=None, baud=None, warmup=0, repeat=1, seconds=2)


class BenchmarkTest(unittest.TestCase):
    def test_passive_reads_only_supported_snapshots(self):
        client = FakeClient("info,packages,memory,perf-fps", {
            "INFO": "board=SAMPLE-BOARD;elf_sha256=hash;serial=board-1",
            "PACKAGES": [("PKG", "ns:app\tExample\t1.2\tactive=1"), ("OK", "")],
            "PERF FPS": "presentation_fps_x10=123",
            "MEMORY": [("DATA", "scope=heap;sram_free=12345;psram_free=0"),
                       ("DATA", "scope=kind;name=frame;internal=1;external=2"), ("OK", "")],
        })
        with patch.object(benchmark.pxadb, "open_client", return_value=client):
            capture = benchmark.capture_device(device_args())
        row = benchmark.summarize(capture)["runs"][0]
        self.assertEqual(row["metrics"], {"presentation_fps_snapshot": 12.3,
                                          "sram_free_bytes": 12345, "psram_free_bytes": 0})
        self.assertEqual(capture["active_packages"], [["ns:app", "1.2"]])
        self.assertEqual(capture["runs"][0]["memory"]["kind:frame"], {"internal": 1, "external": 2})
        self.assertEqual(client.commands,
                         ["INFO", "PACKAGES", "PERF FPS", "MEMORY", "PACKAGES", "INFO"])

    def test_wrong_board_stops_before_measurement(self):
        client = FakeClient("info,perf-raster", {"INFO": "board=test-other"})
        with patch.object(benchmark.pxadb, "open_client", return_value=client):
            with self.assertRaisesRegex(ValueError, "expected board"):
                benchmark.capture_device(device_args("display"))
        self.assertEqual(client.commands, ["INFO"])

    def test_no_capability_means_no_fps_command(self):
        client = FakeClient("info,packages,memory", {
            "INFO": "board=sample-board", "PACKAGES": "",
            "MEMORY": [("DATA", "scope=heap;sram_free=20"), ("OK", "")],
        })
        with patch.object(benchmark.pxadb, "open_client", return_value=client):
            capture = benchmark.capture_device(device_args())
            with self.assertRaisesRegex(ValueError, "does not advertise perf-raster"):
                benchmark.capture_device(device_args("game"))
        self.assertNotIn("PERF FPS", client.commands)
        self.assertEqual(benchmark.summarize(capture)["runs"][0]["observations"],
                         ["presentation_fps_unavailable"])

    def test_display_probe_requests_and_verifies_paginated_samples(self):
        first_page = ",".join(str(i) for i in range(1, 17))
        client = FakeClient("perf-raster", {
            "PERF START display": "recording_display",
            "PERF STOP": "capacity=256;display=1;raster=0;present=17;completed=18;window_us=2000000;"
                         "raster_overflow=0;present_overflow=0;surface_changed=0",
            "PERF READ present 0": f"offset=0;count=16;values={first_page}",
            "PERF READ present 16": "offset=16;count=1;values=17",
            "PERF CLEAR": "cleared",
        })
        with patch.object(benchmark.time, "sleep") as sleep:
            run = benchmark.capture_probe(client, "display", 2)
        sleep.assert_called_once_with(2)
        self.assertEqual(run["present_us"], list(range(1, 18)))
        metrics = benchmark.summarize_run(run, "display")["metrics"]
        self.assertEqual(metrics["completed_frame_events"], 18)
        self.assertEqual(metrics["window_completed_fps"], 9)
        self.assertEqual(metrics["completion_interval_p95_us"], 17)
        self.assertEqual(metrics["completion_interval_p99_us"], 17)
        self.assertNotIn("host_raster_p95_us", metrics)
        self.assertEqual(client.commands[-1], "PERF CLEAR")

    def test_probe_failure_clears_only_a_potentially_started_window(self):
        for error, clears in ((benchmark.pxadb.PxaDbRejectedError("unsupported"), False),
                              (benchmark.pxadb.PxaDbError("timeout"), True)):
            with self.subTest(error=error):
                client = FakeClient("perf-raster", {"PERF START": error, "PERF CLEAR": "cleared"})
                with self.assertRaisesRegex(type(error), str(error)):
                    benchmark.capture_probe(client, "game", 2)
                self.assertEqual("PERF CLEAR" in client.commands, clears)

    def test_probe_rejects_wrong_page_and_releases_probe(self):
        client = FakeClient("perf-raster", {"PERF START": "recording",
                            "PERF STOP": "capacity=256;display=0;raster=0;present=1",
                            "PERF READ present 0": "offset=1;count=1;values=17",
                            "PERF CLEAR": "cleared"})
        with patch.object(benchmark.time, "sleep"), self.assertRaisesRegex(ValueError, "at 0"):
            benchmark.capture_probe(client, "game", 2)
        self.assertEqual(client.commands[-1], "PERF CLEAR")

    def test_percentiles_use_nearest_rank(self):
        stats = benchmark.series_statistics(list(range(99, -1, -1)))
        self.assertEqual(stats, {"samples": 100, "median_us": 49.5, "p95_us": 94, "p99_us": 98})

    def test_incomplete_or_changed_windows_do_not_supply_percentiles(self):
        overflow = benchmark.summarize_run(probe_run(present_overflow=4, completed=7), "game")
        self.assertIn("present_overflow", overflow["observations"])
        self.assertNotIn("completion_interval_p99_us", overflow["metrics"])
        self.assertEqual(overflow["metrics"]["window_completed_fps"], 70)
        changed = benchmark.summarize_run(probe_run(surface_changed=1), "game")
        self.assertEqual(changed, {"metrics": {"sram_free_bytes": 12000},
                                   "observations": ["surface_changed"]})
        with self.assertRaisesRegex(ValueError, "expected 4 present samples"):
            benchmark.summarize_run(probe_run(present=4), "game")

    def test_missing_device_window_is_not_inferred_from_configured_spacing(self):
        run = probe_run()
        del run["counters"]["window_us"]
        result = benchmark.summarize({"board": "espp4-a", "mode": "game", "seconds": 2, "runs": [run]})
        self.assertNotIn("window_completed_fps", result["runs"][0]["metrics"])
        del run["counters"]["completed"]
        result = benchmark.summarize_run(run, "game")
        self.assertNotIn("completed_frame_events", result["metrics"])

    def test_legacy_display_format_conversion_and_board_check(self):
        path = Mock()
        path.read_text.return_value = json.dumps({"passed": True, "info": {"board": "espp4-a"},
                                                  "runs": [{**probe_run(), "rotation": 0,
                                                            "memory": ["scope=heap;sram_free=12000"]}]})
        with self.assertRaisesRegex(ValueError, "expected board"):
            benchmark.load_capture(path, "sample-board")
        capture = benchmark.load_capture(path, "espp4-a", "P4 probe rotation suite")
        self.assertEqual(capture["format"], benchmark.FORMAT)
        self.assertEqual(capture["source"], "legacy-probe")
        self.assertEqual(capture["mode"], "game")
        self.assertEqual(capture["runs"][0]["memory"]["heap"]["sram_free"], 12000)

    def test_compare_distinct_boards_and_group_repetitions(self):
        data = {"board": "espp4-a", "mode": "game", "workload": "scene", "source": "pxadb", "seconds": 2}
        baseline = benchmark.summarize({**data, "runs": [{**probe_run(), "rotation": 0},
                                                          {**probe_run(), "rotation": 1}]})
        changed = probe_run()
        changed["present_us"][1] = 30000
        other = benchmark.summarize({**data, "board": "sample-board",
                                     "runs": [{**probe_run(), "rotation": 0},
                                              {**changed, "rotation": 0},
                                              {**probe_run(), "rotation": 1}]})
        result = benchmark.compare(other, baseline)
        self.assertEqual(result["baseline"]["board"], "espp4-a")
        self.assertEqual(result["median_deltas_by_scene"]['{"rotation": 0}']["completion_interval_p99_us"],
                         {"baseline": 20000, "candidate": 25000, "delta": 5000})
        self.assertEqual(result["median_deltas_by_scene"]['{"rotation": 1}']["completion_interval_p99_us"]["delta"], 0)
        with self.assertRaisesRegex(ValueError, "workload"):
            benchmark.compare(other, {**baseline, "workload": "other"})
        with self.assertRaisesRegex(ValueError, "mode"):
            benchmark.compare(other, {**baseline, "mode": "display"})


if __name__ == "__main__":
    unittest.main()

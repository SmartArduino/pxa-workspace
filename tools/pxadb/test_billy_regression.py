"""Offline tests. No serial device, Billy installation or network required."""
from contextlib import redirect_stderr, redirect_stdout
import io
import json
from pathlib import Path
from tempfile import TemporaryDirectory
from types import SimpleNamespace
import unittest
from unittest.mock import patch

import billy_regression as gate

ELF = "abcd" * 16


def playback():
    yield "PxaVideo: H264 parser stack in internal SRAM"
    yield "PxaVideo: H264 decoder esp_openh264 mode=MAX_SPEED pie=1 output=packed-rgb565"
    yield "BILI_STREAM bvid=clip size=640x360 profile=100 level=30 headers_status=0 qn=16 format=dash audio=1"
    yield "BILI_SURFACE host=1 video=320x180 output=320x240 origin=0,30 buffers=3"
    yield "BILI_VIDEO using Host decode queue"
    yield "PxaEncodedAudio: AAC queue session=1 rate=44100 channels=2"
    yield "BILI_AUDIO using Host AAC queue"
    for t in range(0, 46, 5):
        yield f"BILI shown={t*27} decoded={t*28} skipped={t} decode_mean_us=29000"
        yield f"BILI_CLOCK media_ms={t*1000} mixer_ms={t*1000} lag_ms=100 holds=0 empty=0"
        if t:
            yield f"PxaEncodedAudio: decoded={t*40} aac_ms={t*80}"


def recording():
    return "\n".join([
        "META " + json.dumps({"board": "doit-gamekit-2", "target": "esp32s31", "elf_sha256": ELF}),
        *playback(),
        *(f"SAMPLE {t} {t}.5 presentation_fps_x10=280" for t in range(49)),
        "LOCAL_MIN scope=heap;sram_min=33000",
    ])


class RegressionTests(unittest.TestCase):
    def setUp(self):
        self.log = recording()
        self.base = gate.analyze(self.log)

    def test_window_and_cumulative_audio_cost(self):
        run = gate.analyze(self.log.replace("2 2.5 presentation_fps_x10=280", "2 2.5 presentation_fps_x10=0"))
        self.assertEqual((run["fps"], run["aac_ms"], run["h264_ms"]), (28, 2, 29))
        self.assertEqual(gate.failures(self.base, run), [])

    def test_regressions_are_independent(self):
        for field, value in dict(fps=23, low_seconds=3, zero_seconds=1, skipped_pct=10, h264_ms=35,
                                 aac_ms=2.5, lag_ms=351, mixer_ms=43000, empty=1, holds=1, pie=0,
                                 mode="FAST", host_surface=False, parser_internal=False, sram_min=8192).items():
            with self.subTest(field=field):
                self.assertEqual(gate.failures(self.base, {**self.base, field: value}, 0, 16), [field])
        self.assertEqual(gate.failures(self.base, {**self.base, "fps": 25}, 26), ["fps"])

    def test_different_workloads_are_invalid(self):
        for field in ("board", "size", "output", "video", "bvid", "level", "profile", "qn", "rate", "channels"):
            with self.subTest(field=field), self.assertRaisesRegex(ValueError, field):
                gate.failures(self.base, {**self.base, field: "other"})

    def test_bad_capture_cannot_pass(self):
        for bad in (self.log + "\nDROP", self.log + "\nBILI_STREAM bvid=other",
                    self.log.replace("SAMPLE 24 ", "MISSING "), self.log.replace("24 24.5", "24 25.4"),
                    self.log.replace("media_ms=45000", "media_ms=1000"),
                    self.log.replace("mixer_ms=40000", "mixer_ms=0"),
                    self.log.replace("audio=1", "audio=0"), self.log.replace("decoded=1800", "decoded=10"),
                    self.log.replace("using Host AAC", "using fallback"),
                    self.log.replace("LOCAL_MIN", "MISSING"), self.log.replace("esp32s31", "esp32p4"),
                    self.log.replace(ELF, ELF[:12]), self.log.replace("pie=1", "pie=2")):
            with self.assertRaises(ValueError):
                gate.analyze(bad)

    def test_historical_logs_need_explicit_identity(self):
        legacy = self.log.partition("\n")[2]
        with self.assertRaises(ValueError):
            gate.analyze(legacy)
        self.assertEqual(gate.analyze(legacy, "doit-gamekit-2"), {**self.base, "firmware": None})
        with self.assertRaises(ValueError):
            gate.analyze(self.log, "esp-mosaico")

    def test_exit_codes(self):
        with TemporaryDirectory() as folder, redirect_stdout(io.StringIO()), redirect_stderr(io.StringIO()):
            base, run = Path(folder) / "base", Path(folder) / "run"
            base.write_text(self.log)
            for replacement, status in (("280", 0), ("112", 1), ("?", 2)):
                run.write_text(self.log.replace("fps_x10=280", "fps_x10=" + replacement))
                self.assertEqual(gate.main(["compare", str(base), str(run)]), status)
            run.write_text(self.log.replace("abcd", "bcde"))
            self.assertEqual(gate.main(["compare", str(base), str(run)]), 0)
            self.assertEqual(gate.main(["compare", "--same-firmware", str(base), str(run)]), 2)
            base.write_text(self.log.replace("empty=0", "empty=1"))
            self.assertEqual(gate.main(["compare", str(base), str(run)]), 2)


class FakeSerial:
    now = 0
    def __init__(self):
        self.commands = []
        self.live = list(playback())

    def request(self, command, timeout):
        self.commands.append(command)
        payload = {"INFO": f"target=esp32s31;board=esp-mosaico;serial=private;version=1;elf_sha256={ELF}",
                   "PERF FPS": "presentation_fps_x10=280", "MEMORY STOP": "scope=heap;sram_min=33000"}
        return [SimpleNamespace(payload=payload.get(command, ""))]

    def subscribe_logs(self):
        self.log_callback(SimpleNamespace(kind="LOG", payload="0\tBILI_STREAM bvid=stale"))

    def unsubscribe_logs(self):
        self.commands.append("LOGUNSUB")

    def pump_logs(self):
        if self.now > 11:
            while self.live:
                self.log_callback(SimpleNamespace(kind="LOG", payload="123\t" + self.live.pop(0)))

    def monotonic(self):
        return self.now

    def sleep(self, delay):
        self.now += delay


class CaptureTests(unittest.TestCase):
    def test_record_without_replay_or_device_identifiers(self):
        client, output = FakeSerial(), io.StringIO()
        with patch.object(gate, "time", client), redirect_stdout(io.StringIO()):
            gate.capture(client, output, 15)
        self.assertIn("PING", client.commands)
        self.assertNotIn("private", output.getvalue())
        self.assertNotIn("stale", output.getvalue())
        self.assertEqual(gate.analyze(output.getvalue())["board"], "esp-mosaico")
        self.assertEqual(client.commands[-2:], ["MEMORY STOP", "LOGUNSUB"])

    def test_timeout_stops_memory_monitor(self):
        client = FakeSerial()
        with patch.object(gate, "time", client), redirect_stdout(io.StringIO()), self.assertRaises(ValueError):
            gate.capture(client, io.StringIO(), 2)
        self.assertEqual(client.commands[-2:], ["MEMORY STOP", "LOGUNSUB"])


if __name__ == "__main__":
    unittest.main()

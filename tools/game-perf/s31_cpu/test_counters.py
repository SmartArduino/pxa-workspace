import sys
from pathlib import Path
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "pxadb"))
import pxadb
from counters import summarize


def sample(us, access, running=1):
    return dict(us=us, cycles0=us, inst0=us, cycles1=us, inst1=us, running=running,
                units={"ic": dict(mask=9, accesses=access, fills=access // 10)})


class S31CountersTest(unittest.TestCase):
    def test_core_wrap_and_cache_restart(self):
        a = sample(1, 10)
        a["cycles1"] = 0xfffffffe
        b = sample(11, 60)
        c = dict(sample(14, 20), reset=True)
        d = sample(25, 30, 0)
        r = summarize([a, b, c, d])
        self.assertEqual(r["cycles1"], 27)
        self.assertEqual((r["us"], r["cache_us"]), (24, 21))
        self.assertEqual(r["units"]["ic"], {"accesses": 60, "fills": 6, "miss_pct": 10.0})

    def test_reject_saturation_and_invalid_gaps(self):
        a = sample(1, 10)
        for b in [sample(10, 0xffffffff), sample(10, 2), sample(5_000_002, 12),
                  sample(1, 11), dict(sample(20, 15), units={})]:
            with self.subTest(b=b), self.assertRaises(ValueError):
                summarize([a, b])

    def test_frames(self):
        from unittest.mock import Mock
        client = Mock()
        frames = [pxadb.Frame(1, "DATA", f"unit=u{i};mask=15;accesses=30;"
                               "fills=3;conflicts=0;stall_events=20;writebacks=0")
                  for i in range(4)]
        frames.append(pxadb.Frame(1, "OK", "us=50;cycles0=1;cycles1=2;inst0=3;inst1=4;running=0"))
        client.request.return_value = frames
        self.assertEqual(pxadb.read_s31_counters(client, "stop")["units"]["u3"]["fills"], 3)
        client.request.assert_called_once_with("PERF COUNTERS STOP")
        bad_instret = pxadb.Frame(1, "OK", frames[-1].payload.replace("inst0=3", "inst0=4294967296"))
        for bad in (frames[1:], [frames[1], *frames[1:]], [], frames[:-1], [*frames[:-1], bad_instret]):
            client.request.return_value = bad
            with self.assertRaises(pxadb.PxaDbError):
                pxadb.read_s31_counters(client, "stop")


if __name__ == "__main__":
    unittest.main()

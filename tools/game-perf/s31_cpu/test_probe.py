import re
import unittest
from pathlib import Path

from run import validate


class ProbeTest(unittest.TestCase):
    def setUp(self):
        source = Path(__file__).with_name("probe.c").read_text()
        ops = re.findall(r"^\s*RUN\((\w+),\s*(\d+)\);", source, re.M)
        self.assertEqual([name for name, _ in ops], re.findall(r"^BENCH\((\w+),", source, re.M))
        self.data = ("S31 RAM groups=2048 samples=31\r\n" + "".join(
            f"S31 op={name} width={width} min=10 median=11 p90=12\r\n"
            for name, width in ops
        ) + "S31 timing complete\r\nS31 instret_delta=129\r\nS31 done\r\n").encode()

    def test_complete(self):
        self.assertEqual(validate(self.data)["lw_store_ind"], 11)

    def test_corrupt(self):
        row = next(s for s in self.data.splitlines(keepends=True) if b"op=lw_store " in s)
        for bad in (b"", row + row, row.replace(b"width=2", b"width=3"),
                    row.replace(b"median=11", b"median=13")):
            with self.subTest(bad=bad), self.assertRaises(RuntimeError):
                validate(self.data.replace(row, bad))
        with self.assertRaises(RuntimeError):
            validate(self.data.replace(b"delta=129", b"delta=128"))


if __name__ == "__main__":
    unittest.main()

"""Guard the two mapped segments and fail closed on incompatible IDF upgrades."""
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from ui_linker_layout import render


class LayoutTest(unittest.TestCase):
    source = """
.flash_rodata_dummy (NOLOAD) : {
  _flash_rodata_dummy_start = .;
  . = ALIGN(ALIGNOF(.flash.text)) + SIZEOF(.flash.text);
  /* IDF ROM header */
  . = ALIGN(0x10000) + 0x20;
}
.ext_ram.dummy (NOLOAD) : {
  . = _ext_ram_on_same_bus ? ORIGIN(ext_ram_seg) + 0x10000 : 0;
  . = ALIGN(_ext_ram_on_same_bus ? 0x10000 : 0);
}
"""

    def test_separate_buses(self):
        layout = render(self.source, "0x10000")
        self.assertIn("ABSOLUTE(_rodata_reserved_end) (NOLOAD)", layout)
        self.assertNotIn("SIZEOF(.flash.text)", layout)
        self.assertIn("ADDR(.ext_ram.bss) == ALIGN(_rodata_reserved_end, 0x10000)", layout)

    def test_missing_or_duplicate_idf_sections(self):
        for script in (self.source.replace(".ext_ram.dummy", ".unknown"),
                       self.source + self.source):
            with self.subTest(script=script), self.assertRaises(ValueError):
                render(script, "0x10000")


if __name__ == "__main__":
    unittest.main()

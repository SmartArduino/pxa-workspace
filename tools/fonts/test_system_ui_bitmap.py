"""Check the P4 assets actually linked into firmware against current UI strings."""
import re
import unittest

from build_system_ui_bitmap import COMPONENT, p4_ui_characters


class SystemUiBitmapTest(unittest.TestCase):
    def test_every_role_has_pixels_for_every_fixed_character(self):
        source = (COMPONENT / "fonts/system_ui_font_data_p4.inc").read_text()
        pixels = (COMPONENT / "fonts/system_ui_glyphs_p4.bin").read_bytes()
        required = set(p4_ui_characters())
        self.assertTrue(set(map(ord, "繁體￥键盘空格分词下一页上滑解锁")) <= required)
        # Candidate dictionaries stay independent of the firmware UI repertoire.
        self.assertNotIn(ord("鹤"), required)
        for size in (14, 17, 19, 24, 29, 34):
            with self.subTest(size=size):
                offsets = re.search(rf"kCodepoints{size}\[\] = \{{(.*?)\}};", source, re.S)[1]
                first = int(re.search(rf"kMap{size} = \{{\s*(\d+)", source)[1])
                points = [first + int(v) for v in re.findall(r"\d+", offsets)]
                self.assertEqual(points, sorted(required))
                base = int(re.search(rf"kFace{size} = \{{\s*.glyph_bitmap = kBitmaps \+ (\d+)", source)[1])
                table = re.search(rf"kGlyphs{size}\[\] = \{{(.*?)\}};", source, re.S)[1]
                rows = re.findall(r"\{(\d+), (\d+), (\d+), (\d+), -?\d+, -?\d+\}", table)
                for cp, row in zip(points, rows, strict=True):
                    offset, advance, width, height = map(int, row)
                    self.assertGreater(advance, 0)
                    n = (width * height + 1) // 2
                    data = pixels[base + offset:base + offset + n]
                    self.assertEqual(len(data), n)
                    self.assertEqual(any(data), cp != ord(" "), f"blank U+{cp:04X}")


if __name__ == "__main__":
    unittest.main()

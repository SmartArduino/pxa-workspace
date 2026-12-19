#!/usr/bin/env python3
"""Regenerate a board's UI bitmap data with a compiled raster_system_ui.c.

Build the helper using the host FreeType headers and library from pkg-config.
The firmware build consumes the generated descriptors and bitmap file directly.
For --board espp4-a install fontTools and pass --cjk-source pointing to the
OFL Noto Sans CJK Regular 2.004 collection used to build the factory face.
"""

import argparse
import hashlib
import json
from pathlib import Path
import re
import string
import struct
import subprocess


ROOT = Path(__file__).resolve().parents[2]
FACTORY = ROOT / "factory/base/system/fonts"
FONT = FACTORY / "noto_sans_cjk_common.ttf"
CATALOG = ROOT / "deps/pxa-system/ui/reference/lvgl/src/reference_lvgl.c"
COMPONENT = ROOT / "host/esp-idf/components/pxa_product"
# Reference typography sizes after the board's DPI scaling.
PROFILES = {
    "esp-mosaico": ("", (18, 21, 24, 36)),
    "espp4-a": ("_p4", (14, 17, 19, 24, 29, 34)),
    "esp32s31-korvo-1": ("_korvo", (13, 15, 17, 22, 26, 30)),
    "doit-gamekit-2": ("_gamekit_2", (12, 14, 16, 20, 24, 28)),
}


def p4_ui_characters():
    """Fixed system strings only. Candidate dictionaries and app content are data."""
    sdk = ROOT / "deps/pxa-system"
    host = ROOT / "host/esp-idf/components/pxa/src"
    sources = [sdk / "libpxa/adapters/lvgl/pxa_lvgl_ime.c",
               sdk / "libpxa/adapters/lvgl/pxa_lvgl_file_picker.c",
               COMPONENT / "src/pxa_product.cc"]
    for directory in (host / "ui", host / "runtime", host / "package",
                      ROOT / "firmware/boards/espp4-a/src",
                      ROOT / "firmware/boards/espp4-a/src/carrier",
                      sdk / "ui/reference/src", CATALOG.parent):
        sources.extend(p for p in directory.iterdir() if p.suffix in (".c", ".h", ".cc"))
    points = set(range(32, 127))
    tokens = re.compile(r'"(?:[^"\\]|\\.)*"|/\*.*?\*/|//[^\n]*|\'(?:[^\'\\]|\\.)*\'', re.S)
    for path in sources:
        for token in tokens.findall(path.read_text()):
            if token.startswith('"'):
                points.update(ord(ch) for ch in token if ord(ch) >= 128)
    return sorted(points)


def font_supported(rasterizer, points, size=13):
    """Drop points the factory face lacks so one missing glyph cannot abort a board."""
    def ok(subset):
        try:
            subprocess.check_output(
                [str(rasterizer), str(FONT), str(size),
                 *(f"{point:x}" for point in subset)],
                text=True, stderr=subprocess.DEVNULL)
            return True
        except (subprocess.CalledProcessError, ValueError):
            return False
    def keep(subset):
        if not subset:
            return []
        if ok(subset):
            return subset
        if len(subset) == 1:
            return []
        middle = len(subset) // 2
        return keep(subset[:middle]) + keep(subset[middle:])
    return sorted(keep(points))


def selected_characters(sizes, rasterizer=None):
    table = CATALOG.read_text().split("reference_zh_resources[] = {", 1)[1].split("\n};", 1)[0]
    strings = {
        key: json.loads(value)
        for key, value in re.findall(r'RESOURCE_ENTRY\("([^"]+)", ("(?:[^"\\]|\\.)*")\)', table)
        if key.startswith(("settings.", "input-method.", "control.", "theme."))
    }
    regular = "".join(strings.values()) + "简体中文"
    ascii_glyphs = string.ascii_letters + string.digits + string.punctuation
    headlines = "".join(
        value for key, value in strings.items()
        if key.count(".") == 1 or key.endswith(".title")
    )
    fixed_chars = {ch for ch in regular if ord(ch) >= 128 and not ch.isspace()}
    # Dynamic names and device values commonly mix Chinese with Latin and digits.
    common = sorted(ord(ch) for ch in fixed_chars.union(ascii_glyphs))
    title = sorted({ord(ch) for ch in headlines if ord(ch) >= 128 and not ch.isspace()})
    if len(sizes) > 4:
        extra = ("文件管理 应用商城 PT管理器 相机 浏览器 图库 音乐 视频 计算器 天气 时钟 "
                 "日历 邮件 地图 游戏 商城 终端 关于 设置")
        points = sorted(set(common) | set(p4_ui_characters()) |
                        {ord(ch) for ch in extra if ord(ch) >= 128})
        if rasterizer is not None:
            points = font_supported(rasterizer, points)
        for size in sizes:
            assert points and points[-1] - points[0] < 65535
            yield size, points
        return
    for size, points in zip(sizes, (common, common, common, title)):
        assert points and points[-1] - points[0] < 65535
        yield size, points


def load_glyphs(rasterizer, size, points, font=FONT, face=0):
    lines = subprocess.check_output(
        [str(rasterizer), str(font), str(size), "--face", str(face),
         *(f"{point:x}" for point in points)],
        text=True,
    ).splitlines()
    if len(lines) != len(points):
        raise ValueError(f"Wrong glyph count at {size}px")
    for line, point in zip(lines, points):
        encoded_point, advance, width, height, x, y, pixels = line.split(" ")
        metrics = tuple(map(int, (advance, width, height, x, y)))
        if (int(encoded_point, 16) != point or len(pixels) != metrics[1] * metrics[2] or
                any(not -128 <= value <= 127 for value in metrics[3:]) or
                not 1 <= metrics[0] <= 255 or
                any(not (0 if point == 32 else 1) <= value <= 255 for value in metrics[1:3])):
            raise ValueError(f"Invalid glyph U+{point:04X} at {size}px")
        if len(pixels) % 2:
            pixels += "0"
        yield metrics, bytes.fromhex(pixels)


def generate(rasterizer, output, board, cjk_source):
    # The SFNT adjustment plus size selects the matching factory face cheaply.
    # It is a compatibility hint, not a file authentication check.
    font = FONT.read_bytes()
    tables = (struct.unpack_from(">4sIII", font, 12 + 16 * i)
              for i in range(struct.unpack_from(">H", font, 4)[0]))
    head = next(offset for tag, _, offset, _ in tables if tag == b"head")
    checksum = font[head + 8:head + 12]
    source = [
        "// Generated by tools/fonts/build_system_ui_bitmap.py.",
        "// PXA Sans SC bitmap derivative, SIL OFL 1.1. See the embedded notices.",
        f"constexpr long kFactoryFontBytes = {len(font)};",
        f"constexpr long kFactoryChecksumOffset = {head + 8};",
        "constexpr uint8_t kFactoryChecksum[] = {" +
        ", ".join(f"0x{byte:02x}" for byte in checksum) + "};",
    ]
    payload = bytearray()
    selection = []
    suffix, sizes = PROFILES[board]
    if board == "espp4-a":
        from fontTools.ttLib import TTFont
        # Same OFL source and SC face as the factory font (see factory NOTICE).
        if hashlib.sha256(cjk_source.read_bytes()).hexdigest() != (
                "b76b0433203017ca80401b2ee0dd69350349871c4b19d504c34dbdd80541690a"):
            raise ValueError("Expected the Noto Sans CJK Regular 2.004 collection")
        points = p4_ui_characters()
        with TTFont(FONT) as base:
            missing = sorted(set(points) - base.getBestCmap().keys())
        faces = [(size, points) for size in sizes]
    else:
        missing = []
        faces = selected_characters(sizes, rasterizer)
    for size, points in faces:
        if not points or points[-1] - points[0] + 1 > 65535:
            raise ValueError(f"UI codepoints at {size}px exceed one LVGL sparse cmap")
        start = len(payload)
        source += ["", f"const lv_font_fmt_txt_glyph_dsc_t kGlyphs{size}[] = {{", "    {}, // Missing glyph"]
        regular = sorted(set(points) - set(missing))
        glyphs = dict(zip(regular, load_glyphs(rasterizer, size, regular), strict=True))
        if missing:
            glyphs.update(zip(missing, load_glyphs(rasterizer, size, missing, cjk_source, 2), strict=True))
        for point in points:
            (advance, width, height, x, y), bitmap = glyphs[point]
            source.append(f"    {{{len(payload)-start}, {advance*16}, {width}, {height}, {x}, {y}}},")
            payload.extend(bitmap)
        source += ["};", f"const uint16_t kCodepoints{size}[] = {{"]
        for i in range(0, len(points), 10):
            source.append("    " + ", ".join(str(p - points[0]) for p in points[i:i+10]) + ",")
        source += [
            "};",
            f"const lv_font_fmt_txt_cmap_t kMap{size} = {{",
            f"    {points[0]}, {points[-1]-points[0]+1}, 1, kCodepoints{size}, nullptr,",
            f"    {len(points)}, LV_FONT_FMT_TXT_CMAP_SPARSE_TINY,",
            "};",
            f"const lv_font_fmt_txt_dsc_t kFace{size} = {{",
            f"    .glyph_bitmap = kBitmaps + {start},",
            f"    .glyph_dsc = kGlyphs{size},",
            f"    .cmaps = &kMap{size},",
            "    .cmap_num = 1,",
            "    .bpp = 4,",
            "    .bitmap_format = LV_FONT_FMT_TXT_PLAIN,",
            "};",
        ]
        metrics = ""
        if board in ("espp4-a", "doit-gamekit-2"):
            line, baseline = subprocess.check_output(
                [rasterizer, FONT, str(size), "--metrics"], text=True).split()
            metrics = f", {line}, {baseline}"
        selection.append(f"    {{{size}, &kFace{size}{metrics}}},")
    source += ["", "constexpr BitmapFace kFaces[] = {", *selection, "};", ""]
    for notice in ("NOTICE", "OFL.txt", "OFL-Latin.txt"):
        payload.extend(b"\n" + (FACTORY / notice).read_bytes())
    (output / f"system_ui_font_data{suffix}.inc").write_text("\n".join(source))
    (output / f"system_ui_glyphs{suffix}.bin").write_bytes(payload)
    print(f"{len(payload)} bytes of bitmap and OFL notices")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("rasterizer", type=Path)
    parser.add_argument("--output", type=Path, default=COMPONENT / "fonts")
    parser.add_argument("--board", choices=PROFILES, default="esp-mosaico")
    parser.add_argument("--cjk-source", type=Path,
                        default=Path("/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc"))
    args = parser.parse_args()
    generate(args.rasterizer.resolve(), args.output, args.board, args.cjk_source)

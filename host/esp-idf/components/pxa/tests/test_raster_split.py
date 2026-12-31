#!/usr/bin/env python3
"""Balance the two raster cores, including frames too cheap to measure."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[5]
sys.path.insert(0, str(ROOT / "host/esp-idf/components/pxa_product/tests"))
from test_startup import function

FIXTURE = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
static uint16_t g_raster_split_row;
// PRODUCTION
int main(void) {
    update_raster_split(480, 240, 1000, 1000);
    assert(g_raster_split_row == 240);
    update_raster_split(480, 240, 3000, 1000);
    assert(g_raster_split_row == 210);
    update_raster_split(480, 240, 1000, 3000);
    assert(g_raster_split_row == 270);
    /* Both per-row costs round down to zero. The split stays unchanged. */
    update_raster_split(65535, 52428, 40, 8);
    assert(g_raster_split_row == 270);
    puts("raster split: balance, step limit and unmeasurable frames passed");
    return 0;
}
"""


def main():
    source = (ROOT / "host/esp-idf/components/pxa/src/services/pxa_esp_surface.c").read_text()
    with tempfile.TemporaryDirectory(prefix="pxa-raster-split-") as directory:
        unit = Path(directory, "split.c")
        unit.write_text(FIXTURE.replace("// PRODUCTION", function(source, "static void update_raster_split(")))
        binary = str(Path(directory, "split"))
        subprocess.run([os.environ.get("CC", "cc"), "-std=c99", "-Wall", "-Wextra", "-Werror",
                        "-fsanitize=undefined", "-fno-sanitize-recover=all", str(unit), "-o", binary], check=True)
        subprocess.run([binary], check=True)


if __name__ == "__main__":
    main()

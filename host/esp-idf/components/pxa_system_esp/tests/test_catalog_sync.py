#!/usr/bin/env python3
"""Run the ESP bridge catalog path with the real registry and a counted Host."""
from pathlib import Path
import os
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[4]
SDK = ROOT / 'deps/pxa-system'
source = (HERE.parent / 'src/esp_pxa_bridge.c').read_text()
tracked = source[source.index('typedef struct {'):source.index('} tracked_app_t;') + len('} tracked_app_t;')]
catalog = source[source.index('static bool registrable_package('):source.index('static void sync_on_owner(')]
fixture = (HERE / 'catalog_sync_test.c.in').read_text().replace('// TRACKED', tracked).replace('// CATALOG', catalog)
includes = [HERE.parent / 'include', ROOT / 'host/esp-idf/components/pxa/include',
            SDK / 'libpxa/include', SDK / 'system/core/include', SDK / 'system/standard/include',
            SDK / 'system/runtimes/native/include']
with tempfile.TemporaryDirectory(prefix='pxa-catalog-') as temp:
    src = Path(temp) / 'test.c'
    exe = Path(temp) / 'test'
    src.write_text(fixture)
    flags = ['-std=c11', '-g', '-Wall', '-Wextra', '-Werror', '-DESP_PLATFORM']
    if os.environ.get('PXA_TEST_SANITIZERS') == '1':
        flags += ['-fsanitize=address,undefined', '-fno-omit-frame-pointer']
    subprocess.run(['cc', *flags, *('-I' + str(path) for path in includes), str(src),
                    str(SDK / 'system/core/src/app_registry.c'), str(SDK / 'system/core/src/types.c'),
                    '-o', str(exe)], check=True)
    subprocess.run([exe], check=True)

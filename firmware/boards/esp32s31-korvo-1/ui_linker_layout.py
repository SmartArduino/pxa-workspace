"""Keep the IDF S31 PSRAM data mapping and the following writable heap contiguous."""

import re
import sys
from pathlib import Path


def render(script: str, page_size: str) -> str:
    def one(pattern, replacement):
        nonlocal script
        script, count = re.subn(pattern, replacement, script)
        if count != 1:
            raise ValueError(f"Unexpected ESP-IDF S31 memory layout ({count} matches): {pattern}")

    # Instructions reside on the separate flash bus. No instruction-sized
    # hole is needed at the beginning of the PSRAM virtual address window.
    one(r'(\s+_flash_rodata_dummy_start = \.);\s+\. = ALIGN\(ALIGNOF\(\.flash\.text\)\) \+ SIZEOF\(\.flash\.text\);\s+/\*[^*]+\*/\s+\. = ALIGN\((0x[0-9a-fA-F]+)\) \+ 0x20;',r'\1;')
    one(r'\.ext_ram\.dummy \(NOLOAD\) :', '.ext_ram.dummy ABSOLUTE(_rodata_reserved_end) (NOLOAD) :')
    one(r'\. = _ext_ram_on_same_bus \? ORIGIN\(ext_ram_seg\).*?;\s+\. = ALIGN\(_ext_ram_on_same_bus \? (0x[0-9a-fA-F]+) : 0\);',
        r'. = ALIGN(\1);')
    script += f'''
ASSERT(ADDR(.flash.appdesc) == ORIGIN(flash_rodata_seg), "Korvo read-only segment must start on the first PSRAM page");
ASSERT(ADDR(.ext_ram.bss) == ALIGN(_rodata_reserved_end, {page_size}), "Korvo BSS/heap placement mismatch");
'''
    return script


if __name__ == '__main__':
    Path(sys.argv[2]).write_text(render(Path(sys.argv[1]).read_text(), sys.argv[3]))

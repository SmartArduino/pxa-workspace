#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Generate SkyEmu's ARM7 dispatch classes without writable global tables."""
import argparse
import re
from pathlib import Path


def emit(source, table, bit_indices, out):
    body = source.split(f"{table}[]={{", 1)[1].split("{NULL}", 1)[0]
    encodings = re.findall(r'{\s*(\w+)\s*,\s*"[^"]+"\s*,\s*"([^"]+)"', body)
    handlers = list(dict.fromkeys(name for name, _ in encodings))
    prefix = "thumb" if len(bit_indices) == 8 else "arm"
    missing = "arm7t_unknown" if prefix == "thumb" else "arm7_undefined"
    if missing not in handlers:
        handlers.append(missing)
    constraints = []
    for name, pattern in encodings:
        mask = value = 0
        for bit, index in enumerate(bit_indices):
            char = pattern[-index - 1]
            if char in "01":
                mask |= 1 << bit
                value |= int(char) << bit
        constraints.append((mask, value, handlers.index(name)))
    classes = []
    for opcode in range(1 << len(bit_indices)):
        selected = handlers.index(missing)
        for mask, value, index in constraints:
            if opcode & mask == value:
                selected = index
        classes.append(selected)
    out.write(f"static const uint8_t {prefix}_classes[] = {{\n")
    for start in range(0, len(classes), 32):
        out.write("    " + ", ".join(map(str, classes[start:start+32])) + ",\n")
    out.write("};\n")
    out.write(f"static void fill_{prefix}_dispatch(arm7_handler_t *table) {{\n")
    out.write(f"    arm7_handler_t handlers[{len(handlers)}];\n")
    for i, name in enumerate(handlers):
        out.write(f"    handlers[{i}] = {name};\n")
    out.write(f"    for (unsigned i = 0; i < sizeof({prefix}_classes); ++i)\n")
    out.write(f"        table[i] = handlers[{prefix}_classes[i]];\n}}\n")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    source = args.source.read_text()
    with args.output.open("w") as out:
        out.write("// SPDX-License-Identifier: MIT\n")
        emit(source, "arm7_instruction_classes", [4, 5, 6, 7, *range(20, 28)], out)
        emit(source, "arm7t_instruction_classes", list(range(8, 16)), out)


if __name__ == "__main__":
    main()

"""Data-only board inventory validation. Also used by CMake to emit a private C++ header."""
from __future__ import annotations

import json
from pathlib import Path
import re
import sys

TARGETS = ('esp32s3', 'esp32s31', 'esp32p4')
BUSES = {'spi-lcd': 'Spi', 'rgb-lcd': 'Rgb', 'mipi-dsi': 'Dsi'}
TEMPLATES = ('minimal', 'existing-lvgl', *BUSES, 'custom')


def inventory(name, target, template, reference, layout):
    return {
        'schema': 'pxa-board-port-1', 'board': name, 'target': target,
        'reference': reference, 'template': template, 'schematic': None,
        'flash_mb': 16 if layout == 'blank-16m' else None, 'psram_mb': None,
        'display': {'controller': None, 'bus': BUSES.get(template),
                    'width': None, 'height': None, 'dpi': None, 'rotation': None,
                    'rgb565_byte_order': None},
        'pins': {}, 'input': None, 'power': None, 'storage': None,
    }


def load(path):
    if path.is_symlink():
        raise ValueError('board-port.json must be a regular file')
    data = json.loads(path.read_text(encoding='utf-8'))
    if not isinstance(data, dict) or not isinstance(data.get('display'), dict):
        raise ValueError('board-port.json needs a display object')
    return data


def validate(data, name, target):
    unknown, errors = [], []
    for key, expected in [('schema', 'pxa-board-port-1'), ('board', name), ('target', target)]:
        if data.get(key) != expected:
            errors.append(f'board-port.json: expected {key}={expected}')
    template = data.get('template', 'minimal')
    if template not in TEMPLATES or target not in TARGETS:
        errors.append('Unsupported template or target')
    elif template == 'mipi-dsi' and target != 'esp32p4':
        errors.append('mipi-dsi requires esp32p4')
    display = data['display']
    if template in TEMPLATES and template in BUSES and str(display.get('bus')).lower() != BUSES[template].lower():
        errors.append(f"display.bus must match {template} ({BUSES[template]})")
    for obj, prefix, keys in [(data, '', ('schematic', 'power', 'storage')),
                               (display, 'display.', ('controller', 'bus', 'rgb565_byte_order'))]:
        for key in keys:
            if not obj.get(key) or not str(obj[key]).strip():
                unknown.append(prefix + key)
    for obj, prefix, ranges in [(data, '', {'flash_mb': (1, 1024), 'psram_mb': (0, 1024)}),
                                 (display, 'display.', {'width': (1, 65535), 'height': (1, 65535),
                                                       'dpi': (1, 65535), 'rotation': (0, 270)})]:
        for key, (low, high) in ranges.items():
            value = obj.get(key)
            if value is None:
                unknown.append(prefix + key)
            elif type(value) is not int or not low <= value <= high or (key == 'rotation' and value % 90):
                errors.append(f'Invalid {prefix}{key}: {value!r}')
    if not isinstance(data.get('input'), list):
        unknown.append('input')
    pins = data.get('pins')
    # A complete BSP may own all pins. Record the source of that mapping
    # instead of requiring a second copy of the vendor's pin assignments.
    pin_source = data.get('bsp_pin_map')
    outsourced = (template in ('existing-lvgl', 'minimal', 'custom') and
                  isinstance(pin_source, str) and bool(pin_source.strip()))
    if not isinstance(pins, dict) or (not pins and not outsourced):
        unknown.append('pins')
    else:
        owners = {}
        for role, pin in pins.items():
            if not re.fullmatch('[a-z][a-z0-9_]*', role) or type(pin) is not int or not 0 <= pin <= 255:
                errors.append(f'Invalid GPIO assignment {role}={pin!r}')
            elif pin in owners:
                errors.append(f'GPIO {pin} assigned to both {owners[pin]} and {role}; declare a shared signal once')
            else:
                owners[pin] = role
    return unknown, errors


def emit(path, target, output):
    data = load(path)
    unknown, errors = validate(data, path.parent.name, target)
    if unknown or errors:
        raise ValueError('Incomplete hardware inventory: ' + ', '.join(unknown + errors))
    lines = ['#pragma once', '#include <stdint.h>', '#include <driver/gpio.h>', 'namespace board_config {']
    for key in ('width', 'height', 'dpi', 'rotation'):
        lines.append(f'inline constexpr uint16_t {key} = {data["display"][key]};')
    for role, pin in sorted(data['pins'].items()):
        lines.append(f'inline constexpr int gpio_{role} = {pin};')
        lines.append(f'static_assert(GPIO_IS_VALID_GPIO(gpio_{role}), "Invalid GPIO for {role}");')
    lines.append('}  // namespace board_config\n')
    text = '\n'.join(lines)
    if not output.exists() or output.read_text() != text:
        output.write_text(text)


if __name__ == '__main__':
    try:
        emit(Path(sys.argv[1]), sys.argv[2], Path(sys.argv[3]))
    except (ValueError, OSError) as error:
        sys.exit(str(error))

"""Early checks for board defaults and the ESP-IDF CSV layout, without ESP-IDF."""
from __future__ import annotations

import csv
import re


def number(value):
    value = value.strip().lower()
    factor = {'k': 1024, 'm': 1024 * 1024}.get(value[-1:], 1)
    if factor != 1:
        value = value[:-1]
    return int(value, 0) * factor


def read_config(paths):
    result = {}
    for path in paths:
        if path.is_file():
            for line in path.read_text().splitlines():
                key, _, value = line.partition('=')
                if key.startswith('CONFIG_'):
                    result[key] = value.strip().strip('"')
                elif line.startswith('# CONFIG_') and line.endswith(' is not set'):
                    result[line.split()[1]] = 'n'
    return result


def check_layout(firmware, config, spec, errors, warnings):
    name = config.get('CONFIG_PARTITION_TABLE_CUSTOM_FILENAME', '')
    path = firmware / name
    if not name or not path.is_file() or not path.resolve().is_relative_to(firmware / 'boards'):
        errors.append('Missing board partition table: CONFIG_PARTITION_TABLE_CUSTOM_FILENAME')
        return {}
    label = config.get('CONFIG_PXA_STORAGE_PARTITION_LABEL')
    mount = config.get('CONFIG_PXA_MOUNT_POINT', '')
    if not mount.startswith('/') or mount.endswith('/') or any(p in ('', '.', '..') for p in mount[1:].split('/')):
        errors.append('CONFIG_PXA_MOUNT_POINT must be an absolute VFS path without a trailing slash')
    if config.get('CONFIG_PARTITION_TABLE_CUSTOM') != 'y':
        errors.append('Expected CONFIG_PARTITION_TABLE_CUSTOM=y')
    sizes = [int(m[1]) for k, v in config.items()
             if (m := re.fullmatch(r'CONFIG_ESPTOOLPY_FLASHSIZE_(\d+)MB', k)) and v == 'y']
    if len(sizes) != 1:
        errors.append('Select exactly one CONFIG_ESPTOOLPY_FLASHSIZE_*MB')
    elif spec and spec.get('flash_mb') not in (None, sizes[0]):
        errors.append('Flash capacity disagrees with board-port.json')
    if spec and spec.get('psram_mb') == 0 and config.get('CONFIG_SPIRAM') == 'y':
        errors.append('PSRAM is enabled but psram_mb is zero')
    if config.get('CONFIG_PXA_STORAGE_FORMAT_IF_MOUNT_FAILED') == 'y':
        warnings.append('Automatic formatting is enabled; check data preservation before flashing')
    if config.get('CONFIG_PXA_TRUST_BUNDLED_DEVELOPMENT_KEY') == 'y':
        warnings.append('Development key is trusted; review the production publisher policy')
    table = number(config.get('CONFIG_PARTITION_TABLE_OFFSET', '0x8000'))
    if table < 0 or table % 4096:
        errors.append('Partition table offset must be sector aligned')
    end = table + 4096
    regions, apps, names = [], [], set()
    storage = nvs = False
    for row in csv.reader(path.read_text().splitlines()):
        if not row or not row[0].strip() or row[0].lstrip().startswith('#'):
            continue
        if len(row) < 5:
            errors.append(f'Malformed partition: {row}')
            continue
        key, kind, subtype, offset, size = (field.strip() for field in row[:5])
        if key in names:
            errors.append(f'Duplicate partition name: {key}')
        names.add(key)
        app = kind in ('app', '0', '0x00')
        data = kind in ('data', '1', '0x01')
        alignment = 65536 if app else 4096
        start = number(offset) if offset else ((end + alignment - 1) // alignment) * alignment
        length = number(size)
        end = start + length
        if start < table + 4096 or start % alignment or length <= 0 or length % 4096:
            errors.append(f'Invalid offset, alignment or size for {key}')
        if sizes and end > sizes[0] * 1024**2:
            errors.append(f'{key} exceeds Flash capacity')
        for a, b, other in regions:
            if a < end and start < b:
                errors.append(f'{key} overlaps {other}')
        regions.append((start, end, key))
        if app and subtype != 'test':
            apps.append(length)
        nvs |= data and subtype == 'nvs' and key == 'nvs'
        storage |= data and subtype in ('littlefs', '0x83') and key == label
    if not regions:
        errors.append('partition entries')
    if not apps:
        errors.append('Missing application partition')
    if not nvs:
        errors.append('Missing NVS partition named nvs')
    if not storage:
        errors.append(f'Missing data,littlefs partition for label {label!r}')
    return {'table': name, 'table_offset': table, 'min_app_bytes': min(apps, default=0), 'mount': mount, 'label': label,
            'flash_mb': sizes[0] if len(sizes) == 1 else None}

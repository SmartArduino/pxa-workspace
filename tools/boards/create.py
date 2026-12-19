"""Render the selected board starter without copying hardware from another board."""
from __future__ import annotations

import json
from pathlib import Path
import re
import shutil

from hardware import BUSES, TARGETS, TEMPLATES, inventory


def board_path(root: Path, name: str):
    if not re.fullmatch('[a-z][a-z0-9-]{1,47}', name):
        raise ValueError('Expected a 2..48 character board ID starting with a lowercase letter')
    path = root / 'firmware/boards' / name
    if path.is_symlink() or path.resolve() != path:
        raise ValueError(f'Board path cannot use symlinks: {path}')
    return path


def create(root, name, target, template='minimal', reference=None, layout=None):
    dest = board_path(root, name)
    templates = root / 'firmware/templates'
    if dest.exists():
        raise ValueError(f'{dest} already exists; use check or inspect')
    if target not in TARGETS or template not in TEMPLATES or layout not in (None, 'blank-16m'):
        raise ValueError('Unsupported target, template or layout')
    if template == 'mipi-dsi' and target != 'esp32p4':
        raise ValueError('mipi-dsi requires esp32p4')
    link = ''
    if reference:
        source = board_path(root, reference)
        if not (source / 'board.cmake').is_file():
            raise ValueError(f'Unknown reference board: {reference}')
        link = f'参阅[参考板 {reference}](../{reference}/)，按本板资料核实接线和时序。'
    replacements = {'BOARD': name, 'TARGET': target, 'CHIP': target.upper(),
                    'TEMPLATE': template, 'REFERENCE': link, 'BUS': BUSES.get(template, '')}
    files = {}
    variants = ['common']
    if template in BUSES:
        variants.append('managed-lcd')
    if template not in BUSES or template == 'spi-lcd':
        variants.append(template)
    for variant in variants:
        folder = templates / variant
        if not folder.is_dir():
            raise ValueError(f'Missing board templates: {folder}')
        for path in folder.rglob('*'):
            if not path.is_file():
                continue
            relative = path.relative_to(folder).as_posix()
            if relative == 'hardware.cc':
                relative = 'src/hardware.cc'
            text = path.read_text()
            for key, value in replacements.items():
                text = text.replace(f'@{key}@', value)
            files[relative] = text
    if layout:
        files['partitions.csv'] = (templates / 'blank-16m.csv').read_text()
        files['sdkconfig.defaults'] += 'CONFIG_ESPTOOLPY_FLASHSIZE_16MB=y\n'
    spec = inventory(name, target, template, reference, layout)
    files['board-port.json'] = json.dumps(spec, indent=2, ensure_ascii=False) + '\n'
    dest.mkdir(parents=True, exist_ok=False)
    try:
        for relative, value in files.items():
            path = dest / relative
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(value, encoding='utf-8')
    except Exception:
        shutil.rmtree(dest)
        raise
    return {'board': name, 'directory': str(dest), 'template': template,
            'target': target, 'buildable': False, 'hardware_tested': False,
            'next': f'Complete board-port.json, hardware.cc and storage, then run tools/board.sh check {name}'}

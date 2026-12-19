"""Inspect board sources without running board CMake, drivers or test scripts."""
from __future__ import annotations

from pathlib import Path
import re

from create import board_path
from hardware import TARGETS, load, validate
from partitions import check_layout, read_config

SOURCE = {'.c', '.cc', '.cpp', '.cxx'}
REQUIRED = ('initialize', 'display', 'display_profile')


def metadata(directory):
    path = directory / 'board.cmake'
    if not path.is_file():
        return {}
    # Only read literal declarations. A read-only check must not execute board code.
    return dict(re.findall(r'^\s*set\(\s*PXA_BOARD_([A-Z_]+)\s+"?([a-zA-Z0-9_-]+)"?\s*\)',
                           path.read_text(), re.MULTILINE))


def summary(directory):
    info = metadata(directory)
    # A carrier can supply its own suite or use its module's without a wrapper.
    owner = directory
    tests = sorted(p.name for p in (owner / 'tests').glob('test_*.sh'))
    component = info.get('COMPONENT')
    if not tests and component and component != directory.name:
        owner = board_path(directory.parents[2], component)
        tests = sorted(p.name for p in (owner / 'tests').glob('test_*.sh'))
    return {'board': directory.name, 'target': info.get('TARGET'),
            'component': component,
            'locks': sorted(p.stem[4:] for p in directory.glob('idf-*.lock')),
            'profiles': ['balanced'] + [p.stem for p in sorted((directory / 'tuning').glob('*.defaults'))],
            'tests': tests, 'test_board': owner.name}


def check_sources(roots, selected, result):
    implementations = []
    for folder in sorted(roots):
        for path in sorted((folder / 'src').rglob('*')):
            if path.suffix not in SOURCE or not path.is_file() or path.is_symlink():
                continue
            source = re.sub(r'//[^\n]*|/\*.*?\*/', '', path.read_text(errors='replace'), flags=re.S)
            if 'PXA_BOARD_BRINGUP_REQUIRED' in source:
                result['bringup_gates'].append(str(path))
            if path.name == 'hardware.cc' and (folder / 'board-port.json').is_file():
                for hook in ('InitializeBoard', 'StartBspDisplay', 'StartBoardPanel', 'StartBoardInput',
                             'StartBoardDisplay', 'BoardLock', 'BoardUnlock'):
                    if re.search(r'\b' + hook + r'\s*\(', source) and not re.search(
                            r'\b' + hook + r'\s*\([^)]*\)\s*\{', source):
                        result['warnings'].append(f'Verify BSP supplies {hook}()')
            for _ in re.finditer(r'\bpxa_board_selected\s*\(\s*(?:void)?\s*\)\s*\{', source):
                implementations.append(path)
                if folder != selected:
                    continue
                fields = set(re.findall(r'\.(\w+)\s*=\s*(?!\s*(?:nullptr|NULL|0)\b)', source))
                if 'struct_size' in fields:
                    for field in REQUIRED:
                        if field not in fields:
                            result['missing'].append(f'pxa_board_port_t.{field}')
                    if ('lock_display' in fields) != ('unlock_display' in fields):
                        result['missing'].append('lock_display and unlock_display must be supplied together')
                else:
                    result['warnings'].append('Check port initialization and callback lifetime manually')
    if not any(path.is_relative_to(selected) for path in implementations):
        result['missing'].append('pxa_board_selected() implementation')
    if len(implementations) > 1:
        result['errors'].append('Multiple pxa_board_selected() implementations in board sources')


def check_build(directory, result):
    cache = directory / 'CMakeCache.txt'
    image = directory / 'pxa_esp_platform.bin'
    if not cache.is_file() or not image.is_file() or not (directory / 'sdkconfig').is_file():
        result['errors'].append('Expected CMakeCache.txt, sdkconfig and pxa_esp_platform.bin in --build-dir')
        return
    settings = cache.read_text()
    profile = re.search(r'^PXA_BOARD_PROFILE:[^=]+=(.+)$', settings, re.M)
    if profile:
        result['build_profile'] = profile[1]
    if not re.search(r'^PXA_BOARD:[^=]+=' + re.escape(result['board']) + '$', settings, re.M):
        result['errors'].append('Build directory belongs to a different board')
    config = read_config([directory / 'sdkconfig'])
    if config.get('CONFIG_IDF_TARGET') != result['target']:
        result['errors'].append('Built IDF target does not match board.cmake')
    for key, field in (('CONFIG_PXA_STORAGE_PARTITION_LABEL', 'label'), ('CONFIG_PXA_MOUNT_POINT', 'mount')):
        if config.get(key) != result['storage'].get(field):
            result['errors'].append(f'{key} differs from board defaults')
    storage = result['storage']
    size_key = f"CONFIG_ESPTOOLPY_FLASHSIZE_{storage.get('flash_mb')}MB"
    if (config.get('CONFIG_PARTITION_TABLE_CUSTOM_FILENAME') != storage.get('table') or
            int(config.get('CONFIG_PARTITION_TABLE_OFFSET', '0x8000'), 0) != storage.get('table_offset') or
            config.get(size_key) != 'y' or config.get('CONFIG_PARTITION_TABLE_CUSTOM') != 'y'):
        result['errors'].append('Build selects another flash size or partition layout; inspect it separately')
        return
    lines = int(config.get('CONFIG_PXA_LCD_BUFFER_LINES', '0'))
    count = int(config.get('CONFIG_PXA_LCD_BUFFER_COUNT', '0'))
    width = result.get('display', {}).get('width')
    if lines and count and type(width) is int:
        result['draw_buffer_bytes'] = width * lines * count * 2
    size = image.stat().st_size
    free = result['storage'].get('min_app_bytes', 0) - size
    result['image_bytes'] = size
    result['min_app_free_bytes'] = free
    if size == 0 or free < 0:
        result['errors'].append('Empty image or image exceeds smallest application slot')
    elif free < (size + free) // 20:
        result['warnings'].append('Less than 5% of the smallest application slot is free')


def inspect(root: Path, name: str, build=None):
    directory = board_path(root, name)
    if not directory.is_dir():
        raise ValueError(f'Unknown board: {name}')
    result = dict(summary(directory), missing=[], errors=[], bringup_gates=[], unknown_hardware=[],
                  warnings=[], hardware_tested=False, build_command=['tools/firmware.sh', name, 'build'])
    errors, warnings = result['errors'], result['warnings']
    selected = board_path(root, result['component'] or name)
    if not result['component']:
        result['missing'].append('literal PXA_BOARD_COMPONENT declaration')
    if result['target'] not in TARGETS:
        errors.append('Expected literal PXA_BOARD_TARGET: ' + ', '.join(TARGETS))
    if selected != directory and metadata(selected).get('TARGET') != result['target']:
        errors.append('Shared component target differs from board target')
    for folder in sorted({directory, selected}):
        required = ['board.cmake', 'CMakeLists.txt', 'sdkconfig.defaults']
        if folder == selected:
            required += ['idf_component.yml', 'partitions.csv']
        for item in required:
            if not (folder / item).is_file():
                result['missing'].append(f'{folder.name}/{item}')
    check_sources({directory, selected}, selected, result)
    spec = None
    if (directory / 'board-port.json').exists():
        spec = load(directory / 'board-port.json')
        result['display'] = spec['display']
        result['template'] = spec.get('template')
        result['unknown_hardware'], issues = validate(spec, name, result['target'])
        errors.extend(issues)
    firmware = root / 'firmware'
    paths = [firmware / 'sdkconfig.defaults']
    # Match the literal include used by generated boards and shared BSPs.
    # Never execute CMake or follow a defaults path outside this firmware.
    metadata_file = directory / 'board.cmake'
    declaration = re.search(
        r'^\s*set\(\s*PXA_BOARD_SDKCONFIG_BASE\s+"\$\{CMAKE_CURRENT_LIST_DIR\}/([^"$;]+)"\s*\)',
        metadata_file.read_text() if metadata_file.is_file() else '', re.M)
    if declaration:
        base = (directory / declaration[1]).resolve()
        if not base.is_relative_to(firmware) or not base.is_file():
            errors.append('Check PXA_BOARD_SDKCONFIG_BASE in board.cmake. '
                          'The reference UI defaults are in firmware/sdkconfig.reference-ui.defaults')
        else:
            paths.append(base)
    elif selected != directory:
        paths.append(selected / 'sdkconfig.defaults')
    paths.append(directory / 'sdkconfig.defaults')
    config = read_config(paths)
    for key, value in config.items():
        if key.startswith('CONFIG_IDF_TARGET_ESP') and value == 'y' and key.removeprefix('CONFIG_IDF_TARGET_').lower() != result['target']:
            errors.append(f'{key} does not match PXA_BOARD_TARGET')
    if config.get('CONFIG_IDF_TARGET', result['target']) != result['target']:
        errors.append('CONFIG_IDF_TARGET does not match PXA_BOARD_TARGET')
    result['storage'] = check_layout(firmware, config, spec, errors, warnings)
    if build:
        check_build(Path(build), result)
    result['static_ready'] = not any(result[key] for key in
                                     ('missing', 'errors', 'bringup_gates', 'unknown_hardware'))
    return result

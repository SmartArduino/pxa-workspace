"""Human CLI and machine-readable entry for the PXA board agent."""
from __future__ import annotations

import argparse
import json
from pathlib import Path
import subprocess
import sys

from create import board_path, create
from hardware import TARGETS, TEMPLATES
from validate import inspect, summary

ROOT = Path(__file__).resolve().parents[2]


def parser():
    cli = argparse.ArgumentParser(prog='tools/board.sh', description='Create, inspect and validate PXA board ports')
    commands = cli.add_subparsers(dest='command', required=True)
    commands.add_parser('list', help='list local board profiles').add_argument('--json', action='store_true')
    new = commands.add_parser('new', help='create a board without guessing wiring or flash layout')
    new.add_argument('board')
    new.add_argument('--target', required=True, choices=TARGETS)
    new.add_argument('--template', choices=TEMPLATES, default='minimal')
    new.add_argument('--reference', help='link to a local board without inheriting its hardware')
    new.add_argument('--layout', choices=['blank-16m'], help='opt into a new 16 MiB, non-OTA layout')
    new.add_argument('--json', action='store_true')
    for command in ('inspect', 'check', 'test'):
        action = commands.add_parser(command, help={'inspect': 'show board facts and outstanding checks',
            'check': 'validate hardware inventory, board callbacks, partition layout and optional image',
            'test': 'run board or shared component host tests after preflight'}[command])
        action.add_argument('board')
        if command == 'test':
            action.add_argument('--suite', help='select a test_*.sh listed by inspect')
        else:
            action.add_argument('--json', action='store_true')
            action.add_argument('--build-dir', type=Path)
    commands.add_parser('benchmark', help='measure PXADB performance or compare saved captures')
    return cli


def show(result):
    for item in result if isinstance(result, list) else [result]:
        if 'directory' in item:
            print(item['directory'])
            print(item['next'])
            continue
        print(f"{item['board']}  {item['target']}  component={item['component']}  "
              f"profiles={','.join(item['profiles'])}  locks={','.join(item['locks']) or '-'}")
        if 'static_ready' not in item:
            continue
        owner = '' if item['test_board'] == item['board'] else f" (from {item['test_board']})"
        print(f'Host suites{owner}:', ', '.join(item['tests']) or 'none')
        if 'display' in item:
            print('Display:', json.dumps(item['display'], ensure_ascii=False))
        if 'build_profile' in item:
            print('Built profile:', item['build_profile'])
        if 'draw_buffer_bytes' in item:
            print('Draw buffers (RGB565):', item['draw_buffer_bytes'], 'bytes')
        print('Storage:', json.dumps(item['storage'], ensure_ascii=False))
        if 'image_bytes' in item:
            print(f"Image: {item['image_bytes']} bytes, smallest slot free: {item['min_app_free_bytes']} bytes")
        for key in ('missing', 'unknown_hardware', 'bringup_gates', 'errors', 'warnings'):
            for value in item[key]:
                print(f'  {key}: {value}')
        print('Static checks:', 'PASS' if item['static_ready'] else 'FAIL', '(hardware untested)')


def main():
    args = parser().parse_args()
    if args.command == 'list':
        result = [summary(p.parent) for p in sorted((ROOT / 'firmware/boards').glob('*/board.cmake'))]
    elif args.command == 'new':
        result = create(ROOT, args.board, args.target, args.template, args.reference, args.layout)
    else:
        result = inspect(ROOT, args.board, getattr(args, 'build_dir', None))
    if getattr(args, 'json', False):
        print(json.dumps(result, ensure_ascii=False, indent=2))
    else:
        show(result)
    if args.command in ('check', 'test') and not result['static_ready']:
        return 1
    if args.command == 'test':
        suites = result['tests']
        if args.suite:
            if args.suite not in suites:
                raise ValueError('Select a test suite listed by inspect')
            suites = [args.suite]
        elif 'test_host.sh' in suites:
            suites = ['test_host.sh']
        if not suites:
            raise ValueError('No host test suite for this board')
        for suite in suites:
            path = board_path(ROOT, result['test_board']) / 'tests' / suite
            if path.resolve() != path:
                raise ValueError('Host test path cannot use symlinks')
            subprocess.run(['bash', str(path)], cwd=ROOT, check=True)
    return 0


if __name__ == '__main__':
    try:
        sys.exit(main())
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        sys.exit(f'board: {error}')

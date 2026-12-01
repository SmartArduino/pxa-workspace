#!/usr/bin/env python3
"""Materialize Core's WAMR patch series from an immutable Host SDK archive.

CMake verifies the SDK against the product's external lock before invoking
this tool. No Git metadata is required or added to the SDK source tree.
"""
from __future__ import annotations

import argparse
import importlib.util
import json
from pathlib import Path
import sys

sys.dont_write_bytecode = True  # Imports must not add files to the immutable SDK.
from pxa_host_sdk import verify


def prepare(root: Path, source: Path, output: Path,
            metadata: Path, series: Path | None = None,
            profile: str | None = None) -> list[Path]:
    root, source, output, metadata = (
        p.resolve() for p in (root, source, output, metadata))
    series = series.resolve() if series else None
    system = root / 'deps/pxa-system'
    allowed_series = {system / 'platforms/esp-idf/wamr/patches/series',
                      system / 'tools/wamr/patches/series'}
    if source != system / 'wamr' or metadata != system / 'config/wamr.json' or \
            (profile is None and series not in allowed_series) or \
            (profile is not None and profile not in ('runtime', 'esp-idf')):
        raise ValueError('Overlay input must come from the verified Host SDK')
    if output.is_relative_to(root) or root.is_relative_to(output):
        raise ValueError('WAMR overlay must be outside the immutable SDK')
    manifest = verify(root)
    pin = json.loads(metadata.read_text())['commit']
    if manifest['sources']['wamr'] != pin:
        raise ValueError('Host SDK WAMR pin differs from Core metadata')
    spec = importlib.util.spec_from_file_location(
        'pxa_core_overlay', system / 'tools/wamr/prepare_overlay.py')
    core = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = core  # dataclasses resolves the defining module.
    spec.loader.exec_module(core)
    if profile is not None:
        core.materialize(source, output, metadata, profile)
        verify(root)
        return []
    if hasattr(core, 'prepare_files'):
        return core.prepare_files(source, output, metadata, series)
    # Older, already exported SDKs used patch overlays without a PXA base patch.
    from pathlib import PurePosixPath
    import shutil
    names = [line.strip() for line in series.read_text().splitlines()
             if line.strip() and not line.lstrip().startswith('#')]
    if not names:
        raise ValueError('WAMR patch series is empty')
    staged = {}
    for name in names:
        relative = PurePosixPath(name)
        if relative.is_absolute() or '..' in relative.parts:
            raise ValueError('Unsafe patch series entry')
        patch = series.parent / relative
        for file_patch in core.parse_patch(patch):
            path = file_patch.path
            if path not in staged:
                staged[path] = (source / path).read_text().splitlines(keepends=True)
            staged[path] = core.apply_hunks(staged[path], file_patch.hunks, f'{name}:{path}')
    # Validate again before replacing any prior build output. Source files
    # remain untouched, and failed validation preserves the prior overlay.
    verify(root)
    if output.exists():
        shutil.rmtree(output)
    written = []
    for path, lines in staged.items():
        destination = output / path
        destination.parent.mkdir(parents=True, exist_ok=True)
        destination.write_text(''.join(lines))
        written.append(destination)
    return written


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--source', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--metadata', type=Path, required=True)
    parser.add_argument('--series', type=Path)
    parser.add_argument('--profile', choices=('runtime', 'esp-idf'))
    args = parser.parse_args()
    try:
        written = prepare(Path(__file__).resolve().parents[2], args.source,
                          args.output, args.metadata, args.series, args.profile)
    except (OSError, ValueError, KeyError, RuntimeError) as error:
        print(f'PXA Host SDK WAMR overlay: {error}', file=sys.stderr)
        return 1
    print(f'Prepared verified archive WAMR at {args.output}'
          + (f' ({len(written)} patched files)' if not args.profile else ''))
    return 0


if __name__ == '__main__':
    raise SystemExit(main())

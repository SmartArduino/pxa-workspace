#!/usr/bin/env python3
"""Collect freestanding GameRender profiles over a local PXADB connection."""
import argparse
import base64
import hashlib
import json
from pathlib import Path
import re
import struct
import sys
import tempfile
import time
import zlib

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'pxadb'))
import pxadb


def profile_names(build):
    names = {}
    for entry in json.loads((build / 'compile_commands.json').read_text()):
        if '-fprofile-info-section=.pxa_gcov' not in entry['command']:
            continue
        source = Path(entry['file']).name
        output = Path(entry['output'])
        if not output.is_absolute():
            output = Path(entry['directory']) / output
        relative = output.resolve().relative_to(build).with_suffix('.gcda')
        filename = relative.as_posix().replace('/', '#')
        if source in names or not filename.endswith('#' + source + '.gcda'):
            raise ValueError(f'ambiguous profile object for {source}')
        names[source] = filename
    if 'raster.c' not in names:
        raise ValueError('not a GameRender PGO generation build')
    return names


def has_arc_counts(data):
    if len(data) < 24 or data[:8] != b'adcg*26B':
        raise ValueError('expected a little-endian ESP GCC 16.2 profile')
    offset = 16
    trained = False
    while offset + 4 <= len(data):
        tag, = struct.unpack_from('<I', data, offset)
        if not tag and offset + 4 == len(data):
            return trained
        if not tag or offset + 8 > len(data):
            break
        length, = struct.unpack_from('<i', data, offset + 4)
        offset += 8
        if tag == 0x01A10000:
            if length % 8:
                raise ValueError('invalid gcda arc record')
            if length > 0 and any(data[offset:offset + length]):
                trained = True
        offset += max(length, 0)
    raise ValueError('truncated or malformed gcda records')


def decode_profiles(frames, names):
    if not frames or frames[-1].kind != 'OK' or frames[-1].payload != 'gcda':
        raise ValueError('missing profile completion')
    profiles = {}
    source = None
    for frame in frames[:-1]:
        if frame.kind == 'META' and source is None:
            source = frame.payload.removesuffix('.gcda')
            if frame.payload != source + '.gcda' or source not in names or source in profiles:
                raise ValueError(f'unexpected or duplicate profile: {frame.payload}')
            data = bytearray()
        elif frame.kind == 'DATA' and source is not None:
            offset, encoded = frame.payload.split('\t', 1)
            block = base64.b64decode(encoded, validate=True)
            if offset != str(len(data)) or not 0 < len(block) <= 384:
                raise ValueError(f'invalid profile chunk for {source}')
            data.extend(block)
        elif frame.kind == 'FILEEND' and source is not None:
            if frame.payload != f'{len(data)}\t{zlib.crc32(data):08x}':
                raise ValueError(f'profile size or CRC mismatch for {source}')
            if not has_arc_counts(data) and source == 'raster.c':
                raise ValueError('no raster training data; run a game first')
            profiles[source] = data
            source = None
        else:
            raise ValueError(f'unexpected profile frame: {frame.kind}')
    if source is not None or profiles.keys() != names.keys():
        raise ValueError('incomplete profile set')
    return profiles


def verify_build(build, info):
    if info.get('elf_sha256') != pxadb.file_sha256(build / 'pxa_esp_platform.elf'):
        raise ValueError('device is not running this training ELF')
    if (build / 'pxa-pgo').exists():
        raise FileExistsError('move the previous pxa-pgo directory before retraining')
    profile_id = (build / 'pxa-pgo.id').read_text().strip()
    if not re.fullmatch('[0-9a-f]{64}', profile_id):
        raise ValueError('invalid training build fingerprint')
    return profile_id, profile_names(build)


def save_profile(build, info, frames):
    profile_id, names = verify_build(build, info)
    profiles = decode_profiles(frames, names)
    manifest = {key: info[key] for key in ('board', 'serial', 'elf_sha256')}
    manifest.update(profile_id=profile_id, files={})
    with tempfile.TemporaryDirectory(dir=build) as temp:
        staging = Path(temp)
        for source, data in profiles.items():
            (staging / names[source]).write_bytes(data)
            manifest['files'][source] = dict(name=names[source], sha256=hashlib.sha256(data).hexdigest())
        (staging / 'manifest.json').write_text(json.dumps(manifest, indent=2) + '\n')
        staging.rename(build / 'pxa-pgo')
    print(f"Saved {len(profiles)} profiles for {info['board']} to {build / 'pxa-pgo'}")


def collect(client, build, expected_serial):
    info = pxadb.info_properties(client.request('INFO')[-1].payload)
    if info.get('serial') != expected_serial:
        raise RuntimeError('wrong device')
    verify_build(build, info)
    if any(frame.kind == 'PKG' and 'active=1' in frame.payload for frame in client.request('PACKAGES')):
        raise RuntimeError('stop running applications before exporting render counters')
    save_profile(build, info, client.request('PERF PGO', timeout=60))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--port', required=True)
    parser.add_argument('--baud', type=int, default=2000000)
    parser.add_argument('--build', required=True, type=Path)
    parser.add_argument('--expected-serial', required=True)
    args = parser.parse_args()
    build = args.build.resolve()
    with pxadb.open_client(args.port, 20, baudrate=args.baud) as client:
        for attempt in range(30):
            info = pxadb.info_properties(client.request('INFO')[-1].payload)
            if info.get('serial') != args.expected_serial:
                raise RuntimeError('wrong device')
            if info.get('pxa') == 'ready':
                break
            time.sleep(.5)
        else:
            raise RuntimeError('PXA did not become ready')
        verify_build(build, info)
        input('Play representative scenes, close the game, then press Enter to export: ')
        client.hello()
        collect(client, build, args.expected_serial)


if __name__ == '__main__':
    main()

import importlib.util
import json
import os
import shutil
from pathlib import Path
from types import SimpleNamespace
import unittest
from unittest.mock import patch
import hashlib
import struct
import subprocess
import tempfile
import zipfile

spec = importlib.util.spec_from_file_location('firmware_release', Path(__file__).with_name('build_firmware_release.py'))
release = importlib.util.module_from_spec(spec)
spec.loader.exec_module(release)


class FirmwareLayout(unittest.TestCase):
    def test_maintained_gamekit_replaces_retired_revisions(self):
        self.assertIn('doit-gamekit-2', release.BOARDS)
        for board in ('doit-gamekit', 'doit-gamekit-1'):
            with self.subTest(board=board):
                self.assertNotIn(board, release.BOARDS)
                self.assertFalse((release.ROOT / 'firmware/boards' / board).exists())
                for directory in ('factory/profiles', 'simulator/profiles'):
                    self.assertFalse((release.ROOT / directory / f'{board}.toml').exists())

    def test_patch_firmware_uses_its_declared_older_store_snapshot(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            (root / 'VERSION').write_text('0.11.1\n')
            header = root / 'pxa_store_host_profile.h'
            header.write_text('\n'.join(f'return "esp32-{target}-pxa-0.11.0";'
                                        for target in ('s3', 's31', 'p4')))
            self.assertEqual(release.store_profile_release(header), '0.11.0')

    def test_missing_duplicate_or_different_store_snapshots_fail_closed(self):
        with tempfile.TemporaryDirectory() as folder:
            header = Path(folder) / 'profile.h'
            for profiles in [[], [('s3', '0.11.0'), ('s31', '0.11.0')],
                             [('s3', '0.11.0'), ('s31', '0.11.0'), ('s31', '0.11.0')],
                             [('s3', '0.11.0'), ('s31', '0.11.0'), ('p4', '0.11.1')]]:
                with self.subTest(profiles=profiles):
                    header.write_text('\n'.join(f'return "esp32-{target}-pxa-{version}";'
                                                for target, version in profiles))
                    with self.assertRaisesRegex(ValueError, 'common Store capability snapshot'):
                        release.store_profile_release(header)

    def test_factory_tree_is_bound_to_container_inventory_and_version(self):
        def tlv(tag, data):
            return struct.pack('<HH', tag, len(data)) + data
        with tempfile.TemporaryDirectory() as folder:
            package = Path(folder) / 'pxa-store'
            package.mkdir()
            content = b'compiled-store'
            (package / 'code.aot').write_bytes(content)
            body = tlv(2, b'pxa-store') + tlv(3, b'0.9.3') + tlv(9, struct.pack('<Q', 33))
            body += tlv(17, tlv(1, b'code.aot') + tlv(2, struct.pack('<Q', len(content)))
                        + tlv(3, hashlib.sha256(content).digest()))
            manifest = b'PXAM' + struct.pack('<HHI', 0, 8, len(body)) + body
            (package / 'manifest.pxm').write_bytes(manifest)
            signature = b'signature'
            (package / 'signature.pxs').write_bytes(signature)
            header = bytearray(64)
            header[:4] = b'PXAC'
            struct.pack_into('<H', header, 6, 2)
            struct.pack_into('<II', header, 16, len(manifest), len(signature))
            container = package.with_suffix('.pxa')
            container.write_bytes(header + manifest + signature)
            self.assertEqual(release.store_identity(package, container)['version'], '0.9.3')
            self.assertEqual(release.store_identity(package, container)['release_sequence'], 33)
            (package / 'code.aot').write_bytes(b'changed')
            with self.assertRaisesRegex(ValueError, 'signed inventory'):
                release.store_identity(package, container)
            (package / 'code.aot').write_bytes(content)
            (package / 'extra').write_bytes(b'unlisted')
            with self.assertRaisesRegex(ValueError, 'unlisted'):
                release.store_identity(package, container)
            (package / 'extra').unlink()
            (package / 'signature.pxs').write_bytes(b'wrongsign')
            with self.assertRaisesRegex(ValueError, 'differs from container'):
                release.store_identity(package, container)

    def test_factory_parameters_match_board_mounts(self):
        for name in release.BOARDS:
            board = release.ROOT / 'firmware/boards' / name
            self.assertEqual(release.config(board, 'CONFIG_LITTLEFS_OBJ_NAME_LEN', ''), '192')
            self.assertEqual(release.config(board, 'CONFIG_PXA_BUILTIN_PACKAGE_ROOT', ''), 'system/pxa/factory')

    def test_s3_nimble_notices_include_selected_vendor_and_host_dependencies(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / 'config').mkdir()
            (root / 'config/sdkconfig.json').write_text(json.dumps(dict(
                BT_ENABLED=True, BT_NIMBLE_ENABLED=True, ESP_COEX_SW_COEXIST_ENABLE=True)))
            idf = root / 'idf'
            controller = idf / 'components/bt/controller/lib_esp32c3_family'
            nimble = idf / 'components/bt/host/nimble/nimble'
            coexist = idf / 'components/esp_coex/lib'
            tinycrypt = idf / 'components/bt/common/tinycrypt'
            queue = nimble / 'porting/nimble/include/os/queue.h'
            docs = [idf / 'LICENSE', controller / 'README.md', controller / 'LICENSE', nimble / 'NOTICE',
                    nimble / 'LICENSE', coexist / 'README.md', coexist / 'LICENSE', tinycrypt / 'LICENSE', queue]
            for path in docs:
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(f'/* Copyright fixture {path.relative_to(idf)} */')
            source = tinycrypt / 'aes.c'
            # IDF adds its SPDX header before upstream TinyCrypt's BSD grant.
            source.write_text('/* SPDX-FileCopyrightText: vendor */\n\n'
                              '/* Copyright upstream contributor.\n * Redistribution granted. */\n'
                              '// Copyright port maintainer\n// Redistribution conditions for the port.\nint a;')
            for sources in [[], [dict(file=str(source))]]:
                (root / 'compile_commands.json').write_text(json.dumps(sources))
                notices = release.bluetooth_notices(root, idf, 'esp32s3')
                for path in docs:
                    self.assertEqual(path.read_text() in notices, path.parent != tinycrypt or bool(sources))
                for header in ('SPDX-FileCopyrightText: vendor', 'Redistribution granted.',
                               'Redistribution conditions for the port.'):
                    self.assertEqual(header in notices, bool(sources))

    def test_units_and_hex(self):
        for value, expected in [('16MB', 16 << 20), ('32MB', 32 << 20), ('0x410000', 0x410000), ('4096', 4096)]:
            self.assertEqual(release.byte_size(value), expected)
        for value in ['16Mb', '-1', '', '0xgg']:
            with self.assertRaises(ValueError):
                release.byte_size(value)

    def test_espp4_a_bluetooth_notices_use_the_sdio_vendor_license(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / 'config').mkdir()
            config = root / 'config/sdkconfig.json'
            config.write_text(json.dumps(dict(BT_ENABLED=True, P4_WIRELESS=True, BT_NIMBLE_ENABLED=True)))
            (root / 'compile_commands.json').write_text('[]')
            idf = root / 'idf'
            nimble = idf / 'components/bt/host/nimble/nimble'
            queue = nimble / 'porting/nimble/include/os/queue.h'
            queue.parent.mkdir(parents=True)
            for path in (idf / 'LICENSE', nimble / 'LICENSE', nimble / 'NOTICE', queue):
                path.write_text(f'/* Copyright fixture {path.name} */')
            vendor = release.ROOT / 'firmware/boards/espp4-a/vendor/p4_wireless/LICENSE'
            self.assertIn(vendor.read_text().strip(), release.bluetooth_notices(root, idf, 'esp32p4'))
            config.write_text(json.dumps(dict(BT_ENABLED=False, P4_WIRELESS=True)))
            self.assertEqual(release.bluetooth_notices(root, idf, 'esp32p4'), '')

    def test_overlap_and_capacity(self):
        def region(offset, size):
            return dict(file='image.bin', offset=offset, size=size)
        release.validate_regions([region(0, 8192), region(8192, 4096)], 16384)
        for rows in [[region(0, 8193), region(8192, 4096)], [region(12000, 8192)], [region(0, 0)]]:
            with self.assertRaises(ValueError):
                release.validate_regions(rows, 16384)


class GameKitProvisioning(unittest.TestCase):
    board = 'doit-gamekit-2'
    board_dir = release.ROOT / 'firmware/boards' / board

    def test_partition_image_uses_selected_board_layout(self):
        with tempfile.TemporaryDirectory() as tmp:
            probe = Path(tmp) / 'littlefs'
            probe.write_text('#!/bin/sh\nprintf "%s\\n" "$@" > "$3"\n')
            probe.chmod(0o755)
            image = Path(tmp) / 'data.bin'
            for override, offset, size in [(None, '0x510000', 0xaf0000),
                                           ('partitions-large-app.csv', '0x700000', 0x900000)]:
                with self.subTest(layout=override):
                    env = {key: value for key, value in os.environ.items() if not key.startswith('PXA_')}
                    env.update(PXA_LITTLEFS_PYTHON=str(probe), TMPDIR=tmp)
                    if override:
                        env['PXA_PARTITION_TABLE'] = str(self.board_dir / override)
                    result = subprocess.run(['bash', release.ROOT / 'tools/pxa/build_partition_image.sh',
                                             '--output', image, self.board], env=env, check=True,
                                            capture_output=True, text=True)
                    self.assertIn(f'Flash offset: {offset}\n', result.stdout)
                    self.assertIn(f'--fs-size={size}', image.read_text().splitlines())

    def test_release_follows_flasher_table_and_embeds_only_enabled_bluetooth_notices(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            args = SimpleNamespace(build_root=root, output=root / 'out', packages=root / 'packages',
                                   skip_build=True, store_host_profile_release='test',
                                   idf_python='idf-python', littlefs_python='littlefs')
            build = root / self.board
            idf = root / 'idf'
            (build / 'config').mkdir(parents=True)
            (build / 'project_description.json').write_text(json.dumps(dict(project_version='1', idf_path=str(idf))))
            app = 'pxa_esp_platform.bin'
            (build / app).write_bytes(b'X-PXA-Host-Profile\0esp32-s31-pxa-test\0')
            table = build / 'selected-table.bin'
            (build / 'flasher_args.json').write_text(json.dumps({
                'flash_settings': dict(flash_size='16MB', flash_mode='dio', flash_freq='80m'),
                'extra_esptool_args': dict(chip='esp32s31'), 'partition-table': dict(file=table.name),
                'flash_files': {'0x8000': table.name, '0x10000': app},
                'app': dict(offset='0x10000'), 'bootloader': dict(file='bootloader.bin')}))
            package = args.packages / 'esp32s31/pxa-store'
            package.mkdir(parents=True)
            for path in [package / 'manifest.pxm', package / 'signature.pxs', package.with_suffix('.pxa')]:
                path.touch()
            controller = Path('components/bt/controller/lib_esp32s31/esp32s31-bt-lib')
            documents = [Path('LICENSE'), controller / 'LICENSE', controller / 'NOTICE', controller / 'README.md']
            for relative in documents:
                path = idf / relative
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(f'Fixture text for {relative}\n')
            host = idf / 'components/bt/host/bluedroid/compiled.c'
            host.parent.mkdir(parents=True)
            host.write_text('/* Copyright compiled host */\nint a;')
            host.with_name('unused.c').write_text('/* Copyright unused host */\nint b;')
            (build / 'compile_commands.json').write_text(json.dumps([dict(file=str(host))]))

            def check_output(command, **kwargs):
                if command[0] == 'git':
                    return 'fixture commit'
                self.assertEqual(command, [args.idf_python, str(idf / 'components/partition_table/gen_esp32part.py'),
                                           '--quiet', str(table)])
                return table.read_text()  # Stand-in for IDF decoding the selected binary.

            def run_tool(command, **kwargs):
                if command[0] == args.littlefs_python:
                    # Preserve the staged tree across the release tool's
                    # separate create and merged-image readback phases.
                    staged = root / "littlefs-fixture"
                    if command[1] == 'extract':
                        self.assertEqual(release.sha(Path(command[2])), release.sha(root / 'created.bin'))
                        shutil.copytree(staged, command[3])
                        return
                    self.assertEqual(command[1], 'create')
                    shutil.copytree(command[2], staged)
                    notice = Path(command[2]) / 'system/licenses/bluetooth.txt'
                    with Path(command[3]).open('wb') as image:
                        image.write(notice.read_bytes() if notice.exists() else b'')
                        image.truncate(int(command[4].split('=')[1]))
                    shutil.copyfile(command[3], root / 'created.bin')
                    return
                self.assertIn('merge-bin', command)
                regions = command[command.index('--fill-flash-size') + 2:]
                with Path(command[command.index('-o') + 1]).open('wb') as merged:
                    merged.truncate(16 << 20)
                    for offset, filename in zip(regions[::2], regions[1::2]):
                        merged.seek(int(offset, 0))
                        merged.write(Path(filename).read_bytes())

            with patch.object(release, 'store_identity', return_value=dict(version='1', release_sequence=1)), \
                    patch.object(release.subprocess, 'check_output', side_effect=check_output), \
                    patch.object(release.subprocess, 'run', side_effect=run_tool):
                for enabled, layout, offset, size in [(True, 'partitions-large-app.csv', 0x700000, 0x900000),
                                                      (False, 'partitions.csv', 0x510000, 0xaf0000)]:
                    with self.subTest(bluetooth=enabled):
                        if (root / "littlefs-fixture").exists():
                            shutil.rmtree(root / "littlefs-fixture")
                        table.write_bytes((self.board_dir / layout).read_bytes())
                        (build / 'config/sdkconfig.json').write_text(json.dumps(dict(BT_ENABLED=enabled)))
                        record = release.build_board(args, self.board, '1')
                        data = next(row for row in record['regions'] if row['file'] == 'pxa-data.bin')
                        self.assertEqual((data['offset'], data['size']), (offset, size))
                        sidecar = args.output / f'pxa-firmware-1-{self.board}-bluetooth-notices.txt'
                        with zipfile.ZipFile(args.output / record['archive']['file']) as archive:
                            self.assertEqual('BLUETOOTH-NOTICES.txt' in archive.namelist(), enabled)
                            self.assertEqual(sidecar.is_file(), enabled)
                            self.assertEqual('bluetooth_notices' in record, enabled)
                            with archive.open('pxa-data.bin') as image:
                                if enabled:
                                    notices = sidecar.read_bytes()
                                    for relative in documents:
                                        self.assertIn((idf / relative).read_bytes().strip(), notices)
                                    self.assertIn(b'Copyright compiled host', notices)
                                    self.assertNotIn(b'Copyright unused host', notices)
                                    self.assertEqual(archive.read('BLUETOOTH-NOTICES.txt'), notices)
                                    self.assertEqual(image.read(len(notices)), notices)
                                    self.assertEqual(record['bluetooth_notices']['sha256'], release.sha(sidecar))
                                else:
                                    self.assertEqual(image.read(1), b'\0')


if __name__ == '__main__':
    unittest.main()

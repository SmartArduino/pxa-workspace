#!/usr/bin/env python3
"""Build full board images using the exact signed Store shipped in a release.

Never opens a device. Merged images are for initial provisioning; application
images are also included for updates that preserve the existing data partition.
"""
from __future__ import annotations

import argparse
import csv
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import zipfile

ROOT = Path(__file__).resolve().parents[1]
BOARDS = ('pai-touch', 'esp-mosaico', 'esp32s31-korvo-1', 'sensecap-watcher', 'doit-gamekit-2', 'doit-esp32s31-devkit', 'espp4-a',
          'm5stack-tab5', 'lilygo-t-deck')


def store_identity(package: Path, container: Path) -> dict:
    """Bind factory identity/files to the already verified canonical package.

    Release preparation verifies signatures before invoking this tool. Check
    that the expanded factory tree has not diverged from its signed inventory.
    """
    sys.path.insert(0, str(ROOT / 'deps/pxa-system/tools/package'))
    from build_pxa_container import manifest_files, records
    if any(p.is_symlink() for p in package.rglob('*')):
        raise ValueError('Factory package contains symlinks')
    manifest = (package / 'manifest.pxm').read_bytes()
    signature = (package / 'signature.pxs').read_bytes()
    with container.open('rb') as source:
        header = source.read(64)
        if len(header) != 64 or header[:4] != b'PXAC' or struct.unpack_from('<H', header, 6)[0] != 2:
            raise ValueError('Factory Store requires Container 0.2')
        manifest_bytes, signature_bytes = struct.unpack_from('<II', header, 16)
        if manifest_bytes != len(manifest) or signature_bytes != len(signature):
            raise ValueError('Factory Store metadata size differs from container')
        if source.read(manifest_bytes) != manifest or source.read(signature_bytes) != signature:
            raise ValueError('Factory Store metadata differs from container')
    expected = {'manifest.pxm', 'signature.pxs'}
    for name, size, digest in manifest_files(manifest):
        if Path(name).is_absolute() or '..' in Path(name).parts:
            raise ValueError('Invalid factory package path')
        path = package / name
        if path.is_symlink() or not path.is_file() or path.stat().st_size != size or sha(path) != digest.hex():
            raise ValueError(f'Factory Store file differs from signed inventory: {name}')
        expected.add(name)
    if {p.relative_to(package).as_posix() for p in package.rglob('*') if p.is_file()} != expected:
        raise ValueError('Factory Store contains unlisted files')
    fields = dict(records(manifest[12:]))
    if fields[2] != b'pxa-store':
        raise ValueError('Factory package is not pxa-store')
    return dict(version=fields[3].decode('ascii'), release_sequence=struct.unpack('<Q', fields[9])[0],
                manifest_sha256=hashlib.sha256(manifest).hexdigest())


def sha(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open('rb') as stream:
        while chunk := stream.read(1024 * 1024):
            digest.update(chunk)
    return digest.hexdigest()


def byte_size(value: str) -> int:
    match = re.fullmatch(r'(0x[0-9a-fA-F]+|[0-9]+)([KMG]B?)?', value.strip())
    if not match:
        raise ValueError(f'Invalid size: {value}')
    return int(match[1], 0 if match[1].startswith('0x') else 10) * (
        1024 ** ('KMG'.index(match[2][0]) + 1) if match[2] else 1)


def validate_regions(regions: list[dict], flash_bytes: int) -> None:
    end = 0
    for region in sorted(regions, key=lambda row: row['offset']):
        if region['offset'] < end or region['size'] <= 0:
            raise ValueError(f'Overlapping or empty flash region: {region["file"]}')
        end = region['offset'] + region['size']
        if end > flash_bytes:
            raise ValueError(f'Flash region exceeds capacity: {region["file"]}')


def config(board: Path, name: str, default: str) -> str:
    for path in (board / 'sdkconfig.defaults', ROOT / 'firmware/sdkconfig.defaults'):
        match = re.search(rf'^{re.escape(name)}=(?:"([^"\n]*)"|([^\r\n]*))$', path.read_text(), re.M)
        if match:
            return match[1] if match[1] is not None else match[2]
    return default


def bluetooth_notices(build: Path, idf: Path, chip: str) -> str:
    config_values = json.loads((build / 'config/sdkconfig.json').read_text())
    p4_wireless = chip == 'esp32p4' and config_values.get('P4_WIRELESS')
    if not config_values.get('BT_ENABLED') or (chip not in ('esp32s3', 'esp32s31') and not p4_wireless):
        return ''
    bt = idf / 'components/bt'
    documents = [idf / 'LICENSE']
    controller = (bt / 'controller/lib_esp32c3_family' if chip == 'esp32s3' else
                  bt / 'controller/lib_esp32s31/esp32s31-bt-lib')
    if not p4_wireless:
        documents.extend([controller / 'LICENSE', controller / 'README.md'])
    if chip == 'esp32s31':
        documents.append(controller / 'NOTICE')
    if config_values.get('ESP_COEX_SW_COEXIST_ENABLE'):
        coexist = idf / 'components/esp_coex/lib'
        documents.extend([coexist / 'LICENSE', coexist / 'README.md'])
    headers = set()
    if config_values.get('BT_NIMBLE_ENABLED'):
        nimble = bt / 'host/nimble/nimble'
        documents.extend([nimble / 'LICENSE', nimble / 'NOTICE'])
        headers.add(nimble / 'porting/nimble/include/os/queue.h')
    compiled = json.loads((build / 'compile_commands.json').read_text())
    for entry in compiled:
        source = Path(entry['file'])
        if source.is_relative_to(bt):
            headers.add(source)
    if any(path.is_relative_to(bt / 'common/tinycrypt') for path in headers):
        documents.append(bt / 'common/tinycrypt/LICENSE')
    sections = [f'{path.relative_to(idf)}\n\n{path.read_text().strip()}' for path in documents]
    if p4_wireless:
        vendor_license = Path('firmware/boards/espp4-a/vendor/p4_wireless/LICENSE')
        sections.append(f'{vendor_license}\n\n{(ROOT / vendor_license).read_text().strip()}')
    # Keep original host-source notices, including the FreeBSD mbuf grant.
    seen = set()
    header_comment = re.compile(r'\s*(/\*.*?\*/|//[^\n]*(?:\n[ \t]*//[^\n]*)*)', re.S)
    for path in sorted(headers):
        source = path.read_text(errors='replace')
        offset = 0
        while comment := header_comment.match(source, offset):
            offset = comment.end()
            notice = comment[1]
            if notice not in seen and re.search(r'copyright|license', notice, re.I):
                sections.append(f'{path.relative_to(idf)}\n\n{notice}')
                seen.add(notice)
    return '\n\n'.join(sections) + '\n'


def store_profile_release(header: Path) -> str:
    """Read the capability snapshot advertised by these firmware sources.

    A firmware patch need not change Store compatibility. Refuse ambiguous or
    incomplete declarations instead of deriving compatibility from VERSION.
    """
    profiles = re.findall(r'return\s+"esp32-(s3|s31|p4)-pxa-([0-9A-Za-z][0-9A-Za-z.+-]*)"\s*;',
                          header.read_text())
    if (len(profiles) != 3 or {target for target, _ in profiles} != {'s3', 's31', 'p4'} or
            len({version for _, version in profiles}) != 1):
        raise ValueError('Expected one common Store capability snapshot for S3, S31 and P4')
    return profiles[0][1]


def build_board(args, name: str, version: str) -> dict:
    if not args.skip_build:
        # Release GameKit 2 images use the large layout. Keep ordinary developer
        # builds on their selected partition table and reject stale sdkconfig.
        board_flags = {
            'doit-gamekit-2': ['-DPXA_GAMEKIT2_LARGE_APP=ON', '-DPXA_BLUETOOTH_DISCOVERY=ON',
                              '-DPXA_ESP_OPENH264_DECODE_MODE=MAX_SPEED'],
            # The Tab5 release uses the in-tree decoder and needs no local checkout.
            'm5stack-tab5': ['-DPXA_H264_DECODER=generic'],
        }.get(name, [])
        subprocess.run(['bash', str(ROOT / 'tools/firmware.sh'), name, 'build', *board_flags], check=True,
                       env={**os.environ, 'PXA_FIRMWARE_BUILD_ROOT': str(args.build_root)})
    board = ROOT / 'firmware/boards' / name
    build = args.build_root / name
    flash = json.loads((build / 'flasher_args.json').read_text())
    description = json.loads((build / 'project_description.json').read_text())
    if description['project_version'] != version:
        raise ValueError(f'Firmware build version differs from release: {name}')
    chip = flash['extra_esptool_args']['chip']
    if chip not in ('esp32s3', 'esp32s31', 'esp32p4'):
        raise ValueError(f'Unsupported firmware CPU: {chip}')
    # Firmware version alone cannot prove that discovery advertises the right
    # capability snapshot. Fail before packaging an obsolete or absent profile.
    platform = {'esp32s3': 'esp32-s3', 'esp32s31': 'esp32-s31', 'esp32p4': 'esp32-p4'}[chip]
    profile = f'{platform}-pxa-{args.store_host_profile_release}'
    application = (build / 'pxa_esp_platform.bin').read_bytes()
    if b'X-PXA-Host-Profile\0' not in application or profile.encode() + b'\0' not in application:
        raise ValueError(f'Firmware Store profile is absent or stale: {name}, expected {profile}')
    target = chip
    package = args.packages / target / 'pxa-store'
    container = package.with_suffix('.pxa')
    if not container.is_file() or not all((package / p).is_file() for p in ('manifest.pxm', 'signature.pxs')):
        raise ValueError(f'Missing canonical signed Store package: {package}')
    store = store_identity(package, container)
    destination = args.output / name
    destination.mkdir(parents=True, exist_ok=True)
    settings = flash['flash_settings']
    capacity = byte_size(settings['flash_size'])
    label = config(board, 'CONFIG_PXA_STORAGE_PARTITION_LABEL', 'assets')
    package_root = Path(config(board, 'CONFIG_PXA_BUILTIN_PACKAGE_ROOT', 'system/pxa/builtin'))
    if package_root.is_absolute() or '..' in package_root.parts:
        raise ValueError('Invalid factory package root')
    # Provision LittleFS at the location the built firmware actually uses.
    partition_csv = subprocess.check_output([
        str(args.idf_python), str(Path(description['idf_path']) /
                                  'components/partition_table/gen_esp32part.py'),
        '--quiet', str(build / flash['partition-table']['file'])], text=True)
    partitions = []
    for row in csv.reader(line for line in partition_csv.splitlines()
                          if line.strip() and not line.lstrip().startswith('#')):
        partitions.append(dict(name=row[0].strip(), offset=byte_size(row[3]), size=byte_size(row[4])))
    storage = next(row for row in partitions if row['name'] == label)
    notices = bluetooth_notices(build, Path(description['idf_path']), chip)
    font_name = 'pxa_sans_sc_common.woff' if storage['size'] < 4 * 1024**2 else 'noto_sans_cjk_common.ttf'
    font_source = ROOT / ('factory/variants/compact-fonts' if font_name.endswith('.woff') else 'factory/base/system/fonts') / font_name
    name_max = int(config(board, 'CONFIG_LITTLEFS_OBJ_NAME_LEN', '192'))
    with tempfile.TemporaryDirectory(prefix='pxa-release-factory-') as temporary:
        files = Path(temporary)
        if notices:
            license_dir = files / 'system/licenses'
            license_dir.mkdir(parents=True)
            (license_dir / 'bluetooth.txt').write_text(notices)
        # Expanded package comes from the same builder output as the published
        # container. Never rebuild/sign an unknown digest for the factory image.
        if any(p.is_symlink() for p in package.rglob('*')):
            raise ValueError('Factory package contains symlinks')
        shutil.copytree(package, files / package_root / package.name)
        fonts = files / 'system/fonts'
        fonts.mkdir(parents=True)
        shutil.copyfile(font_source, fonts / font_name)
        for filename in ('NOTICE', 'OFL.txt', 'OFL-Latin.txt'):
            shutil.copyfile(ROOT / 'factory/base/system/fonts' / filename, fonts / filename)
        subprocess.run([str(args.littlefs_python), 'create', str(files), str(destination / 'pxa-data.bin'),
                        f'--fs-size={storage["size"]}', f'--name-max={name_max}', '--block-size=4096'], check=True)
    regions = []
    for address, filename in flash['flash_files'].items():
        source = build / filename
        leaf = source.name
        shutil.copyfile(source, destination / leaf)
        regions.append(dict(file=leaf, offset=int(address, 0), size=source.stat().st_size, sha256=sha(source)))
    regions.append(dict(file='pxa-data.bin', offset=storage['offset'], size=storage['size'],
                        sha256=sha(destination / 'pxa-data.bin')))
    validate_regions(regions, capacity)
    for part in partitions:
        for region in regions:
            if region['offset'] == part['offset'] and region['size'] > part['size']:
                raise ValueError(f'Image exceeds {part["name"]} partition')
    merged = args.output / f'pxa-firmware-{version}-{name}-merged.bin'
    command = [str(args.idf_python), '-m', 'esptool', '--chip', chip, 'merge-bin',
               '-o', str(merged), '--flash-mode', settings['flash_mode'],
               '--flash-freq', settings['flash_freq'], '--flash-size', settings['flash_size'],
               '--fill-flash-size', settings['flash_size']]
    for row in sorted(regions, key=lambda row: row['offset']):
        command += [hex(row['offset']), str(destination / row['file'])]
    subprocess.run(command, check=True)
    if merged.stat().st_size != capacity:
        raise ValueError('Merged image does not cover the full declared flash')
    # Esptool may patch bootloader flash-header bytes. Every other region must
    # remain byte-identical, especially the canonical package and filesystem.
    with merged.open('rb') as stream:
        for row in regions:
            if row['file'] == flash['bootloader']['file'].split('/')[-1]:
                continue
            stream.seek(row['offset'])
            if hashlib.sha256(stream.read(row['size'])).hexdigest() != row['sha256']:
                raise ValueError(f'Merged image changed {row["file"]}')
    # Read the final flash bytes back through LittleFS. A signed package in the
    # staging folder alone does not prove that the installed paths are correct.
    with tempfile.TemporaryDirectory(prefix='pxa-release-readback-') as tmp:
        image, extracted = Path(tmp) / 'data.bin', Path(tmp) / 'readback'
        with merged.open('rb') as source:
            source.seek(storage['offset'])
            image.write_bytes(source.read(storage['size']))
        subprocess.run([str(args.littlefs_python), 'extract', str(image), str(extracted),
                        '--name-max', str(name_max), '--block-size=4096'], check=True)
        actual = extracted / package_root / package.name
        if store_identity(actual, container) != store:
            raise ValueError(f'Store changed in merged image: {name}')
        font_dir = extracted / 'system/fonts'
        for source in [font_source, *(ROOT / 'factory/base/system/fonts' / filename
                                      for filename in ('NOTICE', 'OFL.txt', 'OFL-Latin.txt'))]:
            if sha(font_dir / source.name) != sha(source):
                raise ValueError(f'Font or license changed in merged image: {name}/{source.name}')
    app_region = next(row for row in regions if row['offset'] == int(flash['app']['offset'], 0))
    app_name = f'pxa-firmware-{version}-{name}-app.bin'
    shutil.copyfile(destination / app_region['file'], args.output / app_name)
    record = dict(board=name, version=version, chip=chip, flash_bytes=capacity, partitions=partitions,
                  workspace_commit=subprocess.check_output(['git', 'rev-parse', 'HEAD'], cwd=ROOT, text=True).strip(),
                  system_commit=subprocess.check_output(['git', 'rev-parse', 'HEAD'], cwd=ROOT / 'deps/pxa-system', text=True).strip(),
                  pxa_version=(ROOT / 'deps/pxa-system/VERSION').read_text().strip(),
                  store=store, store_container_sha256=sha(container), regions=regions,
                  font=dict(file=font_name, bytes=font_source.stat().st_size, sha256=sha(font_source)),
                  store_host_profile=profile,
                  merged=dict(file=merged.name, bytes=merged.stat().st_size, sha256=sha(merged)),
                  application=dict(file=app_name, bytes=app_region['size'], sha256=app_region['sha256']))
    notice_file = args.output / f'pxa-firmware-{version}-{name}-bluetooth-notices.txt'
    if notices:
        notice_file.write_text(notices)
        record['bluetooth_notices'] = dict(file=notice_file.name, sha256=sha(notice_file))
    else:
        notice_file.unlink(missing_ok=True)
    (destination / 'flash-map.json').write_text(json.dumps(record, indent=2) + '\n')
    port = '/dev/ttyACM2' if name == 'esp-mosaico' else '/dev/ttyACM0'
    before = 'no-reset' if chip == 'esp32s31' else 'default-reset'
    stub_option = '--no-stub ' if not flash['extra_esptool_args'].get('stub', True) else ''
    for language in ('zh-CN', 'en'):
        board_note = ''
        if name == 'm5stack-tab5':
            board_note = (
                '**尚未真机验证。仅支持 ESP32-P4 v3.1 或更新版本的 Tab5X。**\n\n'
                if language == 'zh-CN' else
                '**Hardware testing is pending. Requires Tab5X with ESP32-P4 v3.1 or later.**\n\n')
        elif name == 'lilygo-t-deck':
            board_note = (
                '**尚未真机验证。请核对设备为 LilyGo T-Deck 系列。**\n\n'
                if language == 'zh-CN' else
                '**Hardware testing is pending. Confirm that the device is from the LilyGo T-Deck series.**\n\n')
        elif name == 'esp-mosaico' and storage['offset'] == 0x610000:
            board_note = (
                '**旧版 Mosaico 升级：本版应用分区为 6 MiB，数据分区位于 0x610000。'
                '旧版 4 MiB 或 5 MiB 布局直接刷写超过原应用分区的固件会覆盖旧数据。'
                '先备份应用私有数据、存档及设置，再使用完整镜像迁移并恢复数据。**\n\n'
                if language == 'zh-CN' else
                '**Mosaico migration: this layout has a 6 MiB application partition and storage at 0x610000. '
                'An app-only write that exceeds the old 4 MiB or 5 MiB application partition would overwrite existing data. '
                'Back up private app data, saves and settings before provisioning and restoring the new layout.**\n\n')
        elif name == 'esp32s31-korvo-1' and storage['offset'] == 0x700000:
            board_note = (
                '**旧版 Korvo 升级：应用分区为 0x6f0000 字节，数据分区从 0x700000 开始。'
                '不能向旧版 4 MiB 应用布局直接刷写本版 app，否则会覆盖旧数据。'
                '先导出应用私有数据、存档和设置，再完整迁移并按原签名身份恢复。**\n\n'
                if language == 'zh-CN' else
                '**Korvo migration: the application partition is 0x6f0000 bytes and storage starts at 0x700000. '
                'Do not write this app image onto the old 4 MiB app layout: it would overwrite existing data. '
                'Export private data, saves and settings before full provisioning, then restore under the original signing identity.**\n\n')
        elif name == 'doit-gamekit-2' and storage['offset'] == 0x700000:
            board_note = (
                '**GameKit 2 大应用布局将 LittleFS 从 0x510000 移至 0x700000。'
                '向原布局写入应用镜像会覆盖用户数据，迁移前请导出应用、存档和设置。**\n\n'
                if language == 'zh-CN' else
                '**GameKit 2 large-app firmware moves LittleFS from 0x510000 to 0x700000. '
                'Writing this app onto the original layout overwrites user data. Export apps, saves and settings before migration.**\n\n')
        text = (f'# Firmware {version} / {name}\n\n'
                + f'PXA {record["pxa_version"]} · Store {store["version"]} (sequence {store["release_sequence"]})\n\n'
                + ('合并固件用于首次安装，会重写存储分区并清除已有应用、存档和设置。包含系统字体与商城，勿用于保留数据的升级。\n\n'
                   if language == 'zh-CN' else
                   'Merged firmware is for initial provisioning. It replaces application/data partitions and removes existing apps, saves and settings. Includes the system font and Store.\n\n')
                + board_note
                + ('保留数据升级后，已安装的旧商城会保留。联网打开商城并检查更新；PXA Host 会提供实际兼容配置，满足要求时可更新商城。固件版本不参与商城兼容判断。\n\n'
                   if language == 'zh-CN' else
                   'Data-preserving upgrades retain the installed Store. Open it online and check for updates; the PXA Host supplies its actual compatibility profile. Board firmware version numbers do not determine app compatibility.\n\n')
                + f'```sh\npython -m esptool --chip {chip} --port {port} --baud 2000000 '
                  f'--before {before} {stub_option}write-flash 0x0 {merged.name}\n```\n\n'
                + ('保留数据的升级：仅烧录 app 文件到以下地址，先确认当前分区表与 flash-map.json 相同。ESP32-S31 使用 BOOT/RESET 手动进入下载模式；串口号码仅为示例。\n\n'
                   if language == 'zh-CN' else
                   'To preserve data, flash only the application below after checking that the existing partition table matches flash-map.json. Enter ROM download mode manually on ESP32-S31. Port names are examples.\n\n')
                + f'```sh\npython -m esptool --chip {chip} --port {port} --baud 2000000 '
                  f'--before {before} {stub_option}write-flash {hex(app_region["offset"])} {app_name}\n```\n\n'
                + 'SHA-256: SHA256SUMS / flash-map.json.\n')
        (destination / f'README.{language}.md').write_text(text)
    # A ZIP is convenient for tools which expect a local map and separate bins.
    archive = args.output / f'pxa-firmware-{version}-{name}.zip'
    with zipfile.ZipFile(archive, 'w', compression=zipfile.ZIP_DEFLATED, compresslevel=6) as out:
        if notices:
            out.writestr('BLUETOOTH-NOTICES.txt', notices)
        for path in sorted(destination.iterdir()):
            out.write(path, path.name)
        out.write(merged, merged.name)
        out.write(args.output / app_name, app_name)
    record['archive'] = dict(file=archive.name, bytes=archive.stat().st_size, sha256=sha(archive))
    return record


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--packages', type=Path, required=True)
    parser.add_argument('--boards', nargs='+', choices=BOARDS, default=BOARDS)
    parser.add_argument('--skip-build', action='store_true')
    parser.add_argument('--store-host-profile-release', default=store_profile_release(
                        ROOT / 'host/esp-idf/components/pxa/src/services/pxa_store_host_profile.h'),
                        help='published capability snapshot; defaults to the firmware Host profile declaration')
    build_root = ROOT / 'build/firmware'
    if series := os.environ.get('ESP_IDF_VERSION'):
        build_root /= f'idf-{series}'
    parser.add_argument('--build-root', type=Path, default=build_root)
    parser.add_argument('--idf-python', type=Path, default=Path(sys.executable))
    parser.add_argument('--littlefs-python', type=Path, default=ROOT / '.pxa-tools/littlefs-venv/bin/littlefs-python')
    args = parser.parse_args()
    args.output = args.output.resolve(); args.packages = args.packages.resolve()
    args.build_root = args.build_root.resolve()
    args.output.mkdir(parents=True, exist_ok=True)
    version = (ROOT / 'firmware/VERSION').read_text().strip()
    reports = []
    for board in args.boards:
        reports.append(build_board(args, board, version))
        print('VERIFIED FIRMWARE', board, flush=True)
    (args.output / 'firmware-manifest.json').write_text(json.dumps(reports, indent=2) + '\n')
    (args.output / 'SHA256SUMS').write_text(''.join(
        f'{sha(p)}  {p.name}\n' for p in sorted(args.output.iterdir())
        if p.is_file() and p.name != 'SHA256SUMS'))


if __name__ == '__main__':
    main()

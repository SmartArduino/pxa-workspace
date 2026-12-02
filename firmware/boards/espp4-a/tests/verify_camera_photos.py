#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Export saved ESPP4-A photos with PXADB and verify that each JPEG decodes.

Run on an idle board with the camera closed. Pass photo filenames or use
--capture-report with a JSON object containing a photos list. Each row in that
list supplies name, bytes, width and height from the camera's save log.
Results go to local/artifacts/espp4-a-camera-photos/.
"""

import argparse
import datetime
import fcntl
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile
import zlib

from serial.tools import list_ports

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[3]
sys.path.insert(0, str(ROOT / "tools/pxadb"))
import pxadb

PHOTO_NAME = re.compile(r"photo-[0-9]{1,10}\.jpg")
BLOCK_BYTES = 4096
EXTENT_BYTES = 65536
LITTLEFS = ROOT / "firmware/managed_components/joltwallet__littlefs/src/littlefs"


def get_camera(client):
    installed = []
    for frame in client.request("PACKAGES"):
        if frame.kind != "PKG":
            continue
        identity, _, _, flags = frame.payload.split("\t", 3)
        state = pxadb.info_properties(flags)
        if state.get("active") == "1":
            raise RuntimeError("Close the active application before verifying camera photos")
        if identity.endswith(":pxa-camera") and state.get("installed") == "1":
            installed.append(identity)
    if len(installed) != 1:
        raise RuntimeError("Expected exactly one installed Camera package")
    return installed[0]


def camera_data_path(fs, override):
    if override:
        return override.rstrip("/")
    root = "sdcard/PXA/apps"
    candidates = []
    for kind, _, publisher in fs.list(root):
        if kind != "D" or publisher.startswith("."):
            continue
        publisher_path = f"{root}/{publisher}"
        if not any(entry == "pxa-camera" and kind == "D"
                   for kind, _, entry in fs.list(publisher_path)):
            continue
        data = f"{publisher_path}/pxa-camera/data"
        candidates.extend(f"{data}/{name}" for kind, _, name in fs.list(data)
                          if kind == "D" and re.fullmatch("[0-9a-fA-F]{16}", name))
    if len(candidates) != 1:
        raise RuntimeError(f"Select one Camera storage generation with --image-dir: {candidates}")
    return candidates[0]


def sparse_capacity(header):
    if len(header) != 64 or header[:8] != b"PXABLK1\0":
        raise RuntimeError("Invalid sparse image header")
    checksum = struct.unpack_from("<I", header, 60)[0]
    capacity, extent_bytes = struct.unpack_from("<QI", header, 8)
    if (zlib.crc32(header[:60]) != checksum or extent_bytes != EXTENT_BYTES
            or not BLOCK_BYTES <= capacity < 2**31 or capacity % BLOCK_BYTES):
        raise RuntimeError("Invalid sparse image geometry or checksum")
    return capacity


def extract_sparse(fs, remote, image, capacity, command):
    missing = set()
    with subprocess.Popen(command, cwd=image.parent, text=True,
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE) as reader:
        try:
            for line in reader.stdout:
                name = line.strip()
                if not re.fullmatch("b[0-9a-f]{8}", name):
                    raise RuntimeError(f"Unexpected extent name from LittleFS: {name}")
                offset = int(name[1:], 16) * EXTENT_BYTES
                if offset >= capacity:
                    raise RuntimeError("LittleFS requested an extent outside the volume")
                if name not in missing:
                    local = image / name
                    try:
                        fs.get(f"{remote}/{name}", local)
                    except pxadb.PxaDbRejectedError as error:
                        if str(error) != "file_not_found":
                            raise
                        missing.add(name)
                    else:
                        if local.stat().st_size != min(capacity - offset, EXTENT_BYTES):
                            raise RuntimeError(f"Incorrect extent size for {name}")
                reader.stdin.write("0" if name in missing else "1")
                reader.stdin.flush()
            status = reader.wait()
            if status:
                raise RuntimeError(f"LittleFS reader failed with status {status}")
        except BaseException:
            reader.terminate()
            raise


def extract_image(fs, base, names, work, littlefs):
    image = work / "private-image"
    image.mkdir()
    extents = any(kind == "D" and name == "private.blocks" for kind, _, name in fs.list(base))
    if extents:
        remote = f"{base}/private.blocks"
        header = image / "image.meta"
        fs.get(f"{remote}/image.meta", header)
        capacity = sparse_capacity(header.read_bytes())
    else:
        dense = image / "private.lfs"
        fs.get(f"{base}/private.lfs", dense)
        capacity = dense.stat().st_size
        if not BLOCK_BYTES <= capacity < 2**31 or capacity % BLOCK_BYTES:
            raise RuntimeError("Invalid dense image size")
    reader = work / "extract-photos"
    subprocess.run([os.environ.get("CC", "cc"), "-O2", "-DLFS_READONLY",
                    "-DLFS_NO_DEBUG", "-DLFS_NO_WARN", "-DLFS_NO_ERROR", "-I", str(littlefs),
                    str(HERE / "extract_camera_photos.c"), str(littlefs / "lfs.c"),
                    str(littlefs / "lfs_util.c"), "-o", str(reader)], check=True)
    command = [str(reader), "sparse" if extents else "dense", str(capacity // BLOCK_BYTES), *names]
    if extents:
        extract_sparse(fs, remote, image, capacity, command)
    else:
        subprocess.run(command, cwd=work, check=True)


def export_photos(client, identity, names, work, image_dir, littlefs):
    fs = pxadb.NormalFsClient(client)
    if image_dir is None:
        try:
            paths = client.request(f"PACKAGE paths {identity}")
        except pxadb.PxaDbRejectedError:
            paths = []
        for frame in paths:
            if frame.kind != "PATH" or not frame.payload.startswith("private\t"):
                continue
            album = frame.payload.split("\t", 1)[1] + "/album"
            try:
                for name in names:
                    fs.get(f"{album}/{name}", work / name)
                return
            except pxadb.PxaDbRejectedError as error:
                if str(error) not in {"file_not_found", "invalid_path"}:
                    raise
    extract_image(fs, camera_data_path(fs, image_dir), names, work, littlefs)


def verify_photo(path, expected):
    info = json.loads(subprocess.check_output([
        "ffprobe", "-v", "error", "-select_streams", "v:0", "-show_streams",
        "-of", "json", str(path),
    ]))
    streams = info["streams"]
    if not streams or streams[0]["codec_name"] != "mjpeg":
        raise RuntimeError(f"Expected a JPEG at {path.name}")
    size = {field: streams[0][field] for field in ("width", "height")}
    actual = {"name": path.name, "bytes": path.stat().st_size, **size}
    if any(field in expected and expected[field] != actual[field]
           for field in ("bytes", "width", "height")):
        raise RuntimeError(f"{path.name} differs from the capture report")
    subprocess.run(["ffmpeg", "-nostdin", "-v", "error", "-xerror", "-i", str(path),
                    "-f", "null", "-"], check=True)
    return actual


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", required=True, type=Path, help="target USB serial device or by-id path")
    parser.add_argument("--serial", required=True, help="expected ESPP4-A MAC address")
    parser.add_argument("--capture-report", type=Path, help="expected filenames, sizes and dimensions")
    parser.add_argument("--image-dir", help="explicit device Camera data generation if more than one exists")
    parser.add_argument("--littlefs", type=Path, default=LITTLEFS, help="LittleFS source directory")
    parser.add_argument("photos", nargs="*", help="photo-NNNNNN.jpg names")
    args = parser.parse_args()
    if bool(args.photos) == bool(args.capture_report):
        parser.error("provide filenames or --capture-report")
    expected = (json.loads(args.capture_report.read_text())["photos"] if args.capture_report
                else [{"name": name} for name in args.photos])
    names = [photo["name"] for photo in expected]
    if not names or len(set(names)) != len(names) or not all(PHOTO_NAME.fullmatch(name) for name in names):
        parser.error("expected unique Camera photo filenames")

    serial = args.serial.lower()
    if not re.fullmatch(r"[0-9a-f]{2}(?::[0-9a-f]{2}){5}", serial):
        parser.error("--serial must be an ESPP4-A MAC address")
    if not any(Path(port.device).resolve() == args.port.resolve()
               and port.vid == 0x303a and port.product == "ESPP4-A"
               and (port.serial_number or "").lower() == serial
               for port in list_ports.comports()):
        parser.error("USB port does not match the expected ESPP4-A")

    stamp = datetime.datetime.now().strftime("%Y%m%d-%H%M%S")
    output = ROOT / "local/artifacts/espp4-a-camera-photos" / stamp
    output.mkdir(parents=True)
    lock_path = Path(os.environ.get("XDG_RUNTIME_DIR", "/tmp")) / f"pxa-espp4-a-{serial.replace(':', '')}.lock"
    with tempfile.TemporaryDirectory(dir=output) as temporary:
        work = Path(temporary)
        with lock_path.open("a") as lock:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
            with pxadb.open_client(str(args.port), 15, baudrate=2000000) as client:
                info = pxadb.info_properties(client.request("INFO")[-1].payload)
                if (info.get("board"), info.get("target"), info.get("serial", "").lower()) != (
                        "espp4-a", "esp32p4", serial):
                    raise RuntimeError("PXADB board identity mismatch")
                export_photos(client, get_camera(client), names, work, args.image_dir, args.littlefs.resolve())
        verified = [verify_photo(work / photo["name"], photo) for photo in expected]
        for name in names:
            (work / name).replace(output / name)
    (output / "result.json").write_text(
        json.dumps({"device": info, "photos": verified}, indent=2) + "\n")
    print(f"Verified {len(verified)} JPEG files in {output}")


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, KeyError, RuntimeError, subprocess.SubprocessError,
            pxadb.PxaDbError) as error:
        sys.exit(str(error))

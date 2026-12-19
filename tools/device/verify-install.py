#!/usr/bin/env python3
"""Verify signed PXADB installs and update rejection on the selected real volumes."""

import argparse
import json
from pathlib import Path
import re
import secrets
import shutil
import struct
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "pxadb"))
import pxadb


def fixture(path):
    with path.open("rb") as package:
        header = package.read(64)
    end = pxadb.stream_container_prefix(path)
    app = pxadb.package_manifest_identity(path)
    publisher = pxadb.package_publisher_root(path)
    manifest = dict(pxadb.manifest_records(pxadb.read_package_manifest(path)[12:]))
    if (not end or not publisher or end >= path.stat().st_size or
            not re.fullmatch(r"pxa-transfer-probe(?:-[a-z0-9-]+)?", app) or
            manifest.get(12, b"\x01") != b"\x01"):
        raise ValueError(f"{path} must be a signed, disposable PXA 0.2 transfer probe")
    return {
        "identity": f"{publisher.hex()}:{app}", "version": manifest[3].decode("ascii"),
        "release": struct.unpack("<Q", manifest[9])[0], "prefix": end,
        "index": struct.unpack_from("<I", header, 56)[0],
    }


def package_state(client, identity):
    rows = [frame.payload.split("\t", 3) for frame in client.request("PACKAGES")
            if frame.kind == "PKG" and frame.payload.startswith(identity + "\t")]
    if len(rows) > 1:
        raise RuntimeError(f"ambiguous probe on device: {identity}")
    if rows:
        _, _, version, flags = rows[0]
        return {"version": version, **pxadb.info_properties(flags)}
    return None


def check_candidate_absent(fs, remote):
    path = Path(remote)
    if any(name == path.name for _, _, name in fs.list(path.parent.as_posix())):
        raise RuntimeError(f"installation left candidate {remote}")


def check_volume(client, selector, args, short, large, row):
    identity = short["identity"]
    if package_state(client, identity) is not None:
        raise RuntimeError(f"refusing to replace an existing probe: {identity}")
    volume = pxadb.select_install_volume(client, selector)
    advertised = int(volume.get("stream_max_fast", "0"))
    if not 256 <= advertised <= 3840:
        raise RuntimeError("device firmware does not report a per-volume stream limit")
    row["volume"] = volume
    row["checks"] = []
    epoch = int(volume["epoch"])
    relative = volume["relative"]
    cache = ("" if relative == "." else relative + "/") + "PXA/cache/store/"
    fs = pxadb.NormalFsClient(client)
    if pxadb.info_properties(client.device_info).get("fs_fast") == "1":
        remote = cache + ".stream-" + secrets.token_hex(4)
        sha = pxadb.file_sha256(args.short)
        command = pxadb.stream_upload_command(client, args.short, remote, args.short.stat().st_size, sha, epoch)
        try:
            pxadb.begin_file_upload(client, command, timeout=60)
            negotiated = client.start_fast_upload(3840)
        finally:
            if client.fast_upload_active:
                client.cancel_fast_upload()
            else:
                client.request("FSABORT")
        if negotiated > advertised:
            raise RuntimeError(f"device negotiated {negotiated} bytes past the advertised limit {advertised}")
        check_candidate_absent(fs, remote)
        row["checks"].append({"stream_max_fast": advertised, "negotiated": negotiated})

    def install(source, expected):
        selected, remote, transport = pxadb.stage_package_on_volume(client, source, str(epoch), args.via)
        if selected != epoch:
            raise RuntimeError("installation mount changed")
        client.request(f"PACKAGE install-volume {epoch} {pxadb.client_encode_path(remote)}",
                       timeout=pxadb.package_verification_timeout(source) + 60)
        state = package_state(client, identity)
        if (not state or state.get("installed") != "1" or state.get("volume") != str(epoch)
                or state["version"] != expected["version"]):
            raise RuntimeError(f"device did not confirm version {expected['version']}: {state}")
        check_candidate_absent(fs, remote)
        row["checks"].append({"version": expected["version"], "transport": transport, "index": expected["index"]})
        return state

    try:
        prior = install(args.short, short)
        index_start = large["prefix"] - large["index"]
        end = args.large.stat().st_size
        for label, offset, expected in [
            ("manifest-signature", index_start - 109, "stream_manifest_signature_failed"),
            ("index-signature", index_start + 16, "stream_index_signature_failed"),
            ("payload", end - 1, "stream_payload_verification_failed"),
        ]:
            remote = cache + ".stream-" + secrets.token_hex(4)
            with tempfile.TemporaryDirectory(dir=args.output) as temporary:
                broken = Path(temporary) / f"{label}.pxa"
                shutil.copyfile(args.large, broken)
                with broken.open("r+b") as file:
                    file.seek(offset)
                    byte = file.read(1)
                    file.seek(offset)
                    file.write(bytes([byte[0] ^ 1]))
                try:
                    fs.put(broken, remote, stream_install=True, stream_volume=epoch)
                except pxadb.PxaDbRejectedError as error:
                    if str(error) != expected:
                        raise
                else:
                    raise RuntimeError(f"{label} corruption was accepted")
            check_candidate_absent(fs, remote)
            if package_state(client, identity) != prior:
                raise RuntimeError(f"{label} rejection changed the installed probe")
            row["checks"].append({"rejected": expected, "installed_version": prior["version"]})
        install(args.large, large)
    finally:
        active_error = sys.exc_info()[0] is not None
        try:
            client.request("FSABORT")
            state = package_state(client, identity)
            if state and state.get("volume") == str(epoch):
                client.request(f"PACKAGE uninstall {identity}")
                if package_state(client, identity) is not None:
                    raise RuntimeError(f"device retained disposable probe: {identity}")
        except (pxadb.PxaDbError, OSError, RuntimeError) as error:
            row["cleanup_error"] = str(error)
            if not active_error:
                raise


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", required=True)
    parser.add_argument("--baud", type=int, default=2000000)
    parser.add_argument("--volume", action="append", required=True, help="internal, sd, or mount epoch. Repeat to test multiple volumes.")
    parser.add_argument("--short", required=True, type=Path)
    parser.add_argument("--large", required=True, type=Path)
    parser.add_argument("--via", choices=("serial", "usb"), default="serial")
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    short, large = fixture(args.short), fixture(args.large)
    if (short["identity"] != large["identity"] or short["release"] >= large["release"]
            or short["version"] == large["version"] or not 0 < short["index"] < 32768 <= large["index"]):
        parser.error("use two versions of the same probe with increasing release sequences and signed indexes below and above 32 KiB")
    args.output.mkdir(parents=True, exist_ok=True)
    report = {"passed": False, "port": args.port, "fixtures": {"short": short, "large": large}, "runs": []}
    try:
        with pxadb.open_client(args.port, timeout=30, baudrate=args.baud) as client:
            report["hello"] = pxadb.info_properties(client.device_info)
            report["device"] = pxadb.info_properties(client.request("INFO")[-1].payload)
            for selector in args.volume:
                row = {"selector": selector}
                report["runs"].append(row)
                check_volume(client, selector, args, short, large, row)
        report["passed"] = True
    except Exception as error:
        report["error"] = str(error)
        raise
    finally:
        (args.output / "report.json").write_text(json.dumps(report, ensure_ascii=False, indent=2) + "\n")


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Build, install and verify a fixed, offline ESP-IDF PXA Host SDK."""
from __future__ import annotations

import argparse
import gzip
import hashlib
import io
import json
import os
from pathlib import Path, PurePosixPath
import shutil
import subprocess
import tarfile
import tempfile

SCHEMA = "pxa-esp-host-sdk-1"
LOCK_SCHEMA = "pxa-esp-host-sdk-lock-1"


def component_paths(workspace: Path, system: Path) -> dict[str, str]:
    inventory = json.loads((workspace / "host/esp-idf/components.json").read_text())
    paths = {}
    for group in (inventory["common"], inventory["product"]):
        for directory, names in group.items():
            validate_export(directory)
            if not isinstance(names, list) or not names:
                raise ValueError(f"Empty SDK component group: {directory}")
            for name in names:
                validate_export(name)
                if "/" in name:
                    raise ValueError(f"Invalid SDK component name: {name}")
                path = str(relative_path(f"{directory}/{name}"))
                source = (system / path.removeprefix("deps/pxa-system/")
                          if path.startswith("deps/pxa-system/") else workspace / path)
                if name in paths or not (source / "CMakeLists.txt").is_file():
                    raise ValueError(f"Duplicate or missing SDK component: {path}")
                paths[name] = path
    return paths


def validate_export(path: str) -> None:
    # Git accepts options and pathspec magic where we require literal paths.
    if (not isinstance(path, str) or path in (".", "") or path.startswith("-")
            or str(relative_path(path)) != path or any(c in path for c in ":*?[]")):
        raise ValueError(f"Invalid SDK export: {path}")


def export_paths(workspace: Path) -> dict[str, list[str]]:
    inventory = json.loads((workspace / "host/esp-idf/components.json").read_text())
    exports = inventory["exports"]
    if set(exports) != {"workspace", "system", "wamr"}:
        raise ValueError("Expected workspace, system and wamr SDK exports")
    for name, paths in exports.items():
        if not isinstance(paths, list) or not paths:
            raise ValueError(f"Invalid SDK export list: {name}")
        for path in paths:
            validate_export(path)
        if len(paths) != len(set(paths)):
            raise ValueError(f"Duplicate SDK export: {name}")
    return exports


def digest(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def json_bytes(value: object) -> bytes:
    return (json.dumps(value, indent=2, sort_keys=True) + "\n").encode()


def relative_path(value: str) -> PurePosixPath:
    path = PurePosixPath(value)
    if not value or path.is_absolute() or ".." in path.parts or "\\" in value:
        raise ValueError(f"Unsafe relative path: {value!r}")
    return path


def git(root: Path, *args: str) -> str:
    return subprocess.check_output(["git", "-C", str(root), *args], text=True).strip()


def require_clean(root: Path) -> str:
    if git(root, "status", "--porcelain", "--untracked-files=normal"):
        raise ValueError(f"SDK sources must be committed and clean: {root}")
    return git(root, "rev-parse", "HEAD")


def export_git(root: Path, destination: Path, paths: list[str]) -> None:
    data = subprocess.check_output(["git", "-C", str(root), "archive", "HEAD", "--", *paths])
    with tarfile.open(fileobj=io.BytesIO(data)) as archive:
        archive.extractall(destination, filter="data")


def verify(root: Path, lock: dict | None = None) -> dict:
    manifest_path = root / "host-sdk.json"
    manifest_data = manifest_path.read_bytes()
    if lock is not None and digest(manifest_data) != lock["manifest_sha256"]:
        raise ValueError("SDK manifest differs from the product lock")
    manifest = json.loads(manifest_data)
    if manifest.get("schema") != SCHEMA:
        raise ValueError("Unsupported Host SDK manifest")
    if lock is not None:
        if lock.get("schema") != LOCK_SCHEMA:
            raise ValueError("Unsupported Host SDK lock")
        for key in ("version", "pxa_version", "sources"):
            if manifest[key] != lock[key]:
                raise ValueError(f"SDK {key} differs from product lock")
    expected = set(manifest["files"]) | {"host-sdk.json"}
    actual: set[str] = set()
    for path in root.rglob("*"):
        if path.is_symlink():
            raise ValueError(f"SDK symlinks are forbidden: {path}")
        if path.is_file():
            actual.add(path.relative_to(root).as_posix())
    if actual != expected:
        raise ValueError(f"SDK inventory changed: missing={sorted(expected-actual)[:5]}, extra={sorted(actual-expected)[:5]}")
    for name, entry in manifest["files"].items():
        path = root / relative_path(name)
        if digest(path.read_bytes()) != entry["sha256"]:
            raise ValueError(f"SDK file modified: {name}; fix upstream and replace the locked SDK")
    return manifest


def install(lock_path: Path, archive_path: Path | None, destination: Path | None) -> Path:
    lock = json.loads(lock_path.read_text())
    if lock.get("schema") != LOCK_SCHEMA:
        raise ValueError("Unsupported Host SDK lock")
    archive_path = archive_path or lock_path.parent / relative_path(lock["archive"])
    destination = destination or lock_path.parent / relative_path(lock["install_dir"])
    if destination.exists():
        verify(destination, lock)
        return destination
    if digest(archive_path.read_bytes()) != lock["archive_sha256"]:
        raise ValueError("Host SDK archive SHA-256 mismatch")
    destination.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=".pxa-host-sdk-", dir=destination.parent) as temporary:
        staging = Path(temporary) / "sdk"
        staging.mkdir()
        with tarfile.open(archive_path, "r:gz") as archive:
            for member in archive.getmembers():
                relative_path(member.name)
                if not (member.isfile() or member.isdir()):
                    raise ValueError(f"Unsupported SDK archive member: {member.name}")
            archive.extractall(staging, filter="data")
        verify(staging, lock)
        os.rename(staging, destination)
    return destination


def example(lock_path: Path, output: Path) -> Path:
    """Create a standalone consumer from a verified kit without overwriting a project."""
    if output.exists():
        raise ValueError(f"Example destination already exists: {output}")
    lock = json.loads(lock_path.read_text())
    archive = lock_path.parent / relative_path(lock["archive"])
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=".pxa-example-", dir=output.parent) as temporary:
        project = Path(temporary) / "project"
        project.mkdir()
        local_lock = project / "pxa-host-sdk.lock.json"
        shutil.copyfile(lock_path, local_lock)
        root = install(local_lock, archive, None)
        template = root / "host/esp-idf/examples/consumer"
        if not template.is_dir():
            raise ValueError("This SDK revision has no standalone example")
        for item in template.iterdir():
            if item.is_dir():
                shutil.copytree(item, project / item.name)
            else:
                shutil.copyfile(item, project / item.name)
        (project / "cmake").mkdir()
        shutil.copyfile(root / "cmake/pxa.cmake", project / "cmake/pxa.cmake")
        (project / ".gitignore").write_text("/deps/\n/build/\n/managed_components/\n/sdkconfig\n/sdkconfig.old\n")
        os.rename(project, output)
    return output


def package(workspace: Path, system: Path, output: Path, revision: int) -> tuple[Path, Path]:
    workspace_commit = require_clean(workspace)
    system_commit = require_clean(system)
    if git(workspace, "ls-tree", "HEAD", "deps/pxa-system").split()[2] != system_commit:
        raise ValueError("Workspace and pxa-system commit differ")
    components = component_paths(workspace, system)
    exports = export_paths(workspace)
    version = (system / "VERSION").read_text().strip()
    wamr_config = json.loads((system / "config/wamr.json").read_text())
    pins = {}
    for name in ("wamr", "ui/backends/lvgl/page_manager"):
        pin = git(system, "ls-tree", "HEAD", name).split()[2]
        if require_clean(system / name) != pin:
            raise ValueError(f"Unpinned dependency: {name}")
        pins[name] = pin
    if pins["wamr"] != wamr_config["commit"]:
        raise ValueError("WAMR config and submodule pin differ")
    kit_version = f"{version}+idf.{revision}"
    output.mkdir(parents=True, exist_ok=True)
    filename = f"pxa-host-sdk-{version}-idf.{revision}.tar.gz"
    archive_path = output / filename
    lock_path = output / "pxa-host-sdk.lock.json"
    if archive_path.exists():
        raise ValueError(f"Refusing to overwrite an immutable SDK archive: {archive_path}")
    with tempfile.TemporaryDirectory(prefix="pxa-host-sdk-") as temporary:
        root = Path(temporary)
        workspace_components = [path for path in components.values()
                                if not path.startswith("deps/pxa-system/")]
        export_git(workspace, root, [*workspace_components, *exports["workspace"],
                                     ":(exclude,glob)**/tests/**"])
        # Official boards resolve this through main. Move only the manifest
        # into the archived product entry so an embedded project never needs
        # esp_lvgl_port and existing board dependency locks stay valid.
        export_git(workspace, root, ["firmware/main/idf_component.yml"])
        (root / "firmware/main/idf_component.yml").rename(
            root / "host/esp-idf/components/pxa_product/idf_component.yml")
        (root / "firmware/main").rmdir()
        system_dest = root / "deps/pxa-system"
        system_dest.mkdir(parents=True)
        # Guest apps and their development signing keys never enter Host SDKs.
        export_git(system, system_dest, [*exports["system"], ":(exclude,glob)**/tests/**",
                                         ":(exclude)libpxa/bench"])
        for name in pins:
            nested = system_dest / name
            nested.mkdir(parents=True, exist_ok=True)
            paths = exports["wamr"] if name == "wamr" else []
            export_git(system / name, nested, paths)
        if component_paths(root, system_dest) != components:
            raise ValueError("Archived SDK component inventory differs from workspace")
        header = root / "firmware/components/pxa/include/pxa/host_sdk_version.h"
        header.write_text(f'#pragma once\n#define PXA_HOST_SDK_PXA_VERSION "{version}"\n#define PXA_HOST_SDK_VERSION "{kit_version}"\n'
                          f'#define PXA_HOST_SDK_SYSTEM_COMMIT "{system_commit}"\n'
                          f'#define PXA_HOST_SDK_WORKSPACE_COMMIT "{workspace_commit}"\n')
        files = {}
        for path in sorted(root.rglob("*")):
            if path.is_symlink():
                raise ValueError(f"Symlink in source payload: {path}")
            if path.is_file():
                files[path.relative_to(root).as_posix()] = {
                    "sha256": digest(path.read_bytes()), "mode": 0o755 if path.stat().st_mode & 0o111 else 0o644}
        sources = {"workspace": workspace_commit, "system": system_commit,
                   "wamr": pins["wamr"], "page_manager": pins["ui/backends/lvgl/page_manager"]}
        manifest = {"schema": SCHEMA, "version": kit_version, "pxa_version": version,
                    "engine_abi": wamr_config["engine_abi"], "sources": sources,
                    "components": list(components), "component_paths": components, "files": files}
        manifest_data = json_bytes(manifest)
        (root / "host-sdk.json").write_bytes(manifest_data)
        verify(root)
        with archive_path.open("xb") as stream:
            with gzip.GzipFile(fileobj=stream, mode="wb", filename="", mtime=0) as compressed:
                with tarfile.open(fileobj=compressed, mode="w") as archive:
                    for name in sorted(set(files) | {"host-sdk.json"}):
                        data = (root / name).read_bytes()
                        info = tarfile.TarInfo(name)
                        info.size = len(data)
                        info.mode = files.get(name, {"mode": 0o644})["mode"]
                        archive.addfile(info, io.BytesIO(data))
    lock = {"schema": LOCK_SCHEMA, "version": kit_version, "pxa_version": version,
            "sources": sources, "archive": filename,
            "archive_sha256": digest(archive_path.read_bytes()), "manifest_sha256": digest(manifest_data),
            "install_dir": f"deps/pxa-host-sdk-{version}-idf.{revision}"}
    lock_path.write_bytes(json_bytes(lock))
    return archive_path, lock_path


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    build = commands.add_parser("package")
    build.add_argument("--workspace", type=Path, required=True)
    build.add_argument("--system", type=Path, required=True)
    build.add_argument("--output", type=Path, required=True)
    build.add_argument("--revision", type=int, default=1)
    deploy = commands.add_parser("install")
    deploy.add_argument("--lock", type=Path, required=True)
    deploy.add_argument("--archive", type=Path)
    deploy.add_argument("--destination", type=Path)
    starter = commands.add_parser("example", help="Create an isolated ESP-IDF consumer project")
    starter.add_argument("--lock", type=Path, required=True)
    starter.add_argument("--output", type=Path, required=True)
    check = commands.add_parser("verify")
    check.add_argument("--root", type=Path, required=True)
    check.add_argument("--lock", type=Path)
    args = parser.parse_args()
    try:
        if args.command == "package":
            print("\n".join(map(str, package(args.workspace, args.system, args.output, args.revision))))
        elif args.command == "example":
            print(example(args.lock, args.output))
        elif args.command == "install":
            print(install(args.lock, args.archive, args.destination))
        else:
            lock = json.loads(args.lock.read_text()) if args.lock else None
            result = verify(args.root, lock)
            print(f"Verified immutable PXA Host SDK {result['version']} / {result['sources']['system']}")
    except (ValueError, OSError, KeyError, IndexError, tarfile.TarError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"pxa-host-sdk: {error}\n")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

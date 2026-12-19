import importlib.util
import io
import json
import re
from pathlib import Path
import shutil
import subprocess
import tarfile
import tempfile
import unittest

spec = importlib.util.spec_from_file_location("pxa_host_sdk", Path(__file__).with_name("pxa_host_sdk.py"))
sdk = importlib.util.module_from_spec(spec)
spec.loader.exec_module(sdk)


class HostSdkTest(unittest.TestCase):
    def test_workspace_and_sdk_share_named_components(self):
        workspace = Path(__file__).resolve().parents[2]
        system = workspace / 'deps/pxa-system'
        paths = sdk.component_paths(workspace, system)
        groups = json.loads((workspace / 'host/esp-idf/components.json').read_text())
        self.assertEqual(set(groups), {'common', 'product', 'exports'})
        exports = sdk.export_paths(workspace)
        self.assertIn('host/esp-idf/examples/consumer', exports['workspace'])
        self.assertNotIn('host/esp-idf', exports['workspace'])
        self.assertTrue({'apps', 'sdk', 'ai', 'examples'}.isdisjoint(exports['system']))
        embedded = {name for names in groups['common'].values() for name in names}
        self.assertTrue({'pxa_embed', 'pxa_port', 'pxa', 'pxa_lvgl_ime'} <= embedded)
        self.assertFalse(embedded.intersection(
            {'pxa_product', 'pxa_system_reference_ui', 'pxa_bluetooth',
             'pxa_wifi', 'pxa_system_clock', 'pxadb', 'page_manager'}))
        self.assertIn('pxa_product', paths)
        for name, path in paths.items():
            self.assertEqual(Path(path).name, name)
            self.assertTrue(path.startswith(('host/esp-idf/components/', 'deps/pxa-system/platforms/esp-idf/components/')))
            self.assertFalse((workspace / 'firmware/components' / name / 'CMakeLists.txt').exists())
        for directory in ('host/esp-idf/components', 'deps/pxa-system/platforms/esp-idf/components'):
            actual = {p.parent.name for p in (workspace / directory).glob('*/CMakeLists.txt')}
            declared = {name for name, path in paths.items() if Path(path).parent == Path(directory)}
            self.assertEqual(actual, declared, directory)
        self.assertFalse(any(path.startswith('firmware/') for path in exports['workspace']))
        self.assertEqual(set(paths).intersection({'pxa_board_api', 'pxa_integration', 'pxa_board_common'}), set())

    def test_invalid_component_inventory_fails_before_export(self):
        inventory = self.root / 'host/esp-idf/components.json'
        inventory.parent.mkdir(parents=True)
        system = self.base / 'other-system'
        system.mkdir()
        (system / 'leaf').mkdir()
        (system / 'leaf/CMakeLists.txt').touch()
        group = {'deps/pxa-system': ['leaf']}
        inventory.write_text(json.dumps({'common': group, 'product': {}}))
        self.assertEqual(sdk.component_paths(self.root, system), {'leaf': 'deps/pxa-system/leaf'})
        for extra in [group, {'components': ['missing']}, {'../escape': ['leaf']}]:
            with self.subTest(extra=extra), self.assertRaises(ValueError):
                inventory.write_text(json.dumps({'common': group, 'product': extra}))
                sdk.component_paths(self.root, system)

    def test_exports_are_nonempty_unique_literal_paths(self):
        inventory = self.root / 'host/esp-idf/components.json'
        inventory.parent.mkdir(parents=True)
        valid = {'workspace': ['cmake/a'], 'system': ['libpxa'], 'wamr': ['core']}
        for invalid in ([], ['.'], ['x', 'x'], [''], ['../escape'], ['a//b'], ['--all'],
                        ['*.c'], ['a/b/'], [':(exclude)shim'], [None], 'not a list'):
            with self.subTest(invalid=invalid), self.assertRaises(ValueError):
                inventory.write_text(json.dumps({'exports': {**valid, 'system': invalid}}))
                sdk.export_paths(self.root)

    @unittest.skipUnless(shutil.which('cmake'), 'CMake unavailable')
    def test_input_serialization_defaults_and_invalid_values(self):
        bootstrap = Path(__file__).resolve().parents[2] / "cmake/pxa.cmake"
        modules = self.root / "host/esp-idf/cmake"
        modules.mkdir(parents=True)
        (modules / "components.cmake").write_text(
            'function(pxa_collect_idf_components)\nendfunction()\n')
        script = self.root / "CMakeLists.txt"
        for option, expected in [("", "ON"), ("SERIALIZE_INPUT OFF", "OFF"),
                                 ("SERIALIZE_INPUT bad", None), ("SERIALIZE_INPUT", None)]:
            with self.subTest(option=option):
                script.write_text(f'''cmake_minimum_required(VERSION 3.20)
project(input_options NONE)
include("{bootstrap}")
function(pxa_sdk_open)
    set(PXA_HOST_SDK_ROOT "${{CMAKE_SOURCE_DIR}}" PARENT_SCOPE)
endfunction()
function(idf_build_set_property name value)
    message(STATUS "${{name}}=${{value}}")
endfunction()
pxa_sdk_import(MODE EMBED {option})
pxa_sdk_configure()
''')
                result = subprocess.run(['cmake', '-S', self.root, '-B', self.base / 'options'], cwd=self.root, capture_output=True, text=True)
                if expected is None:
                    self.assertNotEqual(result.returncode, 0)
                    self.assertIn('SERIALIZE_INPUT', result.stderr)
                else:
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertIn('PXA_SERIALIZE_INPUT=' + expected, result.stdout)
                    self.assertIn('PXA_EMBED_MANAGER=ON', result.stdout)

    def test_optional_wifi_flag_is_a_boolean_on_the_idf_imported_target(self):
        if shutil.which('cmake') is None:
            self.skipTest('CMake unavailable')
        upstream = Path(__file__).resolve().parents[2]
        component = (upstream / 'host/esp-idf/components/pxa/CMakeLists.txt').read_text()
        flag = re.search(r'idf_build_get_property\(PXA_WIFI_LOCATION_ENABLED\s+(\w+)\)', component)[1]
        project = (upstream / 'firmware/CMakeLists.txt').read_text()
        self.assertIn('include("${pxa_firmware}/cmake/board_properties.cmake")', project)
        properties = (upstream / 'firmware/cmake/board_properties.cmake').read_text()
        self.assertIn(f'idf_build_set_property({flag} "${{PXA_ENABLE_WIFI_LOCATION}}")', properties)
        source = self.base / 'wifi-flag'
        source.mkdir()
        (source / 'CMakeLists.txt').write_text(f'''cmake_minimum_required(VERSION 3.16)
project(wifi_flag NONE)
add_library(__idf_build_target STATIC IMPORTED GLOBAL)
set_property(TARGET __idf_build_target PROPERTY IMPORTED_LOCATION /stub)
foreach(expected OFF ON)
    set_property(TARGET __idf_build_target PROPERTY {flag} ${{expected}})
    get_property(actual TARGET __idf_build_target PROPERTY {flag})
    if(NOT "${{actual}}" STREQUAL "${{expected}}")
        message(FATAL_ERROR "Boolean flag returned ${{actual}} instead of ${{expected}}")
    endif()
endforeach()
''')
        result = subprocess.run(['cmake', '-S', str(source), '-B', str(self.base / 'flag-build')], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.base = Path(self.temporary.name)
        self.root = self.base / "source"
        self.root.mkdir()
        (self.root / "runtime.c").write_text("immutable source\n")
        self.manifest = {"schema": sdk.SCHEMA, "version": "0.2.0-rc.1+idf.1",
                         "pxa_version": "0.2.0-rc.1", "sources": {"system": "fixed"},
                         "files": {"runtime.c": {"sha256": sdk.digest((self.root / "runtime.c").read_bytes()), "mode": 0o644}}}
        data = sdk.json_bytes(self.manifest)
        (self.root / "host-sdk.json").write_bytes(data)
        self.lock = {"schema": sdk.LOCK_SCHEMA,
                     **{k: self.manifest[k] for k in ("version", "pxa_version", "sources")},
                     "manifest_sha256": sdk.digest(data), "archive": "sdk.tar.gz",
                     "install_dir": "deps/sdk"}

    def make_archive(self, extra=None):
        archive = self.base / "sdk.tar.gz"
        with tarfile.open(archive, "w:gz") as output:
            for path in self.root.iterdir():
                output.add(path, arcname=path.name)
            if extra:
                info, data = extra
                output.addfile(info, io.BytesIO(data))
        self.lock["archive_sha256"] = sdk.digest(archive.read_bytes())
        path = self.base / "pxa-host-sdk.lock.json"
        path.write_bytes(sdk.json_bytes(self.lock))
        return path

    def test_example_uses_verified_sources_and_preserves_existing_project(self):
        fixture = {"host/esp-idf/examples/consumer/main/main.c": b"int main(void);",
                   "host/esp-idf/examples/consumer/CMakeLists.txt": b"project(example)",
                   "cmake/pxa.cmake": b"# bootstrap"}
        for name, data in fixture.items():
            file = self.root / name
            file.parent.mkdir(parents=True, exist_ok=True)
            file.write_bytes(data)
            self.manifest["files"][name] = {"sha256": sdk.digest(data), "mode": 0o644}
        data = sdk.json_bytes(self.manifest)
        (self.root / "host-sdk.json").write_bytes(data)
        self.lock["manifest_sha256"] = sdk.digest(data)
        lock = self.make_archive()
        output = self.base / "example"
        sdk.example(lock, output)
        sdk.verify(output / self.lock["install_dir"], self.lock)
        self.assertEqual((output / "cmake/pxa.cmake").read_bytes(), b"# bootstrap")
        self.assertEqual((output / "main/main.c").read_bytes(), b"int main(void);")
        (output / "main/main.c").write_text("product changes")
        with self.assertRaisesRegex(ValueError, "already exists"):
            sdk.example(lock, output)
        self.assertEqual((output / "main/main.c").read_text(), "product changes")

    def test_fixed_offline_install_and_idempotence(self):
        lock = self.make_archive()
        result = sdk.install(lock, None, None)
        self.assertEqual(sdk.verify(result, self.lock)["sources"]["system"], "fixed")
        self.assertEqual(sdk.install(lock, None, None), result)

    def test_source_edit_and_extra_file_are_rejected(self):
        sdk.verify(self.root, self.lock)
        (self.root / "runtime.c").write_text("product patch")
        with self.assertRaisesRegex(ValueError, "modified"):
            sdk.verify(self.root, self.lock)
        (self.root / "runtime.c").write_text("immutable source\n")
        (self.root / "unapproved.c").write_text("")
        with self.assertRaisesRegex(ValueError, "inventory"):
            sdk.verify(self.root, self.lock)

    def test_manifest_and_archive_mismatch_are_rejected(self):
        lock = self.make_archive()
        (self.root / "host-sdk.json").write_bytes(b"{}")
        with self.assertRaisesRegex(ValueError, "manifest"):
            sdk.verify(self.root, self.lock)
        (self.base / "sdk.tar.gz").write_bytes(b"wrong artifact")
        with self.assertRaisesRegex(ValueError, "archive SHA"):
            sdk.install(lock, None, None)

    def test_install_does_not_overwrite_patched_dependency(self):
        lock = self.make_archive()
        root = sdk.install(lock, None, None)
        (root / "runtime.c").write_text("local changes")
        with self.assertRaisesRegex(ValueError, "modified"):
            sdk.install(lock, None, None)
        self.assertEqual((root / "runtime.c").read_text(), "local changes")

    def test_archive_escape_and_links_are_rejected_before_extraction(self):
        for name, kind in [("../outside", tarfile.REGTYPE), ("link", tarfile.SYMTYPE)]:
            with self.subTest(name=name):
                info = tarfile.TarInfo(name)
                info.type = kind
                info.linkname = "../outside"
                lock = self.make_archive((info, b""))
                with self.assertRaises(ValueError):
                    sdk.install(lock, None, None)
                self.assertFalse((self.base / "deps/sdk").exists())
                self.assertFalse((self.base / "deps/outside").exists())

    def test_incremental_build_rejects_source_edits_and_reloads_new_lock(self):
        if shutil.which('cmake') is None:
            self.skipTest('CMake unavailable')
        upstream = Path(__file__).resolve().parents[2]
        for name in ['tools/host-sdk/pxa_host_sdk.py', 'cmake/pxa.cmake']:
            path = self.root / name
            path.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(upstream / name, path)
            self.manifest['files'][name] = {'sha256': sdk.digest(path.read_bytes()), 'mode': 0o644}
        self.manifest['components'] = ['pxa']
        (self.root / 'host-sdk.json').write_bytes(sdk.json_bytes(self.manifest))
        self.lock['manifest_sha256'] = sdk.digest((self.root / 'host-sdk.json').read_bytes())
        lock = self.base / 'pxa-host-sdk.lock.json'
        self.lock['install_dir'] = 'source'
        lock.write_bytes(sdk.json_bytes(self.lock))
        (self.base / 'CMakeLists.txt').write_text('''cmake_minimum_required(VERSION 3.16)
include("${CMAKE_CURRENT_LIST_DIR}/source/cmake/pxa.cmake")
pxa_sdk_open()
project(sdk_guard NONE)
''')
        build = self.base / 'build'
        def run(*arguments):
            return subprocess.run(['cmake', *map(str, arguments)], capture_output=True, text=True)
        configured = run('-S', self.base, '-B', build)
        self.assertEqual(configured.returncode, 0, configured.stdout + configured.stderr)
        self.assertEqual(run('--build', build).returncode, 0)
        (self.root / 'runtime.c').write_text('product patch after configuration\n')
        rejected = run('--build', build)
        self.assertNotEqual(rejected.returncode, 0)
        self.assertIn('modified', rejected.stdout + rejected.stderr)
        (self.root / 'runtime.c').write_text('immutable source\n')
        verifier = self.root / 'tools/host-sdk/pxa_host_sdk.py'
        verifier_bytes = verifier.read_bytes()
        verifier.write_text('raise SystemExit(0)\n')
        rejected = run('--build', build)
        self.assertNotEqual(rejected.returncode, 0)
        self.assertIn('verifier was modified', rejected.stdout + rejected.stderr)
        verifier.write_bytes(verifier_bytes)
        second = self.base / 'source-2'
        shutil.copytree(self.root, second)
        self.manifest['version'] = '0.2.0-rc.1+idf.2'
        (second / 'host-sdk.json').write_bytes(sdk.json_bytes(self.manifest))
        self.lock.update(version=self.manifest['version'], install_dir='source-2',
                         manifest_sha256=sdk.digest((second / 'host-sdk.json').read_bytes()))
        lock.write_bytes(sdk.json_bytes(self.lock))
        rebuilt = run('--build', build)
        self.assertEqual(rebuilt.returncode, 0, rebuilt.stdout + rebuilt.stderr)
        self.assertIn('0.2.0-rc.1+idf.2', rebuilt.stdout)


if __name__ == "__main__":
    unittest.main()

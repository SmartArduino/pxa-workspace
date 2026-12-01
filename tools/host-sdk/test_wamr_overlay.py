import importlib.util
import json
import os
from pathlib import Path
import shutil
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).parent))
import pxa_host_sdk as sdk
import prepare_wamr_overlay as overlay


class ArchiveOverlayTest(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name) / 'sdk'
        self.system = self.root / 'deps/pxa-system'
        self.upstream = Path(os.environ.get('PXA_SYSTEM_ROOT',
            Path(__file__).resolve().parents[2] / 'deps/pxa-system'))
        self.metadata = self.system / 'config/wamr.json'
        self.series = self.system / 'platforms/esp-idf/wamr/patches/series'
        for relative in ['config/wamr.json', 'tools/wamr/prepare_overlay.py']:
            dest = self.system / relative
            dest.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(self.upstream / relative, dest)
        shutil.copytree(self.upstream / 'platforms/esp-idf/wamr/patches', self.series.parent)
        loader_series = self.system / 'tools/wamr/patches/series'
        shutil.copytree(self.upstream / 'tools/wamr/patches', loader_series.parent)
        spec = importlib.util.spec_from_file_location(
            'test_core_wamr_overlay', self.upstream / 'tools/wamr/prepare_overlay.py')
        self.core = importlib.util.module_from_spec(spec)
        sys.modules[spec.name] = self.core
        spec.loader.exec_module(self.core)
        base = self.system / 'tools/wamr/patches/pxa-runtime.patch'
        files_to_copy = [Path('CMakeLists.txt'), Path('LICENSE')]
        for path in [base, *self.core.series_patches(self.series),
                     *self.core.series_patches(loader_series)]:
            files_to_copy.extend(patch.path for patch in self.core.parse_patch(path))
        for path in files_to_copy:
            relative = Path('wamr') / path
            dest = self.system / relative
            dest.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(self.upstream / relative, dest)
        files = {p.relative_to(self.root).as_posix(): {'sha256': sdk.digest(p.read_bytes()), 'mode': 0o644}
                 for p in self.root.rglob('*') if p.is_file()}
        manifest = {'schema': sdk.SCHEMA, 'sources': {'wamr': json.loads(self.metadata.read_text())['commit']},
                    'files': files}
        (self.root / 'host-sdk.json').write_bytes(sdk.json_bytes(manifest))
        self.output = Path(self.temporary.name) / 'build-overlay'

    def prepare(self):
        return overlay.prepare(self.root, self.system / 'wamr', self.output, self.metadata, self.series)

    def test_archive_matches_core_git_overlay_and_stays_read_only(self):
        expected = Path(self.temporary.name) / 'git-overlay'
        self.core.prepare(self.upstream / 'wamr', expected,
                          self.upstream / 'config/wamr.json',
                          self.upstream / 'platforms/esp-idf/wamr/patches/series')
        paths = self.prepare()
        self.assertTrue(paths)
        for p in paths:
            self.assertEqual(p.read_bytes(), (expected / p.relative_to(self.output)).read_bytes())
        self.assertFalse(list(self.root.rglob('.git')))
        self.assertFalse(list(self.root.rglob('__pycache__')))
        sdk.verify(self.root)

    def test_modified_archive_preserves_previous_build_output(self):
        self.prepare()
        before = {p: p.read_bytes() for p in self.output.rglob('*') if p.is_file()}
        source = self.system / 'wamr/core/shared/platform/esp-idf/platform_internal.h'
        source.write_text(source.read_text() + '\n/* product patch */\n')
        with self.assertRaisesRegex(ValueError, 'modified'):
            self.prepare()
        self.assertEqual(before, {p: p.read_bytes() for p in self.output.rglob('*') if p.is_file()})

    def test_owned_section_loader_archive_matches_pinned_source(self):
        relative = Path('tools/wamr/patches/series')
        expected = Path(self.temporary.name) / 'loader-overlay'
        self.core.prepare(self.upstream / 'wamr', expected,
                          self.upstream / 'config/wamr.json', self.upstream / relative)
        paths = overlay.prepare(self.root, self.system / 'wamr', self.output,
                                self.metadata, self.system / relative)
        for path in paths:
            self.assertEqual(path.read_bytes(), (expected / path.relative_to(self.output)).read_bytes())
        sdk.verify(self.root)

    def test_output_cannot_replace_sdk_sources_or_ancestor(self):
        for output in [self.system / 'wamr', self.root.parent]:
            with self.subTest(output=output), self.assertRaisesRegex(ValueError, 'outside'):
                overlay.prepare(self.root, self.system / 'wamr', output, self.metadata, self.series)

    def test_prepared_esp_component_keeps_patch_and_attribution(self):
        overlay.prepare(self.root, self.system / 'wamr', self.output,
                        self.metadata, profile='esp-idf')
        self.assertTrue((self.output / '.pxa-source').is_file())
        self.assertIn('esp32s31', (self.output / 'idf_component.yml').read_text())
        self.assertEqual((self.output / 'LICENSE').read_bytes(),
                         (self.system / 'wamr/LICENSE').read_bytes())
        sdk.verify(self.root)


if __name__ == '__main__':
    unittest.main()

"""Board starters, preflight and resource profile regressions, no IDF required."""
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
from create import create
from hardware import TEMPLATES, emit
from validate import inspect, summary

ROOT = Path(__file__).resolve().parents[2]


class BoardTests(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory(prefix='pxa board ')
        self.addCleanup(scratch.cleanup)
        self.root = Path(scratch.name).resolve()
        shutil.copytree(ROOT / 'firmware/templates', self.root / 'firmware/templates')
        shutil.copy2(ROOT / 'firmware/sdkconfig.reference-ui.defaults', self.root / 'firmware')
        self.name = 'my-board'
        self.folder = self.root / 'firmware/boards' / self.name
        self.spec = self.folder / 'board-port.json'

    def ready(self):
        create(self.root, self.name, 'esp32s3', 'spi-lcd', layout='blank-16m')
        data = json.loads(self.spec.read_text())
        data.update(schematic='fixture', psram_mb=8, pins={'clock': 5}, power='external',
                    input=[], storage='internal')
        data['display'].update(controller='test', width=320, height=240, dpi=160, rotation=0,
                               rgb565_byte_order='native')
        self.spec.write_text(json.dumps(data))
        (self.folder / 'src/hardware.cc').write_text('// fixture: no hardware is run\n')
        return data

    def check(self, build=None):
        return inspect(self.root, self.name, build)

    def test_all_templates_have_a_gate_and_no_wiring_guesses(self):
        for template in TEMPLATES:
            with self.subTest(template=template):
                result = create(self.root, template, 'esp32p4', template)
                status = inspect(self.root, template)
                self.assertFalse(result['buildable'])
                self.assertFalse(status['static_ready'])
                self.assertIn('pins', status['unknown_hardware'])
                self.assertIn('display.rotation', status['unknown_hardware'])
                self.assertIn('partition entries', status['errors'])
                self.assertTrue(status['bringup_gates'])
                self.assertEqual(status['missing'], [])
                self.assertIn('pxa_board_selected(void)', (Path(result['directory']) / 'src/board.cc').read_text())

    def test_shared_templates_only_emit_selected_board_files(self):
        (self.root / 'firmware/templates/common/notes.tmp').write_text('unrelated')
        for template in TEMPLATES:
            with self.subTest(template=template):
                create(self.root, template, 'esp32p4', template)
                port = self.folder.parent / template
                self.assertFalse((port / 'notes.tmp').exists())
                self.assertFalse((port / 'src/st7789.h').exists())
                base = (port / 'board.cmake').read_text().split('PXA_BOARD_SDKCONFIG_BASE "')[1].split('"')[0]
                self.assertTrue(Path(base.replace('${CMAKE_CURRENT_LIST_DIR}', str(port))).is_file())
                source = (port / 'src/hardware.cc').read_text()
                self.assertNotRegex(source, r'@[A-Z_]+@')
                self.assertEqual('StartBspDisplay()' in source, template == 'existing-lvgl')
                self.assertEqual('InitializeBoard()' in source, template == 'minimal')
                managed = template in ('spi-lcd', 'rgb-lcd', 'mipi-dsi')
                self.assertEqual((port / 'Kconfig.projbuild').exists(), managed)
                self.assertEqual((port / 'tuning').is_dir(), managed)

    def test_missing_reference_defaults_are_reported_before_build(self):
        self.ready()
        (self.root / 'firmware/sdkconfig.reference-ui.defaults').unlink()
        result = self.check()
        self.assertFalse(result['static_ready'])
        self.assertIn('PXA_BOARD_SDKCONFIG_BASE', ' '.join(result['errors']))

    def test_mipi_target_and_destination_boundaries(self):
        with self.assertRaises(ValueError):
            create(self.root, self.name, 'esp32s3', 'mipi-dsi')
        with self.assertRaises(ValueError):
            create(self.root, '../escape', 'esp32p4')
        with self.assertRaises(ValueError):
            create(self.root, self.name, 'esp32s3', reference='missing')
        self.folder.parent.mkdir(parents=True)
        self.folder.symlink_to(self.root / 'outside')
        with self.assertRaises(ValueError):
            create(self.root, self.name, 'esp32s3')
        self.assertFalse((self.root / 'outside').exists())

    def test_generation_preserves_existing_ports_and_derives_private_header(self):
        self.ready()
        self.assertTrue(self.check()['static_ready'])
        with self.assertRaises(ValueError):
            create(self.root, self.name, 'esp32p4')
        path = self.root / 'generated.h'
        emit(self.spec, 'esp32s3', path)
        self.assertIn('width = 320;', path.read_text())
        self.assertIn('gpio_clock = 5;', path.read_text())
        with self.assertRaises(ValueError):
            emit(self.spec, 'esp32s31', path)
        create(self.root, 'other-board', 'esp32s3', reference=self.name)
        other = self.folder.parent / 'other-board'
        self.assertEqual(json.loads((other / 'board-port.json').read_text())['pins'], {})

    def test_bsp_can_own_the_entire_pin_map(self):
        data = self.ready()
        data.update(pins={}, bsp_pin_map='vendor-bsp/v2/board_pins.h')
        self.spec.write_text(json.dumps(data))
        self.assertIn('pins', self.check()['unknown_hardware'])
        data['template'] = 'existing-lvgl'
        self.spec.write_text(json.dumps(data))
        self.assertTrue(self.check()['static_ready'])
        output = self.root / 'pins.h'
        emit(self.spec, 'esp32s3', output)
        self.assertNotIn('gpio_', output.read_text())
        data['bsp_pin_map'] = '  '
        self.spec.write_text(json.dumps(data))
        self.assertFalse(self.check()['static_ready'])

    def test_check_invalid_hardware_and_header_injection(self):
        data = self.ready()
        data['pins'].update(other=5)
        data['display']['rotation'] = 30
        data['display']['width'] = True
        data['flash_mb'] = 8
        self.spec.write_text(json.dumps(data))
        issues = ' '.join(self.check()['errors'])
        for text in ('GPIO 5', 'rotation', 'width', 'Flash capacity'):
            self.assertIn(text, issues)
        data['pins'] = {'pin;#else': 5}
        self.spec.write_text(json.dumps(data))
        with self.assertRaisesRegex(ValueError, 'Invalid GPIO'):
            emit(self.spec, 'esp32s3', self.root / 'generated.h')

    def test_reject_null_and_duplicate_ports(self):
        self.ready()
        file = self.folder / 'src/board.cc'
        source = file.read_text()
        file.write_text(source.replace('Initialize,', 'nullptr,').replace('.unlock_display = UnlockDisplay,', ''))
        missing = ' '.join(self.check()['missing'])
        self.assertIn('initialize', missing)
        self.assertIn('lock_display', missing)
        file.write_text('// const pxa_board_port_t* pxa_board_selected(void) { return &port; }')
        self.assertIn('pxa_board_selected() implementation', self.check()['missing'])
        file.write_text(source + source)
        self.assertFalse(self.check()['static_ready'])

    def test_partitions_support_implicit_offsets_and_reject_aliasing(self):
        self.ready()
        table = self.folder / 'partitions.csv'
        good = 'nvs,data,nvs,,24K,\nfactory,app,factory,,6M,\npxa_data,data,littlefs,,8M,\n'
        table.write_text(good)
        self.assertTrue(self.check()['static_ready'])
        for invalid in (good.replace(',,8M', ',0x40000,8M'), good.replace('8M', '18M'),
                        good.replace('littlefs', 'spiffs'), good.replace('24K', '12'),
                        good.replace('pxa_data', 'wrong')):
            with self.subTest(invalid=invalid):
                table.write_text(invalid)
                self.assertFalse(self.check()['static_ready'])
        table.write_text(good)
        with (self.folder / 'sdkconfig.defaults').open('a') as stream:
            stream.write('CONFIG_PXA_MOUNT_POINT="/pxa/"\nCONFIG_IDF_TARGET_ESP32P4=y\n')
        self.assertEqual(len(self.check()['errors']), 2)

    def test_image_budget_and_build_identity(self):
        self.ready()
        build = self.root / 'build'
        build.mkdir()
        (build / 'CMakeCache.txt').write_text('PXA_BOARD:STRING=my-board\n')
        (build / 'sdkconfig').write_text('CONFIG_IDF_TARGET="esp32s3"\n' +
                                        (self.folder / 'sdkconfig.defaults').read_text())
        binary = build / 'pxa_esp_platform.bin'
        binary.write_bytes(b'PXA')
        with (build / 'sdkconfig').open('a') as stream:
            stream.write('CONFIG_PXA_LCD_BUFFER_LINES=20\nCONFIG_PXA_LCD_BUFFER_COUNT=2\n')
        result = self.check(build)
        self.assertTrue(result['static_ready'], result)
        self.assertEqual(result['min_app_free_bytes'], 0x6f0000 - 3)
        self.assertEqual(result['draw_buffer_bytes'], 25600)
        config = build / 'sdkconfig'
        original = config.read_text()
        for change in ('CONFIG_PARTITION_TABLE_OFFSET=0x9000', 'CONFIG_ESPTOOLPY_FLASHSIZE_16MB=n'):
            config.write_text(original + change + '\n')
            failed = self.check(build)
            self.assertFalse(failed['static_ready'])
            self.assertNotIn('min_app_free_bytes', failed)
        config.write_text(original)
        with binary.open('ab') as stream:
            stream.truncate(0x700000)
        self.assertFalse(self.check(build)['static_ready'])
        binary.write_bytes(b'PXA')
        (build / 'CMakeCache.txt').write_text('PXA_BOARD:STRING=other-board\n')
        self.assertFalse(self.check(build)['static_ready'])

    def test_actual_boards_including_shared_component(self):
        for path in (ROOT / 'firmware/boards').glob('*/board.cmake'):
            if not (path.parent / 'idf-6.3.lock').exists():
                continue
            with self.subTest(board=path.parent.name):
                result = inspect(ROOT, path.parent.name)
                self.assertTrue(result['static_ready'], result)
        carrier = inspect(ROOT, 'doit-rt-pxa')
        self.assertEqual(carrier['component'], 'espp4-a')
        self.assertEqual(carrier['test_board'], 'espp4-a')
        self.assertIn('test_host.sh', carrier['tests'])

    def test_carrier_tests_override_shared_component_without_executing_scripts(self):
        module = self.folder.parent / 'shared/tests'
        module.mkdir(parents=True)
        (module / 'test_host.sh').write_text('exit 1\n')
        self.folder.mkdir()
        (self.folder / 'board.cmake').write_text('set(PXA_BOARD_COMPONENT "shared")\n')
        inherited = summary(self.folder)
        self.assertEqual(inherited['test_board'], 'shared')
        self.assertEqual(inherited['tests'], ['test_host.sh'])
        local = self.folder / 'tests'
        local.mkdir()
        (local / 'test_controls.sh').write_text('exit 1\n')
        own = summary(self.folder)
        self.assertEqual(own['test_board'], self.name)
        self.assertEqual(own['tests'], ['test_controls.sh'])

    def test_profiles_reject_layout_overrides_and_stale_values(self):
        self.ready()
        probe = self.root / 'CMakeLists.txt'
        probe.write_text('cmake_minimum_required(VERSION 3.16)\nproject(board_test NONE)\n'
                         f'include("{ROOT}/firmware/cmake/tuning.cmake")\npxa_validate_tuning()\n')
        def run(lines):
            return subprocess.run(['cmake', '-S', self.root, '-B', self.root / 'out',
                                   '-DPXA_BOARD_PROFILE=low-memory', f'-Dpxa_board_dir={self.folder}',
                                   f'-DCONFIG_PXA_LCD_BUFFER_LINES={lines}', '-DCONFIG_PXA_LCD_BUFFER_COUNT=1'],
                                  text=True, capture_output=True)
        self.assertEqual(run(10).returncode, 0)
        self.assertIn('requires CONFIG_PXA_LCD_BUFFER_LINES', run(20).stderr)
        overlay = self.folder / 'tuning/low-memory.defaults'
        for bad in ('CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="other.csv"', 'CONFIG_SPIRAM=y',
                    '# CONFIG_PARTITION_TABLE_CUSTOM is not set', 'CONFIG_PXA_LCD_BUFFER_COUNT=2'):
            overlay.write_text('CONFIG_PXA_LCD_BUFFER_COUNT=1\n' + bad + '\n')
            self.assertNotEqual(run(10).returncode, 0)


if __name__ == '__main__':
    unittest.main()

from pathlib import Path
import subprocess
import tempfile
import unittest


BOARD = Path(__file__).resolve().parents[1]


class GameKitBluetoothProfile(unittest.TestCase):
    def configure(self, discovery, large, layout, compiler_flags=(), no_stack_log=True):
        with tempfile.TemporaryDirectory() as work:
            probe = Path(work) / "probe.cmake"
            probe.write_text("\n".join([
                "cmake_minimum_required(VERSION 3.16)",
                f"set(PXA_BLUETOOTH_DISCOVERY {discovery} CACHE STRING \"\")",
                f'include("{BOARD / "board.cmake"}")',
                f'include("{BOARD.parents[1] / "cmake/bluetooth/profile.cmake"}")',
                f"set(PXA_GAMEKIT2_LARGE_APP {large})",
                f"set(CONFIG_BT_STACK_NO_LOG {'ON' if no_stack_log else 'OFF'})",
                f'set(CONFIG_PARTITION_TABLE_CUSTOM_FILENAME "boards/doit-gamekit-2/{layout}")',
                *(f"set(CONFIG_COMPILER_OPTIMIZATION_{flag} ON)" for flag in compiler_flags),
                f'include("{BOARD / "build_profile.cmake"}")',
                "pxa_gamekit2_check_build_profile()",
                "if(COMMAND pxa_bluetooth_check_compact_profile)",
                "    pxa_bluetooth_check_compact_profile()",
                "endif()",
                'message("defaults=${SDKCONFIG_DEFAULTS}")',
            ]))
            return subprocess.run(["cmake", "-P", probe], capture_output=True, text=True)

    def test_stock_explicit_bluetooth_needs_compact_compiler_settings(self):
        flags = ("SIZE", "ASSERTIONS_SILENT", "CHECKS_SILENT")
        result = self.configure("ON", "OFF", "partitions.csv", flags)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("bluetooth/compact.defaults", result.stderr)
        self.assertIn("sdkconfig.stock-bluetooth.defaults", result.stderr)
        logged = self.configure("ON", "OFF", "partitions.csv", flags, no_stack_log=False)
        self.assertNotEqual(logged.returncode, 0)
        self.assertIn("Bluedroid logs", logged.stderr)
        for missing in flags:
            with self.subTest(missing=missing):
                result = self.configure("ON", "OFF", "partitions.csv",
                                        [flag for flag in flags if flag != missing])
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("fresh PXA_FIRMWARE_BUILD_ROOT", result.stderr)

    def test_auto_includes_dual_mode_radio_and_stock_size_profile(self):
        result = self.configure("AUTO", "OFF", "partitions.csv", ("SIZE", "ASSERTIONS_SILENT", "CHECKS_SILENT"))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("esp32s31.defaults", result.stderr)
        self.assertIn("sdkconfig.stock-bluetooth.defaults", result.stderr)

    def test_large_layout_and_bluetooth_disabled_keep_board_optimization(self):
        result = self.configure("ON", "ON", "partitions-large-app.csv")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("sdkconfig.large-app.defaults", result.stderr)
        self.assertNotIn("compact.defaults", result.stderr)
        result = self.configure("OFF", "OFF", "partitions.csv")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertNotIn(".defaults", result.stderr)

    def test_reusing_the_other_partition_layout_fails(self):
        for large, old in (("ON", "partitions.csv"), ("OFF", "partitions-large-app.csv")):
            with self.subTest(large=large):
                result = self.configure("ON", large, old)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("partition layout", result.stderr)


if __name__ == "__main__":
    unittest.main()

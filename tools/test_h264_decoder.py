"""Exercise H.264 decoder selection without ESP-IDF or the vendor binaries."""

import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


SELECTOR = Path(__file__).resolve().parents[1] / "firmware/cmake/h264_decoder.cmake"


class DecoderSelectionTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        cmake = self.root / "firmware/cmake"
        cmake.mkdir(parents=True)
        shutil.copyfile(SELECTOR, cmake / SELECTOR.name)
        self.probe = cmake / "probe.cmake"
        self.probe.write_text(
            'include("${CMAKE_CURRENT_LIST_DIR}/h264_decoder.cmake")\n'
            'file(WRITE "${CMAKE_CURRENT_LIST_DIR}/selected.txt" "${pxa_esp_openh264_dir}")\n'
        )

    def package(self, location):
        for target in ("esp32p4", "esp32s31"):
            (location / "libs" / target).mkdir(parents=True)
        (location / "include").mkdir()
        for name in ("CMakeLists.txt", "LICENSE", "include/esp_openh264_dec.h"):
            (location / name).touch()
        return location

    def choose(self, chip, *options, env_path=None, success=True):
        env = os.environ.copy()
        env.pop("PXA_ESP_OPENH264_DIR", None)
        if env_path:
            env["PXA_ESP_OPENH264_DIR"] = str(env_path)
        result = subprocess.run(
            ["cmake", f"-DPXA_BOARD_TARGET={chip}", *options, "-P", str(self.probe)],
            env=env, capture_output=True, text=True,
        )
        if success:
            self.assertEqual(result.returncode, 0, result.stderr)
            return self.probe.with_name("selected.txt").read_text()
        self.assertNotEqual(result.returncode, 0)
        return result.stderr

    def test_supported_targets_use_local_package_even_with_old_empty_cache(self):
        local = self.package(self.root / "local/esp_openh264")
        for chip in ("esp32p4", "esp32s31"):
            with self.subTest(chip=chip):
                self.assertEqual(self.choose(chip, "-DPXA_ESP_OPENH264_DIR="), str(local))

    def test_generic_overrides_even_an_explicit_vendor_path(self):
        vendor = self.package(self.root / "reviewed")
        self.assertEqual(self.choose("esp32p4", f"-DPXA_ESP_OPENH264_DIR={vendor}",
                                     "-DPXA_H264_DECODER=generic"), "")

    def test_cache_uses_precedence_over_environment_and_local_path(self):
        path = self.package(self.root / "override")
        env = self.package(self.root / "env")
        self.package(self.root / "local/esp_openh264")
        self.assertEqual(self.choose("esp32s31", env_path=env), str(env))
        self.assertEqual(self.choose("esp32s31", f"-DPXA_ESP_OPENH264_DIR={path}", env_path=env), str(path))

    def test_other_targets_keep_generic_and_reject_explicit_optimized_mode(self):
        vendor = self.package(self.root / "reviewed")
        self.assertEqual(self.choose("esp32s3", env_path=vendor), "")
        error = self.choose("esp32s3", "-DPXA_H264_DECODER=optimized", success=False)
        self.assertIn("supports ESP32-P4 and ESP32-S31 only", error)

    def test_missing_package_reports_the_generic_override(self):
        error = self.choose("esp32s31", success=False)
        self.assertIn("-DPXA_H264_DECODER=generic", error)


if __name__ == "__main__":
    unittest.main()

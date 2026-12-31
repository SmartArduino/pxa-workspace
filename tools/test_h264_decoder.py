"""Exercise H.264 decoder selection without ESP-IDF or the vendor binaries."""

import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


SELECTOR = Path(__file__).resolve().parents[1] / "firmware/cmake/h264_decoder.cmake"
CODECS = SELECTOR.parents[1] / "components/pxa_video_codecs"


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


class S31StackPolicyTests(unittest.TestCase):
    def policy(self, board, rtc=False, internal=None, chip="esp32s31"):
        # Evaluate the component's real board selection without an IDF install.
        with tempfile.TemporaryDirectory() as directory:
            probe = Path(directory) / "probe.cmake"
            probe.write_text("""
cmake_minimum_required(VERSION 3.20)
function(idf_build_get_property result property)
    set(${result} "${${property}}" PARENT_SCOPE)
endfunction()
function(idf_component_register)
endfunction()
function(target_compile_options)
endfunction()
function(target_compile_definitions)
    message(STATUS "definitions=${ARGV}")
endfunction()
function(target_sources)
    message(STATUS "sources=${ARGV}")
endfunction()
function(target_link_options)
    message(STATUS "link=${ARGV}")
endfunction()
include("${codecs}/CMakeLists.txt")
""")
            args = ["cmake", f"-Dcodecs={CODECS}", f"-DPXA_BOARD_ID={board}", f"-DIDF_TARGET={chip}",
                    "-DPXA_USE_ESP_OPENH264=ON", f"-DCONFIG_ESP_SYSTEM_ALLOW_RTC_FAST_MEM_AS_HEAP={int(rtc)}"]
            if internal is not None:
                args.append(f"-DPXA_S31_H264_INTERNAL_STACK={int(internal)}")
            result = subprocess.run([*args, "-P", str(probe)], text=True, capture_output=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            return result.stdout

    def test_gamekit_memory_defaults(self):
        settings = (CODECS.parents[1] / "boards/doit-gamekit-2/sdkconfig.defaults").read_text().splitlines()
        self.assertIn("# CONFIG_ESP_SYSTEM_ALLOW_RTC_FAST_MEM_AS_HEAP is not set", settings)
        self.assertIn("CONFIG_PXADB_INPUT_STACK_PSRAM=y", settings)
        defaults = self.policy("doit-gamekit-2")
        self.assertIn("PXA_S31_H264_INTERNAL_STACK=1", defaults)
        self.assertIn("ESP_OPENH264_DEC_MODE_MAX_SPEED", defaults)
        external = self.policy("doit-gamekit-2", internal=False)
        self.assertNotIn("PXA_S31_H264_INTERNAL_STACK=1", external)
        self.assertIn("PXA_GAMEKIT_SHARE_DECODE_CORE=1", external)
        self.assertIn("--wrap=esp_pthread_set_cfg", external)

    def test_other_s31_boards_can_opt_in_without_gamekit_priorities(self):
        for board in ("esp-mosaico", "esp32s31-korvo-1", "doit-esp32s31-devkit"):
            with self.subTest(board=board):
                self.assertNotIn("PXA_S31_H264_INTERNAL_STACK=1", self.policy(board))
                enabled = self.policy(board, internal=True)
                self.assertIn("PXA_S31_H264_INTERNAL_STACK=1", enabled)
                self.assertNotIn("PXA_GAMEKIT_SHARE_DECODE_CORE=1", enabled)
                self.assertNotIn("PXA_GAMEKIT_BOX420_360=1", enabled)
                self.assertIn("--wrap=esp_pthread_set_cfg", enabled)

    def test_rtc_protection_is_independent_of_parser(self):
        rtc = self.policy("future-s31", rtc=True, internal=False)
        self.assertIn("src/video_thread_stack.c", rtc)
        self.assertIn("--wrap=esp_pthread_set_cfg", rtc)
        self.assertNotIn("--wrap=esp_pthread_set_cfg", self.policy("future-s31"))

    def test_p4_boards_opt_in_to_the_thread_stack_policy(self):
        # ESPP4-A places decoder threads itself. Other P4 boards keep the
        # vendor defaults, and the S31 switch never applies to P4.
        espp4 = self.policy("espp4-a", rtc=True, internal=True, chip="esp32p4")
        self.assertIn("src/video_thread_stack.c", espp4)
        self.assertIn("--wrap=esp_pthread_set_cfg", espp4)
        other = self.policy("m5stack-tab5", rtc=True, internal=True, chip="esp32p4")
        self.assertNotIn("--wrap=esp_pthread_set_cfg", other)
        for output in (espp4, other):
            self.assertNotIn("PXA_S31_H264_INTERNAL_STACK=1", output)


if __name__ == "__main__":
    unittest.main()

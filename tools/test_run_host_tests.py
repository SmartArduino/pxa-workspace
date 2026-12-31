"""Check test discovery, the exception lists and failure reporting."""
import contextlib
import io
from pathlib import Path
import tempfile
import unittest
from unittest import mock

import run_host_tests as runner


class RunHostTests(unittest.TestCase):
    def test_exception_lists_name_existing_tests(self):
        # A renamed test must not silently keep, or lose, its exception.
        discovered = set(runner.discover())
        self.assertIn("tools/test_run_host_tests.py", discovered)
        for path in [*runner.CALLER_INPUT, *runner.MODULES, *runner.MANAGED_INDIRECT]:
            with self.subTest(path=path):
                self.assertIn(path, discovered)

    def run_scripts(self, scripts, *arguments):
        with tempfile.TemporaryDirectory() as directory:
            for name, text in scripts.items():
                Path(directory, name).write_text(text)
            output = io.StringIO()
            with mock.patch.object(runner, "ROOT", Path(directory)), \
                    mock.patch.object(runner, "discover", return_value=sorted(scripts)), \
                    contextlib.redirect_stdout(output):
                status = runner.main(["--jobs", "2", *arguments])
        return status, output.getvalue()

    def test_failure_and_timeout_are_reported(self):
        status, output = self.run_scripts({
            "test_good.sh": "true\n",
            "test_bad.py": "print('details'); raise SystemExit(3)\n",
        })
        self.assertEqual(status, 1)
        self.assertIn("details\nexit status 3", output)
        self.assertIn("1 passed, 1 failed, 0 skipped", output)
        status, output = self.run_scripts({"test_slow.sh": "exec sleep 30\n"}, "--timeout", "0.2")
        self.assertEqual(status, 1)
        self.assertIn("no result after 0.2 s", output)

    def test_strict_rejects_a_missing_dependency_only(self):
        script = {"test_a.sh": "true\n"}
        with mock.patch.object(runner, "missing_dependency", return_value="needs a library"):
            self.assertEqual(self.run_scripts(script)[0], 0)
            self.assertEqual(self.run_scripts(script, "--strict")[0], 1)
            with mock.patch.dict(runner.CALLER_INPUT, {"test_a.sh": "needs an input"}):
                self.assertEqual(self.run_scripts(script, "--strict")[0], 0)


if __name__ == "__main__":
    unittest.main()

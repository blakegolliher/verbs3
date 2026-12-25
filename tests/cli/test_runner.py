# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
"""What run.py takes for a success, and that it leaves out no fixture."""

import os
import pathlib
import shutil
import subprocess
import sys
import tempfile
import textwrap
import unittest

RUNNER = pathlib.Path(__file__).resolve().parent / "run.py"

# The start of every module that these tests let run. `log` shows what ran.
PRELUDE = """
import unittest

def log(text):
    with open("log", "a") as file:
        file.write(text + "\\n")
"""


class RunnerTest(unittest.TestCase):
    """Lets run.py run small modules in a directory of their own."""

    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.directory = pathlib.Path(directory.name)

    def run_module(self, code, *names, runner=RUNNER):
        """Lets run.py run a module with this code, and returns the result."""
        text = PRELUDE + textwrap.dedent(code)
        (self.directory / "example.py").write_text(text, encoding="utf-8")
        environment = {
            **os.environ,
            "PYTHONPATH": str(self.directory),
            "PYTHONDONTWRITEBYTECODE": "1",
        }
        command = [sys.executable, runner, *(names or ["example"])]
        return subprocess.run(command,
                              cwd=self.directory,
                              env=environment,
                              timeout=30,
                              text=True,
                              stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT,
                              check=False)

    def log(self):
        """Returns what the module logged, in order."""
        return (self.directory / "log").read_text(encoding="utf-8").split()

    def assert_failed(self, result, *reasons):
        self.assertEqual(result.returncode, 1, result.stdout)
        for reason in reasons:
            self.assertIn(reason, result.stdout)


class Fixtures(RunnerTest):
    """Modules and classes that set something up and tear it down."""

    MODULE_FIXTURE = """
        def setUpModule():
            log("module")
            unittest.addModuleCleanup(log, "module-cleanup")

        def tearDownModule():
            log("module-end")
        """
    CLASSES = """
        class First(unittest.TestCase):

            @classmethod
            def setUpClass(cls):
                log("class")
                cls.addClassCleanup(log, "class-cleanup")

            @classmethod
            def tearDownClass(cls):
                log("class-end")

            def test_1(self):
                log("1")

            def test_2(self):
                log("2")

        class Second(unittest.TestCase):

            def test_3(self):
                log("3")
        """

    def test_every_fixture_is_used_once_and_in_order(self):
        result = self.run_module(self.MODULE_FIXTURE + self.CLASSES)
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("Tests: 3, problems: 0", result.stdout)
        self.assertEqual(self.log(), [
            "module", "class", "1", "2", "class-end", "class-cleanup", "3",
            "module-end", "module-cleanup"
        ])

    def test_a_class_with_a_fixture_stays_together(self):
        result = self.run_module(self.CLASSES)
        self.assertEqual(result.returncode, 0, result.stdout)
        log = self.log()
        # This one runs at the same time as the others.
        self.assertEqual(log.count("3"), 1)
        log.remove("3")
        self.assertEqual(log, ["class", "1", "2", "class-end", "class-cleanup"])

    def test_a_broken_fixture_is_a_failure(self):
        working = self.MODULE_FIXTURE + self.CLASSES
        for step in ("module", "module-end", "class", "class-end"):
            with self.subTest(step):
                broken = working.replace(f'log("{step}")',
                                         'raise RuntimeError("it is broken")')
                self.assertNotEqual(broken, working)
                self.assert_failed(self.run_module(broken), "it is broken")

    def test_a_fixture_that_skips_is_a_failure(self):
        skipping = self.CLASSES.replace(
            'log("class")', 'raise unittest.SkipTest("no network")')
        self.assert_failed(self.run_module(skipping), "skipped: no network",
                           "0 of 2 tests ran")


class Outcomes(RunnerTest):
    """What a test can do, and what run.py says then."""

    def run_test(self, body, decorator="unittest.skipIf(False, '')"):
        """Lets run.py run a single test with this body."""
        return self.run_module(f"""
            class Example(unittest.TestCase):

                @{decorator}
                def test(self):
                    {body}
            """)

    def test_success(self):
        result = self.run_test("pass")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("ok    example.Example.test", result.stdout)
        self.assertIn("Tests: 1, problems: 0", result.stdout)

    def test_failures(self):
        self.assert_failed(self.run_test("self.fail('no good')"), "no good")
        self.assert_failed(self.run_test("raise OSError('oops')"), "oops")
        self.assert_failed(
            self.run_test("with self.subTest(1): self.fail('part')"), "part")

    def test_a_skipped_test_is_a_failure(self):
        self.assert_failed(self.run_test("self.skipTest('no time')"),
                           "skipped: no time")
        self.assert_failed(self.run_test("pass", "unittest.skip('later')"),
                           "skipped: later")

    def test_an_expected_failure_has_to_fail(self):
        result = self.run_test("self.fail()", "unittest.expectedFailure")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assert_failed(self.run_test("pass", "unittest.expectedFailure"),
                           "succeeded, but is expected to fail")

    def test_no_tests_are_a_failure(self):
        self.assert_failed(self.run_module(""), "there are no tests")
        self.assert_failed(self.run_module("", "example.Missing"), "Missing")
        self.assert_failed(self.run_module("import missing_module"),
                           "missing_module")


class MissingModules(RunnerTest):
    """A copy of the real run.py, with modules that it doesn't expect."""

    CODE = """
        class Example(unittest.TestCase):

            def test(self):
                pass
        """

    def setUp(self):
        super().setUp()
        self.copy = self.directory / "copy"
        shutil.copytree(RUNNER.parent, self.copy)

    def run_copy(self):
        return self.run_module(self.CODE, runner=self.copy / "run.py")

    def test_a_missing_module_is_a_failure(self):
        result = self.run_copy()
        self.assertEqual(result.returncode, 0, result.stdout)
        (self.copy / "test_multipart.py").rename(self.copy / "multipart.py")
        self.assert_failed(self.run_copy(), "test_multipart.py is missing")

    def test_a_forgotten_module_is_a_failure(self):
        (self.copy / "test_new.py").write_text("", encoding="utf-8")
        self.assert_failed(self.run_copy(),
                           "test_new.py is not in the list of run.py")


if __name__ == "__main__":
    unittest.main()

# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
"""Runs the command-line tests, several at the same time.

A test that is skipped, that succeeds although it is expected to fail, or that
isn't there is a failure too.

Usage: VERBS3=build/verbs3 python3 tests/cli/run.py [module, class or test ...]
"""

from concurrent import futures
import os
import pathlib
import sys
import time
import unittest

DIRECTORY = pathlib.Path(__file__).resolve().parent

# Everything that has to be here. This way no test can get lost unnoticed, and
# none can be forgotten.
MODULES = [
    "test_bench",
    "test_download",
    "test_interrupt",
    "test_multipart",
    "test_options",
    "test_permissions",
    "test_plan",
    "test_proof",
    "test_rdma_libraries",
    "test_runner",
    "test_scripts",
    "test_servers",
    "test_signing",
    "test_sync",
    "test_versioning",
]


def wrong_modules():
    """Returns what is wrong with the list above, one text for each module."""
    found = {path.stem for path in DIRECTORY.glob("test_*.py")}
    missing = [name for name in MODULES if name not in found]
    forgotten = sorted(found - set(MODULES))
    return ([f"{name}.py is missing" for name in missing] +
            [f"{name}.py is not in the list of run.py" for name in forgotten])


def tests_in(suite):
    """Yields every single test of a suite of suites."""
    for item in suite:
        if isinstance(item, unittest.TestSuite):
            yield from tests_in(item)
        else:
            yield item


def owner_of_fixture(test):
    """Returns the name of the module or class whose fixture this test needs.

    If there is no such fixture, returns the name of the test itself.
    """
    test_class = type(test)
    module = sys.modules[test_class.__module__]
    if hasattr(module, "setUpModule") or hasattr(module, "tearDownModule"):
        return module.__name__
    for name in ("setUpClass", "tearDownClass"):
        method = getattr(test_class, name).__func__
        if method is not getattr(unittest.TestCase, name).__func__:
            return f"{module.__name__}.{test_class.__qualname__}"
    return test.id()


def groups_of(tests):
    """Returns the tests in lists that can run at the same time, by name.

    Tests with a common fixture are in the same list, so that it is set up and
    torn down once.
    """
    groups = {}
    for test in tests:
        groups.setdefault(owner_of_fixture(test), []).append(test)
    return groups


def run(name, tests):
    """Runs these tests in order, prints one line, and returns the problems."""
    result = unittest.TestResult()
    start = time.monotonic()
    # The suite takes care of the fixtures. Calling the tests wouldn't.
    unittest.TestSuite(tests).run(result)
    problems = [
        f"{test.id()}\n{text}" for test, text in result.failures + result.errors
    ]
    problems += [
        f"{test.id()}\nskipped: {reason}" for test, reason in result.skipped
    ]
    problems += [
        f"{test.id()}\nsucceeded, but is expected to fail"
        for test in result.unexpectedSuccesses
    ]
    if result.testsRun != len(tests):
        problems.append(f"{name}\n{result.testsRun} of {len(tests)} tests ran")
    outcome = "FAIL" if problems else "ok  "
    print(f"{outcome}  {name} ({time.monotonic() - start:.1f} s)", flush=True)
    return problems


def separate_cleanups(tests):
    """Makes cls.addClassCleanup() work although classes run at the same time.

    In older versions of Python, such as 3.9, all classes share one list. Then
    the first class that ends runs the cleanups of the others.
    """
    for test_class in {type(test) for test in tests}:
        # Newer versions do just this.
        # pylint: disable-next=protected-access
        test_class._class_cleanups = []


def main(names):
    """Runs the tests with these names, or all, and returns the exit code."""
    problems = wrong_modules()
    loader = unittest.defaultTestLoader
    tests = list(tests_in(loader.loadTestsFromNames(names or MODULES)))
    if not tests:
        problems.append("there are no tests")
    separate_cleanups(tests)
    groups = groups_of(tests)
    # They mostly wait, and each has a store and a directory of its own.
    with futures.ThreadPoolExecutor(min(8, 2 * (os.cpu_count() or 1))) as pool:
        for found in pool.map(run, groups.keys(), groups.values()):
            problems += found
    for problem in problems:
        print(f"\n{problem}")
    print(f"Tests: {len(tests)}, problems: {len(problems)}")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))

# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
"""Runs the command-line tests, several at the same time. Fails also if a test
is skipped or none is found.

Usage: VERBS3=build/verbs3 python3 tests/cli/run.py [module, class or test ...]
"""

import os
import sys
import time
import unittest
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path


def tests_in(suite):
    for item in suite:
        if isinstance(item, unittest.TestSuite):
            yield from tests_in(item)
        else:
            yield item


def run(test):
    """Returns the problems of this test, and prints one line."""
    result = unittest.TestResult()
    start = time.monotonic()
    test.run(result)
    problems = [text for _, text in result.failures + result.errors]
    problems += [f"skipped: {reason}" for _, reason in result.skipped]
    if result.testsRun != 1:
        problems.append("the test did not run")
    outcome = "FAIL" if problems else "ok  "
    print(f"{outcome}  {test.id()} ({time.monotonic() - start:.1f} s)", flush=True)
    return [f"{test.id()}\n{text}" for text in problems]


def main(names):
    loader = unittest.defaultTestLoader
    here = str(Path(__file__).parent)
    tests = list(tests_in(loader.loadTestsFromNames(names) if names else loader.discover(here)))
    # They mostly wait, and each has a store and a directory of its own.
    with ThreadPoolExecutor(min(8, 2 * (os.cpu_count() or 1))) as pool:
        problems = [problem for found in pool.map(run, tests) for problem in found]
    for problem in problems:
        print(f"\n{problem}")
    print(f"{len(tests)} tests, {len(problems)} problems")
    sys.exit(0 if tests and not problems else 1)


if __name__ == "__main__":
    main(sys.argv[1:])

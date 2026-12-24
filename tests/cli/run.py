# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
"""Runs the command-line tests. Fails also if a test is skipped or none is found.

Usage: VERBS3=build/verbs3 python3 tests/cli/run.py [module, class or test ...]
"""

import sys
import unittest
from pathlib import Path


def main(names):
    here = Path(__file__).parent
    loader = unittest.defaultTestLoader
    suite = loader.loadTestsFromNames(names) if names else loader.discover(str(here))
    result = unittest.TextTestRunner(verbosity=2).run(suite)
    if result.testsRun == 0 or result.skipped:
        sys.exit(f"FAILED: {result.testsRun} tests ran, {len(result.skipped)} were skipped")
    sys.exit(not result.wasSuccessful())


if __name__ == "__main__":
    main(sys.argv[1:])

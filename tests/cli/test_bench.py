# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
"""Runs a whole benchmark.

tests/bench_test.cc has the tests of what it counts.
"""

import re
import unittest

from cli_test import CliTest, KIB
from fake_s3 import error


class BenchTest(CliTest):
    """Lets verbs3 bench run for a second."""

    def test_table_and_retries(self):
        failures = {"PUT": 2, "GET": 1}

        def fail_some(request):
            if failures.get(request.method) and request.key.endswith("/000003"):
                failures[request.method] -= 1
                return error(503, "SlowDown", "later")
            return None

        self.store.hook = fail_some
        result = self.tcp("bench", "s3://bucket/x/", "--part-size", 64 * KIB,
                          "--duration", 1)
        self.assert_succeeded(result)
        number = r" +[0-9]+\.[0-9]+"
        for label in ("Throughput (GB/s)", "Throughput (Gb/s)",
                      "Latency p50 (ms)", "Latency p99 (ms)",
                      "CPU cores, whole machine", "CPU cores per 10 GB/s",
                      "CPU cores, verbs3 only"):
            self.assertRegex(result.out,
                             "(?m)^" + re.escape(label) + number + number + "$")
        self.assertRegex(result.out, r"(?m)^Retries +2 +1$")
        self.assertIn("The latency is that of the last attempt", result.out)
        self.assertIn("1 request had to be retried, 2 times in all:",
                      result.out)
        self.assertNotIn("NIC counters", result.out)
        self.assertEqual(self.store.objects, {})


if __name__ == "__main__":
    unittest.main()

# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
"""What the program says about its buffers before it writes anything.

tests/plan_test.cc tests the plan itself.
"""

import unittest

import cli_test
import fake_s3

GIB = 1024 * cli_test.MIB


def refuse_writes(request):
    """Refuses every upload. This is a hook."""
    if request.method in ("PUT", "POST"):
        return fake_s3.error(403, "AccessDenied", "no")
    return None


class PlanTest(cli_test.CliTest):
    """Runs commands whose buffers depend on the size of the job."""

    def file(self, size):
        """Creates a sparse file, and returns its path."""
        path = self.directory / "file"
        with open(path, "wb") as file:
            file.truncate(size)
        return path

    def test_small_jobs(self):
        cases = (
            (0, r"1 request slots, with buffers for up to 0 B each \(2.0 MiB"),
            (5 * cli_test.MIB, r"1 request slots, .* 5.0 MiB each \(6.0 MiB"),
            (5 * cli_test.MIB + 1,
             r"2 request slots, .* 5.0 MiB each \(12.0 MiB"),
        )
        for size, buffers in cases:
            with self.subTest(size):
                result = self.verbs3("cp", self.file(size), "s3://bucket/a",
                                     "--transport", "tcp", "--part-size",
                                     5 * cli_test.MIB)
                self.assert_succeeded(result)
                self.assertRegex(result.out, buffers)
                self.assertNotIn("Note:", result.out)

    def test_most_parts_that_s3_allows(self):
        self.store.hook = refuse_writes
        path = self.file(10000 * 5 * cli_test.MIB + 1)
        result = self.tcp("cp", path, "s3://bucket/a", "--part-size",
                          5 * cli_test.MIB)
        self.assert_failed(result, "AccessDenied")
        self.assertIn(
            "Part size raised to 6.0 MiB, because S3 allows at most 10,000 "
            "parts per object.", result.out)

    def test_impossible_settings_are_refused_before_the_first_write(self):
        huge = ("--transport", "tcp", "--threads", 1024, "--concurrency", 1024,
                "--part-size", "4095MiB")
        commands = (
            ("bench", "s3://bucket/x/"),
            ("cp", self.file(9 << 40), "s3://bucket/a"),
        )
        for command in commands:
            with self.subTest(command[0]):
                self.assert_failed(self.verbs3(*command, *huge),
                                   "buffers .* need .* of memory is available")
        methods = {request.method for request in self.store.requests}
        self.assertEqual(methods - {"GET", "HEAD"}, set())

    def test_parts_that_no_token_can_describe(self):
        result = self.tcp("cp", self.file(10 * cli_test.KIB), "s3://bucket/a",
                          "--part-size", 5 * GIB)
        self.assert_failed(result, "--part-size can be at most 4 GiB - 64 KiB")
        self.assertEqual(self.store.requests, [])


if __name__ == "__main__":
    unittest.main()

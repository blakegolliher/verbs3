# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
"""The base of the command-line tests: runs the real program against FakeS3.

Usage: VERBS3=build/verbs3 python3 tests/cli/run.py [file or name ...]
"""

from __future__ import annotations

from collections.abc import Callable
import os
import pathlib
import subprocess
import tempfile
import threading
from typing import Any, NamedTuple
import unittest

import fake_s3

BINARY = pathlib.Path(os.environ["VERBS3"]).resolve()
KIB = 1024
MIB = 1024 * KIB

# A sanitizer's report must not look like an ordinary failure, which is 1.
SANITIZERS = {
    name: os.environ.get(name, "") + " exitcode=99"
    for name in ("ASAN_OPTIONS", "LSAN_OPTIONS", "TSAN_OPTIONS",
                 "UBSAN_OPTIONS")
}


class Result(NamedTuple):
    """How a run of the program ended.

    Attributes:
        code: The exit code.
        out: What it wrote to stdout.
        err: What it wrote to stderr.
    """

    code: int
    out: str
    err: str


class CliTest(unittest.TestCase):
    """Has a directory and a fake store of its own, and runs the program.

    Attributes:
        directory: An empty directory, which is deleted at the end.
        store: The store that the program uses.
    """

    maxDiff = 2000

    def setUp(self) -> None:
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.directory = pathlib.Path(directory.name)
        self.store = fake_s3.FakeS3()
        thread = threading.Thread(target=self.store.serve_forever,
                                  args=(0.02,),
                                  daemon=True)
        thread.start()
        self.addCleanup(thread.join)
        self.addCleanup(self.store.server_close)
        self.addCleanup(self.store.shutdown)

    def environment(self) -> dict[str, str]:
        """Returns all environment variables that the program gets.

        It gets no others of the user, so that no test can reach a real store.
        """
        return {
            **SANITIZERS,
            "PATH": os.defpath,
            "HOME": str(self.directory),
            "AWS_REGION": "us-east-1",
            "AWS_ACCESS_KEY_ID": "fake",
            "AWS_SECRET_ACCESS_KEY": "fake",
            "AWS_ENDPOINT_URL": self.store.endpoint,
            "AWS_ENDPOINT_URL_S3": self.store.endpoint,
        }

    def verbs3(self,
               *args: object,
               while_running: Callable[[subprocess.Popen], Any] | None = None,
               timeout: float = 40) -> Result:
        """Runs the program, which must neither crash nor hang.

        Args:
            *args: The command line.
            while_running: Gets called with the process right after the start.
            timeout: After how many seconds the test fails.

        Returns:
            The exit code and the output.
        """
        command = [str(BINARY), *map(str, args)]
        with subprocess.Popen(command,
                              env=self.environment(),
                              stdout=subprocess.PIPE,
                              stderr=subprocess.PIPE,
                              text=True,
                              errors="replace") as process:
            try:
                if while_running:
                    while_running(process)
                out, err = process.communicate(timeout=timeout)
            finally:
                if process.poll() is None:
                    process.kill()
        self.assertEqual(self.store.failures, [], "the fake store failed")
        self.assertGreaterEqual(process.returncode, 0,
                                f"killed by a signal\n{out}{err}")
        self.assertNotEqual(process.returncode, 99,
                            f"a sanitizer found something\n{out}{err}")
        return Result(process.returncode, out, err)

    def tcp(self, command: str, *args: object, **options: Any) -> Result:
        """Runs a command over TCP and with little concurrency.

        Args:
            command: The command of verbs3, such as "cp".
            *args: Its arguments. They can ask for more concurrency.
            **options: See verbs3().

        Returns:
            The exit code and the output.
        """
        return self.verbs3(command, "--transport", "tcp", "--threads", 1,
                           "--concurrency", 2, *args, **options)

    def assert_succeeded(self, result: Result) -> None:
        """Checks that the program ended without an error."""
        self.assertEqual(result.code, 0, self.describe(result))

    def assert_failed(self, result: Result, reason: str, code: int = 1) -> None:
        """Checks the exit code, and that a pattern matches the message."""
        self.assertEqual(result.code, code, self.describe(result))
        self.assertRegex(result.err, reason, self.describe(result))

    def describe(self, result: Result) -> str:
        """Returns everything that is known about a run, for error messages."""
        sent = list(map(str, self.store.requests))
        if len(sent) > 40:
            sent[20:-20] = [f"... {len(sent) - 40} more ..."]
        requests = "\n".join(sent)
        return (f"exit code {result.code}\n{result.out}{result.err}\n"
                f"requests:\n{requests}")

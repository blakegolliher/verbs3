# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
"""The servers that tests/store.sh starts do what it expects of them.

A defect of theirs must not look like a success.
"""

import pathlib
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import unittest
import urllib.error
import urllib.parse
import urllib.request

import fake_s3

ROOT = pathlib.Path(__file__).resolve().parents[2]


class Servers(unittest.TestCase):
    """tests/flaky_proxy.py and tests/ignores_token.py."""

    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        # What the server under test prints.
        self.log = pathlib.Path(directory.name) / "log"
        self.store = fake_s3.FakeS3()
        threading.Thread(target=self.store.serve_forever,
                         args=(0.02,),
                         daemon=True).start()
        self.addCleanup(self.store.server_close)
        self.addCleanup(self.store.shutdown)

    def logged(self):
        """Returns what the server has printed so far."""
        return self.log.read_text(encoding="utf-8")

    def start(self, script, *args):
        """Starts a server, and returns its process and the URL of an object."""
        with self.log.open("w", encoding="utf-8") as log:
            process = subprocess.Popen(
                [sys.executable, ROOT / "tests" / script, *args],
                stdout=log,
                stderr=subprocess.STDOUT)
        self.addCleanup(process.wait)
        self.addCleanup(process.kill)
        self.assertTrue(
            fake_s3.wait_until(lambda: "listening on" in self.logged()))
        port = self.logged().split()[2]
        return process, f"http://127.0.0.1:{port}/bucket/key"

    def assert_ends_cleanly(self, process):
        process.send_signal(signal.SIGTERM)
        self.assertEqual(process.wait(5), 0, self.logged())
        self.assertNotIn("Traceback", self.logged())

    def test_proxy_forwards(self):
        self.store.put("key", b"data")
        process, url = self.start("flaky_proxy.py", self.store.endpoint,
                                  "127.0.0.1")
        with urllib.request.urlopen(url, timeout=5) as reply:
            self.assertEqual(reply.read(), b"data")
        self.assert_ends_cleanly(process)

    def test_proxy_closes_when_a_reply_ends_too_early(self):
        for headers in ({}, {"Transfer-Encoding": "chunked"}):
            with self.subTest(headers=headers):
                reply = fake_s3.Reply(body=b"4\r\ndata",
                                      headers=headers,
                                      length=None if headers else 100)
                self.store.hook = fake_s3.answer_only(lambda _: True, reply)
                process, url = self.start("flaky_proxy.py", self.store.endpoint,
                                          "127.0.0.1")
                errors = (urllib.error.URLError, ConnectionError)
                with self.assertRaises(errors):
                    urllib.request.urlopen(url, timeout=5)
                self.assertTrue(
                    fake_s3.wait_until(
                        lambda: "middle of a message" in self.logged()))
                self.assert_ends_cleanly(process)

    def test_server_that_ignores_tokens(self):
        process, url = self.start("ignores_token.py", "127.0.0.1")
        upload = urllib.request.Request(url,
                                        method="PUT",
                                        headers={"x-amz-rdma-token": "token"},
                                        data=b"")
        with urllib.request.urlopen(upload, timeout=5) as reply:
            self.assertEqual(reply.status, 200)
            self.assertTrue(reply.headers["ETag"])
        self.assertIn("PUT /bucket/key with a token, 0 bytes\n", self.logged())
        self.assert_ends_cleanly(process)

    def test_servers_report_their_defects(self):
        servers = (("ignores_token.py", "127.0.0.1"),
                   ("flaky_proxy.py", self.store.endpoint, "127.0.0.1"))
        for script, *args in servers:
            with self.subTest(script):
                process, url = self.start(script, *args)
                address = ("127.0.0.1", urllib.parse.urlsplit(url).port)
                with socket.create_connection(address, timeout=5) as client:
                    client.sendall(b"PUT /bucket/key HTTP/1.1\r\n"
                                   b"Content-Length: many\r\n\r\n")
                    self.assertEqual(client.recv(100), b"")
                process.send_signal(signal.SIGTERM)
                self.assertEqual(process.wait(5), 1)
                self.assertIn("ValueError", self.logged())

    def test_proxy_lets_every_request_through_at_last(self):
        self.store.put("key", b"data")
        process, url = self.start("flaky_proxy.py", self.store.endpoint,
                                  "127.0.0.1")
        request = urllib.request.Request(url,
                                         headers={"x-amz-rdma-token": "token"})
        failures = 0
        for _ in range(100):
            try:
                with urllib.request.urlopen(request, timeout=5) as reply:
                    self.assertEqual(reply.read(), b"data")
            except (urllib.error.URLError, ConnectionError):
                failures += 1
        self.assertEqual(failures, 2)
        self.assert_ends_cleanly(process)


if __name__ == "__main__":
    unittest.main()

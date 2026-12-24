# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
"""verbs3 cp from the store: a file appears only if it is complete and right."""

import dataclasses

from cli_test import CliTest, MIB
from fake_s3 import Reply

OLD = b"what was there before"


class DownloadTest(CliTest):
    def setUp(self):
        super().setUp()
        self.target = self.directory / "target"
        self.target.write_bytes(OLD)

    def download(self, **options):
        return self.tcp("cp", "s3://bucket/key", self.target, "--part-size", "5M", **options)

    def change_replies(self, method, **changes):
        """Replaces fields of every reply to requests of this method for the object."""
        def hook(request):
            if request.method != method or not request.key:
                return None
            return dataclasses.replace(self.store.perform(request), **changes)
        self.store.hook = hook

    def assert_downloaded(self, result, data):
        self.assert_succeeded(result)
        self.assertEqual(self.target.read_bytes(), data)
        self.assert_no_leftovers()

    def assert_refused(self, result, reason):
        self.assert_failed(result, reason)
        self.assertEqual(self.target.read_bytes(), OLD)
        self.assert_no_leftovers()

    def assert_no_leftovers(self):
        self.assertEqual([p.name for p in self.directory.iterdir()], ["target"])


class ObjectLength(DownloadTest):
    """W02: the length from HEAD is right, and exactly that much arrives."""

    def test_object_with_data(self):
        self.store.put("key", b"data")
        self.assert_downloaded(self.download(), b"data")

    def test_empty_object(self):
        self.store.put("key", b"")
        self.assert_downloaded(self.download(), b"")
        self.assertEqual(len(self.store.sent("GET")), 1)

    def test_bad_lengths_are_refused(self):
        self.store.put("key", b"data")
        for length in (None, "", "-4", "+4", "4x", "4 4", "0x4", "four", "4.0",
                       "18446744073709551616", "99999999999999999999999"):
            with self.subTest(length=length):
                self.target.write_bytes(OLD)
                self.store.requests.clear()
                self.change_replies("HEAD", length=length)
                self.assert_refused(self.download(), "(?i)content-length|length|size")
                self.assertEqual(self.store.sent("GET"), [])

    def test_body_for_an_empty_object(self):
        self.store.put("key", b"data")
        self.change_replies("HEAD", length=0)
        self.assert_refused(self.download(), "more than the expected 0 bytes")
        self.assertTrue(self.store.sent("GET"))

    def test_body_longer_than_the_object(self):
        self.store.put("key", b"data")
        self.change_replies("HEAD", length=3)
        self.assert_refused(self.download(), "more than the expected 3 bytes")
        self.assertTrue(self.store.sent("GET"))

    def test_body_shorter_than_the_object(self):
        self.store.put("key", b"data")
        self.change_replies("HEAD", length=5)
        self.assert_refused(self.download(), "4 bytes instead of 5")
        self.assertTrue(self.store.sent("GET"))

    def test_body_cut_off(self):
        self.store.put("key", b"data")
        self.change_replies("GET", body=b"dat", length=4)
        self.assert_refused(self.download(), "key.*127.0.0.1")
        self.assertTrue(self.store.sent("GET"))

    def test_success_without_a_body(self):
        self.store.put("key", b"data")
        self.store.hook = lambda r: Reply(204) if r.method == "GET" else None
        self.assert_refused(self.download(), "0 bytes instead of 4")

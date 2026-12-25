# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
"""A command needs no more permissions than its own requests, and says which one is missing. W12"""

import unittest

from cli_test import CliTest, KIB, MIB
from fake_s3 import Reply, error


class PermissionTest(CliTest):

    def setUp(self):
        super().setUp()
        self.file = self.directory / "file"
        self.file.write_bytes(b"data")
        self.copy = self.directory / "copy"

    def deny(self, *methods, bucket=False):
        """Refuses these methods for objects, or for the bucket itself."""
        def hook(request):
            if request.method in methods and bucket == (request.key == ""):
                return Reply(403, length=0) if request.method == "HEAD" else error(403, "AccessDenied", "not you")
            return None
        self.store.hook = hook


class Copy(PermissionTest):

    def test_no_permission_for_the_bucket_is_needed(self):
        self.deny("GET", "HEAD", bucket=True)
        self.assert_succeeded(self.tcp("cp", self.file, "s3://bucket/a"))
        self.assert_succeeded(self.tcp("cp", "s3://bucket/a", self.copy))
        self.assertEqual(self.copy.read_bytes(), b"data")
        self.assertEqual([r for r in self.store.requests if not r.key], [])

    def test_object_that_nobody_may_read(self):
        self.store.put("a", b"data")
        self.deny("HEAD")
        self.assert_failed(self.tcp("cp", "s3://bucket/a", self.copy), "HEAD s3://bucket/a: HTTP 403")
        self.deny("GET")
        self.assert_failed(self.tcp("cp", "s3://bucket/a", self.copy), "GET s3://bucket/a .*HTTP 403, AccessDenied")
        self.assertFalse(self.copy.exists())

    def test_object_that_nobody_may_write(self):
        self.deny("PUT")
        self.assert_failed(self.tcp("cp", self.file, "s3://bucket/a"), "PUT s3://bucket/a .*HTTP 403, AccessDenied")
        self.assertEqual(self.store.objects, {})

    def test_upload_that_cannot_be_verified(self):
        self.deny("HEAD")
        result = self.tcp("cp", self.file, "s3://bucket/a")
        self.assert_failed(result, "everything was uploaded.*not verified: HEAD s3://bucket/a: HTTP 403")
        self.assertEqual(self.store.objects["a"].data, b"data")

    def test_object_that_is_gone_after_the_upload(self):
        self.store.hook = lambda r: Reply(404, length=0) if r.method == "HEAD" else None
        self.assert_failed(self.tcp("cp", self.file, "s3://bucket/a"), "s3://bucket/a does not exist, although")

    def test_permission_to_list_parts_is_not_needed(self):
        """The cleanup looks whether an upload is gone. If it may not look, it aborts it a second time."""
        self.file.write_bytes(bytes(6 * MIB))

        def hook(request):
            if request.method == "PUT" and request.query["partNumber"] == "2":
                return error(403, "AccessDenied", "no second part")
            if request.method == "GET":
                return error(403, "AccessDenied", "no lists")
            return None
        self.store.hook = hook
        result = self.tcp("cp", self.file, "s3://bucket/a", "--part-size", "5M")
        self.assert_failed(result, "aborted the unfinished upload of a\n.*no second part")
        self.assertEqual(self.store.uploads, {})
        self.assertEqual(len(self.store.sent("DELETE")), 2)

    def test_missing_bucket(self):
        self.store.hook = lambda _: error(404, "NoSuchBucket")
        self.assert_failed(self.tcp("cp", self.file, "s3://bucket/a"), "PUT s3://bucket/a .*HTTP 404, NoSuchBucket")
        self.assert_failed(self.tcp("cp", "s3://bucket/a", self.copy), "no such object: s3://bucket/a")


class Bench(PermissionTest):
    """It opens its connections first, with requests for the bucket."""

    def bench(self):
        return self.tcp("bench", "s3://bucket/x/", "--part-size", 64 * KIB, "--duration", 1)

    def test_permission_for_the_bucket_is_not_needed(self):
        self.deny("HEAD", bucket=True)
        self.assert_succeeded(self.bench())
        self.assertGreaterEqual(len([r for r in self.store.sent("HEAD") if not r.key]), 2)

    def test_missing_bucket(self):
        self.store.hook = lambda request: Reply(404, length=0) if request.method == "HEAD" else None
        self.assert_failed(self.bench(), "HEAD s3://bucket/: HTTP 404")
        self.assertEqual(self.store.sent("PUT"), [])

    def test_objects_that_nobody_may_write(self):
        self.deny("PUT")
        self.assert_failed(self.bench(), "PUT s3://bucket/x/.*HTTP 403, AccessDenied")


if __name__ == "__main__":
    unittest.main()

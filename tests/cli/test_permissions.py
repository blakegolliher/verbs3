# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
"""A command needs only the permissions for its own requests.

If one is missing, the command says which.
"""

import unittest

import cli_test
import fake_s3


def not_found_by_head(request):
    """Answers HEAD as if nothing were there. This is a hook."""
    if request.method == "HEAD":
        return fake_s3.Reply(404, length=0)
    return None


def one_byte_by_head(request):
    """Answers HEAD as if every object were tiny. This is a hook."""
    if request.method == "HEAD":
        return fake_s3.Reply(headers={"ETag": '"x"'}, length=1)
    return None


def no_such_bucket(request):
    """Refuses everything. This is a hook."""
    del request  # They all get the same answer.
    return fake_s3.error(404, "NoSuchBucket")


def refuse_second_part_and_lists(request):
    """Lets an upload and the check of its cleanup fail. This is a hook."""
    if request.method == "PUT" and request.query["partNumber"] == "2":
        return fake_s3.error(403, "AccessDenied", "no second part")
    if request.method == "GET":
        return fake_s3.error(403, "AccessDenied", "no lists")
    return None


class PermissionTest(cli_test.CliTest):
    """Runs commands against a store that refuses some of the requests."""

    def setUp(self):
        super().setUp()
        self.file = self.directory / "file"
        self.file.write_bytes(b"data")
        self.copy = self.directory / "copy"

    def deny(self, *methods, bucket=False):
        """Refuses these methods for objects, or for the bucket itself."""

        def hook(request):
            is_for_bucket = request.key == ""
            if request.method not in methods or is_for_bucket != bucket:
                return None
            if request.method == "HEAD":
                return fake_s3.Reply(403, length=0)
            return fake_s3.error(403, "AccessDenied", "not you")

        self.store.hook = hook


class Copy(PermissionTest):
    """verbs3 cp, in both directions."""

    def test_no_permission_for_the_bucket_is_needed(self):
        self.deny("GET", "HEAD", bucket=True)
        self.assert_succeeded(self.tcp("cp", self.file, "s3://bucket/a"))
        self.assert_succeeded(self.tcp("cp", "s3://bucket/a", self.copy))
        self.assertEqual(self.copy.read_bytes(), b"data")
        keys = {request.key for request in self.store.requests}
        self.assertNotIn("", keys)

    def test_object_that_nobody_may_read(self):
        self.store.put("a", b"data")
        self.deny("HEAD")
        self.assert_failed(self.tcp("cp", "s3://bucket/a", self.copy),
                           "HEAD s3://bucket/a: HTTP 403")
        self.deny("GET")
        self.assert_failed(self.tcp("cp", "s3://bucket/a", self.copy),
                           "GET s3://bucket/a .*HTTP 403, AccessDenied")
        self.assertFalse(self.copy.exists())

    def test_object_that_nobody_may_write(self):
        self.deny("PUT")
        self.assert_failed(self.tcp("cp", self.file, "s3://bucket/a"),
                           "PUT s3://bucket/a .*HTTP 403, AccessDenied")
        self.assertEqual(self.store.objects, {})

    def test_upload_that_cannot_be_verified(self):
        self.deny("HEAD")
        self.assert_failed(
            self.tcp("cp", self.file, "s3://bucket/a"),
            "everything was uploaded.*not verified: "
            "HEAD s3://bucket/a: HTTP 403")
        self.assertEqual(self.store.objects["a"].data, b"data")

    def test_object_that_is_gone_after_the_upload(self):
        self.store.hook = not_found_by_head
        self.assert_failed(
            self.tcp("cp", self.file, "s3://bucket/a"),
            "(?m)^verbs3: s3://bucket/a does not exist, although")

    def test_object_that_has_another_size_after_the_upload(self):
        self.store.hook = one_byte_by_head
        self.assert_failed(
            self.tcp("cp", self.file, "s3://bucket/a"),
            "(?m)^verbs3: s3://bucket/a has 1 bytes instead of 4, although")

    def test_permission_to_list_parts_is_not_needed(self):
        """Tests a cleanup that may not look whether the upload is gone.

        Then it aborts the upload a second time.
        """
        self.file.write_bytes(bytes(6 * cli_test.MIB))
        self.store.hook = refuse_second_part_and_lists
        result = self.tcp("cp", self.file, "s3://bucket/a", "--part-size", "5M")
        self.assert_failed(
            result, "aborted the unfinished upload of a\n.*no second part")
        self.assertEqual(self.store.uploads, {})
        self.assertEqual(len(self.store.sent("DELETE")), 2)

    def test_missing_bucket(self):
        self.store.hook = no_such_bucket
        self.assert_failed(self.tcp("cp", self.file, "s3://bucket/a"),
                           "PUT s3://bucket/a .*HTTP 404, NoSuchBucket")
        self.assert_failed(self.tcp("cp", "s3://bucket/a", self.copy),
                           "no such object: s3://bucket/a")


class Bench(PermissionTest):
    """verbs3 bench, which sends requests for the bucket first.

    That is how it opens its connections.
    """

    def bench(self):
        return self.tcp("bench", "s3://bucket/x/", "--part-size",
                        64 * cli_test.KIB, "--duration", 1)

    def test_permission_for_the_bucket_is_not_needed(self):
        self.deny("HEAD", bucket=True)
        self.assert_succeeded(self.bench())
        keys = [request.key for request in self.store.sent("HEAD")]
        self.assertGreaterEqual(keys.count(""), 2)

    def test_missing_bucket(self):
        self.store.hook = not_found_by_head
        self.assert_failed(self.bench(), "HEAD s3://bucket/: HTTP 404")
        self.assertEqual(self.store.sent("PUT"), [])

    def test_objects_that_nobody_may_write(self):
        self.deny("PUT")
        self.assert_failed(self.bench(),
                           "PUT s3://bucket/x/.*HTTP 403, AccessDenied")


if __name__ == "__main__":
    unittest.main()

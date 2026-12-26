# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
"""Which answers prove that an operation is complete.

A status of 2xx alone doesn't. With 202 the server only accepted the request,
and with 206 it speaks about a part of the object.
"""

import dataclasses
import itertools
import re
import time
import unittest

import cli_test
import fake_s3

PART = 5 * cli_test.MIB


class ProofTest(cli_test.CliTest):
    """Has a store with an older object, which is as large as the new one."""

    def setUp(self):
        super().setUp()
        self.file = self.directory / "file"
        self.file.write_bytes(b"new")
        self.store.put("key", b"old")

    def upload(self):
        return self.tcp("cp", self.file, "s3://bucket/key", "--part-size", PART)

    def answer_with(self, method, status, *query, headers=None):
        """Lets the store do its work, but answer with this status.

        Args:
            method: The method of the requests that get this answer.
            status: The HTTP status.
            *query: Names that the query of these requests must have.
            headers: More headers for the answer.
        """

        def hook(request):
            if request.method != method or not all(name in request.query
                                                   for name in query):
                return None
            reply = self.store.perform(request)
            return dataclasses.replace(reply,
                                       status=status,
                                       headers=reply.headers | (headers or {}))

        self.store.hook = hook

    def assert_unproven(self, result, reason):
        """Checks that the program fails for this reason, and claims nothing."""
        self.assert_failed(result, reason)
        self.assertNotRegex(result.out, "Uploaded|Downloaded|Verified")


class Put(ProofTest):
    """Is the object stored?"""

    UNKNOWN = r"unknown whether the upload of s3://bucket/key succeeded"

    def test_statuses_that_say_so(self):
        """Tests also the two that S3 doesn't use, but other servers may."""
        for status in (200, 201, 204):
            with self.subTest(status):
                self.answer_with("PUT", status)
                self.assert_succeeded(self.upload())

    def test_accepted_is_not_stored(self):
        """Tests a server that keeps the old object, at least for now."""
        self.store.hook = fake_s3.answer_only(lambda r: r.method == "PUT",
                                              fake_s3.Reply(202))
        result = self.upload()
        self.assert_unproven(result, "only accepted.*HTTP 202")
        self.assertRegex(result.err, self.UNKNOWN)
        self.assertEqual(len(self.store.sent("PUT")), 1,
                         "the first request may still be at work")
        self.assertEqual(self.store.objects["key"].data, b"old")

    def test_other_successes(self):
        for status in (203, 205, 206, 207):
            with self.subTest(status):
                self.store.requests.clear()
                self.answer_with("PUT", status)
                result = self.upload()
                self.assert_unproven(result, f"HTTP {status} instead of 200")
                self.assertRegex(result.err, self.UNKNOWN)
                self.assertEqual(len(self.store.sent("PUT")), 1)

    def test_accepted_part(self):
        self.file.write_bytes(bytes(PART + 1))
        self.answer_with("PUT", 202, "partNumber")
        self.assert_unproven(self.upload(), "HTTP 202")
        self.assertEqual(self.store.commits(), [])
        self.assertEqual(self.store.uploads, {})
        self.assertEqual(self.store.objects["key"].data, b"old")

    def test_accepted_completion(self):
        self.file.write_bytes(bytes(PART + 1))
        self.answer_with("POST", 202, "uploadId")
        self.assert_unproven(self.upload(), "unknown whether the multipart")
        self.assertEqual(len(self.store.commits()), 1,
                         "the first request may still be at work")

    def test_start_without_a_proof(self):
        """Tests that this doesn't start several uploads that nobody uses."""
        self.file.write_bytes(bytes(PART + 1))
        for status in (201, 202, 204):
            with self.subTest(status):
                self.store.requests.clear()
                self.answer_with("POST", status, "uploads")
                self.assert_unproven(
                    self.upload(), "may be left in the bucket.*\n.*"
                    f"cannot start a multipart upload of .*HTTP {status}")
                self.assertEqual([r.method for r in self.store.requests],
                                 ["POST"])


class Head(ProofTest):
    """Is this the size of the whole object?"""

    RANGE = {"Content-Range": "bytes 0-2/8"}
    # What a store says about a part of a larger object: status and headers.
    PARTS: tuple[tuple[int, dict[str, str]],
                 ...] = ((206, RANGE), (206, {}), (200, RANGE))

    def test_after_an_upload(self):
        for status, headers in self.PARTS:
            with self.subTest(status=status, headers=headers):
                self.answer_with("HEAD", status, headers=headers)
                self.assert_unproven(self.upload(),
                                     "not verified: HEAD.*whole object")

    def test_before_a_download(self):
        for status, headers in self.PARTS:
            with self.subTest(status=status, headers=headers):
                self.answer_with("HEAD", status, headers=headers)
                result = self.tcp("cp", "s3://bucket/key", self.file)
                self.assert_unproven(result, "HEAD.*whole object")
                self.assertEqual(self.store.sent("GET"), [])
                self.assertEqual(self.file.read_bytes(), b"new")

    def test_accepted(self):
        self.answer_with("HEAD", 202)
        self.assert_unproven(self.upload(), "not verified: HEAD.*HTTP 202")


class Bench(ProofTest):
    """Did a benchmark get whole objects, and delete all of them?"""

    def setUp(self):
        super().setUp()
        self.store.objects.clear()
        # They aren't those of the benchmark, but look like it.
        for key in ("run/mine", "run/verbs3-bench-/000000"):
            self.store.put(key, b"mine")
        self.mine = dict(self.store.objects)

    def bench(self, answer):
        """Runs a short benchmark.

        Args:
            answer: Gets every GET and DELETE of an object, and returns a Reply,
                or None to behave well.
        """

        def hook(request):
            if request.key and request.method in ("GET", "DELETE"):
                return answer(request)
            # So that there are only a few objects.
            time.sleep(0.02 if request.method == "PUT" else 0)
            return None

        self.store.hook = hook
        return self.tcp("bench", "s3://bucket/run/", "--part-size", "4K",
                        "--duration", 1, "--concurrency", 1)

    def left(self):
        """Returns the keys of the benchmark that still exist."""
        return sorted(set(self.store.objects) - set(self.mine))

    def test_download_of_a_part(self):

        def answer(request):
            if request.method != "GET":
                return None
            reply = self.store.perform(request)
            reply.status = 206
            reply.headers["Content-Range"] = "bytes 0-4095/8192"
            return reply

        result = self.bench(answer)
        self.assert_failed(result, "GET s3://bucket/run/.*whole object")
        self.assertNotIn("Throughput", result.out)
        self.assertEqual(len([r for r in self.store.sent("GET") if r.key]), 1)
        self.assertEqual(self.left(), [])

    def test_accepted_deletion(self):
        """Tests that each object is tried, and that the user knows where."""
        result = self.bench(lambda r: fake_s3.Reply(202)
                            if r.method == "DELETE" else None)
        left = self.left()
        prefix = re.escape(left[0].rsplit("/", 1)[0])
        self.assert_failed(
            result, f"could not delete {len(left)} of {len(left)} objects .*"
            f"s3://bucket/{prefix}/: the server only accepted")
        self.assertEqual({r.key for r in self.store.sent("DELETE")}, set(left))
        self.assertEqual({k: self.store.objects[k] for k in self.mine},
                         self.mine)

    def test_deletions_that_are_done(self):
        statuses = itertools.cycle((200, 204, 404))

        def answer(request):
            if request.method != "DELETE":
                return None
            reply = self.store.perform(request)
            reply.status = next(statuses)
            return reply

        self.assert_succeeded(self.bench(answer))
        self.assertEqual(self.left(), [])
        self.assertGreater(len(self.store.sent("DELETE")), 3)


if __name__ == "__main__":
    unittest.main()

# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
"""Ctrl-C in every phase of a command, and failures while cleaning up. W10

The first Ctrl-C ends the command with exit code 130, unless its result is
already published. It still cleans up. The second one ends it at once.
"""

import contextlib
import os
import signal
import threading
import time
import unittest
from pathlib import Path

from cli_test import CliTest, KIB, MIB
from fake_s3 import NO_ANSWER, Reply, error, wait_until

SOON = 8  # seconds: much less than any timeout, but enough for a busy computer


class InterruptTest(CliTest):

    def setUp(self):
        super().setUp()
        self.process = None
        self.reached = threading.Event()  # the request to interrupt has arrived
        self.release = threading.Event()  # it can be answered
        self.addCleanup(self.release.set)

    def hold(self, matches, reply=None):
        """Makes the first request that matches wait, until the test ends."""
        def hook(request):
            if not matches(request) or self.reached.is_set():
                return None
            self.reached.set()
            self.release.wait(30)
            return reply
        self.store.hook = hook

    def interrupt(self, process):
        self.assertTrue(self.reached.wait(20), "the program never got there")
        time.sleep(0.05)
        self.interrupted_at = time.monotonic()
        process.send_signal(signal.SIGINT)

    def run_interrupted(self, command, *args, **options):
        result = self.tcp(command, *args, while_running=self.interrupt, **options)
        self.assertLess(time.monotonic() - self.interrupted_at, SOON, self.describe(result))
        return result

    def tree(self, files=3, size=KIB):
        root = self.directory / "tree"
        root.mkdir()
        for i in range(files):
            (root / f"file-{i}").write_bytes(bytes([i]) * size)
        return root

    def assert_no_upload_left(self):
        self.assertEqual(self.store.uploads, {})


def is_open(path, process):
    """Whether the process has this file or directory open."""
    directory = f"/proc/{process.pid}/fd"
    for name in os.listdir(directory):
        with contextlib.suppress(FileNotFoundError):  # closed in the meantime
            if os.readlink(f"{directory}/{name}") == str(path):
                return True
    return False


def state(process):
    """T if it is stopped"""
    return Path(f"/proc/{process.pid}/stat").read_text().rpartition(")")[2].split()[0]


class BeforePublication(InterruptTest):

    def test_while_reading_the_directory(self):
        root = self.tree(1)
        (root / "link").symlink_to("file-0")  # reported as soon as everything is read
        for i in range(20000):
            (root / f"empty-{i}").touch()

        def interrupt(process):
            wait_until(lambda: is_open(root, process), pause=0.0005)
            process.send_signal(signal.SIGSTOP)
            wait_until(lambda: state(process) == "T")
            self.assertTrue(is_open(root, process), "it had read the directory already")
            process.send_signal(signal.SIGINT)
            process.send_signal(signal.SIGCONT)
        result = self.tcp("sync", root, "s3://bucket/x/", while_running=interrupt)
        self.assert_failed(result, "interrupted", code=130)
        self.assertNotIn("link", result.out + result.err)
        self.assertEqual(self.store.sent("PUT"), [])

    def test_first_page_of_a_listing(self):
        self.hold(lambda r: "list-type" in r.query)
        result = self.run_interrupted("sync", self.tree(), "s3://bucket/x/", "--skip-unchanged")
        self.assert_failed(result, "interrupted", code=130)
        self.assertEqual(self.store.sent("PUT"), [])

    def test_second_page_of_a_listing(self):
        self.store.page_size = 1
        self.store.put("x/a", b"1")
        self.store.put("x/b", b"2")
        self.hold(lambda r: "continuation-token" in r.query)
        result = self.run_interrupted("sync", self.tree(), "s3://bucket/x/", "--skip-unchanged")
        self.assert_failed(result, "interrupted", code=130)
        self.assertEqual(self.store.sent("PUT"), [])

    def test_head_before_a_download(self):
        self.store.put("a", b"data")
        self.hold(lambda r: r.method == "HEAD" and r.key == "a")
        result = self.run_interrupted("cp", "s3://bucket/a", self.directory / "copy")
        self.assert_failed(result, "interrupted", code=130)
        self.assertEqual(os.listdir(self.directory), [])

    def test_pause_before_another_attempt(self):
        """The third pause alone takes 1.6 seconds."""
        self.store.put("a", b"data")

        def hook(request):
            if request.method == "HEAD" and request.key == "a":
                if len(self.store.sent("HEAD")) >= 3:
                    self.reached.set()
                return Reply(503, length=0)
            return None
        self.store.hook = hook
        result = self.run_interrupted("cp", "s3://bucket/a", self.directory / "copy")
        self.assert_failed(result, "interrupted", code=130)
        self.assertLess(time.monotonic() - self.interrupted_at, 1)

    def test_start_of_a_multipart_upload(self):
        """The answer has the ID, so the program waits a moment for it."""
        source = self.directory / "file"
        source.write_bytes(bytes(6 * MIB))

        def hook(request):
            if "uploads" in request.query:
                self.reached.set()
                time.sleep(0.5)
            return None
        self.store.hook = hook
        result = self.run_interrupted("cp", source, "s3://bucket/a", "--part-size", "5M")
        self.assert_failed(result, "interrupted", code=130)
        self.assertEqual(len(self.store.sent("POST", "uploads")), 1)
        self.assert_no_upload_left()

    def test_data_of_an_upload(self):
        source = self.directory / "file"
        source.write_bytes(bytes(6 * MIB))
        self.hold(lambda r: "partNumber" in r.query)
        result = self.run_interrupted("cp", source, "s3://bucket/a", "--part-size", "5M")
        self.assert_failed(result, "interrupted", code=130)
        self.assert_no_upload_left()
        self.assertEqual(self.store.objects, {})

    def test_data_of_a_download(self):
        self.store.put("a", bytes(MIB))
        self.hold(lambda r: r.method == "GET")
        result = self.run_interrupted("cp", "s3://bucket/a", self.directory / "copy")
        self.assert_failed(result, "interrupted", code=130)
        self.assertEqual(os.listdir(self.directory), [])

    def test_backoff_of_a_data_request(self):
        self.store.put("a", bytes(MIB))

        def hook(request):
            if request.method == "GET":
                if len(self.store.sent("GET")) == 3:
                    self.reached.set()
                return Reply(503)
            return None
        self.store.hook = hook
        result = self.run_interrupted("cp", "s3://bucket/a", self.directory / "copy")
        self.assert_failed(result, "interrupted", code=130)
        self.assertEqual(len(self.store.sent("GET")), 3)
        self.assertEqual(os.listdir(self.directory), [])


class AroundPublication(InterruptTest):

    def test_completion_that_answers_in_time(self):
        """Then the object is complete, and the program says so."""
        source = self.directory / "file"
        source.write_bytes(bytes(6 * MIB))

        def hook(request):
            if request.method == "POST" and "uploadId" in request.query:
                self.reached.set()
                time.sleep(0.5)
            return None
        self.store.hook = hook
        result = self.run_interrupted("cp", source, "s3://bucket/a", "--part-size", "5M")
        self.assert_failed(result, "interrupted.*uploaded.*not verified", code=130)
        self.assertEqual(len(self.store.objects["a"].data), 6 * MIB)

    def test_completion_without_an_answer(self):
        source = self.directory / "file"
        source.write_bytes(bytes(6 * MIB))
        self.hold(lambda r: r.method == "POST" and "uploadId" in r.query)
        result = self.run_interrupted("cp", source, "s3://bucket/a", "--part-size", "5M")
        self.assert_failed(result, "interrupted", code=130)
        self.assertRegex(result.err, "left the upload of s3://bucket/a alone, upload ID")

    def test_verification_of_an_upload(self):
        source = self.directory / "file"
        source.write_bytes(b"data")
        self.hold(lambda r: r.method == "HEAD" and r.key == "a")
        result = self.run_interrupted("cp", source, "s3://bucket/a")
        self.assert_failed(result, "interrupted.*uploaded.*not verified", code=130)
        self.assertEqual(self.store.objects["a"].data, b"data")

    def test_verification_of_a_sync(self):
        self.hold(lambda r: "list-type" in r.query)
        result = self.run_interrupted("sync", self.tree(), "s3://bucket/x/")
        self.assert_failed(result, "interrupted.*uploaded.*not verified", code=130)
        self.assertEqual(len(self.store.objects), 3)


class UploadWithoutAnAnswer(InterruptTest):
    """Nobody knows whether the object is stored, and the program says so."""
    UNKNOWN = "it is unknown whether the upload of s3://bucket/{} succeeded"

    def source(self):
        path = self.directory / "file"
        path.write_bytes(b"data")
        return path

    def test_interrupted(self):
        self.hold(lambda r: r.method == "PUT")
        result = self.run_interrupted("cp", self.source(), "s3://bucket/a")
        self.assert_failed(result, self.UNKNOWN.format("a") + ".*\n.*interrupted", code=130)

    def test_connection_closed(self):
        def hook(request):
            if request.method == "PUT":
                self.store.perform(request)
                return NO_ANSWER
            return None
        self.store.hook = hook
        result = self.tcp("cp", self.source(), "s3://bucket/a")
        self.assert_failed(result, self.UNKNOWN.format("a") + ".*\n.*PUT s3://bucket/a")
        self.assertEqual(self.store.objects["a"].data, b"data")

    def test_later_refusal_proves_nothing(self):
        answers = [NO_ANSWER, error(403, "AccessDenied")]
        self.store.hook = lambda r: answers.pop(0) if r.method == "PUT" else None
        result = self.tcp("cp", self.source(), "s3://bucket/a")
        self.assert_failed(result, self.UNKNOWN.format("a") + ".*\n.*AccessDenied")

    def test_refusal_is_clear(self):
        self.store.hook = lambda r: error(403, "AccessDenied") if r.method == "PUT" else None
        result = self.tcp("cp", self.source(), "s3://bucket/a")
        self.assert_failed(result, "AccessDenied")
        self.assertNotIn("unknown", result.err)

    def test_refusals_are_clear_also_if_interrupted(self):
        def hook(request):
            if request.method == "PUT":
                if len(self.store.sent("PUT")) == 3:
                    threading.Timer(0.3, self.reached.set).start()  # in the pause of 1.6 s that follows
                return error(503, "SlowDown")
            return None
        self.store.hook = hook
        result = self.run_interrupted("cp", self.source(), "s3://bucket/a")
        self.assert_failed(result, "interrupted", code=130)
        self.assertEqual(len(self.store.sent("PUT")), 3)
        self.assertNotIn("unknown", result.err)

    def test_long_lists_are_cut(self):
        self.hold(lambda r: len(self.store.sent("PUT")) == 20)
        first = self.store.hook

        def hook(request):
            if request.method == "PUT" and not self.reached.is_set():
                first(request)
            if request.method == "PUT":
                self.release.wait(30)
        self.store.hook = hook
        result = self.run_interrupted("sync", self.tree(files=30), "s3://bucket/x/", "--concurrency", 20)
        self.assert_failed(result, "interrupted", code=130)
        self.assertEqual(result.err.count("it is unknown whether the upload of"), 10, result.err)
        self.assertRegex(result.err, "the same goes for 10 more uploads")


class SecondInterrupt(InterruptTest):

    def test_it_ends_the_program_at_once(self):
        source = self.directory / "file"
        source.write_bytes(bytes(6 * MIB))
        in_cleanup = threading.Event()

        def hook(request):
            if "partNumber" in request.query:
                self.reached.set()
                self.release.wait(30)
            if request.method == "DELETE":
                in_cleanup.set()
                self.release.wait(30)
            return None
        self.store.hook = hook

        def twice(process):
            self.interrupt(process)
            self.assertTrue(in_cleanup.wait(10), "no attempt to clean up")
            self.interrupted_at = time.monotonic()
            process.send_signal(signal.SIGINT)
        result = self.tcp("cp", source, "s3://bucket/a", "--part-size", "5M", while_running=twice)
        self.assertEqual(result.code, 130)
        self.assertLess(time.monotonic() - self.interrupted_at, 2)


class Bench(InterruptTest):

    def bench(self, *args, **options):
        return self.tcp("bench", "s3://bucket/x/", "--part-size", "64K", "--duration", 1, *args, **options)

    def test_interrupted_benchmark_deletes_its_objects(self):
        def hook(request):
            if len(self.store.sent("PUT")) > 20:
                self.reached.set()
            return None
        self.store.hook = hook
        result = self.bench(while_running=self.interrupt)
        self.assert_failed(result, "interrupted", code=130)
        self.assertGreater(len(self.store.sent("PUT")), 20)
        self.assertEqual(self.store.objects, {})

    def test_upload_that_ends_after_its_deletion(self):
        """The server can still store an object after its connection is gone."""
        late, deleted = [], threading.Event()

        def hook(request):
            if request.method == "PUT" and len(self.store.sent("PUT")) > 20 and not late:
                late.append(request.key)
                self.reached.set()
                deleted.wait(20)
                self.store.perform(request)
            elif request.method == "DELETE" and request.key in late and not deleted.is_set():
                self.store.perform(request)
                deleted.set()
                wait_until(lambda: late[0] in self.store.objects)
                return Reply(204)
            return None
        self.store.hook = hook
        result = self.bench(while_running=self.interrupt)
        self.assert_failed(result, "interrupted", code=130)
        self.assertTrue(deleted.is_set())
        self.assertEqual(self.store.objects, {})

    def test_failed_delete_does_not_hide_the_first_error(self):
        def hook(request):
            if request.method == "PUT" and len(self.store.sent("PUT")) > 20:
                return error(403, "AccessDenied", "the quota is used up")
            if request.method == "DELETE" and request.key.endswith("/000003"):
                return error(403, "AccessDenied", "this one stays")
            return None
        self.store.hook = hook
        result = self.bench()
        self.assert_failed(result, "the quota is used up\n$")
        self.assertRegex(result.err, r"could not delete 1 of \d+ objects .*s3://bucket/x/verbs3-bench-")
        self.assertRegex(result.err, "this one stays")
        self.assertRegex(" ".join(self.store.objects), "^x/verbs3-bench-[0-9a-f]+/000003$")

    def test_interrupt_during_the_wait_for_late_uploads(self):
        """It must not end the wait, because then the second deletion comes too early."""
        late, deleted = [], []
        stored = threading.Event()

        def store_it():
            self.store.perform(late[0])
            stored.set()

        def hook(request):
            if request.method == "PUT" and not late:
                late.append(request)
                return NO_ANSWER
            if request.method == "PUT" and request.key == late[0].key:
                return error(403, "AccessDenied")
            if request.method == "DELETE" and request.key == late[0].key and not deleted:
                deleted.append(request)
                self.reached.set()
                threading.Timer(1, store_it).start()
            return None
        self.store.hook = hook
        result = self.bench(while_running=self.interrupt)
        self.assertNotEqual(result.code, 0)
        self.assertTrue(stored.wait(5))
        self.assertEqual(self.store.objects, {})

    def test_objects_that_are_gone_already(self):
        """Some servers say so with 404. That is no failure."""
        def hook(request):
            if request.method == "DELETE" and request.key not in self.store.objects:
                return error(404, "NoSuchKey")
            if request.method == "PUT" and len(self.store.sent("PUT")) == 5:
                return error(403, "AccessDenied", "the quota is used up")
            return None
        self.store.hook = hook
        result = self.bench()
        self.assert_failed(result, "the quota is used up")
        self.assertNotIn("could not delete", result.err)

    def test_upload_without_an_answer_is_deleted_too(self):
        """The store has the object, although the program never learned that."""
        lost = []

        def hook(request):
            if request.method == "PUT" and (request.key in lost or not lost):
                lost.append(request.key)
                self.store.perform(request)
                return NO_ANSWER
            return None
        self.store.hook = hook
        result = self.bench()
        self.assert_failed(result, "PUT s3://bucket/x/verbs3-bench-.*closed the connection without an answer")
        self.assertGreaterEqual(len(lost), 4)
        self.assertEqual(self.store.objects, {})


class FailedCleanup(InterruptTest):

    def test_failed_abort_is_reported_with_the_first_error(self):
        source = self.directory / "file"
        source.write_bytes(bytes(6 * MIB))

        def hook(request):
            if "partNumber" in request.query:
                return error(403, "AccessDenied", "no parts today")
            if request.method == "DELETE":
                return error(403, "AccessDenied", "no aborts either")
            return None
        self.store.hook = hook
        result = self.tcp("cp", source, "s3://bucket/a", "--part-size", "5M")
        self.assert_failed(result, "no parts today\n$")
        self.assertRegex(result.err, "could NOT abort the upload of s3://bucket/a, upload ID id-")


if __name__ == "__main__":
    unittest.main()

# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
"""Ctrl-C in every phase of a command, and failures while cleaning up.

The first Ctrl-C ends the command with exit code 130, unless its result is
already published. It still cleans up. The second one ends it at once.
"""

import contextlib
import os
import pathlib
import re
import signal
import threading
import time
import unittest

import cli_test
import fake_s3

# In seconds: much less than any timeout, but enough for a busy computer.
SOON = 8


class InterruptTest(cli_test.CliTest):
    """Sends Ctrl-C to a program at a chosen moment."""

    def setUp(self):
        super().setUp()
        # The program is where it is to be interrupted.
        self.reached = threading.Event()
        # The requests that wait can be answered.
        self.release = threading.Event()
        self.addCleanup(self.release.set)
        self.interrupted_at = None

    def hold(self, matches):
        """Makes the first request that matches wait, until the test ends."""

        def hook(request):
            if not matches(request) or self.reached.is_set():
                return None
            self.reached.set()
            self.release.wait(30)
            return None

        self.store.hook = hook

    def interrupt(self, process):
        """Sends the signal shortly after `reached` is set."""
        self.assertTrue(self.reached.wait(20), "the program never got there")
        time.sleep(0.05)
        self.interrupted_at = time.monotonic()
        process.send_signal(signal.SIGINT)

    def run_interrupted(self, *args):
        """Runs and interrupts a command, which has to end soon after that."""
        result = self.tcp(*args, while_running=self.interrupt)
        self.assertLess(time.monotonic() - self.interrupted_at, SOON,
                        self.describe(result))
        return result

    def file(self, data=bytes(6 * cli_test.MIB)):
        """Creates a file, and returns its path. It has two parts by default."""
        path = self.directory / "file"
        path.write_bytes(data)
        return path

    def tree(self, files=3):
        """Creates a directory with small files, and returns its path."""
        root = self.directory / "tree"
        root.mkdir()
        for i in range(files):
            (root / f"file-{i}").write_bytes(bytes([i]) * cli_test.KIB)
        return root

    def assert_no_upload_left(self):
        self.assertEqual(self.store.uploads, {})


def is_open(path, process):
    """Returns whether the process has this file or directory open."""
    directory = f"/proc/{process.pid}/fd"
    for name in os.listdir(directory):
        # It can be closed in the meantime.
        with contextlib.suppress(FileNotFoundError):
            if os.readlink(f"{directory}/{name}") == str(path):
                return True
    return False


def is_stopped(process):
    """Returns whether the process obeyed a SIGSTOP."""
    text = pathlib.Path(f"/proc/{process.pid}/stat").read_text(encoding="utf-8")
    # The state follows the name, which is in parentheses.
    _, _, rest = text.rpartition(")")
    return rest.split()[0] == "T"


class BeforePublication(InterruptTest):
    """Nothing of what the command writes is visible yet."""

    def test_while_reading_the_directory(self):
        root = self.tree(1)
        # The program reports it as soon as everything is read.
        (root / "link").symlink_to("file-0")
        for i in range(20000):
            (root / f"empty-{i}").touch()

        def interrupt(process):
            fake_s3.wait_until(lambda: is_open(root, process), pause=0.0005)
            process.send_signal(signal.SIGSTOP)
            fake_s3.wait_until(lambda: is_stopped(process))
            self.assertTrue(is_open(root, process),
                            "it had read the directory already")
            process.send_signal(signal.SIGINT)
            process.send_signal(signal.SIGCONT)

        command = ("sync", root, "s3://bucket/x/")
        result = self.tcp(*command, while_running=interrupt)
        self.assert_failed(result, "interrupted", code=130)
        self.assertNotIn("link", result.out + result.err)
        self.assertEqual(self.store.sent("PUT"), [])

    def test_first_page_of_a_listing(self):
        self.hold(lambda r: "list-type" in r.query)
        result = self.run_interrupted("sync", self.tree(), "s3://bucket/x/",
                                      "--skip-unchanged")
        self.assert_failed(result, "interrupted", code=130)
        self.assertEqual(self.store.sent("PUT"), [])

    def test_second_page_of_a_listing(self):
        self.store.page_size = 1
        self.store.put("x/a", b"1")
        self.store.put("x/b", b"2")
        self.hold(lambda r: "continuation-token" in r.query)
        result = self.run_interrupted("sync", self.tree(), "s3://bucket/x/",
                                      "--skip-unchanged")
        self.assert_failed(result, "interrupted", code=130)
        self.assertEqual(self.store.sent("PUT"), [])

    def test_head_before_a_download(self):
        self.store.put("a", b"data")
        self.hold(lambda r: r.method == "HEAD" and r.key == "a")
        result = self.run_interrupted("cp", "s3://bucket/a",
                                      self.directory / "copy")
        self.assert_failed(result, "interrupted", code=130)
        self.assertEqual(os.listdir(self.directory), [])

    def test_pause_before_another_attempt(self):
        """Interrupts the third pause, which alone takes 1.6 seconds."""
        self.store.put("a", b"data")

        def hook(request):
            if request.method == "HEAD" and request.key == "a":
                if len(self.store.sent("HEAD")) >= 3:
                    self.reached.set()
                return fake_s3.Reply(503, length=0)
            return None

        self.store.hook = hook
        result = self.run_interrupted("cp", "s3://bucket/a",
                                      self.directory / "copy")
        self.assert_failed(result, "interrupted", code=130)
        self.assertLess(time.monotonic() - self.interrupted_at, 1)

    def test_start_of_a_multipart_upload(self):
        """Tests that the program waits a moment for the answer.

        Without the ID in it, nobody could abort the upload.
        """

        def hook(request):
            if "uploads" in request.query:
                self.reached.set()
                time.sleep(0.5)
            return None

        self.store.hook = hook
        result = self.run_interrupted("cp", self.file(), "s3://bucket/a",
                                      "--part-size", "5M")
        self.assert_failed(result, "interrupted", code=130)
        self.assertEqual(len(self.store.sent("POST", "uploads")), 1)
        self.assert_no_upload_left()

    def test_data_of_an_upload(self):
        self.hold(lambda r: "partNumber" in r.query)
        result = self.run_interrupted("cp", self.file(), "s3://bucket/a",
                                      "--part-size", "5M")
        self.assert_failed(result, "interrupted", code=130)
        self.assert_no_upload_left()
        self.assertEqual(self.store.objects, {})

    def test_data_of_a_download(self):
        self.store.put("a", bytes(cli_test.MIB))
        self.hold(lambda r: r.method == "GET")
        result = self.run_interrupted("cp", "s3://bucket/a",
                                      self.directory / "copy")
        self.assert_failed(result, "interrupted", code=130)
        self.assertEqual(os.listdir(self.directory), [])

    def test_backoff_of_a_data_request(self):
        self.store.put("a", bytes(cli_test.MIB))

        def hook(request):
            if request.method == "GET":
                if len(self.store.sent("GET")) == 3:
                    self.reached.set()
                return fake_s3.Reply(503)
            return None

        self.store.hook = hook
        result = self.run_interrupted("cp", "s3://bucket/a",
                                      self.directory / "copy")
        self.assert_failed(result, "interrupted", code=130)
        self.assertEqual(len(self.store.sent("GET")), 3)
        self.assertEqual(os.listdir(self.directory), [])


class AroundPublication(InterruptTest):
    """The objects may be visible already, and the program says so."""

    def test_completion_that_answers_in_time(self):

        def hook(request):
            if request.method == "POST" and "uploadId" in request.query:
                self.reached.set()
                time.sleep(0.5)
            return None

        self.store.hook = hook
        result = self.run_interrupted("cp", self.file(), "s3://bucket/a",
                                      "--part-size", "5M")
        self.assert_failed(result,
                           "interrupted.*uploaded.*not verified",
                           code=130)
        self.assertEqual(len(self.store.objects["a"].data), 6 * cli_test.MIB)

    def test_completion_without_an_answer(self):
        self.hold(lambda r: r.method == "POST" and "uploadId" in r.query)
        result = self.run_interrupted("cp", self.file(), "s3://bucket/a",
                                      "--part-size", "5M")
        self.assert_failed(result, "interrupted", code=130)
        self.assertRegex(
            result.err, "it is unknown whether the upload of s3://bucket/a "
            "was completed.*Check the object.*upload ID is id-")

    def test_verification_of_an_upload(self):
        self.hold(lambda r: r.method == "HEAD" and r.key == "a")
        result = self.run_interrupted("cp", self.file(b"data"), "s3://bucket/a")
        self.assert_failed(result,
                           "interrupted.*uploaded.*not verified",
                           code=130)
        self.assertEqual(self.store.objects["a"].data, b"data")

    def test_verification_of_a_sync(self):
        self.hold(lambda r: "list-type" in r.query)
        result = self.run_interrupted("sync", self.tree(), "s3://bucket/x/")
        self.assert_failed(result,
                           "interrupted.*uploaded.*not verified",
                           code=130)
        self.assertEqual(len(self.store.objects), 3)


class UploadWithoutAnAnswer(InterruptTest):
    """Nobody knows whether the object is stored, and the program says so."""

    UNKNOWN = "it is unknown whether the upload of s3://bucket/a succeeded"

    def test_interrupted(self):
        self.hold(lambda r: r.method == "PUT")
        result = self.run_interrupted("cp", self.file(b"data"), "s3://bucket/a")
        self.assert_failed(result, self.UNKNOWN + ".*\n.*interrupted", code=130)

    def test_connection_closed(self):

        def hook(request):
            if request.method == "PUT":
                self.store.perform(request)
                return fake_s3.NO_ANSWER
            return None

        self.store.hook = hook
        result = self.tcp("cp", self.file(b"data"), "s3://bucket/a")
        self.assert_failed(result, self.UNKNOWN + ".*\n.*PUT s3://bucket/a")
        self.assertEqual(self.store.objects["a"].data, b"data")

    def test_later_refusal_proves_nothing(self):
        answers = [fake_s3.NO_ANSWER, fake_s3.error(403, "AccessDenied")]

        def hook(request):
            return answers.pop(0) if request.method == "PUT" else None

        self.store.hook = hook
        result = self.tcp("cp", self.file(b"data"), "s3://bucket/a")
        self.assert_failed(result, self.UNKNOWN + ".*\n.*AccessDenied")

    def test_refusal_is_clear(self):
        refusal = fake_s3.error(403, "AccessDenied")
        self.store.hook = lambda r: refusal if r.method == "PUT" else None
        result = self.tcp("cp", self.file(b"data"), "s3://bucket/a")
        self.assert_failed(result, "AccessDenied")
        self.assertNotIn("unknown", result.err)

    def test_refusals_are_clear_also_if_interrupted(self):

        def hook(request):
            if request.method == "PUT":
                if len(self.store.sent("PUT")) == 3:
                    # This is in the pause of 1.6 s that follows.
                    threading.Timer(0.3, self.reached.set).start()
                return fake_s3.error(503, "SlowDown")
            return None

        self.store.hook = hook
        result = self.run_interrupted("cp", self.file(b"data"), "s3://bucket/a")
        self.assert_failed(result, "interrupted", code=130)
        self.assertEqual(len(self.store.sent("PUT")), 3)
        self.assertNotIn("unknown", result.err)

    def test_long_lists_are_cut(self):

        def hook(request):
            if request.method == "PUT":
                if len(self.store.sent("PUT")) == 20:
                    self.reached.set()
                self.release.wait(30)
            return None

        self.store.hook = hook
        result = self.run_interrupted("sync", self.tree(files=30),
                                      "s3://bucket/x/", "--concurrency", 20)
        self.assert_failed(result, "interrupted", code=130)
        self.assertEqual(
            result.err.count("it is unknown whether the upload of"), 10,
            result.err)
        self.assertRegex(result.err, "the same goes for 10 more uploads")

    def test_every_multipart_upload_is_named(self):
        """Tests that nobody has to search for an ID that verbs3 knew."""
        files = 12
        root = self.tree(files=0)
        for i in range(files):
            (root / f"file-{i}").write_bytes(bytes(6 * cli_test.MIB))

        def hook(request):
            if request.method == "POST" and "uploadId" in request.query:
                if len(self.store.commits()) == files:
                    self.reached.set()
                self.release.wait(30)
            return None

        self.store.hook = hook
        result = self.run_interrupted("sync", root, "s3://bucket/x/",
                                      "--part-size", "5M", "--concurrency", 20)
        self.assert_failed(result, "interrupted", code=130)
        named = set(re.findall("The upload ID is (.*)", result.err))
        self.assertEqual(named, set(self.store.uploads))
        self.assertEqual(len(named), files)

    def test_change_during_a_completion(self):
        """Tests that Ctrl-C doesn't hide what the user has to repair."""
        path = self.file()

        def hook(request):
            if request.method == "POST" and "uploadId" in request.query:
                os.utime(path, (1, 1))
                self.reached.set()
                time.sleep(1)  # Less than the 3 s that it may still take.
            return None

        self.store.hook = hook
        result = self.run_interrupted("cp", path, "s3://bucket/a",
                                      "--part-size", "5M")
        self.assert_failed(result,
                           f"{path} changed.*s3://bucket/a .*--skip-unchanged",
                           code=130)
        self.assertIn("a", self.store.objects)


class SecondInterrupt(InterruptTest):
    """The user doesn't want to wait for the cleanup."""

    def test_it_ends_the_program_at_once(self):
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

        command = ("cp", self.file(), "s3://bucket/a", "--part-size", "5M")
        result = self.tcp(*command, while_running=twice)
        self.assertEqual(result.code, 130)
        self.assertLess(time.monotonic() - self.interrupted_at, 2)


class ClosedTerminal(InterruptTest):
    """SIGHUP, which a program can get twice when its terminal closes."""

    def hang_up(self, process):
        self.assertTrue(self.reached.wait(20), "the program never got there")
        process.send_signal(signal.SIGHUP)
        time.sleep(0.05)
        process.send_signal(signal.SIGHUP)

    def test_upload_is_aborted(self):
        self.hold(lambda r: "partNumber" in r.query)
        result = self.tcp("cp",
                          self.file(),
                          "s3://bucket/a",
                          "--part-size",
                          "5M",
                          while_running=self.hang_up)
        self.assert_failed(result, "interrupted", code=130)
        self.assert_no_upload_left()


class Bench(InterruptTest):
    """A benchmark deletes its objects, however it ends."""

    def bench(self, **options):
        return self.tcp("bench", "s3://bucket/x/", "--part-size", "64K",
                        "--duration", 1, **options)

    def test_interrupted_benchmark_deletes_its_objects(self):

        def hook(request):
            del request  # Every request counts.
            if len(self.store.sent("PUT")) > 20:
                self.reached.set()
            return None

        self.store.hook = hook
        result = self.bench(while_running=self.interrupt)
        self.assert_failed(result, "interrupted", code=130)
        self.assertGreater(len(self.store.sent("PUT")), 20)
        self.assertEqual(self.store.objects, {})

    def test_upload_that_ends_after_its_deletion(self):
        """Stores an object after its connection is gone, as servers can."""
        late = []
        deleted = threading.Event()

        def store_late(request):
            if len(self.store.sent("PUT")) > 20 and not late:
                late.append(request.key)
                self.reached.set()
                deleted.wait(20)
                self.store.perform(request)

        def delete_early(request):
            if request.key not in late or deleted.is_set():
                return None
            self.store.perform(request)
            deleted.set()
            # If it never comes, the test below notices that.
            fake_s3.wait_until(lambda: late[0] in self.store.objects)
            return fake_s3.Reply(204)

        def hook(request):
            if request.method == "PUT":
                store_late(request)
            if request.method == "DELETE":
                return delete_early(request)
            return None

        self.store.hook = hook
        result = self.bench(while_running=self.interrupt)
        self.assert_failed(result, "interrupted", code=130)
        self.assertTrue(deleted.is_set())
        self.assertEqual(self.store.objects, {})

    def test_failed_delete_does_not_hide_the_first_error(self):

        def hook(request):
            if request.method == "PUT" and len(self.store.sent("PUT")) > 20:
                return fake_s3.error(403, "AccessDenied",
                                     "the quota is used up")
            if request.method == "DELETE" and request.key.endswith("/000003"):
                return fake_s3.error(403, "AccessDenied", "this one stays")
            return None

        self.store.hook = hook
        result = self.bench()
        self.assert_failed(result, "the quota is used up\n$")
        self.assertRegex(
            result.err,
            r"could not delete 1 of \d+ objects .*s3://bucket/x/verbs3-bench-")
        self.assertRegex(result.err, "this one stays")
        self.assertRegex(" ".join(self.store.objects),
                         "^x/verbs3-bench-[0-9a-f]+/000003$")

    def test_interrupt_during_the_wait_for_late_uploads(self):
        """Tests that the interrupt doesn't end the wait.

        Otherwise, the second deletion would come too early.
        """
        late = []
        stored = threading.Event()

        def store_it():
            self.store.perform(late[0])
            stored.set()

        def hook(request):
            if request.method == "PUT" and not late:
                late.append(request)
                return fake_s3.NO_ANSWER
            if request.method == "PUT" and request.key == late[0].key:
                return fake_s3.error(403, "AccessDenied")
            is_first_deletion = (request.method == "DELETE" and
                                 request.key == late[0].key and
                                 not self.reached.is_set())
            if is_first_deletion:
                self.reached.set()
                threading.Timer(1, store_it).start()
            return None

        self.store.hook = hook
        result = self.bench(while_running=self.interrupt)
        self.assertNotEqual(result.code, 0)
        self.assertTrue(stored.wait(5))
        self.assertEqual(self.store.objects, {})

    def test_objects_that_are_gone_already(self):
        """Tests servers that say so with 404. That is no failure."""

        def hook(request):
            is_missing = request.key not in self.store.objects
            if request.method == "DELETE" and is_missing:
                return fake_s3.error(404, "NoSuchKey")
            if request.method == "PUT" and len(self.store.sent("PUT")) >= 5:
                return fake_s3.error(403, "AccessDenied",
                                     "the quota is used up")
            return None

        self.store.hook = hook
        result = self.bench()
        self.assert_failed(result, "the quota is used up")
        self.assertNotIn("could not delete", result.err)

    def test_upload_without_an_answer_is_deleted_too(self):
        """Stores an object, and never tells the program."""
        lost = []

        def hook(request):
            if request.method == "PUT" and (request.key in lost or not lost):
                lost.append(request.key)
                self.store.perform(request)
                return fake_s3.NO_ANSWER
            return None

        self.store.hook = hook
        result = self.bench()
        self.assert_failed(
            result, "PUT s3://bucket/x/verbs3-bench-.*"
            "closed the connection without an answer")
        self.assertGreaterEqual(len(lost), 4)
        self.assertEqual(self.store.objects, {})
        # It could still finish one of them.
        self.assertRegex(
            result.err, "no clear answer.*later.*names start with "
            "s3://bucket/x/verbs3-bench-[0-9a-f]{16}/")


class FailedCleanup(InterruptTest):
    """Whatever fails while cleaning up doesn't hide what failed before."""

    def test_failed_abort_is_reported_with_the_first_error(self):

        def hook(request):
            if "partNumber" in request.query:
                return fake_s3.error(403, "AccessDenied", "no parts today")
            if request.method == "DELETE":
                return fake_s3.error(403, "AccessDenied", "no aborts either")
            return None

        self.store.hook = hook
        result = self.tcp("cp", self.file(), "s3://bucket/a", "--part-size",
                          "5M")
        self.assert_failed(result, "no parts today\n$")
        self.assertRegex(
            result.err,
            "could NOT abort the upload of s3://bucket/a, upload ID id-.*"
            "no aborts either\n")

    def test_abort_that_does_not_help_is_reported(self):
        """Tests a server that says yes to every abort, and does nothing."""

        def hook(request):
            if "partNumber" in request.query:
                return fake_s3.error(403, "AccessDenied", "no parts today")
            if request.method == "DELETE":
                return fake_s3.Reply(204)
            return None

        self.store.hook = hook
        result = self.tcp("cp", self.file(), "s3://bucket/a", "--part-size",
                          "5M")
        self.assert_failed(result, "no parts today\n$")
        self.assertRegex(
            result.err,
            "could NOT abort the upload of s3://bucket/a, upload ID id-.*"
            "still has the upload\n")


if __name__ == "__main__":
    unittest.main()

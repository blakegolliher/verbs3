# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
"""verbs3 cp of a file in several parts: success only if the store says so."""

import dataclasses
import os
import threading
import unittest
from xml.etree import ElementTree

import cli_test
import fake_s3

PART = 5 * cli_test.MIB
DATA = b"A" * PART + b"Z"
# An older object with the same size.
OLD = b"o" * len(DATA)
SAID_SUCCESS = r"Uploaded|Verified"
COMPLETED = "CompleteMultipartUploadResult"


def error_xml(code, message="", start="<Error>", end="</Error>", prefix=""):
    """Returns an error document that isn't quite like those of the store."""
    return (f"{start}<{prefix}Code>{code}</{prefix}Code>"
            f"<{prefix}Message>{message}</{prefix}Message>{end}").encode()


class MultipartTest(cli_test.CliTest):
    """Uploads a file in two parts over an older object.

    Attributes:
        file: The file, which contains DATA.
    """

    def setUp(self):
        super().setUp()
        self.file = self.directory / "file"
        self.reset()

    def reset(self, old=OLD):
        """Starts again, with this older object or none."""
        self.file.write_bytes(DATA)
        self.store.hook = None
        self.store.requests.clear()
        self.store.uploads.clear()
        self.store.objects.clear()
        if old is not None:
            self.store.put("key", old)

    def upload(self, *flags):
        """Uploads the file, with these additional options."""
        return self.tcp("cp", self.file, "s3://bucket/key", "--part-size", "5M",
                        *flags)

    def answer_commits(self, *answers):
        """Answers the n-th completion with the n-th answer.

        All later completions get the last one. An answer is a Reply, NO_ANSWER,
        None to behave well, or a function that gets the request and returns one
        of these.
        """
        count = 0

        def hook(request):
            nonlocal count
            if request.method != "POST" or "uploadId" not in request.query:
                return None
            answer = answers[min(count, len(answers) - 1)]
            count += 1
            return answer(request) if callable(answer) else answer

        self.store.hook = hook

    def change_at(self, change, *where):
        """Changes the file when the first request with these properties comes.

        Args:
            change: Gets the path of the file.
            *where: The method, and names that the query must have.
        """
        method, *names = where
        changed = False

        def hook(request):
            nonlocal changed
            if (not changed and request.method == method and
                    all(name in request.query for name in names)):
                changed = True
                change(self.file)
            return None

        self.store.hook = hook

    def commit_and_lose_answer(self, request):
        """Completes the upload without an answer. This is a hook."""
        self.store.perform(request)
        return fake_s3.NO_ANSWER

    def assert_uploaded(self, result):
        """Checks that the object is the file now."""
        self.assert_succeeded(result)
        self.assertEqual(self.store.objects["key"].data, DATA)
        self.assertEqual(self.store.uploads, {})

    def assert_upload_failed(self, result, reason):
        """Checks that nothing claims a success, and that the file is safe."""
        self.assert_failed(result, reason)
        self.assertNotRegex(result.out, SAID_SUCCESS)
        self.assertEqual(self.file.read_bytes(), DATA)

    def assert_unknown(self, result):
        """Checks that the user learns that the result is unknown.

        Nothing may be deleted then.
        """
        self.assert_upload_failed(result,
                                  "unknown whether.*s3://bucket/key.*id-")
        self.assertEqual(self.store.sent("DELETE"), [],
                         "nothing may be deleted or aborted")

    def assert_aborted(self):
        """Checks that no part is left in the store."""
        self.assertEqual(self.store.uploads, {},
                         "the unfinished upload is still there")

    def completed_parts(self):
        """Returns what the first completion lists: (part number, ETag)."""
        document = ElementTree.fromstring(self.store.commits()[0].body)
        return [(part.findtext("{*}PartNumber"), part.findtext("{*}ETag"))
                for part in document.findall(f"{{{fake_s3.XMLNS}}}Part")]


class Completion(MultipartTest):
    """Only the right document confirms a completed upload."""

    def test_parts_are_listed_in_order(self):
        last_done = threading.Event()

        # Part 2 is stored before part 1.
        def hook(request):
            if request.query.get("partNumber") == "2":
                last_done.set()
            elif request.query.get("partNumber") == "1":
                self.assertTrue(last_done.wait(10))
            return None

        self.store.hook = hook
        self.assert_uploaded(self.upload())
        self.assertEqual(len(self.store.commits()), 1)
        self.assertEqual(self.completed_parts(),
                         [("1", fake_s3.etag_of(DATA[:PART])),
                          ("2", fake_s3.etag_of(b"Z"))])

    def test_forms_of_a_success(self):
        name = COMPLETED
        bodies = (
            f"<{name}/>",
            f"<{name}></{name}>",
            f'<{name} xmlns="{fake_s3.XMLNS}"><ETag>"x"</ETag></{name}>',
            f"<s3:{name} xmlns:s3='{fake_s3.XMLNS}'>"
            f"<s3:ETag>x</s3:ETag></s3:{name}>",
            '<?xml version="1.0" encoding="UTF-8"?>\n\n'
            f"<{name}>\n  <Key>k&#101;y</Key>\n</{name}>\n",
            f"<s3:{name} xmlns:s3='{fake_s3.XMLNS}'>"
            f"<s3:Bucket>bucket</s3:Bucket><s3:Key>key</s3:Key></s3:{name}>",
            '   \n<?xml version="1.0"?><!-- slow -->'
            f"<{name}><Key><![CDATA[key]]></Key></{name}>",
        )
        for body in bodies:
            with self.subTest(body=body):
                self.reset()

                def commit(request, body=body):
                    self.store.perform(request)
                    return fake_s3.Reply(body=body.encode())

                self.answer_commits(commit)
                self.assert_uploaded(self.upload())
                self.assertEqual(len(self.store.commits()), 1)

    def test_answers_that_confirm_nothing(self):
        name = COMPLETED
        bodies = (
            "",
            "  \n",
            "OK",
            f"<{name}>",
            f"<{name}><ETag>x</{name}>",
            f"<{name}></{name}",
            name,
            "<html><body>welcome</body></html>",
            f"<Other><{name}/></Other>",
            f"<Not{name}/>",
            f"<{name}Not/>",
            f"<{name}/><{name}/>",
            "<ListPartsResult/>",
        )
        for body in bodies:
            with self.subTest(body=body):
                self.reset()
                self.answer_commits(fake_s3.Reply(body=body.encode()),
                                    fake_s3.error(404, "NoSuchUpload"))
                self.assert_upload_failed(self.upload(),
                                          "unknown whether.*key.*id-")
                self.assertEqual(self.store.objects["key"].data, OLD)
                self.assertEqual(len(self.store.commits()), 2)

    def test_empty_answer_every_time(self):
        self.answer_commits(fake_s3.Reply())
        self.assert_upload_failed(self.upload(),
                                  f"unknown whether.*not a {COMPLETED}")
        self.assertEqual(len(self.store.commits()), 4)

    def test_permanent_error_inside_a_success(self):
        cases = (
            ("<Error>", "</Error>", ""),
            ('  <Error xmlns="urn:s3">', "</Error>\n", ""),
            ('<?xml version="1.0"?>\n<a:Error xmlns:a="urn:s3">', "</a:Error>",
             "a:"),
        )
        for start, end, prefix in cases:
            with self.subTest(start=start):
                self.reset()
                body = error_xml("InvalidPart",
                                 "wrong &lt;part&gt; &amp; order", start, end,
                                 prefix)
                self.answer_commits(fake_s3.Reply(body=body))
                self.assert_upload_failed(self.upload(),
                                          "InvalidPart: wrong <part> & order")
                self.assertEqual(len(self.store.commits()), 1,
                                 "asking again can't help")
                self.assert_aborted()

    def test_error_without_a_reason(self):
        self.answer_commits(fake_s3.Reply(body=b"<Error/>"))
        self.assert_upload_failed(
            self.upload(), "cannot complete.*key: an error without a code")
        self.assertEqual(len(self.store.commits()), 1)
        self.assert_aborted()

    def test_permanent_error_with_an_error_status(self):
        self.answer_commits(fake_s3.error(400, "EntityTooSmall", "too small"))
        self.assert_upload_failed(self.upload(),
                                  "HTTP 400, EntityTooSmall: too small")
        self.assertEqual(len(self.store.commits()), 1)
        self.assert_aborted()

    def test_transient_errors_are_retried_with_their_reason(self):
        # NO_ANSWER needs this, see LostAnswers.
        self.store.keep_alive = False
        internal_error = error_xml("InternalError", "try again")
        slow_down = b'<?xml version="1.0"?>\n' + error_xml("SlowDown")
        cases = (
            (fake_s3.Reply(body=internal_error), "InternalError: try again"),
            (fake_s3.Reply(body=slow_down), "SlowDown"),
            (fake_s3.error(503, "SlowDown",
                           "later"), "HTTP 503, SlowDown: later"),
            (fake_s3.Reply(500), "HTTP 500"),
            (fake_s3.Reply(429), "HTTP 429"),
            (fake_s3.error(400, "RequestTimeout"), "RequestTimeout"),
            (fake_s3.NO_ANSWER, "server 127.0.0.1: "),
            (fake_s3.Reply(), COMPLETED),
        )
        for answer, reason in cases:
            with self.subTest(reason=reason):
                self.reset()
                self.answer_commits(answer, None)
                result = self.upload("-v")
                self.assert_uploaded(result)
                self.assertEqual(len(self.store.commits()), 2)
                self.assertRegex(result.err,
                                 f"retrying POST s3://bucket/key.*{reason}")

    def test_transient_error_that_stays(self):
        self.answer_commits(
            fake_s3.Reply(body=error_xml("InternalError", "sorry")))
        self.assert_upload_failed(self.upload(), "InternalError: sorry")
        self.assertEqual(len(self.store.commits()), 4)
        self.assert_aborted()


# What an answer about another object than s3://bucket/key can contain.
CONTRADICTIONS = (
    [("Bucket", "bucket"), ("Key", "different")],
    [("Bucket", "different"), ("Key", "key")],
    [("Key", "different")],
    [("Bucket", "different")],
    [("Key", " key")],
    [("Key", "key ")],
    [("Key", "KEY")],
    [("Key", "")],
    [("Key", "key"), ("Key", "different")],
)


class CompletionIdentity(MultipartTest):
    """An answer that names another object confirms nothing about this one."""

    def result(self, *names):
        return fake_s3.Reply(
            body=fake_s3.xml(COMPLETED, *names, ("ETag", '"x"')))

    def test_answer_for_another_object(self):
        for names in CONTRADICTIONS:
            with self.subTest(names=names):
                self.reset()
                self.answer_commits(self.result(*names))
                self.assert_unknown(self.upload())
                self.assertEqual(self.store.objects["key"].data, OLD)
                self.assertEqual(len(self.store.commits()), 1)

    def test_answer_for_another_object_after_a_lost_one(self):
        for names in CONTRADICTIONS:
            with self.subTest(names=names):
                self.reset()
                self.answer_commits(fake_s3.NO_ANSWER, self.result(*names))
                self.assert_unknown(self.upload())
                self.assertEqual(len(self.store.commits()), 2)

    def test_names_are_compared_as_they_are(self):
        for key in ("a&b<c>'d\".txt", " space around ", "%41+%2B", "ü/ß/日本",
                    "a//b", "]]>"):
            with self.subTest(key=key):
                self.reset()
                self.assert_succeeded(
                    self.tcp("cp", self.file, f"s3://bucket/{key}",
                             "--part-size", "5M"))
                self.assertEqual(self.store.objects[key].data, DATA)

    def test_access_points_have_another_name_than_their_bucket(self):
        """Lets the answer name the bucket and not the alias, like S3 does."""
        for alias in ("mine-0123456789abcdef-s3alias", "mine--op-s3"):
            with self.subTest(alias=alias):
                self.reset()
                self.store.aliases = {alias}
                command = ("cp", self.file, f"s3://{alias}/key", "--part-size",
                           "5M")
                self.assert_uploaded(self.tcp(*command))
                self.store.requests.clear()
                self.answer_commits(
                    self.result(("Bucket", "bucket"), ("Key", "different")))
                self.assert_upload_failed(self.tcp(*command), "unknown whether")


class PartTags(MultipartTest):
    """The completion lists what the store answered for each part."""

    def change_etag(self, number, etag):
        """Changes the ETag in the answer for this part, or removes it."""

        def hook(request):
            if request.query.get("partNumber") != str(number):
                return None
            reply = self.store.perform(request)
            headers = {} if etag is None else {"ETag": etag}
            return dataclasses.replace(reply, headers=headers)

        self.store.hook = hook

    def test_part_without_an_etag(self):
        for etag in (None, "", "  "):
            with self.subTest(etag=etag):
                self.reset()
                self.change_etag(2, etag)
                self.assert_upload_failed(self.upload(), "part 2.*no ETag")
                self.assertEqual(self.store.commits(), [])
                self.assert_aborted()

    def test_special_characters(self):
        etag = '"a<b>&\'c</ETag>"'
        self.change_etag(1, etag)
        # The fake store knows only its own ETags.
        self.assert_upload_failed(self.upload(), "InvalidPart")
        self.assertEqual(self.completed_parts()[0], ("1", etag))


class Start(MultipartTest):
    """The same rules hold for the request that starts an upload."""

    def answer_start(self, body):
        """Answers the request that starts an upload with this document."""
        self.store.hook = fake_s3.answer_only(lambda r: "uploads" in r.query,
                                              fake_s3.Reply(body=body))

    def test_answers_without_an_upload_id(self):
        for body in (b"", b"<Other><UploadId>x</UploadId></Other>",
                     b"<InitiateMultipartUploadResult/>",
                     b"<InitiateMultipartUploadResult><UploadId>x</UploadId>"):
            with self.subTest(body=body):
                self.reset()
                self.answer_start(body)
                self.assert_upload_failed(self.upload(),
                                          "cannot start a multipart upload")
                self.assertEqual(self.store.sent("PUT"), [])

    def test_permanent_error_inside_a_success(self):
        self.answer_start(error_xml("AccessDenied", "no"))
        self.assert_upload_failed(self.upload("--concurrency", 1),
                                  "AccessDenied: no")
        self.assertEqual(len(self.store.sent("POST", "uploads")), 1)

    # An upload ID with special characters, also at both ends, and how it stands
    # in the answer. The server alone knows what such an ID means.
    SPECIAL_ID = " <&>+/ é\n"
    ESCAPED_ID = " &lt;&amp;&#62;+/&#x20;é&#10;"

    def use_special_id(self, also=None):
        """Gives the next upload this ID. The hook `also` sees the rest."""

        def hook(request):
            if "uploads" not in request.query:
                return also(request) if also else None
            reply = self.store.perform(request)
            upload_id, upload = self.store.uploads.popitem()
            self.store.uploads[self.SPECIAL_ID] = upload
            text = reply.body.decode().replace(upload_id, self.ESCAPED_ID)
            return dataclasses.replace(reply, body=text.encode())

        self.store.hook = hook

    def test_special_characters_in_the_upload_id(self):
        self.use_special_id()
        self.assert_uploaded(self.upload())

    def test_abort_of_an_upload_with_a_special_id(self):
        refusal = fake_s3.error(403, "AccessDenied")
        self.use_special_id(
            also=lambda r: refusal if r.method == "PUT" else None)
        result = self.upload()
        self.assert_upload_failed(result, "AccessDenied")
        self.assertIn("aborted the unfinished upload", result.err)
        self.assert_aborted()

    def answer_with_id(self, *others):
        """Returns the answer with an ID and these other elements."""
        return fake_s3.xml("InitiateMultipartUploadResult", *others,
                           ("UploadId", "id-of-somebody"))

    def assert_not_used(self, result, reason):
        """Checks that nothing happened to the upload that the ID belongs to."""
        self.assert_upload_failed(
            result, "s3://bucket/key got no clear answer.*may be left.*\n.*"
            f"cannot start a multipart upload of s3://bucket/key: .*{reason}")
        sent = [str(r) for r in self.store.requests if "uploadId" in r.query]
        self.assertEqual(sent, [])
        self.assertEqual(self.store.objects["key"].data, OLD)

    def test_answer_for_another_object(self):
        for names in CONTRADICTIONS:
            with self.subTest(names=names):
                self.reset()
                self.answer_start(self.answer_with_id(*names))
                self.assert_not_used(self.upload(), "'.*' instead")

    def test_answer_with_two_ids(self):
        self.answer_start(self.answer_with_id(("UploadId", "other")))
        self.assert_not_used(self.upload(), "more than one <UploadId>")

    def test_access_points_have_another_name_than_their_bucket(self):
        alias = "mine-0123456789abcdef-s3alias"
        self.store.aliases = {alias}
        command = ("cp", self.file, f"s3://{alias}/key", "--part-size", "5M")
        self.assert_uploaded(self.tcp(*command))
        self.answer_start(
            self.answer_with_id(("Bucket", "bucket"), ("Key", "different")))
        self.assert_upload_failed(self.tcp(*command), "'different' instead")


class LostAnswers(MultipartTest):
    """An upload whose answer got lost is neither a success nor a failure."""

    def setUp(self):
        super().setUp()
        # If an old connection was closed, old versions of libcurl send the
        # request again by themselves. That would use up one of the answers.
        # tests/s3_test.cc covers old connections.
        self.store.keep_alive = False

    def test_answer_lost_after_the_commit(self):
        self.answer_commits(self.commit_and_lose_answer, None)
        self.assert_unknown(self.upload())
        self.assertEqual(self.store.objects["key"].data, DATA)
        self.assertEqual(len(self.store.commits()), 2)

    def test_answer_lost_and_then_an_error_without_a_reason(self):
        """Tests that a missing reason doesn't pass for a success."""
        for body in (b"<Error/>", b"<Error></Error>",
                     b"<Error><Code/><Message/></Error>"):
            with self.subTest(body=body):
                self.reset()
                self.answer_commits(fake_s3.NO_ANSWER, fake_s3.Reply(body=body))
                result = self.upload()
                self.assert_unknown(result)
                self.assertIn("an error without a code", result.err)
                self.assertEqual(self.store.objects["key"].data, OLD)

    def test_answer_lost_and_upload_gone_without_a_commit(self):

        def lose_upload(request):
            del request  # All that matters is that it arrived.
            self.store.uploads.clear()
            return fake_s3.NO_ANSWER

        for old in (OLD, None):
            with self.subTest(old=old is not None):
                self.reset(old)
                self.answer_commits(lose_upload, None)
                self.assert_unknown(self.upload())
                self.assertEqual("key" in self.store.objects, old is not None)

    def test_gateway_lost_the_answer(self):
        for status in (502, 504):
            with self.subTest(status=status):
                self.reset()

                def gateway(request, status=status):
                    self.store.perform(request)
                    return fake_s3.Reply(status, b"<html>Bad Gateway</html>")

                self.answer_commits(gateway, None)
                self.assert_unknown(self.upload())

    def test_no_answer_at_all(self):
        self.answer_commits(fake_s3.NO_ANSWER)
        self.assert_unknown(self.upload())
        self.assertEqual(len(self.store.commits()), 4)
        self.assertEqual(self.store.objects["key"].data, OLD)

    def test_answer_lost_before_the_commit(self):
        self.answer_commits(fake_s3.NO_ANSWER, None)
        self.assert_uploaded(self.upload())

    def test_store_that_repeats_its_answer(self):
        # AWS answers a repeated completion with success for a while.
        success = fake_s3.Reply(body=f"<{COMPLETED}/>".encode())
        self.answer_commits(self.commit_and_lose_answer, success)
        self.assert_uploaded(self.upload())

    def test_later_error_about_the_parts_is_conclusive(self):
        self.answer_commits(fake_s3.NO_ANSWER,
                            fake_s3.error(400, "InvalidPart", "part 1"))
        self.assert_upload_failed(self.upload(), "InvalidPart: part 1")
        self.assert_aborted()

    def test_later_error_about_something_else_is_not(self):
        self.answer_commits(fake_s3.NO_ANSWER,
                            fake_s3.error(403, "AccessDenied"))
        self.assert_unknown(self.upload())

    def test_upload_that_never_existed_is_a_failure(self):
        self.answer_commits(
            fake_s3.error(404, "NoSuchUpload", "aborted by someone"))
        self.assert_upload_failed(self.upload(),
                                  "NoSuchUpload: aborted by someone")

    def test_failed_abort_does_not_hide_the_first_error(self):

        def hook(request):
            if request.method == "DELETE":
                return fake_s3.error(403, "AccessDenied")
            if request.method == "POST" and "uploadId" in request.query:
                return fake_s3.error(400, "InvalidPart", "the first error")
            return None

        self.store.hook = hook
        result = self.upload()
        self.assert_upload_failed(result, "InvalidPart: the first error")
        self.assertRegex(
            result.err,
            "could NOT abort the upload of s3://bucket/key, upload ID id-")

    def test_only_the_unknown_upload_is_left_alone(self):
        tree = self.directory / "tree"
        tree.mkdir()
        for name in ("a", "b"):
            (tree / name).write_bytes(DATA)
        aborted = threading.Event()

        def commit_without_an_answer(request):
            keys = [commit.key for commit in self.store.commits()]
            self.store.perform(request)
            if keys.count("p/a") == 1:
                return fake_s3.NO_ANSWER
            return fake_s3.error(404, "NoSuchUpload")

        def hook(request):
            is_commit = (request.method == "POST" and
                         "uploadId" in request.query)
            if is_commit and request.key == "p/a":
                return commit_without_an_answer(request)
            if request.key == "p/b" and request.query.get("partNumber") == "2":
                # This upload can't be complete before the other one fails.
                aborted.wait(10)
            if request.method == "DELETE":
                aborted.set()
            return None

        self.store.hook = hook
        result = self.tcp("sync", tree, "s3://bucket/p/", "--part-size", "5M",
                          "--concurrency", 4)
        self.assertEqual(result.code, 1, self.describe(result))
        self.assertRegex(result.err, "unknown whether.*s3://bucket/p/a")
        deleted = {request.key for request in self.store.sent("DELETE")}
        self.assertEqual(deleted, {"p/b"})


class ChangingFile(MultipartTest):
    """Uploads of files that somebody changes meanwhile."""

    # The first one ends there, because no new object exists.
    CHANGED = "file changed while it was being uploaded\n"
    CHANGED_TOO_LATE = ("file changed while it was being uploaded, .*"
                        "s3://bucket/key.*previous.*without --skip-unchanged")

    def edit(self, path):
        """Changes one byte in the second part, and nobody can see when."""
        times = path.stat()
        with path.open("r+b") as file:
            file.seek(-1, os.SEEK_END)
            file.write(b"!")
        os.utime(path, ns=(times.st_atime_ns, times.st_mtime_ns))

    def replace(self, path):
        """Puts another file with the same size and time in its place."""
        times = path.stat()
        other = self.directory / "other"
        other.write_bytes(bytes(len(DATA)))
        os.utime(other, ns=(times.st_atime_ns, times.st_mtime_ns))
        other.replace(path)

    def test_change_between_two_parts(self):
        self.change_at(self.edit, "PUT", "partNumber")
        self.assert_failed(self.upload("--concurrency", 1), self.CHANGED)
        self.assert_aborted()

    def test_change_after_the_last_read(self):
        """Tests that nobody takes the object for the current file.

        It is newer than the change. So --skip-unchanged would skip the file
        from then on.
        """
        for change in (self.edit, self.replace):
            for where in (("PUT",), ("POST", "uploadId")):
                with self.subTest(change=change.__name__, where=where):
                    self.reset()
                    self.change_at(change, *where)
                    size = "5M" if where[0] == "POST" else "1G"
                    result = self.upload("--part-size", size)
                    self.assert_failed(result, self.CHANGED_TOO_LATE)
                    # The upload is complete, so there is nothing to abort.
                    self.assertNotIn("abort", result.err)

    def test_file_that_hides_its_data(self):
        """Tests a file whose size says that it is empty, as in /proc."""
        result = self.tcp("cp", "/proc/version", "s3://bucket/key")
        self.assert_failed(result, "/proc/version has data, although .*size")
        self.assertEqual(self.store.objects["key"].data, OLD)


if __name__ == "__main__":
    unittest.main()

# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
"""verbs3 cp of a file in several parts: success only if the store says so."""

import dataclasses
import threading
from xml.etree import ElementTree

from cli_test import CliTest, MIB
from fake_s3 import NO_ANSWER, XMLNS, Reply, error, etag_of, xml

PART = 5 * MIB
DATA = b"A" * PART + b"Z"
OLD = b"o" * len(DATA)  # an older object with the same size
SAID_SUCCESS = r"Uploaded|Verified"


def error_xml(code, message="", start="<Error>", end="</Error>"):
    return f"{start}<Code>{code}</Code><Message>{message}</Message>{end}".encode()


class MultipartTest(CliTest):
    def setUp(self):
        super().setUp()
        self.file = self.directory / "file"
        self.reset()

    def reset(self, old=OLD):
        self.file.write_bytes(DATA)
        self.store.hook = None
        self.store.requests.clear()
        self.store.uploads.clear()
        self.store.objects.clear()
        if old is not None:
            self.store.put("key", old)

    def upload(self, *flags):
        return self.tcp("cp", self.file, "s3://bucket/key", "--part-size", "5M", *flags)

    def answer_commits(self, *answers):
        """The n-th completion gets the n-th answer, and later ones get the last.

        An answer is a Reply, NO_ANSWER, None (behave well), or a function that is
        called with the request and returns one of them.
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

    def commit_and_lose_answer(self, request):
        self.store.perform(request)
        return NO_ANSWER

    def assert_uploaded(self, result):
        self.assert_succeeded(result)
        self.assertEqual(self.store.objects["key"].data, DATA)
        self.assertEqual(self.store.uploads, {})

    def assert_upload_failed(self, result, reason):
        self.assert_failed(result, reason)
        self.assertNotRegex(result.out, SAID_SUCCESS)
        self.assertEqual(self.file.read_bytes(), DATA)

    def assert_aborted(self):
        self.assertEqual(self.store.uploads, {}, "the unfinished upload is still there")


class Completion(MultipartTest):
    """W04: only the right document confirms a completed upload."""

    def test_parts_are_listed_in_order(self):
        last_done = threading.Event()

        def hook(request):  # part 2 is stored before part 1
            if request.query.get("partNumber") == "2":
                last_done.set()
            elif request.query.get("partNumber") == "1":
                self.assertTrue(last_done.wait(10))
            return None
        self.store.hook = hook
        self.assert_uploaded(self.upload())
        self.assertEqual(len(self.store.commits()), 1)
        parts = ElementTree.fromstring(self.store.commits()[0].body).findall(f"{{{XMLNS}}}Part")
        self.assertEqual([(p.findtext("{*}PartNumber"), p.findtext("{*}ETag")) for p in parts],
                         [("1", etag_of(DATA[:PART])), ("2", etag_of(b"Z"))])

    def test_forms_of_a_success(self):
        name = "CompleteMultipartUploadResult"
        for body in (f"<{name}/>", f"<{name}></{name}>", f'<{name} xmlns="{XMLNS}"><ETag>"x"</ETag></{name}>',
                     f"<s3:{name} xmlns:s3='{XMLNS}'><s3:ETag>x</s3:ETag></s3:{name}>",
                     f'<?xml version="1.0" encoding="UTF-8"?>\n\n<{name}>\n  <Key>k&#101;y</Key>\n</{name}>\n',
                     f"<s3:{name} xmlns:s3='{XMLNS}'><s3:Bucket>bucket</s3:Bucket><s3:Key>key</s3:Key></s3:{name}>",
                     f'   \n<?xml version="1.0"?><!-- slow --><{name}><Key><![CDATA[key]]></Key></{name}>'):
            with self.subTest(body=body):
                self.reset()

                def commit(request, body=body):
                    self.store.perform(request)
                    return Reply(body=body.encode())
                self.answer_commits(commit)
                self.assert_uploaded(self.upload())
                self.assertEqual(len(self.store.commits()), 1)

    def test_answers_that_confirm_nothing(self):
        name = "CompleteMultipartUploadResult"
        for body in ("", "  \n", "OK", f"<{name}>", f"<{name}><ETag>x</{name}>", f"<{name}></{name}", f"{name}",
                     "<html><body>welcome</body></html>", f"<Other><{name}/></Other>", f"<Not{name}/>",
                     f"<{name}Not/>", f"<{name}/><{name}/>", "<ListPartsResult/>"):
            with self.subTest(body=body):
                self.reset()
                self.answer_commits(Reply(body=body.encode()), error(404, "NoSuchUpload"))
                self.assert_upload_failed(self.upload(), "unknown whether.*key.*id-")
                self.assertEqual(self.store.objects["key"].data, OLD)
                self.assertEqual(len(self.store.commits()), 2)

    def test_empty_answer_every_time(self):
        self.answer_commits(Reply())
        self.assert_upload_failed(self.upload(), "unknown whether.*not a CompleteMultipartUploadResult")
        self.assertEqual(len(self.store.commits()), 4)

    def test_permanent_error_inside_a_success(self):
        for start, end in (("<Error>", "</Error>"), ('  <Error xmlns="urn:s3">', "</Error>\n"),
                           ('<?xml version="1.0"?>\n<a:Error xmlns:a="urn:s3">', "</a:Error>")):
            with self.subTest(start=start):
                self.reset()
                body = error_xml("InvalidPart", "wrong &lt;part&gt; &amp; order", start, end)
                if "a:" in start:
                    body = body.replace(b"<Code", b"<a:Code").replace(b"</Code", b"</a:Code")
                    body = body.replace(b"<Message", b"<a:Message").replace(b"</Message", b"</a:Message")
                self.answer_commits(Reply(body=body))
                self.assert_upload_failed(self.upload(), "InvalidPart: wrong <part> & order")
                self.assertEqual(len(self.store.commits()), 1, "asking again can't help")
                self.assert_aborted()

    def test_permanent_error_with_an_error_status(self):
        self.answer_commits(error(400, "EntityTooSmall", "too small"))
        self.assert_upload_failed(self.upload(), "HTTP 400, EntityTooSmall: too small")
        self.assertEqual(len(self.store.commits()), 1)
        self.assert_aborted()

    def test_transient_errors_are_retried_with_their_reason(self):
        self.store.keep_alive = False  # for NO_ANSWER, see LostAnswers
        for answer, reason in (
                (Reply(body=error_xml("InternalError", "try again")), "InternalError: try again"),
                (Reply(body=b'<?xml version="1.0"?>\n' + error_xml("SlowDown")), "SlowDown"),
                (error(503, "SlowDown", "later"), "HTTP 503, SlowDown: later"),
                (Reply(500), "HTTP 500"), (Reply(429), "HTTP 429"),
                (error(400, "RequestTimeout"), "RequestTimeout"),
                (NO_ANSWER, "server 127.0.0.1: "),
                (Reply(), "CompleteMultipartUploadResult")):
            with self.subTest(reason=reason):
                self.reset()
                self.answer_commits(answer, None)
                result = self.upload("-v")
                self.assert_uploaded(result)
                self.assertEqual(len(self.store.commits()), 2)
                self.assertRegex(result.err, f"retrying POST s3://bucket/key.*{reason}")

    def test_transient_error_that_stays(self):
        self.answer_commits(Reply(body=error_xml("InternalError", "sorry")))
        self.assert_upload_failed(self.upload(), "InternalError: sorry")
        self.assertEqual(len(self.store.commits()), 4)
        self.assert_aborted()


class CompletionIdentity(MultipartTest):
    """R4: an answer that names another object confirms nothing about this one."""

    def result(self, *names):
        return Reply(body=xml("CompleteMultipartUploadResult", *names, ("ETag", '"x"')))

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

    def assert_unknown(self, result):
        self.assert_upload_failed(result, "unknown whether.*s3://bucket/key.*id-")
        self.assertEqual(self.store.sent("DELETE"), [], "nothing may be deleted or aborted")

    def test_answer_for_another_object(self):
        for names in self.CONTRADICTIONS:
            with self.subTest(names=names):
                self.reset()
                self.answer_commits(self.result(*names))
                self.assert_unknown(self.upload())
                self.assertEqual(self.store.objects["key"].data, OLD)
                self.assertEqual(len(self.store.commits()), 1)

    def test_answer_for_another_object_after_a_lost_one(self):
        for names in self.CONTRADICTIONS:
            with self.subTest(names=names):
                self.reset()
                self.answer_commits(NO_ANSWER, self.result(*names))
                self.assert_unknown(self.upload())
                self.assertEqual(len(self.store.commits()), 2)

    def test_names_are_compared_as_they_are(self):
        for key in ("a&b<c>'d\".txt", " space around ", "%41+%2B", "ü/ß/日本", "a//b/"[:-1], "]]>"):
            with self.subTest(key=key):
                self.reset()
                self.assert_succeeded(self.tcp("cp", self.file, "s3://bucket/" + key, "--part-size", "5M"))
                self.assertEqual(self.store.objects[key].data, DATA)

    def test_access_points_have_another_name_than_their_bucket(self):
        """S3 states the bucket, not the alias of the access point."""
        for alias in ("mine-0123456789abcdef-s3alias", "mine--op-s3"):
            with self.subTest(alias=alias):
                self.reset()
                self.store.aliases = {alias}
                target = f"s3://{alias}/key"
                self.assert_uploaded(self.tcp("cp", self.file, target, "--part-size", "5M"))
                self.store.requests.clear()
                self.answer_commits(self.result(("Bucket", "bucket"), ("Key", "different")))
                self.assert_upload_failed(self.tcp("cp", self.file, target, "--part-size", "5M"), "unknown whether")


class PartTags(MultipartTest):
    """W04: the completion lists what the store answered for each part."""

    def change_etag(self, number, etag):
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
        self.assert_upload_failed(self.upload(), "InvalidPart")  # the fake store knows only its own tags
        parts = ElementTree.fromstring(self.store.commits()[0].body).findall(f"{{{XMLNS}}}Part")
        self.assertEqual(parts[0].findtext("{*}ETag"), etag)


class Start(MultipartTest):
    """W04: the same rules hold for the request that starts an upload."""

    def test_answers_without_an_upload_id(self):
        for body in (b"", b"<Other><UploadId>x</UploadId></Other>", b"<InitiateMultipartUploadResult/>",
                     b"<InitiateMultipartUploadResult><UploadId>x</UploadId>"):
            with self.subTest(body=body):
                self.reset()
                self.store.hook = lambda r, b=body: Reply(body=b) if "uploads" in r.query else None
                self.assert_upload_failed(self.upload(), "cannot start a multipart upload")
                self.assertEqual(self.store.sent("PUT"), [])

    def test_permanent_error_inside_a_success(self):
        self.store.hook = lambda r: Reply(
            body=error_xml("AccessDenied", "no")) if "uploads" in r.query else None
        self.assert_upload_failed(self.upload("--concurrency", 1), "AccessDenied: no")
        self.assertEqual(len(self.store.sent("POST", "uploads")), 1)

    def test_special_characters_in_the_upload_id(self):
        def hook(request):
            if "uploads" not in request.query:
                return None
            reply = self.store.perform(request)
            upload_id, upload = self.store.uploads.popitem()
            self.store.uploads["<&>+/ é"] = upload
            return dataclasses.replace(reply, body=reply.body.replace(
                upload_id.encode(), "&lt;&amp;&#62;+/&#x20;é".encode()))
        self.store.hook = hook
        self.assert_uploaded(self.upload())


class LostAnswers(MultipartTest):
    """W05: an upload whose answer got lost is neither a success nor a failure."""

    def setUp(self):
        super().setUp()
        # Old versions of libcurl send a request again by themselves if an old connection was closed, and that would
        # use up one of the answers. s3_test covers old connections.
        self.store.keep_alive = False

    def assert_unknown(self, result):
        self.assert_upload_failed(result, "unknown whether.*s3://bucket/key.*id-")
        self.assertEqual(self.store.sent("DELETE"), [], "nothing may be deleted or aborted")

    def test_answer_lost_after_the_commit(self):
        self.answer_commits(self.commit_and_lose_answer, None)
        self.assert_unknown(self.upload())
        self.assertEqual(self.store.objects["key"].data, DATA)
        self.assertEqual(len(self.store.commits()), 2)

    def test_answer_lost_and_upload_gone_without_a_commit(self):
        for old in (OLD, None):
            with self.subTest(old=old is not None):
                self.reset(old)

                def lose_upload(request):
                    self.store.uploads.clear()
                    return NO_ANSWER
                self.answer_commits(lose_upload, None)
                self.assert_unknown(self.upload())
                self.assertEqual("key" in self.store.objects, old is not None)

    def test_gateway_lost_the_answer(self):
        for status in (502, 504):
            with self.subTest(status=status):
                self.reset()

                def gateway(request, status=status):
                    self.store.perform(request)
                    return Reply(status, b"<html>Bad Gateway</html>")
                self.answer_commits(gateway, None)
                self.assert_unknown(self.upload())

    def test_no_answer_at_all(self):
        self.answer_commits(NO_ANSWER)
        self.assert_unknown(self.upload())
        self.assertEqual(len(self.store.commits()), 4)
        self.assertEqual(self.store.objects["key"].data, OLD)

    def test_answer_lost_before_the_commit(self):
        self.answer_commits(NO_ANSWER, None)
        self.assert_uploaded(self.upload())

    def test_store_that_repeats_its_answer(self):
        # AWS answers a repeated completion with success for a while.
        success = Reply(body=b"<CompleteMultipartUploadResult/>")
        self.answer_commits(self.commit_and_lose_answer, success)
        self.assert_uploaded(self.upload())

    def test_later_error_about_the_parts_is_conclusive(self):
        self.answer_commits(NO_ANSWER, error(400, "InvalidPart", "part 1"))
        self.assert_upload_failed(self.upload(), "InvalidPart: part 1")
        self.assert_aborted()

    def test_later_error_about_something_else_is_not(self):
        self.answer_commits(NO_ANSWER, error(403, "AccessDenied"))
        self.assert_unknown(self.upload())

    def test_upload_that_never_existed_is_a_failure(self):
        self.answer_commits(error(404, "NoSuchUpload", "aborted by someone"))
        self.assert_upload_failed(self.upload(), "NoSuchUpload: aborted by someone")

    def test_failed_abort_does_not_hide_the_first_error(self):
        def hook(request):
            if request.method == "DELETE":
                return error(403, "AccessDenied")
            if request.method == "POST" and "uploadId" in request.query:
                return error(400, "InvalidPart", "the first error")
            return None
        self.store.hook = hook
        result = self.upload()
        self.assert_upload_failed(result, "InvalidPart: the first error")
        self.assertRegex(result.err, "could NOT abort the upload of s3://bucket/key, upload ID id-")

    def test_only_the_unknown_upload_is_left_alone(self):
        tree = self.directory / "tree"
        tree.mkdir()
        for name in ("a", "b"):
            (tree / name).write_bytes(DATA)
        aborted = threading.Event()

        def hook(request):
            if request.method == "POST" and "uploadId" in request.query and request.key == "p/a":
                first = sum(r.key == "p/a" for r in self.store.commits()) == 1
                self.store.perform(request)
                return NO_ANSWER if first else error(404, "NoSuchUpload")
            if request.method == "PUT" and request.key == "p/b" and request.query["partNumber"] == "2":
                aborted.wait(10)  # so that this upload can't be complete before the other one fails
            if request.method == "DELETE":
                aborted.set()
            return None
        self.store.hook = hook
        result = self.tcp("sync", tree, "s3://bucket/p/", "--part-size", "5M", "--concurrency", 4)
        self.assertEqual(result.code, 1, self.describe(result))
        self.assertRegex(result.err, "unknown whether.*s3://bucket/p/a")
        self.assertEqual({r.key for r in self.store.sent("DELETE")}, {"p/b"})

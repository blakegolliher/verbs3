# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
"""verbs3 cp from the store: a file appears only if it is complete and right."""

import dataclasses
import re
import threading
import unittest

import cli_test
import fake_s3

OLD = b"what was there before"


class DownloadTest(cli_test.CliTest):
    """Downloads an object over a file that exists already.

    Attributes:
        target: The file, which contains OLD at first.
    """

    def setUp(self):
        super().setUp()
        self.target = self.directory / "target"
        self.target.write_bytes(OLD)

    def download(self, **options):
        """Downloads the object in parts of 5 MiB."""
        return self.tcp("cp", "s3://bucket/key", self.target, "--part-size",
                        "5M", **options)

    def change_replies(self, method, **changes):
        """Replaces fields of the replies to requests of this method."""

        def hook(request):
            if request.method != method or not request.key:
                return None
            return dataclasses.replace(self.store.perform(request), **changes)

        self.store.hook = hook

    def assert_downloaded(self, result, data):
        """Checks that the file has this content now."""
        self.assert_succeeded(result)
        self.assertEqual(self.target.read_bytes(), data)
        self.assert_no_leftovers()

    def assert_refused(self, result, reason):
        """Checks that the download failed and left the old file as it was."""
        self.assert_failed(result, reason)
        self.assertEqual(self.target.read_bytes(), OLD)
        self.assert_no_leftovers()

    def assert_no_leftovers(self):
        """Checks that there is no temporary file."""
        names = [path.name for path in self.directory.iterdir()]
        self.assertEqual(names, ["target"])


class ObjectLength(DownloadTest):
    """The length from HEAD is right, and exactly that much arrives."""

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
                self.assert_refused(
                    self.download(),
                    "(?i)HEAD s3://bucket/key: .*content-length")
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
        self.store.hook = fake_s3.answer_only(lambda r: r.method == "GET",
                                              fake_s3.Reply(204))
        self.assert_refused(self.download(), "0 bytes instead of 4")


class WholeObjects(DownloadTest):
    """A request without a range must get the whole object.

    A part of a larger object can have the same length.
    """

    def reply_to_get(self, *reply):
        """Starts again, with a store that answers GET with Reply(*reply)."""
        self.store.requests.clear()
        self.target.write_bytes(OLD)
        self.store.hook = fake_s3.answer_only(lambda r: r.method == "GET",
                                              fake_s3.Reply(*reply))

    def test_ordinary_replies(self):
        for data in (b"data", b""):
            with self.subTest(data=data):
                self.store.put("key", data)
                self.assert_downloaded(self.download(), data)
                self.assertNotIn("range", self.store.sent("GET")[-1].headers)

    def test_unrequested_part(self):
        self.store.put("key", b"data")
        headers = {
            "ETag": self.store.objects["key"].etag,
            "Content-Range": "bytes 4-7/8",
        }
        self.reply_to_get(206, b"tail", headers)
        self.assert_refused(
            self.download(),
            "s3://bucket/key.*whole object.*HTTP 206 instead of 200")
        self.assertEqual(len(self.store.sent("GET")), 1,
                         "asking again can't help")

    def test_other_successes(self):
        """Tests also an empty object, where no byte can be missing."""
        for data in (b"data", b""):
            self.store.put("key", data)
            for status in (201, 202, 203, 204, 206):
                if status == 204 and data:
                    # It has no body. See test_success_without_a_body.
                    continue
                with self.subTest(data=data, status=status):
                    self.reply_to_get(status, data)
                    self.assert_refused(self.download(),
                                        f"HTTP {status} instead of 200")

    def test_status_200_with_a_range(self):
        self.store.put("key", b"data")
        for interval in ("bytes 4-7/8", "bytes 0-3/8", "bytes 0-3/4",
                         "bytes */4", "nonsense"):
            with self.subTest(interval=interval):
                self.reply_to_get(200, b"tail", {"Content-Range": interval})
                self.assert_refused(self.download(),
                                    f"whole object.*{re.escape(interval)}")

    def test_replaced_after_the_head_request(self):
        self.store.put("key", b"data")
        self.reply_to_get(200, b"tail", {"ETag": '"other"'})
        self.assert_refused(self.download(), "changed")


class Ranges(DownloadTest):
    """Every part is the right range of the same version of the object."""

    PART = 5 * cli_test.MIB
    DATA = b"A" * PART + b"Z"
    ETAG = '"snapshot"'
    FIRST = f"bytes=0-{PART - 1}"
    LAST = f"bytes={PART}-{PART}"

    def setUp(self):
        super().setUp()
        self.reset()

    def reset(self):
        self.target.write_bytes(OLD)
        self.store.requests.clear()
        self.store.put("key", self.DATA, self.ETAG)

    def changed(self, reply, headers=None, **fields):
        """Returns the reply with other fields.

        The headers are added to those of the reply. None removes one.
        """
        merged = {**reply.headers, **(headers or {})}
        present = {name: v for name, v in merged.items() if v is not None}
        return dataclasses.replace(reply, headers=present, **fields)

    def change_part(self, wanted, **changes):
        """Changes the reply to one of the two ranges."""

        def hook(request):
            if request.headers.get("range") != wanted:
                return None
            return self.changed(self.store.perform(request), **changes)

        self.store.hook = hook

    def test_parts_are_pinned_to_the_version_of_the_head_request(self):
        self.assert_downloaded(self.download(), self.DATA)
        asked = [(r.headers.get("range"), r.headers.get("if-match"))
                 for r in self.store.sent("GET")]
        self.assertCountEqual(asked, [(self.FIRST, self.ETAG),
                                      (self.LAST, self.ETAG)])

    def test_one_request_for_an_object_of_exactly_one_part(self):
        self.store.put("key", self.DATA[1:])
        self.assert_downloaded(self.download(), self.DATA[1:])
        ranges = [r.headers.get("range") for r in self.store.sent("GET")]
        self.assertEqual(ranges, [None])

    def test_last_part_arrives_first(self):
        last_done = threading.Event()

        def hook(request):
            if request.headers.get("range") == self.LAST:
                last_done.set()
            elif request.headers.get("range") == self.FIRST:
                self.assertTrue(last_done.wait(10))
            return None

        self.store.hook = hook
        self.assert_downloaded(self.download(), self.DATA)

    def test_wrong_ranges_are_refused(self):
        part = self.PART
        size = len(self.DATA)
        intervals = (
            # The first one is that of the other part.
            f"bytes 0-{part - 1}/{size}",
            f"bytes {part}-{part + 1}/{size}",
            f"bytes {part - 1}-{part}/{size}",
            f"bytes {part}-{part}/{size + 1}",
            f"bytes {part}-{part}/*",
            f"bytes */{size}",
            f"bytes {part}-{part}",
            f"bytes {part}-{part}/{size}x",
            f"bytes={part}-{part}/{size}",
            f"items {part}-{part}/{size}",
            f"{part}-{part}/{size}",
            "bytes",
            "",
            None,
        )
        for interval in intervals:
            with self.subTest(interval=interval):
                self.reset()
                self.change_part(self.LAST, headers={"Content-Range": interval})
                self.assert_refused(self.download(), "range")

    def test_server_ignores_the_range(self):
        # As many bytes as the range has, but from the start of the object.
        self.change_part(self.LAST,
                         status=200,
                         body=b"A",
                         headers={"Content-Range": None})
        self.assert_refused(self.download(), "ignored the range.*HTTP 200")

    def test_server_ignores_the_range_and_sends_everything(self):
        self.change_part(self.LAST,
                         status=200,
                         body=self.DATA,
                         headers={"Content-Range": None})
        self.assert_refused(self.download(), "more than the expected 1 bytes")
        self.assertLessEqual(len(self.store.sent("GET")), 2,
                             "asking again can't help")

    def replace_after_the_first_part(self, pins_versions):
        """Makes the store ignore If-Match, unless it pins versions."""
        first_done = threading.Event()

        def hook(request):
            if request.headers.get("range") == self.FIRST:
                reply = self.store.perform(request)
                self.store.put("key", self.DATA.lower())
                first_done.set()
                return reply
            if request.headers.get("range") == self.LAST:
                self.assertTrue(first_done.wait(10))
                if not pins_versions:
                    request.headers.pop("if-match", None)
            return None

        self.store.hook = hook

    def test_object_replaced_between_the_parts(self):
        for pins_versions in (True, False):
            with self.subTest(pins_versions=pins_versions):
                self.reset()
                self.replace_after_the_first_part(pins_versions)
                self.assert_refused(self.download(), "changed")
                self.assertEqual(len(self.store.sent("GET")), 2)

    def test_part_without_an_etag(self):
        self.change_part(self.LAST, headers={"ETag": None})
        self.assert_refused(self.download(), "ETag")

    def test_object_without_a_usable_etag(self):
        two_headers = (['"a"', '"b"'], ['"same"', '"same"'], ['"a"', "*"])
        etags = (None, "", 'W/"weak"', 'w/"weak"', "*", '""', "unquoted", '"',
                 '"open', 'closed"', '"a" "b"', '"a", "b"', '"a""b"',
                 '"with space"', *two_headers)
        etag = None

        def hook(request):
            return self.changed(self.store.perform(request), {"ETag": etag})

        for etag in etags:
            with self.subTest(etag=etag):
                self.reset()
                self.store.hook = hook
                self.assert_refused(self.download(),
                                    f"ETag.*--part-size {len(self.DATA)}")
                self.assertEqual(self.store.sent("GET"), [])
                # The advice in the message works, because a single reply is
                # always that of a single version.
                advised = self.tcp("cp", "s3://bucket/key", self.target,
                                   "--part-size", len(self.DATA))
                self.assert_downloaded(advised, self.DATA)

    def test_unusual_but_valid_etags(self):
        for etag in ('"d41d8cd98f00b204e9800998ecf8427e-2"', '"a,b"', '"W/"',
                     '"*"', "\"it's/{valid}\""):
            with self.subTest(etag=etag):
                self.reset()
                self.store.put("key", self.DATA, etag)
                self.assert_downloaded(self.download(), self.DATA)
                pinned = {r.headers["if-match"] for r in self.store.sent("GET")}
                self.assertEqual(pinned, {etag})

    def test_part_with_two_etags(self):
        self.change_part(self.LAST, headers={"ETag": [self.ETAG, '"other"']})
        self.assert_refused(self.download(), "changed")


if __name__ == "__main__":
    unittest.main()

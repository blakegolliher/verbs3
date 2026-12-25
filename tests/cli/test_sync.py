# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
"""What sync uploads, what it skips, and what it believes. W11"""

import os
import unittest

from cli_test import CliTest, KIB
from fake_s3 import Reply

LATER = "2099-01-01T00:00:00.000Z"


class SyncTest(CliTest):

    def setUp(self):
        super().setUp()
        self.root = self.directory / "tree"
        self.root.mkdir()

    def file(self, name, data=b"data"):
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
        return path

    def store_later(self, name, data=b"data"):
        self.store.put("x/" + name, data, modified=LATER)

    def sync(self, *args, **options):
        return self.tcp("sync", self.root, "s3://bucket/x/", *args, **options)

    def uploaded(self):
        return sorted(r.key.removeprefix("x/") for r in self.store.sent("PUT"))

    def assert_no_upload(self):
        self.assertEqual(self.uploaded(), [])


class Discovery(SyncTest):

    def test_every_kind_of_entry(self):
        self.file("a")
        self.file("with space/ü &+%41.txt", b"special")
        self.file("deep/er/b", b"")
        (self.root / "empty").mkdir()
        (self.root / "link").symlink_to("a")
        (self.root / "linked directory").symlink_to("deep")
        os.mkfifo(self.root / "pipe")
        result = self.sync()
        self.assert_succeeded(result)
        self.assertEqual({k: o.data for k, o in self.store.objects.items()}, {
            "x/a": b"data", "x/with space/ü &+%41.txt": b"special", "x/deep/er/b": b""})
        for reason in ("empty (empty directory)", "link (symlink)", "linked directory (symlink)",
                       "pipe (not a regular file)"):
            self.assertIn(f"Skipped {reason}\n", result.out)
        self.assertIn("Verified: all 3 objects", result.out)

    def test_empty_directory(self):
        result = self.sync()
        self.assert_succeeded(result)
        self.assertIn("Nothing to upload", result.out)


class SkipUnchanged(SyncTest):

    def skip(self, **options):
        return self.sync("--skip-unchanged", **options)

    def test_only_what_is_older_and_as_large_is_skipped(self):
        for name in ("same", "larger", "older", "missing", "same time"):
            self.file(name)
        self.store_later("same")
        self.store_later("larger", b"more data")
        self.store.put("x/older", b"data", modified="2001-01-01T00:00:00Z")
        os.utime(self.root / "same time", (0, 1_000_000_000))
        self.store.put("x/same time", b"data", modified="2001-09-09T01:46:40.999Z")
        self.store_later("unrelated")
        self.store.put("x", b"data", modified=LATER)
        result = self.skip()
        self.assert_succeeded(result)
        self.assertEqual(self.uploaded(), ["larger", "missing", "older", "same time"])
        self.assertIn("Skipped 1 unchanged file\n", result.out)

    def test_several_pages_and_encoded_keys(self):
        names = [f"{i:02} ü+&%.txt" for i in range(25)]
        for name in names:
            self.file(name)
            if name != names[20]:
                self.store_later(name)
        self.store.page_size = 4
        result = self.skip()
        self.assert_succeeded(result)
        self.assertEqual(self.uploaded(), [names[20]])
        self.assertEqual(len(self.store.sent("GET", "continuation-token")), 5 + 6)  # both listings

    def test_file_changes_during_the_listing(self):
        """Every change is noticed, also one that keeps size and time."""
        def grow(path):
            path.write_bytes(b"longer data")

        def replace(path):
            times = path.stat()
            other = self.directory / "other"
            other.write_bytes(b"DATA")
            os.utime(other, ns=(times.st_atime_ns, times.st_mtime_ns))
            other.replace(path)

        def edit(path):
            times = path.stat()
            path.write_bytes(b"DATA")
            os.utime(path, ns=(times.st_atime_ns, times.st_mtime_ns))
        for change in (grow, replace, edit):
            with self.subTest(change.__name__):
                self.store.objects.clear()
                self.store.requests.clear()
                path = self.file("changing")
                self.file("same")
                self.store_later("changing")
                self.store_later("same")

                def hook(request):
                    if "list-type" in request.query and not self.store.sent("PUT"):
                        reply = self.store.perform(request)
                        change(path)
                        return reply
                    return None
                self.store.hook = hook
                self.assert_succeeded(self.skip())
                self.assertEqual(self.uploaded(), ["changing"])
                self.assertEqual(self.store.objects["x/changing"].data, path.read_bytes())

    def test_file_disappears_during_the_listing(self):
        path = self.file("file")
        self.store_later("file")

        def hook(request):
            path.unlink(missing_ok=True)
            return None
        self.store.hook = hook
        self.assert_failed(self.skip(), f"{path}: No such file")
        self.assert_no_upload()

    def test_file_disappears_or_changes_before_its_upload(self):
        first = self.file("1", bytes(64 * KIB))
        second = self.file("2")
        for change, reason in ((second.unlink, f"cannot open {second}: No such file"),
                               (lambda: second.write_bytes(b"longer data"), f"{second} changed")):
            with self.subTest(reason):
                def hook(request):
                    if request.key == "x/1":
                        change()
                    return None
                self.store.hook = hook
                second.write_bytes(b"data")
                result = self.tcp("sync", self.root, "s3://bucket/x/", "--concurrency", 1)
                self.assert_failed(result, reason)
                self.assertNotIn("unknown", result.err)  # nothing of it was sent
                self.assertTrue(first.exists())


class Listings(SyncTest):
    """Both listings, before and after the upload, have to be complete and valid."""

    PAGE = ("<ListBucketResult>{more}<Contents><Key>x/file</Key><LastModified>{time}</LastModified>"
            "<Size>{size}</Size></Contents></ListBucketResult>")
    LAST = "<IsTruncated>false</IsTruncated>"

    def answer(self, more=LAST, time=LATER, size="4", page=PAGE):
        body = page.format(more=more, time=time, size=size).encode()

        def hook(request):
            return Reply(body=body) if "list-type" in request.query else None
        self.store.hook = hook

    def assert_refused(self, reason):
        self.store.requests.clear()
        self.file("file")
        self.assert_failed(self.sync("--skip-unchanged"), reason)
        self.assert_no_upload()
        self.store.requests.clear()
        self.assert_failed(self.sync(), "everything was uploaded.*not verified.*" + reason)
        self.assertEqual(self.uploaded(), ["file"])

    def test_control(self):
        self.answer()
        self.file("file")
        self.assert_succeeded(self.sync("--skip-unchanged"))
        self.assert_no_upload()
        self.assert_succeeded(self.sync())

    def test_empty_object(self):
        self.answer(size="0")
        self.file("file", b"")
        self.assert_succeeded(self.sync("--skip-unchanged"))
        self.assert_no_upload()
        self.assert_succeeded(self.sync())

    def test_bad_sizes(self):
        for size in ("", "-4", "4oops", " 4x", "0x4", "99999999999999999999999"):
            with self.subTest(size):
                self.answer(size=size)
                self.assert_refused("the size of x/file")

    def test_bad_times(self):
        for time in ("", "yesterday", "2099-01-01", "2099-13-01T00:00:00Z", "2099-01-01T00:00:00"):
            with self.subTest(time):
                self.answer(time=time)
                self.assert_refused("the date of x/file")

    def test_unclear_end_of_the_list(self):
        token = "<NextContinuationToken>again</NextContinuationToken>"
        for more, reason in (("", "whether there are more"),
                             ("<IsTruncated>maybe</IsTruncated>", "whether there are more"),
                             ("<IsTruncated>true</IsTruncated>", "how to get them"),
                             ("<IsTruncated>true</IsTruncated>" + token, "the same page again")):
            with self.subTest(more):
                self.answer(more=more)
                self.assert_refused(reason)

    def test_entry_without_a_key(self):
        self.answer(page=self.PAGE.replace("<Key>x/file</Key>", ""))
        self.assert_refused("without a name")

    def test_wrong_size_after_the_upload(self):
        self.answer(size="3")
        self.file("file")
        self.assert_failed(self.sync(), "x/file is stored with 3 bytes instead of 4")

    def test_missing_after_the_upload(self):
        self.answer(page="<ListBucketResult>{more}</ListBucketResult>")
        self.file("file")
        self.assert_failed(self.sync(), "x/file is missing in the bucket")


if __name__ == "__main__":
    unittest.main()

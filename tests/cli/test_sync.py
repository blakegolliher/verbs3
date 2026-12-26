# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
"""What verbs3 sync uploads, what it skips, and what it believes."""

import calendar
import os
import re
import shutil
import threading
import time
import unittest

import cli_test
import fake_s3

LATER = "2099-01-01T00:00:00.000Z"


class SyncTest(cli_test.CliTest):
    """Uploads a directory."""

    def setUp(self):
        super().setUp()
        self.root = self.directory / "tree"
        self.root.mkdir()

    def file(self, name, data=b"data"):
        """Creates a file in the directory, and returns its path."""
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
        return path

    def store_later(self, name, data=b"data"):
        """Stores an object that is newer than every file."""
        self.store.put("x/" + name, data, modified=LATER)

    def sync(self, *args, **options):
        return self.tcp("sync", self.root, "s3://bucket/x/", *args, **options)

    def uploaded(self):
        """Returns the names of the files that were uploaded in one piece."""
        return sorted(r.key.removeprefix("x/") for r in self.store.sent("PUT"))

    def assert_no_upload(self):
        self.assertEqual(self.uploaded(), [])


class Discovery(SyncTest):
    """Everything in the directory is either uploaded or reported."""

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
        stored = {key: o.data for key, o in self.store.objects.items()}
        expected = {
            "x/a": b"data",
            "x/with space/ü &+%41.txt": b"special",
            "x/deep/er/b": b"",
        }
        self.assertEqual(stored, expected)
        for reason in ("empty (empty directory)", "link (symlink)",
                       "linked directory (symlink)",
                       "pipe (not a regular file)"):
            self.assertIn(f"Skipped {reason}\n", result.out)
        self.assertIn("Verified: all 3 objects", result.out)

    def test_empty_directory(self):
        result = self.sync()
        self.assert_succeeded(result)
        self.assertIn("Nothing to upload", result.out)


class Links(SyncTest):
    """Below the directory that the user named, no symlink is followed.

    That holds also for one that appears later.
    """

    def setUp(self):
        super().setUp()
        self.outside = self.directory / "outside"
        self.outside.mkdir()
        # This is as large as the file whose place it takes.
        (self.outside / "file").write_bytes(b"else")

    def link_to_file(self, path):
        path.unlink()
        path.symlink_to(self.outside / "file")

    def link_to_directory(self, path):
        path.unlink()
        path.symlink_to(self.outside)

    def link_to_nothing(self, path):
        path.unlink()
        path.symlink_to(self.directory / "missing")

    def directory_instead(self, path):
        path.unlink()
        path.mkdir()

    def pipe_instead(self, path):
        path.unlink()
        os.mkfifo(path)

    def link_above(self, path):
        path.parent.rename(self.directory / "moved")
        path.parent.symlink_to(self.outside)

    def file_above(self, path):
        path.parent.rename(self.directory / "moved")
        path.parent.write_bytes(b"data")

    NOT_REGULAR = "is not a regular file any more"
    UNREACHABLE = ("can't be reached any more, because one of its directories "
                   "was replaced")
    REPLACEMENTS = {
        link_to_file: NOT_REGULAR,
        link_to_directory: NOT_REGULAR,
        link_to_nothing: NOT_REGULAR,
        directory_instead: NOT_REGULAR,
        pipe_instead: NOT_REGULAR,
        link_above: UNREACHABLE,
        file_above: UNREACHABLE,
    }

    def check_each_replacement(self, check):
        """Calls check(replace, path, reason) for each of them.

        The directory is new each time, and has the files 1 and deep/file.
        `path` is that of the second one.
        """
        for replace, reason in self.REPLACEMENTS.items():
            with self.subTest(replace.__name__):
                for leftover in (self.root, self.directory / "moved"):
                    shutil.rmtree(leftover, ignore_errors=True)
                self.store.objects.clear()
                self.store.requests.clear()
                self.file("1")
                check(replace, self.file("deep/file"), reason)

    def replace_once(self, replace, path, when):
        """Makes the store replace the file, at the first request that fits.

        That is the first one for which when(request) is true.
        """
        pending = [path]

        def hook(request):
            if when(request) and pending:
                replace(self, pending.pop())
            return None

        self.store.hook = hook

    def test_replaced_during_the_listing(self):

        def check(replace, path, reason):
            self.store_later("1")
            self.store_later("deep/file")
            self.replace_once(replace, path,
                              lambda request: "list-type" in request.query)
            self.assert_failed(self.sync("--skip-unchanged"),
                               f"{path} {reason}")
            self.assert_no_upload()

        self.check_each_replacement(check)

    def test_replaced_before_its_upload(self):

        def check(replace, path, reason):
            self.replace_once(replace, path,
                              lambda request: request.key == "x/1")
            result = self.tcp("sync", self.root, "s3://bucket/x/",
                              "--concurrency", 1)
            self.assert_failed(result, f"{path} {reason}")
            self.assertEqual(self.uploaded(), ["1"])

        self.check_each_replacement(check)

    def test_large_file_replaced_before_its_upload(self):
        """Tests that not even the multipart upload is started."""
        self.file("1")
        path = self.file("2", bytes(5 * cli_test.MIB + 1))
        (self.outside / "file").write_bytes(bytes(5 * cli_test.MIB + 1))
        self.replace_once(Links.link_to_file, path,
                          lambda request: request.key == "x/1")
        result = self.tcp("sync", self.root, "s3://bucket/x/", "--concurrency",
                          1, "--part-size", "5M")
        self.assert_failed(result, f"{path} is not a regular file any more")
        self.assertEqual(self.store.sent("POST"), [])

    def test_named_links_are_followed(self):
        """Uploads what the user names, also if that is a link."""
        self.file("file")
        link = self.directory / "link"
        link.symlink_to(self.root)
        self.assert_succeeded(self.tcp("sync", link, "s3://bucket/x/"))
        self.assertEqual(self.uploaded(), ["file"])
        link.unlink()
        link.symlink_to(self.outside / "file")
        self.assert_succeeded(self.tcp("cp", link, "s3://bucket/copy"))
        self.assertEqual(self.store.objects["copy"].data, b"else")

    def test_the_directory_stays_the_same_one(self):
        """Makes the name of the directory lead to another one later."""
        self.file("file")

        def hook(request):
            if "list-type" in request.query and not self.root.is_symlink():
                self.root.rename(self.directory / "moved")
                self.root.symlink_to(self.outside)
            return None

        self.store.hook = hook
        self.assert_succeeded(self.sync("--skip-unchanged"))
        self.assertEqual(self.store.objects["x/file"].data, b"data")


class SkipUnchanged(SyncTest):
    """verbs3 sync --skip-unchanged."""

    def skip(self):
        return self.sync("--skip-unchanged")

    def test_only_what_is_older_and_as_large_is_skipped(self):
        for name in ("same", "larger", "older", "missing", "same time"):
            self.file(name)
        self.store_later("same")
        self.store_later("larger", b"more data")
        self.store.put("x/older", b"data", modified="2001-01-01T00:00:00Z")
        os.utime(self.root / "same time", (0, 1_000_000_000))
        self.store.put("x/same time",
                       b"data",
                       modified="2001-09-09T01:46:40.999Z")
        self.store_later("unrelated")
        self.store.put("x", b"data", modified=LATER)
        result = self.skip()
        self.assert_succeeded(result)
        self.assertEqual(self.uploaded(),
                         ["larger", "missing", "older", "same time"])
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
        # The first listing has 5 further pages, and the second one has 6.
        self.assertEqual(len(self.store.sent("GET", "continuation-token")),
                         5 + 6)

    def change_during_the_listing(self, change, path):
        """Makes the store call change(path) before it answers a listing.

        It stops as soon as there is an upload.
        """

        def hook(request):
            if "list-type" not in request.query or self.store.sent("PUT"):
                return None
            reply = self.store.perform(request)
            change(path)
            return reply

        self.store.hook = hook

    def test_file_changes_during_the_listing(self):
        """Tests also a change that keeps the size and the time."""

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
                self.change_during_the_listing(change, path)
                self.assert_succeeded(self.skip())
                self.assertEqual(self.uploaded(), ["changing"])
                self.assertEqual(self.store.objects["x/changing"].data,
                                 path.read_bytes())

    def test_file_disappears_during_the_listing(self):
        path = self.file("file")
        self.store_later("file")

        def hook(request):
            del request  # Every request counts.
            path.unlink(missing_ok=True)
            return None

        self.store.hook = hook
        self.assert_failed(self.skip(), f"{path}: No such file")
        self.assert_no_upload()

    def test_file_disappears_or_changes_before_its_upload(self):
        first = self.file("1", bytes(64 * cli_test.KIB))
        second = self.file("2")
        cases = (
            (second.unlink, f"cannot open {second}: No such file"),
            (lambda: second.write_bytes(b"longer data"), f"{second} changed"),
        )
        for change, reason in cases:
            with self.subTest(reason):

                def hook(request, change=change):
                    if request.key == "x/1":
                        change()
                    return None

                self.store.hook = hook
                second.write_bytes(b"data")
                result = self.tcp("sync", self.root, "s3://bucket/x/",
                                  "--concurrency", 1)
                self.assert_failed(result, reason)
                # The program knows that it sent nothing of the file.
                self.assertNotIn("unknown", result.err)
                self.assertTrue(first.exists())


class Recovery(SyncTest):
    """What to do after a sync that a changing file has ended.

    The store has an object that is newer than the change, but doesn't have it.
    So --skip-unchanged would skip the file from now on.
    """

    STALE = "{path} changed.*s3://bucket/x/{name}.*without --skip-unchanged"
    # Before the date that the store has for its objects.
    MODIFIED = 1_000_000_000

    def write(self, name, data, modified=MODIFIED):
        path = self.file(name, data)
        os.utime(path, (modified, modified))
        return path

    def test_message_and_way_out(self):
        path = self.write("file", b"old")

        def hook(request):
            if request.method == "PUT":
                self.write("file", b"new", self.MODIFIED + 1)
            return None

        self.store.hook = hook
        result = self.sync("--skip-unchanged")
        self.assert_failed(result, self.STALE.format(path=path, name="file"))
        self.assertEqual(len(result.err.splitlines()), 1, "it says it twice")
        self.assertEqual(self.store.objects["x/file"].data, b"old")
        self.store.hook = None
        # This is the limit of what size and date can tell. The message and the
        # README have to say how to go on, because this can't fail.
        self.assertIn("Skipped 1 unchanged file",
                      self.sync("--skip-unchanged").out)
        self.assertEqual(self.store.objects["x/file"].data, b"old")
        self.assert_succeeded(self.sync())
        self.assertEqual(self.store.objects["x/file"].data, b"new")

    def test_change_during_an_upload_without_an_answer(self):
        """Tests a file that another file's failure keeps from being checked."""
        self.write("1", b"data")
        path = self.write("2", b"old")
        is_stored = threading.Event()

        def hook(request):
            if request.key == "x/1":
                is_stored.wait(10)
                return fake_s3.error(403, "AccessDenied")
            if request.key == "x/2":
                self.store.perform(request)
                self.write("2", b"new", self.MODIFIED + 1)
                is_stored.set()
                # Until the program has gone.
                fake_s3.wait_until(lambda: self.store.requests[-1].status, 2)
                return fake_s3.NO_ANSWER
            return None

        self.store.hook = hook
        result = self.sync()
        self.assert_failed(result, self.STALE.format(path=path, name="2"))
        self.assertRegex(result.err, "AccessDenied")
        self.assertRegex(result.err, "unknown whether .* s3://bucket/x/2 ")
        self.assertNotRegex(result.err, "/1 changed")

    def test_change_during_a_completion_while_another_file_fails(self):
        """Tests that the failure doesn't hide what the user has to repair."""
        self.write("1", b"data")
        path = self.write("2", bytes(6 * cli_test.MIB))
        in_completion = threading.Event()

        def hook(request):
            if request.key == "x/1":
                in_completion.wait(10)
                return fake_s3.error(403, "AccessDenied")
            if request.method == "POST" and "uploadId" in request.query:
                self.write("2", bytes(6 * cli_test.MIB), self.MODIFIED + 1)
                in_completion.set()
                time.sleep(0.5)  # Until the program knows the failure.
            return None

        self.store.hook = hook
        result = self.sync("--part-size", "5M")
        self.assert_failed(result, self.STALE.format(path=path, name="2"))
        self.assertRegex(result.err, "AccessDenied")
        self.assertEqual(len(self.store.objects["x/2"].data), 6 * cli_test.MIB)

    def test_change_before_anything_is_stored(self):
        """Tests that nobody has to care about an object that doesn't exist."""
        self.write("1", b"data")
        path = self.write("2", b"old")

        def hook(request):
            if request.key == "x/1":
                path.write_bytes(b"longer")
            return None

        self.store.hook = hook
        result = self.sync("--concurrency", 1)
        self.assert_failed(result, f"{path} changed before it was uploaded\n")
        self.assertNotIn("--skip-unchanged", result.err)


class Listings(SyncTest):
    """Both listings have to be complete and valid.

    One is before the upload, and the other one after it.
    """

    PAGE = ("<ListBucketResult>{more}<Contents><Key>x/file</Key>"
            "<LastModified>{date}</LastModified><Size>{size}</Size></Contents>"
            "</ListBucketResult>")
    LAST = "<IsTruncated>false</IsTruncated>"

    def answer(self, more=LAST, date=LATER, size="4", page=PAGE):
        """Answers every listing with the same page.

        Args:
            more: The elements that say whether there is another page.
            date: When the only object was changed.
            size: How large it is.
            page: The document, with a place for each of these.
        """
        body = page.format(more=more, date=date, size=size).encode()
        self.store.hook = fake_s3.answer_only(lambda r: "list-type" in r.query,
                                              fake_s3.Reply(body=body))

    def assert_refused(self, reason):
        """Checks what happens if the first or the second listing is bad."""
        self.store.requests.clear()
        self.file("file")
        self.assert_failed(self.sync("--skip-unchanged"), reason)
        self.assert_no_upload()
        self.store.requests.clear()
        self.assert_failed(self.sync(),
                           "everything was uploaded.*not verified.*" + reason)
        self.assertEqual(self.uploaded(), ["file"])

    def test_control(self):
        self.answer()
        self.file("file")
        self.assert_succeeded(self.sync("--skip-unchanged"))
        self.assert_no_upload()
        self.assert_succeeded(self.sync())

    def test_listing_of_another_bucket(self):
        """Lists objects that have the names of ours, but aren't ours."""
        for name in ("different", "BUCKET", ""):
            with self.subTest(name=name):
                self.answer(more=f"<Name>{name}</Name>{self.LAST}")
                self.assert_refused("cannot list s3://bucket/x/: "
                                    f"the server listed the bucket '{name}")
        self.answer(more=f"<Name>bucket</Name>{self.LAST}")
        self.assert_succeeded(self.sync("--skip-unchanged"))

    def test_access_points_have_another_name_than_their_bucket(self):
        self.store.aliases = {"mine-0123456789abcdef-s3alias"}
        self.file("file")
        target = "s3://mine-0123456789abcdef-s3alias/x/"
        self.assert_succeeded(self.tcp("sync", self.root, target))
        self.store_later("file")
        self.store.requests.clear()
        self.assert_succeeded(
            self.tcp("sync", self.root, target, "--skip-unchanged"))
        self.assert_no_upload()

    def test_empty_object(self):
        self.answer(size="0")
        self.file("file", b"")
        self.assert_succeeded(self.sync("--skip-unchanged"))
        self.assert_no_upload()
        self.assert_succeeded(self.sync())

    def test_bad_sizes(self):
        for size in ("", "-4", "4oops", " 4x", "0x4",
                     "99999999999999999999999"):
            with self.subTest(size):
                self.answer(size=size)
                self.assert_refused("the size of x/file")

    def test_bad_times(self):
        """Tests also dates that no calendar has.

        They must not become other dates.
        """
        for date in ("", "yesterday", "2099-01-01", "2099-01-01T00:00:00",
                     "2099-01-01T00:00:00.000", "2099-13-01T00:00:00Z",
                     "2099-00-01T00:00:00Z", "2099-01-00T00:00:00Z",
                     "2099-01-32T00:00:00Z", "2099-02-31T12:30:00Z",
                     "2099-02-29T00:00:00Z", "2100-02-29T00:00:00Z",
                     "2099-04-31T00:00:00Z", "2099-01-01T24:00:00Z",
                     "2099-01-01T00:60:00Z", "2099-01-01T00:00:60Z",
                     "2099-01-01T00:00:00.Z", "2099-01-01T00:00:00.5",
                     "2099-01-01T00:00:00.5xZ", "2099-01-01T00:00:00,5Z",
                     "2099-01-01T00:00:00ZZ", "2099-01-01T00:00:00+00:00",
                     "2099-01-01T00:00:00z", "2099-1-1T0:0:0Z",
                     "99-01-01T00:00:00Z", "12099-01-01T00:00:00Z",
                     "2099-01-01 00:00:00Z", "2099-+1-01T00:00:00Z",
                     "2099- 1-01T00:00:00Z", "-099-01-01T00:00:00Z"):
            with self.subTest(date):
                self.answer(date=date)
                self.assert_refused(
                    f"the date of x/file is '{re.escape(date)}'")

    def test_good_times(self):
        """Tests a file that is a second older, and one that is as old."""
        path = self.file("file")
        for date in ("2096-02-29T23:59:59Z", "2000-02-29T00:00:00.000Z",
                     "2099-12-31T00:00:00.5Z", "2026-12-25T18:39:05.119883Z",
                     "2038-01-19T03:14:08.000000000Z"):
            seconds = calendar.timegm(
                time.strptime(date[:19], "%Y-%m-%dT%H:%M:%S"))
            with self.subTest(date):
                self.store.requests.clear()
                self.answer(date=date)
                os.utime(path, (seconds - 1, seconds - 1))
                self.assert_succeeded(self.sync("--skip-unchanged"))
                self.assert_no_upload()
                os.utime(path, (seconds, seconds))
                self.assert_succeeded(self.sync("--skip-unchanged"))
                self.assertEqual(self.uploaded(), ["file"])

    def test_unclear_end_of_the_list(self):
        truncated = "<IsTruncated>true</IsTruncated>"
        token = "<NextContinuationToken>again</NextContinuationToken>"
        cases = (
            ("", "whether there are more"),
            ("<IsTruncated>maybe</IsTruncated>", "whether there are more"),
            (truncated, "how to get them"),
            (truncated + token, "the same page again"),
        )
        for more, reason in cases:
            with self.subTest(more):
                self.answer(more=more)
                self.assert_refused(reason)

    def test_entry_without_a_key(self):
        self.answer(page=self.PAGE.replace("<Key>x/file</Key>", ""))
        self.assert_refused("without a name")

    def test_two_values_for_one_field(self):
        """Tests both orders, because the first one could win, or the last."""
        entry = (("Key", "x/file", "x/other"), ("Size", "4", "3"),
                 ("LastModified", "{date}", "2001-01-01T00:00:00Z"))
        for name, right, wrong in entry:
            one = f"<{name}>{right}</{name}>".replace("4", "{size}")
            other = f"<{name}>{wrong}</{name}>"
            self.assertIn(one, self.PAGE)
            for both in (one + other, other + one, one + one):
                with self.subTest(both):
                    self.answer(page=self.PAGE.replace(one, both))
                    self.assert_refused(f"more than one <{name}>")
        for more in ("<IsTruncated>true</IsTruncated>",
                     "<EncodingType>url</EncodingType><EncodingType/>",
                     "<NextContinuationToken>a</NextContinuationToken>" * 2):
            with self.subTest(more):
                self.answer(more=more + self.LAST)
                name = re.match("<([A-Za-z]+)>", more)[1]
                self.assert_refused(f"more than one <{name}>")

    def test_spaces_belong_to_the_token(self):
        """Tests a store whose tokens are its keys. Nobody else reads them."""
        for name in (" a", "b ", " "):
            self.file(name)
        self.store.page_size = 1
        self.assert_succeeded(self.sync())
        tokens = {
            r.query["continuation-token"]
            for r in self.store.sent("GET", "continuation-token")
        }
        self.assertEqual(tokens, {"x/ ", "x/ a"})

    def test_wrong_size_after_the_upload(self):
        self.answer(size="3")
        self.file("file")
        self.assert_failed(self.sync(),
                           "x/file is stored with 3 bytes instead of 4")

    def test_missing_after_the_upload(self):
        self.answer(page="<ListBucketResult>{more}</ListBucketResult>")
        self.file("file")
        self.assert_failed(self.sync(), "x/file is missing in the bucket")


if __name__ == "__main__":
    unittest.main()

# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
"""bench leaves nothing behind, also not as old versions. W13

cp and sync don't care about versioning: what they write is meant to stay.
"""

import unittest

from cli_test import CliTest, KIB
from fake_s3 import NO_ANSWER, Reply, error


class VersioningTest(CliTest):

    def setUp(self):
        super().setUp()
        self.unanswered = set()

    def bench(self, *args):
        return self.tcp("bench", "s3://bucket/x/", "--part-size", 64 * KIB, "--duration", 1, *args)

    def history(self):
        """Something of the user, which has to survive everything."""
        self.store.versions = {("x/mine", "v1"): b"old", ("x/mine", "v2"): None, ("x/verbs3-bench-/0", "v3"): b"!"}
        self.store.put("x/mine", b"current")
        return dict(self.store.versions)

    def deny_status(self, also=lambda request: None):
        def hook(request):
            if "versioning" in request.query:
                return error(403, "AccessDenied", "not you")
            return also(request)
        self.store.hook = hook


class KnownStatus(VersioningTest):

    def test_versioned_bucket_is_refused_before_the_first_write(self):
        history = self.history()
        for status in ("Enabled", "Suspended"):
            with self.subTest(status):
                self.store.versioning = status
                self.assert_failed(self.bench(), f"versioning is '{status}' for s3://bucket")
        self.assertEqual({r.method for r in self.store.requests}, {"GET"})
        self.assertEqual(self.store.versions, history)

    def test_unversioned_bucket(self):
        history = self.history()
        result = self.bench()
        self.assert_succeeded(result)
        self.assertNotIn("Note:", result.out)
        self.assertEqual(list(self.store.objects), ["x/mine"])
        self.assertEqual(self.store.versions, history)
        self.assertIn("versioning", self.store.requests[0].query)

    def test_copies_do_not_ask(self):
        self.store.versioning = "Enabled"
        file = self.directory / "file"
        file.write_bytes(b"data")
        self.assert_succeeded(self.tcp("cp", file, "s3://bucket/a"))
        self.assertEqual([r for r in self.store.requests if "versioning" in r.query], [])
        self.assertEqual(len(self.store.versions), 1)


class UnknownStatus(VersioningTest):

    def test_unversioned_bucket(self):
        self.deny_status()
        result = self.bench()
        self.assert_succeeded(result)
        self.assertRegex(result.out, "Note: can't find out whether s3://bucket keeps old versions.*AccessDenied")
        self.assertEqual(self.store.objects, {})

    def answer_status(self, body):
        self.store.hook = lambda r: Reply(body=body) if "versioning" in r.query else None
        result = self.bench()
        self.assert_succeeded(result)
        self.assertIn("Note: can't find out", result.out)

    def test_answer_of_something_else(self):
        self.answer_status(b"<html>hello</html>")

    def test_unknown_word(self):
        self.answer_status(b"<VersioningConfiguration><Status>Maybe</Status></VersioningConfiguration>")

    def test_versioned_bucket_is_noticed_and_exactly_the_own_versions_go(self):
        history = self.history()
        self.store.versioning = "Enabled"
        self.deny_status()
        result = self.bench("--concurrency", 1)
        self.assert_failed(result, "keeps old versions of its objects")
        self.assertGreater(len(self.store.sent("PUT")), 0)
        self.assertEqual(self.store.versions, history)
        self.assertTrue(all("versionId" in r.query for r in self.store.sent("DELETE")))

    def test_upload_without_an_answer_is_reported(self):
        history = self.history()
        self.store.versioning = "Enabled"

        def lose_the_first(request):
            if request.method == "PUT" and request.key.endswith("/000000"):
                self.store.perform(request)
                return NO_ANSWER
            return None
        self.deny_status(also=lose_the_first)
        result = self.bench()
        self.assert_failed(result, "keeps old versions of its objects")
        self.assertRegex(result.err, "there may be old versions of up to 1 objects whose names start with "
                         "s3://bucket/x/verbs3-bench-[0-9a-f]+/")
        left = {k: v for k, v in self.store.versions.items() if k not in history}
        self.assertTrue(left)
        self.assertTrue(all(key.endswith("/000000") for key, _ in left), left)

    def test_version_that_cannot_be_deleted(self):
        self.store.versioning = "Enabled"
        self.deny_status(also=lambda r: error(403, "AccessDenied", "not this") if r.method == "DELETE" else None)
        result = self.bench("--concurrency", 1)
        self.assert_failed(result, "keeps old versions of its objects")
        self.assertRegex(result.err, "could not delete 1 of 1 objects whose names start with .*not this")


if __name__ == "__main__":
    unittest.main()

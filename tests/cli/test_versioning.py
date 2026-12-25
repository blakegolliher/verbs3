# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
"""bench leaves nothing behind, also not as old versions. W13

cp and sync don't care about versioning: what they write is meant to stay.
"""

import re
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
        self.assertRegex(result.out, "Note: can't find out whether s3://bucket keeps old versions.*AccessDenied.*"
                         "names start with s3://bucket/x/verbs3-bench-[0-9a-f]{16}/ can be left")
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

    def lose_answers(self, *losses, also=lambda request: None):
        """The n-th losses[i] is how many uploads of object i are stored without an answer."""
        left = {f"/{i:06}": count for i, count in enumerate(losses)}

        def hook(request):
            name = request.key[-7:]
            if request.method == "PUT" and left.get(name, 0) > 0:
                left[name] -= 1
                self.store.perform(request)
                return NO_ANSWER
            return also(request)
        self.deny_status(also=hook)
        # Old versions of libcurl send a request again by themselves on an old connection.
        self.store.keep_alive = False

    def assert_reported(self, result, history, most):
        """All that is left has names that the error message covers, and it doesn't say that there are fewer."""
        self.assert_failed(result, "keeps old versions of its objects")
        self.assertNotIn("Throughput", result.out)
        self.assertEqual({k: v for k, v in self.store.versions.items() if k in history}, history)
        left = [key for key in self.store.versions if key not in history]
        found = re.search(r"up to (\d+) more versions may be left of objects whose names start with "
                          r"s3://bucket/(x/verbs3-bench-[0-9a-f]{16}/): ", result.err)
        if not left and not found:
            return left
        self.assertTrue(found, self.describe(result))
        self.assertLessEqual(len(left), int(found[1]))
        self.assertLessEqual(int(found[1]), most)
        for key, _ in left:
            self.assertTrue(key.startswith(found[2]), key)
        return left

    def test_later_success_hides_no_version(self):
        """R5: the store keeps what an upload without an answer wrote, although the next attempt succeeds."""
        for losses in (1, 3):
            with self.subTest(losses=losses):
                history = self.history()
                self.store.versioning = "Enabled"
                self.lose_answers(losses)
                left = self.assert_reported(self.bench("--concurrency", 1), history, losses)
                self.assertEqual(len(left), losses)

    def test_several_slots(self):
        history = self.history()
        self.store.versioning = "Enabled"
        self.lose_answers(1, 0, 2, 1)
        left = self.assert_reported(self.bench("--threads", 2, "--concurrency", 4), history, 4 + 8)
        self.assertTrue(left)

    def test_attempt_whose_version_is_known(self):
        """An answer is an answer, also if the rest of the transfer failed. Nothing is left then."""
        history = self.history()
        self.store.versioning = "Enabled"

        def cut_off(request):
            if request.method != "PUT":
                return None
            reply = self.store.perform(request)
            reply.length = 100  # and there is no body
            return reply
        self.deny_status(also=cut_off)
        result = self.bench("--concurrency", 1)
        self.assertNotEqual(result.code, 0)
        self.assertEqual(len(self.store.sent("PUT")), 4)
        self.assertEqual(sorted(self.store.versions), sorted(history))
        self.assertNotIn("left", result.err)

    def test_known_version_that_cannot_be_deleted(self):
        history = self.history()
        self.store.versioning = "Enabled"
        self.lose_answers(1, also=lambda r: error(403, "AccessDenied", "not this") if r.method == "DELETE" else None)
        result = self.bench("--concurrency", 1)
        names = "objects whose names start with s3://bucket/x/verbs3-bench-[0-9a-f]{16}/: "
        self.assert_failed(result, f"could not delete 1 of 1 {names}.*not this; and up to 1 more versions may be "
                           f"left of {names}")
        self.assertEqual({k: v for k, v in self.store.versions.items() if k in history}, history)
        self.assertEqual(len(self.store.versions), len(history) + 2)

    def test_success_without_a_version(self):
        """Then only the deletion shows that the bucket keeps versions. The user learns where."""
        self.store.versioning = "Enabled"

        def forget_the_version(request):
            if request.method != "PUT":
                return None
            reply = self.store.perform(request)
            del reply.headers["x-amz-version-id"]
            return reply
        self.lose_answers(1, also=forget_the_version)
        result = self.bench("--concurrency", 1)
        self.assert_failed(result, "could not delete .* objects whose names start with "
                           "s3://bucket/x/verbs3-bench-[0-9a-f]{16}/: the bucket keeps old versions")

    def test_lost_answers_in_an_unversioned_bucket(self):
        """Success without a version ID means that the bucket keeps none, so there is nothing to report."""
        history = self.history()
        self.lose_answers(1, 1)
        result = self.bench("--concurrency", 1)
        self.assert_succeeded(result)
        self.assertEqual(result.err, "")
        self.assertEqual(self.store.versions, history)
        self.assertEqual(list(self.store.objects), ["x/mine"])

    def test_version_that_cannot_be_deleted(self):
        self.store.versioning = "Enabled"
        self.deny_status(also=lambda r: error(403, "AccessDenied", "not this") if r.method == "DELETE" else None)
        result = self.bench("--concurrency", 1)
        self.assert_failed(result, "keeps old versions of its objects")
        self.assertRegex(result.err, "could not delete 1 of 1 objects whose names start with .*not this")


if __name__ == "__main__":
    unittest.main()

# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
"""verbs3 bench leaves nothing behind, also not as old versions.

cp and sync don't care about versioning: what they write is meant to stay.
"""

import dataclasses
import re
import unittest

import cli_test
import fake_s3


def refuse_deletion(request):
    """Refuses every DELETE. This is a hook."""
    if request.method == "DELETE":
        return fake_s3.error(403, "AccessDenied", "not this")
    return None


class VersioningTest(cli_test.CliTest):
    """Runs benchmarks in a bucket that belongs to somebody else, too."""

    def bench(self, *args):
        return self.tcp("bench", "s3://bucket/x/", "--part-size",
                        64 * cli_test.KIB, "--duration", 1, *args)

    def history(self):
        """Stores something of the user, and returns its versions.

        They have to survive everything.
        """
        self.store.versions = {
            ("x/mine", "v1"): b"old",
            ("x/mine", "v2"): None,
            ("x/verbs3-bench-/0", "v3"): b"!",
        }
        self.store.put("x/mine", b"current")
        return dict(self.store.versions)

    def deny_status(self, also=None):
        """Refuses to say whether the bucket keeps versions.

        The hook `also` sees all other requests.
        """

        def hook(request):
            if "versioning" in request.query:
                return fake_s3.error(403, "AccessDenied", "not you")
            return also(request) if also else None

        self.store.hook = hook


class KnownStatus(VersioningTest):
    """The user may ask whether the bucket keeps old versions."""

    def test_versioned_bucket_is_refused_before_the_first_write(self):
        history = self.history()
        for status in ("Enabled", "Suspended"):
            with self.subTest(status):
                self.store.versioning = status
                self.assert_failed(self.bench(),
                                   f"versioning is '{status}' for s3://bucket")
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
        questions = [r for r in self.store.requests if "versioning" in r.query]
        self.assertEqual(questions, [])
        self.assertEqual(len(self.store.versions), 1)


class UnknownStatus(VersioningTest):
    """The user may not ask, or the answer is useless."""

    def test_unversioned_bucket(self):
        self.deny_status()
        result = self.bench()
        self.assert_succeeded(result)
        self.assertRegex(
            result.out,
            "Note: can't find out whether s3://bucket keeps old versions.*"
            "AccessDenied.*names start with "
            "s3://bucket/x/verbs3-bench-[0-9a-f]{16}/ can be left")
        self.assertEqual(self.store.objects, {})

    def assert_useless(self, answer):
        """Checks that this answer about the versioning is no answer."""
        self.store.hook = fake_s3.answer_only(lambda r: "versioning" in r.query,
                                              fake_s3.Reply(body=answer))
        result = self.bench()
        self.assert_succeeded(result)
        self.assertIn("Note: can't find out", result.out)

    def test_answer_of_something_else(self):
        self.assert_useless(b"<html>hello</html>")

    def test_unknown_word(self):
        self.assert_useless(b"<VersioningConfiguration><Status>Maybe</Status>"
                            b"</VersioningConfiguration>")

    def test_versioned_bucket_is_noticed_and_exactly_the_own_versions_go(self):
        history = self.history()
        self.store.versioning = "Enabled"
        self.deny_status()
        result = self.bench("--concurrency", 1)
        self.assert_failed(result, "keeps old versions of its objects")
        self.assertGreater(len(self.store.sent("PUT")), 0)
        self.assertEqual(self.store.versions, history)
        self.assertEqual(self.store.sent("DELETE"),
                         self.store.sent("DELETE", "versionId"))

    def lose_answers(self, *losses, also=None):
        """Stores some objects without an answer.

        losses[i] is how many uploads of object i that are. The hook `also` sees
        all other requests.
        """
        left = {f"/{i:06}": count for i, count in enumerate(losses)}

        def hook(request):
            name = request.key[-7:]
            if request.method == "PUT" and left.get(name, 0) > 0:
                left[name] -= 1
                self.store.perform(request)
                return fake_s3.NO_ANSWER
            return also(request) if also else None

        self.deny_status(also=hook)
        # On an old connection, old versions of libcurl send a request again by
        # themselves.
        self.store.keep_alive = False

    def assert_survived(self, history):
        """Checks that the versions from before the benchmark are there."""
        versions = self.store.versions.items()
        self.assertEqual({k: v for k, v in versions if k in history}, history)

    def assert_reported(self, result, history, most):
        """Checks what the error message says about what is left.

        It has to cover the names of all versions, and must not say that there
        are fewer than there are.

        Args:
            result: How the benchmark ended.
            history: The versions from before the benchmark.
            most: How many versions the message may say at most.

        Returns:
            The key and the ID of every version that is left.
        """
        self.assert_failed(result, "keeps old versions of its objects")
        self.assertNotIn("Throughput", result.out)
        self.assert_survived(history)
        left = [key for key in self.store.versions if key not in history]
        found = re.search(
            r"up to (\d+) more versions may be left of objects whose names "
            r"start with s3://bucket/(x/verbs3-bench-[0-9a-f]{16}/): ",
            result.err)
        if not left and not found:
            return left
        self.assertTrue(found, self.describe(result))
        self.assertLessEqual(len(left), int(found[1]))
        self.assertLessEqual(int(found[1]), most)
        for key, _ in left:
            self.assertTrue(key.startswith(found[2]), key)
        return left

    def test_later_success_hides_no_version(self):
        """Loses the first answers, but not the last one.

        The store keeps what each of these attempts wrote.
        """
        for losses in (1, 3):
            with self.subTest(losses=losses):
                history = self.history()
                self.store.versioning = "Enabled"
                self.lose_answers(losses)
                left = self.assert_reported(self.bench("--concurrency", 1),
                                            history, losses)
                self.assertEqual(len(left), losses)

    def test_several_slots(self):
        history = self.history()
        self.store.versioning = "Enabled"
        self.lose_answers(1, 0, 2, 1)
        left = self.assert_reported(
            self.bench("--threads", 2, "--concurrency", 4), history, 4 + 8)
        self.assertTrue(left)

    def test_attempt_whose_version_is_known(self):
        """Tests answers that have a version ID, although the transfer failed.

        Nothing is left then.
        """
        history = self.history()
        self.store.versioning = "Enabled"

        def cut_off(request):
            if request.method != "PUT":
                return None
            # This is the length of a body that never comes.
            return dataclasses.replace(self.store.perform(request), length=100)

        self.deny_status(also=cut_off)
        result = self.bench("--concurrency", 1)
        self.assert_failed(result, "PUT s3://bucket/x/verbs3-bench-")
        self.assertEqual(len(self.store.sent("PUT")), 4)
        self.assertEqual(sorted(self.store.versions), sorted(history))
        self.assertNotIn("left", result.err)

    def test_known_version_that_cannot_be_deleted(self):
        history = self.history()
        self.store.versioning = "Enabled"
        self.lose_answers(1, also=refuse_deletion)
        result = self.bench("--concurrency", 1)
        names = ("objects whose names start with "
                 "s3://bucket/x/verbs3-bench-[0-9a-f]{16}/: ")
        self.assert_failed(
            result, f"could not delete 1 of 1 {names}.*not this; "
            f"and up to 1 more versions may be left of {names}")
        self.assert_survived(history)
        self.assertEqual(len(self.store.versions), len(history) + 2)

    def test_success_without_a_version(self):
        """Tests a store whose answers to uploads have no version ID.

        Then only the deletion shows that the bucket keeps versions, and the
        user learns where.
        """
        self.store.versioning = "Enabled"

        def forget_the_version(request):
            if request.method != "PUT":
                return None
            reply = self.store.perform(request)
            del reply.headers["x-amz-version-id"]
            return reply

        self.lose_answers(1, also=forget_the_version)
        result = self.bench("--concurrency", 1)
        self.assert_failed(
            result, "could not delete .* objects whose names start with "
            "s3://bucket/x/verbs3-bench-[0-9a-f]{16}/: "
            "the bucket keeps old versions")

    def test_lost_answers_in_an_unversioned_bucket(self):
        """Tests answers without a version ID, although some answers got lost.

        They mean that the bucket keeps no versions. Nothing is left, unless the
        server stores one of the lost uploads later.
        """
        history = self.history()
        self.lose_answers(1, 1)
        result = self.bench("--concurrency", 1)
        self.assert_succeeded(result)
        self.assertRegex(result.err, "^verbs3: 2 uploads got no clear answer")
        self.assertNotIn("version", result.err)
        self.assertEqual(self.store.versions, history)
        self.assertEqual(list(self.store.objects), ["x/mine"])

    def test_version_that_cannot_be_deleted(self):
        self.store.versioning = "Enabled"
        self.deny_status(also=refuse_deletion)
        result = self.bench("--concurrency", 1)
        self.assert_failed(result, "keeps old versions of its objects")
        self.assertRegex(
            result.err,
            "could not delete 1 of 1 objects whose names start with .*not this")


if __name__ == "__main__":
    unittest.main()

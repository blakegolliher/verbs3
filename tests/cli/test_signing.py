# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
"""The signatures of verbs3, with botocore as the reference.

The fake store calculates the signature of every request again.
"""

import os

from botocore.auth import S3SigV4Auth
from botocore.awsrequest import AWSRequest
from botocore.credentials import Credentials

from cli_test import CliTest, MIB
from fake_s3 import error

KEY, SECRET, REGION = "AKEXAMPLE", "secret/with+chars", "eu-test-1"
TOKEN = "session/token+with==chars"


class Signatures(CliTest):
    token = None

    def setUp(self):
        super().setUp()
        self.problems = []
        self.store.hook = self.verify

    def environment(self):
        env = {**super().environment(), "AWS_ACCESS_KEY_ID": KEY, "AWS_SECRET_ACCESS_KEY": SECRET,
               "AWS_REGION": REGION}
        return {**env, "AWS_SESSION_TOKEN": self.token} if self.token else env

    def verify(self, request):
        fields = dict(field.strip().split("=", 1)
                      for field in request.headers["authorization"].split(" ", 1)[1].split(","))
        signed = fields["SignedHeaders"].split(";")
        reference = AWSRequest(request.method, f"http://{request.headers['host']}{request.target}",
                               headers={name: request.headers[name] for name in signed})
        reference.context["timestamp"] = request.headers["x-amz-date"]
        auth = S3SigV4Auth(Credentials(KEY, SECRET, self.token), "s3", REGION)
        expected = auth.signature(auth.string_to_sign(reference, auth.canonical_request(reference)), reference)
        if expected != fields["Signature"]:
            self.problems.append(f"wrong signature: {request}")
        if request.headers.get("x-amz-security-token") != self.token:
            self.problems.append(f"wrong session token: {request}")
        self.problems += [f"unsigned header {name}: {request}" for name in request.headers
                          if name.startswith("x-amz-") and name not in signed]
        return error(403, "SignatureDoesNotMatch") if self.problems else None

    def round_trip(self, key, size, *flags):
        """Returns the methods of all requests for the object."""
        self.store.requests.clear()
        source, target = self.directory / "source", self.directory / "target"
        source.write_bytes(os.urandom(size))
        target.unlink(missing_ok=True)
        for arguments in ((source, f"s3://bucket/{key}"), (f"s3://bucket/{key}", target)):
            self.assert_succeeded(self.tcp("cp", *arguments, *flags))
        self.assertEqual(self.problems, [])
        self.assertEqual(target.read_bytes(), source.read_bytes())
        self.assertEqual(self.store.objects[key].data, source.read_bytes())
        return sorted(r.method for r in self.store.requests if r.key == key)

    def test_all_requests_of_a_copy(self):
        for token in (None, TOKEN):
            for key in ("plain", "a b+c&d=e%20f?g#h/ü-日本/~x"):
                with self.subTest(token=token, key=key):
                    self.token = token
                    self.assertEqual(self.round_trip(key, 100001), ["GET", "HEAD", "HEAD", "PUT"])
                    # With a query, Range and If-Match
                    self.assertEqual(self.round_trip(key, 5 * MIB + 1, "--part-size", "5M"),
                                     ["GET", "GET", "HEAD", "HEAD", "POST", "POST", "PUT", "PUT"])

    def test_wrong_secret_is_noticed(self):
        self.environment = lambda: {**CliTest.environment(self), "AWS_SECRET_ACCESS_KEY": "other"}
        source = self.directory / "source"
        source.write_bytes(b"data")
        self.assert_failed(self.tcp("cp", source, "s3://bucket/key"), "403")
        self.assertIn("wrong signature", self.problems[0])

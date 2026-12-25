# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
"""The signatures of verbs3, with botocore as the reference.

The fake store calculates the signature of every request again.
"""

import os
import unittest

import botocore.auth
import botocore.awsrequest
import botocore.credentials

import cli_test
import fake_s3

KEY = "AKEXAMPLE"
SECRET = "secret/with+chars"
REGION = "eu-test-1"
TOKEN = "session/token+with==chars"


class Signatures(cli_test.CliTest):
    """Copies objects to and from a store that checks every signature.

    Attributes:
        secret: The secret key that the program gets. SECRET is the right one.
        token: The session token, or None for permanent keys.
        problems: What was wrong with the requests so far.
    """

    def setUp(self):
        super().setUp()
        self.secret = SECRET
        self.token = None
        self.problems = []
        self.store.hook = self.verify

    def environment(self):
        variables = {
            **super().environment(),
            "AWS_ACCESS_KEY_ID": KEY,
            "AWS_SECRET_ACCESS_KEY": self.secret,
            "AWS_REGION": REGION,
        }
        if self.token:
            variables["AWS_SESSION_TOKEN"] = self.token
        return variables

    def verify(self, request):
        """Records what is wrong with a request, and refuses it then."""
        algorithm, _, value = request.headers["authorization"].partition(" ")
        fields = dict(field.strip().split("=", 1) for field in value.split(","))
        signed = fields["SignedHeaders"].split(";")
        host = request.headers["host"]
        reference = botocore.awsrequest.AWSRequest(
            request.method,
            f"http://{host}{request.target}",
            headers={name: request.headers[name] for name in signed})
        reference.context["timestamp"] = request.headers["x-amz-date"]
        auth = botocore.auth.S3SigV4Auth(
            botocore.credentials.Credentials(KEY, SECRET, self.token), "s3",
            REGION)
        expected = auth.signature(
            auth.string_to_sign(reference, auth.canonical_request(reference)),
            reference)
        if expected != fields["Signature"]:
            self.problems.append(f"wrong signature: {request}")
        if (algorithm, fields["Credential"]) != ("AWS4-HMAC-SHA256",
                                                 auth.scope(reference)):
            self.problems.append(f"wrong credential: {request}")
        if "x-amz-content-sha256" not in signed:
            self.problems.append(f"no hash of the body: {request}")
        if request.headers.get("x-amz-security-token") != self.token:
            self.problems.append(f"wrong session token: {request}")
        self.problems += [
            f"unsigned header {name}: {request}" for name in request.headers
            if name.startswith("x-amz-") and name not in signed
        ]
        if not self.problems:
            return None
        return fake_s3.error(403, "SignatureDoesNotMatch")

    def round_trip(self, key, size, *flags):
        """Uploads and downloads an object.

        Returns the methods of all requests for it.
        """
        self.store.requests.clear()
        source = self.directory / "source"
        target = self.directory / "target"
        source.write_bytes(os.urandom(size))
        target.unlink(missing_ok=True)
        url = f"s3://bucket/{key}"
        self.assert_succeeded(self.tcp("cp", source, url, *flags))
        self.assert_succeeded(self.tcp("cp", url, target, *flags))
        self.assertEqual(self.problems, [])
        self.assertEqual(target.read_bytes(), source.read_bytes())
        self.assertEqual(self.store.objects[key].data, source.read_bytes())
        return sorted(r.method for r in self.store.requests if r.key == key)

    def test_all_requests_of_a_copy(self):
        for token in (None, TOKEN):
            for key in ("plain", "a b+c&d=e%20f?g#h/ü-日本/~x"):
                with self.subTest(token=token, key=key):
                    self.token = token
                    methods = self.round_trip(key, 100001)
                    self.assertEqual(methods, ["GET", "HEAD", "HEAD", "PUT"])
                    # These requests have a query, Range and If-Match.
                    methods = self.round_trip(key, 5 * cli_test.MIB + 1,
                                              "--part-size", "5M")
                    self.assertEqual(" ".join(methods),
                                     "GET GET HEAD HEAD POST POST PUT PUT")

    def test_wrong_secret_is_noticed(self):
        self.secret = "other"
        source = self.directory / "source"
        source.write_bytes(b"data")
        self.assert_failed(self.tcp("cp", source, "s3://bucket/key"), "403")
        self.assertIn("wrong signature", self.problems[0])


if __name__ == "__main__":
    unittest.main()

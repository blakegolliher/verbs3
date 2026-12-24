#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
"""Check the signatures of verbs3, including temporary credentials, with botocore as the reference.

usage: signing.py <verbs3 binary>

Runs a tiny S3 server on localhost that recomputes the signature of every request. Uses TCP only.
"""
import os
import subprocess
import sys
import tempfile
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

from botocore.auth import S3SigV4Auth
from botocore.awsrequest import AWSRequest
from botocore.credentials import Credentials

KEY, SECRET, TOKEN, REGION = "AKEXAMPLE", "secret/with+chars", "session/token+with==chars", "eu-test-1"
store, problems, seen = {}, [], []


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *args):
        pass

    def verify(self):
        fields = dict(f.strip().split("=", 1) for f in self.headers["Authorization"].split(" ", 1)[1].split(","))
        signed = fields["SignedHeaders"].split(";")
        request = AWSRequest(self.command, f"http://{self.headers['Host']}{self.path}",
                             headers={h: self.headers[h] for h in signed})
        request.context["timestamp"] = self.headers["x-amz-date"]
        auth = S3SigV4Auth(Credentials(KEY, SECRET, os.environ.get("AWS_SESSION_TOKEN")), "s3", REGION)
        want = auth.signature(auth.string_to_sign(request, auth.canonical_request(request)), request)
        seen.append(self.command)
        if want != fields["Signature"]:
            problems.append(f"wrong signature: {self.command} {self.path}")
        if self.headers["x-amz-security-token"] != os.environ.get("AWS_SESSION_TOKEN"):
            problems.append(f"wrong session token: {self.command} {self.path}")
        for h in self.headers:
            if h.lower().startswith("x-amz-") and h.lower() not in signed:
                problems.append(f"unsigned header {h}: {self.command} {self.path}")

    def answer(self, status, body=b"", length=None):
        self.send_response(status)
        self.send_header("Content-Length", str(len(body) if length is None else length))
        self.send_header("ETag", '"x"')
        self.end_headers()
        self.wfile.write(body)

    def do_PUT(self):
        self.verify()
        store[self.path] = self.rfile.read(int(self.headers["Content-Length"]))
        self.answer(200)

    def do_HEAD(self):
        self.verify()
        bucket_itself = self.path.strip("/") == "bucket"
        found = store.get(self.path)
        self.answer(200 if bucket_itself or found is not None else 404, length=len(found or b""))

    def do_GET(self):
        self.verify()
        self.answer(200, store[self.path])


server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
threading.Thread(target=server.serve_forever, daemon=True).start()
os.environ.update(AWS_ACCESS_KEY_ID=KEY, AWS_SECRET_ACCESS_KEY=SECRET, AWS_REGION=REGION,
                  AWS_ENDPOINT_URL=f"http://127.0.0.1:{server.server_port}")
os.environ.pop("AWS_PROFILE", None)
failed = False
with tempfile.TemporaryDirectory() as d:
    data = os.urandom(100001)
    with open(f"{d}/f", "wb") as f:
        f.write(data)
    for token in (None, TOKEN):
        os.environ.pop("AWS_SESSION_TOKEN", None)
        if token:
            os.environ["AWS_SESSION_TOKEN"] = token
        for key in ("plain", "a b+c&d=e%20f?g#h/ü-日本/~x"):
            for args in ([f"{d}/f", f"s3://bucket/{key}"], [f"s3://bucket/{key}", f"{d}/back"]):
                p = subprocess.run([sys.argv[1], "cp", *args, "--transport", "tcp", "--threads", "1"],
                                   capture_output=True, text=True, timeout=30)
                if p.returncode:
                    problems.append(p.stderr.strip())
            same = os.path.exists(f"{d}/back") and open(f"{d}/back", "rb").read() == data
            print(f"  {'ok  ' if same and not problems else 'FAIL'}  {'with' if token else 'without'} session token, "
                  f"key '{key}'")
            failed |= bool(problems) or not same
            for problem in problems:
                print("         ", problem)
            problems.clear()
            store.clear()
print(f"{len(seen)} requests checked. {'FAILED' if failed else 'ALL PASSED'}")
sys.exit(failed)

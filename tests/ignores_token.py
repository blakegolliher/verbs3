#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
"""S3 stub that knows nothing about RDMA: it ignores the token and stores the (empty) body.

A client that trusts "200 with an ETag" would report a successful upload here.
"""
import hashlib
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

OBJECTS = {}


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def reply(self, status, body=b"", length=None):
        self.send_response(status)
        self.send_header("ETag", '"%s"' % hashlib.md5(body).hexdigest())
        self.send_header("Content-Length", str(len(body) if length is None else length))
        self.end_headers()
        self.wfile.write(body)

    def do_PUT(self):
        OBJECTS[self.path] = self.rfile.read(int(self.headers.get("Content-Length", 0)))
        self.reply(200)

    def do_HEAD(self):
        self.reply(200 if self.path in OBJECTS else 404, length=len(OBJECTS.get(self.path, b"")))

    def do_GET(self):
        self.reply(200 if self.path in OBJECTS else 404, OBJECTS.get(self.path, b""))

    def do_DELETE(self):
        OBJECTS.pop(self.path, None)
        self.reply(204)

    def log_message(self, *args):
        pass


ThreadingHTTPServer((sys.argv[1], int(sys.argv[2])), Handler).serve_forever()

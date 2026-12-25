# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
"""A small S3 server on a loopback port, for tests of the command line.

It serves one bucket called "bucket" and records every request. By default it
behaves well. A test makes it misbehave with a hook, which sees each request
first and may answer it, drop it, or perform it and change the reply:

    def lose_first_commit(request):
        if request.method == "POST" and "uploadId" in request.query:
            store.perform(request)
            return NO_ANSWER
        return None  # behave well

    store.hook = lose_first_commit
"""

from __future__ import annotations

import dataclasses
import hashlib
import sys
import threading
import time
import traceback
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qsl, quote, unquote, urlsplit
from xml.etree import ElementTree
from xml.sax.saxutils import escape

BUCKET = "bucket"
XMLNS = "http://s3.amazonaws.com/doc/2006-03-01/"
NO_ANSWER = object()  # returned by a hook: close the connection


def etag_of(data):
    return f'"{hashlib.md5(data).hexdigest()}"'


@dataclasses.dataclass
class Object:
    data: bytes
    etag: str
    modified: str = "2025-01-01T00:00:00.000Z"


@dataclasses.dataclass
class Upload:
    key: str
    parts: dict = dataclasses.field(default_factory=dict)  # number -> data


@dataclasses.dataclass
class Request:
    method: str
    target: str  # path and query as they were sent
    key: str  # decoded; empty for the bucket itself
    query: dict
    headers: dict  # lower-case names
    body: bytes
    status: int | None = None  # of the reply, None if there was none

    def __str__(self):
        query = "&".join(f"{k}={v}" for k, v in self.query.items())
        return f"{self.method} /{self.key}?{query} -> {self.status}"


@dataclasses.dataclass
class Reply:
    status: int = 200
    body: bytes = b""
    headers: dict = dataclasses.field(default_factory=dict)  # A list as a value sends the header several times.
    # Sent as Content-Length instead of the size of the body. None: no such
    # header. A HEAD request always needs this.
    length: object = "size of the body"


def xml(root, *children):
    text = "".join(f"<{k}>{escape(str(v))}</{k}>" for k, v in children)
    return f'<{root} xmlns="{XMLNS}">{text}</{root}>'.encode()


def error(status, code, message=""):
    return Reply(status, xml("Error", ("Code", code), ("Message", message)))


class FakeS3(ThreadingHTTPServer):
    daemon_threads = True

    def __init__(self, address="127.0.0.1"):
        super().__init__((address, 0), _Handler)
        self.lock = threading.RLock()  # guards everything below
        self.objects = {}  # key -> Object
        self.uploads = {}  # upload ID -> Upload
        self.requests = []
        self.hook = None
        self.failures = []  # tracebacks of defects in this file or in a hook
        self.page_size = 1000
        self.aliases = set()  # Other names of the bucket. Answers never contain them.
        self.keep_alive = True  # False: a new connection for every request
        self.versioning = ""  # or Enabled, Suspended
        self.versions = {}  # (key, version ID) -> data, or None: delete marker
        self.next_id = 1

    @property
    def endpoint(self):
        return f"http://127.0.0.1:{self.server_port}"

    def handle_error(self, request, client_address):
        if not isinstance(sys.exc_info()[1], ConnectionError):  # a client may leave at any time
            self.failures.append(traceback.format_exc())

    def put(self, key, data, etag=None, **attributes):
        with self.lock:
            self.objects[key] = Object(data, etag or etag_of(data), **attributes)

    def sent(self, method, *query):
        """The requests with this method that had all these query parameters."""
        with self.lock:
            return [r for r in self.requests
                    if r.method == method and all(q in r.query for q in query)]

    def commits(self):
        """The requests to complete a multipart upload."""
        return self.sent("POST", "uploadId")

    def answer(self, request):
        with self.lock:
            self.requests.append(request)
            hook = self.hook
        reply = hook(request) if hook else None  # not locked: it may wait
        if reply is None:
            reply = self.perform(request)
        return reply

    def perform(self, request):
        with self.lock:
            if not request.key:
                return self._bucket(request)
            return getattr(self, "_" + request.method.lower())(request)

    def _new_id(self):
        self.next_id += 1
        return f"id-{self.next_id - 1}"

    def _bucket(self, request):
        if "versioning" in request.query:
            status = [("Status", self.versioning)] if self.versioning else []
            return Reply(body=xml("VersioningConfiguration", *status))
        if "list-type" in request.query:
            return self._list(request)
        return Reply(length=0)

    def _list(self, request):
        prefix = request.query.get("prefix", "")
        start = request.query.get("continuation-token", "")
        keys = sorted(k for k in self.objects if k.startswith(prefix) and k > start)
        page, more = keys[:self.page_size], len(keys) > self.page_size
        contents = "".join(
            f"<Contents><Key>{quote(k)}</Key>"
            f"<LastModified>{self.objects[k].modified}</LastModified>"
            f"<ETag>{escape(self.objects[k].etag)}</ETag>"
            f"<Size>{len(self.objects[k].data)}</Size></Contents>" for k in page)
        token = f"<NextContinuationToken>{escape(page[-1])}</NextContinuationToken>" if more else ""
        return Reply(body=(
            f'<?xml version="1.0" encoding="UTF-8"?>\n<ListBucketResult xmlns="{XMLNS}"><Name>{BUCKET}</Name>'
            f"<EncodingType>url</EncodingType><IsTruncated>{str(more).lower()}</IsTruncated>"
            f"{token}{contents}</ListBucketResult>").encode())

    def _head(self, request):
        found = self.objects.get(request.key)
        if not found:
            return Reply(404, length=0)
        return Reply(headers={"ETag": found.etag}, length=len(found.data))

    def _get(self, request):
        if "uploadId" in request.query:
            known = request.query["uploadId"] in self.uploads
            return Reply(body=xml("ListPartsResult")) if known else error(404, "NoSuchUpload")
        found = self.objects.get(request.key)
        if not found:
            return error(404, "NoSuchKey")
        if request.headers.get("if-match", found.etag) != found.etag:
            return error(412, "PreconditionFailed")
        reply = Reply(body=found.data, headers={"ETag": found.etag})
        if "range" in request.headers:
            first, last = map(int, request.headers["range"].removeprefix("bytes=").split("-"))
            reply.status = 206
            reply.body = found.data[first:last + 1]
            last = first + len(reply.body) - 1
            reply.headers["Content-Range"] = f"bytes {first}-{last}/{len(found.data)}"
        return reply

    def _put(self, request):
        headers = {"ETag": etag_of(request.body)}
        if "uploadId" in request.query:
            upload = self.uploads.get(request.query["uploadId"])
            if not upload:
                return error(404, "NoSuchUpload")
            upload.parts[int(request.query["partNumber"])] = request.body
        else:
            headers.update(self._store(request.key, request.body, etag_of(request.body)))
        return Reply(headers=headers)

    def _store(self, key, data, etag):
        self.objects[key] = Object(data, etag)
        if not self.versioning:
            return {}
        version = self._new_id()
        self.versions[key, version] = data
        return {"x-amz-version-id": version}

    def _post(self, request):
        if "uploads" in request.query:
            upload_id = self._new_id()
            self.uploads[upload_id] = Upload(request.key)
            return Reply(body=xml("InitiateMultipartUploadResult", ("Bucket", BUCKET),
                                  ("Key", request.key), ("UploadId", upload_id)))
        upload = self.uploads.get(request.query["uploadId"])
        if not upload:
            return error(404, "NoSuchUpload", "The upload does not exist")
        listed = [(int(part.findtext("{*}PartNumber")), part.findtext("{*}ETag"))
                  for part in ElementTree.fromstring(request.body).findall("{*}Part")]
        if listed != [(n, etag_of(upload.parts[n])) for n in sorted(upload.parts)]:
            return error(400, "InvalidPart", "A part is missing, unknown or out of order")
        del self.uploads[request.query["uploadId"]]
        data = b"".join(upload.parts[n] for n, _ in listed)
        etag = f'{etag_of(data)[:-1]}-{len(listed)}"'
        headers = self._store(request.key, data, etag)
        return Reply(headers=headers, body=b'<?xml version="1.0" encoding="UTF-8"?>\n' + xml(
            "CompleteMultipartUploadResult", ("Bucket", BUCKET), ("Key", request.key), ("ETag", etag)))

    def _delete(self, request):
        if "uploadId" in request.query:
            known = self.uploads.pop(request.query["uploadId"], None)
            return Reply(204) if known else error(404, "NoSuchUpload")
        if "versionId" in request.query:
            self.versions.pop((request.key, request.query["versionId"]), None)
            return Reply(204, headers={"x-amz-version-id": request.query["versionId"]})
        self.objects.pop(request.key, None)
        if not self.versioning:
            return Reply(204)
        marker = self._new_id()
        self.versions[request.key, marker] = None
        return Reply(204, headers={"x-amz-delete-marker": "true", "x-amz-version-id": marker})


class _Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    disable_nagle_algorithm = True

    def log_message(self, *args):
        pass

    def _serve(self):
        url = urlsplit(self.path)
        bucket, _, key = unquote(url.path).lstrip("/").partition("/")
        length = int(self.headers.get("Content-Length", 0))
        body = self.rfile.read(length)
        if len(body) < length:
            raise ConnectionAbortedError("the client left in the middle of its request")
        request = Request(
            self.command, self.path, key, dict(parse_qsl(url.query, keep_blank_values=True)),
            {name.lower(): value for name, value in self.headers.items()}, body)
        known = bucket == BUCKET or bucket in self.server.aliases
        reply = self.server.answer(request) if known else error(404, "NoSuchBucket")
        if reply is NO_ANSWER:
            self.close_connection = True
            return
        request.status = reply.status
        self._send(reply)

    do_GET = do_HEAD = do_PUT = do_POST = do_DELETE = _serve

    def _send(self, reply):
        self.send_response(reply.status)
        for name, value in reply.headers.items():
            for one in value if isinstance(value, list) else [value]:
                self.send_header(name, one)
        length = len(reply.body) if reply.length == Reply.length else reply.length
        if length is not None and reply.status != 204:
            self.send_header("Content-Length", str(length))
        if length is None or str(length) != str(len(reply.body)) and self.command != "HEAD":
            self.close_connection = True  # what follows on this connection would be nonsense
        if not self.server.keep_alive:
            self.send_header("Connection", "close")
            self.close_connection = True
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(reply.body)


def wait_until(condition, seconds=10, pause=0.005):
    end = time.monotonic() + seconds
    while not condition():
        if time.monotonic() > end:
            return False
        time.sleep(pause)
    return True

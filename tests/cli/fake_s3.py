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
# What a hook returns to close the connection instead of answering.
NO_ANSWER = object()


def etag_of(data):
    """Returns the ETag of an object that was uploaded in one piece."""
    return f'"{hashlib.md5(data).hexdigest()}"'


@dataclasses.dataclass
class Object:
    """A stored object."""

    data: bytes
    etag: str
    modified: str = "2025-01-01T00:00:00.000Z"


@dataclasses.dataclass
class Upload:
    """An unfinished multipart upload."""

    key: str
    # The data by part number.
    parts: dict[int, bytes] = dataclasses.field(default_factory=dict)


@dataclasses.dataclass
class Request:
    """What the store received, and how it answered."""

    method: str
    # The path and the query as they were sent.
    target: str
    # Decoded, and empty for the bucket itself.
    key: str
    query: dict[str, str]
    # The names are in lower case.
    headers: dict[str, str]
    body: bytes
    # That of the reply, or None if there was none.
    status: int | None = None

    def __str__(self):
        query = "&".join(f"{k}={v}" for k, v in self.query.items())
        return f"{self.method} /{self.key}?{query} -> {self.status}"


@dataclasses.dataclass
class Reply:
    """An answer of the store."""

    status: int = 200
    body: bytes = b""
    # A list as a value sends the header several times.
    headers: dict[str, object] = dataclasses.field(default_factory=dict)
    # What Content-Length says. None sends no such header. The reply to a HEAD
    # request always needs this.
    length: object = "size of the body"

    def content_length(self):
        """Returns the value of Content-Length, or None if it isn't sent."""
        return len(self.body) if self.length == Reply.length else self.length


def xml(root, *children):
    """Returns a document whose root element has these (name, text) children."""
    text = "".join(f"<{k}>{escape(str(v))}</{k}>" for k, v in children)
    return f'<{root} xmlns="{XMLNS}">{text}</{root}>'.encode()


def error(status, code, message=""):
    """Returns a reply with an error document."""
    return Reply(status, xml("Error", ("Code", code), ("Message", message)))


class FakeS3(ThreadingHTTPServer):
    """The server. Tests read and change its attributes at any time."""

    daemon_threads = True

    def __init__(self, address="127.0.0.1"):
        super().__init__((address, 0), _Handler)
        # Guards everything below.
        self.lock = threading.RLock()
        # Every Object by its key.
        self.objects = {}
        # Every Upload by its ID.
        self.uploads = {}
        self.requests = []
        self.hook = None
        # The tracebacks of defects in this file or in a hook.
        self.failures = []
        # The most objects in one reply to a listing.
        self.page_size = 1000
        # Other names of the bucket. Answers never contain them.
        self.aliases = set()
        # If this is false, every request needs a new connection.
        self.keep_alive = True
        # Can also be "Enabled" or "Suspended".
        self.versioning = ""
        # The data by key and version ID. None is a delete marker.
        self.versions = {}
        self.next_id = 1

    @property
    def endpoint(self):
        return f"http://127.0.0.1:{self.server_port}"

    def handle_error(self, request, client_address):
        # A client may leave at any time.
        if not isinstance(sys.exc_info()[1], ConnectionError):
            self.failures.append(traceback.format_exc())

    def put(self, key, data, etag=None, **attributes):
        """Stores an object without a request."""
        with self.lock:
            self.objects[key] = Object(data, etag or etag_of(data),
                                       **attributes)

    def sent(self, method, *query):
        """Returns the requests with this method and these query parameters."""
        with self.lock:
            return [
                r for r in self.requests
                if r.method == method and all(q in r.query for q in query)
            ]

    def commits(self):
        """Returns the requests to complete a multipart upload."""
        return self.sent("POST", "uploadId")

    def answer(self, request):
        """Returns the reply of the hook, or else that of a good store."""
        with self.lock:
            self.requests.append(request)
            hook = self.hook
        # Without the lock, because the hook may wait for another request.
        reply = hook(request) if hook else None
        if reply is None:
            reply = self.perform(request)
        return reply

    def perform(self, request):
        """Does what the request asks for, and returns the reply."""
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
        keys = sorted(
            k for k in self.objects if k.startswith(prefix) and k > start)
        page = keys[:self.page_size]
        is_truncated = len(keys) > self.page_size
        contents = "".join(
            f"<Contents><Key>{quote(k)}</Key>"
            f"<LastModified>{self.objects[k].modified}</LastModified>"
            f"<ETag>{escape(self.objects[k].etag)}</ETag>"
            f"<Size>{len(self.objects[k].data)}</Size></Contents>"
            for k in page)
        token = ""
        if is_truncated:
            token = (f"<NextContinuationToken>{escape(page[-1])}"
                     "</NextContinuationToken>")
        document = ('<?xml version="1.0" encoding="UTF-8"?>\n'
                    f'<ListBucketResult xmlns="{XMLNS}"><Name>{BUCKET}</Name>'
                    "<EncodingType>url</EncodingType>"
                    f"<IsTruncated>{str(is_truncated).lower()}</IsTruncated>"
                    f"{token}{contents}</ListBucketResult>")
        return Reply(body=document.encode())

    def _head(self, request):
        found = self.objects.get(request.key)
        if not found:
            return Reply(404, length=0)
        return Reply(headers={"ETag": found.etag}, length=len(found.data))

    def _get(self, request):
        if "uploadId" in request.query:
            if request.query["uploadId"] not in self.uploads:
                return error(404, "NoSuchUpload")
            return Reply(body=xml("ListPartsResult"))
        found = self.objects.get(request.key)
        if not found:
            return error(404, "NoSuchKey")
        if request.headers.get("if-match", found.etag) != found.etag:
            return error(412, "PreconditionFailed")
        reply = Reply(body=found.data, headers={"ETag": found.etag})
        if "range" in request.headers:
            interval = request.headers["range"].removeprefix("bytes=")
            first, last = map(int, interval.split("-"))
            reply.status = 206
            reply.body = found.data[first:last + 1]
            last = first + len(reply.body) - 1
            sent = f"bytes {first}-{last}/{len(found.data)}"
            reply.headers["Content-Range"] = sent
        return reply

    def _put(self, request):
        headers = {"ETag": etag_of(request.body)}
        if "uploadId" in request.query:
            upload = self.uploads.get(request.query["uploadId"])
            if not upload:
                return error(404, "NoSuchUpload")
            upload.parts[int(request.query["partNumber"])] = request.body
        else:
            headers.update(
                self._store(request.key, request.body, etag_of(request.body)))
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
            document = xml("InitiateMultipartUploadResult", ("Bucket", BUCKET),
                           ("Key", request.key), ("UploadId", upload_id))
            return Reply(body=document)
        upload = self.uploads.get(request.query["uploadId"])
        if not upload:
            return error(404, "NoSuchUpload", "The upload does not exist")
        listed = [
            (int(part.findtext("{*}PartNumber")), part.findtext("{*}ETag"))
            for part in ElementTree.fromstring(request.body).findall("{*}Part")
        ]
        stored = [
            (number, etag_of(data)) for number, data in upload.parts.items()
        ]
        if listed != sorted(stored):
            return error(400, "InvalidPart",
                         "A part is missing, unknown or out of order")
        del self.uploads[request.query["uploadId"]]
        data = b"".join(upload.parts[number] for number, _ in listed)
        etag = f'{etag_of(data)[:-1]}-{len(listed)}"'
        document = xml("CompleteMultipartUploadResult", ("Bucket", BUCKET),
                       ("Key", request.key), ("ETag", etag))
        return Reply(headers=self._store(request.key, data, etag),
                     body=b'<?xml version="1.0" encoding="UTF-8"?>\n' +
                     document)

    def _delete(self, request):
        if "uploadId" in request.query:
            known = self.uploads.pop(request.query["uploadId"], None)
            return Reply(204) if known else error(404, "NoSuchUpload")
        if "versionId" in request.query:
            version = request.query["versionId"]
            self.versions.pop((request.key, version), None)
            return Reply(204, headers={"x-amz-version-id": version})
        self.objects.pop(request.key, None)
        if not self.versioning:
            return Reply(204)
        marker = self._new_id()
        self.versions[request.key, marker] = None
        headers = {"x-amz-delete-marker": "true", "x-amz-version-id": marker}
        return Reply(204, headers=headers)


class _Handler(BaseHTTPRequestHandler):
    """Passes the requests of one connection on to the store."""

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
            raise ConnectionAbortedError(
                "the client left in the middle of its request")
        query = dict(parse_qsl(url.query, keep_blank_values=True))
        headers = {name.lower(): value for name, value in self.headers.items()}
        request = Request(self.command, self.path, key, query, headers, body)
        if bucket == BUCKET or bucket in self.server.aliases:
            reply = self.server.answer(request)
        else:
            reply = error(404, "NoSuchBucket")
        if reply is NO_ANSWER:
            self.close_connection = True
            return
        request.status = reply.status
        self._send(reply)

    # BaseHTTPRequestHandler looks for these names.
    # pylint: disable-next=invalid-name
    do_GET = do_HEAD = do_PUT = do_POST = do_DELETE = _serve

    def _send(self, reply):
        self.send_response(reply.status)
        for name, value in reply.headers.items():
            for one in value if isinstance(value, list) else [value]:
                self.send_header(name, one)
        length = reply.content_length()
        if length is not None and reply.status != 204:
            self.send_header("Content-Length", str(length))
        is_right = self.command == "HEAD" or str(length) == str(len(reply.body))
        if length is None or not is_right:
            # What follows on this connection would be nonsense.
            self.close_connection = True
        if not self.server.keep_alive:
            self.send_header("Connection", "close")
            self.close_connection = True
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(reply.body)


def wait_until(condition, seconds=10, pause=0.005):
    """Waits for the condition, and returns whether it became true in time."""
    end = time.monotonic() + seconds
    while not condition():
        if time.monotonic() > end:
            return False
        time.sleep(pause)
    return True

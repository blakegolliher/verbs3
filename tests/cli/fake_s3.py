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

from collections.abc import Callable
import dataclasses
import hashlib
import http.server
import sys
import threading
import time
import traceback
from typing import Any
import urllib.parse
from xml.etree import ElementTree
from xml.sax import saxutils

BUCKET = "bucket"
XMLNS = "http://s3.amazonaws.com/doc/2006-03-01/"
# What a hook returns to close the connection instead of answering.
NO_ANSWER = object()
# What a client sends instead of the hash of a body.
UNSIGNED_PAYLOAD = "UNSIGNED-PAYLOAD"
# The limits of S3 for multipart uploads. The size is not for the last part.
MIN_PART_SIZE = 5 << 20
MAX_PARTS = 10_000
# The value of Reply.length for the size of the body.
SIZE_OF_BODY = object()


def etag_of(data: bytes) -> str:
    """Returns the ETag of an object that was uploaded in one piece."""
    return f'"{hashlib.md5(data).hexdigest()}"'


@dataclasses.dataclass
class Object:
    """A stored object.

    Attributes:
        data: The content.
        etag: The ETag, with its quotes.
        modified: The date of the last change, as listings show it.
    """

    data: bytes
    etag: str
    modified: str = "2025-01-01T00:00:00.000Z"


@dataclasses.dataclass
class Upload:
    """An unfinished multipart upload.

    Attributes:
        key: The name of the object.
        parts: The data by part number.
    """

    key: str
    parts: dict[int, bytes] = dataclasses.field(default_factory=dict)


@dataclasses.dataclass
class Request:
    """What the store received, and how it answered.

    Attributes:
        method: The HTTP method.
        target: The path and the query as they were sent.
        key: The name of the object, decoded. Empty for the bucket itself.
        query: The decoded parameters by name.
        headers: The headers by name. The names are in lower case.
        body: The data.
        status: The HTTP status of the reply, or None if there was none.
    """

    method: str
    target: str
    key: str
    query: dict[str, str]
    headers: dict[str, str]
    body: bytes
    status: int | None = None

    def __str__(self) -> str:
        query = "&".join(f"{k}={v}" for k, v in self.query.items())
        return f"{self.method} /{self.key}?{query} -> {self.status}"


@dataclasses.dataclass
class Reply:
    """An answer of the store.

    Attributes:
        status: The HTTP status.
        body: The data.
        headers: The headers by name. A list as a value sends the header several
            times.
        length: What Content-Length says, right or wrong. None sends no such
            header. The reply to a HEAD request always needs this.
    """

    status: int = 200
    body: bytes = b""
    headers: dict[str, Any] = dataclasses.field(default_factory=dict)
    length: Any = SIZE_OF_BODY

    def content_length(self) -> Any:
        """Returns the value of Content-Length, or None if it isn't sent."""
        return len(self.body) if self.length is SIZE_OF_BODY else self.length


# A hook gets a request, and returns a Reply, NO_ANSWER, or None to behave well.
Hook = Callable[[Request], Any]


def xml(root: str, *children: tuple[str, object]) -> bytes:
    """Returns a document whose root element has these (name, text) children."""
    text = "".join(f"<{k}>{saxutils.escape(str(v))}</{k}>" for k, v in children)
    return f'<{root} xmlns="{XMLNS}">{text}</{root}>'.encode()


def error(status: int, code: str, message: str = "") -> Reply:
    """Returns a reply with an error document."""
    return Reply(status, xml("Error", ("Code", code), ("Message", message)))


class FakeS3(http.server.ThreadingHTTPServer):
    """The server. Tests read and change its attributes at any time.

    Attributes:
        lock: Guards all other attributes.
        objects: The objects by key.
        uploads: The unfinished uploads by ID.
        requests: Every request, in the order in which they arrived.
        hook: Sees every request first, see the top of this file.
        failures: The tracebacks of defects in this file or in a hook.
        page_size: The most objects in one reply to a listing.
        aliases: Other names of the bucket. Answers never contain them.
        keep_alive: False if every request needs a new connection.
        versioning: Empty, "Enabled" or "Suspended".
        versions: The data by key and version ID. None is a delete marker.
    """

    daemon_threads = True

    def __init__(self, address: str = "127.0.0.1"):
        super().__init__((address, 0), _Handler)
        self.lock = threading.RLock()
        self.objects: dict[str, Object] = {}
        self.uploads: dict[str, Upload] = {}
        self.requests: list[Request] = []
        self.hook: Hook | None = None
        self.failures: list[str] = []
        self.page_size = 1000
        self.aliases: set[str] = set()
        self.keep_alive = True
        self.versioning = ""
        self.versions: dict[tuple[str, str], bytes | None] = {}
        self._next_id = 1

    @property
    def endpoint(self) -> str:
        """The URL of the server."""
        return f"http://127.0.0.1:{self.server_port}"

    def handle_error(self, request: object, client_address: object) -> None:
        # A client may leave at any time.
        if not isinstance(sys.exc_info()[1], ConnectionError):
            self.failures.append(traceback.format_exc())

    def put(self,
            key: str,
            data: bytes,
            etag: str | None = None,
            **attributes: str) -> None:
        """Stores an object without a request."""
        with self.lock:
            self.objects[key] = Object(data, etag or etag_of(data),
                                       **attributes)

    def sent(self, method: str, *query: str) -> list[Request]:
        """Returns the requests with this method and these query parameters."""
        with self.lock:
            return [
                r for r in self.requests
                if r.method == method and all(q in r.query for q in query)
            ]

    def commits(self) -> list[Request]:
        """Returns the requests to complete a multipart upload."""
        return self.sent("POST", "uploadId")

    def answer(self, request: Request) -> Any:
        """Returns the reply of the hook, or else that of a good store."""
        with self.lock:
            self.requests.append(request)
            hook = self.hook
        # Without the lock, because the hook may wait for another request.
        reply = hook(request) if hook else None
        if reply is None:
            reply = self.perform(request)
        return reply

    def perform(self, request: Request) -> Reply:
        """Does what the request asks for, and returns the reply."""
        with self.lock:
            if not request.key:
                return self._bucket(request)
            return getattr(self, "_" + request.method.lower())(request)

    def _new_id(self) -> str:
        self._next_id += 1
        return f"id-{self._next_id - 1}"

    def _bucket(self, request: Request) -> Reply:
        if "versioning" in request.query:
            status = [("Status", self.versioning)] if self.versioning else []
            return Reply(body=xml("VersioningConfiguration", *status))
        if "list-type" in request.query:
            return self._list(request)
        return Reply(length=0)

    def _list(self, request: Request) -> Reply:
        prefix = request.query.get("prefix", "")
        start = request.query.get("continuation-token", "")
        keys = sorted(
            k for k in self.objects if k.startswith(prefix) and k > start)
        page = keys[:self.page_size]
        is_truncated = len(keys) > self.page_size
        contents = "".join(
            f"<Contents><Key>{urllib.parse.quote(k)}</Key>"
            f"<LastModified>{self.objects[k].modified}</LastModified>"
            f"<ETag>{saxutils.escape(self.objects[k].etag)}</ETag>"
            f"<Size>{len(self.objects[k].data)}</Size></Contents>"
            for k in page)
        token = ""
        if is_truncated:
            token = (f"<NextContinuationToken>{saxutils.escape(page[-1])}"
                     "</NextContinuationToken>")
        document = ('<?xml version="1.0" encoding="UTF-8"?>\n'
                    f'<ListBucketResult xmlns="{XMLNS}"><Name>{BUCKET}</Name>'
                    "<EncodingType>url</EncodingType>"
                    f"<IsTruncated>{str(is_truncated).lower()}</IsTruncated>"
                    f"{token}{contents}</ListBucketResult>")
        return Reply(body=document.encode())

    def _head(self, request: Request) -> Reply:
        found = self.objects.get(request.key)
        if not found:
            return Reply(404, length=0)
        return Reply(headers={"ETag": found.etag}, length=len(found.data))

    def _get(self, request: Request) -> Reply:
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

    def _put(self, request: Request) -> Reply:
        headers = {"ETag": etag_of(request.body)}
        if "uploadId" in request.query:
            upload = self.uploads.get(request.query["uploadId"])
            if not upload:
                return error(404, "NoSuchUpload")
            number = int(request.query["partNumber"])
            if not 1 <= number <= MAX_PARTS:
                return error(400, "InvalidArgument")
            upload.parts[number] = request.body
        else:
            headers.update(
                self._store(request.key, request.body, etag_of(request.body)))
        return Reply(headers=headers)

    def _store(self, key: str, data: bytes, etag: str) -> dict[str, str]:
        self.objects[key] = Object(data, etag)
        if not self.versioning:
            return {}
        version = self._new_id()
        self.versions[key, version] = data
        return {"x-amz-version-id": version}

    def _post(self, request: Request) -> Reply:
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
            (int(part.findtext("{*}PartNumber", "")), part.findtext("{*}ETag"))
            for part in ElementTree.fromstring(request.body).findall("{*}Part")
        ]
        stored = [
            (number, etag_of(data)) for number, data in upload.parts.items()
        ]
        if listed != sorted(stored):
            return error(400, "InvalidPart",
                         "A part is missing, unknown or out of order")
        chosen = [upload.parts[number] for number, _ in listed]
        if any(len(data) < MIN_PART_SIZE for data in chosen[:-1]):
            return error(400, "EntityTooSmall")
        del self.uploads[request.query["uploadId"]]
        data = b"".join(chosen)
        etag = f'{etag_of(data)[:-1]}-{len(listed)}"'
        document = xml("CompleteMultipartUploadResult", ("Bucket", BUCKET),
                       ("Key", request.key), ("ETag", etag))
        return Reply(headers=self._store(request.key, data, etag),
                     body=b'<?xml version="1.0" encoding="UTF-8"?>\n' +
                     document)

    def _delete(self, request: Request) -> Reply:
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


class _Handler(http.server.BaseHTTPRequestHandler):
    """Passes the requests of one connection on to the store."""

    protocol_version = "HTTP/1.1"
    disable_nagle_algorithm = True
    server: FakeS3

    def log_message(self, *args: object) -> None:
        pass

    def _serve(self) -> None:
        url = urllib.parse.urlsplit(self.path)
        bucket, _, key = urllib.parse.unquote(
            url.path).lstrip("/").partition("/")
        length = int(self.headers.get("Content-Length", 0))
        body = self.rfile.read(length)
        if len(body) < length:
            raise ConnectionAbortedError(
                "the client left in the middle of its request")
        query = dict(urllib.parse.parse_qsl(url.query, keep_blank_values=True))
        headers = {name.lower(): value for name, value in self.headers.items()}
        request = Request(self.command, self.path, key, query, headers, body)
        # Like S3, this comes before everything else.
        stated = headers.get("x-amz-content-sha256", UNSIGNED_PAYLOAD)
        if stated not in (UNSIGNED_PAYLOAD, hashlib.sha256(body).hexdigest()):
            reply = error(400, "XAmzContentSHA256Mismatch")
        elif bucket == BUCKET or bucket in self.server.aliases:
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

    def _send(self, reply: Reply) -> None:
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


def answer_only(matches: Callable[[Request], bool], reply: Any) -> Hook:
    """Returns a hook that gives this answer to the requests that match."""
    return lambda request: reply if matches(request) else None


def wait_until(condition: Callable[[], Any],
               seconds: float = 10,
               pause: float = 0.005) -> bool:
    """Waits for the condition, and returns whether it became true in time."""
    end = time.monotonic() + seconds
    while not condition():
        if time.monotonic() > end:
            return False
        time.sleep(pause)
    return True

#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
"""An HTTP proxy that misbehaves on about one in eight object requests.

Usage: flaky_proxy.py <http://server[:port]> <address to listen on> [hang]

It forwards requests unchanged, so that signatures stay valid, and sometimes
  drop   lets the server finish its work, but closes the connection without an
         answer,
  early  closes the connection right after forwarding, while the server is
         still at work,
  503    answers "503 Slow Down" without forwarding.
With "hang" it instead forwards everything except POST requests, which never
get an answer.

It prints "listening on <port>" when it is ready, and what it did so far when a
connection ends. SIGTERM ends it, with exit code 1 if anything unexpected
happened.
"""

from __future__ import annotations

import collections
import os
import random
import signal
import socket
import sys
import threading
import traceback
import urllib.parse

END_OF_HEAD = b"\r\n\r\n"
END_OF_CHUNKS = b"0\r\n\r\n"
# verbs3 sends a request at most four times. So it always has to get through.
MAX_FAULTS_PER_REQUEST = 2


class Faults:
    """Chooses what goes wrong with each request, and counts it.

    Attributes:
        hang: Whether a POST request never gets an answer. Then nothing else
            goes wrong.
    """

    def __init__(self, hang: bool) -> None:
        self.hang = hang
        # The connections have a thread each, and share the rest.
        self._lock = threading.Lock()
        # The faults are the same every time, as far as the requests are.
        self._random = random.Random(1)
        self._counts: collections.Counter[str] = collections.Counter()
        # By what tells the requests apart.
        self._faults_of: collections.Counter[bytes] = collections.Counter()

    def choose(self, head: bytes) -> str:
        """Returns what to do wrong with a request, or "ok"."""
        lines = head.split(b"\r\n")
        request = b"\n".join(
            [lines[0]] +
            [line for line in lines if line.lower().startswith(b"range:")])
        is_object_request = b"x-amz-rdma-token" in head.lower()
        with self._lock:
            fault = "ok"
            if (is_object_request and not self.hang and
                    self._faults_of[request] < MAX_FAULTS_PER_REQUEST and
                    self._random.random() < 0.125):
                fault = self._random.choice(["drop", "early", "503"])
                self._faults_of[request] += 1
            self._counts[fault] += 1
            return fault

    def __str__(self) -> str:
        with self._lock:
            return str(dict(self._counts))


def receive(connection: socket.socket, size: int) -> bytes:
    """Returns up to `size` bytes, and at least one."""
    data = connection.recv(size)
    if not data:
        raise EOFError("the connection ended in the middle of a message")
    return data


def content_length(head: bytes) -> int:
    """Returns the value of this header, or 0 if there is none."""
    for line in head.split(b"\r\n")[1:]:
        name, _, value = line.partition(b":")
        if name.strip().lower() == b"content-length":
            return int(value)
    return 0


def read_message(connection: socket.socket,
                 received: bytes,
                 has_body: bool = True) -> tuple[bytes | None, bytes, bytes]:
    """Reads one request or reply.

    Args:
        connection: The socket to read from.
        received: What an earlier call read too much.
        has_body: False for the reply to a HEAD request.

    Returns:
        The head, the body, and what was read too much. The head is None if the
        connection ended before it.
    """
    while END_OF_HEAD not in received:
        data = connection.recv(65536)
        if not data:
            return None, b"", b""
        received += data
    head, _, body = received.partition(END_OF_HEAD)
    head += END_OF_HEAD
    if not has_body:
        return head, b"", body
    if b"\r\ntransfer-encoding: chunked" in head.lower():
        # Nothing follows, because there is one request at a time.
        while not body.endswith(END_OF_CHUNKS):
            body += receive(connection, 65536)
        return head, body, b""
    length = content_length(head)
    while len(body) < length:
        body += receive(connection, 1 << 20)
    return head, body[:length], body[length:]


def forward(client: socket.socket, server: socket.socket,
            faults: Faults) -> None:
    """Forwards the requests of one connection until something ends it."""
    received = b""
    while True:
        head, body, received = read_message(client, received)
        if head is None:
            return
        if faults.hang and head.startswith(b"POST"):
            print("got a POST", flush=True)
            threading.Event().wait()
        fault = faults.choose(head)
        if fault == "503":
            client.sendall(
                b"HTTP/1.1 503 Slow Down\r\nContent-Length: 0\r\n\r\n")
            continue
        server.sendall(head + body)
        if fault == "early":
            return
        reply_head, reply_body, _ = read_message(
            server, b"", has_body=not head.startswith(b"HEAD"))
        if reply_head is None or fault == "drop":
            return
        client.sendall(reply_head + reply_body)


def serve(client: socket.socket, address: tuple[str, int], faults: Faults,
          failures: list[str]) -> None:
    """Handles one connection of a client, and closes it.

    Args:
        client: The socket of the client.
        address: The host and the port of the server.
        faults: What goes wrong.
        failures: Gets the text of an exception that nobody expects.
    """
    # For the client, this is over as soon as the connection is closed.
    with client:
        try:
            with socket.create_connection(address) as server:
                forward(client, server, faults)
        except (OSError, EOFError) as error:
            print("connection closed:", error, flush=True)
        # In a thread, it would otherwise go unnoticed.
        except Exception:  # pylint: disable=broad-exception-caught
            failures.append(traceback.format_exc())
        print(faults, flush=True)


def stop(failures: list[str]) -> None:
    """Ends the program. This is for a signal handler.

    An exception, such as that of sys.exit(), could come up in a place where
    Python ignores it.
    """
    print("\n".join(failures), flush=True)
    os._exit(1 if failures else 0)


def main() -> None:
    url = urllib.parse.urlparse(sys.argv[1])
    address = (url.hostname or "", url.port or 80)
    faults = Faults(hang=sys.argv[3:] == ["hang"])
    failures: list[str] = []
    signal.signal(signal.SIGTERM, lambda *_: stop(failures))
    listener = socket.create_server((sys.argv[2], 0), backlog=512)
    print("listening on", listener.getsockname()[1], flush=True)
    while True:
        client, _ = listener.accept()
        threading.Thread(target=serve,
                         args=(client, address, faults, failures),
                         daemon=True).start()


if __name__ == "__main__":
    main()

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
connection ends. SIGTERM ends it.
"""

import collections
import random
import signal
import socket
import sys
import threading
import urllib.parse

END_OF_HEAD = b"\r\n\r\n"
END_OF_CHUNKS = b"0\r\n\r\n"


def receive(connection, size):
    """Returns up to `size` bytes, and at least one."""
    data = connection.recv(size)
    if not data:
        raise EOFError("the connection ended in the middle of a message")
    return data


def content_length(head):
    """Returns the value of this header, or 0 if there is none."""
    for line in head.split(b"\r\n")[1:]:
        name, _, value = line.partition(b":")
        if name.strip().lower() == b"content-length":
            return int(value)
    return 0


def read_message(connection, received, has_body=True):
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


def choose_fault(head, hang):
    """Returns what to do wrong with a request, or "ok"."""
    is_object_request = b"x-amz-rdma-token" in head
    if is_object_request and not hang and random.random() < 0.125:
        return random.choice(["drop", "early", "503"])
    return "ok"


def forward(client, server, hang, counts):
    """Forwards the requests of one connection until something ends it.

    Args:
        client: The socket of the client.
        server: The socket of the server.
        hang: Whether a POST request never gets an answer.
        counts: A Counter of the faults, to which this adds.
    """
    received = b""
    while True:
        head, body, received = read_message(client, received)
        if head is None:
            return
        if hang and head.startswith(b"POST"):
            print("got a POST", flush=True)
            threading.Event().wait()
        fault = choose_fault(head, hang)
        counts[fault] += 1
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


def serve(client, address, hang, counts):
    """Handles one connection of a client, and closes it.

    Args:
        client: The socket of the client.
        address: The host and the port of the server.
        hang: See forward().
        counts: See forward().
    """
    try:
        with client, socket.create_connection(address) as server:
            forward(client, server, hang, counts)
    except (OSError, EOFError) as error:
        print("connection closed:", error, flush=True)
    finally:
        print(dict(counts), flush=True)


def main():
    url = urllib.parse.urlparse(sys.argv[1])
    address = (url.hostname, url.port or 80)
    hang = sys.argv[3:] == ["hang"]
    counts = collections.Counter()
    # The faults are the same every time, as far as the requests are.
    random.seed(1)
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(0))
    listener = socket.create_server((sys.argv[2], 0), backlog=512)
    print("listening on", listener.getsockname()[1], flush=True)
    while True:
        client, _ = listener.accept()
        threading.Thread(target=serve,
                         args=(client, address, hang, counts),
                         daemon=True).start()


if __name__ == "__main__":
    main()

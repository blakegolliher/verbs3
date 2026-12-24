#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
"""HTTP proxy that misbehaves on about one in eight object requests.

usage: flaky_proxy.py <http://server[:port]> <listen port> [hang]

It forwards requests unchanged (so signatures stay valid) and then sometimes
  drop   lets the server finish the work but closes the connection without an answer
  early  closes the connection right after forwarding, while the server is still at work
  503    answers "503 Slow Down" without forwarding
With "hang" it instead forwards everything except POST requests, which never get an answer.
"""
import collections
import random
import socket
import sys
import threading
from urllib.parse import urlparse

server = urlparse(sys.argv[1])
target = (server.hostname, server.port or 80)
stats = collections.Counter()
random.seed(1)
hang = len(sys.argv) > 3 and sys.argv[3] == "hang"


def read_message(sock, buf, head_only=False):
    """Return (header bytes, body bytes, rest)."""
    while b"\r\n\r\n" not in buf:
        data = sock.recv(65536)
        if not data:
            return None, b"", b""
        buf += data
    head, rest = buf.split(b"\r\n\r\n", 1)
    length = 0
    if b"\r\ntransfer-encoding: chunked" in head.lower() and not head_only:
        while not rest.endswith(b"0\r\n\r\n"):  # one request at a time, so nothing follows
            data = sock.recv(65536)
            if not data:
                break
            rest += data
        return head + b"\r\n\r\n", rest, b""
    for line in head.split(b"\r\n")[1:]:
        name, _, value = line.partition(b":")
        if name.strip().lower() == b"content-length" and not head_only:
            length = int(value)
    while len(rest) < length:
        rest += sock.recv(1 << 20)
    return head + b"\r\n\r\n", rest[:length], rest[length:]


def serve(client):
    upstream = socket.create_connection(target)
    buf = b""
    try:
        while True:
            head, body, buf = read_message(client, buf)
            if head is None:
                return
            if hang and head.startswith(b"POST"):
                print("got a POST", flush=True)
                threading.Event().wait()
            data_request = b"x-amz-rdma-token" in head
            fault = random.choice(["drop", "early", "503"]) if data_request and not hang and random.random() < 0.125 else ""
            stats[fault or "ok"] += 1
            if fault == "503":
                client.sendall(b"HTTP/1.1 503 Slow Down\r\nContent-Length: 0\r\n\r\n")
                continue
            upstream.sendall(head + body)
            if fault == "early":
                return
            rhead, rbody, _ = read_message(upstream, b"", head.startswith(b"HEAD"))
            if rhead is None or fault == "drop":
                return
            client.sendall(rhead + rbody)
    except OSError:
        pass
    finally:
        client.close()
        upstream.close()
        print(dict(stats), flush=True)


listener = socket.create_server(("0.0.0.0", int(sys.argv[2])), backlog=512)
while True:
    conn, _ = listener.accept()
    threading.Thread(target=serve, args=(conn,), daemon=True).start()

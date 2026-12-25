#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
"""An S3 server that knows nothing about RDMA: it ignores the token and stores the (empty) body.

usage: ignores_token.py <address to listen on>

A client that trusts "200 with an ETag" would report a successful upload here. Needs no NIC itself, but the client
does. It prints "listening on <port>" when it is ready, and a line for every PUT. SIGTERM ends it, with exit code 1 if
an exception happened in it.
"""
import signal
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent / "cli"))
from fake_s3 import FakeS3  # noqa: E402


def log_uploads(request):
    if request.method == "PUT":
        token = "with" if "x-amz-rdma-token" in request.headers else "without"
        print(f"PUT /bucket/{request.key} {token} a token, {len(request.body)} bytes", flush=True)


def stop(server):
    print("\n".join(server.failures), flush=True)
    sys.exit(1 if server.failures else 0)


def main():
    server = FakeS3(sys.argv[1])
    server.hook = log_uploads
    signal.signal(signal.SIGTERM, lambda *_: stop(server))
    print("listening on", server.server_port, flush=True)
    server.serve_forever()


if __name__ == "__main__":
    main()

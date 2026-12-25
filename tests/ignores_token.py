#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
"""An S3 server that knows nothing about RDMA.

It ignores the token and stores the body, which is empty. A client that trusts
"200 with an ETag" would report a successful upload here.

Usage: ignores_token.py <address to listen on>

It needs no NIC, but the client does. It prints "listening on <port>" when it is
ready, and a line for every PUT. SIGTERM ends it, with exit code 1 if an
exception happened in it.
"""

import os
import pathlib
import signal
import sys

sys.path.insert(0, str(pathlib.Path(__file__).parent / "cli"))
# The line above has to come first.
# pylint: disable-next=wrong-import-position
import fake_s3


def log_upload(request: fake_s3.Request) -> None:
    """Prints the request if it is a PUT, and leaves the answer to the store."""
    if request.method == "PUT":
        token = "with" if "x-amz-rdma-token" in request.headers else "without"
        print(
            f"PUT /bucket/{request.key} {token} a token, "
            f"{len(request.body)} bytes",
            flush=True)


def stop(server: fake_s3.FakeS3) -> None:
    """Ends the program. This is for a signal handler.

    An exception, such as that of sys.exit(), could come up in a place where
    Python ignores it.
    """
    print("\n".join(server.failures), flush=True)
    os._exit(1 if server.failures else 0)


def main() -> None:
    server = fake_s3.FakeS3(sys.argv[1])
    server.hook = log_upload
    signal.signal(signal.SIGTERM, lambda *_: stop(server))
    print("listening on", server.server_port, flush=True)
    server.serve_forever()


if __name__ == "__main__":
    main()

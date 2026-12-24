#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#
# Test a release archive on a host with a ConnectX NIC, against a bucket with S3 over RDMA.
#   packaging/test-on-nic.sh verbs3-<version>-linux-x86_64.tar.gz s3://bucket/prefix/
# `check` and `bench` run in a clean container, where no NVIDIA library exists. The correctness tests run on
# the host, because they need the aws command. Set AWS_PROFILE and AWS_ENDPOINT_URL first.
set -uo pipefail
DOCKER=${DOCKER:-docker}
ARCHIVE=$(realpath "$1") PREFIX=${2%/}
HERE=$(cd "$(dirname "$0")/.." && pwd)
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
sha256sum "$ARCHIVE"
tar -xzf "$ARCHIVE" -C "$TMP" --strip-components=1
FAILED=0

printf 'FROM rockylinux/rockylinux:9\nRUN printf "minrate=200k\\ntimeout=10\\n" >> /etc/dnf/dnf.conf\nRUN dnf install -y rdma-core libibverbs && dnf clean all\n' |
    $DOCKER build -q -t verbs3-nic-test - > /dev/null || exit 1
clean() {
    $DOCKER run --rm --network host --device /dev/infiniband --ulimit memlock=-1 -v "$TMP:/v:ro" \
        -v "$HOME/.aws:/root/.aws:ro" -e AWS_PROFILE -e AWS_ENDPOINT_URL -e AWS_REGION verbs3-nic-test "$@"
}
echo "== NVIDIA libraries in the container"
clean bash -c '! find / -xdev \( -iname "*cuobj*" -o -iname "libcufile*" -o -iname "libcuda*" \) | grep .' &&
    echo "none" || FAILED=1
echo "== check"; clean /v/verbs3 check "$PREFIX/check/" || FAILED=1
echo "== bench"; clean /v/verbs3 bench "$PREFIX/bench/" --compare || FAILED=1

echo "== correctness tests"
for g in sizes sync interrupt errors retries tls bench; do
    ( "$HERE/tests/store.sh" "$TMP/verbs3" "$PREFIX/$g" "$TMP" $g > "$TMP/$g.log" 2>&1; echo $? > "$TMP/$g.rc" ) &
done
wait
for g in sizes sync interrupt errors retries tls bench; do
    tail -n 1 "$TMP/$g.log"
    [ "$(cat "$TMP/$g.rc")" = 0 ] || { FAILED=1; cat "$TMP/$g.log"; }
done
[ $FAILED = 0 ] && echo "ALL PASSED" || echo "FAILED"
exit $FAILED

#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#
# Test a release archive on a host with a ConnectX NIC, against a bucket with S3 over RDMA.
#   packaging/test-on-nic.sh verbs3-<version>-linux-x86_64.tar.gz s3://bucket/prefix/
# `check` and `bench` run in a clean container, where no NVIDIA library exists. The correctness tests run on
# the host, because they need the aws command. Set AWS_PROFILE and AWS_ENDPOINT_URL first.
# After Ctrl-C the correctness tests still delete their objects, which can take some seconds.
set -uo pipefail
DOCKER=${DOCKER:-docker}
[ $# = 2 ] || { echo "usage: packaging/test-on-nic.sh <archive> s3://bucket/prefix/" >&2; exit 2; }
ARCHIVE=$(realpath "$1") && [ -f "$ARCHIVE" ] || exit 2
PREFIX=${2%/}
STORE_GROUPS=(sizes sync interrupt errors retries notoken tls bench)
HERE=$(cd "$(dirname "$0")/.." && pwd)
FAILED=0
PIDS=() # the correctness tests that nobody waited for yet, with the indexes of STORE_GROUPS

wait_for_groups() {
    local i log
    for i in "${!PIDS[@]}"; do
        log=$TMP/${STORE_GROUPS[i]}.log
        if wait "${PIDS[i]}"; then grep '^warning:' "$log"; tail -n 1 "$log"; else FAILED=1; cat "$log"; fi
        unset "PIDS[i]"
    done
}

# A child of this shell has these handlers too, until its program starts. There they must not do anything.
clean_up() { [ $BASHPID != $$ ] || rm -rf "$TMP"; }

stop() {
    [ $BASHPID = $$ ] || exit 130
    trap '' INT TERM
    echo "stopped, waiting until the test objects are deleted"
    local running
    while running=$(jobs -pr); [ -n "$running" ]; do
        # shellcheck disable=SC2086 # one word for each process
        kill -TERM $running 2> /dev/null # again and again, because one that has only just started can miss it
        sleep 0.2
    done
    wait_for_groups
    echo "FAILED"
    exit 130
}

TMP=$(mktemp -d) || exit 2
trap clean_up EXIT
trap stop INT TERM
sha256sum "$ARCHIVE"
tar -xzf "$ARCHIVE" -C "$TMP" --strip-components=1 || exit 2

printf 'FROM rockylinux/rockylinux:9\nRUN printf "minrate=200k\\ntimeout=10\\n" >> /etc/dnf/dnf.conf\nRUN dnf install -y rdma-core libibverbs && dnf clean all\n' |
    $DOCKER build -q -t verbs3-nic-test - > /dev/null || exit 1
clean() {
    $DOCKER run --rm --network host --device /dev/infiniband --ulimit memlock=-1 -v "$TMP:/v:ro" \
        -v "$HOME/.aws:/root/.aws:ro" -e AWS_PROFILE -e AWS_ENDPOINT_URL -e AWS_REGION verbs3-nic-test "$@"
}
echo "== NVIDIA libraries in the container"
clean bash -c 'found=$(find / -xdev \( -iname "*cuobj*" -o -iname "libcufile*" -o -iname "libcuda*" \)) || exit 2
    echo "${found:-none}"; [ -z "$found" ]' || FAILED=1
echo "== check"; clean /v/verbs3 check "$PREFIX/check/" || FAILED=1
echo "== bench"; clean /v/verbs3 bench "$PREFIX/bench/" --compare || FAILED=1

echo "== correctness tests"
for g in "${STORE_GROUPS[@]}"; do
    "$HERE/tests/store.sh" "$TMP/verbs3" "$PREFIX/$g" "$TMP" "$g" > "$TMP/$g.log" 2>&1 &
    PIDS+=($!)
done
wait_for_groups
if [ $FAILED = 0 ]; then echo "ALL PASSED"; else echo "FAILED"; fi
exit $FAILED

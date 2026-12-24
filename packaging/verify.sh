#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#
# Check a release archive in clean containers: what it depends on, that it starts, and what it says when
# the RDMA packages are missing. Needs no NIC.   packaging/verify.sh dist/verbs3-*.tar.gz
set -uo pipefail
DOCKER=${DOCKER:-docker}
ARCHIVE=$(realpath "$1")
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
tar -xzf "$ARCHIVE" -C "$TMP" --strip-components=1
FAILED=0
check() { local what=$1; shift; if "$@"; then echo "ok    $what"; else echo "FAIL  $what"; FAILED=1; fi; }

for f in verbs3 README.md LICENSE THIRD_PARTY_NOTICES; do check "contains $f" [ -s "$TMP/$f" ]; done
NEEDED=$(readelf -d "$TMP/verbs3" | sed -n 's/.*NEEDED.*\[\(.*\)\]/\1/p' | sort | tr '\n' ' ')
echo "      needs: $NEEDED"
check "needs nothing but glibc" [ -z "$(tr ' ' '\n' <<< "$NEEDED" | grep -vE '^(lib(c|m|dl|rt|pthread|resolv)\.so\.[0-9]+|ld-linux-x86-64\.so\.2|)$')" ]
check "no trace of cuObject, cuFile or CUDA" [ "$(strings "$TMP/verbs3" | grep -ciE 'cuobj|cufile|libcuda|/cuda')" = 0 ]
GLIBC=$(readelf --version-info "$TMP/verbs3" | grep -o 'GLIBC_[0-9.]*' | sort -V | tail -n 1)
check "runs with glibc 2.28 (needs $GLIBC)" [ "$(printf '%s\nGLIBC_2.28\n' "$GLIBC" | sort -V | tail -n 1)" = GLIBC_2.28 ]

# try <image> <install command, as our error message gives it>: run in the background, output to a file
try() {
    local image=$1 install=$2
    IMAGES+=("$image")
    $DOCKER run --rm -v "$TMP:/v:ro" "$image" bash -c '
        export AWS_ACCESS_KEY_ID=x AWS_SECRET_ACCESS_KEY=x AWS_ENDPOINT_URL=http://127.0.0.1:1
        /v/verbs3 --version || echo "NOT STARTED"
        echo "== without the RDMA packages"; /v/verbs3 check s3://b/ --nics 127.0.0.1 2>&1
        [ -e /etc/dnf/dnf.conf ] && printf "minrate=200k\ntimeout=10\n" >> /etc/dnf/dnf.conf # skip stalled mirrors
        ('"$install"') > /tmp/log 2>&1 || { echo "INSTALL FAILED"; tail -n 5 /tmp/log; }
        echo "== with the RDMA packages"; /v/verbs3 --version > /dev/null || echo "NOT STARTED"
        for l in libibverbs.so.1 libmlx5.so.1; do ldconfig -p | grep -q "$l" || echo "MISSING $l"; done
        /v/verbs3 check s3://b/ --nics 127.0.0.1 2>&1' > "$TMP/$(tr ':/' '--' <<< "$image").log" 2>&1 < /dev/null &
}
IMAGES=()
try rockylinux/rockylinux:8 "dnf install -y rdma-core libibverbs"
try rockylinux/rockylinux:9 "dnf install -y rdma-core libibverbs"
try ubuntu:22.04 "apt-get update && apt-get install -y ibverbs-providers"
try ubuntu:24.04 "apt-get update && apt-get install -y ibverbs-providers"
wait
for image in "${IMAGES[@]}"; do
    LOG=$TMP/$(tr ':/' '--' <<< "$image").log
    check "$image: starts" bash -c 'grep -q "^verbs3 [0-9]" "$1" && ! grep -qE "NOT STARTED|loading shared" "$1"' _ "$LOG"
    check "$image: says what to install without the RDMA packages" bash -c \
        'sed "/== with the/,\$d" "$1" | grep -q "RDMA libraries are not installed"' _ "$LOG"
    check "$image: with those packages it finds the libraries" bash -c \
        '! grep -qE "INSTALL FAILED|MISSING" "$1" && ! sed "1,/== with the/d" "$1" | grep -q "not installed"' _ "$LOG"
    [ -n "${VERBOSE:-}" ] && sed 's/^/          /' "$LOG"
done
[ $FAILED = 0 ] && echo "ALL PASSED" || echo "FAILED"
exit $FAILED

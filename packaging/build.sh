#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#
# Build the release archive in a container. Writes dist/verbs3-<version>-linux-x86_64.tar.gz and
# dist/SHA256SUMS. Needs docker (or set DOCKER=podman) on x86_64 Linux, and network access.
set -euo pipefail
cd "$(dirname "$0")/.."
DOCKER=${DOCKER:-docker}
VERSION=$(sed -n 's/^project(verbs3 VERSION \([0-9.]*\).*/\1/p' CMakeLists.txt)
NAME=verbs3-$VERSION-linux-x86_64
IMAGE=verbs3-build

$DOCKER build -t $IMAGE packaging
rm -rf dist && mkdir dist
$DOCKER run --rm -v "$PWD:/src:ro" -v "$PWD/dist:/dist" $IMAGE bash -c '
    set -euo pipefail
    source /opt/rh/gcc-toolset-14/enable
    cmake -S /src -B /build -DSTATIC_DEPS=/opt/static
    cmake --build /build -j"$(nproc)"
    ctest --test-dir /build --no-tests=error --output-on-failure
    mkdir -p "/tmp/$1"
    objcopy --only-keep-debug /build/verbs3 "/tmp/$1.debug"
    strip -o "/tmp/$1/verbs3" /build/verbs3
    cp /src/README.md /src/LICENSE /src/THIRD_PARTY_NOTICES "/tmp/$1/"
    tar -C /tmp --owner=0 --group=0 --numeric-owner -czf "/dist/$1.tar.gz" "$1"
    cd /dist && sha256sum "$1.tar.gz" > SHA256SUMS
    chown -R "$2" /dist' build "$NAME" "$(id -u):$(id -g)"
cat dist/SHA256SUMS

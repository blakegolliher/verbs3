#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#
# Builds the release archive in a container. Writes SHA256SUMS and
# verbs3-<version>-linux-x86_64.tar.gz into the directory dist.
#
# Usage: packaging/build.sh
#
# Needs docker (or set DOCKER=podman) on x86_64 Linux, and network access.
#
# Exit code:
#   0  The archive is there, and its tests passed.
#   2  The command line is wrong.
#   Any other: that of the command that failed.

set -euo pipefail
if (($# != 0)); then
  echo "usage: packaging/build.sh" >&2
  exit 2
fi
cd "$(dirname "$0")/.."

readonly DOCKER="${DOCKER:-docker}"
readonly IMAGE=verbs3-build
VERSION="$(sed -n 's/^project(verbs3 VERSION \([0-9.]*\).*/\1/p' \
  CMakeLists.txt)"
readonly VERSION
if [[ -z "${VERSION}" ]]; then
  echo "build.sh: CMakeLists.txt has no version" >&2
  exit 1
fi

# Runs in the container. Its arguments are the name of the archive, and who
# shall own the result.
# shellcheck disable=SC2016
readonly BUILD='
  set -euo pipefail
  source /opt/rh/gcc-toolset-14/enable
  cmake -S /src -B /build -DSTATIC_DEPS=/opt/static
  cmake --build /build -j"$(nproc)"
  ctest --test-dir /build --no-tests=error --output-on-failure
  mkdir -p "/tmp/$1"
  strip -o "/tmp/$1/verbs3" /build/verbs3
  cp /src/README.md /src/LICENSE /src/THIRD_PARTY_NOTICES "/tmp/$1/"
  tar -C /tmp --owner=0 --group=0 --numeric-owner -czf "/dist/$1.tar.gz" "$1"
  cd /dist
  sha256sum "$1.tar.gz" > SHA256SUMS
  chown -R "$2" /dist
'

"${DOCKER}" build -t "${IMAGE}" packaging
rm -rf dist
mkdir dist
"${DOCKER}" run --rm -v "${PWD}:/src:ro" -v "${PWD}/dist:/dist" "${IMAGE}" \
  bash -c "${BUILD}" build "verbs3-${VERSION}-linux-x86_64" "$(id -u):$(id -g)"
cat dist/SHA256SUMS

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
# All files in the archive get the time of the last commit.
#
# Exit code:
#   0  The archive is there, and its tests passed.
#   Any other: it is not. A message says why.

set -euo pipefail
if (($# != 0)); then
  echo "usage: packaging/build.sh" >&2
  exit 2
fi
cd "$(dirname "$0")/.."

readonly DOCKER="${DOCKER:-docker}"
readonly IMAGE=verbs3-build
# Without git, for example in the source archive of a release, there is no commit.
TIME="$(git log -1 --format=%ct 2> /dev/null || stat -c %Y CMakeLists.txt)"
readonly TIME
VERSION="$(sed -n 's/^project(verbs3 VERSION \([0-9.]*\).*/\1/p' \
  CMakeLists.txt)"
readonly VERSION
if [[ -z "${VERSION}" ]]; then
  echo "build.sh: CMakeLists.txt has no version" >&2
  exit 1
fi

# Runs in the container. Its arguments are the name of the archive, who shall own
# the result, and the time of its files. The only test that may skip a part is
# memory_limits_test, if the container may not enter a user namespace.
# shellcheck disable=SC2016
readonly BUILD='
  set -euo pipefail
  source /opt/rh/gcc-toolset-14/enable
  rpm -q gcc-toolset-14-gcc-c++ gcc-toolset-14-libstdc++-devel
  cmake -S /src -B /build -DSTATIC_DEPS=/opt/static
  cmake --build /build -j"$(nproc)"
  ctest --test-dir /build --no-tests=error --output-on-failure \
    | tee /tmp/ctest.log
  if grep "\*\*\*Skipped" /tmp/ctest.log | grep -v " memory_limits_test "; then
    echo "these tests did not run"
    exit 1
  fi
  mkdir -p "/tmp/$1"
  strip -o "/tmp/$1/verbs3" /build/verbs3
  cp /src/README.md /src/LICENSE /src/THIRD_PARTY_NOTICES "/tmp/$1/"
  tar -C /tmp --owner=0 --group=0 --numeric-owner --mode=u=rwX,go=rX \
    --sort=name --mtime="@$3" -c "$1" | gzip -n > "/dist/$1.tar.gz"
  cd /dist
  sha256sum "$1.tar.gz" > SHA256SUMS
  chown -R "$2" /dist
'

"${DOCKER}" build -t "${IMAGE}" packaging
rm -rf dist
mkdir dist
"${DOCKER}" run --rm -v "${PWD}:/src:ro" -v "${PWD}/dist:/dist" "${IMAGE}" \
  bash -c "${BUILD}" build "verbs3-${VERSION}-linux-x86_64" \
  "$(id -u):$(id -g)" "${TIME}"
cat dist/SHA256SUMS

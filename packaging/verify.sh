#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#
# Check a release archive: that it matches the SHA256SUMS next to it, what it depends on, and in clean containers,
# that it starts, and what it says when the RDMA packages are missing. Needs no NIC.
#   packaging/verify.sh dist/verbs3-*.tar.gz
#
# Exit code: 0 only if every check ran and passed. VERBOSE=1 shows the output of the containers.
set -uo pipefail
DOCKER=${DOCKER:-docker}

die() { echo "verify.sh: $*" >&2; exit 2; }
[ $# = 1 ] || die "usage: packaging/verify.sh <archive>"
for tool in "$DOCKER" tar readelf strings realpath sha256sum; do command -v "$tool" > /dev/null || die "the command '$tool' is missing"; done
ARCHIVE=$(realpath "$1") && [ -f "$ARCHIVE" ] || die "no such file: $1"
# Before anything looks into it. build.sh writes one line, and it has to be the one for this file.
[[ "$(cd "$(dirname "$ARCHIVE")" && sha256sum "$(basename "$ARCHIVE")")" == "$(< "$(dirname "$ARCHIVE")/SHA256SUMS")" ]] ||
    die "$ARCHIVE doesn't match SHA256SUMS in the same directory"
TMP=$(mktemp -d) || die "can't create a temporary directory"
trap 'rm -rf "$TMP"' EXIT
tar -xzf "$ARCHIVE" -C "$TMP" --strip-components=1 || die "can't unpack $ARCHIVE"

FAILED=0
check() { local what=$1; shift; if "$@"; then echo "ok    $what"; else echo "FAIL  $what"; FAILED=1; fi; }

# ---- the binary itself ------------------------------------------------------------------------------------------

for f in verbs3 README.md LICENSE THIRD_PARTY_NOTICES; do check "contains $f" [ -s "$TMP/$f" ]; done

NEEDED=$(readelf -d "$TMP/verbs3" | sed -n 's/.*NEEDED.*\[\(.*\)\]/\1/p') || die "readelf can't read the binary"
echo "      needs: $(tr '\n' ' ' <<< "$NEEDED")"
only_glibc() { grep -q '^libc\.so\.6$' <<< "$1" && ! grep -vqE '^(lib(c|m|dl|rt|pthread|resolv)\.so\.[0-9]+|ld-linux-x86-64\.so\.2)$' <<< "$1"; }
check "needs nothing but glibc" only_glibc "$NEEDED"

strings "$TMP/verbs3" > "$TMP/strings.txt" || die "strings can't read the binary"
no_nvidia_code() { [ -s "$1" ] && ! grep -qiE 'cuobj|cufile|libcuda|/cuda' "$1"; }
check "no trace of cuObject, cuFile or CUDA" no_nvidia_code "$TMP/strings.txt"

GLIBC=$(readelf --version-info "$TMP/verbs3" | grep -o 'GLIBC_[0-9.]*' | sort -V | tail -n 1)
at_most_228() { [ -n "$1" ] && [ "$(printf '%s\nGLIBC_2.28\n' "$1" | sort -V | tail -n 1)" = GLIBC_2.28 ]; }
check "runs with glibc 2.28 (needs ${GLIBC:-unknown})" at_most_228 "$GLIBC"

# ---- in clean containers ----------------------------------------------------------------------------------------

# Runs in every container with the install command that our own error message gives. There is no NIC, so "check" has to
# fail, but only with the expected message. The last line proves that nothing was left out.
DONE="== every check passed"
IN_CONTAINER='
    set -u
    die() { echo "CHECK FAILED: $*"; exit 1; }
    check_fails_with() {
        local output code
        output=$(/v/verbs3 check s3://b/ --nics 127.0.0.1 2>&1); code=$?
        echo "$output"
        [ $code = 1 ] || die "verbs3 check ended with $code instead of 1"
        grep -qF "$1" <<< "$output" || die "verbs3 check did not say: $1"
    }
    export AWS_ACCESS_KEY_ID=x AWS_SECRET_ACCESS_KEY=x AWS_ENDPOINT_URL=http://127.0.0.1:1
    /v/verbs3 --version || die "verbs3 does not start"
    echo "== without the RDMA packages"
    check_fails_with "the RDMA libraries are not installed"
    [ ! -e /etc/dnf/dnf.conf ] || printf "minrate=200k\ntimeout=10\n" >> /etc/dnf/dnf.conf # skip stalled mirrors
    (eval "$1") > /tmp/install.log 2>&1 || { tail -n 5 /tmp/install.log; die "could not install the RDMA packages"; }
    for library in libibverbs.so.1 libmlx5.so.1; do
        ldconfig -p | grep -q "$library" || die "$library is missing after the installation"
    done
    echo "== with the RDMA packages"
    check_fails_with "is not an RDMA NIC with a RoCE v2 address"
    echo "$2"'
IMAGES=() PIDS=()
log_of() { echo "$TMP/$(tr ':/' '--' <<< "$1").log"; }
start() { # <image> <install command>
    "$DOCKER" run --rm -v "$TMP:/v:ro" "$1" bash -c "$IN_CONTAINER" _ "$2" "$DONE" > "$(log_of "$1")" 2>&1 < /dev/null &
    IMAGES+=("$1") PIDS+=($!)
}
start rockylinux/rockylinux:8 "dnf install -y rdma-core libibverbs"
start rockylinux/rockylinux:9 "dnf install -y rdma-core libibverbs"
start ubuntu:22.04 "apt-get update && apt-get install -y ibverbs-providers"
start ubuntu:24.04 "apt-get update && apt-get install -y ibverbs-providers"

finished() { [ "$1" = 0 ] && [ "$(tail -n 1 "$2")" = "$DONE" ]; }
for i in "${!IMAGES[@]}"; do
    wait "${PIDS[$i]}"; code=$?
    log=$(log_of "${IMAGES[$i]}")
    check "${IMAGES[$i]}: starts, says what to install, and finds the installed libraries" finished $code "$log"
    if [ -n "${VERBOSE:-}" ] || ! finished $code "$log"; then
        sed 's/^/          /' "$log"; echo "          (exit code $code)"
    fi
done
if [ $FAILED = 0 ]; then echo "ALL PASSED"; else echo "FAILED"; fi
exit $FAILED

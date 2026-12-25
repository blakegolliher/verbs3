#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#
# Check for everything that building verbs3 from source needs. Prints what is missing and installs it only
# with --install. The release binary needs none of this, only the RDMA packages.
set -u
INSTALL=0
case "${1:-}" in
    --install) INSTALL=1 ;;
    "") ;;
    *) echo "usage: $0 [--install]"; exit 2 ;;
esac
[ "$(uname -s)" = Linux ] || { echo "verbs3 runs on Linux only."; exit 1; }

PKGS=()
if command -v dnf > /dev/null; then
    have() { rpm -q --whatprovides "$1" > /dev/null 2>&1; }
    INSTALL_CMD="dnf install -y"
    BASE=(gcc-c++ cmake make python3 libcurl-devel openssl-devel rdma-core-devel)
elif command -v apt-get > /dev/null; then
    have() { dpkg-query -W -f='${Status}' "$1" 2> /dev/null | grep -q 'ok installed'; }
    INSTALL_CMD="apt-get install -y"
    BASE=(g++ cmake make python3 libcurl4-openssl-dev libssl-dev libibverbs-dev ibverbs-providers)
else
    echo "Neither dnf nor apt-get found. Install by hand: a C++20 compiler, cmake 3.20+, python3 with"
    echo "botocore, and the development packages of libcurl, OpenSSL and libibverbs."
    exit 1
fi

for p in "${BASE[@]}"; do
    if have "$p"; then echo "ok       $p"; else echo "MISSING  $p"; PKGS+=("$p"); fi
done
TEST_PKGS=()
if python3 -c 'import botocore' 2> /dev/null; then echo "ok       botocore"; else
    echo "MISSING  python3-botocore (only the tests need it)"; TEST_PKGS=(python3-botocore)
fi

echo
LIMIT=$(ulimit -l)
[ "$LIMIT" = unlimited ] && echo "ok       locked memory: unlimited" ||
    echo "WARNING  locked memory is limited to $LIMIT KiB (ulimit -l). RDMA buffers must fit in it."
FOUND=0
for p in /sys/class/infiniband/*/ports/*; do
    [ -e "$p/state" ] && grep -q ACTIVE "$p/state" || continue
    FOUND=1
    echo "ok       RDMA port $(basename "$(dirname "$(dirname "$p")")")/$(basename "$p"): $(cat "$p/rate")"
done
[ $FOUND = 1 ] || echo "WARNING  no active RDMA port found"

echo
MISSING=$((${#PKGS[@]} + ${#TEST_PKGS[@]}))
[ $MISSING -gt 0 ] || { echo "All packages are installed."; exit 0; }
[ "$(id -u)" = 0 ] || INSTALL_CMD="sudo $INSTALL_CMD"
if [ $INSTALL = 0 ]; then
    echo "To install what is missing, run: $0 --install"
    echo "It runs:"
fi
install_() {
    [ $# -gt 0 ] || return 0
    echo "$INSTALL_CMD $*"
    [ $INSTALL = 0 ] || $INSTALL_CMD "$@"
}
install_ "${PKGS[@]}" || exit 1
# On its own, because not every repository has it
install_ "${TEST_PKGS[@]}" || { echo "Only the tests need python3-botocore. Another way to get it: pip install botocore"; exit 1; }
[ $INSTALL = 1 ]

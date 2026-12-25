#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#
# Formats the C++ code. With --check, only says what would change, and fails if there is anything.
set -euo pipefail
cd "$(dirname "$0")/.."
VERSION=$(sed -n 's/^# For clang-format \([0-9.]*[0-9]\)\..*/\1/p' .clang-format)
if ! grep -qF "version $VERSION" <<< "$(clang-format --version)"; then
    echo "this needs clang-format $VERSION, for example: pip install clang-format==$VERSION" >&2
    exit 1
fi
case ${1:-} in
    "") options=(-i) ;;
    --check) options=(--dry-run -Werror) ;;
    *) echo "usage: scripts/format.sh [--check]" >&2; exit 1 ;;
esac
find src tests -name '*.cc' -o -name '*.h' | sort | xargs clang-format "${options[@]}"

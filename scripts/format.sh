#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#
# Formats the C++, Python and shell code in the style of Google. Needs the
# programs in scripts/requirements.txt.
#
# Usage: scripts/format.sh [--check]
#
# With --check, it only shows what would change, and fails if there is anything.

set -euo pipefail
cd "$(dirname "$0")/.."

# 1 as soon as a file isn't formatted.
failed=0

# Fails unless clang-format has the version that this code is formatted with.
check_version() {
  local version
  version="$(sed -n 's/^clang-format==//p' scripts/requirements.txt)"
  if [[ "$(clang-format --version)" != *"version ${version}"* ]]; then
    echo "this needs clang-format ${version}:" \
      "pip install -r scripts/requirements.txt" >&2
    exit 1
  fi
}

main() {
  local -a clang_format=(clang-format -i)
  local -a yapf=(yapf -i)
  local -a shfmt=(shfmt -w)
  case "${1:-}" in
    "") ;;
    --check)
      clang_format=(clang-format --dry-run -Werror)
      yapf=(yapf -d)
      shfmt=(shfmt -d)
      ;;
    *)
      echo "usage: scripts/format.sh [--check]" >&2
      exit 1
      ;;
  esac
  check_version
  "${clang_format[@]}" src/*.{cc,h} tests/*.cc tests/*/*.{cc,h} || failed=1
  "${yapf[@]}" tests/*.py tests/cli/*.py || failed=1
  "${shfmt[@]}" --indent 2 --case-indent --binary-next-line --space-redirects \
    packaging/*.sh scripts/*.sh tests/*.sh || failed=1
  exit "${failed}"
}

main "$@"

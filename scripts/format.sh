#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#
# Formats the C++, Python and shell code in the style of Google. Needs the
# programs in scripts/requirements.txt.
#
# Usage: scripts/format.sh [--check]
#
# With --check, it only shows what would change.
#
# Exit code:
#   0  Every file is formatted.
#   1  A file isn't (only with --check), or could not be read.
#   2  The command line is wrong, or a program has the wrong version.

set -uo pipefail

readonly CODE=(packaging scripts src tests)

die() {
  echo "format.sh: $*" >&2
  exit 2
}

# Ends the script unless a program has the right version. Others format a few
# places differently.
# Arguments:
#   The name of the program, and what it has to print for --version.
check_version() {
  local version
  version="$("$1" --version 2>&1)"
  [[ "${version}" == *"$2"* ]] \
    || die "this needs $2, and not: ${version}" \
      "(pip install -r scripts/requirements.txt)"
}

# Finds the files whose names match one of these patterns.
# Globals:
#   CODE
# Arguments:
#   The patterns, such as '*.cc'.
# Outputs:
#   Writes the names to stdout, with a null byte after each one.
find_files() {
  local pattern
  for pattern in "$@"; do
    find "${CODE[@]}" -type f -name "${pattern}" -print0
  done
}

# Formats or checks all files.
# Arguments:
#   Those of the script.
main() {
  local -a clang_format=(clang-format -i)
  local -a yapf=(yapf -i)
  local -a shfmt=(shfmt -w)
  case "$*" in
    "") ;;
    --check)
      clang_format=(clang-format --dry-run -Werror)
      yapf=(yapf -d)
      shfmt=(shfmt -d)
      ;;
    *) die "usage: scripts/format.sh [--check]" ;;
  esac
  cd "$(dirname "$0")/.." || die "can't enter the directory of the repository"
  # These are the versions that scripts/requirements.txt installs.
  check_version clang-format "clang-format version 22.1.8"
  check_version yapf "yapf 0.43.0"
  check_version shfmt "v3.15.0"

  local failed=0
  find_files '*.cc' '*.h' | xargs -0 "${clang_format[@]}" || failed=1
  find_files '*.py' | xargs -0 "${yapf[@]}" || failed=1
  find_files '*.sh' \
    | xargs -0 "${shfmt[@]}" --indent 2 --case-indent --binary-next-line \
      --space-redirects || failed=1
  exit "${failed}"
}

main "$@"

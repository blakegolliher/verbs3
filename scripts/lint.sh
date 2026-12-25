#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#
# Checks the code against the style guides of Google, as far as programs can do
# that, and looks for common bugs. scripts/format.sh takes care of the layout.
# Needs the programs in scripts/requirements.txt.
#
# Usage: scripts/lint.sh [build directory]
#
# cmake must have run in the build directory, which is "build" by default.

set -euo pipefail
cd "$(dirname "$0")/.."

readonly HEADERS=(src/*.h tests/*/*.h)
readonly SOURCES=(src/*.cc tests/*.cc tests/*/*.cc)

# 1 as soon as a check fails.
failed=0

# Passes the lines of stdin to a command, one at a time, in as many processes as
# there are CPUs.
for_each() {
  xargs -P "$(getconf _NPROCESSORS_ONLN)" -n 1 "$@"
}

# Checks that a header has the guard VERBS3_<path>_H_. The path is the one that
# other files include it with.
check_guard() {
  local guard
  guard="$(tr 'a-z/.' 'A-Z__' <<< "VERBS3_${1#src/}_")"
  if ! grep -qx "#ifndef ${guard}" "$1" \
    || ! grep -qx "#define ${guard}" "$1" \
    || [[ "$(tail -n 1 "$1")" != "#endif  // ${guard}" ]]; then
    echo "$1: the header guard isn't ${guard}"
    failed=1
  fi
}

main() {
  local build="${1:-build}"
  if [[ ! -f "${build}/compile_commands.json" ]]; then
    echo "there is no ${build}/compile_commands.json, so run cmake first" >&2
    exit 1
  fi

  local header
  for header in "${HEADERS[@]}"; do
    check_guard "${header}"
  done
  cpplint --quiet "${HEADERS[@]}" "${SOURCES[@]}" || failed=1
  printf '%s\n' "${SOURCES[@]}" \
    | for_each clang-tidy --quiet -p "${build}" || failed=1
  # As files of their own, because some checks look only at the main file.
  printf '%s\n' "${HEADERS[@]}" \
    | for_each sh -c 'exec clang-tidy --quiet "$1" -- \
        -x c++ -std=c++20 -Isrc -Itests' _ || failed=1
  shellcheck packaging/*.sh scripts/*.sh tests/*.sh || failed=1
  exit "${failed}"
}

main "$@"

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
# cmake must have run in the build directory. Its name is relative to the
# repository, and "build" by default.
#
# Exit code:
#   0  Nothing was found.
#   1  Something was.
#   2  The checks could not run.

set -uo pipefail

readonly CODE=(packaging scripts src tests)
readonly NEEDED_TOOLS=(cpplint clang-tidy pylint mypy shellcheck)

# 1 as soon as a check fails.
failed=0

die() {
  echo "lint.sh: $*" >&2
  exit 2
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

# Runs a command for each file, in as many processes as there are CPUs.
# Arguments:
#   The command. The name of the file comes behind it.
# Inputs:
#   Reads what find_files writes from stdin.
# Returns:
#   0 if the command succeeded for every file.
for_each() {
  xargs -0 -P "$(getconf _NPROCESSORS_ONLN)" -n 1 "$@"
}

# Checks that a header has the guard VERBS3_<path>_H_. The path is the one in
# the repository, without src/.
# Globals:
#   failed: set to 1 if the guard is another one
# Arguments:
#   The name of the header.
# Outputs:
#   Writes what is wrong to stdout.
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

# Checks the C++ code.
# Globals:
#   failed: set to 1 if anything was found
# Arguments:
#   The build directory.
# Outputs:
#   Writes the findings to stdout and stderr.
check_cpp() {
  local header
  while IFS= read -r -d '' header; do
    check_guard "${header}"
  done < <(find_files '*.h')
  find_files '*.h' '*.cc' | xargs -0 cpplint --quiet || failed=1
  find_files '*.cc' | for_each clang-tidy --quiet -p "$1" || failed=1
  # As files of their own, because some checks look only at the main file.
  find_files '*.h' \
    | for_each sh -c 'exec clang-tidy --quiet "$1" -- \
        -x c++ -std=c++20 -Isrc -Itests' _ || failed=1
}

# Checks the Python and shell code.
# Globals:
#   failed: set to 1 if anything was found
# Outputs:
#   Writes the findings to stdout and stderr.
check_scripts() {
  find_files '*.py' | xargs -0 pylint || failed=1
  find_files '*.py' | xargs -0 mypy || failed=1
  find_files '*.sh' | xargs -0 shellcheck || failed=1
}

# Runs all checks.
# Globals:
#   NEEDED_TOOLS, failed
# Arguments:
#   Those of the script.
main() {
  (($# <= 1)) || die "usage: scripts/lint.sh [build directory]"
  cd "$(dirname "$0")/.." || die "can't enter the directory of the repository"
  local -r build="${1:-build}"
  [[ -f "${build}/compile_commands.json" ]] \
    || die "there is no ${build}/compile_commands.json, so run cmake first"
  local tool
  for tool in "${NEEDED_TOOLS[@]}"; do
    command -v "${tool}" > /dev/null \
      || die "the command '${tool}' is missing, see scripts/requirements.txt"
  done
  check_cpp "${build}"
  check_scripts
  exit "${failed}"
}

main "$@"

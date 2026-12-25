#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#
# Looks for everything that building verbs3 from source needs, and prints what
# is missing. The release binary needs none of this, only the RDMA packages.
#
# Usage: scripts/setup.sh [--install]
#
# Installs what is missing only with --install.
#
# Exit code:
#   0  Nothing is missing any more.
#   1  Something is, or it is too old.
#   2  The command line is wrong, or this script doesn't know the system.

set -uo pipefail

# The packages that are missing: those for the build, and those for the tests.
missing=()
missing_for_tests=()

die() {
  echo "setup.sh: $*" >&2
  exit 2
}

# Looks for a package on this system.
# Globals:
#   PACKAGE_MANAGER
# Arguments:
#   The name of the package.
# Returns:
#   0 if it is installed.
is_installed() {
  if [[ "${PACKAGE_MANAGER}" == dnf ]]; then
    rpm -q --whatprovides "$1" > /dev/null 2>&1
  else
    [[ "$(dpkg-query -W -f='${Status}' "$1" 2> /dev/null)" == *"ok installed" ]]
  fi
}

# Finds out what the packages are called here.
# Globals:
#   PACKAGE_MANAGER: set to dnf or apt-get
#   PACKAGES: set to the names
choose_packages() {
  if command -v dnf > /dev/null; then
    readonly PACKAGE_MANAGER=dnf
    readonly PACKAGES=(gcc-c++ cmake make python3 libcurl-devel openssl-devel
      rdma-core-devel)
  elif command -v apt-get > /dev/null; then
    readonly PACKAGE_MANAGER=apt-get
    readonly PACKAGES=(g++ cmake make python3 libcurl4-openssl-dev libssl-dev
      libibverbs-dev ibverbs-providers)
  else
    die "neither dnf nor apt-get found. Install by hand: a C++20 compiler," \
      "cmake 3.20+, python3 with botocore, and the development packages of" \
      "libcurl, OpenSSL and libibverbs."
  fi
}

# Looks for everything that the build and the tests need.
# Globals:
#   PACKAGES
#   missing, missing_for_tests: set to what isn't installed
# Outputs:
#   Writes the result for each package to stdout.
check_packages() {
  local package
  for package in "${PACKAGES[@]}"; do
    if is_installed "${package}"; then
      echo "ok       ${package}"
    else
      echo "MISSING  ${package}"
      missing+=("${package}")
    fi
  done
  if python3 -c 'import botocore' 2> /dev/null; then
    echo "ok       botocore"
  else
    echo "MISSING  python3-botocore (only the tests need it)"
    missing_for_tests=(python3-botocore)
  fi
}

# Checks the versions of the compiler and of cmake. The packages of an older
# system can be there, and still not be enough.
# Outputs:
#   Writes the result for each program to stdout.
# Returns:
#   0 if both are new enough.
check_versions() {
  local code=0
  local name needed version
  while read -r name needed version; do
    if [[ "$(printf '%s\n' "${needed}" "${version}" | sort -V \
      | head -n 1)" == "${needed}" ]]; then
      echo "ok       ${name} ${version}"
    else
      echo "TOO OLD  ${name} ${version}, verbs3 needs ${needed}"
      code=1
    fi
  done << EOF
g++ 11 $(g++ -dumpfullversion -dumpversion)
cmake 3.20 $(cmake --version | sed -n 's/^cmake version //p')
EOF
  return "${code}"
}

# Shows what RDMA needs at run time. It is no error if that is missing, because
# verbs3 can be built on another computer.
# Outputs:
#   Writes what it finds to stdout.
check_rdma() {
  local limit
  limit="$(ulimit -l)"
  if [[ "${limit}" == unlimited ]]; then
    echo "ok       locked memory: unlimited"
  else
    echo "WARNING  locked memory is limited to ${limit} KiB (ulimit -l). RDMA" \
      "buffers must fit in it."
  fi

  local found=0
  local port device
  for port in /sys/class/infiniband/*/ports/*; do
    if grep -qs ACTIVE "${port}/state"; then
      found=1
      device="$(basename "$(dirname "$(dirname "${port}")")")"
      echo "ok       RDMA port ${device}/$(basename "${port}"):" \
        "$(cat "${port}/rate")"
    fi
  done
  ((found)) || echo "WARNING  no active RDMA port found"
}

# Prints the command that installs these packages, and runs it if the user wants
# that.
# Globals:
#   INSTALL
#   PACKAGE_MANAGER
# Arguments:
#   The packages. If there are none, nothing happens.
# Outputs:
#   Writes the command to stdout.
# Returns:
#   The exit code of the command, or 0 if it didn't run.
install_packages() {
  (($# > 0)) || return 0
  local -a command=("${PACKAGE_MANAGER}" install -y "$@")
  [[ "$(id -u)" == 0 ]] || command=(sudo "${command[@]}")
  echo "${command[*]}"
  ((! INSTALL)) || "${command[@]}"
}

# Checks everything, and installs what is missing if the user wants that.
# Globals:
#   missing, missing_for_tests
#   INSTALL: set to 1 or 0
# Arguments:
#   Those of the script.
main() {
  case "$*" in
    --install) readonly INSTALL=1 ;;
    "") readonly INSTALL=0 ;;
    *) die "usage: scripts/setup.sh [--install]" ;;
  esac
  [[ "$(uname -s)" == Linux ]] || die "verbs3 runs on Linux only"

  choose_packages
  check_packages
  echo
  check_rdma
  echo
  if ((${#missing[@]} + ${#missing_for_tests[@]} == 0)); then
    check_versions || exit 1
    echo "All packages are installed."
    exit 0
  fi

  if ((! INSTALL)); then
    echo "To install what is missing, run: scripts/setup.sh --install"
    echo "It runs:"
  fi
  install_packages "${missing[@]}" || exit 1
  # This is a command of its own, because not every repository has the package.
  if ! install_packages "${missing_for_tests[@]}"; then
    echo "Only the tests need python3-botocore. Another way to get it:" \
      "pip install botocore" >&2
    exit 1
  fi
  ((INSTALL)) && check_versions
}

main "$@"

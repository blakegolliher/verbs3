#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#
# Checks a release archive: that it matches the SHA256SUMS next to it, what the
# binary depends on, and in clean containers, that it starts, and what it says
# when the RDMA packages are missing. Needs docker (or set DOCKER=podman), but
# no NIC.
#
# Usage: packaging/verify.sh dist/verbs3-*.tar.gz
#
# VERBOSE=1 shows the output of the containers.
#
# Exit code:
#   0  Every check ran and passed.
#   1  Something failed.
#   2  The checks could not run.
#   130  Ctrl-C or SIGTERM ended them. The containers end by themselves soon.

set -uo pipefail

readonly DOCKER="${DOCKER:-docker}"
readonly INDENT='          '
readonly EVERYTHING_PASSED='== every check passed'

# Runs in every container. Its arguments are the command that our own error
# message gives for the installation, and what to print at the end, which proves
# that nothing was left out. There is no NIC, so "check" has to fail, but only
# with the expected message.
# shellcheck disable=SC2016
readonly CHECK_IN_CONTAINER='
  set -u

  die() {
    echo "CHECK FAILED: $*"
    exit 1
  }

  check_fails_with() {
    local output code
    output="$(/v/verbs3 check s3://b/ --nics 127.0.0.1 2>&1)"
    code=$?
    echo "${output}"
    ((code == 1)) || die "verbs3 check ended with ${code} instead of 1"
    grep -qF "$1" <<< "${output}" || die "verbs3 check did not say: $1"
  }

  export AWS_ACCESS_KEY_ID=x AWS_SECRET_ACCESS_KEY=x
  export AWS_ENDPOINT_URL=http://127.0.0.1:1
  /v/verbs3 --version || die "verbs3 does not start"
  echo "== without the RDMA packages"
  check_fails_with "the RDMA libraries are not installed"

  if [[ -e /etc/dnf/dnf.conf ]]; then
    # Skips mirrors that have stalled.
    printf "minrate=200k\ntimeout=10\n" >> /etc/dnf/dnf.conf
  fi
  if ! bash -c "$1" > /tmp/install.log 2>&1; then
    tail -n 5 /tmp/install.log
    die "could not install the RDMA packages"
  fi
  for library in libibverbs.so.1 libmlx5.so.1; do
    ldconfig -p | grep -q "${library}" \
      || die "${library} is missing after the installation"
  done
  echo "== with the RDMA packages"
  check_fails_with "is not an RDMA NIC with a RoCE v2 address"
  echo "$2"
'

# The containers, and the process of each.
images=()
pids=()
# 1 as soon as a check fails.
failed=0

die() {
  echo "verify.sh: $*" >&2
  exit 2
}

# Runs a command, which has to succeed.
# Globals:
#   failed: set to 1 if it doesn't
# Arguments:
#   What its success proves.
#   The command.
# Outputs:
#   Writes the result to stdout.
check() {
  local -r what="$1"
  shift
  if "$@"; then
    echo "ok    ${what}"
  else
    echo "FAIL  ${what}"
    failed=1
  fi
}

# Checks that SHA256SUMS in the directory of the archive is what build.sh writes
# for it: one line, for this file.
# Globals:
#   ARCHIVE
# Returns:
#   0 if it is.
matches_checksum() {
  local directory line
  directory="$(dirname "${ARCHIVE}")"
  line="$(cd "${directory}" && sha256sum "$(basename "${ARCHIVE}")")" || return
  [[ -f "${directory}/SHA256SUMS"
    && "${line}" == "$(< "${directory}/SHA256SUMS")" ]]
}

# Reads the command line, and unpacks the archive. Ends the script if it isn't
# the one that build.sh made.
# Globals:
#   DOCKER
#   ARCHIVE: set to the path of the archive
#   FILES: set to a new directory with what is in it
# Arguments:
#   Those of the script.
unpack() {
  (($# == 1)) || die "usage: packaging/verify.sh <archive>"
  local tool
  for tool in "${DOCKER}" tar readelf strings realpath sha256sum; do
    command -v "${tool}" > /dev/null || die "the command '${tool}' is missing"
  done
  ARCHIVE="$(realpath "$1")" && [[ -f "${ARCHIVE}" ]] || die "no such file: $1"
  readonly ARCHIVE
  # This comes before anything looks into the archive.
  matches_checksum \
    || die "${ARCHIVE} doesn't match SHA256SUMS in the same directory"
  FILES="$(mktemp -d)" || die "can't create a temporary directory"
  readonly FILES
  trap 'rm -rf "${FILES}"' EXIT
  trap 'exit 130' INT TERM
  tar -xzf "${ARCHIVE}" -C "${FILES}" --strip-components=1 \
    || die "can't unpack ${ARCHIVE}"
}

# ---- The binary itself ------------------------------------------------------

is_not_empty() {
  [[ -s "$1" ]]
}

# Checks that a program needs no library but those of glibc.
# Arguments:
#   The names of the libraries, one on each line.
# Returns:
#   0 if that is so.
only_glibc() {
  local part='lib(c|m|dl|rt|pthread|resolv)\.so\.[0-9]+'
  grep -q '^libc\.so\.6$' <<< "$1" \
    && ! grep -qvE "^(${part}|ld-linux-x86-64\.so\.2)\$" <<< "$1"
}

# Checks that a program has nothing of NVIDIA's libraries.
# Arguments:
#   A file with all texts in the program.
# Returns:
#   0 if there are texts, and none is of these libraries.
no_nvidia_code() {
  [[ -s "$1" ]] && ! grep -qiE 'cuobj|cufile|libcuda|/cuda' "$1"
}

# Checks that a version isn't newer than glibc 2.28.
# Arguments:
#   The version, such as GLIBC_2.17.
# Returns:
#   0 if that is so.
at_most_glibc_2_28() {
  local newer
  newer="$(printf '%s\nGLIBC_2.28\n' "$1" | sort -V | tail -n 1)"
  [[ -n "$1" && "${newer}" == GLIBC_2.28 ]]
}

# Checks what is in the archive.
# Globals:
#   FILES
# Outputs:
#   Writes the results to stdout.
check_files() {
  local name
  for name in verbs3 README.md LICENSE THIRD_PARTY_NOTICES; do
    check "contains ${name}" is_not_empty "${FILES}/${name}"
  done

  local needed
  needed="$(readelf -d "${FILES}/verbs3" \
    | sed -n 's/.*NEEDED.*\[\(.*\)\]/\1/p')" \
    || die "readelf can't read the binary"
  echo "      needs: $(tr '\n' ' ' <<< "${needed}")"
  check "needs nothing but glibc" only_glibc "${needed}"

  strings "${FILES}/verbs3" > "${FILES}/strings.txt" \
    || die "strings can't read the binary"
  check "no trace of cuObject, cuFile or CUDA" \
    no_nvidia_code "${FILES}/strings.txt"

  local version
  version="$(readelf --version-info "${FILES}/verbs3" \
    | grep -o 'GLIBC_[0-9.]*' | sort -V | tail -n 1)"
  check "runs with glibc 2.28 (needs ${version:-unknown})" \
    at_most_glibc_2_28 "${version}"
}

# ---- In clean containers ----------------------------------------------------

# Chooses the file for the output of a container.
# Globals:
#   FILES
# Arguments:
#   The image.
# Outputs:
#   Writes the path to stdout.
log_of() {
  echo "${FILES}/$(tr ':/' '--' <<< "$1").log"
}

# Starts a container in the background.
# Globals:
#   DOCKER, FILES, CHECK_IN_CONTAINER, EVERYTHING_PASSED
#   images, pids: get one more element
# Arguments:
#   The image.
#   The command that installs the RDMA packages.
start() {
  "${DOCKER}" run --rm -v "${FILES}:/v:ro" "$1" \
    bash -c "${CHECK_IN_CONTAINER}" _ "$2" "${EVERYTHING_PASSED}" \
    > "$(log_of "$1")" 2>&1 < /dev/null &
  images+=("$1")
  pids+=($!)
}

# Checks that a container ran to the end.
# Globals:
#   EVERYTHING_PASSED
# Arguments:
#   Its exit code.
#   The file with its output.
# Returns:
#   0 if it did.
has_passed() {
  (($1 == 0)) && [[ "$(tail -n 1 "$2")" == "${EVERYTHING_PASSED}" ]]
}

# Checks the program in clean containers, all at the same time.
# Globals:
#   INDENT, VERBOSE, images, pids
# Outputs:
#   Writes the results to stdout, and the output of the containers that
#     failed.
check_containers() {
  start rockylinux/rockylinux:8 "dnf install -y rdma-core libibverbs"
  start rockylinux/rockylinux:9 "dnf install -y rdma-core libibverbs"
  start ubuntu:22.04 "apt-get update && apt-get install -y ibverbs-providers"
  start ubuntu:24.04 "apt-get update && apt-get install -y ibverbs-providers"

  local i code log
  local -r proof="starts, says what to install, and finds it then"
  for i in "${!images[@]}"; do
    wait "${pids[i]}"
    code=$?
    log="$(log_of "${images[i]}")"
    check "${images[i]}: ${proof}" has_passed "${code}" "${log}"
    if [[ -n "${VERBOSE:-}" ]] || ! has_passed "${code}" "${log}"; then
      sed "s/^/${INDENT}/" "${log}"
      echo "${INDENT}(exit code ${code})"
    fi
  done
}

# Checks the archive, and prints the verdict.
# Globals:
#   failed
# Arguments:
#   Those of the script.
main() {
  unpack "$@"
  check_files
  check_containers
  if ((failed)); then
    echo "FAILED"
  else
    echo "ALL PASSED"
  fi
  exit "${failed}"
}

main "$@"

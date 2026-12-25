#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#
# Tests a release archive on a host with a ConnectX NIC, against a bucket with
# S3 over RDMA.
#
# Usage: packaging/test_on_nic.sh verbs3-<version>-linux-x86_64.tar.gz
#            s3://bucket/prefix/
#
# "verbs3 check" and "verbs3 bench" run in a clean container, where no NVIDIA
# library exists. The correctness tests run on the host, because they need the
# aws command. Needs AWS_PROFILE and AWS_ENDPOINT_URL, docker (or set
# DOCKER=podman), and 10 GiB of space in the directory for temporary files,
# which is /tmp unless TMPDIR names another one. After Ctrl-C, the correctness
# tests still delete their objects, which can take some seconds.
#
# Exit code:
#   0    Everything ran and passed.
#   1    Something failed.
#   2    The tests could not run.
#   130  Ctrl-C or SIGTERM ended them.

set -uo pipefail

readonly DOCKER="${DOCKER:-docker}"
readonly IMAGE=verbs3-nic-test
readonly STORE_GROUPS=(sizes sync interrupt errors retries notoken tls bench)
HERE="$(cd "$(dirname "$0")/.." && pwd)"
readonly HERE

# What is in the container. The options of dnf skip mirrors that have stalled.
readonly DOCKERFILE='
FROM rockylinux/rockylinux:9
RUN printf "minrate=200k\ntimeout=10\n" >> /etc/dnf/dnf.conf
RUN dnf install -y rdma-core libibverbs && dnf clean all
'
# Lists the libraries of NVIDIA in the container, and fails if there are any.
# shellcheck disable=SC2016
readonly FIND_LIBRARIES='
  found="$(find / -xdev \
    \( -iname "*cuobj*" -o -iname "libcufile*" -o -iname "libcuda*" \))" \
    || exit 2
  echo "${found:-none}"
  [[ -z "${found}" ]]
'

# 1 as soon as anything fails.
failed=0
# What Ctrl-C passes on to the groups. Until then, `kill -s 0` only tells
# whether a process still runs.
stop_signal=0

die() {
  echo "test_on_nic.sh: $*" >&2
  exit 2
}

# Reads the command line, and unpacks the archive.
# Globals:
#   ARCHIVE: set to the path of the archive
#   PREFIX: set to the place for the objects
#   FILES: set to a new directory with what is in the archive
# Arguments:
#   Those of the script.
# Outputs:
#   Writes the checksum of the archive to stdout.
unpack() {
  (($# == 2)) \
    || die "usage: packaging/test_on_nic.sh <archive> s3://bucket/prefix/"
  ARCHIVE="$(realpath "$1")" && [[ -f "${ARCHIVE}" ]] || die "no such file: $1"
  readonly ARCHIVE
  readonly PREFIX="${2%/}"
  FILES="$(mktemp -d)" || die "can't create a temporary directory"
  readonly FILES
  trap 'rm -rf "${FILES}"' EXIT
  trap 'echo "FAILED"; exit 130' INT TERM
  sha256sum "${ARCHIVE}"
  tar -xzf "${ARCHIVE}" -C "${FILES}" --strip-components=1 \
    || die "can't unpack ${ARCHIVE}"
}

# Runs a command in a clean container that can use the NICs.
# Globals:
#   AWS_PROFILE, AWS_ENDPOINT_URL, AWS_REGION
#   DOCKER, FILES, IMAGE
# Arguments:
#   The command.
# Returns:
#   The exit code of the command.
run_in_container() {
  "${DOCKER}" run --rm --network host --device /dev/infiniband \
    --ulimit memlock=-1 -v "${FILES}:/v:ro" -v "${HOME}/.aws:/root/.aws:ro" \
    -e AWS_PROFILE -e AWS_ENDPOINT_URL -e AWS_REGION "${IMAGE}" "$@"
}

# Tests the program where no library of NVIDIA exists.
# Globals:
#   DOCKER, DOCKERFILE, FIND_LIBRARIES, IMAGE, PREFIX
#   failed: set to 1 if anything fails
# Outputs:
#   Writes the output of the program to stdout.
test_in_container() {
  "${DOCKER}" build -q -t "${IMAGE}" - <<< "${DOCKERFILE}" > /dev/null \
    || die "can't build the container"
  echo "== NVIDIA libraries in the container"
  run_in_container bash -c "${FIND_LIBRARIES}" || failed=1
  echo "== check"
  run_in_container /v/verbs3 check "${PREFIX}/check/" || failed=1
  echo "== bench"
  run_in_container /v/verbs3 bench "${PREFIX}/bench/" --compare || failed=1
}

# Runs all groups of tests/store.sh at the same time, and waits for all of them,
# also after Ctrl-C.
# Globals:
#   FILES, HERE, PREFIX, STORE_GROUPS
#   failed: set to 1 if a group fails
#   stop_signal: set after Ctrl-C
# Outputs:
#   Writes the last line of each group to stdout, and all of its output if it
#     fails.
test_on_host() {
  echo "== correctness tests"
  # From here on, a signal only sets a variable, and nothing happens at an exit.
  # A group that is just starting is still a copy of this shell and would run
  # its handlers, too. And inside of a handler, bash can lose track of its
  # children.
  trap - EXIT
  trap 'stop_signal=TERM
    echo "stopped, waiting until the test objects are deleted"' INT TERM
  local group
  # Those that still run, with the indexes of STORE_GROUPS.
  local -a pids=()
  for group in "${STORE_GROUPS[@]}"; do
    "${HERE}/tests/store.sh" "${FILES}/verbs3" "${PREFIX}/${group}" \
      "${FILES}" "${group}" > "${FILES}/${group}.log" 2>&1 &
    pids+=($!)
  done

  local i log
  while ((${#pids[@]} != 0)); do
    sleep 0.2
    for i in "${!pids[@]}"; do
      # This also repeats the signal, because a group can miss it while it is
      # starting.
      kill -s "${stop_signal}" "${pids[i]}" 2> /dev/null && continue
      log="${FILES}/${STORE_GROUPS[i]}.log"
      if wait "${pids[i]}"; then
        grep '^warning:' "${log}"
        tail -n 1 "${log}"
      else
        failed=1
        cat "${log}"
      fi
      unset "pids[i]"
    done
  done
  rm -rf "${FILES}"
}

main() {
  unpack "$@"
  test_in_container
  test_on_host
  if [[ "${stop_signal}" != 0 ]]; then
    echo "FAILED"
    exit 130
  fi
  if ((failed)); then
    echo "FAILED"
  else
    echo "ALL PASSED"
  fi
  exit "${failed}"
}

main "$@"

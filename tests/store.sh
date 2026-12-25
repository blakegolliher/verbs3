#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#
# Tests verbs3 against a real object store with S3 over RDMA.
#
# Usage: tests/store.sh <verbs3 binary> s3://bucket/prefix <scratch dir>
#            <group>...
#
# The groups are independent of each other and can run at the same time:
#   sizes      Files of critical sizes and odd names, in every direction.
#   big        10 GiB. Needs 30 GiB in the scratch directory.
#   sync       A directory with 5000 files and everything that is special.
#   interrupt  Ctrl-C during uploads and downloads. Needs 6 GiB.
#   errors     Wrong hosts, names, options and credentials.
#   retries    A proxy that drops, cuts and refuses requests. Needs 2 GiB.
#   notoken    A server that ignores the RDMA token.
#   tls        HTTPS, with a trusted certificate or --insecure.
#   bench      The benchmark, and Ctrl-C while it runs.
#
# Every run uses a new prefix below the given one, and deletes it at the end.
# The bucket must not keep old versions. Needs AWS_PROFILE (or the other AWS_*
# variables), the aws command, and http://<host>[:<port>] of one server in
# AWS_ENDPOINT_URL. For the group tls, the same host has HTTPS at port 443.
#
# Exit code:
#   0    Every check of every group ran and passed, and nothing is left.
#   1    Something failed.
#   2    The tests could not run.
#   130  Ctrl-C or SIGTERM ended them.

set -uo pipefail

readonly ALL_GROUPS=(sizes big sync interrupt errors retries notoken tls bench)
readonly NEEDED_TOOLS=(
  aws openssl python3 cmp diff find split ip getent setsid timeout
)
# Comes before every verbs3, because one that hangs has to be a failure. Without
# --foreground, Ctrl-C wouldn't reach it. A signal for timeout goes on to verbs3.
readonly TIME_LIMIT=(timeout --foreground --kill-after=60 900)
readonly INDENT='          '
readonly MIB=$((1 << 20))
readonly GIB=$((1 << 30))

HERE="$(cd "$(dirname "$0")" && pwd)"
readonly HERE

# The group that runs now, and its directory, which has the output of verbs3 in
# the file "out".
group=""
dir=""
# The background program of start_server, if one runs, and its port.
server_pid=""
server_port=""
# The background program of start_verbs3. The other two are set by interrupt.
verbs3_pid=""
exit_code=0
seconds=0
# The groups in which a check passed, and the number of checks that failed.
passed_groups=()
failures=0
# 1 as soon as all groups have run.
completed=0

# ---- Before anything is written ---------------------------------------------

die() {
  echo "store.sh: $*" >&2
  exit 2
}

# Reads the command line. Ends the script if it makes no sense.
# Globals:
#   ALL_GROUPS
#   VERBS3, PARENT, SCRATCH, SELECTED: set to what the user asked for
# Arguments:
#   Those of the script.
parse_arguments() {
  (($# >= 4)) \
    || die "usage: tests/store.sh <verbs3 binary> s3://bucket/prefix" \
      "<scratch dir> <group>...   groups: ${ALL_GROUPS[*]}"
  readonly VERBS3="$1"
  readonly PARENT="${2%/}"
  readonly SCRATCH="$3"
  shift 3
  readonly SELECTED=("$@")

  local name
  for name in "${SELECTED[@]}"; do
    [[ " ${ALL_GROUPS[*]} " == *" ${name} "* ]] \
      || die "there is no group '${name}', only: ${ALL_GROUPS[*]}"
  done
  [[ -x "${VERBS3}" ]] || die "not a program: ${VERBS3}"
  [[ "${PARENT}" == s3://?*/?* ]] || die "not a prefix in a bucket: ${PARENT}"
}

# Ends the script if a command or a variable is missing.
# Globals:
#   NEEDED_TOOLS, AWS_ENDPOINT_URL
#   AWS_ENDPOINT_URL_S3: set to the same
#   HOST: set to the name or address of the server
check_environment() {
  local tool
  for tool in "${NEEDED_TOOLS[@]}"; do
    command -v "${tool}" > /dev/null || die "the command '${tool}' is missing"
  done
  [[ "${AWS_ENDPOINT_URL:-}" =~ ^http://([^/:,]+)(:[0-9]+)?$ ]] \
    || die "set AWS_ENDPOINT_URL to http://<host>[:<port>]"
  readonly HOST="${BASH_REMATCH[1]}"
  # verbs3 prefers this one, and must use the same server as the aws command.
  export AWS_ENDPOINT_URL_S3="${AWS_ENDPOINT_URL}"
}

# Chooses a new prefix for the objects of this run.
# Globals:
#   PARENT
#   BASE: set to the prefix, with s3:// and the bucket
#   BUCKET, PREFIX: set to its two parts
choose_prefix() {
  local random
  random="$(od -An -N4 -tx4 /dev/urandom | tr -d ' ')"
  BASE="${PARENT}/run-$(date +%s)-$$-${random}"
  BUCKET="${BASE#s3://}"
  BUCKET="${BUCKET%%/*}"
  PREFIX="${BASE#s3://"${BUCKET}"/}"
  readonly BASE BUCKET PREFIX
}

# Runs the aws command with the endpoint of the user.
# Globals:
#   AWS_ENDPOINT_URL
# Arguments:
#   Those of the aws command.
run_aws() {
  aws --endpoint-url "${AWS_ENDPOINT_URL}" "$@"
}

# Counts the objects of this run.
# Globals:
#   BUCKET, PREFIX
# Arguments:
#   What their names start with, or nothing for all of them.
# Outputs:
#   Writes the number to stdout, or nothing if the store doesn't answer.
count_objects() {
  run_aws s3api list-objects-v2 --bucket "${BUCKET}" \
    --prefix "${PREFIX}/$1" --query KeyCount --no-paginate --output text
}

# Counts the multipart uploads of this run that are neither complete nor
# aborted.
# Globals:
#   BUCKET, PREFIX
# Arguments:
#   What the names of their objects start with, or nothing for all of them.
# Outputs:
#   Writes the number to stdout, or nothing if the store doesn't answer.
count_uploads() {
  # The backquotes belong to the query.
  # shellcheck disable=SC2016
  run_aws s3api list-multipart-uploads --bucket "${BUCKET}" \
    --prefix "${PREFIX}/$1" --query 'length(Uploads || `[]`)' --output text
}

# Counts the versions that this run left, with the markers of deleted objects.
# Globals:
#   BUCKET, PREFIX
# Outputs:
#   Writes the number to stdout, or nothing if the store doesn't answer.
count_versions() {
  run_aws s3api list-object-versions --bucket "${BUCKET}" \
    --prefix "${PREFIX}/" --no-paginate \
    --query 'length([Versions, DeleteMarkers][])' --output text
}

# Makes sure that nothing can be left behind unnoticed, or else ends the script.
# Globals:
#   BUCKET, BASE
#   VERSIONING: set to "None" if the bucket has no versioning, or to "unknown"
check_bucket() {
  local status
  status="$(run_aws s3api get-bucket-versioning --bucket "${BUCKET}" \
    --query Status --output text)" || status=""
  case "${status}" in
    None) readonly VERSIONING=None ;;
    Enabled | Suspended)
      die "versioning of the bucket is ${status}, so deleting the test" \
        "objects would leave versions or markers behind"
      ;;
    *)
      # Whatever this is, it doesn't say that there is no versioning.
      readonly VERSIONING=unknown
      echo "warning: can't find out whether the bucket keeps old versions of" \
        "objects, so the versions are counted at the end" >&2
      [[ "$(count_versions)" == 0 ]] \
        || die "can't list them either, so it would stay unknown whether the" \
          "tests leave any behind"
      ;;
  esac
  [[ "$(count_objects "")" == 0 ]] \
    || die "can't list ${BASE}/, or it isn't empty"
}

# ---- The end, whatever happens ----------------------------------------------

# Stops all background programs. The server is the last one, because the others
# can need it to abort their uploads.
# Globals:
#   server_pid
stop_jobs() {
  local pid
  for pid in $(jobs -p); do
    if [[ "${pid}" != "${server_pid}" ]]; then
      # It can have ended already.
      {
        kill "${pid}"
        wait "${pid}"
      } 2> /dev/null
    fi
  done
  [[ -z "${server_pid}" ]] || stop_server
}

# Deletes everything that this run has stored.
# Globals:
#   BASE, VERSIONING
# Returns:
#   0 if nothing is left, and 1 if something is or if that is impossible to
#     say.
delete_objects() {
  run_aws s3 rm --recursive --only-show-errors "${BASE}/" \
    && [[ "$(count_objects "")" == 0 && "$(count_uploads "")" == 0 ]] \
    && [[ "${VERSIONING}" != unknown || "$(count_versions)" == 0 ]]
}

# Cleans up, says how the run ended, and exits. Every exit leads to here.
# Globals:
#   SELECTED, WORK, BASE, passed_groups, failures, completed
finish() {
  local code=$?
  # A child has this handler too, until its program starts.
  [[ "${BASHPID}" == "$$" ]] || exit "${code}"
  trap - EXIT
  trap '' INT TERM

  stop_jobs
  local -a problems=()
  delete_objects || problems+=("something may be left below ${BASE}/")
  local name
  for name in "${SELECTED[@]}"; do
    [[ " ${passed_groups[*]} " == *" ${name} "* ]] \
      || problems+=("no check passed in the group ${name}")
  done
  ((completed)) || problems+=("the tests did not run to the end")
  if ((${#problems[@]} != 0)); then
    printf '  FAIL  %s\n' "${problems[@]}"
  fi
  if ((code == 0 && ${#problems[@]} + failures != 0)); then
    code=1
  fi
  rm -rf "${WORK}"
  if ((code == 0)); then
    echo "PASSED: ${SELECTED[*]}"
  else
    echo "FAILED: ${SELECTED[*]}"
  fi
  exit "${code}"
}

# Creates the directory for everything local, and makes sure that it and all
# objects get deleted again.
# Globals:
#   SCRATCH
#   WORK: set to the directory
start_work() {
  WORK="$(mktemp -d "${SCRATCH}/verbs3-store-XXXXXX")" \
    || die "can't create a directory in ${SCRATCH}"
  readonly WORK
  trap finish EXIT
  # A second signal must not end the cleanup.
  trap 'trap "" INT TERM; exit 130' INT TERM
}

# ---- Tools for the tests ----------------------------------------------------

# Returns whether two texts are the same.
equals() {
  [[ "$1" == "$2" ]]
}

# Returns whether the first number isn't greater than the second one.
at_most() {
  (($1 <= $2))
}

# Records a check that passed. Must not run in a subshell, because then the
# result would be lost. The same goes for fail and everything that calls them.
# Globals:
#   group
#   passed_groups: gets one more element
# Arguments:
#   What it proves.
pass() {
  echo "  ok    $1"
  passed_groups+=("${group}")
}

# Records a check that failed, and shows the end of what verbs3 printed.
# Globals:
#   dir, INDENT
#   failures: one more
# Arguments:
#   What the check would prove.
fail() {
  echo "  FAIL  $1"
  failures=$((failures + 1))
  if [[ -f "${dir}/out" ]]; then
    tail -n 5 "${dir}/out" | sed "s/^/${INDENT}/"
  fi
}

# Runs a command, which has to succeed.
# Arguments:
#   What that proves.
#   The command and its arguments.
check() {
  local what="$1"
  shift
  if "$@"; then
    pass "${what}"
  else
    fail "${what}"
  fi
}

# Runs verbs3. Its output goes to a file.
# Globals:
#   VERBS3, TIME_LIMIT, dir
# Arguments:
#   Those of verbs3.
# Returns:
#   The exit code of verbs3, or 124 if it took too long.
run_verbs3() {
  "${TIME_LIMIT[@]}" "${VERBS3}" "$@" > "${dir}/out" 2>&1
}

# Runs verbs3 in the background. Its output goes to a file. It is in a session
# of its own, so that a Ctrl-C for the script doesn't reach it. Otherwise the
# signal of stop_jobs would be the second one, which ends it without a cleanup.
# Globals:
#   VERBS3, TIME_LIMIT, dir
#   verbs3_pid: set to its process
# Arguments:
#   Those of verbs3.
start_verbs3() {
  setsid "${TIME_LIMIT[@]}" "${VERBS3}" "$@" > "${dir}/out" 2>&1 &
  verbs3_pid=$!
}

# Presses Ctrl-C while the program of start_verbs3 runs, and waits for its end.
# Globals:
#   verbs3_pid
#   exit_code: set to that of the program
#   seconds: set to how long its end took
interrupt() {
  local start="${SECONDS}"
  kill -INT "${verbs3_pid}"
  wait "${verbs3_pid}"
  exit_code=$?
  seconds=$((SECONDS - start))
}

# Shows some of what verbs3 printed.
# Globals:
#   dir, INDENT
# Arguments:
#   An extended regular expression that matches the lines.
# Outputs:
#   Writes the lines to stdout.
show() {
  grep -E "$1" "${dir}/out" | sed "s/^/${INDENT}/"
}

# Runs verbs3, which has to say why it fails, and to end with exit code 1. A
# crash is something else.
# Globals:
#   dir
# Arguments:
#   A part of the message.
#   What fails.
#   The arguments of verbs3.
check_failure() {
  local text="$1"
  local what="$2"
  shift 2
  run_verbs3 "$@"
  local code=$?
  if ((code == 0)); then
    fail "${what}: should have failed"
  elif ((code != 1)); then
    fail "${what}: exit code ${code} instead of 1"
  elif grep -qF -- "${text}" "${dir}/out"; then
    pass "${what}: $(grep '^verbs3:' "${dir}/out" | head -n 1 | cut -c1-170)"
  else
    fail "${what}"
  fi
}

# Creates a file with random content.
# Arguments:
#   The size in bytes.
#   The path.
create_file() {
  # openssl fails as soon as head has enough, so its status says nothing.
  openssl enc -aes-128-ctr -pass "pass:${RANDOM}${RANDOM}" -nosalt \
    -in /dev/zero 2> /dev/null | head -c "$1" > "$2"
  (($(wc -c < "$2") == $1)) || die "could not create a test file with $1 bytes"
}

# Uploads a file, downloads it again and compares.
# Globals:
#   BASE, dir
# Arguments:
#   The file.
#   The key, below the prefix of this run. The transports get appended, because
#     with the object of an earlier upload, one that stores nothing would pass.
#   The transport of the upload.
#   The transport of the download.
#   More options of verbs3.
# Returns:
#   0 if both succeeded and the data is the same.
round_trip() {
  local file="$1"
  local url="${BASE}/$2-$3-$4"
  local up="$3"
  local down="$4"
  shift 4
  rm -f "${dir}/back"
  run_verbs3 cp "${file}" "${url}" --transport "${up}" "$@" \
    && run_verbs3 cp "${url}" "${dir}/back" --transport "${down}" "$@" \
    && cmp -s "${file}" "${dir}/back"
}

# Runs a helper in the background, and returns when it says "listening on
# <port>".
# Globals:
#   server_pid: set to its process
#   server_port: set to the port
# Arguments:
#   A file for its output.
#   The command and its arguments.
start_server() {
  local log="$1"
  shift
  # Like verbs3, it has to go on after Ctrl-C.
  setsid "$@" > "${log}" 2>&1 &
  server_pid=$!
  local i
  for ((i = 0; i < 100; ++i)); do
    server_port="$(sed -n 's/^listening on \([0-9]*\)$/\1/p' "${log}")"
    [[ -z "${server_port}" ]] || return 0
    sleep 0.1
  done
  die "this did not start: $*: $(tail -n 3 "${log}")"
}

# Ends the helper of start_server.
# Globals:
#   server_pid
# Returns:
#   The exit code of the helper.
stop_server() {
  local pid="${server_pid}"
  server_pid=""
  kill "${pid}"
  wait "${pid}"
}

# Repeats a command until it succeeds, for up to 30 seconds. On a busy machine,
# everything can take a while.
# Arguments:
#   The command and its arguments.
# Returns:
#   0 if it succeeded.
wait_for() {
  local i
  for ((i = 0; i < 300; ++i)); do
    "$@" && return 0
    sleep 0.1
  done
  return 1
}

# Finds the local address that leads to the endpoint. verbs3 picks the NIC with
# this address if a server listens on it.
# Globals:
#   HOST
# Outputs:
#   Writes the address to stdout.
rdma_ip() {
  local server_ip
  server_ip="$(getent ahostsv4 "${HOST}" | awk 'NR == 1 { print $1 }')"
  ip -4 -o route get "${server_ip}" | sed 's/.* src \([^ ]*\).*/\1/'
}

# ---- The groups -------------------------------------------------------------

# Copies files whose sizes are around those of a page and of a part.
# Globals:
#   MIB, dir
test_sizes() {
  local part=$((5 * MIB))
  local size
  for size in 0 1 4095 4096 4097 $((part - 1)) "${part}" $((part + 1)) \
    $((3 * part + 17)); do
    create_file "${size}" "${dir}/f"
    check "${size} bytes, up RDMA, down RDMA" \
      round_trip "${dir}/f" "sizes/${size}" rdma rdma --part-size 5M
    check "${size} bytes, up RDMA, down TCP" \
      round_trip "${dir}/f" "sizes/${size}" rdma tcp --part-size 5M
    check "${size} bytes, up TCP, down RDMA" \
      round_trip "${dir}/f" "sizes/${size}" tcp rdma --part-size 5M
  done
  create_file $((16 * MIB)) "${dir}/f"
  check "odd key name" \
    round_trip "${dir}/f" 'odd/a b+c&d=e%20f?g#h/ü-日本/~x' rdma rdma
  check "odd key name, multipart" \
    round_trip "${dir}/f" 'odd/ü b+c&d=e%20f?g#h' rdma rdma --part-size 5M
}

# Copies one large file.
# Globals:
#   GIB, BASE, dir
test_big() {
  create_file $((10 * GIB)) "${dir}/f"
  check "10 GiB up over RDMA" run_verbs3 cp "${dir}/f" "${BASE}/big/f"
  show Uploaded
  check "10 GiB down over RDMA" run_verbs3 cp "${BASE}/big/f" "${dir}/rdma"
  show Downloaded
  check "10 GiB down over TCP" \
    run_verbs3 cp "${BASE}/big/f" "${dir}/tcp" --transport tcp
  show Downloaded
  check "  the RDMA download is identical" cmp "${dir}/f" "${dir}/rdma"
  check "  the TCP download is identical" cmp "${dir}/f" "${dir}/tcp"
}

# Creates a directory with everything that a sync can meet.
# Globals:
#   dir
# Arguments:
#   The path of the directory.
create_tree() {
  local tree="$1"
  mkdir -p "${tree}/deep/er/and/deeper" "${tree}/with space" \
    "${tree}/ünï-日本" "${tree}/many" "${tree}/empty-dir" \
    || die "can't write to ${dir}"
  create_file 7340033 "${tree}/deep/er/and/deeper/seven.bin"
  create_file 40000000 "${tree}/big one.bin"
  create_file 100 "${tree}/with space/a file & more.txt"
  create_file 5000 "${tree}/ünï-日本/データ+1.txt"
  : > "${tree}/empty file"
  create_file $((5000 * 4096)) "${dir}/pool"
  split -a 4 -b 4096 "${dir}/pool" "${tree}/many/f" \
    || die "can't write to ${dir}"
  (($(find "${tree}/many" -type f | wc -l) == 5000)) \
    || die "could not create 5000 test files"
  ln -s "big one.bin" "${tree}/link"
}

# Copies a directory, and then what has changed in it.
# Globals:
#   BASE, dir
test_sync() {
  local tree="${dir}/tree"
  create_tree "${tree}"
  # verbs3 compares whole seconds, and uploads again when in doubt.
  sleep 2
  check "sync a tree of $(find "${tree}" -type f | wc -l) files" \
    run_verbs3 sync "${tree}" "${BASE}/tree/"
  show 'Uploaded|Verified|Skipped'
  check "the symlink is reported" grep -q 'link (symlink)' "${dir}/out"
  check "the empty directory is reported" \
    grep -q 'empty-dir (empty directory)' "${dir}/out"

  # With a client that has nothing in common with verbs3.
  run_aws s3 cp --recursive --only-show-errors "${BASE}/tree/" \
    "${dir}/tree.back"
  rm "${tree}/link"
  rmdir "${tree}/empty-dir"
  check "all files identical when fetched with the AWS CLI" \
    diff -r "${tree}" "${dir}/tree.back"

  sleep 1
  create_file 4096 "${tree}/many/faaaa"
  check "--skip-unchanged" \
    run_verbs3 sync "${tree}" "${BASE}/tree/" --skip-unchanged
  check "--skip-unchanged uploads only the changed file" \
    grep -q 'in 1 file ' "${dir}/out"
  check "  and the new content is there" \
    is_stored "${tree}/many/faaaa" "${BASE}/tree/many/faaaa"
}

# Returns whether a download has begun to write its file.
# Globals:
#   dir
has_temporary_file() {
  compgen -G "${dir}/down/f.verbs3-*" > /dev/null
}

# Returns whether the target of the download is as it was before.
# Globals:
#   dir
has_only_the_old_file() {
  [[ "$(ls -A "${dir}/down")" == f ]] && cmp -s "${dir}/old" "${dir}/down/f"
}

# Interrupts copies. They must leave nothing behind, and no damage.
# Globals:
#   GIB, BASE, dir, exit_code, seconds
test_interrupt() {
  create_file $((3 * GIB)) "${dir}/f"
  sync "${dir}/f"
  local delay
  for delay in 0.4 0.6 0.9; do
    start_verbs3 cp "${dir}/f" "${BASE}/int/f" --threads 2 --concurrency 1
    sleep "${delay}"
    interrupt
    check "Ctrl-C after ${delay}s of an upload exits with 130 (got \
${exit_code})" equals "${exit_code}" 130
    check "  the upload had started and was aborted" \
      grep -q 'aborted the unfinished upload' "${dir}/out"
    check "  no multipart upload is left" equals "$(count_uploads int/)" 0
    check "  no object is left" equals "$(count_objects int/)" 0
  done

  check "upload for the download test" \
    run_verbs3 cp "${dir}/f" "${BASE}/int/f"
  mkdir "${dir}/down"
  echo old > "${dir}/old"
  for delay in 0.2 0.6 1; do
    cp "${dir}/old" "${dir}/down/f"
    start_verbs3 cp "${BASE}/int/f" "${dir}/down/f"
    check "a download starts" wait_for has_temporary_file
    sleep "${delay}"
    interrupt
    check "  Ctrl-C after ${delay}s exits with 130 (got ${exit_code})" \
      equals "${exit_code}" 130
    check "  within 2 s" at_most "${seconds}" 2
    check "  the old file is untouched and no temporary file is left" \
      has_only_the_old_file
  done
}

# Makes mistakes that users make. Every message has to name the reason.
# Globals:
#   HOST, BASE, dir
test_errors() {
  create_file 1000 "${dir}/f"
  check_failure "no-such-host.invalid: " "unknown host" \
    cp "${dir}/f" "${BASE}/e" --endpoint http://no-such-host.invalid
  check_failure "Failed to connect" "closed port" \
    cp "${dir}/f" "${BASE}/e" --endpoint "http://${HOST}:9"
  check_failure "no credentials for profile" "missing profile" \
    cp "${dir}/f" "${BASE}/e" --profile no-such-profile
  check_failure "NoSuchBucket" "missing bucket" \
    cp "${dir}/f" s3://verbs3-no-such-bucket-zz91/e
  check_failure "no such object" "missing object" \
    cp "${BASE}/no-such-object" "${dir}/x"
  check_failure "is a directory" "directory given to cp" \
    cp "${dir}" "${BASE}/e"
  check_failure "at least 5 MiB" "part size too small" \
    cp "${dir}/f" "${BASE}/e" --part-size 1M
  check_failure "Use fewer --threads" "more buffers than memory" \
    bench "${BASE}/" --threads 64 --concurrency 64 --part-size 1G
  # An empty profile is as good as none.
  AWS_PROFILE="" AWS_ACCESS_KEY_ID=AKIAWRONG AWS_SECRET_ACCESS_KEY=wrong \
    check_failure "HTTP 403" "wrong credentials" cp "${dir}/f" "${BASE}/e"
}

# Returns whether the store has the content of a file, by a download that
# doesn't need the proxy.
# Globals:
#   VERBS3, TIME_LIMIT, dir
# Arguments:
#   The file.
#   The URL of the object.
is_stored() {
  local file="$1"
  local url="$2"
  rm -f "${dir}/direct"
  "${TIME_LIMIT[@]}" "${VERBS3}" cp "${url}" "${dir}/direct" \
    > /dev/null 2>&1 \
    && cmp -s "${file}" "${dir}/direct"
}

# Uses a proxy that drops answers, cuts connections and sends errors. The data
# still moves directly between the server and this host.
# Globals:
#   HERE, INDENT, MIB, AWS_ENDPOINT_URL, BASE, dir
#   server_port, exit_code, seconds
test_retries() {
  local ip
  ip="$(rdma_ip)"
  start_server "${dir}/proxy.log" \
    python3 "${HERE}/flaky_proxy.py" "${AWS_ENDPOINT_URL}" "${ip}"
  local -a options=(--part-size 5M --endpoint "http://${ip}:${server_port}")
  create_file $((600 * MIB)) "${dir}/f"
  local i url
  for i in 1 2 3; do
    url="${BASE}/retry/f${i}"
    rm -f "${dir}/back"
    check "upload ${i} through the flaky proxy" \
      run_verbs3 cp "${dir}/f" "${url}" "${options[@]}"
    show retried
    check "  stored data is identical" is_stored "${dir}/f" "${url}"
    check "download ${i} through the flaky proxy" \
      run_verbs3 cp "${url}" "${dir}/back" "${options[@]}"
    show retried
    check "  downloaded data is identical" cmp -s "${dir}/f" "${dir}/back"
  done
  check "the proxy ends without an error" stop_server
  grep '^{' "${dir}/proxy.log" | tail -n 1 | sed "s/^/${INDENT}/"
  local fault
  for fault in drop early 503; do
    check "  it did inject: ${fault}" \
      grep -q "'${fault}': [1-9]" "${dir}/proxy.log"
  done

  start_server "${dir}/hang.log" \
    python3 "${HERE}/flaky_proxy.py" "${AWS_ENDPOINT_URL}" "${ip}" hang
  start_verbs3 cp "${dir}/f" "${BASE}/retry/h" \
    --endpoint "http://${ip}:${server_port}"
  check "the server gets a request that it doesn't answer" \
    wait_for grep -q "got a POST" "${dir}/hang.log"
  interrupt
  check "  Ctrl-C exits with 130 (got ${exit_code})" equals "${exit_code}" 130
  check "  within 6 s" at_most "${seconds}" 6
  check "  it says that an upload may be left" \
    grep -q "may be left" "${dir}/out"
  check "  the proxy ends without an error" stop_server
}

# Uses a server that ignores the token, stores an empty object and answers 200.
# It runs on this host, so the bucket isn't used.
# Globals:
#   HERE, dir, server_port
test_notoken() {
  local ip
  ip="$(rdma_ip)"
  start_server "${dir}/server.log" python3 "${HERE}/ignores_token.py" "${ip}"
  create_file 100000 "${dir}/f"
  check_failure "ignored the RDMA token" \
    "upload to a server that ignores the token" \
    cp "${dir}/f" s3://bucket/key --endpoint "http://${ip}:${server_port}"
  check "  the upload was sent, with a token" \
    grep -q '^PUT /bucket/key with a token, 0 bytes$' "${dir}/server.log"
  check "the server ends without an error" stop_server
}

# Returns whether a benchmark has begun to write its objects.
has_benchmark_objects() {
  local count
  count="$(count_objects bench/)"
  # This is empty if the store didn't answer.
  [[ "${count:-0}" != 0 ]]
}

# Runs benchmarks, which have to delete their objects.
# Globals:
#   BASE, dir, exit_code
test_bench() {
  # With one request at a time, the TCP PUT phase writes fewer objects than the
  # RDMA PUT phase before it.
  check "bench --compare" \
    run_verbs3 bench "${BASE}/bench/" --compare --threads 1 --concurrency 1 \
    --part-size 5M --duration 2
  check "  it deleted all its objects" equals "$(count_objects bench/)" 0
  start_verbs3 bench "${BASE}/bench/" --duration 5 --part-size 8M
  check "bench writes objects" wait_for has_benchmark_objects
  interrupt
  check "  Ctrl-C exits with 130 (got ${exit_code})" equals "${exit_code}" 130
  check "  it deleted all its objects" equals "$(count_objects bench/)" 0
}

# Copies over HTTPS. Without a trusted certificate, that needs --insecure.
# Globals:
#   HOST, BASE, dir
test_tls() {
  local -a options=(--endpoint "https://${HOST}")
  local how=""
  create_file 20000000 "${dir}/f"
  if run_verbs3 cp "${dir}/f" "${BASE}/tls/f" "${options[@]}"; then
    pass "the certificate is trusted"
  else
    check "untrusted certificate is refused" grep -qi certificate "${dir}/out"
    show '^verbs3'
    options+=(--insecure)
    how=" --insecure"
  fi
  options+=(--part-size 5M)
  check "HTTPS, RDMA${how}" \
    round_trip "${dir}/f" tls/f rdma rdma "${options[@]}"
  check "HTTPS, TCP${how}" round_trip "${dir}/f" tls/f tcp tcp "${options[@]}"
}

# Runs the groups that the user asked for. What is left to do at the end is in
# finish().
# Globals:
#   SELECTED, WORK
#   group, dir: set for each group
#   completed: set to 1 after the last one
# Arguments:
#   Those of the script.
main() {
  parse_arguments "$@"
  check_environment
  choose_prefix
  check_bucket
  start_work
  for group in "${SELECTED[@]}"; do
    dir="${WORK}/${group}"
    mkdir "${dir}" || die "can't create ${dir}"
    echo "=== ${group}"
    "test_${group}"
    rm -rf "${dir}"
  done
  completed=1
}

main "$@"

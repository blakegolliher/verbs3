#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#
# Correctness tests against a real object store with S3 over RDMA.
#   tests/store.sh <verbs3 binary> s3://bucket/prefix <scratch dir> <group>...
# Groups: sizes big sync interrupt errors retries notoken tls bench. They are independent and can run at the same time.
# Every run uses a new prefix below the given one, and deletes it at the end. The bucket must not keep old versions.
# Needs AWS_PROFILE and AWS_ENDPOINT_URL (or the other AWS_* variables), and the aws command.
#
# Exit code: 0 only if every check of every group ran and passed, and everything was deleted. 1: something failed.
# 2: the tests could not run.
set -uo pipefail
ALL_GROUPS=" sizes big sync interrupt errors retries notoken tls bench "
NEEDED_TOOLS="aws openssl python3 sha256sum diff find split ip getent"
HERE=$(cd "$(dirname "$0")" && pwd)

die() { echo "store.sh: $*" >&2; exit 2; }

# ---- before anything is written ---------------------------------------------------------------------------------

[ $# -ge 4 ] || die "usage: tests/store.sh <verbs3 binary> s3://bucket/prefix <scratch dir> <group>...   groups:$ALL_GROUPS"
V=$1 PARENT=${2%/} SCRATCH=$3; shift 3
SELECTED=("$@")
for g in "${SELECTED[@]}"; do [[ $ALL_GROUPS == *" $g "* ]] || die "there is no group '$g', only:$ALL_GROUPS"; done
[ -x "$V" ] || die "not a program: $V"
[[ $PARENT == s3://?*/?* ]] || die "not a prefix in a bucket: $PARENT"
for tool in $NEEDED_TOOLS; do command -v "$tool" > /dev/null || die "the command '$tool' is missing"; done
[ -n "${AWS_ENDPOINT_URL:-}" ] || die "set AWS_ENDPOINT_URL"
export AWS_ENDPOINT_URL_S3=$AWS_ENDPOINT_URL # verbs3 prefers this one, and must use the same server as the aws command

BASE=$PARENT/run-$(date +%s)-$$-$(od -An -N4 -tx4 /dev/urandom | tr -d ' ')
BUCKET=${BASE#s3://}; BUCKET=${BUCKET%%/*}; PREFIX=${BASE#s3://"$BUCKET"/}
aws_() { aws --endpoint-url "$AWS_ENDPOINT_URL" "$@"; }
objects() { aws_ s3api list-objects-v2 --bucket "$BUCKET" --prefix "$PREFIX/$1" --query KeyCount --no-paginate; }
uploads() { aws_ s3api list-multipart-uploads --bucket "$BUCKET" --prefix "$PREFIX/$1" --query 'length(Uploads || `[]`)' --output text; }
versions() { # with the markers of deleted objects
    aws_ s3api list-object-versions --bucket "$BUCKET" --prefix "$PREFIX/" --no-paginate \
        --query 'length([Versions, DeleteMarkers][])' --output text
}

if VERSIONING=$(aws_ s3api get-bucket-versioning --bucket "$BUCKET" --query Status --output text); then
    [[ $VERSIONING != Enabled && $VERSIONING != Suspended ]] ||
        die "versioning of the bucket is $VERSIONING, so deleting the test objects would leave versions or markers behind"
else
    VERSIONING=unknown
    echo "warning: can't find out whether the bucket keeps old versions of objects, so the versions are counted at the end"
    [ "$(versions)" = 0 ] || die "can't list them either, so it would stay unknown whether the tests leave any behind"
fi
[ "$(objects "")" = 0 ] || die "can't list $BASE/, or it isn't empty"

WORK=$(mktemp -d "$SCRATCH/verbs3-store-XXXXXX") || die "can't create a directory in $SCRATCH"
RESULTS=$WORK/results; : > "$RESULTS" # one line for each check: <group> ok|FAIL <what>
SERVER=""                             # process ID of a helper that is still running
COMPLETED=0

# ---- the end, whatever happens ----------------------------------------------------------------------------------

# First the programs, which can need the server to abort their uploads
stop_jobs() {
    local pid
    for pid in $(jobs -p); do
        [ "$pid" = "$SERVER" ] || { kill "$pid"; wait "$pid"; } 2> /dev/null # it can have ended already
    done
    [ -z "$SERVER" ] || stop_server
}

delete_objects() {
    aws_ s3 rm --recursive --only-show-errors "$BASE/" && [ "$(objects "")" = 0 ] && [ "$(uploads "")" = 0 ] &&
        { [ "$VERSIONING" != unknown ] || [ "$(versions)" = 0 ]; }
}

finish() {
    local code=$? g
    [ $BASHPID = $$ ] || exit "$code" # a child has this handler too, until its program starts
    failed() { [ -z "${1:-}" ] || echo "  FAIL  $1"; [ $code != 0 ] || code=1; }
    trap - EXIT
    trap '' INT TERM
    stop_jobs
    delete_objects || failed "something may be left below $BASE/"
    for g in "${SELECTED[@]}"; do grep -q "^$g ok " "$RESULTS" || failed "no check passed in the group $g"; done
    ! grep -q '^[a-z]* FAIL ' "$RESULTS" || failed
    [ $COMPLETED = 1 ] || failed "the tests did not run to the end"
    rm -rf "$WORK"
    if [ $code = 0 ]; then echo "PASSED: ${SELECTED[*]}"; else echo "FAILED: ${SELECTED[*]}"; fi
    exit $code
}
trap finish EXIT
trap 'trap "" INT TERM; exit 130' INT TERM # a second signal must not end the cleanup

# ---- tools for the tests ----------------------------------------------------------------------------------------

ok() { echo "  ok    $1"; echo "$g ok $1" >> "$RESULTS"; }
bad() { echo "  FAIL  $1"; echo "$g FAIL $1" >> "$RESULTS"; [ -f "$D/out" ] && tail -n 5 "$D/out" | sed 's/^/          /'; }
check() { local what=$1; shift; if "$@"; then ok "$what"; else bad "$what"; fi; }
v() { "$V" "$@" > "$D/out" 2>&1; }
sha() { sha256sum < "$1"; }

# random <size> <file>. The status of openssl says nothing, because it fails when head has enough.
random() {
    openssl enc -aes-128-ctr -pass "pass:$RANDOM$RANDOM" -nosalt -in /dev/zero 2>/dev/null | head -c "$1" > "$2"
    [ $(($(wc -c < "$2"))) = "$1" ] || die "could not create a test file with $1 bytes"
}

# fails <text in the message> <what> <verbs3 arguments>: it must end with exit code 1, not with a crash
fails() {
    local text=$1 what=$2 code; shift 2
    v "$@"; code=$?
    if [ $code = 0 ]; then bad "$what: should have failed"
    elif [ $code != 1 ]; then bad "$what: exit code $code instead of 1"
    elif grep -qF -- "$text" "$D/out"; then ok "$what: $(grep '^verbs3:' "$D/out" | head -1 | cut -c1-170)"
    else bad "$what"; fi
}

# start_server <log> <command>...: runs it in the background until it says "listening on <port>". Sets SERVER to its
# process ID and PORT.
start_server() {
    local log=$1 i; shift
    "$@" > "$log" 2>&1 & SERVER=$!
    for((i = 0; i < 100; i++)); do
        PORT=$(sed -n 's/^listening on \([0-9]*\)$/\1/p' "$log")
        [ -n "$PORT" ] && return
        sleep 0.1
    done
    die "this did not start: $*: $(tail -n 3 "$log")"
}
stop_server() { local pid=$SERVER; SERVER=""; kill "$pid"; wait "$pid"; } # returns its exit code

# wait_for <command>...: until it succeeds, for up to 30 seconds. On a busy machine everything can take a while.
wait_for() {
    local i
    for((i = 0; i < 300; i++)); do "$@" && return; sleep 0.1; done
    return 1
}

rdma_ip() { # the local address that routes to the endpoint
    local host=${AWS_ENDPOINT_URL#*://}
    ip -4 -o route get "$(getent ahostsv4 "${host%%[:/]*}" | awk 'NR==1{print $1}')" | sed 's/.* src \([^ ]*\).*/\1/'
}

# ---- the tests --------------------------------------------------------------------------------------------------

# round <file> <key> <up transport> <down transport> [options]
round() {
    local f=$1 key=$2 up=$3 down=$4; shift 4
    rm -f "$D/back"
    v cp "$f" "$BASE/$key" --transport "$up" "$@" && v cp "$BASE/$key" "$D/back" --transport "$down" "$@" &&
        [ "$(sha "$f")" = "$(sha "$D/back")" ]
}

t_sizes() {
    local p=$((5 << 20)) n
    for n in 0 1 4095 4096 4097 $((p - 1)) $p $((p + 1)) $((3 * p + 17)); do
        random "$n" "$D/f"
        check "$n bytes, up RDMA, down RDMA" round "$D/f" sizes/$n rdma rdma --part-size 5M
        check "$n bytes, up RDMA, down TCP" round "$D/f" sizes/$n rdma tcp --part-size 5M
        check "$n bytes, up TCP, down RDMA" round "$D/f" sizes/$n tcp rdma --part-size 5M
    done
    random $((16 << 20)) "$D/f"
    check "odd key name" round "$D/f" 'odd/a b+c&d=e%20f?g#h/ü-日本/~x' rdma rdma
    check "odd key name, multipart" round "$D/f" 'odd/ü b+c&d=e%20f?g#h' rdma rdma --part-size 5M
}

t_big() {
    random $((10 << 30)) "$D/f"
    local want; want=$(sha "$D/f")
    check "10 GiB up over RDMA" v cp "$D/f" "$BASE/big/f"; grep Uploaded "$D/out"
    check "10 GiB down over RDMA" v cp "$BASE/big/f" "$D/b1"; grep Downloaded "$D/out"
    check "10 GiB down over TCP" v cp "$BASE/big/f" "$D/b2" --transport tcp; grep Downloaded "$D/out"
    sha "$D/b1" > "$D/s1" & sha "$D/b2" > "$D/s2" & wait
    check "SHA-256 of the RDMA download" [ "$want" = "$(cat "$D/s1")" ]
    check "SHA-256 of the TCP download" [ "$want" = "$(cat "$D/s2")" ]
}

t_sync() {
    local t=$D/tree i
    mkdir -p "$t/deep/er/and/deeper" "$t/with space" "$t/ünï-日本" "$t/many" "$t/empty-dir" || die "can't write to $D"
    random 7340033 "$t/deep/er/and/deeper/seven.bin"; random 40000000 "$t/big one.bin"
    random 100 "$t/with space/a file & more.txt"; random 5000 "$t/ünï-日本/データ+1.txt"
    : > "$t/empty file"
    random 20480000 "$D/pool"; split -a 4 -b 4096 "$D/pool" "$t/many/f" || die "can't write to $D"
    [ "$(find "$t/many" -type f | wc -l)" -eq 5000 ] || die "could not create 5000 test files"
    ln -s "big one.bin" "$t/link"
    sleep 2 # verbs3 compares whole seconds and uploads again when in doubt
    check "sync a tree of $(find "$t" -type f | wc -l) files" v sync "$t" "$BASE/tree/"; grep -E 'Uploaded|Verified|Skipped' "$D/out" | sed 's/^/          /'
    check "the symlink is reported" grep -q 'link (symlink)' "$D/out"
    check "the empty directory is reported" grep -q 'empty-dir (empty directory)' "$D/out"
    aws_ s3 cp --recursive --only-show-errors "$BASE/tree/" "$D/tree.back" # an independent client
    rm "$t/link"; rmdir "$t/empty-dir"
    check "all files identical when fetched with the AWS CLI" diff -r "$t" "$D/tree.back"
    sleep 1; random 4096 "$t/many/faaaa"
    check "--skip-unchanged" v sync "$t" "$BASE/tree/" --skip-unchanged
    check "--skip-unchanged uploads only the changed file" grep -q 'in 1 file ' "$D/out"
}

t_interrupt() {
    random $((3 << 30)) "$D/f"; sync "$D/f"
    local i rc
    for i in 0.4 0.6 0.9; do
        "$V" cp "$D/f" "$BASE/int/f" --threads 2 --concurrency 1 > "$D/out" 2>&1 & local pid=$!
        sleep $i; kill -INT $pid; wait $pid; rc=$?
        check "Ctrl-C after ${i}s of an upload exits with 130 (got $rc)" [ $rc -eq 130 ]
        check "  the upload had started and was aborted" grep -q 'aborted the unfinished upload' "$D/out"
        check "  no multipart upload is left" [ "$(uploads int/)" = 0 ]
        check "  no object is left" [ "$(objects int/)" = 0 ]
    done
    check "upload for the download test" v cp "$D/f" "$BASE/int/f"
    mkdir "$D/dl"
    has_temporary_file() { compgen -G "$D/dl/f.verbs3-*" > /dev/null; }
    for i in 0.2 0.6 1; do
        echo old > "$D/dl/f"
        "$V" cp "$BASE/int/f" "$D/dl/f" > "$D/out" 2>&1 & pid=$!
        check "a download starts" wait_for has_temporary_file
        sleep $i; kill -INT $pid; local t0=$SECONDS; wait $pid; rc=$?
        check "  Ctrl-C after ${i}s exits with 130 (got $rc)" [ $rc -eq 130 ]
        check "  within 2 s" [ $((SECONDS - t0)) -le 2 ]
        check "  the old file is untouched and no temporary file is left" [ "$(ls -A "$D/dl") $(head -c 9 "$D/dl/f" | tr -d '\0')" = "f old" ]
    done
}

t_errors() {
    random 1000 "$D/f"
    fails "no-such-host.invalid: " "unknown host" cp "$D/f" "$BASE/e" --endpoint http://no-such-host.invalid
    fails "Failed to connect" "closed port" cp "$D/f" "$BASE/e" --endpoint "$AWS_ENDPOINT_URL:9"
    fails "no credentials for profile" "missing profile" cp "$D/f" "$BASE/e" --profile no-such-profile
    fails "NoSuchBucket" "missing bucket" cp "$D/f" s3://verbs3-no-such-bucket-zz91/e
    fails "no such object" "missing object" cp "$BASE/no-such-object" "$D/x"
    fails "is a directory" "directory given to cp" cp "$D" "$BASE/e"
    fails "at least 5 MiB" "part size too small" cp "$D/f" "$BASE/e" --part-size 1M
    fails "memory" "more buffers than memory" bench "$BASE/" --threads 64 --concurrency 64 --part-size 1G
    (export AWS_ACCESS_KEY_ID=AKIAWRONG AWS_SECRET_ACCESS_KEY=wrong; unset AWS_PROFILE
     fails "HTTP 403" "wrong credentials" cp "$D/f" "$BASE/e")
}

# Through a proxy that drops answers, cuts connections and sends errors. The data still moves
# directly between the server and this host.
t_retries() {
    local i ep ip fault; ip=$(rdma_ip) # an address of the RDMA NIC, so that verbs3 picks that NIC
    start_server "$D/proxy.log" python3 "$HERE/flaky_proxy.py" "$AWS_ENDPOINT_URL" "$ip"
    ep=http://$ip:$PORT
    random $((600 << 20)) "$D/f"
    for i in 1 2 3; do
        check "upload $i through the flaky proxy" v cp "$D/f" "$BASE/retry/f" --part-size 5M --endpoint "$ep"
        grep retried "$D/out" | sed 's/^/          /'
        check "  stored data is identical" eval '"$V" cp "$BASE/retry/f" "$D/b" > /dev/null 2>&1 && [ "$(sha "$D/f")" = "$(sha "$D/b")" ]'
        check "download $i through the flaky proxy" v cp "$BASE/retry/f" "$D/b" --part-size 5M --endpoint "$ep"
        grep retried "$D/out" | sed 's/^/          /'
        check "  downloaded data is identical" [ "$(sha "$D/f")" = "$(sha "$D/b")" ]
    done
    check "the proxy ends without an error" stop_server
    tail -n 1 "$D/proxy.log" | sed 's/^/          /'
    for fault in drop early 503; do check "  it did inject: $fault" grep -q "'$fault': [1-9]" "$D/proxy.log"; done

    start_server "$D/hang.log" python3 "$HERE/flaky_proxy.py" "$AWS_ENDPOINT_URL" "$ip" hang
    "$V" cp "$D/f" "$BASE/retry/h" --endpoint "http://$ip:$PORT" > "$D/out" 2>&1 & local pid=$!
    check "the server gets a request that it doesn't answer" wait_for grep -q "got a POST" "$D/hang.log"
    kill -INT $pid; local t0=$SECONDS; wait $pid; local rc=$?
    check "  Ctrl-C exits with 130 (got $rc)" [ $rc = 130 ]
    check "  within 6 s" [ $((SECONDS - t0)) -le 6 ]
    check "  it says that an upload may be left" grep -q "may be left" "$D/out"
    check "  the proxy ends without an error" stop_server
}

# A server that ignores the token stores an empty object and answers 200. It runs on this host, so the bucket isn't used.
t_notoken() {
    local ip; ip=$(rdma_ip)
    start_server "$D/stub.log" python3 "$HERE/ignores_token.py" "$ip"
    random 100000 "$D/f"
    fails "ignored the RDMA token" "upload to a server that ignores the token" \
        cp "$D/f" s3://bucket/key --endpoint "http://$ip:$PORT"
    check "  the upload was sent, with a token" grep -q '^PUT /bucket/key with a token, 0 bytes$' "$D/stub.log"
    check "the server ends without an error" stop_server
}

t_bench() {
    # With one request at a time, the TCP PUT phase writes fewer objects than the RDMA PUT phase before it.
    check "bench --compare" v bench "$BASE/bench/" --compare --threads 1 --concurrency 1 --part-size 5M --duration 2
    check "  it deleted all its objects" [ "$(objects bench/)" = 0 ]
    "$V" bench "$BASE/bench/" --duration 5 --part-size 8M > "$D/out" 2>&1 & local pid=$!
    has_objects() { [ "$(objects bench/)" -gt 0 ]; }
    check "bench writes objects" wait_for has_objects
    kill -INT $pid; wait $pid; local rc=$?
    check "  Ctrl-C exits with 130 (got $rc)" [ $rc -eq 130 ]
    check "  it deleted all its objects" [ "$(objects bench/)" = 0 ]
}

t_tls() {
    local ep=https://${AWS_ENDPOINT_URL#*://} insecure=""
    random 20000000 "$D/f"
    if v cp "$D/f" "$BASE/tls/f" --endpoint "$ep"; then
        ok "the certificate is trusted"
    else
        check "untrusted certificate is refused" grep -qi certificate "$D/out"
        grep '^verbs3' "$D/out" | cut -c1-200 | sed 's/^/          /'
        insecure=--insecure
    fi
    check "HTTPS, RDMA $insecure" round "$D/f" tls/f rdma rdma --part-size 5M --endpoint "$ep" ${insecure:+"$insecure"}
    check "HTTPS, TCP $insecure" round "$D/f" tls/f tcp tcp --part-size 5M --endpoint "$ep" ${insecure:+"$insecure"}
}

for g in "${SELECTED[@]}"; do
    D=$WORK/$g; mkdir "$D" || die "can't create $D"
    echo "=== $g"; "t_$g"; rm -rf "$D"
done
COMPLETED=1

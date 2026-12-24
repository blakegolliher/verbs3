#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#
# Correctness tests against a real object store with S3 over RDMA.
#   tests/store.sh <verbs3 binary> s3://bucket/prefix <scratch dir> <group>...
# Groups: sizes big sync interrupt errors retries tls bench. They are independent and can run at the same time.
# Every run uses a new prefix below the given one, and deletes it at the end.
# Needs AWS_PROFILE and AWS_ENDPOINT_URL (or the other AWS_* variables), and the aws command.
set -u
V=$1 BASE=${2%/}/run-$(date +%s)-$$ SCRATCH=$3; shift 3
BUCKET=${BASE#s3://}; BUCKET=${BUCKET%%/*}; PREFIX=${BASE#s3://$BUCKET/}
aws_() { aws --endpoint-url "$AWS_ENDPOINT_URL" "$@"; }
FAILED=0
ok() { echo "  ok    $1"; }
bad() { echo "  FAIL  $1"; FAILED=1; [ -f "$D/out" ] && tail -n 5 "$D/out" | sed 's/^/          /'; }
check() { local what=$1; shift; if "$@"; then ok "$what"; else bad "$what"; fi; }
v() { "$V" "$@" > "$D/out" 2>&1; }
random() { openssl enc -aes-128-ctr -pass "pass:$RANDOM$RANDOM" -nosalt -in /dev/zero 2>/dev/null | head -c "$1" > "$2"; }
sha() { sha256sum < "$1"; }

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
    mkdir -p "$t/deep/er/and/deeper" "$t/with space" "$t/ünï-日本" "$t/many" "$t/empty-dir"
    random 7340033 "$t/deep/er/and/deeper/seven.bin"; random 40000000 "$t/big one.bin"
    random 100 "$t/with space/a file & more.txt"; random 5000 "$t/ünï-日本/データ+1.txt"
    : > "$t/empty file"
    random 20480000 "$D/pool"; split -a 4 -b 4096 "$D/pool" "$t/many/f" # 5,000 files
    ln -s "big one.bin" "$t/link"
    sleep 2 # verbs3 compares whole seconds and uploads again when in doubt
    check "sync a tree of $(find "$t" -type f | wc -l) files" v sync "$t" "$BASE/tree/"; grep -E 'Uploaded|Verified|Skipped' "$D/out" | sed 's/^/          /'
    check "symlink and empty directory are reported" grep -q 'link (symlink)' "$D/out"
    aws_ s3 cp --recursive --only-show-errors "$BASE/tree/" "$D/tree.back" # an independent client
    rm "$t/link"; rmdir "$t/empty-dir"
    check "all files identical when fetched with the AWS CLI" diff -r "$t" "$D/tree.back"
    sleep 1; random 4096 "$t/many/faaaa"
    check "--skip-unchanged" v sync "$t" "$BASE/tree/" --skip-unchanged
    check "--skip-unchanged uploads only the changed file" grep -q 'in 1 file ' "$D/out"
}

uploads() { aws_ s3api list-multipart-uploads --bucket "$BUCKET" --prefix "$PREFIX/$1" --query 'length(Uploads || `[]`)' --output text; }
t_interrupt() {
    random $((3 << 30)) "$D/f"; sync "$D/f"
    local i rc
    for i in 0.4 0.6 0.9; do
        "$V" cp "$D/f" "$BASE/int/f" --threads 2 --concurrency 1 > "$D/out" 2>&1 & local pid=$!
        sleep $i; kill -INT $pid; wait $pid; rc=$?
        check "Ctrl-C after ${i}s of an upload exits with 130 (got $rc)" [ $rc -eq 130 ]
        check "  the upload had started and was aborted" grep -q 'aborted the unfinished upload' "$D/out"
        check "  no multipart upload is left" [ "$(uploads int/)" = 0 ]
        check "  no object is left" [ "$(aws_ s3api list-objects-v2 --bucket "$BUCKET" --prefix "$PREFIX/int/" --query KeyCount --no-paginate)" = 0 ]
    done
    check "upload for the download test" v cp "$D/f" "$BASE/int/f"
    mkdir "$D/dl"
    for i in 0.4 0.8 1.2; do
        echo old > "$D/dl/f"
        "$V" cp "$BASE/int/f" "$D/dl/f" > "$D/out" 2>&1 & pid=$!
        sleep $i; kill -INT $pid; local t0=$SECONDS; wait $pid; rc=$?
        check "Ctrl-C after ${i}s of a download exits with 130 (got $rc)" [ $rc -eq 130 ]
        check "  within 2 s" [ $((SECONDS - t0)) -le 2 ]
        check "  the old file is untouched and no temporary file is left" [ "$(ls -A "$D/dl") $(head -c 9 "$D/dl/f" | tr -d '\0')" = "f old" ]
    done
}

# fails <text in the message> <what> <verbs3 arguments>
fails() { local text=$1 what=$2; shift 2; if v "$@"; then bad "$what: should have failed"; elif grep -qF -- "$text" "$D/out"; then ok "$what: $(grep '^verbs3:' "$D/out" | head -1 | cut -c1-170)"; else bad "$what"; fi; }
t_errors() {
    random 1000 "$D/f"
    fails "no-such-host.invalid: " "unknown host" cp "$D/f" "$BASE/e" --endpoint http://no-such-host.invalid
    fails "Failed to connect" "closed port" cp "$D/f" "$BASE/e" --endpoint "$AWS_ENDPOINT_URL:9"
    fails "no credentials for profile" "missing profile" cp "$D/f" "$BASE/e" --profile no-such-profile
    fails "not found" "missing bucket" cp "$D/f" s3://verbs3-no-such-bucket-zz91/e
    fails "no such object" "missing object" cp "$BASE/no-such-object" "$D/x"
    fails "is a directory" "directory given to cp" cp "$D" "$BASE/e"
    fails "at least 5 MiB" "part size too small" cp "$D/f" "$BASE/e" --part-size 1M
    fails "memory" "more buffers than memory" bench "$BASE/" --threads 64 --concurrency 64 --part-size 1G
    (export AWS_ACCESS_KEY_ID=AKIAWRONG AWS_SECRET_ACCESS_KEY=wrong; unset AWS_PROFILE
     fails "HTTP 403" "wrong credentials" cp "$D/f" "$BASE/e"; exit $FAILED) || FAILED=1
}

rdma_ip() { # the local address that routes to the endpoint
    local host=${AWS_ENDPOINT_URL#*://}
    ip -4 -o route get "$(getent ahostsv4 "${host%%[:/]*}" | awk 'NR==1{print $1}')" | sed 's/.* src \([^ ]*\).*/\1/'
}

# Through a proxy that drops answers, cuts connections and sends errors. The data still moves
# directly between the server and this host.
t_retries() {
    python3 "$(dirname "$0")/flaky_proxy.py" "$AWS_ENDPOINT_URL" 9200 > "$D/proxy.log" 2>&1 & local proxy=$!
    sleep 0.5
    local i ep; ep=http://$(rdma_ip):9200 # an address of the RDMA NIC, so that verbs3 picks that NIC
    random $((600 << 20)) "$D/f"
    for i in 1 2 3; do
        check "upload $i through the flaky proxy" v cp "$D/f" "$BASE/retry/f" --part-size 5M --endpoint "$ep"
        grep retried "$D/out" | sed 's/^/          /'
        check "  stored data is identical" eval '"$V" cp "$BASE/retry/f" "$D/b" > /dev/null 2>&1 && [ "$(sha "$D/f")" = "$(sha "$D/b")" ]'
        check "download $i through the flaky proxy" v cp "$BASE/retry/f" "$D/b" --part-size 5M --endpoint "$ep"
        grep retried "$D/out" | sed 's/^/          /'
        check "  downloaded data is identical" [ "$(sha "$D/f")" = "$(sha "$D/b")" ]
    done
    kill $proxy; wait $proxy 2> /dev/null; tail -n 1 "$D/proxy.log" | sed 's/^/          /'

    python3 "$(dirname "$0")/flaky_proxy.py" "$AWS_ENDPOINT_URL" 9201 hang > "$D/hang.log" 2>&1 & proxy=$!
    sleep 0.5
    "$V" cp "$D/f" "$BASE/retry/h" --endpoint "http://$(rdma_ip):9201" > "$D/out" 2>&1 & local pid=$!
    # Before the request is out there is nothing to warn about, and on a busy machine that can take a while.
    for((i = 0; i < 150; i++)); do grep -q "got a POST" "$D/hang.log" && break; sleep 0.2; done
    kill -INT $pid; local t0=$SECONDS; wait $pid; local rc=$?
    check "Ctrl-C while the server doesn't answer: exit $rc after $((SECONDS - t0)) s" [ $rc = 130 -a $((SECONDS - t0)) -le 6 ]
    check "  it says that an upload may be left" grep -q "may be left" "$D/out"
    kill $proxy; wait $proxy 2> /dev/null
}

t_bench() {
    local left='aws_ s3api list-objects-v2 --bucket $BUCKET --prefix $PREFIX/bench/ --query KeyCount --no-paginate'
    # With one request at a time, the TCP PUT phase writes fewer objects than the RDMA PUT phase before it.
    check "bench --compare" v bench "$BASE/bench/" --compare --threads 1 --concurrency 1 --part-size 5M --duration 2
    check "  it deleted all its objects" [ "$(eval "$left")" = 0 ]
    "$V" bench "$BASE/bench/" --duration 5 --part-size 8M > "$D/out" 2>&1 & local pid=$!
    sleep 3; kill -INT $pid; wait $pid; local rc=$?
    check "Ctrl-C exits with 130 (got $rc)" [ $rc -eq 130 ]
    check "  it deleted all its objects" [ "$(eval "$left")" = 0 ]
}

t_tls() {
    local ep=https://${AWS_ENDPOINT_URL#*://}
    random 20000000 "$D/f"
    if v cp "$D/f" "$BASE/tls/f" --endpoint "$ep"; then
        ok "HTTPS with a trusted certificate"
    else
        check "untrusted certificate is refused" grep -qi certificate "$D/out"
        grep '^verbs3' "$D/out" | cut -c1-200 | sed 's/^/          /'
        check "--insecure, RDMA" round "$D/f" tls/f rdma rdma --part-size 5M --insecure --endpoint "$ep"
        check "--insecure, TCP" round "$D/f" tls/f tcp tcp --part-size 5M --insecure --endpoint "$ep"
    fi
}

cleanup() {
    rm -rf "$D"
    aws_ s3 rm --recursive --only-show-errors "$BASE/" || echo "could not delete everything below $BASE/"
}
trap cleanup EXIT
for g in "$@"; do
    D=$(mktemp -d "$SCRATCH/verbs3-test-$g-XXXXXX")
    echo "=== $g"; "t_$g"; rm -rf "$D"
done
[ $FAILED -eq 0 ] && echo "PASSED: $*" || echo "FAILED: $*"
exit $FAILED

#!/bin/sh
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
[ "$(uname -m)" = aarch64 ] || { echo 'SKIP: claim source probe requires AArch64'; exit 2; }
BASE=$(CDPATH= cd -P -- "${TMPDIR:-/tmp}" && pwd -P)
umask 077
W=$(mktemp -d "${BASE%/}/bxroot-claim-XXXXXX")
case "$W" in "${BASE%/}"/bxroot-claim-??????) ;; *) exit 2 ;; esac
cleanup() {
    if [ ! -L "$W" ] && [ -d "$W" ] && [ "$(CDPATH= cd -- "$W" && pwd -P)" = "$W" ]; then
        rm -rf -- "${W:?}"
    fi
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
CC=${CC:-gcc}
for mode in 0 1; do
    "$CC" -std=c11 -O1 -Wall -Wextra -Werror -DBXROOT_SHM_CLAIM_VERIFIED="$mode" \
        -o "$W/probe-$mode" "$ROOT/test/shm/probe_shm_claim.c" || exit 1
    rc=0
    (cd "$W" && TMPDIR=. timeout --kill-after=5 30 "./probe-$mode") \
        >"$W/result-$mode" 2>&1 || rc=$?
    cat "$W/result-$mode"
    [ "$rc" -eq 0 ] || { echo "FAIL: claim mode=$mode rc=$rc"; exit 1; }
    if [ "$mode" = 0 ]; then marker=SHM_CLAIM_GATE_CLOSED_PASS; else marker=SHM_CLAIM_PASS; fi
    hits=$(grep -Fxc -- "$marker" "$W/result-$mode") || {
        case $? in 1) hits=0 ;; *) hits=error ;; esac
    }
    [ "$hits" = 1 ] || {
        echo "FAIL: claim mode=$mode expected one '$marker', got $hits" >&2
        exit 1
    }
done
echo 'RESULT: SHM claim PASS'

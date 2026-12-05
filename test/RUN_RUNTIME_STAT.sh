#!/bin/sh
# Test actual shm_do_ctl for both compile-time copyout modes.
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
[ "$(uname -m)" = aarch64 ] || { echo 'SKIP: actual runtime probe requires AArch64'; exit 2; }
BASE=$(CDPATH= cd -P -- "${TMPDIR:-/tmp}" && pwd -P)
umask 077
W=$(mktemp -d "${BASE%/}/bxroot-stat-build-XXXXXX")
case "$W" in "${BASE%/}"/bxroot-stat-build-??????) ;; *) exit 2 ;; esac
cleanup() {
    if [ ! -L "$W" ] && [ -d "$W" ] && [ "$(CDPATH= cd -- "$W" && pwd -P)" = "$W" ]; then
        rm -rf -- "${W:?}"
    fi
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
for mode in 0 1; do
    "${CC:-gcc}" -std=c11 -O1 -Wall -Wextra -Werror \
        -DBXROOT_SHM_COPYOUT_VERIFIED="$mode" -o "$W/probe-$mode" \
        "$ROOT/test/shm/probe_runtime_stat.c" || exit 1
    rc=0
    # Keep the actual SHM fixture under the same private directory. A path
    # relative to this cwd also works under an outer runtime that translates
    # libc and raw-syscall absolute paths differently.
    (cd "$W" && TMPDIR=. timeout --kill-after=5 45 "./probe-$mode") \
        >"$W/output-$mode" 2>&1 || rc=$?
    cat "$W/output-$mode"
    [ "$rc" -eq 0 ] || { echo "FAIL: runtime IPC_STAT mode=$mode rc=$rc"; exit 1; }
    marker_rc=0
    hits=$(grep -Fxc -- RUNTIME_IPC_STAT_PASS "$W/output-$mode") || marker_rc=$?
    if [ "$marker_rc" -ne 0 ] || [ "$hits" != 1 ]; then
        echo "FAIL: runtime IPC_STAT mode=$mode marker_rc=$marker_rc marker_hits=$hits"
        exit 1
    fi
done
echo 'RESULT: runtime IPC_STAT both modes PASS'

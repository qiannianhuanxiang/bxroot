#!/bin/sh
set -eu
mode=${1-run}
case "$mode:$#" in run:0|run:1|--compile-only:1) ;; *)
    echo 'usage: RUN_STATIC_SHM_FD.sh [run|--compile-only]' >&2
    exit 1 ;;
esac
ROOT=$(CDPATH= cd -P -- "$(dirname -- "$0")/.." && pwd -P)
BASE=$ROOT
if [ "$mode" = --compile-only ]; then
    BASE=$(CDPATH= cd -P -- "${TMPDIR:-/tmp}" && pwd -P)
fi
cd "$ROOT"
[ "$(uname -m)" = aarch64 ] || { echo 'SKIP: AArch64 required'; exit 2; }
uid=$(id -u)
umask 077
if [ "$mode" = --compile-only ]; then
    W=$(mktemp -d "${BASE%/}/.bxroot-static-shm-fd-XXXXXX") || exit 1
    absolute_w=$W
else
    W=$(mktemp -d ./.bxroot-static-shm-fd-XXXXXX) || exit 1
    absolute_w="$ROOT/${W#./}"
fi
case "$absolute_w" in "${BASE%/}"/.bxroot-static-shm-fd-??????) ;; *) echo 'invalid fixture path' >&2; exit 2;; esac
private_workdir() {
    [ ! -L "$W" ] && [ -d "$W" ] &&
        [ "$(CDPATH= cd -- "$W" && pwd -P)" = "$absolute_w" ] &&
        [ "$(stat -c '%a:%u' -- "$W")" = "700:$uid" ]
}
private_workdir || { echo 'FAIL: invalid private fixture directory' >&2; exit 2; }
cleanup() { if private_workdir; then rm -rf -- "${W:?}"; fi; }
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
timeout --kill-after=2s 60s "${CC:-gcc}" -std=c11 -O1 -Wall -Wextra -Werror \
    -o "$W/probe" "$ROOT/test/shm/probe_static_shm_fd.c" -ldl
if [ -L "$W/probe" ] || [ ! -f "$W/probe" ] || [ ! -s "$W/probe" ] || [ ! -x "$W/probe" ]; then
    echo 'FAIL: static SHM fd compiler did not produce an executable file' >&2
    exit 1
fi
if [ "$mode" = --compile-only ]; then
    echo STATIC_SHM_FD_COMPILE_PASS
    exit 0
fi
rc=0
TMPDIR="$W" timeout --kill-after=5 30 "$W/probe" >"$W/output" 2>&1 || rc=$?
cat "$W/output"
case "$rc" in
    124|137) echo "FAIL: static SHM fd timed out or was killed (rc=$rc)" >&2; exit "$rc" ;;
esac
hits=$(grep -cFx -- STATIC_SHM_FD_PASS "$W/output") || {
    case $? in 1) hits=0 ;; *) hits=error ;; esac
}
[ "$rc" -eq 0 ] && [ "$hits" = 1 ] || {
    echo "FAIL: static SHM fd rc=$rc expected one 'STATIC_SHM_FD_PASS', got $hits" >&2
    exit 1
}

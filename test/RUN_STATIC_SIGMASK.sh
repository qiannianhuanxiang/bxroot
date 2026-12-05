#!/bin/sh
# Compare Linux execve with the independently linked static execution helper.
# --compile-only does not claim that either execution route ran.
set -eu
usage() { echo 'usage: RUN_STATIC_SIGMASK.sh [run|--compile-only]' >&2; exit 2; }
[ "$#" -le 1 ] || usage
mode=${1:-run}
case "$mode" in run|--compile-only) ;; *) usage ;; esac
if [ "$mode" = run ] && [ "$(uname -s):$(uname -m)" != Linux:aarch64 ]; then
    echo 'FAIL: static signal mask runtime check requires AArch64 Linux' >&2
    exit 2
fi

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd -P)
BASE=$(CDPATH= cd -- "${TMPDIR:-/tmp}" && pwd -P)
CC=${CC:-gcc}
uid=$(id -u)
umask 077
W=$(mktemp -d "${BASE%/}/bxroot-static-sigmask-XXXXXX")
private_workdir() {
    case "$W" in "${BASE%/}"/bxroot-static-sigmask-??????) ;; *) return 1 ;; esac
    [ ! -L "$W" ] && [ -d "$W" ] &&
        [ "$(CDPATH= cd -- "$W" && pwd -P)" = "$W" ] &&
        [ "$(stat -c '%a:%u' -- "$W")" = "700:$uid" ]
}
private_workdir || { echo 'FAIL: invalid static signal fixture directory' >&2; exit 2; }
cleanup() {
    if private_workdir; then
        rm -f -- "${W:?}/setup" "$W/probe" "$W/overlap-old" \
            "$W/overlap-reload" "$W/overlap-wide"
        rmdir -- "$W"
    fi
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
ulimit -c 0

# No runtime preload or stubs; link the actual implementation in its own TU.
"$CC" -std=c11 -O1 -Wall -Wextra -Werror -D_GNU_SOURCE -fPIE -pie \
    -I"$ROOT/src/runtime" "$ROOT/test/host/probe_static_sigmask.c" \
    "$ROOT/src/runtime/static_exec.c" -ldl -o "$W/setup"
# A normal linker-produced ET_DYN, without PT_INTERP or libc. Use the exact
# same read-only signal probe for the kernel and in-process execution routes.
"$CC" -std=c11 -O1 -Wall -Wextra -Werror -D_POSIX_C_SOURCE=200809L \
    -ffreestanding -fno-stack-protector -fPIC -nostdlib -shared \
    -Wl,-e,_start,-z,defs,-z,separate-code,-z,max-page-size=65536 \
    "$ROOT/test/ldr/probe_ulx_sigmask.c" -o "$W/probe"
# Three no-interpreter AArch64 ET_EXEC images at the same fixed base. The
# wide target has a second PT_LOAD at 0x500000 for a real unrelated-map conflict.
ETEXEC_FLAGS='-std=c11 -O1 -Wall -Wextra -Werror -ffreestanding -fno-builtin -fno-stack-protector -fno-pic -fno-pie -nostdlib -static -no-pie'
# shellcheck disable=SC2086
"$CC" $ETEXEC_FLAGS -Wl,-e,_start,-z,defs,-z,separate-code,-z,max-page-size=65536 \
    -Wl,-Ttext-segment=0x400000 "$ROOT/test/ldr/probe_static_exec_reexec.c" \
    -o "$W/overlap-old"
# shellcheck disable=SC2086
"$CC" $ETEXEC_FLAGS -DSTATIC_EXEC_REEXEC_TARGET \
    -Wl,-e,_start,-z,defs,-z,separate-code,-z,max-page-size=65536 \
    -Wl,-Ttext-segment=0x400000 "$ROOT/test/ldr/probe_static_exec_reexec.c" \
    -o "$W/overlap-reload"
# shellcheck disable=SC2086
"$CC" $ETEXEC_FLAGS -DSTATIC_EXEC_REEXEC_TARGET -DSTATIC_EXEC_WIDE_LAYOUT \
    -Wl,-e,_start,-z,defs,-z,separate-code,-z,max-page-size=65536 \
    -Wl,-Ttext-segment=0x400000 -Wl,--section-start=.late=0x500000 \
    "$ROOT/test/ldr/probe_static_exec_reexec.c" -o "$W/overlap-wide"
for image in "$W/overlap-old" "$W/overlap-reload" "$W/overlap-wide"; do
    readelf -h "$image" | grep -q 'Type:.*EXEC' || {
        echo "FAIL: expected ET_EXEC fixture: $image" >&2; exit 1;
    }
    if readelf -l "$image" | grep -q INTERP; then
        echo "FAIL: fixture unexpectedly has PT_INTERP: $image" >&2; exit 1
    fi
    if ! readelf -lW "$image" | awk '$1 == "LOAD" && $3 ~ /0x0*400000$/ { found = 1 } END { exit !found }'; then
        echo "FAIL: expected fixed 0x400000 PT_LOAD: $image" >&2; exit 1
    fi
done
if ! readelf -lW "$W/overlap-wide" | awk '$1 == "LOAD" && $3 ~ /0x0*500000$/ { found = 1 } END { exit !found }'; then
    echo 'FAIL: wide target lacks its unrelated 0x500000 PT_LOAD' >&2; exit 1
fi
if [ "$mode" = --compile-only ]; then
    echo 'STATIC_SIGMASK_COMPILE_PASS'
    exit 0
fi

check() {
    route=$1 state=$2 expected=$3
    # Both routes open ./probe from the checked private directory. The setup
    # never forks; the timeout targets only that process, not the caller.
    if observed=$(private_workdir && CDPATH= cd -- "$W" &&
        timeout --foreground --signal=KILL 10s env -i LC_ALL=C ./setup "$route" "$state"); then
        if [ "$observed" = "$expected" ]; then
            printf 'OK: %s (%s) mask/pending [%s]\n' "$route" "$state" "$observed"
            return 0
        fi
        printf 'FAIL: %s (%s): expected mask/pending [%s], got [%s]\n' \
            "$route" "$state" "$expected" "$observed" >&2
    else
        rc=$?
        printf 'FAIL: %s (%s): fixture exited %s, snapshot [%s]\n' \
            "$route" "$state" "$rc" "$observed" >&2
    fi
    return 1
}

overlap_check() {
    route_mode=$1 target=$2 expected=$3
    observed=
    if observed=$(private_workdir && CDPATH= cd -- "$W" &&
        timeout --foreground --signal=KILL 10s env -i LC_ALL=C ./setup overlap \
            ./overlap-old "./$target" "$route_mode"); then
        if [ "$observed" = "$expected" ]; then
            printf 'OK: ET_EXEC %s [%s]\n' "$route_mode" "$observed"
            return 0
        fi
        printf 'FAIL: ET_EXEC %s: expected [%s], got [%s]\n' \
            "$route_mode" "$expected" "$observed" >&2
    else
        rc=$?
        printf 'FAIL: ET_EXEC %s: fixture exited %s, output [%s]\n' \
            "$route_mode" "$rc" "$observed" >&2
    fi
    return 1
}

none=0000000000000000
# AArch64 Linux SIGUSR1 and SIGTERM only; compare both entire kernel sets.
blocked=0000000000004200
check execve empty   "$none $none"
check execve blocked "$blocked $none"
check execve pending "$blocked $blocked"
failed=0
check static empty   "$none $none" || failed=1
# Distinguishes the old whole-mask clear even without queuing any signals.
check static blocked "$blocked $none" || failed=1
check static pending "$blocked $blocked" || failed=1
overlap_check reload overlap-reload STATIC_EXEC_ET_EXEC_RELOAD_TARGET_OK || failed=1
overlap_check rollback overlap-wide STATIC_EXEC_ET_EXEC_SAFE_ROLLBACK_TARGET_OK || failed=1
[ "$failed" -eq 0 ] || exit 1
echo 'RESULT: PASS static signal mask and ET_EXEC reexec'

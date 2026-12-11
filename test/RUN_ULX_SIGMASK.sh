#!/bin/sh
# Native AArch64 Linux: compare execve with the real ULX interpreter handoff.
# --compile-only builds the fixtures without claiming a runtime pass (e.g. in DSHA).
set -eu
usage() { echo 'usage: RUN_ULX_SIGMASK.sh [run|--compile-only]' >&2; exit 2; }
[ "$#" -le 1 ] || usage
mode=${1:-run}
case "$mode" in run|--compile-only) ;; *) usage ;; esac
if [ "$mode" = run ] && [ "$(uname -s):$(uname -m)" != Linux:aarch64 ]; then
    echo 'FAIL: ULX signal mask runtime check requires AArch64 Linux' >&2
    exit 2
fi

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd -P)
BASE=$(CDPATH= cd -- "${TMPDIR:-/tmp}" && pwd -P)
CC=${CC:-gcc}
uid=$(id -u)
umask 077
W=$(mktemp -d "${BASE%/}/bxroot-ulx-sigmask-XXXXXX")
private_workdir() {
    case "$W" in "${BASE%/}"/bxroot-ulx-sigmask-??????) ;; *) return 1 ;; esac
    [ ! -L "$W" ] && [ -d "$W" ] &&
        [ "$(CDPATH= cd -- "$W" && pwd -P)" = "$W" ] &&
        [ "$(stat -c '%a:%u' -- "$W")" = "700:$uid" ]
}
private_workdir || { echo 'FAIL: invalid ULX fixture directory' >&2; exit 2; }
cleanup() {
    if private_workdir; then
        rm -f -- "${W:?}/setup" "$W/probe" "$W/ulx"
        rmdir -- "$W"
    fi
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
ulimit -c 0

probe_src="$ROOT/test/ldr/probe_ulx_sigmask.c"
"$CC" -std=c11 -O1 -Wall -Wextra -Werror -D_GNU_SOURCE -DULX_SIGMASK_SETUP \
    "$probe_src" -o "$W/setup"
# Keep the same PIC entry point for both routes: no libc, TLS, or relocations.
"$CC" -std=c11 -O1 -Wall -Wextra -Werror -D_POSIX_C_SOURCE=200809L \
    -ffreestanding -fno-stack-protector \
    -fPIC -nostdlib -shared -Wl,-e,_start,-z,defs,-z,max-page-size=65536 \
    "$probe_src" -o "$W/probe"
"$CC" -std=c11 -O1 -Wall -Wextra -Werror -static-pie -fPIE \
    -Wl,-e,bx_early_start,-z,max-page-size=65536 "$ROOT/src/ldr/ulx.c" -o "$W/ulx"
if [ "$mode" = --compile-only ]; then
    echo 'ULX_SIGMASK_COMPILE_PASS'
    exit 0
fi

check() {
    label=$1 expected=$2
    shift 2
    # Setup execs in place; bound only this child. Do not inject a tested
    # signal on timeout (SIGTERM is intentionally blocked in two cases).
    if observed=$(CDPATH= cd -- "$W" && timeout --foreground --signal=KILL 10s "$W/setup" "$@"); then
        if [ "$observed" != "$expected" ]; then
            printf 'FAIL: %s: expected mask/pending [%s], got [%s]\n' \
                "$label" "$expected" "$observed" >&2
            exit 1
        fi
        printf 'OK: %s mask/pending [%s]\n' "$label" "$observed"
    else
        rc=$?
        printf 'FAIL: %s: fixture exited %s, snapshot [%s]\n' "$label" "$rc" "$observed" >&2
        exit 1
    fi
}

none=0000000000000000
# Linux AArch64: bits SIGUSR1-1 (=9) and SIGTERM-1 (=14) only. SIGUSR2
# (and all other signals) must remain unblocked. Compare the entire sets.
blocked=0000000000004200
check 'execve (empty)'   "$none $none"       empty   ./probe
check 'execve (blocked)' "$blocked $none"    blocked ./probe
check 'execve (pending)' "$blocked $blocked" pending ./probe
# Invoke ULX by absolute path; both routes open the same probe in the
# private working directory. The final argument meets ULX's argv contract.
check 'ULX (empty)'      "$none $none"       empty   "$W/ulx" ./probe fixture
# Test the mask before queuing signals: old ULX reaches the probe but reports
# a zero mask here, rather than terminating on premature signal delivery.
check 'ULX (blocked)'    "$blocked $none"    blocked "$W/ulx" ./probe fixture
check 'ULX (pending)'    "$blocked $blocked" pending "$W/ulx" ./probe fixture
echo 'RESULT: PASS ULX signal mask'

#!/bin/sh
# --pressure and --wait-sigchld are strict regressions. --observe reports
# open lifecycle issues separately; reproducing one returns 3, not a pass.
set -eu
usage() {
    echo 'usage: RUN_PROC_BOUNDARIES.sh [--pressure|--wait-sigchld|--compile-only|--observe]' >&2
    echo '       --wait-sigchld and --observe require BXROOT_SO=/absolute/path/to/libbxroot-runtime.so' >&2
    exit 2
}
[ "$#" -le 1 ] || usage
MODE=${1:---pressure}
case "$MODE" in
    --pressure|--compile-only) ;;
    --observe|--wait-sigchld)
        LIB=${BXROOT_SO:-}
        case "$LIB" in /*) ;; *) usage ;; esac
        [ -f "$LIB" ] && [ -r "$LIB" ] || { echo 'FAIL: runtime library not readable' >&2; exit 2; }
        ;;
    *) usage ;;
esac

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd -P)
BASE=$(CDPATH= cd -- "${TMPDIR:-/tmp}" && pwd -P)
cd "$ROOT"
export LC_ALL=C
CC=${CC:-gcc}
umask 077
W=$(mktemp -d "${BASE%/}/bxroot-proc-boundaries-XXXXXX")
uid=$(id -u)
private_workdir() {
    case "$W" in "${BASE%/}"/bxroot-proc-boundaries-??????) ;; *) return 1 ;; esac
    [ ! -L "$W" ] && [ -d "$W" ] &&
        [ "$(CDPATH= cd -- "$W" && pwd -P)" = "$W" ] &&
        [ "$(stat -c '%a:%u' -- "$W")" = "700:$uid" ]
}
private_workdir || { echo 'FAIL: invalid fixture directory' >&2; exit 2; }
cleanup() {
    if private_workdir; then
        rm -rf -- "${W:?}"
    fi
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
ulimit -c 0

build() {
    attempt=1
    while ! "$CC" -std=c11 -O1 -Wall -Wextra -Werror -Isrc/proc "$@" 2>"$W/cc.log"; do
        if [ "$attempt" -ge 3 ] || ! grep -Fq 'internal compiler error' "$W/cc.log"; then
            cat "$W/cc.log" >&2
            return 1
        fi
        echo "GCC internal compiler error (attempt $attempt); retrying" >&2
        attempt=$((attempt + 1))
    done
}
if [ "$MODE" = --pressure ] || [ "$MODE" = --compile-only ]; then
    build -D_GNU_SOURCE -DPX_PURE_LOGIC=1 -pthread \
        test/host/probe_ledger_pressure.c src/proc/proc.c -o "$W/pressure"
fi
if [ "$MODE" = --observe ] || [ "$MODE" = --compile-only ]; then
    build -Wl,-z,now test/host/probe_group_liveness.c -ldl -o "$W/group"
fi
if [ "$MODE" = --observe ] || [ "$MODE" = --wait-sigchld ] || [ "$MODE" = --compile-only ]; then
    build -Wl,-z,now test/host/probe_wait_sigchld.c -ldl -o "$W/sigchld"
    build -fPIC -shared test/waitstub.c -o "$W/waitstub.so"
fi
case "$MODE" in
    --compile-only)
        echo 'PROC_BOUNDARIES_COMPILE_PASS'
        exit 0
        ;;
    --pressure)
        rc=0
        timeout --foreground --kill-after=1s 10s "$W/pressure" >"$W/pressure.out" || rc=$?
        cat "$W/pressure.out"
        [ "$rc" -eq 0 ] || exit "$rc"
        if ! hits=$(grep -Fxc 'RESULT: PASS ledger pressure' "$W/pressure.out") || [ "$hits" != 1 ]; then
            echo 'FAIL: missing, duplicate or unreadable ledger pressure completion marker' >&2
            exit 1
        fi
        exit 0
        ;;
esac

# Launch only the private fixtures, with a clean child environment. The
# runtime diagnostics (if any) stay in W. Never target a process group on timeout.
observe() {
    label=$1
    shift
    rc=0
    env -i PATH="$PATH" LC_ALL=C BXROOT_TMP_DIR="$W" BXROOT_DIAG_FILE="$W/$label.diag" \
        BXROOT_NO_AUTORUN=1 timeout --foreground --kill-after=2s 15s "$@" \
        >"$W/$label.out" 2>"$W/$label.err" || rc=$?
    cat "$W/$label.out"
    if [ -s "$W/$label.err" ]; then
        cat "$W/$label.err" >&2
    fi
}
marker() { grep -Fxq "$2" "$W/$1.out"; }
fixture_failure() {
    printf 'FAIL: %s diagnostic incomplete or unexpected (rc=%d)\n' "$1" "$rc" >&2
    exit 2
}
known=0
if [ "$MODE" = --observe ]; then
    observe group "$W/group" "$LIB"
    if [ "$rc" -eq 41 ] && marker group 'GROUP_LIVENESS_RESULT status=known_mismatch'; then
        known=$((known + 1))
    elif [ "$rc" -ne 0 ] || ! marker group 'GROUP_LIVENESS_RESULT status=matches_kernel'; then
        fixture_failure group
    fi
fi
observe blocked "$W/sigchld" "$LIB" "$W/waitstub.so" blocked
if [ "$rc" -ne 0 ] || ! marker blocked 'SIGCHLD_LEDGER_REENTRY mask=blocked status=returned_after_reap'; then
    fixture_failure blocked
fi
observe unblocked "$W/sigchld" "$LIB" "$W/waitstub.so" unblocked
if [ "$rc" -eq 42 ] && marker unblocked 'SIGCHLD_LEDGER_REENTRY_TIMEOUT kernel_reaped=1'; then
    if [ "$MODE" = --wait-sigchld ]; then
        echo 'FAIL: SIGCHLD reentered wait bookkeeping under the ledger lock' >&2
        exit 1
    fi
    known=$((known + 1))
elif [ "$rc" -ne 0 ] || ! marker unblocked 'SIGCHLD_LEDGER_REENTRY mask=unblocked status=returned_after_reap'; then
    fixture_failure unblocked
fi
if [ "$MODE" = --wait-sigchld ]; then
    echo 'RESULT: PASS wait SIGCHLD ledger reentry'
    exit 0
fi
if [ "$known" -ne 0 ]; then
    printf 'RESULT: KNOWN_LIMITATIONS process boundaries count=%d\n' "$known"
    exit 3
fi
echo 'RESULT: OBSERVED no process boundary mismatch in fixtures'

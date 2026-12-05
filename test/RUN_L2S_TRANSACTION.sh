#!/bin/sh
# Verify that separate processes serialize complete l2s transactions on one anchor.
set -eu
ROOT=$(CDPATH= cd -P -- "$(dirname -- "$0")/.." && pwd -P)
uid=$(id -u)
umask 077
W=
compile_only=${BXROOT_COMPILE_ONLY:-0}
if [ "$compile_only" = 1 ]; then
    BASE=$(CDPATH= cd -P -- "${TMPDIR:-/tmp}" && pwd -P)
else
    # Keep the executing fixture in the source tree for the raw path contract.
    BASE=$ROOT
fi
cd "$ROOT"
private_workdir() {
    case "$W" in "${BASE%/}"/.bxroot-l2s-txn-??????) ;; *) return 1 ;; esac
    [ ! -L "$W" ] && [ -d "$W" ] &&
        [ "$(CDPATH= cd -P -- "$W" && pwd -P)" = "$W" ] &&
        [ "$(stat -c '%a:%u' -- "$W")" = "700:$uid" ]
}
cleanup() { if private_workdir; then rm -rf -- "${W:?}"; fi; }
trap cleanup EXIT
# Defer interruption until mktemp has reported the directory we own. Also
# let mktemp finish that handoff if the signal targets the whole process group.
interrupted=0
trap 'interrupted=130' INT
trap 'interrupted=143' TERM
W=$(trap '' INT TERM; mktemp -d "${BASE%/}/.bxroot-l2s-txn-XXXXXX")
trap 'exit 130' INT
trap 'exit 143' TERM
[ "$interrupted" -eq 0 ] || exit "$interrupted"
private_workdir || { echo 'FAIL: invalid private fixture directory' >&2; exit 2; }
export LC_ALL=C
tries=0
# Keep the foreground waits bounded. A signal sent only to this shell may
# defer its trap until timeout returns; do not delete a running probe's cwd.
while :; do
    probe="$W/probe-$tries"
    if timeout --kill-after=2s 60s "${CC:-gcc}" -std=c11 -O1 -Wall -Wextra -Werror -pthread \
        -o "$probe" test/test_l2s_transaction.c src/l2s/l2s-transaction.c 2>"$W/cc.log"; then
        break
    else
        rc=$?
    fi
    case "$rc" in
        124|137) echo "FAIL: l2s transaction compiler timeout or SIGKILL (rc=$rc)" >&2; exit "$rc" ;;
    esac
    tries=$((tries + 1))
    if [ "$tries" -ge 4 ] || ! grep -q 'internal compiler error' "$W/cc.log"; then
        sed -n '1,120p' "$W/cc.log" >&2
        exit 1
    fi
    printf 'l2s transaction GCC ICE (attempt %s), retry\n' "$tries" >&2
done
if [ -L "$probe" ] || [ ! -f "$probe" ] || [ ! -s "$probe" ] || [ ! -x "$probe" ]; then
    echo 'FAIL: l2s transaction compiler did not produce an executable file' >&2
    exit 1
fi
recheck="$W/recheck"
timeout --kill-after=2s 60s "${CC:-gcc}" -std=c11 -O0 -Wall -Wextra -Werror -pthread \
    -o "$recheck" test/test_l2s_transaction_recheck.c
if [ -L "$recheck" ] || [ ! -f "$recheck" ] || [ ! -s "$recheck" ] || [ ! -x "$recheck" ]; then
    echo 'FAIL: l2s transaction compiler did not produce the recheck fixture' >&2
    exit 1
fi
if [ "$compile_only" = 1 ]; then
    echo 'COMPILE PASS'
    exit 0
fi
mkdir -m 700 -- "$W/recheck-store" || exit 1
rc=0
timeout --kill-after=2s 10s "$recheck" "$W/recheck-store" >"$W/recheck.log" 2>&1 || rc=$?
cat "$W/recheck.log"
[ "$rc" -eq 0 ] || exit "$rc"
recheck_hits=$(grep -Fxc -- L2S_TRANSACTION_RECHECK_PASS "$W/recheck.log") || {
    case $? in 1) recheck_hits=0 ;; *) recheck_hits=error ;; esac
}
[ "$recheck_hits" = 1 ] || {
    echo "FAIL: l2s transaction expected one L2S_TRANSACTION_RECHECK_PASS, got $recheck_hits" >&2
    exit 1
}
rc=0
timeout --kill-after=2s 15s "$probe" "$W" >"$W/probe.log" 2>&1 || rc=$?
cat "$W/probe.log"
[ "$rc" -eq 0 ] || exit "$rc"
hits=$(grep -Fxc -- L2S_TRANSACTION_LOCK_PASS "$W/probe.log") || {
    case $? in 1) hits=0 ;; *) hits=error ;; esac
}
[ "$hits" = 1 ] || {
    echo "FAIL: l2s transaction expected one L2S_TRANSACTION_LOCK_PASS, got $hits" >&2
    exit 1
}
if [ "${BXROOT_REQUIRE_ATFORK+x}" = x ]; then
    strict_hits=$(grep -Fxc -- L2S_TRANSACTION_ATFORK_PASS "$W/probe.log") || {
        case $? in 1) strict_hits=0 ;; *) strict_hits=error ;; esac
    }
    [ "$strict_hits" = 1 ] || {
        echo "FAIL: l2s transaction expected one L2S_TRANSACTION_ATFORK_PASS, got $strict_hits" >&2
        exit 1
    }
fi

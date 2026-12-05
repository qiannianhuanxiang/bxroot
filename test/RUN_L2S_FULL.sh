#!/bin/sh
# Full l2s suite; environment filters are only supported by the subset runners.
set -eu
mode=${1-run}
if [ "$#" -gt 1 ] || { [ "$mode" != run ] && [ "$mode" != --compile-only ]; }; then
    echo 'usage: RUN_L2S_FULL.sh [run|--compile-only]' >&2
    exit 1
fi
ROOT=$(CDPATH= cd -P -- "$(dirname -- "$0")/.." && pwd -P)
BASE=$(CDPATH= cd -P -- "${TMPDIR:-/tmp}" && pwd -P)
umask 077
uid=$(id -u)
W=$(mktemp -d "${BASE%/}/bxroot-l2s-full-XXXXXX")
case "$W" in "${BASE%/}"/bxroot-l2s-full-??????) ;; *) exit 2 ;; esac
cleanup() {
    if [ ! -L "$W" ] && [ -d "$W" ] &&
       [ "$(CDPATH= cd -P -- "$W" && pwd -P)" = "$W" ] &&
       [ "$(stat -c '%a:%u' -- "$W")" = "700:$uid" ]; then
        rm -rf -- "${W:?}"
    fi
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
unset L2S_MP_ONLY L2S_MOCK_ONLY
# ICE recognition uses GCC's English diagnostic.
export LC_ALL=C
CC=${CC:-gcc}
attempt=1
while :; do
    opt=-O1
    if [ "$attempt" -eq 5 ]; then opt=-O0; fi
    # Each attempt must produce its own output; an ICE can leave an executable behind.
    probe="$W/probe-$attempt"
    rc=0
    timeout --kill-after=2s 60s "$CC" -std=c11 "$opt" -Wall -Wextra -Werror \
        -D_GNU_SOURCE -I"$ROOT/src/l2s" -o "$probe" \
        "$ROOT/test/test_l2s_rt.c" "$ROOT/src/l2s/l2s.c" "$ROOT/src/l2s/l2s-runtime.c" \
        2>"$W/compiler.log" || rc=$?
    [ "$rc" -ne 0 ] || break
    if [ "$rc" -eq 124 ] || [ "$rc" -eq 137 ] || [ "$attempt" -eq 5 ] ||
       ! grep -q 'internal compiler error' "$W/compiler.log"; then
        cat "$W/compiler.log" >&2
        echo "FAIL: full l2s compiler rc=$rc" >&2
        exit "$rc"
    fi
    attempt=$((attempt + 1))
done
if [ -L "$probe" ] || [ ! -f "$probe" ] || [ ! -s "$probe" ] || [ ! -x "$probe" ]; then
    echo 'FAIL: full l2s compiler did not produce a runnable file' >&2
    exit 1
fi
if [ "$mode" = --compile-only ]; then
    echo L2S_FULL_COMPILE_PASS
    exit 0
fi
rc=0
(cd "$W" && TMPDIR="$W" timeout --kill-after=5s 45s "$probe") >"$W/output" 2>&1 || rc=$?
cat "$W/output"
[ "$rc" -eq 0 ] || exit "$rc"
hits=$(grep -Fxc -- L2S_FULL_SUITE_PASS "$W/output") || {
    case $? in 1) hits=0 ;; *) hits=error ;; esac
}
[ "$hits" = 1 ] || {
    echo "FAIL: full l2s expected one L2S_FULL_SUITE_PASS, got $hits" >&2
    exit 1
}

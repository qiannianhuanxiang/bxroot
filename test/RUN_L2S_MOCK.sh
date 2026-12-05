#!/bin/sh
# l2s mock-FS closure: no host symlink/lstat or PRoot layout assumptions.
set -eu
mode=${1-run}
if [ "$#" -gt 1 ] || { [ "$mode" != run ] && [ "$mode" != --compile-only ]; }; then
    echo 'usage: RUN_L2S_MOCK.sh [run|--compile-only]' >&2
    exit 1
fi
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
BASE=$(CDPATH= cd -P -- "${TMPDIR:-/tmp}" && pwd -P)
umask 077
W=$(mktemp -d "${BASE%/}/bxroot-l2s-mock-XXXXXX") || exit 1
case "$W" in "${BASE%/}"/bxroot-l2s-mock-??????) ;; *) exit 2 ;; esac
uid=$(id -u)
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
attempt=1
while :; do
    probe="$W/probe-$attempt"
    rc=0
    LC_ALL=C timeout --kill-after=2s 60s "${CC:-gcc}" -std=c11 -O1 -Wall -Wextra -Werror \
        -D_GNU_SOURCE= -I"$ROOT/src/l2s" \
        -o "$probe" "$ROOT/test/test_l2s_rt.c" "$ROOT/src/l2s/l2s.c" "$ROOT/src/l2s/l2s-runtime.c" \
        2>"$W/compiler.log" || rc=$?
    [ "$rc" -ne 0 ] || break
    cat "$W/compiler.log" >&2
    if [ "$rc" -eq 124 ] || [ "$rc" -eq 137 ] || [ "$attempt" -ge 3 ] ||
       ! grep -q 'internal compiler error' "$W/compiler.log"; then
        exit "$rc"
    fi
    echo "L2S mock: compiler ICE on attempt $attempt; retrying" >&2
    attempt=$((attempt + 1))
done
cat "$W/compiler.log" >&2
if [ -L "$probe" ] || [ ! -f "$probe" ] || [ ! -s "$probe" ] || [ ! -x "$probe" ]; then
    echo 'FAIL: L2S mock compiler did not produce an executable file' >&2
    exit 1
fi
if [ "$mode" = --compile-only ]; then
    echo L2S_MOCK_COMPILE_PASS
    exit 0
fi
rc=0
env -u L2S_MP_ONLY L2S_MOCK_ONLY=1 timeout --kill-after=5 45 "$probe" \
    >"$W/output" 2>&1 || rc=$?
cat "$W/output"
[ "$rc" -eq 0 ] || exit "$rc"
hits=$(grep -Fxc -- L2S_MOCK_SUITE_PASS "$W/output") || {
    case $? in 1) hits=0 ;; *) hits=error ;; esac
}
cases=$(grep -c '^cases:' "$W/output") || {
    case $? in 1) cases=0 ;; *) cases=error ;; esac
}
[ "$hits" = 1 ] && [ "$cases" = 1 ] || {
    echo "FAIL: L2S mock expected one success marker and one case summary; got $hits and $cases" >&2
    exit 1
}
echo 'RESULT: L2S mock closure PASS'

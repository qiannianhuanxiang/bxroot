#!/bin/sh
# Exercise the production count backend with a private fixture and injected I/O errors.
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd -P)
BASE=$(CDPATH= cd -P -- "${TMPDIR:-/tmp}" && pwd -P)
umask 077
uid=$(id -u)
W=$(mktemp -d "${BASE%/}/bxroot-l2s-count-XXXXXX")
case "$W" in "${BASE%/}"/bxroot-l2s-count-??????) ;; *) exit 2 ;; esac
private_workdir() {
    [ ! -L "$W" ] && [ -d "$W" ] &&
    [ "$(CDPATH= cd -P -- "$W" && pwd -P)" = "$W" ] &&
    [ "$(stat -c '%a:%u' -- "$W")" = "700:$uid" ]
}
private_workdir || exit 2
cleanup() {
    if private_workdir; then
        rm -rf -- "${W:?}"
    fi
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
export LC_ALL=C
tries=0
while :; do
    probe="$W/probe-$tries"
    if timeout --kill-after=2s 60s "${CC:-gcc}" \
        -std=c11 -O1 -Wall -Wextra -Wformat=2 -Werror -I"$ROOT/src/l2s" \
        "$ROOT/test/test_l2s_count.c" "$ROOT/src/l2s/l2s-count.c" -o "$probe" 2>"$W/cc.log"; then
        break
    else
        rc=$?
    fi
    tries=$((tries + 1))
    if [ "$rc" -eq 124 ] || [ "$rc" -eq 137 ] || [ "$tries" -ge 4 ] ||
       ! grep -q 'internal compiler error' "$W/cc.log"; then
        sed -n '1,120p' "$W/cc.log" >&2
        echo "FAIL: L2S count compiler rc=$rc" >&2
        case "$rc" in 124|137) exit "$rc" ;; esac
        exit 1
    fi
    printf 'l2s count GCC ICE (attempt %s), retry\n' "$tries" >&2
done
if [ -L "$probe" ] || [ ! -f "$probe" ] || [ ! -s "$probe" ] || [ ! -x "$probe" ]; then
    echo 'FAIL: L2S count compiler did not produce an executable file' >&2
    exit 1
fi
if [ "${BXROOT_COMPILE_ONLY:-0}" = 1 ]; then
    echo 'COMPILE PASS'
    exit 0
fi
rc=0
timeout --kill-after=5 60 "$probe" "$W" >"$W/probe.log" 2>&1 || rc=$?
cat "$W/probe.log"
case "$rc" in
    124|137) echo "FAIL: L2S count probe timed out or was killed (rc=$rc)" >&2; exit "$rc" ;;
esac
hits=$(grep -Fxc -- 'RESULT: PASS l2s count safety' "$W/probe.log") || {
    case $? in 1) hits=0 ;; *) hits=error ;; esac
}
[ "$rc" -eq 0 ] && [ "$hits" = 1 ] || {
    echo "FAIL: L2S count probe rc=$rc expected one success marker, got $hits" >&2
    exit 1
}
